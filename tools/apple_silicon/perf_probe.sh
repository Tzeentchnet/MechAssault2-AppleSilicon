#!/bin/zsh
# Measure the private Apple Silicon guest with RECOMP_PERF=1.
#
#   perf_probe.sh --guest <private-build>/mechassault2_recomp_guest \
#                 --game-dir <validated-extracted-directory> \
#                 --out <empty-or-new-directory> [--seconds 60] \
#                 [--key-at 25] [--key-at 30] [--mission] [--tap-every 6] \
#                 [--control-limit 300] [--settle 5] [--dump-every 0] \
#                 [--active] [--round-trip 60] [--sample 10] [--startup-limit 1200]
#
# Enables MA2_PRIVATE_DIAGNOSTICS=1: the runtime log it writes holds retail
# paths and generated symbols, so keep --out private and never share it.
# Runs the guest under an isolated HOME inside --out so saves and logs never
# touch the real profile. After the first [PERF] line (the game is drawing)
# it optionally taps Return at the given offsets, records --seconds of play,
# optionally runs `sample` for --sample seconds, then stops the guest and
# writes summary.txt. Nothing here names a private path: pass them in.
#
# Keys go in through RECOMP_UI_LIVE (in-process, no Accessibility permission).
# --mission taps Return every --tap-every seconds until RECOMP_BOT_DIAG shows a
# second unlocked look component (the player's, replacing the menu's), waits
# --settle seconds, then measures. --dump-every N writes every Nth flip as a
# BMP under --out (it costs time: use it to check the scene, not to measure).
# --active plays during the measurement, with the guest's default keyboard
# layout: on an 8-second cycle it walks forward (numpad 8) then back
# (numpad 2) and turns the camera right (L) then left (J), so the player
# stays near the fight instead of wandering into lighter scenes, and it
# fires (the right trigger, key 3) every 2 s.
#
# summary.txt ends with an acceptance verdict computed only from log lines
# written during the measurement: unique (flipped) FPS >= 29.5, at most 1%
# of frame intervals over 36 ms (p99 <= 36 ms), none over 50 ms, no declined
# draws or clears, no CPU presentation, no audio underruns or dropped blocks,
# the guest alive and still reporting at the end. With --active, presented
# frames must also change: RECOMP_PERF turns on the Metal frame-content check,
# and content FPS (flips minus repeats of the frame before) must reach 29.5
# with no frame repeated for over 50 ms. Run with --seconds 180.
#
# --round-trip N (with --mission) then leaves the mission from the pause menu
# (Return, Down x5 to "Quit to Main Hub", A, A for "Yes"), waits for the
# hub's look component, settles, measures the hub idle for N seconds
# (hub.log), taps Return until a fourth look component shows the mission
# again, settles and measures N more seconds there (mission2.log, active
# with --active). Each window gets the verdict above. The transitions
# verdict covers the whole run up to the last window's end: it fails on any
# synchronous pipeline build (`[NV2A-METAL] slow ... pipeline`, a shader
# compile on the pushbuffer thread) and reports, for each transition, its
# intervals over 50 ms (loads stall the game itself) and its texture-cache
# misses over 4 ms.
set -u
zmodload zsh/datetime

guest="" game_dir="" out="" seconds=60 sample_secs=0 startup_limit=1200
mission=0 tap_every=6 control_limit=300 settle=5 dump_every=0 active=0 round_trip=0
typeset -a key_at
while (( $# )); do
    case $1 in
        --guest) guest=$2; shift 2 ;;
        --game-dir) game_dir=$2; shift 2 ;;
        --out) out=$2; shift 2 ;;
        --seconds) seconds=$2; shift 2 ;;
        --key-at) key_at+=($2); shift 2 ;;
        --sample) sample_secs=$2; shift 2 ;;
        --startup-limit) startup_limit=$2; shift 2 ;;
        --mission) mission=1; shift ;;
        --tap-every) tap_every=$2; shift 2 ;;
        --control-limit) control_limit=$2; shift 2 ;;
        --settle) settle=$2; shift 2 ;;
        --dump-every) dump_every=$2; shift 2 ;;
        --active) active=1; shift ;;
        --round-trip) round_trip=$2; shift 2 ;;
        -h|--help) sed -n 2,49p "$0"; exit 0 ;;
        *) print -u2 "unknown argument: $1"; exit 2 ;;
    esac
