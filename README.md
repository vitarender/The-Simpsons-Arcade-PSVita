# The Simpsons Arcade for PS Vita

Unofficial PlayStation Vita port of **The Simpsons Arcade** (EA Mobile, iOS version 1.1.43).

The port runs the game's original iOS ARM binary natively on PS Vita via a Mach-O loader (`kubridge`) and native HLE replacements for Objective-C, Foundation, UIKit, CoreGraphics, OpenGL ES 1.1 (powered by **[VitaRender](https://github.com/vitarender/Vitarender-public)** `SceGxm` + `half4` Cg shaders), OpenAL, and AudioQueue.

- **Title ID:** `SMPA00001`
- **Version:** `01.20`
- **Status:** Hardware-tested on real PS Vita (PCH-1010, locked 60 FPS) against public **VitaRender** (`SceGxm`), with full PS Vita controls, 6-language PlayStation button prompts, sprite draw batching, pixel-exact scissor clipping, and the built-in **`L + R + SELECT`** VitaRender overlay menu.

---

## Legal

This repository contains **no** commercial game data, `.ipa` archives, decrypted executables, or Sony proprietary modules (`libshacccg.suprx`). You must supply your own decrypted copy of **The Simpsons Arcade** (iOS 1.1.43).

---

## What the Port Changes

- **Full PS Vita controls:** Every touch action (virtual joystick, attack, jump, shake-to-break-grab, tilt steering, swipe minigames, and menu navigation) is mapped to physical buttons while keeping the front touchscreen active.
- **Original 480×320 framing + optional 16:9 widescreen:** Defaults to pixel-accurate 480×320 scaled to full 544px height between black bars. Enabling **Widescreen (16:9 Levels)** (via `L + R + SELECT` → Game Options or `widescreen=1` in `conf.ini`) expands gameplay levels to 564×320 while keeping menus framed at 480×320.
- **Seamless tiles:** Draws the game at its native 1:1 point resolution into an offscreen FBO before scaling to screen so bilinear-filtered atlas tiles never show seams.
- **Performance:** Removes legacy J2ME camera sleeps (4–6 ms/frame) and batches consecutive sprite strips (~30 draws/frame instead of 330–440).
- **Gameplay & stability fixes:** Fixes building-wall depth clipping, scenery ordering behind doors/characters, boss mini-cutscene softlocks, the Inflato Head glyph-cache overflow (expanded to 512×512 and flushed when half full), Mansion level loading, full menu cursor reach, and removes the dead *GET MORE EA GAMES* store button.
- **PS Vita prompts & icons:** Replaces touch prompts with PS Vita button glyphs across all six game languages, respecting the system's Cross/Circle enter button preference.

---

## Requirements (PS Vita)

