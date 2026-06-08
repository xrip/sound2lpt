#include <stdbool.h>
#include <stdint.h>

#include <hardware/clocks.h>
#include <hardware/pwm.h>
#include <hardware/gpio.h>
#include <hardware/pio.h>
#include <hardware/sync.h>
#include <pico/multicore.h>
#include <pico/stdlib.h>
#include "hardware/structs/vreg_and_chip_reset.h"

#include "lpt.pio.h"
#include "opl.h"
#include "config.h"
#include "tandy/tandy.h"
#include "cms/cms.h"

#define AUDIO_LEFT_PIN 14
#define AUDIO_RIGHT_PIN 15
#define DSS_BUSY_PIN 12
#define DSS_ACK_PIN 13
#define OPL_SAMPLE_RATE PICO_SOUND_SAMPLE_FREQ
#define TANDY_SAMPLE_RATE PICO_SOUND_SAMPLE_FREQ
#define CMS_SAMPLE_RATE PICO_SOUND_SAMPLE_FREQ
#define DSS_SAMPLE_RATE 7000u
#define MODE_FALLBACK_US 500000u

#define DSS_BUFFER_SIZE 16u
#define DSS_BUFFER_MASK (DSS_BUFFER_SIZE - 1u)

typedef enum {
    LPT_MODE_UNKNOWN,
    LPT_MODE_COVOX,
    LPT_MODE_STEREO_ON_1,
    LPT_MODE_DSS,
    LPT_MODE_OPL2LPT,
    LPT_MODE_TANDY2LPT,
    LPT_MODE_CMS2LPT,
} LptMode;

typedef struct {
    int covox;
    int stereo;
    int dss;
    int opl2;
    int cms;
    int tandy;
} ModeScore;

static volatile LptMode currentLptMode = LPT_MODE_UNKNOWN;
static volatile LptMode requestedAudioMode = LPT_MODE_UNKNOWN;
static ModeScore modeScores;

static uint16_t oplLatchedAddress;
static uint32_t detectorEventCount;
static volatile uint32_t lastModeActivityAtUs;
static volatile bool audioCoreStopRequested;
static volatile bool audioCoreStopped = true;
static volatile uint32_t dssBufferWriteIndex;
static volatile uint32_t dssBufferReadIndex;
static uint8_t dssBuffer[DSS_BUFFER_SIZE];
static bool sawOplAddress;
static bool sawOplData;
static bool sawFirstCmsChip;
static bool sawSecondCmsChip;

static uint audio_pwm_slice;
static uint pwm_channel_left;
static uint pwm_channel_right;
static LptMode activeAudioCoreMode = LPT_MODE_UNKNOWN;
static bool audioCoreRunning;
static Tandy *tandyChip;
static Cms *cmsChip;

static void lpt_set_mode(LptMode mode);

static inline void mark_mode_activity(void) {
    lastModeActivityAtUs = time_us_32();
}

static inline uint32_t audio_sample_period_us(const uint32_t sampleRate, uint32_t *accumulator) {
    *accumulator += 1000000u % sampleRate;
    uint32_t period = 1000000u / sampleRate;

    if (*accumulator >= sampleRate) {
        *accumulator -= sampleRate;
        period++;
    }

    return period;
}

static inline void audio_output(const uint16_t left_sample, const uint16_t right_sample) {
    pwm_set_chan_level(audio_pwm_slice, pwm_channel_left, left_sample);
    pwm_set_chan_level(audio_pwm_slice, pwm_channel_right, right_sample);
}

static inline void audio_output_left_8bit(const uint8_t sample) {
    pwm_set_chan_level(audio_pwm_slice, pwm_channel_left, (uint16_t) sample << 3);
}

static inline void audio_output_right_8bit(const uint8_t sample) {
    pwm_set_chan_level(audio_pwm_slice, pwm_channel_right, (uint16_t) sample << 3);
}

static inline void audio_output_stereo_on_1(const LptBus current) {
    if (current.strobe) {
        audio_output_right_8bit(current.data);
    } else {
        audio_output_left_8bit(current.data);
    }
}

static inline void audio_output_16bit(const int16_t left_sample, const int16_t right_sample) {
    audio_output((uint16_t)(left_sample + 32768) >> 5, (uint16_t)(right_sample + 32768) >> 5);
}

static inline int16_t clamp16(const int32_t sample) {
    if (sample > 32767) {
        return 32767;
    }

    if (sample < -32768) {
        return -32768;
    }

    return (int16_t) sample;
}

static void dss_status_set_pin(const uint pin, const bool high) {
    if (high) {
        gpio_set_dir(pin, GPIO_IN);
    } else {
        gpio_put(pin, 0);
        gpio_set_dir(pin, GPIO_OUT);
    }
}

