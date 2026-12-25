# Native macOS host shell

The macOS graph builds two native arm64 executables:

- `mechassault2_recomp` is the public-data host shell. It opens an SDL/AppKit
  window, pumps events on the process main thread, and runs a synthetic worker.
- `mechassault2_recomp_guest` is available only when the private generated
  source directory and ABI overlay are supplied. It validates an
  owner-controlled extracted retail directory, initializes memory, kernel,
  storage, APU, USB, generated dispatch, and the NV2A executor, then enters the
  retail XBE on the off-main worker.

The private target boots to the title menu, the Main Hub and the first mission,
drawing through the [Metal renderer](renderer.md). Controls, settings and log
files are in [settings.md](settings.md).

## Launch and settings

Build the executable as described in [build.md](build.md), then launch it
directly; the Windows launcher is not used:

```sh
_work/apple-silicon/game-no-generated/mechassault2_recomp --help
_work/apple-silicon/game-no-generated/mechassault2_recomp
```

When the private target has been configured as described in
[build.md](build.md), launch it only against the `game_files` folder that
[generation](generation.md#what-you-end-up-with) extracted and checked:

```sh
MA2_GAME_DIR="<private destination>/game_files" \
  <private-build>/mechassault2_recomp_guest --safe-start
```

[settings.md](settings.md#game-and-window) lists what the game checks about that
path. Don't use the smaller `game_files` in the generation workspace, `_work`.
One diagnostic run against the generation workspace
reached generated entry and then faulted at `0x70ABCDEF11` while
`sub_000788C0__fast` followed guest marker `0xABCDEF01`. Restoring the validated
runtime directory eliminated the fault and survived the bounded entry probe.
Treat this signature as invalid runtime input; do not weaken memory or manifest
validation to bypass it.

Metal is the default renderer; `RECOMP_PB_BACKEND=cpu` selects the CPU
reference. Any other value fails before memory or device startup. The renderer
hands finished frames to the window's `CAMetalLayer`, and the main thread draws
them; SDL/AppKit still owns the window. The guest also enables the
asynchronous file I/O and heap reclamation this title needs before kernel
initialization.

The public shell defaults to a resizable 960x540 logical window,
`safe_start=false`, and `smoke=false`. `RECOMP_WINDOW_WIDTH` and
`RECOMP_WINDOW_HEIGHT` change the window; the game's render size is separate.
Closing the window, SIGINT, or SIGTERM requests cooperative shutdown.

- `--smoke` opens, pumps, and closes the real framebuffer host and exits after
  at least three successful pumps and a worker-start handshake. It does not
  render test frames or run guest code.
- `--safe-start` keeps the public shell behavior deterministic and, in the
  private guest, rearms one movie-skip request for every startup and campaign
  movie screen. Each update consumes the request once, then follows the normal
  seek/stop or completion result, allowing existing exit slots to release the
  movie rather than returning from arbitrary decoder callers. Nested and
  sequential movie state has focused synthetic coverage. A 140-second retail
  route confirms that the one-shot lifecycle leaves the Day 1 logo, passes
  difficulty selection and mission loading, and reaches an active first-mission
  scene without presenting the corrupted campaign movie.
- `--guest-init-only` is private-target-only. It validates and initializes the
  retail runtime, but deliberately skips generated entry so startup/teardown
  can be tested without executing game code.
- `--help` prints usage without creating per-user directories. Unknown or
  positional arguments fail without echoing their contents.

Orderly shutdown and a successful smoke return 0; invalid arguments return 2,
an instance conflict returns 3, and other host failures return 1.

For an isolated, deterministic headless check from the repository root:

```sh
mkdir -p _work/apple-silicon/host-smoke-home _work/apple-silicon/host-scratch
HOME="$PWD/_work/apple-silicon/host-smoke-home" \
TMPDIR="$PWD/_work/apple-silicon/host-scratch" \
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy \
  _work/apple-silicon/game-no-generated/mechassault2_recomp --smoke --safe-start
```

This is about the SDL framebuffer path, which the public shell uses and the
private guest uses only when a frame can't be presented by the GPU. It attempts
accelerated presentation and may use software presentation if acceleration is
unavailable. The shell reports the actual choice as `presentation_accelerated`
or the explicit warning `presentation_software`; neither is an NV2A/game renderer. The dummy driver
normally selects software. A window, texture, or pump failure is an error.

### Deterministic diagnostic input

The SDL host can schedule input against its own game-facing key state without
injecting desktop events:

```sh
RECOMP_KEYBOARD=1 \
RECOMP_INPUT_LATCH=1 \
RECOMP_UI_SCRIPT='18000:key=13down,24000:key=13up,32000:key=13down,38000:key=13up'
```

`RECOMP_UI_SCRIPT` is a comma-separated list of `<milliseconds>:<action>`
entries. Supported actions are `key=<virtual-key>`, `key=<virtual-key>down`,
`key=<virtual-key>up`, and `close`. A tap sends down then up in one scheduled
action. `RECOMP_INPUT_LATCH=1` retains the press edge until the guest
acknowledges it, which matters when frames are slow, as with the CPU renderer.
Virtual key 13 is Return and maps to Xbox Start in the legacy keyboard layout.
The script clock begins when the SDL host opens, before private guest
initialization. For diagnostic startup that can approach the retail deadline,
set `RECOMP_UI_LIVE` to an owner-controlled command file and append the same
actions, one per newline, only after the structured `guest_entry` event. This
keeps menu timing relative to generated entry rather than variable host
initialization time. The POSIX SDL presenter now implements this append-only
file path; previously only the Windows presenter consumed it, so a macOS run
ignored all queued keys and ended at the watchdog. The framebuffer regression
now appends a Return action after opening the host and requires the latched
press.
This diagnostic is covered by the framebuffer host regression and has advanced
the retail UI through the campaign hub, difficulty selection, mission loading,
and active first-mission execution.

## Ownership and teardown

While the window is open the host tells macOS that a user-initiated,
latency-critical activity is running, so a hidden window isn't slowed by App
Nap (`RECOMP_APP_NAP=1` allows it). The game, pushbuffer and audio threads ask
for user-interactive priority.

The process main thread alone invokes `xbox_FramebufferHostOpen`,
`xbox_FramebufferHostPump`, and `xbox_FramebufferHostClose`; the shell rejects
those operations from other threads. The private guest normally presents GPU
frames through the Metal renderer. Frames the GPU can't present go through a
bounded guest-memory handoff instead. Both are drawn on the main thread.

The joinable worker initializes a distinct host thread-local context and
monotonic start time, then runs its supplied initializer followed by its
callback on that same off-main thread. In the private target that initializer
establishes guest register TLS, memory, device, and dispatch state before entry.
Its stop request is synchronized and wakes a waiting callback. The main thread
requests stop and successfully joins the worker **before** closing the SDL
window, restoring handlers, releasing the instance lock, or closing other
resources. It checks SDL video/event ownership on close. Synthetic worker
initialization has a three-second monotonic deadline; private retail
initialization has a bounded 120-second deadline because validated guest memory,
kernel, storage, audio, USB, and renderer setup has exceeded both 30 and 60
seconds under heavy diagnostics or host load. Callback completion has a
five-second monotonic deadline before the blocking `pthread_join`. On a missed
deadline the process terminates without tearing resources out from under the
worker, rather than detaching it or reporting success. Arbitrary blocking thread-exit destructors cannot be
timed out by `pthread_join` on macOS; the synthetic callback installs none, and
the retail guest path must ensure its thread-exit cleanup also terminates.
A CPU diagnostic replay that missed the former 60-second deadline subsequently
reached `guest_kernel_ready`, `host_ready`, and `guest_entry` under the
120-second policy without a guest fault.

The public shell's worker TLS is not guest state. The private initializer now
establishes the guest register set, stack, TIB, XBE TLS, generated dispatch,
thread-scoped intercepted exit, and MMIO producer registration on that same
worker. Kernel-created guest threads register independently.

### Quitting

Closing the window, a macOS Quit request, SIGINT and SIGTERM all follow the same
path:

1. The host calls `ma2_guest_request_stop`, then waits up to five seconds for
   the game worker.
2. Each guest thread leaves at the edge of its next outermost kernel call
   ([kernel_bridge.c](../../kit/source/runtime/src/kernel/kernel_bridge.c),
   `guest_stop_point`). It never leaves at raised IRQL, and it releases any
   guest locks it holds. Blocked waits and sleeps on guest threads end early.
3. Save files are written in place on macOS, so the stop waits for open ones to
   close, plus a quarter of a second for the next file of the same save. It
   never waits longer than two seconds
   ([guest_stop.c](../../kit/source/runtime/src/platform/guest_stop.c)).
4. The worker waits up to 2.5 seconds for the other guest threads, and up to
   half a second for a device interrupt that is still running guest code. It
   then tears down the devices, memory and renderer, and logs
   `guest_cleanup_passed`. The process exits with status 0.

A thread that loops without making a kernel call can't be stopped this way.
Guest memory and the fault handlers then stay in place, and the process ends
with `worker_failed` and status 1.

**Tested in the real game on 2026-12-24.** The first round quit during startup,
the title menu, movies, a mission load, a fight, the pause menu, the Main Hub
and a save. It ended cleanly in 35 of 36 runs, usually within 0.3 seconds. The
one failure was a device interrupt running at the moment of teardown, which is
why step 4 waits for it. After that fix 45 of 45 runs were clean: 44 at boot,
the title menu or a movie, and one in the mission. The window was closed by
script; clicking the real close button hasn't been tested.

## Paths, instance lock, and privacy

The host requires an existing absolute `HOME` owned by the effective user. It
creates these standard per-user directories, with bounded paths:

| Purpose | Directory |
|---|---|
| Application support and lock | `~/Library/Application Support/MechAssault2` |
| Saved games (private guest only) | `~/Library/Application Support/MechAssault2/Saved Games` |
| Cache | `~/Library/Caches/MechAssault2` |
| Structured log | `~/Library/Logs/MechAssault2` |

Directories are created with mode 0700 subject to the process umask; the lock
and log are restricted to 0600. Paths, including the lock/log filename and
terminating byte, must fit in 1024 bytes. Overlong, relative, root,
control-character, or `.`/`..`-component homes are rejected. The final `HOME`
component and each created/opened `Library` component are opened without
following symlinks; files must be regular, owned by the effective user, and not
hard-linked.
Failures are reported without printing a path. `HOME` is the documented base,
which also permits the isolated smoke test above.

There are two mandatory locks: a UID-specific Mach bootstrap service in the
current login bootstrap namespace and an advisory lock on the persistent
`host.lock` in Application Support. The first prevents simultaneous instances
with different `HOME` values in the same login namespace; the second also
prevents instances using the same home in different namespaces. A conflicting
instance fails with an instruction to close it and retry. The lock file is not
unlinked, avoiding inode-replacement races; process death releases both locks.
Distinct bootstrap namespaces *and* distinct home directories are separate
profiles and are not globally serialized. The shell uses the macOS
`bootstrap_register` API, which Apple marks deprecated; registration may also
be denied in restricted/sandboxed contexts. Either failure is explicit, not a
fallback.

Host logs are fixed-vocabulary JSON lines written to the original stderr and
appended to `host.jsonl`; no argument, environment value, path, SDL error string, signal
address, register, or stack is interpolated. Runtime/SDL stderr is suppressed
while the shell is active because those strings can contain private paths;
the shell emits sanitized, actionable status instead, including presentation
mode and failures. OS crash reports and diagnostics produced independently of
this process are outside that logging policy.

## Signals and the guest-entry handoff

Before SDL or the worker starts, the shell installs its signal handlers on the
main thread. Inherited custom handlers for its managed signals are rejected
without modification: Darwin's `sigaction` query does not reliably expose an
inherited `SA_RESETHAND` flag, so replacing an unknown handler could silently
change its semantics. The error advises launching without that inherited
handler. An inherited ignored SIGINT/SIGTERM stays ignored. Otherwise those
signals only set a lock-free stop flag; orderly shutdown restores the original
dispositions.

For SIGBUS, SIGSEGV, SIGABRT, SIGILL, and SIGFPE, the handler uses only
lock-free atomics and async-signal-safe operations to write a fixed, redacted
signal record, restores the default disposition, and re-raises the signal.
An ignored synchronous fatal fault is treated as default rather than resumed.
Fatal termination is not an orderly join; the OS tears down the process and
releases its locks. The record is best effort, contains no fault address or
backtrace, and cannot survive every corrupted process or closed output sink.
The private guest installs its MMIO SIGBUS/SIGSEGV layer **after** this shell,
saves the shell's `sigaction`, handles only validated guest MMIO faults after
broker startup, and chains every unhandled fault with the original signal,
`siginfo_t`, and context. It removes the outer handler before shell
restoration. The signal handler itself performs only bounded decode, atomic
slot publication, and a nonblocking wake; device work runs on the prestarted
broker. Synthetic fault, lifecycle, and saturation tests cover this boundary,
and retail entry exercises it through APU, AC97, and OHCI startup.

## Focused validation

The native CMake tests exercise main-thread rejection, worker-local state,
initializer failure, early stop, bounded join and subsequent join, SDL teardown,
inherited-handler rejection, outer-handler chaining, and default signal
termination. Process tests use isolated synthetic homes and the dummy video
driver to check smoke lifecycle ordering, CLI errors, path/symlink rejection,
redaction, simultaneous instances (including different homes), signal shutdown,
fatal diagnostics, and lock reacquisition. See [build.md](build.md#focused-tests)
for the commands. Those public tests do not use retail data. Results from the
real game are in [ROADMAP.md](../../ROADMAP.md).
