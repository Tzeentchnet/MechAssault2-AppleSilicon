# Controls, settings and logs on the Mac

The Mac build has no launcher, settings file or settings page yet. Everything is
an environment variable, set when you start the game:

```sh
MA2_GAME_DIR="<private destination>/game_files" \
RECOMP_KEYBOARD=1 RECOMP_KEYBOARD_LAYOUT=pc \
  <private-build>/mechassault2_recomp_guest --safe-start
```

`--safe-start` skips the movies, which can look corrupted on the Mac, the
startup ones included. [host.md](host.md#launch-and-settings) covers
the other command-line options, and
[generation.md](generation.md#what-you-end-up-with) where `game_files` comes
from.

## Keyboard

The keyboard is **off** unless `RECOMP_KEYBOARD=1` is set, and the window must
have focus. There are two layouts. The default one moves with the number pad, so
on a Mac keyboard without one add `RECOMP_KEYBOARD_LAYOUT=pc`.

| Xbox control | Default layout | `pc` layout |
|---|---|---|
| Left stick: forward, back, left, right | Numpad 8 / 2 / 4 / 6 | W / S / A / D |
| Right stick: up, down, left, right | I / K / J / L | I / K / J / L |
| Right trigger (fire) | 3 | V or left mouse button |
| Left trigger | 1 | C or right mouse button |
| A / B / X / Y | Z / X / A / S | Space / F / R / Q |
| White / Black | Q / E | 1 / 2 |
| D-pad | Arrow keys | Arrow keys |
| Start | Return | Return or Escape |
| Back | Delete (Backspace) or Escape | Delete (Backspace) |
| Left / right stick click | Shift / Control | Shift / Control |

Xbox A confirms in menus: press Z, or Space with `pc`.

The default layout has been played in the first mission. The `pc` layout has
only been checked at the input layer (2026-12-24): each key gives the right
control, but nobody has played the game with it yet.

Neither layout can be rebound, and moving the mouse doesn't aim. Upstream's
rebinding, mouse aiming and keyboard prompts aren't on the Mac yet. SDL game
controllers work alongside the keyboard, but nobody has tested one in play.

## Game and window

| Variable | Default | What it does |
|---|---|---|
| `MA2_GAME_DIR` | none, required | The `game_files` folder extracted from your disc. See the rules below. |
| `RECOMP_KEYBOARD` | `0` | `1` turns the keyboard on. |
| `RECOMP_KEYBOARD_LAYOUT` | number pad layout | `pc` selects the W/A/S/D layout. |
| `RECOMP_WINDOW_WIDTH`, `RECOMP_WINDOW_HEIGHT` | `960`, `540` | Window size in points, not pixels. |
| `RECOMP_RENDER_WIDTH`, `RECOMP_RENDER_HEIGHT` | `1920`, `1080` | Size the scene is drawn at, in pixels. |
| `RECOMP_PRESERVE_ASPECT` | `1` | `1` widens the view to the render size's shape. `0` keeps the original 4:3 view. |
| `RECOMP_PAUSE_ON_FOCUS_LOSS` | `1` | `0` keeps the game running when its window loses focus. |
| `RECOMP_MUTE_IN_BACKGROUND` | `1` | `0` keeps the sound on when the window loses focus. |
| `RECOMP_APP_NAP` | `0` | `1` lets macOS slow the game down when its window is hidden. |

The game refuses to start unless `MA2_GAME_DIR` meets all of these:

- It's an absolute path with no `.` or `..` in it.
- No folder in the path is a symbolic link. That rules out `/tmp`, for example.
- Every folder in the path belongs to you or root, and only its owner can write
  to it. That rules out `/Users/Shared`. The last folder must belong to you.
- `ma2.xbe` in it is a regular file that belongs to you, not a link.

Keep the `pc_assets` folder next to `game_files`. The game looks there for its
[native sound settings](#threads-and-sound).

## Renderer

You don't need these to play. They exist to compare one path with another when
something looks wrong or slow. [renderer.md](renderer.md) explains the parts.

| Variable | Default | What it does |
|---|---|---|
| `RECOMP_PB_BACKEND` | `metal` | `cpu` uses the CPU reference renderer, which runs at a few frames a second. |
| `RECOMP_METAL_UPSCALE` | `metalfx` | `linear` stretches the frame to the window without MetalFX. |
| `RECOMP_METAL_DEPTH` | hardware depth | `exact` rounds depth to the Xbox's integer steps. Slower. |
| `RECOMP_METAL_CACHE` | `1` | `0` ignores the saved shader list. |
| `RECOMP_METAL_SPECIALISE` | background | `0` uses only the generic combiner shader; `sync` compiles each variant before its first draw. |
| `RECOMP_METAL_VERTEX_PROGRAMS` | background | `0` runs vertex programs on the CPU; `sync` compiles each before its first draw. |
| `RECOMP_VERTEX_PULL` | `1` | `0` fetches vertex data on the CPU. |
| `RECOMP_METAL_TEXTURE_ROWS` | `1` | `0` decodes textures one texel at a time. |
| `RECOMP_METAL_VISIBILITY` | asynchronous | `sync` waits for the GPU at each occlusion report. |
| `RECOMP_METAL_PRESENT` | `1` | `0` sends frames to the window through the CPU. |

## Threads and sound

| Variable | Default | What it does |
|---|---|---|
| `RECOMP_FRAME_QOS` | `1` | `0` runs the game and pushbuffer threads at normal macOS priority instead of user-interactive. |
| `RECOMP_APU_QOS` | `1` | The same for the audio threads. |
| `RECOMP_AUDIO_BUF_SAMPLES` | `1024` | Audio buffer size: multiples of 256, from 256 to 2048. |
| `RECOMP_AUDIO_BUF_COUNT` | `4` | Number of audio buffers, 2 to 8. |
| `RECOMP_APU_DSP_PARAMS` | `pc_assets/dsp_params.ndsp` next to `game_files` | Another location for the native sound settings. |
| `RECOMP_APU_NATIVE_DSP` | `1` | `0` runs the sound programs in the slower interpreter. |

The Xbox's two sound programs run as native code when the game finds
`dsp_params.ndsp`, which the last [generation](generation.md#reproduce) command
makes from your disc. Without a valid one the sound still plays, but through an
interpreter that needs more CPU time. The private log says which you got:
`[APU-NATIVE] loaded DSP parameters`, or `using interpreter fallback`.

At normal priority, other work on the Mac could take the cores these threads
needed. That caused bursts of sound dropouts and occasional long frames. The
raised priority makes both rarer; it hasn't been shown to remove them.

## Saves, caches and logs

| What | Where |
|---|---|
| Saved games | `~/Library/Application Support/MechAssault2/Saved Games` |
| Shader list | `~/Library/Caches/MechAssault2/metal-shaders.bin` |
| Logs | `~/Library/Logs/MechAssault2` |

The normal log, `host.jsonl`, holds fixed messages with no paths or game data.
Each launch adds to it. The game's own output is discarded unless you ask for
it:

| Variable | What it does |
|---|---|
| `MA2_PRIVATE_DIAGNOSTICS=1` | Writes the game's output to `runtime-private.log` in the same folder, replacing the one from the last launch. **Don't share this file:** it can contain private paths and symbols from the generated code. |
| `RECOMP_PERF=1` | Adds frame rate, frame pacing and Metal counters to that log. |
| `RECOMP_AUDIO_STATS=1` | Adds audio queue and dropout counts. |
| `RECOMP_METAL_FINGERPRINT=1` | Checks whether each frame differs from the one before. On by default with `RECOMP_PERF`; `0` turns it off. |
| `RECOMP_STALL_WATCH=<ms>` | With `RECOMP_PERF`, reports what each thread was doing when a frame is late. The limit is 50 ms by default and must be at least 10; `0` turns it off. |

[tools.md](tools.md#measuring-performance) explains how to take a repeatable
measurement with `perf_probe.sh`. [host.md](host.md#deterministic-diagnostic-input)
covers scripted input.

## Known launch problems

- **The game shows its disc error screen at boot.** Some launches stop with
  `[DISC-ERROR] archive=D:\Templates.mgf` in the private log: 3 of 9 on
  2026-12-15. The cause isn't known. Quit and start again.
- **The launch hangs before the first frame.** SDL and CoreAudio can deadlock
  while starting. It's intermittent. Automated runs avoid it with
  `SDL_AUDIODRIVER=dummy SDL_AUDIO_DRIVER=dummy`, which also means no sound.
- **A second copy exits with status 3.** Only one instance can run at a time,
  measuring runs included.