static void dss_status_disable(void) {
    gpio_set_dir(DSS_BUSY_PIN, GPIO_IN);
    gpio_set_dir(DSS_ACK_PIN, GPIO_IN);
}

static void dss_status_update(void) {
    const bool full = (dssBufferWriteIndex - dssBufferReadIndex) >= DSS_BUFFER_SIZE;

    dss_status_set_pin(DSS_BUSY_PIN, full);
    dss_status_set_pin(DSS_ACK_PIN, full);
}

static bool dss_buffer_write(const uint8_t sample) {
    const uint32_t head = dssBufferWriteIndex;
    const uint32_t tail = dssBufferReadIndex;

    if ((head - tail) >= DSS_BUFFER_SIZE) {
        dss_status_update();
        return false;
    }

    dssBuffer[head & DSS_BUFFER_MASK] = sample;
    __dmb();
    dssBufferWriteIndex = head + 1;
    dss_status_update();
    __sev();

    return true;
}

static bool dss_buffer_read(uint8_t *sample) {
    const uint32_t tail = dssBufferReadIndex;

    if (tail == dssBufferWriteIndex) {
        return false;
    }

    *sample = dssBuffer[tail & DSS_BUFFER_MASK];
    dssBufferReadIndex = tail + 1;
    dss_status_update();

    return true;
}

static void dss_buffer_clear(void) {
    dssBufferReadIndex = dssBufferWriteIndex;
    dss_status_update();
}

[[noreturn]] void opl2_core() {
    audioCoreStopped = false;

    uint64_t nextSampleAt = time_us_64();
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        if (audioCoreStopRequested) {
            audioCoreStopped = true;
            while (true) {
                __wfe();
            }
        }

        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(OPL_SAMPLE_RATE, &samplePeriodAccumulator);

        int32_t sample = 0;

        OPL_Pico_simple(&sample, 1);
        audio_output_16bit(clamp16(sample), clamp16(sample));
    }
}

[[noreturn]] void tandy_core() {
    audioCoreStopped = false;

    uint64_t nextSampleAt = time_us_64();
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        if (audioCoreStopRequested) {
            audioCoreStopped = true;
            while (true) {
                __wfe();
            }
        }

        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(TANDY_SAMPLE_RATE, &samplePeriodAccumulator);

        int32_t output[2] = {0, 0};

        tandy_sample(tandyChip, output);
        audio_output_16bit(clamp16(output[0]), clamp16(output[1]));
    }
}

[[noreturn]] void cms_core() {
    audioCoreStopped = false;

    uint64_t nextSampleAt = time_us_64();
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        if (audioCoreStopRequested) {
            audioCoreStopped = true;
            while (true) {
                __wfe();
            }
        }

        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(CMS_SAMPLE_RATE, &samplePeriodAccumulator);

        int32_t output[2] = {0, 0};

        cms_sample(cmsChip, output);
        audio_output_16bit(clamp16(output[0]), clamp16(output[1]));
    }
}

[[noreturn]] void dss_core() {
    audioCoreStopped = false;

    uint8_t sample = 128;
    uint64_t nextSampleAt = time_us_64();
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        if (audioCoreStopRequested) {
            dss_buffer_clear();
            audioCoreStopped = true;
            while (true) {
                __wfe();
            }
        }

        if (dssBufferReadIndex == dssBufferWriteIndex) {
            __wfe();
            nextSampleAt = time_us_64();
            samplePeriodAccumulator = 0;
            continue;
        }

        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(DSS_SAMPLE_RATE, &samplePeriodAccumulator);

        (void)dss_buffer_read(&sample);
        audio_output_left_8bit(sample);
        audio_output_right_8bit(sample);
    }
}

static void stop_audio_core(void) {
    if (!audioCoreRunning) {
        return;
    }

    audioCoreStopRequested = true;
    __sev();

    const absolute_time_t deadline = make_timeout_time_us(5000);
    while (!audioCoreStopped && !time_reached(deadline)) {
        tight_loop_contents();
    }

    multicore_reset_core1();
    audioCoreStopRequested = false;
    audioCoreStopped = true;
    audioCoreRunning = false;
}

static void apply_audio_core_mode(const LptMode mode) {
    if (mode == activeAudioCoreMode) {
        return;
    }

    const LptMode previousMode = activeAudioCoreMode;

    stop_audio_core();
    activeAudioCoreMode = mode;

    if (previousMode == LPT_MODE_DSS && mode != LPT_MODE_DSS) {
        dss_buffer_clear();
        dss_status_disable();
    }

    if (mode == LPT_MODE_OPL2LPT) {
        audioCoreStopRequested = false;
        audioCoreStopped = false;
        multicore_launch_core1(opl2_core);
        audioCoreRunning = true;
    } else if (mode == LPT_MODE_DSS) {
        audioCoreStopRequested = false;
        audioCoreStopped = false;
        multicore_launch_core1(dss_core);
        audioCoreRunning = true;
    } else if (mode == LPT_MODE_TANDY2LPT) {
        audioCoreStopRequested = false;
        audioCoreStopped = false;
        multicore_launch_core1(tandy_core);
        audioCoreRunning = true;
    } else if (mode == LPT_MODE_CMS2LPT) {
        audioCoreStopRequested = false;
        audioCoreStopped = false;
        multicore_launch_core1(cms_core);
        audioCoreRunning = true;
    }
}

