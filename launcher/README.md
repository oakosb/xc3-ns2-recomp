# xc3-launcher — the Tauri 2 GUI launcher

Tauri 2 launcher for this repository's `build/native/xc3_boot` (Linux) or `build/mingw/xc3_boot.exe` (Windows).
It ships no game files and never writes to your dump. It works on a checkout of the repository: it finds the
checkout from its own location (or Settings → Repository folder), checks your dump, runs the repository's own
setup steps on your PC (on Linux that is `install.sh --exefs … --no-launcher`, i.e. lift + build + shaders;
see [docs/BUILD_AND_RUN.md](../docs/BUILD_AND_RUN.md)), writes `nxrt.ini` and `controls.ini` in the run folder
and starts the game.

- Build: `npm install`, then `npm run tauri build -- --no-bundle`; the binary is
  `src-tauri/target/release/xc3-launcher`. `./install.sh --launcher` does exactly this and copies it to
  `build/xc3-launcher`.
- Development: `npm run tauri dev` (Vite on port 1420); `cargo test` in `src-tauri` runs the Rust unit tests.
- Setup state is read from what exists on disk (the copied ExeFS, the lifted libraries, `xc3_boot`, the shader
  cache and its stamp `shader_cache/setup.json`, `work/shaders/setup.json` in checkout mode), so a paused setup
  continues where it stopped. `<install>/setup/status.json` is the engine's own record and
  `<install>/setup/setup.log` the full log.
- The run folder holds `nxrt.ini` (paths and settings), `controls.ini` (bindings, written by the in-game F1
  overlay), the save folder and the logs; the launcher's Play page starts the game there.
- The icon is drawn by `icon/make_icon.py` (no outside artwork); `npx tauri icon icon/icon.png -o src-tauri/icons`
  makes the sizes. Language packs for the extra locales live in `locales/` — see
  [src/locales/README.md](src/locales/README.md).
