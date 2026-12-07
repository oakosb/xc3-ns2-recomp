# Project Invariants

Three core rules the project holds itself to:

## 1. No game data, lifted code, shader caches, or keys are committed or released

This repository contains tooling, runtime code, and documentation only. Game files (NSOs, RomFS, DLC), lifted C++ (`build/lift/`), translated shader caches (`build/shader_cache/`), compiled game binaries (`xc3_boot`, `xc3_boot.exe`), and key material stay strictly on the machine that owns the game.

### Hook tables (`xc3/sites/`)

`xc3/sites/sites-<module>.txt` is tracked and lists virtual addresses and hook names (no game instruction bytes). Without these site lists, the lifter emits no hook points and `xc3_boot` cannot wire up SDK or PC-port hooks on a fresh clone.

## 2. The shader cache is append-only

`build/shader_cache/` is shared across native Linux and Windows (`mingw`) builds (SPIR-V is API-agnostic). Do not delete it casually — regenerating the full ~28,700-shader corpus from scratch takes significant time.

## 3. Keep runtime changes cross-platform and documented

- Any change under `third_party/fefw-recomp/` must be recorded in `third_party/fefw-recomp/MODIFICATIONS.md` (GPL-3.0 section 5(a)).
- Keep both `./build.sh native` (Linux ELF) and `./build.sh mingw` (Windows PE64) compiling and linking cleanly.
