# 50 Cent: Bulletproof PC Port

![50 Cent: Bulletproof PC Port](docs/images/cover.png)

![Windows](https://img.shields.io/badge/Windows-3b82f6?style=flat-square)
![Linux](https://img.shields.io/badge/Linux-4b5563?style=flat-square)
![Vulkan](https://img.shields.io/badge/Vulkan-b91c1c?style=flat-square)
![4K](https://img.shields.io/badge/4K-525252?style=flat-square)
![120 FPS](https://img.shields.io/badge/120%20FPS-15803d?style=flat-square)
![MIT License](https://img.shields.io/badge/MIT%20License-7c3aed?style=flat-square)

Play *50 Cent: Bulletproof* on modern PCs with **4K resolution, up to 120 FPS, widescreen support, enhanced graphics and mouse and keyboard controls**.

An unofficial native PC port of the original Xbox game for Windows and Linux, powered by static recompilation and Vulkan. Designed to preserve the original game while introducing modern PC features and quality-of-life improvements. No emulator required.

## Features

### Graphics & Display

- **Vulkan renderer:** High-resolution rendering with adjustable 3D render scale (50–200%) and VSync.
- **Up to 120 FPS:** Select between 30, 60, 90 and 120 FPS, with game timing adapted for higher frame rates.
- **Up to 4K:** Eight resolution presets across widescreen (16:9) and classic (4:3) aspect ratios.
- **Widescreen support:** Hor+ widescreen rendering with corrected object visibility, proper 3D proportions, HUD scaling and positioning.
- **Anisotropic filtering:** Adjustable texture filtering up to 16x.
- **Anti-aliasing:** Optional SMAA 1x High for smoother edges.
- **AMD FidelityFX CAS:** Adjustable Contrast Adaptive Sharpening (0–100%) for improved image clarity.
- **Display modes:** Windowed, borderless and fullscreen.
- **Native PC settings menu:** Dedicated PC Port Settings menu integrated into the original pager interface.

### Controls & Interface

- **Mouse and keyboard:** Mouse aiming, adjustable sensitivity and remappable controls.
- **Controller support:** Play with an Xbox controller.
- **HD input icons:** High-resolution keyboard, mouse, Xbox 360 and PlayStation button prompts.
- **Adjustable FOV:** Customize the field of view from 80% to 120%.
- **Hide HUD:** Option to disable the gameplay HUD for a cleaner experience.

### Gameplay & Audio

- **Skip intro movies:** Optional automatic skipping of startup videos.
- **FMV aspect ratio:** Switch between Original and Fill presentation modes for campaign FMVs. Startup movies, logos, age rating screens and loading screens preserve their original 4:3 presentation.
- **Cinematic black borders:** Option to disable black borders during in-engine cutscenes.
- **Extended corpse duration:** Optional longer corpse persistence while preserving native entity limits.
- **Enhanced audio compatibility:** Improved DirectSound support, including amplitude and pitch envelopes, audio filtering and 3D sound.
- **Gameplay timing:** Adapted gameplay and input timing for modern PCs.
- **Exit confirmation:** Prevent accidental game closures with a confirmation dialog.

### Native PC Experience

- **Native PC port:** Available on Windows and Linux.
- **Automatic recompilation:** Game code is prepared automatically on first launch.
- **Portable and offline:** No installer, external compiler or internet connection required to play.
- **Improved stability:** Runtime fixes, crash diagnostics and automatic log preservation.

![Gameplay screenshot](docs/images/gameplay.png)

## In-game settings

PC-specific settings are integrated directly into the game's original pager interface.

| Menu | Available settings |
| --- | --- |
| **Options → Keyboard & Mouse** | Mouse sensitivity, remappable controls and walking key |
| **Options → Audio** | Sound effects, voice-over and music volume |
| **Options → PC Port Settings → Display** | Resolution, window mode, frame rate limit, VSync and aspect ratio |
| **Options → PC Port Settings → Graphics** | Render scale, anisotropic filtering, FidelityFX CAS and SMAA |
| **Options → PC Port Settings → Cinematics** | Skip intro movies, FMV aspect ratio and cinematic black borders |
| **Options → PC Port Settings → Gameplay** | Field of view, HUD visibility and corpse duration |

Existing settings and key bindings are preserved when updating from previous versions.

## Supported resolutions

| Preset | Widescreen (16:9) | Classic (4:3) |
| --- | ---: | ---: |
| 720p | 1280 × 720 | 960 × 720 |
| 1080p | 1920 × 1080 | 1440 × 1080 |
| 1440p | 2560 × 1440 | 1920 × 1440 |
| 2160p | 3840 × 2160 | 2880 × 2160 |

## Download and installation

Get the latest available build from [GitHub Releases](https://github.com/Atecep/50Cent-Bulletproof-PC-Port/releases).

1. Download the Windows `.zip` or Linux `.tar.xz` package.
2. Extract the archive to a writable folder.
3. Place your supported original Xbox game ISO inside the `assets/` folder.
4. Launch `Bulletproof.exe` on Windows or `./Bulletproof` on Linux.
5. Allow the game to finish its automatic first-launch preparation.

Subsequent launches reuse the compiled game files. Saves, settings and the compiled game are stored locally in `userdata/`. Keep this folder when moving or updating your installation.

**You must provide your own supported copy of the game. No original game files are included.**

> **Important:** The GNU Sources archive and GitHub's automatic Source Code archives are intended for developers and are not playable builds. Download the Windows `.zip` or Linux `.tar.xz` portable package instead.

## System requirements

| Component | Requirement |
| --- | --- |
| Windows | Windows 11 (64-bit) |
| Linux | 64-bit Linux with glibc 2.35 or newer (Ubuntu 22.04 baseline) |
| CPU | x86-64-v2 compatible processor |
| GPU | Vulkan 1.2 support and compatible graphics drivers |

Linux also requires the system C++ runtime, zlib, a Vulkan loader and a desktop session. Performance and available fullscreen modes depend on your hardware, operating system and display.

See the [supported disc revision](docs/BUILDING.md#portable-host-without-game-assets) and [build documentation](docs/BUILDING.md) for technical details.

## Compatibility and known issues

The port has been tested through the opening campaign gameplay on Windows and Linux. The full campaign has not yet been validated, and other disc revisions are not currently validated.

Community testing is welcome. Report bugs, crashes, installation problems and campaign compatibility through [GitHub Issues](https://github.com/Atecep/50Cent-Bulletproof-PC-Port/issues).

When reporting a crash, include the relevant log file from `userdata/logs/`:

- `bulletproof.log` — Current session log.
- `bulletproof.prev.log` — Previous session log.

Remove any personal information before sharing logs. Do not upload original game files, generated code or saves.

[Campaign Compatibility Tracker](docs/CAMPAIGN_COMPATIBILITY.md) · [Known Issues](docs/KNOWN_ISSUES.md)

## Credits and license

Thanks to the original developers of *50 Cent: Bulletproof* and the contributors who made this project possible.

This port builds on [XboxXBERecomp](https://github.com/TGP482/XboxXBERecomp) by TGP482, which credits [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) for its function layout and hook design.

The port's own contributions are released under the [MIT License](LICENSE). Third-party components retain their respective licenses. See [Third-Party Notices](THIRD_PARTY_NOTICES.md) and [Licensing](docs/LICENSING.md).

This is an independent fan project and is not affiliated with or endorsed by the game's rights holders. All rights to the original game and trademarks belong to their respective owners.
