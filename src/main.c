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

#define DSS_FIFO_SIZE 16u
#define DSS_FIFO_MASK (DSS_FIFO_SIZE - 1u)

typedef enum {
    LPT_MODE_UNKNOWN,
    LPT_MODE_COVOX,
    LPT_MODE_STEREO_ON_1,
    LPT_MODE_DSS,
    LPT_MODE_OPL2LPT,
    LPT_MODE_TND2LPT,
    LPT_MODE_CMS2LPT,
} LptMode;

typedef struct {
    int covox;
    int stereo;
    int dss;
    int opl2;
    int cms;
    int tnd;
} ModeScore;

static volatile LptMode currentMode = LPT_MODE_UNKNOWN;
static volatile LptMode requestedCoreMode = LPT_MODE_UNKNOWN;
static ModeScore modeScore;

static volatile uint8_t pcmLeft = 128;
static volatile uint8_t pcmRight = 128;
static uint16_t oplLatchedAddress;
static uint32_t modeEvents;
static volatile uint32_t lastModeActivityUs;
static volatile bool core1StopRequested;
static volatile bool core1Stopped = true;
static volatile uint32_t dssFifoHead;
static volatile uint32_t dssFifoTail;
static uint8_t dssFifo[DSS_FIFO_SIZE];
static bool stereoPairPending;
static uint8_t stereoFirstSample;
static bool sawOplAddress;
static bool sawOplData;
static bool sawCmsChip0;
static bool sawCmsChip1;

static uint audio_pwm_slice;
static uint pwm_channel_left;
static uint pwm_channel_right;
static LptMode activeCoreMode = LPT_MODE_UNKNOWN;
static bool core1Running;
static Tandy *tandyChip;
static Cms *cmsChip;

static void lpt_set_mode(LptMode mode);

static inline void mark_mode_activity(void) {
    lastModeActivityUs = time_us_32();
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
    pwm_set_chan_level(audio_pwm_slice, pwm_channel_left,  left_sample);
    pwm_set_chan_level(audio_pwm_slice, pwm_channel_right, right_sample);
}

// Covox, DSS, Stereo-on-1
static inline void audio_output_8bit(const uint8_t left_sample, const uint8_t right_sample) {
    // Сдвиг влево на 3 бита (умножение на 8) масштабирует 0..255 в 0..2020.
    // Звук идеально растягивается на весь 11-битный диапазон ШИМ.
    audio_output((uint16_t) left_sample << 3, (uint16_t) right_sample << 3);
}

// CMS/OPL2/OPL3/SN
static inline void audio_output_16bit(const int16_t left_sample, const int16_t right_sample) {
    // Физика приведения к 11 битам:
    // Шаг 1: Добавляем 32768, чтобы перевести диапазон в беззнаковый (0..65535)
    // Шаг 2: Сдвигаем вправо на 5 бит (деление на 32), чтобы сжать 65536 градаций в наши 2048 (11 бит)
    audio_output((uint16_t)(left_sample  + 32768) >> 5, (uint16_t)(right_sample  + 32768) >> 5);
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

static inline void pcm_set_mono(const uint8_t sample) {
    pcmLeft = sample;
    pcmRight = sample;
    audio_output_8bit(sample, sample);
}

static inline void pcm_set_stereo_on_1(const LptBus current) {
    if (current.strobe) {
        pcmRight = current.data;
    } else {
        pcmLeft = current.data;
    }

    audio_output_8bit(pcmLeft, pcmRight);
}

static inline void stereo_begin_pair(const uint8_t sample) {
    stereoFirstSample = sample;
    stereoPairPending = true;
}

static bool stereo_complete_pair_if_ready(const LptBus current, const LptBus changed) {
    if (!stereoPairPending || !changed.data) {
        return false;
    }

    if (current.strobe) {
        pcmLeft = current.data;
        pcmRight = stereoFirstSample;
    } else {
        pcmLeft = stereoFirstSample;
        pcmRight = current.data;
    }

    audio_output_8bit(pcmLeft, pcmRight);
    stereoPairPending = false;
    mark_mode_activity();

    return true;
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
    const bool full = (dssFifoHead - dssFifoTail) >= DSS_FIFO_SIZE;

    dss_status_set_pin(DSS_BUSY_PIN, full);
    dss_status_set_pin(DSS_ACK_PIN, full);
}

static bool dss_fifo_push(const uint8_t sample) {
    const uint32_t head = dssFifoHead;
    const uint32_t tail = dssFifoTail;

    if ((head - tail) >= DSS_FIFO_SIZE) {
        dss_status_update();
        return false;
    }

    dssFifo[head & DSS_FIFO_MASK] = sample;
    __dmb();
    dssFifoHead = head + 1;
    dss_status_update();
    __sev();

    return true;
}

static bool dss_fifo_pop(uint8_t *sample) {
    const uint32_t tail = dssFifoTail;

    if (tail == dssFifoHead) {
        return false;
    }

    *sample = dssFifo[tail & DSS_FIFO_MASK];
    dssFifoTail = tail + 1;
    dss_status_update();

    return true;
}

static inline bool dss_fifo_is_empty(void) {
    return dssFifoTail == dssFifoHead;
}

static void dss_fifo_clear(void) {
    dssFifoTail = dssFifoHead;
    dss_status_update();
}

static void opl_sample(int16_t *left, int16_t *right) {
    int32_t sample = 0;

    OPL_Pico_simple(&sample, 1);

    *left = clamp16(sample);
    *right = clamp16(sample);
}

static void tandy_sample_out(Tandy *tandy, int16_t *left, int16_t *right) {
    int32_t output[2] = {0, 0};

    tandy_sample(tandy, output);

    *left = clamp16(output[0]);
    *right = clamp16(output[1]);
}

static void cms_sample_out(Cms *cms, int16_t *left, int16_t *right) {
    int32_t output[2] = {0, 0};

    cms_sample(cms, output);

    *left = clamp16(output[0]);
    *right = clamp16(output[1]);
}

// OPL2 runs on Core 1 while the active mode is LPT_MODE_OPL2LPT.
[[noreturn]] void opl2_core() {
    core1Stopped = false;

    uint64_t nextSampleAt = time_us_64();
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        if (core1StopRequested) {
            core1Stopped = true;
            while (true) {
                __wfe();
            }
        }

        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(OPL_SAMPLE_RATE, &samplePeriodAccumulator);

        int16_t left = 0;
        int16_t right = 0;

        opl_sample(&left, &right);
        audio_output_16bit(left, right);
    }
}