done
[[ -x $guest && -d $game_dir && -n $out ]] || { print -u2 "need --guest, --game-dir and --out"; exit 2; }
(( round_trip == 0 || mission )) || { print -u2 "--round-trip needs --mission"; exit 2; }

mkdir -p "$out/home" || exit 1
out=${out:A}
log="$out/home/Library/Logs/MechAssault2/runtime-private.log"
summary="$out/summary.txt"

# Record what else is running: contention made an earlier startup take 17 min.
top -l 2 -s 1 -o cpu -n 8 -stats pid,command,cpu > "$out/load-before.txt" 2>&1
print "low power mode: $(pmset -g | awk '/lowpowermode/ {print $2}')" >> "$out/load-before.txt"

live="$out/ui-live.txt"
: > "$live"
typeset -a extra_env
(( ${#key_at} || mission || active )) &&
    extra_env+=(RECOMP_KEYBOARD=1 RECOMP_INPUT_LATCH=1 RECOMP_UI_LIVE="$live")
(( mission )) && extra_env+=(RECOMP_BOT_DIAG=1)
(( dump_every > 0 )) &&
    extra_env+=(RECOMP_FB_DUMP="$out/frame" RECOMP_FB_DUMP_FLIPS=1 RECOMP_FB_DUMP_INTERVAL=$dump_every)

start=$EPOCHSECONDS
env HOME="$out/home" MA2_GAME_DIR="$game_dir" MA2_PRIVATE_DIAGNOSTICS=1 RECOMP_PERF=1 \
    RECOMP_AUDIO_STATS=1 \
    RECOMP_PAUSE_ON_FOCUS_LOSS="${RECOMP_PAUSE_ON_FOCUS_LOSS:-0}" \
    "${extra_env[@]}" "$guest" --safe-start > "$out/stdout.log" 2>&1 &
pid=$!
print "guest pid $pid"

player=""
stop_player() {
    [[ -n $player ]] || return
    kill $player 2>/dev/null; wait $player 2>/dev/null; player=""
    print -l 'key=104up' 'key=98up' 'key=51up' 'key=74up' 'key=76up' >> "$live"
}
stop_guest() {
    stop_player
    kill -TERM $pid 2>/dev/null
    for i in {1..20}; do kill -0 $pid 2>/dev/null || return; sleep 0.5; done
    kill -KILL $pid 2>/dev/null
}
trap 'stop_guest; exit 130' INT TERM

# Wait for drawing to start.
first_perf=""
while kill -0 $pid 2>/dev/null; do
    if [[ -f $log ]] && grep -q '^\[PERF\] [0-9.]* fps' "$log"; then
        first_perf=$EPOCHSECONDS; break
    fi
    # The runtime log only exists with MA2_PRIVATE_DIAGNOSTICS=1.
    if [[ ! -f $log ]] && (( EPOCHSECONDS - start > 60 )); then
        print "no runtime log after 60s: $log"; break
    fi
    if (( EPOCHSECONDS - start > startup_limit )); then
        print "startup exceeded ${startup_limit}s"; break
    fi
    sleep 1
done
startup=$(( ${first_perf:-$EPOCHSECONDS} - start ))
print "startup ${startup}s"

# Distinct unlocked look components seen so far. The first is the menu's;
# a second one means the player's controls have replaced it in the mission.
# Each later scene makes a new one: the Main Hub a third, the mission
# entered again from it a fourth.
look_components() {
    awk '/^\[MOUSE-DIAG\] look component=/ {
            c = $3; m = $4; sub(/.*=/, "", c); sub(/.*=/, "", m)
            if ($5 == "locked=0" && c == m && c != "00000000" && !(c in seen)) { seen[c]; n++ }
         } END { print n + 0 }' "$log"
}

# One keypress (a decimal key code: the guest reads codes with strtoul
# base 0, so a hex code would swallow the "d" of "down").
press() {
    print "key=$1" >> "$live"
    print "$2 at +$(( EPOCHSECONDS - start ))s" >> "$out/keys.log"
}

# How long the picture has now been still, in whole ms (the newest frame
# content line).
still_ms() {
    tail -n 2000 "$log" | awk '/frame content:/ { ms = $0; sub(/.*\//, "", ms) } END { print int(ms) }'
}

# Until $1 distinct look components have been seen, for at most $2 s,
# tapping Return every --tap-every s if $3 is 1 or 2. Return is START: in
# the mission's opening scene it pauses the game. With 2, the first picture
# still for 3 s (loading, or paused by a tap) ends the regular taps; from
# then on Return is tapped only while the picture stays still, so a tap that
# paused the scene is undone by the next one.
# Prints the seconds since launch when they have been seen; prints nothing
# otherwise.
await_components() {
    local want=$1 limit=$2 tap=$3 since=$EPOCHSECONDS next_tap=$EPOCHSECONDS
    local last_tap=0 scene=0
    while kill -0 $pid 2>/dev/null; do
        if (( $(look_components) >= want )); then
            print $(( EPOCHSECONDS - start )); return 0
        fi
        (( EPOCHSECONDS - since > limit )) && return 1
        if (( tap == 2 && last_tap && EPOCHSECONDS - last_tap >= 4 && $(still_ms) >= 3000 )); then
            press 13 "Return (picture still)"
            (( scene = 1, last_tap = EPOCHSECONDS ))
        elif (( tap && !scene && EPOCHSECONDS >= next_tap )); then
            press 13 Return
            (( last_tap = EPOCHSECONDS, next_tap = EPOCHSECONDS + tap_every ))
        fi
        sleep 0.5
    done
    return 1
}

# --active play: on an 8 s cycle walk forward then back and turn right then
# left; fire every 2 s.
start_player() {
    {
        for (( t = 0; ; t++ )); do
            (( t % 2 == 0 )) && print 'key=51down' >> "$live"
            case $(( t % 8 )) in
                0) print -l 'key=98up' 'key=104down' 'key=76down' >> "$live" ;;
                2) print 'key=76up' >> "$live" ;;
                4) print -l 'key=104up' 'key=98down' 'key=74down' >> "$live" ;;
                6) print 'key=74up' >> "$live" ;;
            esac
            sleep 0.5
            (( t % 2 == 0 )) && print 'key=51up' >> "$live"
            sleep 0.5
        done
    } &
    player=$!
    print "active play from +$(( EPOCHSECONDS - start ))s" >> "$out/keys.log"
}

