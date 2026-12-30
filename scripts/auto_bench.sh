#!/bin/bash
# Hands-free Stellaris benchmark: load a save with the game's own -quick=<save>
# argument, run a console command in process (BS_AUTO_CMD), wait for the game's
# "Performance run took" line, then stop the game. Steam must be running.
# (-continuelastsave stops at the main menu on this install.)
set -euo pipefail

usage() {
    cat <<'EOF'
usage: auto_bench.sh [--save TITLE] [--mode probe|active|turbo] [--hz N]
                     [--outer-hz N] [--cmd CMD] [--profile OUT] [--timeout SEC]
                     [--kill-existing] [--fps-bench SEC] [--setup-only [--wait SEC]]
                     [--phase2|--worker-opt|--fast-math|--prefetch|--opinion-cache]
                     [--target-fps N] [--warp-min N] [--warp-max N]
                     [--coalesce-events] [--no-vsync] [--play60]
                     [--gl-orphan|--no-gl-orphan] [--gl-vbo-ring]
                     [--no-target-copy|--target-copy]
                     [--cursor-dedup|--no-cursor-dedup] [--adaptive-lod] [--threads N]
                     [--mesh-sort|--no-mesh-sort] [--mesh-lod] [--mesh-census]
                     [--gl-single-data|--no-gl-single-data] [--gl-mt]
                     [--no-idle-sleep|--allow-idle-sleep]
                     [--chunk-opt|--no-chunk-opt] [--ship-chunk N]
                     [--target-memo|--target-memo-shadow]
                     [--country-pair-memo|--no-country-pair-memo]
                     [--damage-memo|--damage-memo-shadow]
                     [--deadline-cut|--no-deadline-cut]
                     [--sim-share F] [--prefer fps|speed]
                     [--play60-max] [--particle-cap N] [--trail-thin K]
                     [--half-rate-fx] [--mesh-batch]
                     [--mesh-instance|--no-mesh-instance]
                     [--mesh-lod-px F] [--mesh-lod-ratio F] [--mesh-lod-max-r F]
                     [--no-target-memo] [--vblank-pace] [--battle-fps N]
                     [--stutter-guard MS|--no-stutter-guard]
                     [--no-smooth-autosave] [--no-tick-type-ema]
                     [--wake-one-opt|--no-wake-one-opt]
                     [--range-prefilter|--no-range-prefilter]
                     [--range-prefilter-shadow]
                     [--blood-hyperlane|--blood-hyperlane-shadow]
                     [--hyperlane-probe] [--prefetch-handles]
                     [--no-mesh-inst-anim] [--mtl-profile]
                     [--tex-rotate|--no-tex-rotate] [--glyph-pbo|--no-glyph-pbo]
                     [--no-backbuffer-msaa|--keep-backbuffer-msaa]
                     [--skin-blend|--no-skin-blend]
                     [--no-blood-hyperlane]
                     [--gui-batch|--no-gui-batch] [--gui-batch-record-only]
                     [--gfx-scan-tick|--no-gfx-scan-tick]
                     [--locator-memo|--locator-memo-shadow|--no-locator-memo]
                     [--entity-ensure-tick|--no-entity-ensure-tick]
                     [--ship-half-rate|--no-ship-half-rate]
                     [--no-half-rate-fx]
  --play60         100% lossless 60 FPS Fastest-speed play (mesh instancing on;
                   lossless visuals, sim not bit-identical: opinion cache)
  --play60-max     3,200-ship mega-battle preset, 100% ship hulls visible
                   (fewer effects and turrets)
  --no-mesh-instance  turn instancing off, also in the presets
  --no-blood-hyperlane, --no-gui-batch, --no-gfx-scan-tick, --no-locator-memo,
  --no-entity-ensure-tick  on in the presets (A/B); --no-ship-half-rate likewise
                   for --play60-max
  --mtl-profile    Metal profiler; --glyph-pbo, --skin-blend and
                   --no-backbuffer-msaa are on in the presets (--no-glyph-pbo,
                   --no-skin-blend, --keep-backbuffer-msaa: A/B)
  --tex-rotate, --half-rate-fx  opt-in, off in every preset (light flicker)
  --save PATH      save to load, relative to the user dir (.sav optional)
  --mode M         probe (vanilla behaviour, default) | active | turbo
  --hz N           mid-tick render rate (launcher default if omitted)
  --outer-hz N     main-loop render rate, turbo only by default
  --cmd CMD        console command(s), ';'-separated (default observe;one_year;
                   without observe, event popups can pause the year)
  --profile OUT    `sample` the game for 10 s, starting 10 s into the run
  --timeout SEC    give up after this long (default 180)
  --fps-bench SEC  measure rendered FPS for SEC seconds after the commands have
                   run, then stop the game (no "Performance run took" needed; ends
                   early if it appears). --profile samples mid-window
  --setup-only     run the commands, wait --wait SEC (default 30), then leave the
                   game running so you can save by hand (there is no scripted
                   save). The script returns when you quit the game
  Patch flags (--phase2, --play60, --target-fps, ...) go to
  launch_blood_stellaris.sh; see its --help.
  --kill-existing  stop a running Stellaris instead of refusing to start
EOF
}

