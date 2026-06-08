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
#include "covox/covox.h"
#include "dss/dss.h"

#define AUDIO_LEFT_PIN 14
#define AUDIO_RIGHT_PIN 15
#define DSS_BUSY_PIN 12
#define DSS_ACK_PIN 13
#define OPL_SAMPLE_RATE PICO_SOUND_SAMPLE_FREQ
#define TANDY_SAMPLE_RATE PICO_SOUND_SAMPLE_FREQ
#define CMS_SAMPLE_RATE PICO_SOUND_SAMPLE_FREQ
#define MODE_FALLBACK_US 500000u
// Locked OPL2/Tandy/CMS re-arm detection only after this much port silence. Long
// enough to ride out quiet passages in a game's music, short enough to pick up the
// next card once the current program exits. Tune here if a game with long silences
// gets dropped mid-session.
#define MODE_RELOCK_US 5000000u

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
static Covox *covoxChip;
static Dss *dssChip;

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

static inline void audio_output_8bit(const uint8_t left_sample, const uint8_t right_sample) {
    audio_output((uint16_t) left_sample << 3, (uint16_t) right_sample << 3);
}

static inline void covox_flush(void) {
    uint8_t levels[2];

    covox_sample(covoxChip, levels);
    audio_output_8bit(levels[0], levels[1]);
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
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(OPL_SAMPLE_RATE, &samplePeriodAccumulator);

        int32_t sample = 0;

        OPL_Pico_simple(&sample, 1);
        audio_output_16bit(clamp16(sample), clamp16(sample));
    }
}

[[noreturn]] void tandy_core() {
    uint64_t nextSampleAt = time_us_64();
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(TANDY_SAMPLE_RATE, &samplePeriodAccumulator);

        int32_t output[2] = {0, 0};

        tandy_sample(tandyChip, output);
        audio_output_16bit(clamp16(output[0]), clamp16(output[1]));
    }
}

[[noreturn]] void cms_core() {
    uint64_t nextSampleAt = time_us_64();
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(CMS_SAMPLE_RATE, &samplePeriodAccumulator);

        int32_t output[2] = {0, 0};

        cms_sample(cmsChip, output);
        audio_output_16bit(clamp16(output[0]), clamp16(output[1]));
    }
}

[[noreturn]] void dss_core() {
    uint64_t nextSampleAt = time_us_64();
    uint32_t samplePeriodAccumulator = 0;

    while (true) {
        if (dss_empty(dssChip)) {
            __wfe();
            nextSampleAt = time_us_64();
            samplePeriodAccumulator = 0;
            continue;
        }

        busy_wait_until(from_us_since_boot(nextSampleAt));
        nextSampleAt += audio_sample_period_us(DSS_SAMPLE_RATE, &samplePeriodAccumulator);

        uint8_t sample;
        dss_sample(dssChip, &sample);
        audio_output_8bit(sample, sample);
        dss_status_update();
    }
}

static void stop_audio_core(void) {
    if (!audioCoreRunning) {
        return;
    }

    // multicore_reset_core1() is a hardware PSM reset, so it stops core1
    // unconditionally. The audio loops hold no spinlocks, so there is no
    // need for a cooperative stop handshake before pulling the plug.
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

    void (*core_fn)(void) = NULL;

    switch (mode) {
        case LPT_MODE_OPL2LPT:   core_fn = opl2_core;  break;
        case LPT_MODE_DSS:       core_fn = dss_core;   break;
        case LPT_MODE_TANDY2LPT: core_fn = tandy_core; break;
        case LPT_MODE_CMS2LPT:   core_fn = cms_core;   break;
        default: break; // COVOX / STEREO_ON_1 / UNKNOWN play straight from the IRQ, no core 1
    }

    if (core_fn) {
        multicore_launch_core1(core_fn);
        audioCoreRunning = true;
    }
}

// Picks a mode once one protocol has gathered enough evidence. Order matters: the
// most specific / least ambiguous protocols win first, so a card that strobes several
// control lines is not mistaken for one that strobes a subset. A lock threshold is
// roughly "one unambiguous write" (digital cards score in big steps) or a sustained
// run of weaker hints (Tandy scores +1 per write). After enough quiet events with no
// register traffic we settle on a plain data-port DAC (Covox or Stereo-on-1).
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

