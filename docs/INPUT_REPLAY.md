# Input recording and replay

Input replay is a developer diagnostic. It works with keyboard and mouse or a controller, with no in-game setting to enable it. Run the same executable and game image for both sessions.

## Linux

From the repository root, using the Linux Release build:

```sh
cd out/build/linux-release
mkdir -p userdata/replays
XBE_INPUT_RECORD="$PWD/userdata/replays/first-mission.input" ./Bulletproof
XBE_INPUT_REPLAY="$PWD/userdata/replays/first-mission.input" ./Bulletproof
```

For a portable release, run the same commands from the extracted directory containing `Bulletproof` and `assets/`. The built `Bulletproof_portable` target can also be used from its prepared portable directory.

Use **F4** during recording to mark a moment of interest. Close the game normally to finish the recording. The record path is overwritten on launch. Use a new filename to retain an earlier session. The gameplay and menus receive neutral input after the final replay frame. You can still close the application from the host window.

## Windows

From the extracted portable directory, in PowerShell:

```powershell
New-Item -ItemType Directory -Force userdata/replays | Out-Null
$env:XBE_INPUT_RECORD = Join-Path $PWD 'userdata/replays/first-mission.input'
& .\Bulletproof.exe
Remove-Item Env:XBE_INPUT_RECORD

$env:XBE_INPUT_REPLAY = Join-Path $PWD 'userdata/replays/first-mission.input'
& .\Bulletproof.exe
Remove-Item Env:XBE_INPUT_REPLAY
```

## Starting state and synchronization

- Both sessions start at boot. Prepare both with the same initial `userdata/settings.toml`, bindings, display mode, resolution, frame rate cap, and game profile and save data. To avoid overwriting a real profile, use separate portable test directories seeded with identical starting data. For a fresh campaign, start each with no existing profiles and select **Continue without saving** or create the same temporary profile through the recorded sequence.
- Allow a portable build to finish its first-launch recompilation before collecting a diagnostic. Replay can execute actions that write settings or saves, so keep diagnostic runs separate from personal data.
- The recording groups pad polls, mouse camera queries and deltas, and weapon-wheel samples by the guest's `D3DDevice_Swap` boundary. Samples retain their order within each stream. Frame and F4 marker timestamps are elapsed microseconds for aligning logs and captures. Replay advances on guest swaps, and the timestamps do not drive a wall-clock scheduler.
- The format is `XBER_INPUT 2`. It extends XBER-Cross commit `3f457755f2379cb88d265dd22979dfc399fe2474` with pre-handler pad samples and Bulletproof's desktop camera and menu state. XBER-Cross v1 recordings are rejected because they lack these signals.
- This is input replay rather than a save state or a deterministic simulation. Loading, FMVs, guest timers, AI, thread scheduling and different counts of input polls or camera updates can change outcomes. Extra queries consume neutral samples. Prefer short runs, keep the same frame rate, and use markers plus visual comparison to check alignment before drawing conclusions. Host shortcuts, ImGui and interactive binding capture are outside the recorded gameplay input.