# Measures for $2 s, playing if $3 is 1 and sampling the last $4 s, and
# keeps the log lines written meanwhile (before shutdown adds its own) in
# $out/$1.log. Every verdict reads only such a window.
typeset -a windows
typeset -A win_first win_last win_secs win_alive win_active
measure_window() {
    local name=$1 secs=$2 play=$3 smp=${4:-0} since=$EPOCHSECONDS
    win_first[$name]=$(( $(wc -l < "$log") ))
    (( play )) && start_player
    if (( smp > 0 && secs > smp )); then
        sleep $(( secs - smp ))
        sample $pid $smp -file "$out/sample.txt" >/dev/null 2>&1
    else
        (( secs > 0 )) && sleep $secs
    fi
    win_secs[$name]=$(( EPOCHSECONDS - since ))
    win_alive[$name]=0; kill -0 $pid 2>/dev/null && win_alive[$name]=1
    stop_player
    win_last[$name]=$(( $(wc -l < "$log") ))
    win_active[$name]=$play
    windows+=($name)
    sed -n "$(( win_first[$name] + 1 )),$(( win_last[$name] ))p" "$log" > "$out/$name.log"
}

control="" hub="" again=""
: > "$out/measured.log"
if [[ -n $first_perf ]]; then
    elapsed=0
    for at in "${key_at[@]}"; do
        (( at > elapsed )) && sleep $(( at - elapsed )) && elapsed=$at
        print 'key=13' >> "$live" && print "Return at +${at}s" >> "$out/keys.log"
    done
    if (( mission )); then
        control=$(await_components 2 $control_limit 2)
        [[ -z $control ]] && print "no player control after ${control_limit}s"
        print "player control: ${control:-none} (s after launch)"
        [[ -n $control ]] && sleep $settle
        elapsed=0
    fi
    measure_window measured $(( seconds - elapsed )) $active $sample_secs
    if (( round_trip )) && [[ -n $control ]] && (( win_alive[measured] )); then
        # Pause, then "Quit to Main Hub" (the disabled "Multiplayer Options"
        # is skipped) and "Yes" (the default) to "Abort mission in progress?".
        sleep 2
        press 13 Pause
        sleep 2
        for i in {1..5}; do press 40 Down; sleep 1; done
        press 90 A
        sleep 3
        press 90 Yes
        hub=$(await_components 3 $control_limit 0)
        print "main hub: ${hub:-none} (s after launch)"
        if [[ -n $hub ]]; then
            sleep $settle
            measure_window hub $round_trip 0
            again=$(await_components 4 $control_limit 1)
            print "mission again: ${again:-none} (s after launch)"
            if [[ -n $again ]]; then
                sleep $settle
                measure_window mission2 $round_trip $active
            fi
        fi
    fi
