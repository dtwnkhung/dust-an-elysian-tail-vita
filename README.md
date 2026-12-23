# Dust: An Elysian Tail Vita

This is a wrapper/loader port of *Dust: An Elysian Tail* (iOS) for the **PS Vita**.

[Download v0.1.1-alpha](https://github.com/dtwnkhung/dust-an-elysian-tail-vita/releases/tag/v0.1.1-alpha) · [Setup instructions](#setup-instructions-for-end-users) · [Report a bug](#reporting-bugs)

This release updates the LiveArea artwork. It uses the same loader as v0.1.0-alpha.

The port works by loading the official iOS ARMv7 Mach-O executable (`DAET_iOS`) into
memory via `kubridge`, realizing its Objective-C 2.0 runtime metadata, resolving its
Darwin/iOS/Xamarin/Mono/OpenGLES/OpenAL/MFi imports with native PS Vita reimplementations,
and applying minimal runtime patches so the game runs natively on PS Vita hardware.

**This software does not contain the game's original code, executables, or game data.
The only game material included is the LiveArea artwork (icon, background, splash and
startup images under `sce_sys/`), which remains the property of its copyright owner.
The authors do not promote or condone piracy in any way. To launch and play the game on their PS Vita device, users must provide
their own legally obtained copy of the game in the form of an unencrypted iOS `.ipa`
file.**

Tested with *Dust: An Elysian Tail* iOS v1.7 whose extracted ARMv7 Mach-O slice
(`DAET_iOS.armv7`) is `14,526,880` bytes (`cryptid = 0`, unencrypted).

> **Community alpha** — A full playthrough is still untested.
>
> - **Local saving and loading worked on a real PS Vita.** After saving, closing the game
>   completely and relaunching it, the tester resumed at the correct point.
> - Manual gameplay testing has focused on the prologue and the Glade.
> - Areas from all 5 story chapters, the Final Boss arena and the Challenge Arena were loaded
>   from generated save files and briefly exercised with scripted input. Most of these checks
>   used an earlier build with a lower render resolution.
>
> Back up `ux0:data/dust/save/` before testing. Please [report](#reporting-bugs) any
> progression issues, crashes or slowdowns, especially during longer sessions.

## Screenshots (Captured on Real PS Vita Hardware)

| Aurora Village (Chapter 1) | Abadis Forest Combat (Chapter 2) |
| :---: | :---: |
| ![Aurora Village](screenshots/01_aurora_village.png) | ![Abadis Forest Combat](screenshots/02_abadis_forest_combat.png) |
| **Sorrowing Meadow (Chapter 3)** | **Blackmoor Mountains Blizzard (Chapter 4)** |
| ![Sorrowing Meadow](screenshots/03_sorrowing_meadow.png) | ![Blackmoor Mountains Blizzard](screenshots/04_blackmoor_blizzard.png) |
| **Everdawn Basin (Chapter 5)** | **Final Boss Arena (Chapter 5)** |
| ![Everdawn Basin](screenshots/05_everdawn_basin.png) | ![Final Boss Arena](screenshots/06_final_boss_gaius.png) |

## What you need before starting

- A PS Vita or PSTV running custom firmware (HENkaku / Ensō) with **VitaShell**.
- Around **1.1 GB** of free space on `ux0:`.
- Your own legally obtained, unencrypted iOS `.ipa` backup of *Dust: An Elysian Tail*
  (v1.7, containing the ARMv7 slice).
- **Python 3.9 or newer** on your PC (and optionally `ffmpeg` if you want cutscene videos transcoded
  for `SceAvPlayer`).

## Setup Instructions (For End Users)

### 1. Required Plugins

Install [kubridge](https://github.com/bythos14/kubridge/releases) and
[FdFix](https://github.com/TheOfficialFloW/FdFix/releases): copy `kubridge.skprx`
and `fd_fix.skprx` to `ur0:tai/`, then add them to `ur0:tai/config.txt` under `*KERNEL`:

```ini
*KERNEL
ur0:tai/kubridge.skprx
ur0:tai/fd_fix.skprx
```

**Note:** Do **not** install `fd_fix.skprx` if you are already using `rePatch` (rePatch
already includes the fd fix).

Reboot your PS Vita after editing `ur0:tai/config.txt` so the plugins take effect.

### 2. Shader Compiler (`libshacccg.suprx`)

Install `libshacccg.suprx` if you do not have it already by following
[this guide](https://samilops2.gitbook.io/vita-troubleshooting-guide/shader-compiler/extract-libshacccg.suprx).
It must be extracted from your own console; without it, `vitaGL` / `vitaShaRK` cannot
compile the game's GLSL shaders at runtime.

### 3. Prepare the game files from your iOS `.ipa`

Run the included data preparation script on your PC against your `.ipa`:

```sh
python3 tools/prepare_dust_data.py --ipa /path/to/Dust.ipa --out dust_data
```

What this script does automatically:
- Extracts the ARMv7 thin Mach-O slice (`DAET_iOS.armv7`).
- Copies the required Mono/Xamarin `.exe`, `.dll`, `.aotdata.armv7`, `.monotouch-32/`,
  `Info.plist`, `OpenTK-1.0.dll.config`, and `Content/` files.
- Packs the 1,675 voice clips in `Content/voice/` into a single 4 KB-aligned `voice.pak`
  archive so the Vita's FAT32 filesystem does not bottleneck on thousands of tiny files.
- Transcodes English cutscene `.mp4` files to Vita-compatible `960x544` H.264 Main@L3.1 +
  AAC 44.1 kHz (use `--all-langs` to include other languages, or `--skip-video` if you do
  not have `ffmpeg` installed).

### 4. Copy the prepared files to your PS Vita

Copy the **contents** of `dust_data/` into `ux0:data/dust/` on your PS Vita.
Include the hidden folder **`.monotouch-32/`**. Check that these paths exist after copying.

```text
ux0:data/dust/DAET_iOS.armv7
ux0:data/dust/DAET_iOS.exe
ux0:data/dust/voice.pak
ux0:data/dust/.monotouch-32/Xamarin.iOS.dll
ux0:data/dust/Content/...
```

Transfer options (fastest first):
- **SD2Vita / microSD:** Insert the card into your PC and enable hidden files in your file manager.
- **USB:** Open VitaShell, press `Select` (set to USB mode), and copy via PC.
- **FTP:** Open VitaShell, press `Select` (FTP mode), and transfer via FileZilla.

### 5. Install the VPK

Download `dust_vita.vpk` from the [Releases](../../releases) page, copy it to `ux0:`, and
install it with VitaShell (`X` → confirm). Launch **Dust: An Elysian Tail** from the
LiveArea.

### 6. Recommended (Optional)

- [PSVshell](https://github.com/Electry/PSVshell/releases) overclocked to **500 MHz CPU /
  222 MHz GPU** noticeably improves frame pacing in heavy weather and boss arenas.

## Controls

The loader emulates an Apple MFi Extended Gamepad (`GCController`) plus front touchscreen:

| PS Vita | Action |
| --- | --- |
| Left Stick / D-Pad | Move / Navigate menus |
| Right Stick | Camera pan |
| Cross (`X`) | Jump / Confirm |
| Circle (`O`) | Fidget projectile / Back |
| Square (`[]`) | Attack |
| Triangle (`/\`) | Dust Storm |
| L / R | Dodge left / Dodge right |
| Rear Touch Left / Select | L2 (MFi Left Trigger / Secondary trigger) |
| Rear Touch Right | R2 (MFi Right Trigger / Special combo `LT+RT`) |
| Start | Pause menu |
| Front Touchscreen | Full touch UI support |

## Technical Highlights & Optimizations

- **Render Resolution (`848x480` → `960x544`):** Raises the internal iPad render target
  to `848x480` (+23.7% pixels over the default 432p low-mem target, matching Vita's
  `960:544` aspect ratio within 0.11%) with hardware viewport scaling and zero HUD clipping.
- **Shader Tap Reduction:** Optimizes full-screen post-processing fragment shaders
  (`bloom` 19→5 taps, `refract` 6→4 taps, `blur` 15→5 taps, `pause` 12→5 taps) for
  SGX543MP4+ while preserving brightness, alpha, and color grading (`filter.xnb` untouched).
- **Streaming Native C MS-ADPCM Decoder:** Intercepts uncompressed `SoundEffectReader`
  MS-ADPCM `.xnb` files (music, weather, and `voice.pak` clips) at the VFS layer and
  streams native ARM-decoded 16-bit PCM directly into Mono's buffers — cutting music load
  stalls by ~7–9x (e.g. `glade.xnb`: ~9.3s → ~1.0s) and eliminating up to 36 MB of
  transient GC allocations.
- **Memory & VRAM Architecture:** Segregated 216 MB contiguous RWX GC arena (top-down for
  large temporary buffers, first-fit for small/medium allocations), dedicated 36 MB OpenAL
  PCM pool, and ARM NEON 2×2 downscaling for oversized (`>= 1100x1100`) RGBA sprite and
  portrait sheets.

## Reporting Bugs

Please open a [GitHub issue](https://github.com/dtwnkhung/dust-an-elysian-tail-vita/issues/new) and include the following details.

- Vita model (1000 / 2000 / PSTV), firmware, storage type, plugins and CPU/GPU overclock.
- The release version of the VPK you installed.
- The chapter or area, what you were doing, and a screenshot or video if possible.
- The log file `ux0:data/dust/dust_vita.log`. **Copy it before you launch the game again,
  because it is overwritten on every launch.**
- If the game crashed, the newest `psp2core-*.psp2dmp` file in `ux0:data/`.

## Known Issues (Alpha)

- **Frame rate** — Periodic gameplay samples from a short opening session had a median of
  33 FPS and a low of 17 FPS. Scripted tests recorded 24–25 FPS during the Final Boss
  fight and 21–32 FPS in the Blackmoor Mountains blizzard.
- **Long sessions are untested:** Audio memory already went past its reserved pool in a
  short session, so stability over long play is unknown.
- **First-load audio hitch (~0.5–1.0s):** Large music tracks still have a brief ~0.5–1.0s
  loading pause on first entry while streaming 16 MB PCM into OpenAL.
- **Cutscene videos:** Requires `ffmpeg` transcoding during `prepare_dust_data.py`; if
  skipped (`--skip-video`), cutscenes gracefully advance without blocking progression.
- **Online services** — Game Center achievements and iCloud saves are unavailable.
  The game stores local saves in `ux0:data/dust/save/`.

## Build Instructions (For Developers)

Requires [VitaSDK](https://vitasdk.org/) with `vitaGL`, `vitaShaRK`, `SceShaccCgExt`, and
`mathneon` installed in your `$VITASDK` sysroot.

```sh
git clone https://github.com/dtwnkhung/dust-an-elysian-tail-vita.git
cd dust-an-elysian-tail-vita
cmake -B build_vita .
cmake --build build_vita -j
```

Output artifacts:
- `build_vita/dust_vita.self`
- `build_vita/dust_vita.vpk`

## ❤️ Support the Project

If you enjoy my work and would like to support future game ports,
consider buying me a coffee. Donations are completely optional
and greatly appreciated!

[![Ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/quangnhat99905)

## Credits

- **Dean Dodrill / Humble Hearts** for creating *Dust: An Elysian Tail*.
- [TheFloW](https://github.com/TheOfficialFloW) for `kubridge`, `FdFix`, and pioneering
  ARMv7 binary loader techniques on PS Vita.
- [Rinnegatamante](https://github.com/Rinnegatamante) for `vitaGL` and `vitaShaRK`.
- [bythos14](https://github.com/bythos14) for maintaining `kubridge`.
- The PS Vita homebrew community for documentation, tooling, and inspiration.

## License

MIT License — see [LICENSE](LICENSE).  
`third_party/kubridge` is MIT-licensed by Andy Nguyen — see
[third_party/kubridge/LICENSE](third_party/kubridge/LICENSE).  
The MIT License does **not** cover the *Dust: An Elysian Tail* artwork in `sce_sys/`
(or the in-game screenshots in `screenshots/`).

## Disclaimer

*Dust: An Elysian Tail* is a trademark of Humble Hearts LLC. The game and its artwork
are the property of their respective owners. All rights reserved.

The work presented in this repository is not "official" and is not produced, endorsed, or
sanctioned by Humble Hearts LLC or any owner(s) of the aforementioned trademark(s).
