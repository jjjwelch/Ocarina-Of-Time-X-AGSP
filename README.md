# The Legend of Zelda: Ocarina of Time for the AGSP console

The project behind the native ARM version of *The Legend of Zelda: Ocarina of Time* (N64, 1998) for the AGSP, an RK3036 retro console (two Cortex-A7 cores at 1.2 GHz, Mali-400 graphics, 32-bit ARM Linux). On the console it runs as a program of its own, not in an emulator.

**Status:** plays on the console, and is in the AGSP Game Tool. It has not had the re-write for speed that the newer ports got.

This repository holds the project the port was made from, unchanged. The console's own source code is not here yet: the finished console program is in the
[AGSP Game Tool](https://github.com/jjjwelch/AGSPGameTool).

## You need your own ROM

The **USA (Rev 2, "1.2")** release, `.z64`, SHA-1 `41b3bdc48d98c48529219919015a1af22f5057c2`. No game data is in this repository.

## What the console version does

* The whole game, from Ship of Harkinian
* 16:9, drawn at 360 lines as it comes (240 to 480 in `oot.ini`)
* Saves are kept in a save folder

## Getting it onto the console

The [AGSP Game Tool](https://github.com/jjjwelch/AGSPGameTool) (Windows) makes the finished game folder from your ROM. Copy it to `Games/Native/` on the SD card and start it from the Native Launcher.

## Controls

| Game | Standard / PlayStation pad | The console's own joystick |
| --- | --- | --- |
| A | A / Cross | A |
| B | X / Square | B |
| Z | L2 or R2 | Trigger (right bumper) |
| R | L1 or R1 | Menu (left bumper) |
| C-up, C-down | Y / Triangle, B / Circle | Select + stick |
| C-left, C-right | right stick | Select + stick |
| Move, menus | left stick or D-pad | stick |

Any button can be moved on the Game Tool's Controls tab, which writes a `buttons.txt` next to the game. Hold **Home** (the PS button) for about a second to leave.

## Settings

`oot.ini` next to the game: `renderheight` (360; 240 is the fastest, 480 the sharpest) and `aspect`.

## Where it comes from

[Ocarina-Of-Time-X](https://github.com/Team-Resurgent/Ocarina-Of-Time-X) by Team Resurgent, made from [Ship of Harkinian](https://github.com/HarbourMasters/Shipwright) and [libultraship](https://github.com/Kenix3/libultraship).

The original README, about the Xbox version, is kept as [README.xbox.md](README.xbox.md).