- PlayStation Vita / PS TV on HENkaku / Ensō (3.60 / 3.65) with **Enable unsafe homebrew** turned on
- **kubridge** (`kubridge.skprx` v0.3.1 or later) under `*KERNEL` in `ur0:tai/config.txt`
- **libshacccg.suprx** (Sony's runtime shader compiler) in `ur0:data/` or `ur0:data/external/`
- Your own decrypted **The Simpsons Arcade `.ipa` (iOS 1.1.43)** (~130 MB free on `ux0:` for unpacking)

### Supported Executable

| File inside `.ipa` | Size | SHA-256 |
|---|---|---|
| `Payload/simpsons3_iphone_en.app/simpsons3_iphone_en` | 1,917,632 bytes | `6d1624f17bd1338d011fa2904694365c59aa2fb756c4845767462ae1ee04851c` |

---

## Installation

1. Enable **unsafe homebrew**, ensure `kubridge.skprx` and `libshacccg.suprx` are installed, and reboot.
2. Install `simpsons.vpk` with VitaShell.
3. Copy your `.ipa` to `ux0:data/thesimpsonsarcade/` (any filename ending in `.ipa`).
4. Launch **The Simpsons Arcade**. On first launch it unpacks into `ux0:data/thesimpsonsarcade/simpsons3_iphone_en.app` and restarts automatically. You may delete the `.ipa` afterward.

---

## Controls

| Context | Button | Action |
|---|---|---|
| **In-Game** | Left Stick / D-Pad | Move / Steer Homer's rage |
| | Square (`□`) | Attack |
| | Cross (`×`) | Jump |
| | Circle (`○`) / Triangle (`△`) ×3 or shake Left Stick | Break free from grab |
| | `START` | Pause |
| **Cutscenes & Story** | Cross (`×`) | Advance / Continue |
| | `START` | Skip cutscene / story |
| **Minigames** | Any face button | Inflato Head pump |
| | `L`, `R`, Left/Right, or face buttons | Revive Homer slaps |
| | Left Stick / D-Pad | Donut Dreams tilt |
| **Menus** | D-Pad / Left Stick | Navigate cursor / Scroll help / Adjust volume |
| | Cross (`×`) / Circle (`○`) | Confirm / Back (follows system enter button) |
| | `L` / `R` or Left / Right | Level select page |
| **VitaRender Menu** | **`L + R + SELECT`** | Open / Close VitaRender Overlay Menu |

---

## In-Game Menu (`L + R + SELECT`) & Configuration

Powered by **VitaRender** (`L` / `R` switch tabs, `D-Pad` navigate, `×` / `←` / `→` adjust, `○` or `L + R + SELECT` close):

- **Cheats:**
  - *Player & Combat:* **Infinite Health**, **Damage Multiplier** (`1x (Normal)`, `2x Damage`, `4x Damage`), **Infinite Lives**.
  - *Progression:* **Unlock All Levels** (unlocks all 6 stages in Level Select without modifying your save).
- **Performance:** Live Performance HUD, frametime graph, CPU/GPU/VRAM/RAM telemetry, one-tap JPG screenshots, and UI accent theme (Simpsons Gold by default).
- **Game Options:**
  - *Display & Engine:* V-Sync / Target FPS, Texture Filter, CPU/GPU Clocks, Boot Splash.
  - *The Simpsons Arcade (saved to `ux0:data/thesimpsonsarcade/conf.ini`):*
    - **Widescreen (16:9 Levels)** (`widescreen=0|1`)
    - **Hi-Res Framebuffer** (`hires=0|1`)
    - **Show Touch Controls** (`showtouch=0|1`)
- **Tools:** Export compact support logs (`Save Logs.txt`).

---

## Building from Source

### Prerequisites
- **[vitasdk-softfp](https://github.com/vitasdk/vdpm)** (`VITASDK` environment variable set; soft-float ABI is required for iOS guest code)
- **CMake ≥ 3.16**, **Ninja**, and **Python 3**
- **[VitaRender](https://github.com/vitarender/Vitarender-public)** cloned alongside this repository (`../Vitarender-public` or `../Vitarender`, or pass `-DVITARENDER_DIR=/path/to/Vitarender`)
- Build directory path **must not contain spaces** (`vita.cmake` splits packing arguments on spaces)

### Configure and Build

```powershell
$env:VITASDK = "/path/to/vitasdk-softfp"

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Output VPK: `build/simpsons.vpk`.

---

## License & Third-Party Libraries

This port's source code is released under the **MIT License** — see [LICENSE](LICENSE) for full terms. Any redistribution or derivative work must preserve the copyright notice and attribution to the original repository (`https://github.com/vitarender/The-Simpsons-Arcade-PSVita`).

### Third-Party Components

- **[VitaRender](https://github.com/vitarender/Vitarender-public)** ([The Unlicense](https://github.com/vitarender/Vitarender-public/blob/main/LICENSE) / Public Domain) — independent PlayStation Vita (`SceGxm`) graphics runtime, OpenGL ES 2.0 layer, and in-game telemetry overlay
- **bythos14** — `kubridge`
- **Sean Barrett** — `stb_image`, `stb_truetype` (Public Domain / MIT)
- **David Reid** — `dr_mp3`, `dr_wav` (Public Domain / MIT-0)
- **VitaSDK** (`vitasdk-softfp`) — PlayStation Vita toolchain
- *The Simpsons Arcade* is © Electronic Arts / 20th Century Fox. This project is an unofficial fan port not affiliated with EA or 20th Century Fox.
