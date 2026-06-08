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
#include "dss/dss.h"

#define AUDIO_LEFT_PIN 14
#define AUDIO_RIGHT_PIN 15
#define DSS_BUSY_PIN 12
#define DSS_ACK_PIN 13
#define OPL_SAMPLE_RATE PICO_SOUND_SAMPLE_FREQ
#define TANDY_SAMPLE_RATE PICO_SOUND_SAMPLE_FREQ
#define CMS_SAMPLE_RATE PICO_SOUND_SAMPLE_FREQ
#define MODE_FALLBACK_US 500000u
#define HOT_CALLER __attribute__((flatten))

typedef enum {
    LPT_MODE_COVOX,
    LPT_MODE_STEREO_ON_1,
    LPT_MODE_DSS,
    LPT_MODE_OPL2LPT,
    LPT_MODE_TANDY2LPT,
    LPT_MODE_CMS2LPT,
} LptMode;

typedef struct {
    uint32_t sampleRate;
    uint32_t periodUs;
    uint32_t remainderUs;
    uint32_t accumulator;
} AudioSampleClock;

static volatile LptMode currentLptMode = LPT_MODE_COVOX;
static volatile LptMode requestedAudioMode = LPT_MODE_COVOX;

static uint16_t oplLatchedAddress;
static volatile uint32_t lastModeActivityAtUs;

static uint audio_pwm_slice;
static uint pwm_channel_left;
static uint pwm_channel_right;
static LptMode activeAudioCoreMode = LPT_MODE_COVOX;
static bool audioCoreRunning;
static Tandy *tandyChip;
static Cms *cmsChip;
static Dss *dssChip;

static LptHandler modeHandler = lpt_handle_ignore;

static void lpt_set_mode(LptMode mode);

static inline void mark_mode_activity(void) {
    lastModeActivityAtUs = time_us_32();
}

static inline void audio_sample_clock_init(AudioSampleClock *clock, const uint32_t sampleRate) {
    clock->sampleRate = sampleRate;
    clock->periodUs = 1000000u / sampleRate;
    clock->remainderUs = 1000000u % sampleRate;
    clock->accumulator = 0;
}

