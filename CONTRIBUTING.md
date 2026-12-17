# Contributing

## Reporting a problem

Open an issue with:

- the build you ran (commit hash or release tag),
- your OS, GPU, and graphics driver version (Linux Vulkan / Mesa / NVIDIA, or Windows),
- the log file (`build/run-native/xc3_boot.log` or `build/run-mingw/xc3_boot.log`),
- and, if the problem is visual, the area of the game and what you expected to see.

If you can, mention whether the issue still reproduces with `[dlss] upscaler = taau` and at 1280×720 — that helps separate renderer bugs from upscaler or resolution issues.

## Building

See [docs/BUILD_AND_RUN.md](docs/BUILD_AND_RUN.md) and [README.md](README.md).

Quick one-command setup on Linux (with your own legal Switch 2 Edition dump):

```bash
./install.sh --dump /path/to/xc3_sw2_extracted --launcher
```

Or step-by-step:

```bash
export XC3_DUMP_DIR=/path/to/xc3_sw2_extracted   # or pass --exefs <dump>/00_update_.../program/1/exefs
./lift.sh                    # all 7 modules; name some to re-lift only those, e.g. `./lift.sh main sdk`
./build.sh native            # Linux ELF (build/native/xc3_boot)
./build.sh mingw             # Windows PE64 via llvm-mingw (build/mingw/xc3_boot.exe)
./build.sh tests             # build and run the runtime's CTest suite
```

`lift.sh` takes **module names**, never a path: the dump comes from `XC3_DUMP_DIR` / `XC3_EXEFS_DIR`.

## Before you open a pull request

- Read [docs/INVARIANTS.md](docs/INVARIANTS.md).
- **Never commit game-derived data**: no NSOs, RomFS, lifted C++ (`build/lift`), compiled objects/binaries (`build/`), shader caches (`build/shader_cache`), or keys (`game/`).
- Keep both `native` (Linux ELF) and `mingw` (Windows PE64) targets building cleanly.
- If you modify any file under `third_party/fefw-recomp/`, record the change in `third_party/fefw-recomp/MODIFICATIONS.md` (required by GPL-3.0).
- Say which target and hardware you tested on, and include measured numbers (FPS, frametimes, or log excerpts) where relevant.

## Checks CI runs

`.github/workflows/ci.yml` runs these on every pull request; the same commands work locally:

```bash
python3 tools/ci/check_no_game_data.py           # names, folders, sizes and first bytes of every tracked file
python3 tools/ci/config_table.py --check         # config/keys.tsv and runtime/docs/CONFIG.md agree with the code
python3 -m unittest discover -s tools/tests -p 'test_*.py'   # guards, mods tools, lifter patch, shader extractor
(cd launcher && npm run build)                   # launcher UI
(cd launcher/src-tauri && cargo test)            # launcher Rust tests
CTEST_ARGS=-N ./build.sh tests --skip-lift       # compile the runtime and both test executables
python3 tools/ci/ctest_gate.py                   # run the suite; only failures that are not already known gate
```

Notes:

* **Game data.** `tools/ci/check_no_game_data.py` is the real guard: it looks at names, folders, sizes and the first
  bytes of every tracked file, so a renamed dump is caught too. The release workflow runs the same script against the
  assembled package payload before it is zipped, and against the tree before publishing. If a file of ours merely
  *looks* like game data, add it to `tools/ci/game_data_allow.txt` with a reason on the line.
* **CTest.** Some groups need hardware or host-kernel behaviour a runner does not have (a GPU, a gamepad, ptrace); they
  are listed in `tools/ci/ctest_known_failures.txt` with the reason, and `ctest_gate.py` re-runs a failure once so a
  timing-sensitive group does not turn a pull request red. A new failure still does.
* **Lifter patches** are tested against the bootstrapped `third_party/nxrecomp` tree; that case skips itself when the
  tree is absent (`install.sh` fetches it).

## Code organization

- `xc3/` — XC3-specific entry point (`xc3_boot.cpp`), live button prompt patcher (`xc3_prompts.h`), shared NintendoSDK 21.4.4 audio bridges (`sdk_opus.cpp`, `sdk_audio.cpp`), lifter config (`xc3/recomp/xc3ns2/`), and hook site lists (`xc3/sites/`).
- `third_party/fefw-recomp/runtime/games/xc3ns2/` — XC3 Switch 2 Edition game profile, ultrawide camera hooks, and variable-timestep FPS unlock.
- `launcher/` — Tauri 2 GUI launcher (`build/xc3-launcher`).

## Licence

This project is **GPL-3.0-or-later**; by contributing you agree to license your work under the same terms. Third-party components keep their own licences — see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and [third_party/fefw-recomp/MODIFICATIONS.md](third_party/fefw-recomp/MODIFICATIONS.md).