// Scores the register-style protocols by watching which control line latches data.
// Each digital card strobes a different line, so the strobed line plus a couple of
// state flags is enough to tell them apart. See SOUND2LPT.md for the line mapping.
// Returns true when this edge belonged to a control-port write (data-port DACs such
// as Covox fall through to their own handlers).
static bool handle_control_port_activity(const LptBus previous, const LptBus current, const LptBus changed) {
    const bool autoFeedWrite = previous.autoFeed && !current.autoFeed; // -AUTOFEED falling = latch
    const bool selectInWrite = previous.selectIn && !current.selectIn; // -SELECT-IN falling = latch

    // Disney Sound Source: latches on -SELECT-IN while INIT is held high. Unambiguous,
    // so feed the byte and lock immediately instead of accumulating a score.
    if (current.init && selectInWrite) {
        dss_push(current.data);
        modeScores.dss += 12;
        mark_mode_activity();
        lpt_set_mode(LPT_MODE_DSS);
        return true;
    }

    // A bare -SELECT-IN latch (INIT low) is how CMS addresses its second SAA1099.
    if (selectInWrite) {
        sawSecondCmsChip = true;
        mark_mode_activity();
    }

    if (autoFeedWrite) {
        // CMS drives both -AUTOFEED and -SELECT-IN; once we have seen the second chip
        // (or both lines move together this edge), an -AUTOFEED latch is the first chip.
        if (sawSecondCmsChip || changed.selectIn) {
            sawFirstCmsChip = true;
            mark_mode_activity();
        } else {
            // -AUTOFEED-only latch: OPL2LPT vs Tandy. STROBE/A0 separates the OPL2
            // address phase from its data phase; seeing both phases means OPL2, while
            // a single-phase stream of writes is the Tandy PSG.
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

    // Both SAA1099 chips addressed -> it is really a CMS card.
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
        covox_write_channel(covoxChip, current.data, current.strobe);
        covox_flush();
        modeScores.stereo += 12;
        mark_mode_activity();
        lpt_set_mode(LPT_MODE_STEREO_ON_1);
        return;
    }

    if (changed.data) {
        covox_write_mono(covoxChip, current.data);
        covox_flush();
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
        covox_write_channel(covoxChip, current.data, current.strobe);
        covox_flush();
        mark_mode_activity();
        return;
    }

    if (changed.data) {
        covox_write_mono(covoxChip, current.data);
        covox_flush();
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
        covox_write_channel(covoxChip, current.data, current.strobe);
        covox_flush();
        mark_mode_activity();
        return;
    }
}

static void lpt_handle_dss(LptBus current) {
    LptBus previous = previousBus;
    previousBus = current;

    bool selectInFall = previous.selectIn && !current.selectIn;

    if (selectInFall) {
        dss_push(current.data);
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

    mark_mode_activity();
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
            // lpt_handle_unknown can re-enter lpt_set_mode from the IRQ, so make the
            // handler the last write here: nothing after it can be clobbered if a write
            // arrives mid-switch.
            dss_status_disable();
            lptHandler = lpt_handle_unknown;
            break;
    }
}

static void lpt_update_idle_mode(void) {
    const LptMode mode = currentLptMode;
    const uint32_t idle = (uint32_t)(time_us_32() - lastModeActivityAtUs);

    // Speculative DAC guesses revert quickly to plain mono Covox.
    if (mode == LPT_MODE_STEREO_ON_1 || mode == LPT_MODE_DSS) {
        if (idle >= MODE_FALLBACK_US) {
            lpt_set_mode(LPT_MODE_COVOX);
        }
        return;
    }

    // Register/synth cards (OPL2, Tandy, CMS) hold chip state the program set up once,
    // so they never re-detect while in use. But once locked there is no in-band way to
    // notice a different card taking over (e.g. a Covox program after the synth game
    // exits), so a long silence is our only cue: re-arm detection when the port has
    // been quiet long enough that the program has clearly released it.
    if (mode == LPT_MODE_OPL2LPT || mode == LPT_MODE_TANDY2LPT || mode == LPT_MODE_CMS2LPT) {
        if (idle >= MODE_RELOCK_US) {
            lpt_set_mode(LPT_MODE_UNKNOWN);
        }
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

    covoxChip = covox_create();
    dssChip = dss_create();
    dss_status_disable();
    covox_flush();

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