static inline uint32_t audio_sample_period_us(AudioSampleClock *clock) {
    clock->accumulator += clock->remainderUs;
    uint32_t period = clock->periodUs;

    if (clock->accumulator >= clock->sampleRate) {
        clock->accumulator -= clock->sampleRate;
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

static inline void audio_output_mono_8bit(const uint8_t sample) {
    audio_output_left_8bit(sample);
    audio_output_right_8bit(sample);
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
    const bool full = dss_full(dssChip);

    dss_status_set_pin(DSS_BUSY_PIN, full);
    dss_status_set_pin(DSS_ACK_PIN, full);
}

static void dss_push(const uint8_t data) {
    dss_write(dssChip, data);
    dss_status_update();
    __sev();
}

[[noreturn]] void opl2_core() {
    uint64_t nextSampleAt = time_us_64();
    AudioSampleClock sampleClock;
    audio_sample_clock_init(&sampleClock, OPL_SAMPLE_RATE);

    while (true) {
        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(&sampleClock);

        int32_t sample = 0;

        OPL_Pico_simple(&sample, 1);
        audio_output_16bit(clamp16(sample), clamp16(sample));
    }
}

[[noreturn]] void HOT_CALLER tandy_core() {
    uint64_t nextSampleAt = time_us_64();
    AudioSampleClock sampleClock;
    audio_sample_clock_init(&sampleClock, TANDY_SAMPLE_RATE);

    while (true) {
        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(&sampleClock);

        int32_t output[2] = {0, 0};

        tandy_sample(tandyChip, output);
        audio_output_16bit(clamp16(output[0]), clamp16(output[1]));
    }
}

[[noreturn]] void HOT_CALLER cms_core() {
    uint64_t nextSampleAt = time_us_64();
    AudioSampleClock sampleClock;
    audio_sample_clock_init(&sampleClock, CMS_SAMPLE_RATE);

    while (true) {
        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(&sampleClock);

        int32_t output[2] = {0, 0};

        cms_sample(cmsChip, output);
        audio_output_16bit(clamp16(output[0]), clamp16(output[1]));
    }
}

[[noreturn]] void dss_core() {
    uint64_t nextSampleAt = time_us_64();
    AudioSampleClock sampleClock;
    audio_sample_clock_init(&sampleClock, DSS_SAMPLE_RATE);

    while (true) {
        if (dss_empty(dssChip)) {
            __wfe();
            nextSampleAt = time_us_64();
            sampleClock.accumulator = 0;
            continue;
        }

        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(&sampleClock);

        uint8_t sample;
        dss_sample(dssChip, &sample);
        audio_output_mono_8bit(sample);
        dss_status_update();
    }
}

static void stop_audio_core(void) {
    if (!audioCoreRunning) {
        return;
    }

    multicore_reset_core1();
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
        dss_reset(dssChip);
        dss_status_disable();
    }

    switch (mode) {
        case LPT_MODE_OPL2LPT:
            multicore_launch_core1(opl2_core);
            audioCoreRunning = true;
            break;

        case LPT_MODE_DSS:
            multicore_launch_core1(dss_core);
            audioCoreRunning = true;
            break;

        case LPT_MODE_TANDY2LPT:
            multicore_launch_core1(tandy_core);
            audioCoreRunning = true;
            break;

        case LPT_MODE_CMS2LPT:
            multicore_launch_core1(cms_core);
            audioCoreRunning = true;
            break;

        case LPT_MODE_COVOX:
        case LPT_MODE_STEREO_ON_1:
            break;
    }
}

static void lpt_handle_covox(const LptBus current) {
    const LptBus previous = previousBus;
    previousBus = current;

    const LptBus changed = {
        .raw = (uint16_t) (previous.raw ^ current.raw),
    };

    const bool disneySoundSourceWrite = current.init && previous.selectIn && !current.selectIn;
    const bool stereoOn1Write = changed.strobe && !changed.init && !changed.selectIn && !changed.autoFeed;

    if (disneySoundSourceWrite) {
        lpt_set_mode(LPT_MODE_DSS);
        dss_push(current.data);
        mark_mode_activity();
        return;
    }

    if (stereoOn1Write) {
        lpt_set_mode(LPT_MODE_STEREO_ON_1);
        audio_output_stereo_on_1(current);
        mark_mode_activity();
        return;
    }

    if (changed.data) {
        audio_output_mono_8bit(current.data);
        mark_mode_activity();
    }
}

static void lpt_handle_stereo_on_1(const LptBus current) {
    const LptBus previous = previousBus;
    previousBus = current;

    const LptBus changed = {
        .raw = (uint16_t) (previous.raw ^ current.raw),
    };

    const bool outputChanged = changed.data || changed.strobe;

    if (outputChanged) {
        audio_output_stereo_on_1(current);
        mark_mode_activity();
    }
}

static void lpt_handle_dss(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    const bool selectInFall = previous.selectIn && !current.selectIn;

    if (selectInFall) {
        dss_push(current.data);
        mark_mode_activity();
    }
}

static void HOT_CALLER lpt_handle_tandy(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    const bool writeFall = previous.autoFeed && !current.autoFeed;

    if (writeFall) {
        tandy_out(tandyChip, 0, current.data);
        mark_mode_activity();
    }
}

static void HOT_CALLER lpt_handle_cms(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    const bool firstCmsChipWrite = previous.autoFeed && !current.autoFeed;
    const bool secondCmsChipWrite = previous.selectIn && !current.selectIn;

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

    const bool autoFeedFall = previous.autoFeed && !current.autoFeed;

    if (!autoFeedFall) {
        return;
    }

    if (current.strobe) {
        OPL_Pico_WriteRegister(oplLatchedAddress, current.data);
    } else {
        oplLatchedAddress = current.data;
    }

    mark_mode_activity();
}

static void lpt_set_mode(const LptMode mode) {
    currentLptMode = mode;
    requestedAudioMode = mode;
    mark_mode_activity();
    __sev();

    switch (mode) {
        case LPT_MODE_STEREO_ON_1:
            modeHandler = lpt_handle_stereo_on_1;
            break;

        case LPT_MODE_DSS:
            modeHandler = lpt_handle_dss;
            dss_status_update();
            break;

        case LPT_MODE_OPL2LPT:
            OPL_Pico_Reset();
            modeHandler = lpt_handle_opl2;
            break;

        case LPT_MODE_TANDY2LPT:
            tandy_reset(tandyChip);
            modeHandler = lpt_handle_tandy;
            break;

        case LPT_MODE_CMS2LPT:
            cms_reset(cmsChip);
            modeHandler = lpt_handle_cms;
            break;

        case LPT_MODE_COVOX:
        default:
            modeHandler = lpt_handle_covox;
            break;
    }
}

// Host command channel: raw bus 000 DE AD BE EF, then mode byte C/O/T/G.
static const uint16_t commandSignature[] = {0x000u, 0x0DEu, 0x0ADu, 0x0BEu, 0x0EFu};

static void lpt_apply_command(const uint8_t id) {
    switch (id & 0xDFu) {
        case 'C': lpt_set_mode(LPT_MODE_COVOX);     break;
        case 'O': lpt_set_mode(LPT_MODE_OPL2LPT);   break;
        case 'T': lpt_set_mode(LPT_MODE_TANDY2LPT); break;
        case 'G': lpt_set_mode(LPT_MODE_CMS2LPT);   break;
        default: break;
    }
}

static bool lpt_consume_command(const LptBus bus) {
    static uint8_t matched;

    if (matched == sizeof commandSignature / sizeof commandSignature[0]) {
        matched = 0;
        lpt_apply_command((uint8_t) bus.data);
        return true;
    }

    if (bus.raw == commandSignature[matched]) {
        matched++;
        return true;
    }

    if (bus.raw == commandSignature[0]) {
        matched = 1;
        return true;
    }

    matched = 0;
    return false;
}

static void lpt_dispatch(const LptBus bus) {
    if (lpt_consume_command(bus)) {
        return;
    }

    modeHandler(bus);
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

    audio_pwm_slice = pwm_gpio_to_slice_num(AUDIO_LEFT_PIN);
    pwm_channel_left = pwm_gpio_to_channel(AUDIO_LEFT_PIN);
    pwm_channel_right = pwm_gpio_to_channel(AUDIO_RIGHT_PIN);

    pwm_config config = pwm_get_default_config();
    pwm_config_set_clkdiv(&config, 1.0f);
    pwm_config_set_wrap(&config, 2047);

    pwm_init(audio_pwm_slice, &config, true);

    dssChip = dss_init();
    dss_status_disable();
    audio_output_mono_8bit(128);

    tandyChip = tandy_init(TANDY_SAMPLE_RATE);
    cmsChip = cms_init(CMS_SAMPLE_RATE);
    OPL_Pico_Init(0x388);

    multicore_reset_core1();
    lpt_set_mode(LPT_MODE_COVOX);
    lptHandler = lpt_dispatch;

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




