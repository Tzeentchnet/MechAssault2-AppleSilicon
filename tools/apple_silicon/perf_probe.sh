#!/bin/zsh
# Measure the private Apple Silicon guest with RECOMP_PERF=1.
#
#   perf_probe.sh --guest <private-build>/mechassault2_recomp_guest \
#                 --game-dir <validated-extracted-directory> \
#                 --out <empty-or-new-directory> [--seconds 60] \
#                 [--key-at 25] [--key-at 30] [--mission] [--tap-every 6] \
#                 [--control-limit 300] [--settle 5] [--dump-every 0] \
#                 [--active] [--sample 10] [--startup-limit 1200]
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
set -u
zmodload zsh/datetime

guest="" game_dir="" out="" seconds=60 sample_secs=0 startup_limit=1200
mission=0 tap_every=6 control_limit=300 settle=5 dump_every=0 active=0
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
        -h|--help) sed -n 2,37p "$0"; exit 0 ;;
        *) print -u2 "unknown argument: $1"; exit 2 ;;
    esac
done
[[ -x $guest && -d $game_dir && -n $out ]] || { print -u2 "need --guest, --game-dir and --out"; exit 2; }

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
look_components() {
    awk '/^\[MOUSE-DIAG\] look component=/ {
            c = $3; m = $4; sub(/.*=/, "", c); sub(/.*=/, "", m)
            if ($5 == "locked=0" && c == m && c != "00000000" && !(c in seen)) { seen[c]; n++ }
         } END { print n + 0 }' "$log"
}

control=""
if [[ -n $first_perf ]]; then
    elapsed=0
    for at in "${key_at[@]}"; do
        (( at > elapsed )) && sleep $(( at - elapsed )) && elapsed=$at
        print 'key=13' >> "$live" && print "Return at +${at}s" >> "$out/keys.log"
    done
    if (( mission )); then
        mission_start=$EPOCHSECONDS next_tap=$EPOCHSECONDS
        while kill -0 $pid 2>/dev/null; do
            if (( $(look_components) >= 2 )); then
                control=$(( EPOCHSECONDS - start )); break
            fi
            if (( EPOCHSECONDS - mission_start > control_limit )); then
                print "no player control after ${control_limit}s"; break
            fi
            if (( EPOCHSECONDS >= next_tap )); then
                print 'key=13' >> "$live"
                print "Return at +$(( EPOCHSECONDS - start ))s" >> "$out/keys.log"
                (( next_tap = EPOCHSECONDS + tap_every ))
            fi
            sleep 0.5
        done
        print "player control: ${control:-none} (s after launch)"
        [[ -n $control ]] && sleep $settle
        elapsed=0
    fi
    measure_from=$(grep -c '^\[PERF\] [0-9.]* fps' "$log")
    # Every verdict below reads only the log lines after this one.
    measure_line=$(wc -l < "$log")
    measure_start=$EPOCHSECONDS
    if (( active )); then
        # Decimal key codes: the guest reads them with strtoul base 0, so a
        # hex code would swallow the "d" of "down".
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
    fi
    rest=$(( seconds - elapsed ))
    if (( sample_secs > 0 && rest > sample_secs )); then
        sleep $(( rest - sample_secs ))
        sample $pid $sample_secs -file "$out/sample.txt" >/dev/null 2>&1
    else
        (( rest > 0 )) && sleep $rest
    fi
fi
measured=$(( EPOCHSECONDS - ${measure_start:-$EPOCHSECONDS} ))
alive=0; kill -0 $pid 2>/dev/null && alive=1
stop_player
# The measurement's log, taken before shutdown adds its own lines.
window="$out/measured.log"
if [[ -f $log && -n ${measure_line:-} ]]; then
    tail -n +$(( measure_line + 1 )) "$log" > "$window"
else
    : > "$window"
fi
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
        }
        if (!ops++) { clear0 = clear_d; draw0 = draw_d; cpu0 = cpu; shown0 = shown; flips0 = flips }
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
        if (fps < 29.5) { print "  FAIL unique FPS below 29.5"; fail++ }
        limit = int(frames / 100)
        printf "  intervals: over 36 ms %d (limit %d, 1%%), over 50 ms %d, max %.1f ms, worst window p99 %.1f ms\n",
            over36, limit, over50, worst, worst_p99
        if (("over 36 ms " in missing) || ("over 50 ms " in missing)) {
            print "  FAIL the guest predates the over-36/over-50 ms pacing counts"; fail++
        }
        if (!frames || over36 > limit) { print "  FAIL p99 over 36 ms"; fail++ }
        if (over50) { print "  FAIL an interval over 50 ms"; fail++ }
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

{
    print "startup_seconds=$startup"
    print "guest_alive_at_end=$alive exit_status=$exit_status"
    print "keys: $(tr '\n' ' ' < "$out/keys.log" 2>/dev/null)"
    (( mission )) && print "player_control_seconds=${control:-none}"
    if [[ -f $log ]]; then
        # FPS of each [PERF] report after the first $measure_from (warm-up excluded).
        grep '^\[PERF\] [0-9.]* fps' "$log" | tail -n +$(( ${measure_from:-0} + 1 )) |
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
        rejected=$(grep -c '^\[FB\] invalid SDL diagnostic action' "$window")
        (( rejected )) && print "WARNING: the guest rejected $rejected input actions"
        print "acceptance (measured ${measured}s; keys: $( (( active )) && print active || print idle)):"
        accept_verdict "$window" $measured $alive $active
    else
        print "no runtime log at $log"
    fi
} > "$summary"
cat "$summary"