static void update_detected_mode(void) {
    detectorEventCount++;

    if (modeScores.dss >= 12) {
        lpt_set_mode(LPT_MODE_DSS);
        return;
    }

    if (modeScores.cms >= 16) {
        lpt_set_mode(LPT_MODE_CMS2LPT);
        return;
    }

    if (modeScores.opl2 >= 12) {
        lpt_set_mode(LPT_MODE_OPL2LPT);
        return;
    }

    if (modeScores.tandy >= 16) {
        lpt_set_mode(LPT_MODE_TANDY2LPT);
        return;
    }

    if (modeScores.stereo >= 12) {
        lpt_set_mode(LPT_MODE_STEREO_ON_1);
        return;
    }

    if (detectorEventCount < 32) {
        return;
    }

    if (modeScores.covox >= modeScores.stereo) {
        lpt_set_mode(LPT_MODE_COVOX);
    } else {
        lpt_set_mode(LPT_MODE_STEREO_ON_1);
    }
}

static bool handle_control_port_activity(const LptBus previous, const LptBus current, const LptBus changed) {
    const bool autoFeedWrite = previous.autoFeed && !current.autoFeed;
    const bool selectInWrite = previous.selectIn && !current.selectIn;

    if (current.init && selectInWrite) {
        dss_buffer_write(current.data);
        modeScores.dss += 12;
        mark_mode_activity();
        lpt_set_mode(LPT_MODE_DSS);
        return true;
    }

    if (selectInWrite) {
        sawSecondCmsChip = true;
        mark_mode_activity();
    }

    if (autoFeedWrite) {
        if (sawSecondCmsChip || changed.selectIn) {
            sawFirstCmsChip = true;
            mark_mode_activity();
        } else {
            if (current.strobe) {
                sawOplData = true;
            } else {
                sawOplAddress = true;
            }

            if (sawOplAddress && sawOplData) {
                modeScores.opl2 += 8;
            } else {
                modeScores.tandy += 1;
            }

            mark_mode_activity();
        }
    }

    if (sawFirstCmsChip && sawSecondCmsChip) {
        modeScores.cms += 8;
    }

    if (!autoFeedWrite && !selectInWrite) {
        return false;
    }

    update_detected_mode();
    return true;
}

static void lpt_handle_unknown(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    LptBus changed = {
        .raw = (uint16_t) (previous.raw ^ current.raw),
    };

    if (handle_control_port_activity(previous, current, changed)) {
        return;
    }

    const bool controlQuiet = !changed.init && !changed.selectIn && !changed.autoFeed;

    if (controlQuiet && changed.strobe) {
        audio_output_stereo_on_1(current);
        modeScores.stereo += 12;
        mark_mode_activity();
        lpt_set_mode(LPT_MODE_STEREO_ON_1);
        return;
    }

    if (changed.data) {
        audio_output_left_8bit(current.data);
        audio_output_right_8bit(current.data);
        modeScores.covox++;
        mark_mode_activity();
    }

    update_detected_mode();
}

static void lpt_handle_covox(const LptBus current) {
    const LptBus previous = previousBus;
    previousBus = current;

    const LptBus changed = {
        .raw = (uint16_t) (previous.raw ^ current.raw),
    };

    if (handle_control_port_activity(previous, current, changed)) {
        return;
    }

    if (changed.strobe) {
        lpt_set_mode(LPT_MODE_STEREO_ON_1);
        audio_output_stereo_on_1(current);
        mark_mode_activity();
        return;
    }

    if (changed.data) {
        audio_output_left_8bit(current.data);
        audio_output_right_8bit(current.data);
        mark_mode_activity();
    }
}

static void lpt_handle_stereo_on_1(const LptBus current) {
    const LptBus previous = previousBus;
    previousBus = current;

    const LptBus changed = {
        .raw = (uint16_t) (previous.raw ^ current.raw),
    };

    if (handle_control_port_activity(previous, current, changed)) {
        return;
    }

    if (changed.data || changed.strobe) {
        audio_output_stereo_on_1(current);
        mark_mode_activity();
        return;
    }
}

