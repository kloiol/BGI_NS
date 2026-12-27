# OpenBGI Switch

[Latest Version](https://www.google.com/search?q=https%3A%2F%2Fgithub.com%2Fkloiol%2FBGI_NS%2Freleases%2Flatest)
[Total Downloads](https://www.google.com/search?q=https%3A%2F%2Fgithub.com%2Fkloiol%2FBGI_NS%2Freleases)

Native Nintendo Switch (`.nro`) host wired directly to [Cytlan/openbgi](https://github.com/Cytlan/openbgi) v1.0 (`include/openbgi.h`) using `devkitA64`, `libnx`, `switch-sdl2`, `switch-freetype`, `switch-libvorbis`, `switch-ffmpeg`, and `switch-curl`.

## Running an Owned BGI Visual Novel on Atmosphere

1. Copy `openbgi-switch.nro` to `sdmc:/switch/openbgi/openbgi-switch.nro`.

2. Copy your owned BGI visual novel folder (or a `.zip` / `.iso` under 4 GB on FAT32) into:
   `sdmc:/switch/openbgi/BGI_games/<YourGame>/`

3. Launch hbmenu in **Full RAM mode (Title Override: hold `R` while opening an installed title)** — do not use Album applet mode for real games.

4. Start `openbgi-switch.nro`.

## Controls

* **`A` / Single-finger tap:** Confirm / advance text

* **`B` / Two-finger tap / Long press:** Cancel / game menu

* **`X`:** OpenBGI built-in on-screen keyboard (when text input is active)

* **`ZR` (hold):** Fast skip

* **`L` / `R` / Right stick / Two-finger drag / Swipe:** Backlog / forward scroll

* **Left stick / D-Pad:** Move virtual pointer / focus clickable targets

* **`L + R + X`:** Open in-game **Library** overlay (Walkthrough + VNDB & Reading Stats + Album)

* **`L + R + Minus`:** Open live in-game **Settings** overlay (FPS HUD, cursor auto-hide, sidebar color/GPU blur)

* **`L + R + Plus`:** Cleanly close game and return to launcher menu

* **Launcher Menu:** `A` Play, `Minus` / `ZL` Library, `Y` Engine profile, `L`/`R` Settings, `X` Refresh, `B`/`Plus` Exit

## Tested and (?)works

* SubaHibi

* H2O

*  Sakura no Uta (2015)