// Tandy is written by Core 0 and sampled by Core 1, like a real PSG.
[[noreturn]] void tandy_core() {
    core1Stopped = false;

    uint64_t nextSampleAt = time_us_64();
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        if (core1StopRequested) {
            core1Stopped = true;
            while (true) {
                __wfe();
            }
        }

        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(TANDY_SAMPLE_RATE, &samplePeriodAccumulator);

        int16_t left = 0;
        int16_t right = 0;

        tandy_sample_out(tandyChip, &left, &right);
        audio_output_16bit(left, right);
    }
}

// CMS is written by Core 0 and sampled by Core 1, like a real PSG.
[[noreturn]] void cms_core() {
    core1Stopped = false;

    uint64_t nextSampleAt = time_us_64();
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        if (core1StopRequested) {
            core1Stopped = true;
            while (true) {
                __wfe();
            }
        }

        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(CMS_SAMPLE_RATE, &samplePeriodAccumulator);

        int16_t left = 0;
        int16_t right = 0;

        cms_sample_out(cmsChip, &left, &right);
        audio_output_16bit(left, right);
    }
}

// DSS owns Core 1 while the active mode is LPT_MODE_DSS.
[[noreturn]] void dss_core() {
    core1Stopped = false;

    uint8_t sample = 128;
    uint64_t nextSampleAt = time_us_64();
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        if (core1StopRequested) {
            dss_fifo_clear();
            core1Stopped = true;
            while (true) {
                __wfe();
            }
        }

        if (dss_fifo_is_empty()) {
            __wfe();
            nextSampleAt = time_us_64();
            samplePeriodAccumulator = 0;
            continue;
        }

        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(DSS_SAMPLE_RATE, &samplePeriodAccumulator);

        (void)dss_fifo_pop(&sample);
        audio_output_8bit(sample, sample);
    }
}

static void core1_stop(void) {
    if (!core1Running) {
        return;
    }

    core1StopRequested = true;
    __sev();

    const absolute_time_t deadline = make_timeout_time_us(5000);
    while (!core1Stopped && !time_reached(deadline)) {
        tight_loop_contents();
    }

    multicore_reset_core1();
    core1StopRequested = false;
    core1Stopped = true;
    core1Running = false;
}

static void core1_apply_mode(const LptMode mode) {
    if (mode == activeCoreMode) {
        return;
    }

    const LptMode previousMode = activeCoreMode;

    core1_stop();
    activeCoreMode = mode;

    if (previousMode == LPT_MODE_DSS && mode != LPT_MODE_DSS) {
        dss_fifo_clear();
        dss_status_disable();
    }

    if (mode == LPT_MODE_OPL2LPT) {
        core1StopRequested = false;
        core1Stopped = false;
        multicore_launch_core1(opl2_core);
        core1Running = true;
    } else if (mode == LPT_MODE_DSS) {
        core1StopRequested = false;
        core1Stopped = false;
        multicore_launch_core1(dss_core);
        core1Running = true;
    } else if (mode == LPT_MODE_TND2LPT) {
        core1StopRequested = false;
        core1Stopped = false;
        multicore_launch_core1(tandy_core);
        core1Running = true;
    } else if (mode == LPT_MODE_CMS2LPT) {
        core1StopRequested = false;
        core1Stopped = false;
        multicore_launch_core1(cms_core);
        core1Running = true;
    }
}

