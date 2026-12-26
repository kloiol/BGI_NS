# OpenBGI Switch (V5)

Native Nintendo Switch (`.nro`) host wired directly to [Cytlan/openbgi](https://github.com/Cytlan/openbgi) v1.0 (`include/openbgi.h`) using `devkitA64`, `libnx`, `switch-sdl2`, and `switch-freetype`.

## Building on GitHub Actions

1. Extract `openbgi-switch-V5.zip` and push its contents to your GitHub repository.
2. Run **Build Switch NRO** in the **Actions** tab (it runs automatically on pushes to `main`).
3. The workflow clones `Cytlan/openbgi`, cross-compiles `libopenbgi-arm64.a` with `aarch64-none-elf-gcc` (embedding BIZ UD Gothic/Mincho Japanese fonts and `stb_vorbis`), and links `openbgi-switch.nro`.
4. Download the `openbgi-switch-V5-nro` artifact.

## Running an Owned BGI Visual Novel on Atmosphere

1. Copy `openbgi-switch.nro` to `sdmc:/switch/openbgi/openbgi-switch.nro`.
2. Copy your owned BGI visual novel folder (or a `.zip` / `.iso` under 4 GB on FAT32) into:
   `sdmc:/switch/openbgi/games/<YourGame>/`
3. Launch hbmenu in **Full RAM mode (Title Override: hold `R` while opening an installed title)** — do not use Album applet mode for real games.
4. Start `openbgi-switch.nro`. It automatically boots the first game found in `sdmc:/switch/openbgi/games/`.

## Controls (via OpenBGI's Native Pad & Touch Engine)

- **`A` / Single-finger tap:** Confirm / advance text
- **`B` / Two-finger tap / Long press:** Cancel / game menu
- **`X`:** OpenBGI built-in on-screen keyboard (when text input is active)
- **`ZR` (hold):** Fast skip
- **`L` / `R` / Right stick / Two-finger drag / Swipe:** Backlog / forward scroll
- **Left stick / D-Pad:** Move virtual pointer / focus clickable targets
- **`L + R + Plus`:** Cleanly close game and return to hbmenu
