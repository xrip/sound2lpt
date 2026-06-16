# sound2lpt

Firmware for a Raspberry Pi Pico (RP2040) that turns the parallel port into a multi-standard retro sound card. It runs in real time, detects which legacy PC sound protocol is being sent through the LPT data bus, and switches the audio core on the fly — no switches, no config files, no reboot.

## What it sounds like

Plug it in and play old DOS games. The firmware recognizes:

| Mode | What it emulates | How it's triggered |
|------|-----------------|-------------------|
| **Covox Mono** | Covox Speech Thing (8-bit DAC) | Default — just send data bytes to the LPT port |
| **Stereo-on-1** | Mono audio split to L/R by Strobe line | Strobe toggling with data changes |
| **DSS** | Disney Sound Source (8-bit PCM) | Init=1 + SelectIn=0 pattern |
| **OPL2LPT** | AdLib / OPL2 FM synthesis | AutoFeed write strobes + Strobe as Address/Data select |
| **Tandy2LPT** | Tandy 3/PCjr SN76496 PSG | AutoFeed falling edge writes |
| **CMS2LPT** | Creative Music System (2x SAA1099) | AutoFeed + SelectIn falling edges for dual-chip addressing |

The mode detection is a state machine running on Core 0. When activity stops for 500 ms in non-default modes, it falls back to Covox mono. You can also force a mode switch through a host command channel: send the 5-byte signature `0x000 0x0DE 0x0AD 0x0BE 0x0EF` followed by a data byte containing `C`, `O`, `T`, or `G` to select Covox, OPL2, Tandy, or CMS respectively.

## Hardware

The firmware targets the RP2040. Here's the wiring:

| RP2040 GPIO | LPT DB25 Pin | Signal | Role |
|-------------|-------------|--------|------|
| GPIO 0-7 | 2-9 | PD0-PD7 | 8-bit data bus (input) |
| GPIO 8 | 1 | Strobe | Mode select / Address strobe / Left-channel select |
| GPIO 9 | 16 | Init | DSS enable |
| GPIO 10 | 17 | Select In | DSS data / CMS chip select #2 |
| GPIO 11 | 14 | Auto Feed | OPL2/Tandy/CMS write strobe / CMS chip select #1 |
| GPIO 12 | 11 | Busy | Output (DSS buffer-full, open-collector) |
| GPIO 13 | 10 | Ack | Output (DSS buffer-full, open-collector) |
| GPIO 14 | — | — | Left audio out (PWM) |
| GPIO 15 | — | — | Right audio out (PWM) |
| GND | 18 | GND | Common ground |

**Protection:** Each input GPIO (0-11) needs a 1 kOhm series resistor to protect the RP2040 from the 5V LPT logic levels.

**Audio output:** GPIO 14 and 15 go through an RC low-pass filter to convert PWM to analog audio. The PWM runs at ~1.47 MHz (400 MHz sys clock / 256), so the filter is tiny:

```
GPIO 14/15 → 1kΩ resistor → junction → 10µF capacitor → GND
                                ↓
                          10nF capacitor → GND
                                ↓
                            Audio out
```

## Architecture

Two cores, one job each:

**Core 0** runs the PIO LPT bus sampler and the mode detection state machine. It reads the 12 relevant LPT pins through PIO (not GPIO — this is why it can react fast), compares each sample to the previous one, and dispatches to a mode-specific handler. The PIO program sits in a tight loop checking `jmp x!=y` on the ISR register, only pushing to the FIFO when a transition is detected. This keeps interrupt overhead near zero.

**Core 1** runs the audio synthesis core for the active mode. Each mode has its own core 1 entry point:

- `opl2_core()` — generates OPL2 samples at 49716 Hz using the emu8950 backend, outputs mono to both channels
- `tandy_core()` — SN76496 PSG emulation at the same rate, stereo output
- `cms_core()` — dual SAA1099 emulation, stereo output
- `dss_core()` — reads from a 16-byte PCM FIFO at 7000 Hz, blocks on empty

Mode switching resets Core 1 via `multicore_reset_core1()` and relaunches the appropriate synthesis loop. The PWM wrap register is also updated: 255 for 8-bit DAC modes (Covox, DSS, Stereo-on-1) and 2047 for 11-bit synth modes (OPL2, Tandy, CMS).

### Audio signal chain

```
LPT bus → PIO sampler → mode handler → synth core → PWM → RC filter → speakers
```

