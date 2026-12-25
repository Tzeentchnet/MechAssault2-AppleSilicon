# Apple Silicon issue register

This register is for port work that has evidence and a next test. General game
bugs still belong in the upstream issue tracker and factual reverse-engineering
findings belong in the fact wiki.

## Conventions

- Priority: **P0** blocks guest initialization or first frame; **P1** blocks
  normal gameplay; **P2** blocks a usable developer build; **P3** is deferred
  tooling or polish.
- Status: `open`, `in-progress`, `blocked`, `resolved`, or `deferred`.
- Evidence: `confirmed`, `observed`, or `hypothesis`, as defined in
  [README.md](README.md).
- Resolution requires both the fix and its regression/validation command.

## Issue status

Updated 2026-12-25.

| ID | Priority | Status / evidence | Problem | Next proof |
|---|---|---|---|---|
| AS-000 | P0 | resolved / confirmed | The runtime/toolkit mix was classified against pinned xboxrecomp v0.18.0 without replacing MA2-specific subsystems. | Keep the inventory and upstream pin current when reconciling later generic changes. |
| AS-001 | P0 | resolved / confirmed | The game and runtime graphs now select native arm64 macOS sources and gate RC, Win32 GUI, D3D11, XInput, and Windows packaging while retaining Windows configuration coverage. | Keep macOS host and private guest builds plus the MinGW structural gate passing. |
| AS-002 | P0 | in-progress / confirmed | The SDL/AppKit host and private guest play the title menu, the Main Hub and the first mission. Native settings, distribution and the rest of the campaign are missing. | Play further into the campaign with a physical controller, and check HUD, AI, audio, and save/restart. |
| AS-004 | P0 | resolved / confirmed | The first Metal backend was synchronous and could not count visible pixels, so almost every retail draw stayed on the CPU. It is now a GPU-resident renderer with exact visibility counts, and the title menu, Main Hub and first mission run with no declined draws ([renderer.md](renderer.md)). | Keep the `metal_backend*` tests passing. A probe run whose summary lists declined draws is a regression. |
| AS-005 | P0 | resolved / confirmed | Darwin fixed/OS-chosen mappings, mirrors, 16 KB protection constraints, guest allocation, teardown, and the validated XBE layout pass native synthetic and private retail startup. | Retain the mapping and neighboring-page regression suites. |
| AS-006 | P1 | in-progress / confirmed | SDL audio keeps real time. Dropouts in missions came from the audio threads running at default macOS priority; raising it (8b45c7d) cut runs with dropout bursts from 7 of 9 to 2 of 5. Audible output and device loss are untested. | Listen to the title and a mission on a real output device, and unplug the device during play. |
| AS-007 | P3 | deferred / confirmed | Movies use the game's own decoder, because the Mac build stubs the native Bink functions. Some look corrupted, the startup logos included: white blocks and broken-up shapes, which are already in the decoded picture before the renderer sees it. `--safe-start` skips movies: a one-shot request per movie, since a request held on every update loops the Day 1 logo. | Not a priority while movies can be skipped. Port upstream's FFmpeg-based player to macOS and test decode, upload, and audio sync. Keep the nested/sequential skip regression. |
| AS-008 | P1 | in-progress / confirmed | Keyboard play works in the first mission: moving, turning and firing. The proof waits for `RECOMP_BOT_DIAG` to report the player's look component, because picture-only checks were fooled by cutscene shots. That was the default layout; the `pc` layout (`RECOMP_KEYBOARD_LAYOUT=pc`), which needs no number pad, has only been checked at the input layer. Controller mapping, hotplug and OHCI delivery have synthetic coverage only. | Play the first mission with the `pc` layout. Repeat with a physical controller and validate prompts, rumble, disconnect handling, and save/restart. |
| AS-009 | P1 | resolved / confirmed | The owner-controlled main-disc archive and complete extracted US/NTSC manifest passed the existing validation pipeline. The bonus disc remains out of scope and all derived inputs remain private. | Keep exact manifest enforcement and privacy scans; never infer compatibility from a filename. |
| AS-010 | P2 | deferred / confirmed | The end-to-end installer, dependency bundle, launcher, diagnostics collection, and release build assume Windows/MSVC. | Resume after AS4. First produce a documented command-line developer build; then design a `.app` bundle, signing, notarization, and dependency policy. |
| AS-011 | P3 | deferred / confirmed | The scenario editor is a Win32 + Direct3D 11 application, although much of its format/model code is CPU-only C++. | Make CPU-only format tests host-buildable after the game is playable; choose a GUI/rendering strategy separately. |
| AS-012 | P0 | resolved / confirmed | Closing the window ended in `worker_failed` and exit status 1, because the game's threads never stopped. They now stop cooperatively: each guest thread leaves at its next outermost kernel call, blocked waits end early, and open saves get up to two seconds to finish ([host.md](host.md#quitting)). Real-game quits on 2026-12-24 found one teardown race with a device interrupt; after its fix 45 of 45 runs exited 0 with no crash report. | Keep `guest_stop_threads`, `guest_stop_saves`, `guest_stop_stuck-save` and `mmio_signal` passing. A probe run whose summary has an `exit_status` other than 0 is a regression. |
| AS-013 | P0 | resolved / confirmed | POSIX lacked `FileAllocationInformation` and `FileRenameInformation`, producing retail archive errors 6 and 7 during `D:` to `Z:` cache promotion. It also leaked completed directory-enumeration contexts. | Allocation/rename/repeated-query regression coverage passes, and a fresh-cache retail run completes all three promotions without the archive or disc-error path. |
| AS-014 | P1 | resolved / confirmed | The diagonal/dotted streaks came from W-only clipping of geometry between the eye and near-Z plane. Homogeneous screen-times-W clipping against W and near-Z removes them; `RECOMP_CLIP_NEAR_Z=0` reproduces them in a controlled A/B. Triangle-strip winding was not the cause of this near-plane artifact, but was later confirmed as a separate registered-fallback fragmentation bug under AS-018. | Keep near-Z clipping enabled by default and retain the diagnostic disable only for controlled comparisons; keep the two artifact classes distinct. |
| AS-015 | P0 | resolved / confirmed | The CPU renderer ran at 1-2.5 FPS. With Metal at 1920x1080 on an M5, the 180-second first-mission sample passed cold and warm on upstream 1.1.5 (182 FPS each, 2026-12-14), and on 1.2.7: cold 198 FPS, longest frame 19.9 ms (2026-12-22), and warm 206 FPS, longest frame 18.4 ms (2026-12-24). | Rerun after renderer or threading changes. The rare long frames and load freezes are AS-020 and AS-021. |
| AS-016 | P1 | open / observed | Kernel ordinal 270, an exercised `NtFsControlFile`, TV encoder option `0x0F`, nonvolatile settings `0x104` and `0xFFFF`, and lifted `in/out`, `cli/sti`, `cpuid`, and `wbinvd` paths remain unresolved or intentional no-ops. | Classify each against the first campaign route and implement only behavior proven necessary, with focused regression coverage. |
| AS-017 | P0 | resolved / confirmed | Reusing a protected 4 KiB contiguous allocation on a 16 KiB Darwin host page could not restore write protection, producing repeated reset failures and a mission-load `SIGBUS`. POSIX contiguous blocks now use host-page alignment and rounded sizes when the host page exceeds 4 KiB. | Injected and production regressions protect, release, reallocate, and write the same class of block; a 112-second scripted route under a 120-second watchdog reached active mission execution without the reset error or fault. |
| AS-018 | P1 | in-progress / confirmed | The broken geometry, purple floor bands and white flecks are fixed: strip winding, swizzled render targets, texture addressing and dependent texture stages each have regressions. Thin purple/yellow lines around lamps and vehicles remain unclassified. | Compare the lines with the CPU reference. If they are wrong, find the draw responsible with the pixel, depth and texture traces. |
| AS-019 | P1 | open / observed | Some launches stop at the game's disc error screen with `[DISC-ERROR] archive=D:\Templates.mgf`, before the first flip: 2 of 5 on 2026-12-12 and 3 of 9 on 2026-12-15, with either window upscaler. | Trace the failing archive read and compare it with a good launch. |
| AS-020 | P1 | open / observed | Rare long frames. Raising the game and pushbuffer threads' priority (f549867) gave two clean 180-second runs, one cold and one warm; without it the same build failed at 53.7 ms. Separately, one earlier run had two ~90 ms stalls of the whole process, never reproduced. | More 180-second runs. Read the `[STALL]` report if a long frame returns. |
| AS-021 | P2 | open / confirmed | Loading a scene freezes the picture for 0.2-0.5 s. It isn't shader compilation; what the renderer adds isn't known. | Log the pushbuffer thread's busy time and texture misses for each interval over 50 ms. |
| AS-022 | P2 | open / observed | SDL and CoreAudio can deadlock during startup, so the game never draws. Runs with SDL's dummy audio driver avoid it. | Capture both threads' stacks in a hung launch. |
| AS-023 | P2 | open / observed | One cold launch on 2026-12-14 stopped drawing about 220 s in, during the opening sequence, with the game alive and no error logged. | Sample the process if it happens again. |
| AS-024 | P3 | open / observed | Since 2026-12-15 some runs draw about 119 window frames a second instead of 60, which doubles the upscaler's work. | Log the display's refresh rate and the presenter's draw requests. |
| AS-025 | P2 | resolved / confirmed | Button prompts in widescreen menus overlapped their icon or sat too far from it. The disc gives a button icon and its caption separate widescreen positions, which fit together on a 720 pixel wide 16:9 screen. The widescreen patch lays menus out 853 units wide, which moved the captions but not the icons. On the disc, 104 of 322 pairs overlapped this way. The Windows edition corrects it in its menu overlay, which also replaces the icons with key names, so the Mac doesn't load it. [button_prompts.c](../../kit/source/game/src/apple/guest/button_prompts.c) now makes the same correction to the loaded menus and keeps the icons; none of the 322 pairs overlap. Checked in the game on 2026-12-24 at 16:9 in the Main Hub, pause menu, player options, profiles, multiplayer and dialogs, and in two menus at 21:9. The 4:3 view is unchanged. | The `button_prompts` test covers the rule. 14 pairs in online and Conquest menus still have a wide gap, from the disc's own layout; these weren't opened in the game. |
| AS-026 | P3 | open / confirmed | Player Options > Video Settings opens the disc's own menu, and its brightness, contrast and gamma levels are saved, but they don't change the picture. The game turns them into a gamma ramp and writes it to the display palette registers (`PRMDIO`), which the runtime ignores. Until 2026-12-25 the menu closed at once, because the Mac's `ma2_pc_video_menu_update` answered "closed" in place of the menu's own update. | Keep the palette writes and apply the ramp when the frame is drawn to the window, then compare the three sliders at both ends. |