fi
measured=${win_secs[measured]:-0}
alive=${win_alive[measured]:-0}
stop_guest
wait $pid 2>/dev/null; exit_status=$?

# Pass/fail for the 30 FPS acceptance bar over one measurement's log.
accept_verdict() {
    awk -v measured=$2 -v alive=$3 -v active=$4 '
    function field(line, name,   at) {
        at = index(line, name)
        if (!at) { missing[name]; return 0 }
        return substr(line, at + length(name)) + 0
    }
    /^\[PERF\] [0-9.]+ fps/ { windows++; fps_sum += $2 }
    # macOS stall watch: each interval over 50 ms and the threads it charged.
    /^\[STALL\] interval=/ {
        stalls++; stall_cur = stalls <= 5 ? stalls : 0
        if (stall_cur) { stall_head[stall_cur] = substr($0, 9); stall_threads[stall_cur] = "" }
    }
    /^\[STALL-T\]/ { if (stall_cur) stall_threads[stall_cur] = stall_threads[stall_cur] " " $2 " " $4 " " $5 }
    /^\[PERF-PACING\]/ {
        frames += $2
        over36 += field($0, "over 36 ms ")
        over50 += field($0, "over 50 ms ")
        m = field($0, "max "); if (m > worst) worst = m
        p = field($0, "p99 "); if (p > worst_p99) worst_p99 = p
    }
    /^\[NV2A-METAL\] operations=/ {
        n = split($0, f, /[ =\/]+/)
        for (i = 1; i < n; i++) {
            if (f[i] == "clear") clear_d = f[i + 3]
            if (f[i] == "draw") draw_d = f[i + 3]
            if (f[i] == "present") { cpu = f[i + 3]; shown = f[i + 5] }
            if (f[i] == "flips") flips = f[i + 1]
            if (f[i] == "window-gpu") window_ms = f[i + 1] + 0
            if (f[i] == "upscaled") upscaled = f[i + 1]
        }
        if (!ops++) {
            clear0 = clear_d; draw0 = draw_d; cpu0 = cpu; shown0 = shown; flips0 = flips
            window0 = window_ms; upscaled0 = upscaled
        }
    }
    # Frame-content check: cumulative frames and repeats (frames identical
    # to the one before). The longest repeat is per report; skip the first
    # report, as it covers time before the measurement.
    /^\[NV2A-METAL\] frame content:/ {
        cf = field($0, "frames="); cr = field($0, "repeats=")
        if (!content++) { cf0 = cf; cr0 = cr }
        else { r = field($0, "frames/"); if (r > run_ms) run_ms = r }
    }
    /^\[SDL2\] queued=/ {
        u = field($0, "underruns="); d = field($0, "dropped=")
        if (!audio++) { under0 = u; drop0 = d }
        under = u; drop = d
    }
    /^\[SDL2\] audio (queue stalled|device stopped|queue failed)/ { audio_fail++ }
    /^\[FB\] GPU presentation failed|^\[NV2A\] registered backend .* failed/ { present_fail++ }
    END {
        fail = 0
        # The operations line comes every few seconds: its first and last
        # bracket most of the measurement.
        span = ops > 1 ? flips - flips0 : 0
        fps = windows ? fps_sum / windows : 0
        printf "  frames=%d windows=%d unique_fps=%.2f", frames, windows, fps
        if (ops > 1) printf " (operations: %d flips, %d shown)", span, shown - shown0
        printf "\n"
        # Window draws (MetalFX upscaling included): GPU ms per drawn frame.
        if (ops > 1 && shown > shown0)
            printf "  window: %.3f ms GPU per drawn frame, %d of %d drawn upscaled by MetalFX\n",
                (window_ms - window0) / (shown - shown0), upscaled - upscaled0, shown - shown0
        if (fps < 29.5) { print "  FAIL unique FPS below 29.5"; fail++ }
        limit = int(frames / 100)
        printf "  intervals: over 36 ms %d (limit %d, 1%%), over 50 ms %d, max %.1f ms, worst window p99 %.1f ms\n",
            over36, limit, over50, worst, worst_p99
        if (("over 36 ms " in missing) || ("over 50 ms " in missing)) {
            print "  FAIL the guest predates the over-36/over-50 ms pacing counts"; fail++
        }
        if (!frames || over36 > limit) { print "  FAIL p99 over 36 ms"; fail++ }
        if (over50) { print "  FAIL an interval over 50 ms"; fail++ }
        if (stalls) {
            printf "  stalls over 50 ms: %d [STALL] reports (stacks in the log)\n", stalls
            for (i = 1; i <= stalls && i <= 5; i++) {
                printf "    %s\n", stall_head[i]
                printf "     threads:%s\n", stall_threads[i]
            }
        }
        if (ops < 2) { print "  FAIL fewer than two Metal reports"; fail++ }
        else {
            printf "  fallback: %d declined clears, %d declined draws, %d CPU presents\n",
                clear_d - clear0, draw_d - draw0, cpu - cpu0
            if (clear_d - clear0 || draw_d - draw0 || cpu - cpu0) { print "  FAIL fallback"; fail++ }
        }
        if (audio < 2) { print "  FAIL fewer than two audio reports"; fail++ }
        else {
            printf "  audio: %d underruns, %d dropped blocks, %d failures\n",
                under - under0, drop - drop0, audio_fail
            if (under - under0 || drop - drop0 || audio_fail) { print "  FAIL audio"; fail++ }
        }
        # Only active play must change every frame: an idle menu may not.
        if (content > 1 && cf > cf0) {
            cfps = fps * (1 - (cr - cr0) / (cf - cf0))
            printf "  content: %d frames, %d repeats (content FPS %.2f), longest repeat %.1f ms\n",
                cf - cf0, cr - cr0, cfps, run_ms
            if (active && cfps < 29.5) { print "  FAIL content FPS below 29.5 (stale frames)"; fail++ }
            if (active && run_ms > 50) { print "  FAIL a frame repeated for over 50 ms (frozen?)"; fail++ }
        } else if (active) { print "  FAIL no frame content reports"; fail++ }
        else print "  content: not checked (no frame content reports)"
        if (present_fail) { printf "  FAIL %d presentation failures\n", present_fail; fail++ }
        if (!alive) { print "  FAIL guest not running at the end"; fail++ }
        if (windows < int(measured / 5) - 1) { printf "  FAIL only %d reports in %ds (hang?)\n", windows, measured; fail++ }
        print fail ? "  verdict: FAIL" : "  verdict: PASS"
    }' "$1"
}