save="save games/unitednationsofearth_-15512622/2200.04.03_TEST"
mode=probe hz="" outer="" cmd="observe;one_year" profile="" limit=180 kill_existing=0
fps_secs="" setup_only=0 wait_secs=30 extra=()
while [ $# -gt 0 ]; do
    case "$1" in
        --phase2|--worker-opt|--fast-math|--prefetch|--opinion-cache|--coalesce-events|--no-vsync|--play60|\
        --gl-orphan|--no-gl-orphan|--gl-vbo-ring|--no-target-copy|--target-copy|\
        --cursor-dedup|--no-cursor-dedup|--adaptive-lod|\
        --mesh-sort|--no-mesh-sort|--mesh-lod|--mesh-census|--gl-single-data|\
        --no-gl-single-data|--gl-mt|--no-idle-sleep|--allow-idle-sleep|\
        --chunk-opt|--no-chunk-opt|--target-memo|--target-memo-shadow|\
        --country-pair-memo|--no-country-pair-memo|--damage-memo|--damage-memo-shadow|\
        --deadline-cut|--no-deadline-cut|--play60-max|--half-rate-fx|--mesh-batch|\
        --mesh-instance|--no-mesh-instance|--no-target-memo|\
        --vblank-pace|--no-stutter-guard|--no-smooth-autosave|--no-tick-type-ema|\
        --wake-one-opt|--no-wake-one-opt|--range-prefilter|--range-prefilter-shadow|\
        --no-range-prefilter|\
        --blood-hyperlane|--blood-hyperlane-shadow|--hyperlane-probe|--prefetch-handles|\
        --no-mesh-inst-anim|--mtl-profile|--tex-rotate|--no-tex-rotate|\
        --glyph-pbo|--no-glyph-pbo|--no-backbuffer-msaa|--keep-backbuffer-msaa|\
        --skin-blend|--no-skin-blend|--no-blood-hyperlane|--gui-batch|--no-gui-batch|\
        --gui-batch-record-only|--gfx-scan-tick|--no-gfx-scan-tick|--locator-memo|\
        --locator-memo-shadow|--no-locator-memo|--entity-ensure-tick|--no-entity-ensure-tick|\
        --ship-half-rate|--no-ship-half-rate|--no-half-rate-fx)
            extra+=("$1") ;;
        --target-fps|--warp-min|--warp-max|--threads|--ship-chunk|--sim-share|--prefer|\
        --particle-cap|--trail-thin|--mesh-lod-px|--mesh-lod-ratio|--mesh-lod-max-r|\
        --battle-fps|--stutter-guard)
            [ $# -ge 2 ] || { usage >&2; exit 2; }
            extra+=("$1" "$2")
            shift ;;
        --setup-only) setup_only=1 ;;
        --save|--mode|--hz|--outer-hz|--cmd|--profile|--timeout|--fps-bench|--wait)
            [ $# -ge 2 ] || { usage >&2; exit 2; }
            case "$1" in
                --save) save="${2%.sav}" ;;
                --mode) mode="$2" ;;
                --hz) hz="$2" ;;
                --outer-hz) outer="$2" ;;
                --cmd) cmd="$2" ;;
                --profile) profile="$2" ;;
                --timeout) limit="$2" ;;
                --fps-bench) fps_secs="$2" ;;
                --wait) wait_secs="$2" ;;
            esac
            shift ;;
        --kill-existing) kill_existing=1 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done