static void lpt_update_mode(void) {
    modeEvents++;

    if (modeScore.dss >= 12) {
        lpt_set_mode(LPT_MODE_DSS);
        return;
    }

    if (modeScore.cms >= 16) {
        lpt_set_mode(LPT_MODE_CMS2LPT);
        return;
    }

    if (modeScore.opl2 >= 12) {
        lpt_set_mode(LPT_MODE_OPL2LPT);
        return;
    }

    if (modeScore.tnd >= 16) {
        lpt_set_mode(LPT_MODE_TND2LPT);
        return;
    }

    if (modeScore.stereo >= 12) {
        lpt_set_mode(LPT_MODE_STEREO_ON_1);
        return;
    }

    if (modeEvents < 32) {
        return;
    }

    if (modeScore.covox >= modeScore.stereo) {
        lpt_set_mode(LPT_MODE_COVOX);
    } else {
        lpt_set_mode(LPT_MODE_STEREO_ON_1);
    }
}

static inline bool dss_detected(const LptBus previous, const LptBus current) {
    return current.init && previous.selectIn && !current.selectIn;
}

static bool lpt_score_control_write(const LptBus previous, const LptBus current, const LptBus changed) {
    const bool chip0Write = previous.autoFeed && !current.autoFeed;
    const bool chip1Write = previous.selectIn && !current.selectIn;

    if (dss_detected(previous, current)) {
        dss_fifo_push(current.data);
        modeScore.dss += 12;
        mark_mode_activity();
        lpt_set_mode(LPT_MODE_DSS);
        return true;
    }

    if (chip1Write) {
        sawCmsChip1 = true;
        mark_mode_activity();
    }

    if (chip0Write) {
        if (sawCmsChip1 || changed.selectIn) {
            sawCmsChip0 = true;
            mark_mode_activity();
        } else {
            if (current.strobe) {
                sawOplData = true;
            } else {
                sawOplAddress = true;
            }

            if (sawOplAddress && sawOplData) {
                modeScore.opl2 += 8;
            } else {
                modeScore.tnd += 1;
            }

            mark_mode_activity();
        }
    }

    if (sawCmsChip0 && sawCmsChip1) {
        modeScore.cms += 8;
    }

    if (!chip0Write && !chip1Write) {
        return false;
    }

    lpt_update_mode();
    return true;
}

static void lpt_handle_unknown(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    LptBus changed = {
        .raw = (uint16_t) (previous.raw ^ current.raw),
    };

    if (lpt_score_control_write(previous, current, changed)) {
        return;
    }

    const bool controlQuiet = !changed.init && !changed.selectIn && !changed.autoFeed;

    if (controlQuiet && previous.strobe && !current.strobe) {
        stereo_begin_pair(current.data);
        modeScore.stereo += 12;
        mark_mode_activity();
        lpt_set_mode(LPT_MODE_STEREO_ON_1);
        return;
    }

    if (controlQuiet && stereo_complete_pair_if_ready(current, changed)) {
        modeScore.stereo += 4;
        lpt_update_mode();
        return;
    }

    if (changed.data) {
        pcm_set_mono(current.data);
        modeScore.covox++;
        mark_mode_activity();
    }

    lpt_update_mode();
}

static void lpt_handle_covox(const LptBus current) {
    const LptBus previous = previousBus;
    previousBus = current;

    const LptBus changed = {
        .raw = (uint16_t) (previous.raw ^ current.raw),
    };

    if (lpt_score_control_write(previous, current, changed)) {
        return;
    }

    if (previous.strobe && !current.strobe) {
        lpt_set_mode(LPT_MODE_STEREO_ON_1);
        stereo_begin_pair(current.data);
        mark_mode_activity();
        return;
    }

    if (stereo_complete_pair_if_ready(current, changed)) {
        lpt_set_mode(LPT_MODE_STEREO_ON_1);
        return;
    }

    if (changed.data) {
        pcm_set_mono(current.data);
        mark_mode_activity();
    }
}

static void lpt_handle_stereo_on_1(const LptBus current) {
    const LptBus previous = previousBus;
    previousBus = current;

    const LptBus changed = {
        .raw = (uint16_t) (previous.raw ^ current.raw),
    };

    if (lpt_score_control_write(previous, current, changed)) {
        return;
    }

    if (previous.strobe && !current.strobe) {
        stereo_begin_pair(current.data);
        mark_mode_activity();
        return;
    }

    if (stereo_complete_pair_if_ready(current, changed)) {
        return;
    }
}