# One transition: the log lines from $2 to $3 (launch up to the first
# window, then between windows). Exits 1 if a pipeline was built on the
# pushbuffer thread there. A [PERF-PACING] report covers the 5 s before it,
# so one written just after a boundary counts for the transition it ends.
transition_report() {
    sed -n "$2,$3p" "$log" | awk -v label="$1" '
    function field(line, name,   at) {
        at = index(line, name)
        return at ? substr(line, at + length(name)) + 0 : 0
    }
    /^\[PERF-PACING\]/ {
        frames += $2; over50 += field($0, "over 50 ms ")
        m = field($0, "max "); if (m > worst) worst = m
    }
    /^\[NV2A-METAL\] slow .*pipeline/ { builds++; if ($(NF - 1) > build_ms) build_ms = $(NF - 1) }
    /^\[NV2A-METAL\] slow texture miss/ { misses++; if ($(NF - 1) > miss_ms) miss_ms = $(NF - 1) }
    END {
        printf "  %s: %d frames, %d over 50 ms (max %.1f ms); pipeline builds over 4 ms %d", label, frames, over50, worst, builds
        if (builds) printf " (worst %.1f ms)", build_ms
        printf "; texture misses over 4 ms %d", misses
        if (misses) printf " (worst %.1f ms)", miss_ms
        printf "\n"
        exit builds > 0
    }'
}