case " ${extra[*]:-} " in *" --play60 "*|*" --play60-max "*) mode=active ;; esac   # the preset sets it
case "$mode" in probe|active|turbo) ;; *) echo "--mode must be probe, active or turbo" >&2; exit 2 ;; esac
[[ "$limit" =~ ^[0-9]+$ ]] || { echo "--timeout must be seconds" >&2; exit 2; }
[[ "$wait_secs" =~ ^[0-9]+$ ]] || { echo "--wait must be seconds" >&2; exit 2; }
if [ -n "$fps_secs" ]; then
    [[ "$fps_secs" =~ ^[1-9][0-9]*$ ]] || { echo "--fps-bench must be seconds" >&2; exit 2; }
    [ "$setup_only" = 0 ] || { echo "--fps-bench and --setup-only exclude each other" >&2; exit 2; }
    # Loading and the commands themselves come on top of the window.
    ((limit >= fps_secs + 180)) || limit=$((fps_secs + 180))
fi
[ -n "$cmd" ] || { echo "--cmd is empty" >&2; exit 2; }
case "$save" in *" -"*) echo "--save must not contain ' -' (the game splits arguments there)" >&2; exit 2 ;; esac

root="$(cd "$(dirname "$0")/.." && pwd)"
user="${STELLARIS_USER_DIR:-$HOME/Documents/Paradox Interactive/Stellaris}"
cont="$user/continue_game.json"
game_log="$user/logs/game.log"
blood_log="${BS_LOG_PATH:-/tmp/blood_stellaris.log}"
[ -f "$user/$save.sav" ] || { echo "save not found: $user/$save.sav" >&2; exit 1; }
pgrep -xq steam_osx || { echo "Steam is not running" >&2; exit 1; }

lock="${TMPDIR:-/tmp}/bs_auto_bench.lock"
mkdir "$lock" 2>/dev/null || { echo "another auto_bench is running (or remove $lock)" >&2; exit 1; }

game_pid="" work=""

stop_game() {
    [ -n "$game_pid" ] && kill -0 "$game_pid" 2>/dev/null || return 0
    kill -TERM "$game_pid" 2>/dev/null || true
    for _ in $(seq 50); do
        kill -0 "$game_pid" 2>/dev/null || return 0
        sleep 0.1
    done
    echo "warning: game ignored SIGTERM, sending SIGKILL" >&2
    kill -KILL "$game_pid" 2>/dev/null || true
    wait "$game_pid" 2>/dev/null || true
}

