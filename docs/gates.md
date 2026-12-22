# Gates

A gate is a check that must pass before a commit, a merge or a release. All gates run through one command,
`tools/gate.py`. The tool writes the result file; nobody writes a gate report by hand.

```
py -3.13 tools/gate.py quick                      # before every commit (target: under 10 minutes)
py -3.13 tools/gate.py task --base v2             # before a task branch is merged into v2
py -3.13 tools/gate.py quick --private <dir>      # also run the leak scan against a private tree
py -3.13 tools/gate.py quick --force              # ignore the cache and rerun everything
```

Options:

| Option | Default | Meaning |
|:--|:--|:--|
| `--base REF` | `main` on `release/*` branches, else `v2` | the commit range `base..HEAD` for the identity check and `git diff --check`; the base installer for `task` is built from the merge base of `REF` and `HEAD` |
| `--private DIR` | none | the private tree for the leak scan; without it the leak scan is skipped with a note |
| `--out DIR` | `%MA2_GATE_OUT%`, else `%SystemDrive%\MA2Gate` | cache, logs, builds and result files. Must be ASCII and outside your user profile. Several worktrees may share it: each gate run logs and works in its own `<out>/runs/<worktree>-<commit>-<pid>/` (`logs/`, `work/`; `work/` is deleted when the run ends, run folders older than 3 days are pruned), the cache file is merged under a lock and the base build is built once under a lock |
| `--force` | off | rerun every gate, ignoring the cache |
| `--low` | off | run the gate commands at below-normal priority |

Needs Windows 10/11, Git, the python.org Python pinned in `tools/deps.lock.json`, and for the game C tests and
`task` Visual Studio (or Build Tools) with the C++ x64 workload. `task` also needs Capstone in
`kit/toolkit/vendor/capstone` and SDL3 in `kit/defaults/SDL3` (`py -3.13 tools/fetch_deps.py --only capstone`,
`--only sdl3`, or `--from <name>=<folder>` for a local copy; checked with `--verify`).
Every child process runs without a window, so the gates can run on a PC in use. `--low` also runs the gate
commands at below-normal priority, for unattended runs; on a busy PC that can stretch a gate many times over
(the privacy scan took 457 s instead of 8 s while another build kept the CPU at 100%).

## Profiles

### quick

