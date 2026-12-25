# Apple Silicon port

This directory tracks the work needed to run the recompiled game natively on
arm64 macOS. It records evidence and decisions that can become focused pull
requests for this repository or for the underlying xboxrecomp project.

The port must preserve the repository's existing legal boundary: game data,
disc images, extracted files, generated game code, shader caches, and converted
assets stay on the developer's machine. See
[CONTRIBUTING.md](../../CONTRIBUTING.md) and [LEGAL.md](../../LEGAL.md).

## Priorities

1. Build and run the game on Apple Silicon.
2. Make the runtime paths needed for gameplay portable: memory, kernel,
   graphics, input, audio, storage, and video.
3. Keep the local disc-to-build workflow reproducible without committing its
   inputs or generated outputs.
4. Separate reusable xboxrecomp fixes from MechAssault 2-specific changes so
   they can be proposed upstream.
5. Port the installer, scenario editor, and auxiliary GUI tools after the
   campaign has been accepted. Command-line tools needed to build or diagnose
   the game are not deferred.

## Current state

As of 2026-12-24, on upstream 1.2.7. [issues.md](issues.md) has the detail and
[ROADMAP.md](../../ROADMAP.md) the measurements.

| Area | Works | Missing or unproven |
|---|---|---|
| Game | Boots from a validated disc dump and plays the title menu, the Main Hub and the first mission, including quitting to the hub and going back in. | The rest of the campaign, bot matches and custom scenarios haven't been tried. |
| Graphics | A Metal renderer that keeps everything on the GPU, at 1920x1080 and 16:9 by default, with nothing falling back to the CPU in those scenes. See [renderer.md](renderer.md). | Button prompts are sometimes misplaced or overlap their icon (AS-025). Thin coloured lines around lamps and vehicles are unclassified. Scene loads freeze the picture for 0.2-0.5 s. |
| Speed | On an M5, the 180-second first-mission run averages 198 FPS from a cold cache and 206 FPS from a warm one, with no frame over 20 ms. | One run of each on 1.2.7. No other Mac has been measured. |
| Input | Keyboard with `RECOMP_KEYBOARD=1`, in two [fixed layouts](settings.md#keyboard): number pad, or W/A/S/D. SDL controller mapping and hotplug pass synthetic tests. | The W/A/S/D layout and physical controllers haven't been tested in play. No rebinding, mouse aiming or keyboard prompts. |
| Audio | The emulated Xbox audio chip plays through SDL and keeps real time. Its two sound programs run as native code when generation has made their [settings file](settings.md#threads-and-sound). | Nobody has checked it through speakers. Rare dropouts are possible. |
| Movies | Play through the game's own decoder, or are skipped with `--safe-start`. | Some look corrupted, the startup ones included (AS-007). Upstream's FFmpeg player isn't ported. |
| Memory and devices | Xbox memory on 16 KB pages, and trapped device registers decoded from arm64 instructions. See [runtime.md](runtime.md). | |
| Quitting | Closing the window, a macOS Quit request, SIGINT and SIGTERM all end the game cleanly, and a save in progress is finished first. See [host.md](host.md#quitting). | |
| Settings and packaging | Environment variables only: [settings.md](settings.md). | No app bundle, installer, launcher or settings page. The scenario editor is Windows-only. |

The runtime in this repository isn't a clean copy of one xboxrecomp release. It
declares version 0.9.0, the trimmed toolkit README describes v0.13.0, and both
include later project-specific work. The survey in [upstream.md](upstream.md)
is pinned to v0.18.0; read it before writing or importing a runtime fix.

## Milestones

| Milestone | Status | Exit condition |
|---|---|---|
| AS0: Baseline | Done | A documented, repeatable arm64 macOS configure attempt identifies failures without modifying or committing game data. |
| AS1: Portable build graph | Done | The runtime and a game host target compile with Apple Clang for arm64. Platform-specific sources and dependencies are selected explicitly. |
| AS2: Guest initialization | Done | A locally generated build loads the supported retail XBE, maps guest memory, initializes the kernel bridge, and reaches the guest entry point. |
| AS3: First frame | Done | The game creates a window and presents a correct frame through a non-D3D11 path. |
| AS4: Playable loop | In progress: the first mission can be controlled from the keyboard; a physical controller and save/restart are untested | Controller/keyboard input, storage, timing, and enough graphics work to enter and play a mission. |
| AS5: Media parity | In progress: audio runs but hasn't been checked by ear; movies can look corrupted | APU audio and required movie playback work with recoverable device errors. |
| AS6: Distribution | Not started | A self-contained macOS app can be built locally; signing, notarization, updater/installer work, and editor support are tracked separately. |

Passing a milestone requires a recorded command, host details, result, and a
small reproducible test. "Compiles" and "runs" are separate results.

## Documentation map

To build and play, read in this order: [tools.md](tools.md),
[generation.md](generation.md), [build.md](build.md), then
[settings.md](settings.md).

- [settings.md](settings.md): keyboard layouts, the main Mac settings, where
  saves and logs are, and known launch problems.
- [renderer.md](renderer.md): how the Metal renderer works, what still falls
  back to the CPU, and the shader cache.
- [ROADMAP.md](../../ROADMAP.md): the performance plan and every measurement.
- [baseline.md](baseline.md): pinned revisions, reproducible path inventory,
  Windows invariants, and strict generator/patch baseline.
- [formats.md](formats.md): game containers and resource formats, existing
  parsers, and unknowns.
- [tools.md](tools.md): repository tooling, host dependencies, performance
  measurement, and the upstreaming workflow.
- [data-types.md](data-types.md): guest/host ABI and serialized data rules that
  matter on arm64.
- [issues.md](issues.md): prioritized, evidence-backed port issue register.
- [upstream.md](upstream.md): current xboxrecomp main/PR survey and the rules
  for integrating its Apple Silicon work.
- [disc-validation.md](disc-validation.md): private retail-input validation
  boundaries and sanitized results.
- [runtime.md](runtime.md): reconciled portable runtime behavior, tests, and
  lifecycle constraints.
- [generation.md](generation.md): deterministic private generation, patch,
  FastCode, and asset-validation workflow.
- [build.md](build.md): native arm64 core and host graph, target boundaries,
  test commands, and validation records.
- [abi.md](abi.md): verified private-header adaptation, arm64 conformance
  tests, complete generated-core audit, and guest-entry contract inventory.
- [host.md](host.md): native SDL/AppKit shell, worker lifecycle, private
  per-user paths, structured logging, and signal-chain boundary.
- [architecture.md](../architecture.md): the static recompilation pipeline and
  the Windows architecture.
- [fact-index.md](../fact-index.md): searchable long-form research already in
  the repository.

## Evidence rules

Use one of these labels when adding a claim:

- **Confirmed:** directly supported by source, build output, or a repeatable
  test.
- **Observed:** seen in one local run with the command and environment recorded.
- **Hypothesis:** a plausible explanation that still needs a discriminating
  test.
- **Resolved:** the former failure and its regression test are both recorded.

Do not put private paths, usernames, disc file listings, extracted game
content, generated C, game strings, screenshots, or hashes not already allowed
by the upstream project into these documents. Refer to repository source paths
and sanitized diagnostics instead.
