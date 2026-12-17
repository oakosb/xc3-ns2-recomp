## Summary

<!-- Briefly describe what this PR changes and why. Link related issues (e.g. Fixes #123). -->

## Verification

<!-- Which build / commit did you test on, and what did you measure or observe in-game? -->

- Build / commit tested:
- Hardware / OS (if relevant):
- Checks run (`check_invariants.py`, `check_links.py`, unit tests, in-game verification):

## Checklist

- [ ] Read `docs/INVARIANTS.md` and kept all guest/game data out of the diff (`game/`, `build/` and `dev/out/` untouched).
- [ ] If files under `third_party/fefw-recomp/` changed, recorded the changes in `third_party/fefw-recomp/MODIFICATIONS.md` (GPL-3.0).
- [ ] If config keys changed, updated `config/keys.tsv` and regenerated `CONFIG.md` (`python tools/ci/config_table.py --emit` + `--check`).
- [ ] `python tools/ci/check_invariants.py` and `python tools/ci/check_links.py` pass.
- [ ] If the lifter patches or the shader cache tools changed, re-ran the affected `tools/tests` case (or `build.sh tests` for the runtime).

### If this PR adds an optional gameplay enhancement or experimental feature

- [ ] **Default OFF**: disabled by default; stock input, HUD, and save I/O are untouched when off.
- [ ] **Self-contained**: isolated in its own module under `xc3/src/` with minimal wiring in `xc3_boot.cpp`.
- [ ] **No launcher bloat**: no toggles added to `launcher/`; live controls live in the in-game F1 Gameplay / Extras tab only.
- [ ] **Tested**: pure logic is covered by host unit tests under `third_party/fefw-recomp/runtime/tests/` / `tools/tests/`.