## Resolved issues

| ID | Status / evidence | Resolution | Regression evidence |
|---|---|---|---|
| AS-003 | resolved / confirmed | The exact generated header is adapted through a manifest-verified private VFS overlay. Unaligned access, x87 comparison/rounding, wrapped stack cleanup, `PMADDWD`, trace atomics, TLS/linkage, UTF-16, and LP64 `LONG` behavior have explicit arm64 implementations. The complete private generated core compiles as arm64 without changing its source tree. | The ABI CTest graph passes 23 native/sanitizer/architecture checks with one explicit unavailable-x86 skip. The aggregate private audit verifies all final manifest entries and generated units with zero mismatches, missing units, non-arm64 slices, or unexpected omitted tracked contracts. See [abi.md](abi.md). |

A resolved issue requires:

- the revision or pull request,
- the exact validation command,
- the host and architecture,
- the expected and observed result, and
- the regression test that would fail without the fix.

## Upstream candidates

| Issue | Candidate destination | Dependency | State |
|---|---|---|---|
| AS-000, AS-003, AS-005 | Prefer current xboxrecomp main first; propose only remaining generic gaps | A synthetic or existing conformance test | Upstream inventory required |
| AS-004 | Full Metal renderer stays in this repository; renderer-neutral contract/helpers/tests may go to xboxrecomp | Current `Nv2aBackend`, issue #306 policy, synthetic fixture | Renderer in use downstream; nothing proposed upstream yet |
| AS-006, AS-008 | Prefer importing/adapting current upstream implementations; propose only MA2-independent gaps | Upstream SDL2 tests and real MA2 integration evidence | SDL audio/input adaptations and synthetic tests are active; physical-device checks remain |
| AS-007 | xboxrecomp only for title-independent video hooks or helpers; MA2-specific FFmpeg integration stays here | Synthetic decoder/presentation test | Multi-movie safe-skip hook and regression integrated locally; native decoder contribution not yet prepared |
| AS-001, AS-002 | This repository first; generic abstractions may be split later | Portable game host boundary | Native host and private guest boundary implemented; upstream split not yet prepared |
