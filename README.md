# OpenBGI Switch (V41 — Shiori Companion + Ultra-Performance Release)

Native Nintendo Switch (`.nro`) host wired directly to [Cytlan/openbgi](https://github.com/Cytlan/openbgi) v1.0 (`include/openbgi.h`) using `devkitA64`, `libnx`, `switch-sdl2`, `switch-freetype`, `switch-libvorbis`, `switch-ffmpeg`, and `switch-curl`.

## What's New in V41 (Built-In Shiori Features)

- **Reading Time Tracker**: Tracks active reading time, session count, and last played date per visual novel (automatically pausing inside overlays/settings and ignoring Switch sleep-mode jumps). Saved to `sdmc:/switch/openbgi/data/shiori/library.tsv` and displayed directly on launcher cards.
- **VNDB Link & List Sync**: Search and link any game to its VNDB entry (`v...` ID, title, average reading length, rating) via the VNDB Kana API v2 (`POST https://api.vndb.org/kana/vn`), see estimated reading completion `%`, and optionally sync status (`Playing` / `Finished` / `Stalled` / `Dropped`) to your VNDB account (`PATCH https://api.vndb.org/kana/ulist/<id>`) by placing your VNDB Personal Token in `sdmc:/switch/openbgi/data/shiori/vndb_token.txt`.
- **In-Game Walkthrough Overlay**: Press **`L + R + X`** mid-game (or **`Minus` / `ZL`** in the launcher) to open the Shiori overlay without closing your VN. Supports:
  - Fetching walkthroughs online from **NookGaming** (cached locally to SD for offline reading)
  - Loading local plain-text walkthroughs from `sdmc:/switch/openbgi/walkthroughs/<GameName>.txt`
  - Persistent choice checkboxes (`A` / tap to tick `[X]`/`[ ]`, saved per game)
  - Spoiler-hidden `##` route headers (`Y` to toggle spoiler visibility)
- **Offline-Safe by Design**: Switch sockets and `libcurl` are initialized lazily only when you explicitly trigger a VNDB or NookGaming request, so offline/Airplane Mode/DNS-MITM setups never stall.

## Highlights from V13–V40

- **Sphaira Forwarder Ready**: Embedded 256×256 JPEG icon + NACP (`ASET` section) verified automatically in CI.
- **Dedicated `BGI_games` Folder**: Auto-created beside `openbgi-switch.nro` to avoid conflicts with existing folders.
- **Full HD `AlphaDilate`, 64-bit Archive Reads, FFmpeg Movies & `libnx` `audout`**: Smooth 60 FPS playback with zero-CPU GPU Kawase/Gaussian blur sidebars, 3-core compositor thread pool, dynamic `1785 MHz` FastLoad boost, and streamed Vorbis voices.

## Building on GitHub Actions

1. Extract `openbgi-switch-V41.zip` and push its contents to your GitHub repository.
2. Run **Build Switch NRO** in the **Actions** tab (runs automatically on pushes to `main`).
3. Download `openbgi-switch.nro` from the repository's **Releases** tab or the `openbgi-switch-V41-nro` workflow artifact.

## Running an Owned BGI Visual Novel on Atmosphere

1. Copy `openbgi-switch.nro` to `sdmc:/switch/openbgi/openbgi-switch.nro`.
2. Copy your owned BGI visual novel folder (or a `.zip` / `.iso` under 4 GB on FAT32) into:
   `sdmc:/switch/openbgi/BGI_games/<YourGame>/`
3. Launch hbmenu in **Full RAM mode (Title Override: hold `R` while opening an installed title)** — do not use Album applet mode for real games.
4. Start `openbgi-switch.nro`.

## Controls

- **`A` / Single-finger tap:** Confirm / advance text
- **`B` / Two-finger tap / Long press:** Cancel / game menu
- **`X`:** OpenBGI built-in on-screen keyboard (when text input is active)
- **`ZR` (hold):** Fast skip
- **`L` / `R` / Right stick / Two-finger drag / Swipe:** Backlog / forward scroll
- **Left stick / D-Pad:** Move virtual pointer / focus clickable targets
- **`L + R + X`:** Open in-game **Shiori** overlay (Walkthrough + VNDB & Reading Stats)
- **`L + R + Minus`:** Open live in-game **Settings** overlay (FPS HUD, cursor auto-hide, sidebar color/GPU blur)
- **`L + R + Plus`:** Cleanly close game and return to launcher menu
- **Launcher Menu:** `A` Play, `Minus` / `ZL` Shiori, `Y` Engine profile, `L`/`R` Settings, `X` Refresh, `B`/`Plus` Exit
