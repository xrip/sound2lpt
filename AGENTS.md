IMPORTANT: While user talk to you in Russian you should talk back to user using only English

# Repository Guidelines

## Project Structure & Module Organization

This is a Raspberry Pi Pico/RP2040 firmware project for LPT audio adapters.

- `src/main.c` contains mode detection, LPT bus handling, PWM audio output, and Core 1 dispatch.
- `src/lpt.pio` defines the PIO LPT bus sampler; `src/lpt.pio.h` is the generated header currently used by default.
- `src/cms/` and `src/tandy/` contain chip emulation modules.
- `opl/` contains vendored OPL2/OPL-related backends and support code.
- `picogus/` and `square/` are reference/vendor source snapshots.
- `SOUND2LPT.md` documents the target hardware behavior and mode-detection design.
- `bin/` and `cmake-build-*` are build artifacts and must not be committed.

## Build, Test, and Development Commands

Use the CLion RP2040 build profile. See `AGENT_BUILD.md` for the exact agent-safe commands.

Preferred build command:

```powershell
.\build.ps1
```

Configure:

```powershell
cmake -DCMAKE_BUILD_TYPE=RelWithDebInfo -DPICO_PLATFORM=rp2040 -G Ninja -S . -B cmake-build-rp2040
```

Build:

```powershell
cmake --build cmake-build-rp2040 --target sound2lpt -j 14
```

Important: when running outside CLion, set `PICO_SDK_PATH`, `PICOTOOL_FETCH_FROM_GIT_PATH`, and add CLion MinGW `bin` to `PATH` so `picotool.exe` can run.

## Coding Style & Naming Conventions

Use C/C++ style already present in the repository. Keep changes surgical and avoid unrelated refactors. C symbols use lower snake case for functions and variables, with project constants in upper snake case. Types such as `LptMode`, `ModeScore`, and `OplCommand` use PascalCase. Prefer `static` for file-local state and functions.

Generated files should not be edited manually unless explicitly required. `SOUND2LPT_GENERATE_PIO_HEADER` is off by default, so `src/lpt.pio.h` is treated as checked-in generated source.

## Testing Guidelines

There is no automated test suite yet. The minimum verification is a successful firmware build of target `sound2lpt`. For changes touching mode detection or audio timing, document the expected LPT signal pattern and verify on hardware or with a logic analyzer when available.

## Commit & Pull Request Guidelines

The current baseline commit uses a concise imperative message: `Initial sound2lpt baseline`. Follow that style, for example `Add OPL2 core dispatcher`.

Pull requests should include:

- A short description of the mode or chip path affected.
- Build result and firmware artifact status.
- Any hardware assumptions, pin changes, or sample-rate changes.
- Known gaps, especially untested hardware behavior.

## Agent-Specific Instructions

Agents should read `SOUND2LPT.md` before changing behavior and `AGENT_BUILD.md` before building. Do not commit `.idea/`, `bin/`, or any `cmake-build-*` directory.