static void lpt_handle_dss(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    bool selectInFall = previous.selectIn && !current.selectIn;

    if (selectInFall) {
        dss_buffer_write(current.data);
        mark_mode_activity();
    }
}

static void lpt_handle_tandy(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    bool writeFall = previous.autoFeed && !current.autoFeed;

    if (writeFall) {
        tandy_out(tandyChip, 0, current.data);
        mark_mode_activity();
    }
}

static void lpt_handle_cms(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    bool firstCmsChipWrite = previous.autoFeed && !current.autoFeed;
    bool secondCmsChipWrite = previous.selectIn && !current.selectIn;

    if (firstCmsChipWrite) {
        const uint16_t address = current.strobe ? 0x00u : 0x01u;

        cms_out(cmsChip, address, current.data);
        mark_mode_activity();
    }

    if (secondCmsChipWrite) {
        const uint16_t address = current.strobe ? 0x02u : 0x03u;

        cms_out(cmsChip, address, current.data);
        mark_mode_activity();
    }
}

static void lpt_handle_opl2(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    bool autoFeedFall = previous.autoFeed && !current.autoFeed;

    if (!autoFeedFall) {
        return;
    }

    if (current.strobe) {
        OPL_Pico_WriteRegister(oplLatchedAddress, current.data);
    } else {
        oplLatchedAddress = current.data;
    }
}

static void lpt_set_mode(const LptMode mode) {
    currentLptMode = mode;
    requestedAudioMode = mode;
    modeScores = (ModeScore) {0};
    detectorEventCount = 0;
    sawOplAddress = false;
    sawOplData = false;
    sawFirstCmsChip = false;
    sawSecondCmsChip = false;
    mark_mode_activity();
    __sev();

    switch (mode) {
        case LPT_MODE_COVOX:
            lptHandler = lpt_handle_covox;
            break;

        case LPT_MODE_STEREO_ON_1:
            lptHandler = lpt_handle_stereo_on_1;
            break;

        case LPT_MODE_DSS:
            lptHandler = lpt_handle_dss;
            dss_status_update();
            break;

        case LPT_MODE_OPL2LPT:
            OPL_Pico_Reset();
            lptHandler = lpt_handle_opl2;
            break;

        case LPT_MODE_TANDY2LPT:
            tandy_reset(tandyChip);
            lptHandler = lpt_handle_tandy;
            break;

        case LPT_MODE_CMS2LPT:
            cms_reset(cmsChip);
            lptHandler = lpt_handle_cms;
            break;

        default:
            lptHandler = lpt_handle_unknown;
            dss_status_disable();
            break;
    }
}

static void lpt_update_idle_mode(void) {
    const LptMode mode = currentLptMode;

    if (mode != LPT_MODE_STEREO_ON_1 && mode != LPT_MODE_DSS) {
        return;
    }

    if ((uint32_t)(time_us_32() - lastModeActivityAtUs) >= MODE_FALLBACK_US) {
        lpt_set_mode(LPT_MODE_COVOX);
    }
}

int main() {
    hw_set_bits(&vreg_and_chip_reset_hw->vreg, VREG_AND_CHIP_RESET_VREG_VSEL_BITS);
    busy_wait_us(50);
    set_sys_clock_hz(400 * MHZ, true);
    busy_wait_us(50);

    gpio_set_function(AUDIO_LEFT_PIN, GPIO_FUNC_PWM);
    gpio_set_function(AUDIO_RIGHT_PIN, GPIO_FUNC_PWM);
    gpio_init(DSS_BUSY_PIN);
    gpio_init(DSS_ACK_PIN);
    dss_status_disable();

    audio_pwm_slice = pwm_gpio_to_slice_num(AUDIO_LEFT_PIN);
    pwm_channel_left = pwm_gpio_to_channel(AUDIO_LEFT_PIN);
    pwm_channel_right = pwm_gpio_to_channel(AUDIO_RIGHT_PIN);

    pwm_config config = pwm_get_default_config();
    pwm_config_set_clkdiv(&config, 1.0f);
    pwm_config_set_wrap(&config, 2047);

    pwm_init(audio_pwm_slice, &config, true);
    audio_output_left_8bit(128);
    audio_output_right_8bit(128);

    tandyChip = tandy_create(TANDY_SAMPLE_RATE);
    cmsChip = cms_create(CMS_SAMPLE_RATE);
    OPL_Pico_Init(0x388);

    multicore_reset_core1();
    lpt_set_mode(LPT_MODE_UNKNOWN);

    PIO pio = pio0;
    uint sm = pio_claim_unused_sm(pio, true);
    uint offset = pio_add_program(pio, &lpt_bus_program);
    lpt_bus_program_init(pio, sm, offset);

    while (true) {
        lpt_update_idle_mode();
        apply_audio_core_mode(requestedAudioMode);
        tight_loop_contents();
    }
}