cleanup() {
    trap '' INT TERM HUP
    stop_game
    # Only after the game is gone: the run's autosaves rewrite continue_game.json.
    if [ -n "$work" ]; then
        if [ -f "$work/continue_game.json" ]; then
            cp -p "$work/continue_game.json" "$cont" && rm -rf "$work" ||
                echo "warning: restore failed, backup kept in $work" >&2
        else
            rm -f "$cont"
            rm -rf "$work"
        fi
    fi
    rmdir "$lock" 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP

if pgrep -xq stellaris; then
    [ "$kill_existing" = 1 ] || { echo "Stellaris is already running (use --kill-existing)" >&2; exit 1; }
    pkill -TERM -x stellaris || true
    for _ in $(seq 50); do pgrep -xq stellaris || break; sleep 0.1; done
    pkill -KILL -x stellaris || true
    sleep 2
fi

make -s -C "$root/shim" >&2

work="$(mktemp -d "${TMPDIR:-/tmp}/bs_auto_bench.XXXXXX")"
[ ! -f "$cont" ] || cp -p "$cont" "$work/continue_game.json"
mkdir -p "$user/logs"
: >"$game_log"
[ -f "$blood_log" ] || : >"$blood_log"
skip=$(wc -l <"$blood_log")

args=("--$mode" --auto-cmd "$cmd")
# Patch flags first: an explicit --hz/--outer-hz overrides a preset such as --play60.
[ ${#extra[@]} -eq 0 ] || args+=("${extra[@]}")
[ -z "$hz" ] || args+=(--hz "$hz")
[ -z "$outer" ] || args+=(--outer-hz "$outer")
echo "launching: ${args[*]} -- -quick=$save.sav"
BS_LOG_PATH="$blood_log" "$root/scripts/launch_blood_stellaris.sh" "${args[@]}" \
    -- "-quick=$save.sav" >"$work/game.out" 2>&1 &
game_pid=$!
caffeinate -dims -w "$game_pid" &    # a sleeping display would skew the run

# Unfocused or covered windows are not comparable with hand-run benchmarks.
activate_game() {
    osascript -l JavaScript -e "ObjC.import('AppKit');
        \$.NSRunningApplication.runningApplicationWithProcessIdentifier($game_pid).activateWithOptions(3)" \
        >/dev/null 2>&1 || true
}

front_pid() {
    osascript -l JavaScript -e "ObjC.import('AppKit');
        \$.NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier" 2>/dev/null || true
}

new_log() { tail -n +"$((skip + 1))" "$blood_log" | grep -a "\[blood-stellaris $game_pid\]" || true; }
die() {
    echo "FAILED: $*" >&2
    new_log | tail -n 8 >&2
    grep -v '^\[blood-stellaris' "$work/game.out" | tail -n 8 >&2
    tail -n 5 "$game_log" >&2
    exit 1
}

start=$SECONDS fired="" front="" sample_pid="" result=""
# When to sample, and how long to stay after the commands (empty = until the result).
sample_at=10 window=""
if [ -n "$fps_secs" ]; then
    window=$fps_secs sample_at=$((fps_secs > 10 ? (fps_secs - 10) / 2 : 0))
elif [ "$setup_only" = 1 ]; then
    window=$wait_secs
fi
while :; do
    result="$(grep -a -o 'Performance run took [0-9.]*s' "$game_log" 2>/dev/null | tail -n 1 || true)"
    [ -z "$result" ] || [ "$setup_only" = 1 ] || break
    [ -z "$fired" ] || [ -z "$window" ] || ((SECONDS - fired < window)) || break
    kill -0 "$game_pid" 2>/dev/null || die "game exited early"
    ((SECONDS - start < limit)) || die "timeout after ${limit}s"
    if [ -z "$fired" ] && new_log | grep -q "auto_cmd done"; then
        fired=$SECONDS
        activate_game
        sleep 1
        front="$(front_pid)"
        [ "$front" = "$game_pid" ] && front=yes || front="NO (pid $front)"
        echo "command fired after $((fired - start))s; game frontmost: $front"
        new_log | grep "auto_cmd '" | grep -- '->' | sed 's/^.*] /  /'
        ! new_log | grep -q -- "-> ok=0" || die "console command rejected"
    fi
    if [ -n "$fired" ] && [ -n "$profile" ] && [ -z "$sample_pid" ] && ((SECONDS - fired >= sample_at)); then
        mkdir -p "$(dirname "$profile")"
        sample "$game_pid" 10 -file "$profile" >"$work/sample.out" 2>&1 &
        sample_pid=$!
        echo "sampling for 10s -> $profile"
    fi
    sleep 1
done
[ -z "$sample_pid" ] || wait "$sample_pid" || echo "warning: sample failed" >&2
if [ "$setup_only" = 1 ]; then
    echo "setup done: save in game (e.g. as BENCH_HYPER_SWARM), then quit the game"
    wait "$game_pid" 2>/dev/null || true
    exit 0
fi
stop_game

echo
echo "=== auto_bench summary ==="
echo "save:    $save"
echo "mode:    $mode  hz=${hz:-default}  outer_hz=${outer:-default}  cmd='$cmd'"
new_log | grep -m1 'loaded: base' | sed 's/^.*loaded: base=[^ ]* slide=[^ ]* /flags:   /' || true
if [ -n "$fps_secs" ]; then
    echo "window:  ${fps_secs}s after the commands${result:+ (ended early: the game finished the year)}"
    [ -z "${extra[*]:-}" ] || echo "patches: ${extra[*]}"
    echo "--- rendered FPS"
    new_log | grep -E 'fps\(exit\)' | sed 's/^.*] /  /' ||
        { echo "  (no exit line; last periodic:)"; new_log | grep 'fps(periodic)' | tail -n 1; }
fi
[ -z "$result" ] || echo "result:  $result"
[ -z "$profile" ] || [ ! -s "$profile" ] || echo "profile: $profile"
echo "--- counters when the command fired"
new_log | grep -E 'stats\(auto_cmd\)' | sed 's/^.*] /  /' || true
echo "--- counters at exit"
new_log | grep -E '(stats|fps|warp|gl_opt|cursor|mesh_opt|idle_sleep|chunk_opt|target_memo|country_pair_memo|damage_memo|governor|particle_cap|trail_thin|half_rate_fx|mesh_batch|emitter_guard|stutter_guard|hitch|hitch_detail|tick_ema|vblank|wake_one|blood_hyperlane|range_prefilter|prefetch_all|mtl_prof|tex_rotate|glyph_pbo|backbuffer_msaa|gui_batch|gfx_opt|locator_memo)\(exit\)|gl_mt\(init\)' | sed 's/^.*] /  /' ||
    { echo "  (no exit stats; last periodic:)"; new_log | grep 'stats(periodic)' | tail -n 5; }
# A running count, logged as skinned programs are built; absent when none blend.
new_log | grep 'mesh_batch b3_skin_blend_progs=' | tail -n 1 | sed 's/^.*] /  /' || true
