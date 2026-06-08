#include <hardware/clocks.h>
#include <hardware/pwm.h>
#include <hardware/gpio.h>
#include <pico/multicore.h>
#include "hardware/structs/vreg_and_chip_reset.h"

#include "lpt.pio.h"
#include "cms/cms.h"
#include "tandy/tandy.h"

#define AUDIO_LEFT_PIN 14
#define AUDIO_RIGHT_PIN 15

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

LptMode currentMode;
ModeScore modeScore;

static uint audio_pwm_slice;
static uint pwm_channel_left;
static uint pwm_channel_right;

// Вся генерация звука происходит на Core 0 или его прерываниях
[[noreturn]] void sound_core() {
    Tandy *tandy = tandy_create(44100);
    Cms *cms = cms_create(44100);

    while (true) {
        int32_t sample[2] = {0, 0};
        tandy_sample(tandy, sample);
        cms_sample(cms, sample);

        __wfe();
        tight_loop_contents();
    }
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


static void lpt_handle_unknown(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    LptBus changed = {
        .raw = (uint8_t) (previous.raw ^ current.raw),
    };

    if (changed.data) {
        // covox_set(current.data);
        modeScore.covox++;
    }

    if (previous.selectIn && !current.selectIn) {
        modeScore.cms += 8;
    }

    if (previous.autoFeed && !current.autoFeed) {
        if (current.strobe || !current.strobe) {
            modeScore.opl2 += 2;
            modeScore.tnd += 1;
        }
    }

    if ((current.init == 1) && (current.selectIn == 0)) {
        modeScore.dss += 4;
    }

    // lpt_update_mode();
}

static void lpt_handle_covox(const LptBus current) {
    const LptBus previous = previousBus;
    previousBus = current;

    const LptBus changed = {
        .raw = (uint8_t) (previous.raw ^ current.raw),
    };

    if (changed.data) {
        // covox_set(current.data);
    }
}

static void lpt_handle_dss(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    bool strobeFall = previous.strobe && !current.strobe;

    if (strobeFall) {
        // dss_write(current.data);
    }

    // dss_update_handshake();
}

static void lpt_handle_tnd(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    bool writeFall = previous.autoFeed && !current.autoFeed;

    if (writeFall) {
        // sn76489_write(current.data);
    }
}

static void lpt_handle_cms(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    bool chip0Write = previous.autoFeed && !current.autoFeed;
    bool chip1Write = previous.selectIn && !current.selectIn;

    if (chip0Write) {
        if (current.strobe) {
            // saa1099_write_data(&cms0, current.data);
        } else {
            // saa1099_write_address(&cms0, current.data);
        }
    }

    if (chip1Write) {
        if (current.strobe) {
            // saa1099_write_data(&cms1, current.data);
        } else {
            // saa1099_write_address(&cms1, current.data);
        }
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
        // opl2_write_data(current.data);
    } else {
        // opl2_write_address(current.data);
    }
}

static void lpt_set_mode(const LptMode mode) {
    currentMode = mode;

    switch (mode) {
        case LPT_MODE_COVOX:
            lptHandler = lpt_handle_covox;
            // audio_set_backend(AUDIO_BACKEND_COVOX);
            break;

        case LPT_MODE_DSS:
            lptHandler = lpt_handle_dss;
            // audio_set_backend(AUDIO_BACKEND_DSS);
            break;

        case LPT_MODE_OPL2LPT:
            lptHandler = lpt_handle_opl2;
            // audio_set_backend(AUDIO_BACKEND_OPL2);
            break;

        case LPT_MODE_TND2LPT:
            lptHandler = lpt_handle_tnd;
            // audio_set_backend(AUDIO_BACKEND_TND);
            break;

        case LPT_MODE_CMS2LPT:
            lptHandler = lpt_handle_cms;
            // audio_set_backend(AUDIO_BACKEND_CMS);
            break;

        default:
            lptHandler = lpt_handle_unknown;
            // audio_set_backend(AUDIO_BACKEND_COVOX);
            break;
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

    audio_pwm_slice = pwm_gpio_to_slice_num(AUDIO_LEFT_PIN); // GPIO 14 и 15 сидят на одном слайсе
    pwm_channel_left = pwm_gpio_to_channel(AUDIO_LEFT_PIN);
    pwm_channel_right = pwm_gpio_to_channel(AUDIO_RIGHT_PIN);

    pwm_config config = pwm_get_default_config();
    pwm_config_set_clkdiv(&config, 1.0f); // Тактование напрямую от процессора

    // Для 11 бит лучше слегка усилить фильтрацию. Замените конденсатор 10 нФ на 22 нФ (частота среза упадет до ~7.2 кГц, что для ретро-звука абсолютно нормально, но несущая 195 кГц срежется гораздо сильнее).
    pwm_config_set_wrap(&config, 2047); // Разрядность 11 бит (0-2047) Частота несущей опускается до 195 кГц.


    pwm_init(audio_pwm_slice, &config, true);

    multicore_launch_core1(sound_core);
}