static void lpt_handle_dss(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    bool selectInFall = previous.selectIn && !current.selectIn;

    if (selectInFall) {
        dss_fifo_push(current.data);
        mark_mode_activity();
    }
}

static void lpt_handle_tnd(LptBus current) {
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

    bool chip0Write = previous.autoFeed && !current.autoFeed;
    bool chip1Write = previous.selectIn && !current.selectIn;

    if (chip0Write) {
        const uint16_t address = current.strobe ? 0x00u : 0x01u;

        cms_out(cmsChip, address, current.data);
        mark_mode_activity();
    }

    if (chip1Write) {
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
    currentMode = mode;
    requestedCoreMode = mode;
    modeScore = (ModeScore) {0};
    modeEvents = 0;
    if (mode != LPT_MODE_STEREO_ON_1) {
        stereoPairPending = false;
    }
    sawOplAddress = false;
    sawOplData = false;
    sawCmsChip0 = false;
    sawCmsChip1 = false;
    mark_mode_activity();
    __sev();

    switch (mode) {
        case LPT_MODE_COVOX:
            lptHandler = lpt_handle_covox;
            // audio_set_backend(AUDIO_BACKEND_COVOX);
            break;

        case LPT_MODE_STEREO_ON_1:
            lptHandler = lpt_handle_stereo_on_1;
            // audio_set_backend(AUDIO_BACKEND_STEREO_ON_1);
            break;

        case LPT_MODE_DSS:
            lptHandler = lpt_handle_dss;
            dss_status_update();
            // audio_set_backend(AUDIO_BACKEND_DSS);
            break;

        case LPT_MODE_OPL2LPT:
            OPL_Pico_Reset();
            lptHandler = lpt_handle_opl2;
            // audio_set_backend(AUDIO_BACKEND_OPL2);
            break;

        case LPT_MODE_TND2LPT:
            tandy_reset(tandyChip);
            lptHandler = lpt_handle_tnd;
            // audio_set_backend(AUDIO_BACKEND_TND);
            break;

        case LPT_MODE_CMS2LPT:
            cms_reset(cmsChip);
            lptHandler = lpt_handle_cms;
            // audio_set_backend(AUDIO_BACKEND_CMS);
            break;

        default:
            lptHandler = lpt_handle_unknown;
            dss_status_disable();
            // audio_set_backend(AUDIO_BACKEND_COVOX);
            break;
    }
}

static void lpt_update_idle_mode(void) {
    const LptMode mode = currentMode;

    if (mode != LPT_MODE_STEREO_ON_1 && mode != LPT_MODE_DSS) {
        return;
    }

    if ((uint32_t)(time_us_32() - lastModeActivityUs) >= MODE_FALLBACK_US) {
        lpt_set_mode(LPT_MODE_COVOX);
    }
}

// Вся обработка шины LPT идет на Core 0
int main() {
    hw_set_bits(&vreg_and_chip_reset_hw->vreg, VREG_AND_CHIP_RESET_VREG_VSEL_BITS);
    busy_wait_us(50);
    set_sys_clock_hz(400 * MHZ, true);
    busy_wait_us(50);

    // 3. Настройка звуковых пинов ШИМ
    gpio_set_function(AUDIO_LEFT_PIN, GPIO_FUNC_PWM);
    gpio_set_function(AUDIO_RIGHT_PIN, GPIO_FUNC_PWM);
    gpio_init(DSS_BUSY_PIN);
    gpio_init(DSS_ACK_PIN);
    dss_status_disable();

    audio_pwm_slice = pwm_gpio_to_slice_num(AUDIO_LEFT_PIN); // GPIO 14 и 15 сидят на одном слайсе
    pwm_channel_left = pwm_gpio_to_channel(AUDIO_LEFT_PIN);
    pwm_channel_right = pwm_gpio_to_channel(AUDIO_RIGHT_PIN);

    pwm_config config = pwm_get_default_config();
    pwm_config_set_clkdiv(&config, 1.0f); // Тактование напрямую от процессора

    // Для 11 бит лучше слегка усилить фильтрацию. Замените конденсатор 10 нФ на 22 нФ (частота среза упадет до ~7.2 кГц, что для ретро-звука абсолютно нормально, но несущая 195 кГц срежется гораздо сильнее).
    pwm_config_set_wrap(&config, 2047); // Разрядность 11 бит (0-2047) Частота несущей опускается до 195 кГц.


    pwm_init(audio_pwm_slice, &config, true);
    audio_output_8bit(128, 128);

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
        core1_apply_mode(requestedCoreMode);
        tight_loop_contents();
    }
}
