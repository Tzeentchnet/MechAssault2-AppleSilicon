<p align="center"><img src="docs/img/banner.jpg" alt="MechAssault 2 PC Recomp" width="100%"></p>

# MechAssault 2 for Apple Silicon Macs

A native arm64 macOS port of [MechAssault 2 PC Recomp](https://github.com/Mazillion/MechAssault2-PC-Recomp), the unofficial recompiled port of MechAssault 2: Lone Wolf (Xbox, 2004). It runs the game's own code, recompiled for Apple Silicon, with a Metal renderer and an SDL/AppKit host. There's no Rosetta, Wine or full emulator involved.

**This is a work in progress for developers.** There's no Mac app, installer or release. To try it, you build it yourself from a dump of your own US disc. This repo and its history contain no game files, and no generated game code either.

Not affiliated with Microsoft, Day 1 Studios, the upstream project's author, or anyone who owns BattleTech / MechWarrior.

> **Playing on Windows?** Use the [upstream project](https://github.com/Mazillion/MechAssault2-PC-Recomp) and its [releases](https://github.com/Mazillion/MechAssault2-PC-Recomp/releases/latest). This fork is based on upstream 1.2.7. The Windows code here isn't built for release, and nothing here is tested on Windows.

## Where it stands

Tested on an M5 Mac at 1920×1080. The goal was 30 FPS or more in the menus and in missions, and that bar is now met by a wide margin. The mission figure is the lower of two runs on upstream 1.2.7 (198 and 206); the other two were measured on 1.1.5.

| Scene | FPS |
|---|---|
| Title menu | 138 |
| First mission, 180 s of active play | 198 |
| Campaign hub (Main Hub) | 267 |

What works:

- The game boots from your own validated disc dump, plays through its startup sequence, and reaches the title menu, the campaign hub and the first mission.
- In the first mission you have control: moving, turning the camera and firing all work. The two latest 180-second runs had no frame over 20 ms, though a rare longer one is still possible. Quitting to the hub and going back into the mission also works without shader-compile hitches.
- Graphics are drawn entirely on the GPU through Metal, with no CPU fallback in the tested scenes. The original CPU renderer stays in as a reference (`RECOMP_PB_BACKEND=cpu`).
- 16:9 widescreen at 1920×1080 by default, with the HUD widened to fit. `RECOMP_RENDER_WIDTH`/`RECOMP_RENDER_HEIGHT` change the size and `RECOMP_PRESERVE_ASPECT=0` keeps the original 4:3 view.
- The game keeps a list of the shaders it has used in `~/Library/Caches/MechAssault2/` and compiles them at the next launch, so a scene doesn't stutter the second time you see it.
- Closing the window or choosing Quit ends the game cleanly, and waits for a save in progress to finish.
- Code generation from your disc runs natively on the Mac, with the same checks as the Windows installer.

What doesn't work yet:

- **Input:** the keyboard has to be turned on with `RECOMP_KEYBOARD=1` and has two fixed [layouts](docs/apple-silicon/settings.md#keyboard). The default one moves with the number pad. `RECOMP_KEYBOARD_LAYOUT=pc` uses W/A/S/D instead, but hasn't been tried in the game yet. Upstream's PC input layer isn't on the Mac: no rebinding, no mouse aiming, no mouse in the menus, no keyboard button prompts. Physical controllers go through SDL but haven't been tested in play.
- **Sound** runs through SDL and keeps time, but nobody has checked that it plays properly through speakers.
- **Videos**, including the ones at startup, play through the game's own decoder and can look corrupted. Start with `--safe-start` to skip them. Upstream's FFmpeg video player hasn't been ported.
- **Button prompts:** menu text is sometimes in the wrong place or overlaps its button icon, such as the green A next to "Select".
- **Loading** a scene can freeze the picture for 0.2–0.5 s.
- **Coverage:** only the first mission and the hub have been played. The rest of the campaign, bot matches and custom scenarios haven't been tried on the Mac.
- **Startup:** now and then a launch stops at boot with a `Templates.mgf` disc error. Launching again fixes it.
- **Windows-only parts:** the installer, the scenario editor, the launcher and the upscaled texture packs are still Windows only.

The detailed plan and every measurement are in [ROADMAP.md](ROADMAP.md). The [issue register](docs/apple-silicon/issues.md) tracks what's known to be broken.

## How the port works

The game code is the same static recompilation of the Xbox executable that upstream uses (via [xboxrecomp](https://github.com/sp00nznet/xboxrecomp)), compiled for arm64 with Apple Clang. The Mac-specific parts:

- **Host:** an SDL/AppKit app that owns the window, input, audio and presentation, and runs the game on its own thread.
- **ABI:** arm64 versions of the x86 behaviour the generated code relies on: unaligned access, x87 rounding and comparisons, stack cleanup, 64-bit `long`, and so on, each with its own conformance test.
- **Memory:** the Xbox memory layout mapped onto macOS's 16 KB pages, with hardware register access caught by signal handlers and decoded from arm64 instructions.
- **Graphics:** a Metal backend (`nv2a_metal.mm`) that runs the Xbox GPU's command stream on the GPU. It covers vertex programs translated to Metal shaders, register combiners compiled into specialised fragment shaders, render targets and textures kept on the GPU, and occlusion queries answered without stalling.
- **Audio:** the Xbox audio chip is still emulated, as upstream does, and its output goes out through SDL.

## Building

You need an Apple Silicon Mac with Xcode or the Command Line Tools (including the Metal toolchain), CMake 3.20+, Ninja, SDL2 and OpenSSL from Homebrew, and Python 3.13. You also need a dump of your own US (NTSC) MechAssault 2 disc. PAL and Japanese discs aren't supported.

1. Set up the Python environment: `tools/apple_silicon/setup.sh`.
2. Generate the game code from your disc, outside this repository: [generation.md](docs/apple-silicon/generation.md).
3. Configure and build `mechassault2_recomp_guest` against that generated code: [build.md](docs/apple-silicon/build.md).
4. Run it against your validated game folder: [settings.md](docs/apple-silicon/settings.md) has the command, the controls and known launch problems.

Keep the disc image, extracted files, generated code, logs and shader caches out of Git. The docs explain where each one goes.

`tools/apple_silicon/check.sh <xboxrecomp v0.18.0 checkout>` runs the port's dependency checks and focused tests. `tools/apple_silicon/perf_probe.sh` measures frame rate, frame pacing and GPU time in the menu or a mission (`--mission --active --seconds 180`), along with the 30 FPS acceptance verdict. [docs/apple-silicon/](docs/apple-silicon/README.md) has the rest.

## What upstream adds on Windows

Upstream's Windows build has a full PC layer on top of the game:

- Any resolution, frame rates up to 360 FPS
- Rebindable keyboard, mouse and controller input
- Offline bot matches in every multiplayer mode
- A scenario editor for custom missions and maps

The game-side code for these is in this repo, inherited from upstream 1.2.7, but none of it has been brought up or tested on the Mac yet. See the [upstream README](https://github.com/Mazillion/MechAssault2-PC-Recomp#readme) for details, and [docs/](docs/README.md) for upstream's notes on how the port, the bots and the editor work.

## Credits

- [MechAssault 2 PC Recomp](https://github.com/Mazillion/MechAssault2-PC-Recomp) by Mazillion, the Windows port this fork is built on
- [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) by sp00nz, the recompiler toolkit and runtime
- [xemu](https://github.com/xemu-project/xemu), for the audio and GPU code the runtime adapts
- [MGF-Explorer](https://github.com/LarvalExtract/MGF-Explorer) by LarvalExtract, for the MGF archive format
- [SDL](https://www.libsdl.org/), for the Mac window, input and audio
- Dear ImGui, FFmpeg, Capstone and the rest listed in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)
- Day 1 Studios and Microsoft Game Studios, for making the game

AI coding tools were used in making this project.

## Legal

This is a free fan project and it will never be sold. MechAssault, Xbox and Microsoft are trademarks of Microsoft. BattleTech, MechWarrior and BattleMech are trademarks of their owners. MechAssault 2: Lone Wolf is © Microsoft Corporation. This project isn't affiliated with or endorsed by any of them.

The banner on this page comes from the upstream project. It was made under Microsoft's "Game Content Usage Rules" using assets from MechAssault 2: Lone Wolf, and isn't endorsed by or affiliated with Microsoft.

The project's own code is MIT licensed, see [LICENSE](LICENSE). Rights holders, see [LEGAL.md](LEGAL.md).