| Gate | What it checks | Inputs |
|:--|:--|:--|
| `privacy` | `tools/privacy_scan.py` over every file git would commit | everything |
| `identity` | every commit in `base..HEAD`: author and committer are the project identity, no co-author or generated-with trailer; and the identity git would use for the next commit here | the commit range |
| `versions` | `versions()` of `tools/build_release.py` (the version is the same in every place it is written) and the Python version pinned in `tools/deps.lock.json` | the version files |
| `py-installer` | `tools/run_suites.py`: every `tests/installer/test_*.py` in its own process, as the release tooling runs them (some suites patch installer modules for the whole process). Four suites at a time (`%MA2_SUITE_JOBS%`), the slowest first, 900 s per suite, 3600 s in all. The step passes only when the closing `N suites, 0 failed` line agrees with the exit code | `kit/`, `installer-exe/`, `report-helper/`, `relay/`, `tools/`, `tests/installer/`, `VERSION` |
| `py-release` | `unittest` over `tests/release/test_*.py` | `tools/release.py`, the version files, `kit/defaults/Docs/`, `.github/` |
| `py-gate` | `tests/test_gate.py` (this tool's own tests) | `tests/test_gate.py` (and the tool itself, like every gate) |
| `game-c` | `tests/game/run_tests.py`: the game-layer and runtime C unit tests (a test of code inside a large file, such as `kernel_bridge.c`, compiles a slice of the named functions copied out of the shipped file) | `tests/game/`, `kit/source/game/src/`, `kit/source/runtime/src/` |
| `switch-registry` | `tools/switch_registry.py check`, when the file exists | everything but `docs/` |
| `leak-scan` | `tools/leak_scan.py --private DIR`, when the file exists and `--private` is given | everything, plus the private tree's commit and status |
| `features` | `tools/features.py --static`: every switch a 2.0 feature lane lists in `tools/features.json` is off by default in `tools/switches.json` (see [features](#features)) | `tools/features.py`, `tools/features.json`, `tools/switches.json` |
| `utf8` | `tools/utf8_guard.py`: the game and editor builds pass MSVC `/utf-8`, or their hand-written C/C++ sources are ASCII outside comments; `.rc` files with non-ASCII need `#pragma code_page(65001)` | `kit/source/`, `editor/`, the tool |
| `diff-check` | `git diff --check` over `base...HEAD` and over uncommitted changes (whitespace errors) | everything, plus the commit range |

### linux (parked)

Not part of `quick`: the Linux port is parked for 2.0. `py -3.13 tools/gate.py linux` runs it alone.

| Gate | What it checks | Inputs |
|:--|:--|:--|
| `linux` | `tools/linux_check.py`: compiles the runtime and the game layer with GCC on Linux (in WSL from Windows) and compares the failing units, the error count and the files that include Windows headers outside the allowed places with `tools/linux_baseline.json`; any rise fails. Skipped with a note when WSL (or cmake, ninja, gcc, g++, python3 in it) is not available | `kit/source/`, `tools/linux_check.py`, `tools/linux_baseline.json`, `tools/linux/` |

The `linux` gate measures the port, it does not require it to be done: the counts may only fall. When one falls the
tool says so; run `py -3.13 tools/linux_check.py --update-baseline` and commit the baseline. `MA2_LIFTED_DIR` (or
`--lifted DIR`) points it at the generated code of an installed build; it is copied to the Linux work folder
(`~/ma2-linux/check`), never into the repository, and the numbers are then compared with the `lifted` baseline.
`MA2_WSL_DISTRO` picks the WSL distribution (default `Ubuntu`). The WSL toolchain and the generated code are not
part of the gate's input hash: rerun with `--force` after changing them.

### task

`quick`, then:

| Gate | What it does |
|:--|:--|
| `build` | Builds the installer of the merge base once and caches it by commit (`<out>/cache/base-<commit>/`), in a temporary detached worktree. Then builds this tree with `tools/build_release.py`. When nothing under `editor/` changed since the merge base it passes `--skip-editor` and packs the base build's editor; otherwise it builds the editor too. The new installer is kept as `<out>/task/installer-<commit>.exe`. |
| `kit-diff` | `tools/kit_diff.py` between the base installer and the new one. The result lists every packed file that differs, was removed or was added: the summary a reviewer needs. A difference is not a failure. |

The build refuses modified kit files (see `tools/build_release.py`), so commit before running `task`.

### rc

Not implemented in this tool yet; the 1.x release pipeline (`docs/releasing.md`) owns release gates. `rc` prints
what it will run (fresh install, update from the previous release, fault injection, low memory, window flows, the
full game matrix and soak, the binary privacy scan, the kept install) and exits with code 2.

### features

The merge check for the 2.0 feature lanes (Conquest, shadows, bots, editor). Each lane lists its `RECOMP_*` switches
in `tools/features.json` when it is merged. Build the merged branch once (a dev install, [building.md](building.md)
section 2), then:

```
py -3.13 tools/gate.py features --static                              # the registry check alone (also part of quick)
py -3.13 tools/gate.py features --shipped <1.2.3 install> --merged <merged install> --bot-map <file.ma2map> --locks <slot folder>
py -3.13 tools/gate.py features ... --on shadows                      # informational: B with that lane's switches on
```

`static`: every lane switch is in the registry with an off default (`0`, `unset`, empty); `unknown` is a warning, any
other default fails, a switch not in the registry yet is reported (lane not merged). The game check is `compare` with A =
the shipped install and B = the merged install, both with no switches (`tools/game_run.py` drops every `RECOMP_*` of the
calling environment), scenarios `bots2` (Team Destruction 2 against 2, the `.botrec` statistics against A's band) and
`menus`, `--runs 3`. B must not `FAIL`. Options `--scenarios`, `--runs`, `--seconds`, `--out`, `--low` pass through.

### compare

A whole-game A/B comparison: does configuration B play like configuration A, or better? Every feature switch 2.0
turns on goes through it before it becomes a default. A configuration is an installed game folder, `RECOMP_*`
switches and a label; A and B may be the same install with different switches.

```
py -3.13 tools/gate.py compare --a <game dir> [--a-env RECOMP_X=0 ...] --a-label off ^
                               --b <game dir> [--b-env RECOMP_X=1 ...] --b-label on ^
                               --bot-map <file.ma2map> --mission-map <file.ma2map> --locks <slot folder>
```

| Option | Default | Meaning |
|:--|:--|:--|
| `--scenarios` | `menus,campaign,bots,bots4` | `menus`: the title screen, then the main menu with the cursor moving; `campaign`: a campaign mission copy (`--mission-map`), `--quick-test`, the player walking and turning; `bots`: Team Destruction 4 against 4 with the human (`--bot-map`), `--quick-test`; `bots2`: Team Destruction 2 against 2 (not in the default list; the feature lanes' check); `bots4`: `bots` with the game held to 4 logical CPUs (`RECOMP_AFFINITY=55`), the weak 4-core PC |
| `--runs N` | 3 | launches per side and scenario, alternated A B A B ...; one warm-up launch of A first (shader and navigation caches; not counted; `--no-warmup` skips it) |
| `--seconds S` | 150 | measured seconds per launch, from `--settle` (10) seconds after the start marker |
| `--frame-limit` | 144 | the frame limit both sides run at |
| `--locks DIR` | `%MA2_GAME_LOCKS%` | the machine-wide game slot folder (`game.lock.0`, `game.lock.1`): the same folder every game launcher on the PC uses. The tool waits for a free slot and never takes or stops another tool's game |
| `--saves-seed DIR` | none | a save folder copied once into `<out>/saves` |
| `--out DIR` | `%MA2_GATE_OUT%\compare`, else `%SystemDrive%\MA2Gate\compare` | results, per-launch logs and bot recordings |
| `--low` | off | the game at below-normal priority (more noise in the numbers on a busy PC) |
| `--max-busy`, `--retries` | 0.7, 2 | a launch during which the whole PC was busier than this share is run again (other work on a PC in use); the busy launch is kept in the JSON under `discarded` |
| `--rejudge JSON` | | recompute the verdicts and the `.md` of an earlier result file |

Every launch goes through `tools/game_run.py`, the developer launcher's hidden launch (`RECOMP_FB_HIDDEN`, live command
file, silent audio device, own settings file, saves and scenario folder) with the game slots, plus `LOCALAPPDATA` and
`TEMP` redirected to `<out>/user`: logs, bot recordings and the shader and navigation caches never touch the player's
own folders. Both sides run with `RECOMP_PERF=1` and `RECOMP_AUDIO_STATS=1`.

Measured per launch, from the game's own log over the window: frame time median and p99 (`[PERF-PACING]`, 5-second
windows, frame-weighted), worst frame and frames over 33.3 ms, fps, XAudio2 underruns and stalls (`[XA2]`), GP/EP DSP
time (`[APU-TIME]`), `[HEALTH]` underrun/resync lines, `[CRASH]`/`[HANG]` lines, an exit before the close (crash) or
no exit after it (hang), how busy the PC was, and for bot matches the `.botrec` statistics through `tools/botrec.py`
(mean bot speed, share of time moving, events per minute).

Verdict per scenario, on the medians over the launches:

| Verdict | When |
|:--|:--|
| `FAIL` | B crashed, hung or did not start; B has more underruns or health warnings than A; B's median or p99 frame time is more than 3% worse than A's and outside A's own launch-to-launch range; a bot statistic is outside its band (A's range widened by 20% of A's median) |
| `NOISY` | B's frame time is more than 3% worse but inside the range A itself showed: run more launches |
| `BETTER` | no failure, and B clearly better: median or p99 frame time at least 3% better and below A's range, or fewer underruns |
| `PASS` | otherwise: B is no worse than A |

It writes `<out>/compare-<A>-vs-<B>-<time>.json` (every launch's numbers) and a short `.md` table. Exit code 0 when no
scenario fails. It is not part of `quick` or `task`: a full run is about 7 launches of 4 minutes per scenario.

## Results

Every run writes `<out>/gate-<profile>-<commit>.json` (`-dirty` is added to the commit when there are uncommitted
changes) and a short `.md` beside it. The JSON has, per gate: the status, the wall time in seconds, the hash of
its inputs, a note or one-line summary and the last 30 lines of its output. Full logs are in the run's `<out>/runs/<run>/logs/` (the result JSON names it under `logs`).

| Status | Meaning |
|:--|:--|
| `pass` | ran and passed |
| `fail` | ran and failed (or crashed, or timed out) |
| `cached` | passed before with the same inputs and the same `tools/gate.py`; not run again |
| `skipped` | not applicable: the tool is not present, or `--private` was not given |

Exit code 0 only when no gate failed; 1 otherwise; 2 for `rc`.

## The skip cache

Each gate declares its inputs as path globs. The tool hashes the content of the matching files (the git index
for unchanged files, the file on disk for modified and untracked ones), the gate's command, `tools/gate.py` itself
and the Python version. A gate whose hash equals the one of its last pass, and whose kept outputs still exist, is
reported as `cached`. A failed gate is always run again. The cache is `<out>/cache/gate-cache.json`.

## Adding a gate

Add one entry to `GATES` in `tools/gate.py`:

```python
{'name': 'my-check', 'profiles': ['quick'], 'cmd': ['{py}', 'tools/my_check.py'], 'inputs': ['tools/my_check.py', 'kit/**']},
```

- `name`: short id; also the cache key and the log file name.
- `profiles`: `quick` (also runs in `task`) or `task`.
- `cmd`: run in the repository root, hidden. `{py}` is the running Python, `{out}` the out folder, `{private}` the
  `--private` folder (the gate is skipped without it), `{base}` the base ref. Exit code 0 is a pass.
- `inputs`: path globs relative to the repository root. `**` is any depth, `*` stays inside one folder, `!glob`
  excludes. List everything the result depends on; too narrow a list lets a stale pass through.
- Optional: `requires` (files that must exist, else the gate is skipped as not present), `probe` (a command run
  before the gate when it is not cached; a non-zero exit skips the gate with its last output line), `timeout` in seconds
  (default 1800), or `fn` instead of `cmd` for a check written in the tool itself.
