<p align="center"><img src="docs/banner.png" alt="Left 4 Dead 2 VR Standalone" width="640"></p>

<p align="center"><img src="docs/gameplay1.gif" alt="Gameplay on the headset: a horde at the door" width="420"> <img src="docs/gameplay2.gif" alt="Gameplay on the headset: shooting in the mall" width="420"></p>

Left 4 Dead 2 in VR, running on the headset itself (Meta Quest), with no PC while you play.

The VR mod is **[L4D2VR by sd805](https://github.com/sd805/l4d2vr)**, the original mod. This project puts it on the
headset. The converter uses release [V0.8.3 of keyou91's fork](https://github.com/keyou91/l4d2vr/releases/tag/V0.8.3)
(mod version 1.1.8).

**There is no APK to download.** You make it on your own PC from your own copy of the game, with the converter below.
The APK it makes contains code from the game, so **keep it to yourself and do not share it**.

Made with AI assistance. A fan project, not affiliated with or endorsed by Valve or Meta.

## What you need

- Left 4 Dead 2 bought and installed on Steam, on a Windows 10 or 11 PC
- A Meta Quest headset with [developer mode](https://developers.meta.com/horizon/documentation/native/android/mobile-device-setup/)
  turned on, and a USB cable
- About 20 GB free on the PC, and about 15 GB free on the headset
- An internet connection (the converter fetches its build tools)
- Time: the conversion took about two hours on a PC with 12 processor threads and 16 GB of memory. It runs by itself

**The converter is new.** It has made the APK on one Windows 10 PC with the tools already
present. Its tool downloads, the `-Install` step and playing an APK it made have not been tried yet.

## How to make it

1. Get this project: green **Code** button, **Download ZIP**. Unzip it into a short folder **with no spaces in the
   path**, such as `C:\l4d2vr`.
2. Plug in the headset and allow USB debugging inside it.
3. Double-click **`Convert.bat`**. It finds the game, checks its version, lists the tools it needs and asks before
   downloading them. Google's Android tool asks you to accept its licence.
4. When it finishes, put it on the headset from a command window in that folder:

       Convert.bat -Install

   This installs the app and copies the game files it needs (about 14 GB). Steps already done are not repeated.
5. On the headset, open **Unknown sources** in your app library and start **Left 4 Dead 2 VR**. Allow file access if
   asked.

If it stops, it says why, and running it again goes on where it left off. Details are in `work\convert.log`.

| Problem | What to do |
|---|---|
| "game files differ from the version this was made for" | Steam updated the game, or a mod changed its DLLs. Verify the game files in Steam; if it still differs, this project needs an update |
| Game not found | `Convert.bat -Game "D:\Steam\steamapps\common\Left 4 Dead 2"` |
| "path has a space" | Move the folder, for example to `C:\l4d2vr` |
| No headset found | Developer mode on, cable in, USB debugging allowed in the headset |
| Black screen with sound | Remove a `spacewarp` line from `picture.txt` |

## What works

| Headset | State |
|---|---|
| Quest 2 | Main target. Levels play; heavy fights run well below 72 pictures a second |
| Quest 3S | Runs. About 50-59 new pictures a second in a standing-crowd test. SpaceWarp gives a black screen |
| Quest 3 | Treated like the 3S, never tried |
| Quest Pro | Never tried |

Known gaps:

- No Steam: no friends, matchmaking, official servers or achievements sync
- No voice chat. The scoreboard button shows nothing
- Throwing, pulling objects and reloading by hand are untested
- Multiplayer: the headset hosting with a PC joining over Wi-Fi worked once. Joining from the headset is untested

## Playing

- Controls are the L4D2VR mod's. **Y** (left controller) opens the pause menu. The **grip** reloads.
- **Mods:** copy `.vpk` files to `L4D2VR/left4dead2/addons` on the headset (one subfolder is fine). New ones are turned
  on at the next start.

## Settings

Text files in the `L4D2VR` folder on the headset. Edit, save, and restart the game.

`picture.txt`, one word per line:

| Line | Effect |
|---|---|
| `lite` | Default. Smaller picture, smoothed edges: the most frames |
| `fast` / `full` | Bigger / full-size picture, slower |
| `sharper` | Slightly larger `lite` picture |
| `highgraphics` | High shader and effect detail |
| `handreload` | Reload by hand (untested) |

`multiplayer.txt`: `alone` (default), `host`, or `join <address>`; `name <your name>` sets what others see. Players
need their own copy of the game, the same maps and the same network.

## How it works

- The game's 32-bit x86 DLLs are translated to C on your PC with Ghidra and `fgm/tools/pc2c.py` (static
  recompilation), then compiled for arm64.
- `l4d2vr/host/` stands in for Windows, Steam, SteamVR (through OpenXR) and what Direct3D needs from Vulkan.
- The mod's `d3d9.dll` (a DXVK build) is translated the same way.

## Credits

- [L4D2VR](https://github.com/sd805/l4d2vr) by sd805 and contributors; [keyou91's fork](https://github.com/keyou91/l4d2vr)
- [DXVK](https://github.com/doitsujin/dxvk), inside the mod
- [Ghidra](https://github.com/NationalSecurityAgency/ghidra), OpenXR and Vulkan headers by Khronos, Direct3D headers
  from mingw-w64 / Wine

Licence: [MIT](LICENSE) for this project's own code; see [NOTICE](NOTICE.md) for the rest and [LEGAL](LEGAL.md) for the terms of use.