The sample clock uses a fractional accumulator pattern for precise timing. Instead of a fixed period, it alternates between `floor(1MHz/sampleRate)` and `ceil(1MHz/sampleRate)` to minimize drift. The PWM output writes directly to the slice channel level registers — no DMA, no intermediate buffers for the synth paths.

### OPL2 backend

The OPL2 path uses the emu8950 library with several Pico-specific optimizations:

- `EMU8950_ASM=1` — Arm assembly slot rendering for the critical path
- `EMU8950_TLL_FLASH=1` — wave and log-sin tables stored in flash, not RAM
- `EMU8950_NO_FLOAT=1` — all math in fixed point
- `EMU8950_NO_RATECONV=1` — rate converter disabled (runs at native clock/72 = 49716 Hz)
- Sine tables via hardware `interp` peripheral for table lookups
- LFO and phase modulation tables precomputed

The OPL_Pico layer adds timer register handling (registers 0x02, 0x03, 0x04) and status register reading, matching the OPL2 I/O protocol used by OPL2LPT adapters.

### Tandy (SN76496)

Extracted from DREAMM/square.cpp. Four voices: three square wave + one noise. The noise generator uses a PRNG that switches between white noise and periodic mode. Voice stepping uses 28-bit fixed point. Output is inverted (a DREAMM quirk preserved for compatibility).

### CMS (SAA1099)

Two SAA1099 chips emulated, each with 4 voices (square wave) plus noise. The noise LFSR uses the polynomial x^18 + x^11 + x (taps at bits 17 and 10), seeded to 0x3FFFF to avoid the all-zero lock state. Tone+noise mixing uses gated logic: when both are enabled, the output is tone_high AND (noise_high ? 2 : 1), which matches the original chip's behavior.

### DSS (Disney Sound Source)

Simplest path: a 16-byte circular FIFO on Core 0, read by Core 1 at 7000 Hz. The firmware drives the LPT Busy and Ack lines back to the host computer to signal buffer full/empty — this is how the DSS host software knows when to send more data.

## Build

Requires the Pico SDK and a Pico board. The project uses C23.

```powershell
cmake -DCMAKE_BUILD_TYPE=RelWithDebInfo `
      -DPICO_PLATFORM=rp2040 `
      -G Ninja `
      -S . `
      -B cmake-build-rp2040

cmake --build cmake-build-rp2040 --target sound2lpt -j 14
```

The build embeds the git branch and commit hash into the firmware binary via compile definitions (`PICO_BUILD_NAME`, `PICO_GIT_BRANCH`, `PICO_GIT_COMMIT`), visible in `picotool info` output.

Linker flags: LTO, whole-program optimization, section garbage collection, and wrapped `atexit`/`abort` for size reduction. The firmware is configured to copy to RAM at startup (`pico_set_binary_type(copy_to_ram)`) so the LPT polling loop runs from the fastest possible memory.

## File layout

```
src/
  main.c              — Core 0 main loop, mode state machine, PWM init, Core 1 launch
  lpt.pio             — PIO program for LPT bus sampling (12 pins, change-detect only)
  lpt.pio.h           — Generated PIO header (checked in, do not edit manually)
  tandy/tandy.h(.c)   — SN76496 PSG emulation (3 square + 1 noise voice)
  cms/cms.h(.c)       — Dual SAA1099 CMS/GameBlaster emulation
  dss/dss.h(.c)       — Disney Sound Source 16-byte PCM FIFO
opl/
  config.h            — Sample rate: 49716 Hz
  opl.h(.c)           — Pico adapter layer: timer handling, port I/O, init/shutdown
  emu8950.h           — emu8950 OPL2/OPL3 emulator public API
  slot_render.h(.cpp) — Per-slot FM synthesis engine (phase gen, envelope, LFO, wave tables)
  dbopl/dbopl.h(.cpp) — DOSBox OPL backend (available but not used in current build)
  tll_table_flash.c   — Total Level + Key Scale lookup table in flash
  opl_pico.c          — Pico-specific OPL glue code
```

## Known limitations

- No automated test suite. Verification is build + hardware.
- The AY-3-8910 module (`src/ay/`) exists in the codebase but is not wired into `main.c` or the CMakeLists.txt build — it's a work in progress.
- CMS detection uses a heuristic based on transition frequency on GPIO 10/11. It may conflict with heavy OPL2 usage in edge cases.
- DSS FIFO is 16 bytes — if the host writes faster than Core 1 consumes, samples are dropped silently.
- The host command channel (`0x000 0xDEADBEEF + mode byte`) is fragile: any LPT noise that happens to match the signature will trigger a mode switch. Not a problem in practice since LPT ports are usually idle or actively driven by a sound driver.
