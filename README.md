# OpenBGI Switch (V10)

Native Nintendo Switch (`.nro`) host wired directly to [Cytlan/openbgi](https://github.com/Cytlan/openbgi) v1.0 (`include/openbgi.h`) using `devkitA64`, `libnx`, `switch-sdl2`, and `switch-freetype`.

## Building on GitHub Actions

1. Extract `openbgi-switch-V10.zip` and push its contents to your GitHub repository.
2. Run **Build Switch NRO** in the **Actions** tab (it runs automatically on pushes to `main`).
3. The workflow clones `Cytlan/openbgi`, applies `scripts/patch_openbgi_1644.py` (adding the generic 1.644 profile, `$9002`/`$910A-0C`/`$921B` opcodes, translation font fallbacks, and POSIX/Switch path fixes), cross-compiles `libopenbgi-arm64.a` with `aarch64-none-elf-gcc` (embedding BIZ UD Gothic/Mincho Japanese fonts and `stb_vorbis`), and links `openbgi-switch.nro`.
4. Download `openbgi-switch.nro` directly from the repository's **Releases** tab (published automatically on every build) or from the `openbgi-switch-V10-nro` workflow artifact.

## Running an Owned BGI Visual Novel on Atmosphere

1. Copy `openbgi-switch.nro` to `sdmc:/switch/openbgi/openbgi-switch.nro`.
2. Copy your owned BGI visual novel folder (or a `.zip` / `.iso` under 4 GB on FAT32) into:
   `sdmc:/switch/openbgi/games/<YourGame>/`
3. Launch hbmenu in **Full RAM mode (Title Override: hold `R` while opening an installed title)** — do not use Album applet mode for real games.
4. Start `openbgi-switch.nro`. On first boot it automatically creates a `games/` folder next to the `.nro` and opens a touch-friendly game picker menu.

## Controls (via OpenBGI's Native Pad & Touch Engine)

- **`A` / Single-finger tap:** Confirm / advance text
- **`B` / Two-finger tap / Long press:** Cancel / game menu
- **`X`:** OpenBGI built-in on-screen keyboard (when text input is active)
- **`ZR` (hold):** Fast skip
- **`L` / `R` / Right stick / Two-finger drag / Swipe:** Backlog / forward scroll
- **Left stick / D-Pad:** Move virtual pointer / focus clickable targets
- **`L + R + Plus`:** Cleanly close game and return to hbmenu

## Diagnostics & Crash Log

Every launch writes a real-time flushed log (`openbgi_crashlog.txt`, including `stderr` from OpenBGI, SDL2, and FreeType) in the same folder as `openbgi-switch.nro`.
