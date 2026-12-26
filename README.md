# OpenBGI Switch (Starter Host Repository)

Minimal C99 Nintendo Switch homebrew (`.nro`) host starter for [Cytlan/openbgi](https://github.com/Cytlan/openbgi), built with `devkitA64`, `libnx`, and `switch-sdl2`.

## Quick Start on GitHub Actions

1. Extract this archive and push the contents to a new GitHub repository (or upload them via GitHub's web UI).
2. Open the **Actions** tab and run **Build Switch NRO** (it also runs automatically on pushes to `main`).
3. Download the `openbgi-switch-nro` artifact and copy `openbgi-switch.nro` to `sdmc:/switch/openbgi/` on your Atmosphere Switch.
4. Launch via **Title Override** (hold `R` while opening an installed title) for Full RAM mode.

Out of the box (`OPENBGI_WIRED=0`), the `.nro` boots into a live input-test surface so you can verify SDL2 rendering, Joy-Con virtual cursor, and multi-touch gestures immediately (`+` exits back to hbmenu).

## Wiring OpenBGI (`include/openbgi.h`)

1. Add OpenBGI as a submodule (optional—CI also clones it automatically if absent):
   ```bash
   git submodule add https://github.com/Cytlan/openbgi.git external/openbgi
   ```
2. Cross-compile `libopenbgi.a` with `aarch64-none-elf-gcc` (see `external/openbgi/docs/dev/building.md` and `docs/dev/embedding.md`).
3. Fill in the `TODO` hooks in `source/openbgi_adapter.c` using the exact symbols from `external/openbgi/include/openbgi.h`.
4. Trigger **Build Switch NRO** with `openbgi_wired=true` (and optionally `enable_ffmovie=true` for cutscenes).

## Controls

| Input | Action |
| :--- | :--- |
| `A` / Single-finger tap | Left click (advance / confirm) |
| `B` / Two-finger tap | Right click (menu / cancel) |
| `X` | Hide / toggle UI |
| `Y` | Auto-read toggle |
| `R` (hold) | Skip (`Ctrl`) |
| `L` / D-Pad / Right stick / Two-finger vertical drag | Backlog / mouse wheel scroll |
| Left stick | Virtual cursor (auto-hides after 3 s or on touch) |
| `+` | Host menu (exits in starter mode) |
