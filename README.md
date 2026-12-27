<p align="center"><img src="docs/banner.png" alt="Left 4 Dead 2 VR Standalone" width="640"></p>

<p align="center"><img src="docs/gameplay1.gif" alt="Gameplay on the headset: a horde at the door" width="420"> <img src="docs/gameplay2.gif" alt="Gameplay on the headset: shooting in the mall" width="420"></p>

Left 4 Dead 2 with the L4D2VR mod, running on the headset itself (Meta Quest), with no PC while you play.

The VR mod is **[L4D2VR by sd805](https://github.com/sd805/l4d2vr)**, the original mod. This project puts it on the headset.
The build below uses version 1.1.8 from [keyou91's fork](https://github.com/keyou91/l4d2vr).

**This repository holds source code only. You need your own copy of Left 4 Dead 2 on Steam.** No game files, no
translated game code and no APK are here or will be offered: you build the app on your PC from your own copy.

Made with AI assistance. A fan project, not affiliated with or endorsed by Valve or Meta.

## How it works

- The game's 32-bit x86 DLLs are translated to C on your PC (static recompilation) and compiled for arm64.
- `l4d2vr/host/` stands in for Windows, Steam, SteamVR (through OpenXR) and Direct3D's Vulkan needs.
- The L4D2VR mod's `d3d9.dll` (a DXVK build) is translated the same way.

## State

| Headset | State |
|---|---|
| Quest 2 | Main target. Levels play; heavy fights run well below 72 pictures a second |
| Quest 3S | Runs. About 50-59 new pictures a second in a standing-crowd test. SpaceWarp gives a black screen there |
| Quest 3 | Treated like the 3S, never tried |

- Workshop mods: `.vpk` files in `/sdcard/L4D2VR/left4dead2/addons` (or one folder down) are turned on at start.
- Multiplayer: the headset hosting and a PC joining over Wi-Fi worked once. Joining from the headset is untested.
  No Steam matchmaking, no voice chat.

## Building

This was developed on one Windows 10 PC. The steps below describe its scripts; **they have not been tried from a
fresh clone**, so expect to adjust paths.

Needed:

- Left 4 Dead 2 (Steam), installed
- The [L4D2VR mod release](https://github.com/keyou91/l4d2vr/releases) (1.1.8), unpacked into `l4d2vr/modzip/`
- That mod's source in `l4d2vr/modsrc/` (`git clone --recurse-submodules https://github.com/keyou91/l4d2vr.git`),
  for the Vulkan headers
- A `buildtools/` folder next to `l4d2vr/` with: `android-sdk` (NDK 30.0.16248370, build tools, platform tools),
  `jdk`, `ghidra`, `ninja`, `msys64` (with ucrt64 Python)
- A work folder at `E:\l4d2vr` (the path is written into several scripts) and many gigabytes free

Order, from `l4d2vr/`:

1. `tools\translate.ps1` translates the game's DLLs (long).
2. `tools\build-quest.ps1 -KeepGoing` builds `E:\l4d2vr\build-a64\l4d2vr-quest.apk`.
3. `adb install -r <apk>`, then `tools\push-quest.ps1` copies the game files the app needs to the headset.

The first script reads three Microsoft runtime DLLs from your Windows folder and keeps copies in `E:\l4d2vr\in`;
the APK is built from those copies, so a Windows update does not break an existing translation.

## Settings

`/sdcard/L4D2VR/picture.txt` on the headset explains its own options.

## Legal

Read the [legal terms](LEGAL.md). Licence: [MIT](LICENSE) for this project's own code; see [NOTICE](NOTICE.md) for the rest.
