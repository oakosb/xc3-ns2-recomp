# tools/setup — the first-run engine

One script that takes a checkout and an empty folder to a playable install. The launcher
(`launcher/`, the Tauri 2 GUI) is only the view: it runs this and reads `<install>/setup/status.json`
back to draw its checklist.

```bash
python3 tools/setup/xc3_setup.py --repo . --install /path/to/XC3 --exefs <dump>/exefs --romfs <dump>/romfs
python3 tools/setup/xc3_setup.py --repo . --install /path/to/XC3 --exefs <dump>/exefs --romfs <dump>/romfs --dry-run
```

On Linux the launcher does not call this script directly: it runs `./install.sh --exefs … --no-launcher`,
which lifts and builds with the same steps through the repository's own drivers. `xc3_setup.py` is the
portable/package route (`engine/xc3_setup.py` inside a release package), and the engine both routes share.

## The seven steps

Each one is skipped when its artifact is already there, so a second run is nearly free.

| step | what it does | artifact it looks for |
|---|---|---|
| `doctor` | imports the Python deps (`capstone`, `lz4.block`, `zstandard`, `nxrecomp`) and checks zig plus the prebuilt runtime | `zig`, `BOOT_OBJS` + `RUNTIME_LIBS`, `nxrecomp/ctx.h` |
| `ingest` | validates the XC3 Switch 2 ExeFS (7 NSOs) and RomFS (`bf3.ard` + `bf3.arh`) | the dump folders themselves |
| `lift` | lifts all 7 NSOs with nxrecomp into `<install>/work/lift/` | `work/lift/<module>/.lift.sha256` |
| `link` | compiles the lifted C++ with `zig c++` and links `<install>/xc3_boot(.exe)` | that executable |
| `shaders` | extracts and translates shaders from every archive in the RomFS (`bf3.ard` plus `bf3_dlc0N.ard`) via `spirv_harness` | `shader_cache/spirv/results.tsv` |
| `prepare` | runs `xc3_boot --prepare-shaders` headless to compile the paired programs from `programs.bin` | `shader_cache/prepare.state` |
| `done` | writes `nxrt.ini` and `setup/install-manifest.json` | — |

## Contract

`<install>/setup/status.json` — `state`, `step`, `steps[]` of `{name, state, note}`, rewritten atomically
on every change (the swap is retried for ~2 s, because a reader holding the file open on Windows makes
`os.replace` fail with `WinError 5`). `<install>/setup/setup.log` holds every command and its output.
`<install>/setup/install-manifest.json` is the fingerprint the launcher compares to know whether the
current package still matches the build.

Nothing is written into the dump, and the RomFS is linked, never copied — a Switch 2 RomFS is not a copy
anyone wants on a first run.

## Related

- [../../docs/BUILD_AND_RUN.md](../../docs/BUILD_AND_RUN.md) — the manual version of these steps, with the
  prerequisites and every script option.
- [../../README.md](../../README.md) — the one-command `./install.sh` route.

## Legacy: `xc2_setup.py`

`xc2_setup.py` and its PowerShell helpers (`doctor.ps1`, `check-env.ps1`, `deps.lock.json`) are the
upstream XC2 NS2 engine this tree was forked from. They are kept because `tools/tests/test_setup_manifest.py`
exercises their manifest/seeding logic and the XC2 module list is still a worked reference, but the XC3
engine above is what ships and what the launcher runs. `tools/build/*.ps1` are XC2-era as well.