# Shader compiles must not stall the pushbuffer thread anywhere in the run,
# windows included, and the route must have reached every window. Intervals
# over 50 ms in a transition are reported, not failed: loads stall the game.
transitions_verdict() {
    local fail=0 from=1 label=launch name to
    for name in measured hub mission2; do
        if [[ -z ${win_first[$name]:-} ]]; then
            print "  FAIL the route never reached the $name window"; fail=1; break
        fi
        case $name in hub) to="main hub" ;; *) to=mission ;; esac
        transition_report "$label -> $to" $from ${win_first[$name]} || fail=1
        from=$(( win_last[$name] + 1 )) label=$to
    done
    local last=${win_last[${windows[-1]:-measured}]:-0}
    local builds=$(sed -n "1,${last}p" "$log" | grep -c '^\[NV2A-METAL\] slow .*pipeline')
    print "  pipeline builds over 4 ms on the pushbuffer thread, launch to the last window: $builds"
    (( builds )) && fail=1
    if (( fail )); then print "  verdict: FAIL"; else print "  verdict: PASS"; fi
}

{
    print "startup_seconds=$startup"
    print "guest_alive_at_end=$alive exit_status=$exit_status"
    print "keys: $(tr '\n' ' ' < "$out/keys.log" 2>/dev/null)"
    (( mission )) && print "player_control_seconds=${control:-none}"
    (( round_trip )) && print "main_hub_seconds=${hub:-none} mission_again_seconds=${again:-none}"
    if [[ -f $log ]]; then
        # FPS of each [PERF] report in the measurement (warm-up excluded).
        grep '^\[PERF\] [0-9.]* fps' "$out/measured.log" |
            awk '{print $2}' | sort -n |
            awk '{v[++n]=$1; s+=$1} END {
                if (!n) { print "fps: no samples"; exit }
                printf "fps: n=%d mean=%.2f min=%.2f median=%.2f max=%.2f\n",
                    n, s/n, v[1], v[int((n+1)/2)], v[n] }'
        print "last metal report:"
        grep '^\[NV2A-METAL\] operations=' "$log" | tail -1
        print "decline samples:"
        grep -E '^\[NV2A-METAL\] (texture )?decline ' "$log" | sort | uniq -c | sort -rn | head -15
        print "last GPU line:"
        grep '^\[PERF\] [0-9.]* fps' "$log" | tail -1
        rejected=$(grep -c '^\[FB\] invalid SDL diagnostic action' "$log")
        (( rejected )) && print "WARNING: the guest rejected $rejected input actions"
        print "acceptance (measured ${measured}s; keys: $( (( active )) && print active || print idle)):"
        accept_verdict "$out/measured.log" $measured $alive $active
        if (( round_trip )); then
            for w in hub mission2; do
                if [[ -z ${win_secs[$w]:-} ]]; then
                    print "acceptance in $w: not reached"; continue
                fi
                print "acceptance in $w (measured ${win_secs[$w]}s; keys: $( (( win_active[$w] )) && print active || print idle)):"
                accept_verdict "$out/$w.log" ${win_secs[$w]} ${win_alive[$w]} ${win_active[$w]}
            done
            print "transitions:"
            transitions_verdict
        fi
    else
        print "no runtime log at $log"
    fi
} > "$summary"
cat "$summary"
