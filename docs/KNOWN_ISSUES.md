# Known issues and coverage

## Campaign compatibility

The full single-player campaign has been completed on Linux during development of v1.0.0, with no significant outstanding gameplay issues reported at completion.

See the [Campaign Compatibility Tracker](CAMPAIGN_COMPATIBILITY.md) for coverage and instructions on reporting additional results.

## Graphics and display

- **Overlapping surfaces:** Some areas may exhibit minor texture flickering (z-fighting), including overlapping pipe geometry in the opening mission. Investigation identified overlapping geometry in the original game data. The issue has also been observed in another recompilation project.
- **Profile creation:** Intermittent flickering in the profile creation keyboard interface has been reported by players. It has not been reproduced consistently by the developer.
- **Fullscreen modes:** Available physical fullscreen modes depend on the display, graphics driver and compositor. Borderless mode can render at a different internal resolution from the monitor. Wayland may constrain available fullscreen modes; emulated fullscreen modes are supported.
- **Aspect ratios:** Classic 4:3, widescreen 16:9 and ultrawide 21:9 are supported. Other aspect ratios, including 32:9, are not officially supported.
- **Frame pacing:** Hardware and scene complexity can affect frame times, particularly at 120 FPS. Application presentation timings do not necessarily represent physical display scanout.

## Gameplay

- **Extended corpse duration:** Some original mission scripts depend on corpse removal. Extended mode triples eligible native lifetimes up to 30 seconds, without shortening longer native lifetimes. If waiting for an objective transition is undesirable, use Default to retain original corpse timing.

## Technical notes

The Linux NWFSX idle backoff is bounded and specific to the title worker. Windows keeps the existing scheduling by default. A complete signaling contract for the relevant guest tables remains unproven. Keep the existing VBlank, lifecycle and audio behavior when investigating pacing.

## Reporting issues

Report reproducible problems through [GitHub Issues](https://github.com/Atecep/50Cent-Bulletproof-PC-Port/issues). Include the port version, system specifications, settings, reproduction steps and, where relevant, redacted logs from `userdata/logs/`.

Do not upload original game files, generated code or saves.
