# OpenBGI Switch (V31 — Ultra-Performance Release)

Native Nintendo Switch (`.nro`) host wired directly to [Cytlan/openbgi](https://github.com/Cytlan/openbgi) v1.0 (`include/openbgi.h`) using `devkitA64`, `libnx`, `switch-sdl2`, `switch-freetype`, and `switch-libvorbis`.

## What's New in V31 (Next-Tier Engine & Host Optimizations)

- **Zero-Thrash Persistent `64 MB` Asset Staging Pool & Direct `CompressedBG v2` Output**: Eliminates per-asset `64 MB` `malloc`/`free` calls in `WaitLoader` and decodes 8-aligned 32-bit `CompressedBG v2` CGs directly into destination buffers without intermediate multi-megabyte allocations or repacking loops.
- **Multi-Core Parallel `CompressedBG v2` + 9-Bit LUT-Huffman + Fixed-Point Chroma**: Decodes 8-pixel DCT row bands across all 3 Switch worker cores in parallel, replaces 1-bit Huffman tree walks in `cbg.c` / `cbg2.c` with `O(1)` 9-bit lookup tables, and replaces per-pixel float YCbCr conversion with exact integer lookup tables.
- **Zero-Allocation `AlphaDilate` (`92 1B`) with Margin-Only Clear & Empty-Line Skip**: Eliminates ~496 KB/frame of `calloc`/`free` and full-surface `memset` overhead during text-log scrolling, skipping empty inter-line gaps automatically.
- **64-Bit Multi-Pixel SWAR Blitters & Transparent/Opaque Span Skipping**: Accelerates full-screen crossfades, fades, and sprite/window compositing (`AlphaCopy32`, `Blend32`, `Crossfade`, arithmetic blend modes) while remaining 100% bit-exact.
- **Lock-Free Atomic Compositor Queue & Pre-Pass `Map_Refresh`**: Replaces per-band mutex locking and V14's per-map mutex locking with lock-free atomic job indices and a Core-0 pre-compositor `Map_Refresh` pass.
- **64-Bit SWAR `8x8` Cold Glyph Downsampler & Fused Ink-Extent Scan**: Speeds up cold CJK/UI glyph rasterization by ~3-4× while staying 100% bit-exact with GDI `8x8` oversampling.
- **Host Read-Buffer Preservation, Burst VM Pacing & Lazy Blur Allocation**: Fixes V14's read-stream `fflush()` cache flush in `fs_length()`, adds a zero-sleep 6-pass VM burst budget, and skips CPU blur buffer allocation when GPU FBO blur is active.

## What Was Added in V13–V14 (P0–P2 Performance Overhaul)

- **Separable `O(1)` Sliding-Window `AlphaDilate` (`92 1B`) & Text Outline**: Replaces the `7x7` 4-nested-loop scatter dilation with a 2-pass `O(1)` sliding-window box sum with active row cropping and fused interior erase (~30× faster backlog/dialogue outline rendering).
- **2048-Slot `O(1)` Hashed Glyph Cache + Cached Glyph Advances**: Expands OpenBGI's default 64-slot linked-list glyph cache to 2048 slots indexed by a 1024-bucket hash table and `O(1)` doubly-linked LRU, eliminating FreeType supersampling cache thrashing while scrolling the text log.
- **Streamed Vorbis Voice (`SE`) Playback + Native `libvorbisfile` + Unity-Gain Fast Path**: Character voices loaded into `SE` slots (`A0 20`) now stream incrementally in small ring chunks instead of decoding whole 5–15 second Ogg files synchronously on the main thread, eliminating 50+ ms frametime spikes when advancing text.
- **Decoupled VM-to-VSync Frame Pacing & Dirty-Rect Texture Uploads**: Non-presenting VM passes run immediately without blocking on 60 Hz `SDL_RenderPresent` VSync (fixing 15 FPS / 30 FPS boot and transition quantization), and `SDL_UpdateTexture` uploads only changed `frame->change[]` dirty rectangles.
- **Zero-`stat()` Authoritative RAM Directory Cache + Persistent `.arc` Handles**: Eliminates >95% of Horizon OS `sdmc:/` FAT32 IPC `stat()`/`fopen()` round-trips during loose-file probes, archive reads, and save-slot scans, and indexes `.arc` entries via `O(1)` FNV-1a hash tables.
- **3-Core `libnx` Hardware Compositor Pool + Dynamic `1785 MHz` FastLoad Boost**: Utilizes all 3 Switch application cores (`Cores 0, 1, 2`) for parallel horizontal-band compositing (`19,200`-pixel L1D-sized strips) and automatically bursts to `1785 MHz` (`ApmCpuBoostMode_FastLoad`) during boot, transitions, and heavy frames.
- **GPU Render-Target Sidebar Blur & Batched `8x8` Glyph Atlas HUD**: Moves 4:3 pillarbox Gaussian blur onto the Switch Maxwell GPU (`0 ms` CPU cost) and reduces the performance overlay from ~2,330 per-pixel draw calls/frame to <10 batched draws.
- **Full `-O3` Cortex-A57 Vectorization & Division-Free SWAR `ARGB32` Blitters**: Replaces per-pixel hardware `udiv` divisions in `AlphaCopy32_To2` and `Blit_ColourThroughGray` with bit-exact 24-bit reciprocal multiplies + SWAR RGB blending and compiles all engine and host units with `-O3 -ftree-vectorize`.

## Building on GitHub Actions

1. Extract `openbgi-switch-V31.zip` and push its contents to your GitHub repository.
2. Run **Build Switch NRO** in the **Actions** tab (it runs automatically on pushes to `main`).
3. Download `openbgi-switch.nro` from the repository's **Releases** tab or the `openbgi-switch-V31-nro` workflow artifact.

## Running an Owned BGI Visual Novel on Atmosphere

1. Copy `openbgi-switch.nro` to `sdmc:/switch/openbgi/openbgi-switch.nro`.
2. Copy your owned BGI visual novel folder (or a `.zip` / `.iso` under 4 GB on FAT32) into:
   `sdmc:/switch/openbgi/games/<YourGame>/`
3. Launch hbmenu in **Full RAM mode (Title Override: hold `R` while opening an installed title)** — do not use Album applet mode for real games.
4. Start `openbgi-switch.nro`.

## Controls (via OpenBGI's Native Pad & Touch Engine)

- **`A` / Single-finger tap:** Confirm / advance text
- **`B` / Two-finger tap / Long press:** Cancel / game menu
- **`X`:** OpenBGI built-in on-screen keyboard (when text input is active)
- **`ZR` (hold):** Fast skip
- **`L` / `R` / Right stick / Two-finger drag / Swipe:** Backlog / forward scroll
- **Left stick / D-Pad:** Move virtual pointer / focus clickable targets
- **`L + R + Minus`:** Open live in-game Settings overlay (FPS HUD, cursor auto-hide, sidebar color/GPU blur)
- **`L + R + Plus`:** Cleanly close game and return to launcher menu
