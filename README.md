# Mednafen STV — libretro core

A libretro core for **Sega ST-V (Sega Titan Video)** arcade hardware, wrapping [Mednafen](https://mednafen.github.io/) 1.32.1's Saturn/ST-V emulation module.

---

## Supported games

The core supports all **71 ST-V titles** in the database (64 from Mednafen 1.32.1 + 7 additions), including games that require the optional protection/encryption chips. See **[COMPATIBILITY.md](COMPATIBILITY.md)** for the per-title status and special-hardware details (315-5881/5838, RAX audio, touchscreen, trackball/medal).

---

## BIOS files

Individual files in the RetroArch system directory, **or** a single `stvbios.zip` containing them (TORRENTZIPPED format supported). If nothing is found there, the same lookup is done in the ROM's own directory:

| File | Region | SHA-256 |
|------|--------|---------|
| `epr-20091.ic8` | Japan | `ac778ec04aaa4df296d30743536da3de31281f8ae5c94d7be433dcc84e25d85b` |
| `epr-19854.ic8` | Asia / Taiwan | `a2a13f306c1ce85dc5751ab1210697f9f331f384bcd18662ff85f30c6c41b97b` |
| `epr-17952a.ic8` | North America | `bac5a52794cf424271f073df228e0b0eb042dede6a3b829eb49abf155e7e0137` |
| `epr-17954a.ic8` | Europe | `3e6f91506031badc4ebdf7fe5b4f33180222a369b575522861688d3b27322a68` |

---

## Save states & rewind

Save states and RetroArch rewind are fully supported. The state size is computed automatically at first use (typically 5–7 MB depending on the game), so no manual size tuning is required.

---

## Cheats

The core handles RetroArch cheats with the "Emulator" handler as work-RAM writes re-applied after
every frame, like a MAME "run" script. A code is `ADDR:VALUE` in hex (several joined with `+`);
the value width (2, 4 or 8 digits) selects a byte, word or dword write, and `ADDR` is a Saturn bus
address in work RAM (`0x00200000`-`0x002FFFFF` or `0x06000000`-`0x060FFFFF`), so MAME addresses
work as they are. `tools/mame2cht.py cotton2.xml` turns a game's XML from the MAME cheat
collection into a `.cht` file (plain-write "run" cheats and their parameters; the rest is listed on
stderr). A leading `!` makes a code one-shot, applied once each time it is enabled (MAME "on"
scripts, "Finish this round now!"). `cheats/Mednafen STV/` holds the converted files for the
35 ST-V games of the MAME cheat collection, see `cheats/README.md` to install them. RetroArch's
own cheat search and "RetroArch" handler also work through the memory map.

## Input mapping

### Gamepad (3-button / 6-button games)

Action buttons are mapped ergonomically to face buttons:

| RetroArch button | 3-button games | 6-button games |
|-----------------|----------------|----------------|
| B | SW1 | SW1 |
| A | SW2 | SW2 |
| Y | SW3 | SW3 |
| X | — | SW4 |
| L1 | — | SW5 |
| R1 | — | SW6 |
| Start | Start | Start |
| **Select** | **Insert Coin** | **Insert Coin** |
| **L3** (P1) | **Test Button** | **Test Button** |
| **R3** (P1) | **Service Button** | **Service Button** |
| **R3** (P2) | **Pause Button** | **Pause Button** |

> **Batman Forever** (3-button with non-standard wiring): Jump → B, Punch → A, Kick → Y.

Coin insertion uses edge detection (one press = one coin).

With no stick to click (arcade panel), `mednafen_stv_test_button` and `mednafen_stv_service_button` move Test and Service onto **Start held 5 s** and **Start + B held 5 s**: the press happens the moment the five seconds are reached, and Start and B still reach the game meanwhile.

Tate (vertical cabinet) games are detected automatically from the game database and reported to the frontend via `SET_ROTATION`. The `mednafen_stv_rotation` option overrides this for special setups (e.g. a physically-rotated screen).

### Touchscreen (Critter Crusher)

Critter Crusher is controlled entirely via `RETRO_DEVICE_POINTER`:

| Input | Action |
|-------|--------|
| Pointer move | Move cursor over target |
| Pointer press / click | Hit |
| **Select** | **Insert Coin** |
| **L3** | **Test Button** |
| **R3** | **Service Button** |

Works with mouse (desktop), touchscreen (Android / mobile), or any pointer device the frontend exposes. An optional crosshair overlay shows the current pointer position (see [Input options](#input)).

### Trackball

Trackball games (Challenge Golf, Hashire Patrol Car, Sky Challenger, Nerae! Super Goal, Technical Bowling) accept three input methods at once — use whichever your controller exposes:

| Input | Action |
|-------|--------|
| Mouse / real trackball | Roll trackball (1:1, unaffected by sensitivity) |
| **Left or right analog stick** | Roll trackball (speed set by sensitivity option) |
| **D-pad** | Roll trackball (fallback, speed set by sensitivity option) |
| A | Power button |
| Start | Select button |
| Y | Insert medal |
| X | "Button 5" sensor |
| **Select** | **Insert Coin** |
| **L3** | **Test Button** |
| **R3** | **Service Button** |

Microman Battle Charge uses the same buttons without the trackball (X is its magnet sensor).

Both analog stick indices are read, so the stick works regardless of which index your frontend maps the physical stick to. Roll speed for the analog/D-pad methods is set by `mednafen_stv_trackball_sensitivity` (see [Input options](#input)); mouse/real-trackball input is always 1:1.

### Mahjong / hanafuda panel

Pro Mahjong Kiwame S, Virtual Mahjong, Virtual Mahjong 2 and Danchi de Hanafuda use a 22-key panel. On a gamepad, each button has three functions:

| RetroArch button | Alone | R1 held | L1 held |
|------------------|-------|---------|---------|
| Left | A | I | Chi |
| Down | B | J | Pon |
| Up | C | K | Kan |
| Right | D | L | Reach |
| Y | E | M | Flip-Flop |
| B | F | N | Ron |
| X | G | — | Bet |
| A | H | — | — |

Start, Select (coin), L3 (Test) and R3 (Service) are unchanged. Player 2 has the same layout on the second pad.

Pro Mahjong Kiwame S starts with a regular joystick panel instead: Left / Right move the cursor and Y discards. To use the mahjong panel, open the test menu (L3), choose *KIWAME S* (R3 moves, L3 selects), press L3 at the panel question, confirm, then leave with *EXIT*.

A keyboard also works for player 1, with MAME's default keys: **A**–**N** for the tiles, **Left Ctrl** Kan, **Left Alt** Pon, **Space** Chi, **Left Shift** Reach, **Z** Ron, **3** Bet, **Y** Flip-Flop, **1** Start. Turn on RetroArch's Game Focus (Scroll Lock by default) so that these keys don't trigger its hotkeys.

---

## Core options

### System

| Option | Default | Description |
|--------|---------|-------------|
| `mednafen_stv_region` | `auto` | BIOS region: Auto / Japan / North America / Europe / Asia |
| `mednafen_stv_cart` | `auto` | Expansion cart: Auto / None / Backup RAM / 4M RAM / 8M RAM |
| `mednafen_stv_skip_bios` | `disabled` | Skip BIOS boot animation. Restart required. |
| `mednafen_stv_autortc` | `enabled` | Auto-set Real Time Clock from host |

### Input

| Option | Default | Description |
|--------|---------|-------------|
| `mednafen_stv_crosshair` | `enabled` | Show crosshair overlay for touchscreen games (Critter Crusher) |
| `mednafen_stv_crosshair_color` | `white` | Crosshair colour: White / Red / Green / Blue / Yellow / Cyan |
| `mednafen_stv_trackball_sensitivity` | `100` | Roll speed of the analog stick / D-pad for trackball games (25–400%). Higher rolls faster at full deflection. Does not affect mouse / real-trackball input. |
| `mednafen_stv_test_button` | `l3` | Cabinet **Test** button (operator menu): L3 of player 1, or Start held alone for 5 s, for arcade panels with no stick to click. |
| `mednafen_stv_service_button` | `r3` | Cabinet **Service** button (free credit, cursor of most operator menus): R3 of player 1, or Start + B held together for 5 s. |

### Video

| Option | Default | Description |
|--------|---------|-------------|
| `mednafen_stv_correct_aspect` | `enabled` | Correct pixel aspect ratio |
| `mednafen_stv_h_overscan` | `enabled` | Show horizontal overscan pixels |
| `mednafen_stv_h_blend` | `disabled` | Horizontal blend filter (anti-dithering) |
| `mednafen_stv_mesh_transparency` | `disabled` | Replace VDP1 stipple (checkerboard) with 50% blend for smoke/shadow/fade effects. 16-bit framebuffer only. |
| `mednafen_stv_deinterlacer` | `blend` | 480i handling (Decathlete, VF Kids, Astra Superstars): `blend` (smooth, recommended for LCD; runs on the VDP2 render thread) / `off` (renderer-side bob, full resolution) / `weave` (CRT-like, combing on motion) / `bob` / `bob_offset` (sharp, flickers) / `blend_sw` (Mednafen's original CPU blend, slower) / `blend_rg` (gamma-correct blend, more CPU) |
| `mednafen_stv_slstart` | `8` | First displayed NTSC scanline (0 / 2 / 4 / 8) |
| `mednafen_stv_slend` | `231` | Last displayed NTSC scanline (224 / 231 / 234 / 239) |
| `mednafen_stv_rotation` | `auto` | Display rotation. `auto` follows the game database (TATE games rotated 90°, yoko games unrotated). Force `0` / `90` / `180` / `270` for special setups (e.g. `0` on a physically-rotated screen). |

### Audio

| Option | Default | Description |
|--------|---------|-------------|
| `mednafen_stv_volume` | `100` | Output volume (50–200%). `100` is unchanged; raise it for quiet titles. Above 100% may clip on loud scenes. Applied live, no restart. |

### Performance

| Option | Default | Description |
|--------|---------|-------------|
| `mednafen_stv_cpu_cache` | `data_cb` | SH-2 cache emulation: `data_cb` Fast (recommended) / `full` (accurate, slow). Restart required. |
| `mednafen_stv_sound_thread` | `enabled` | Run the 68000 and SCSP on a separate core. Faster on multi-core devices, but emulation is no longer bit-for-bit reproducible (netplay needs it off). Restart required. |
| `mednafen_stv_vdp1_thread` | `disabled` | Draw VDP1 sprites on a separate core for the games that draw their whole sprite list at once (Astra SuperStars, Decathlete, Virtua Fighter Kids). Identical image, up to ~1.5 ms less per frame. Experimental. Restart required. |
| `mednafen_stv_sh2_relaxed_sync` | `disabled` | Let the master SH-2 run ahead of the slave until its next bus access instead of resynchronizing after every instruction. Bus accesses stay in order; cross-CPU interrupts and slave-written data may be seen slightly later. ~2 ms less per frame on Decathlete on a Raspberry Pi 5. Experimental, ignored with `full` CPU cache. Restart required. |

Frames the frontend asks not to render (run-ahead, preemptive frames) skip the video upload and audio output automatically; there is no frameskip option.

On a Raspberry Pi 5, Decathlete and Virtua Fighter Kids run at a steady 60 fps with `mednafen_stv_vdp1_thread` and `mednafen_stv_sh2_relaxed_sync` enabled (the other games don't need them).

---

## Build

### CMake (local / x86_64)

```bash
git clone <this-repo>
cd libretro-stv
cmake -B build_lr
cmake --build build_lr -j$(nproc)
# Output: build_lr/libretro/mednafen_stv_libretro.so
```

The CMake build applies the bundled profile-guided-optimization profile (`pgo/`, aarch64 GCC only, ~6% less CPU on a Pi 5). Pass `-DSTV_PGO_USE=OFF` to build without it, e.g. for A/B measurements; see `CMakeLists.txt` for how to regenerate it.

### Cross-compile with the libretro Makefile

```bash
# Linux aarch64 (e.g. Raspberry Pi)
make -f libretro/Makefile.libretro TARGET_CROSS=aarch64-buildroot-linux-gnu-
# Windows
make -f libretro/Makefile.libretro platform=win64 TARGET_CROSS=x86_64-w64-mingw32-
# Android
make -f libretro/Makefile.libretro platform=android-arm64 ANDROID_NDK_ROOT=/path/to/ndk
make -f libretro/Makefile.libretro platform=android-armv7 ANDROID_NDK_ROOT=/path/to/ndk
```

The Makefile build does not use the PGO profile.

**Note on zstd linking:** cross-compile uses dynamic `libzstd.so`; native builds link static `libzstd.a` to avoid a runtime dependency.

### Tests and measurements

`cmake -B build_lr -DSTV_BUILD_TESTS=ON` also builds the headless tools in `tests/`:

- `stv_headless <core.so> <rom.zip>` runs the core without a frontend and prints hashes of the video/audio output plus ms/frame, so two builds or two option sets can be compared (`-o key=value`, `-l state` to start from a raw savestate, `-p file` sampling profiler, `-r N` savestate round-trip check). See the file header for all options.
- `stvio_test` checks the EEPROM commands, the mahjong panel matrix and the Stress Busters printer status (no ROM needed).
- `dspjit_fuzz_test` checks the AArch64 SCSP DSP JIT against the interpreter on random programs.

Set `MDFN_SS_FRAMESTATS=1` to have the core log the real frame rate and time spent in the core every 300 frames, for measuring inside RetroArch on the target device.

---

## Credits

- **Mednafen Team** — SS/ST-V emulation core
- **Andreas Naive, Olivier Galibert, David Haywood** — 315-5881 cipher research (MAME)
- **David Haywood, Samuel Neves, Peter Wilhelmsen, Morten Shearman Kirkegaard** — 315-5838 decompressor (MAME)
- **Aaron Giles** — ADSP-2181 CPU core (MAME `adsp2100.cpp`, BSD-3-Clause)
- **Beetle Saturn authors** — libretro wrapper reference
- **Beetle PCE Fast authors** — geometry / input reference
