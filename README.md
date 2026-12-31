# The Legend of Zelda: Ocarina of Time for the AGSP console

A native ARM version of *The Legend of Zelda: Ocarina of Time* (N64, 1998) for the AGSP, an RK3036 retro console (two Cortex-A7 cores at 1.2 GHz, Mali-400 graphics, 32-bit ARM Linux). It is the game's own code compiled for the console, with its own drawing and sound. It is not an emulator.

**Status:** finished, tested on the console, and in the AGSP Game Tool.

The console port is on the [`agsp-arm-port`](https://github.com/jjjwelch/Ocarina-Of-Time-X-AGSP/tree/agsp-arm-port) branch. The default branch is the project it was made from.

## You need your own ROM

The **USA (Rev 2, "1.2")** release, `.z64`, SHA-1 `41b3bdc48d98c48529219919015a1af22f5057c2`. No game data is in this repository.

## What it does

* The whole game, from Ship of Harkinian 9.3.1
* 1280x720 in 16:9, with more to see at the sides
* 60 pictures a second where the console manages it, else 30, with everything moving smoothly in between the game's own 20 steps
* The picture rate is chosen as you play, from how long the graphics chip was measured to take
* Starts in about three seconds, and saves on a thread of its own

## Getting it onto the console

The [AGSP Game Tool](https://github.com/jjjwelch/AGSPGameTool) (Windows) makes the finished game folder from your ROM. Copy it to `Games/Native/` on the SD card and start it from the Native Launcher.

## Controls

| Game | Standard / PlayStation pad | The console's own joystick |
| --- | --- | --- |
| A: action | A / Cross | A |
| B: sword | X / Square | B |
| Z: target | L2 or R2 | Trigger (right bumper) |
| R: shield | L1 or R1 | Menu (left bumper) |
| C buttons | right stick; also Y / Triangle (up), B / Circle (down) | Select + D-pad |
| Move | left stick or D-pad | stick |

Player 1 is the first pad that is plugged in or paired; the console's own joystick comes after those. Any button can be moved on the
[AGSP Game Tool](https://github.com/jjjwelch/AGSPGameTool)'s Controls tab, which writes a `buttons.txt` next to the game. Hold **Home** (the PS button) for about a second to leave.

## Settings

`oot.ini` next to the game: `renderheight` (720), `renderwidth`, `widescreen`, `fps`, `audiolatency`, `novsync`. They are explained in the [README that comes with the game](https://github.com/jjjwelch/Ocarina-Of-Time-X-AGSP/blob/agsp-arm-port/arm/package/README.txt).

## How it is put together

The game is Ship of Harkinian in [`Shipwright`](https://github.com/jjjwelch/Ocarina-Of-Time-X-AGSP/tree/agsp-arm-port/Shipwright) with [`libultraship`](https://github.com/jjjwelch/Ocarina-Of-Time-X-AGSP/tree/agsp-arm-port/libultraship) under it, both shared with the Xbox version; what is the console's own there is under `LUS_ARM`. libultraship's drawing, windows, input and sound output are replaced by [`arm/src`](https://github.com/jjjwelch/Ocarina-Of-Time-X-AGSP/tree/agsp-arm-port/arm/src):

* `gfx_arm.c` turns the game's display lists into one compact description of the picture; the N64's colour combiner is multiplied out into a few small shaders, and fog and light go into the vertices
* `gpu_draw_arm.c` draws it with OpenGL ES 2 on a thread of its own, with the shaders built at the start
* `oot_host.cpp` and `window_arm.cpp` stand in for the parts of libultraship that are not needed any more
* `AlsaAudioPlayer.cpp` puts the sound out; the N64's mixer in `soh/mixer.c` is NEON code
* `arm_*.c` is what the console ports share: pads, settings, logs and the way back to RetroArch

[`tools/arm/test`](https://github.com/jjjwelch/Ocarina-Of-Time-X-AGSP/tree/agsp-arm-port/tools/arm/test) runs the game on a PC under qemu, with made-up pads and pictures saved to files.

## Building

```
OOT_SDL=PATH python3 tools/arm/build_arm.py     # build-arm/oot.arm
```

The compiler is `pip install ziglang`; the static SDL2 all these ports use is built by [`build_sdl.sh`](https://github.com/jjjwelch/Diddy-Kong-Racing-X-AGSP/blob/agsp-arm-port/tools/arm/build_sdl.sh). The game's data, `oot.o2r`, comes from your ROM (the Game Tool makes it): it is git-ignored, and not to be shared. `tools/arm/audit_clean.py ROM` checks that nothing of it is in the repository.

## Where it comes from

[Ocarina-Of-Time-X](https://github.com/Team-Resurgent/Ocarina-Of-Time-X) by Team Resurgent, made from [Ship of Harkinian](https://github.com/HarbourMasters/Shipwright) and [libultraship](https://github.com/Kenix3/libultraship).

The original README, about the Xbox version, is kept as [README.xbox.md](README.xbox.md).
