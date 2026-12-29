#!/bin/bash
# Launch native ARM64 Stellaris directly (no Paradox Launcher).
# Steam must be running.
set -euo pipefail

usage() {
    cat <<'EOF'
usage: launch_blood_stellaris.sh [--vanilla|--probe|--active|--turbo] [--hz N]
                                 [--outer-hz N] [--offset SPEC] [--check]
                                 [--auto-cmd CMD] [--worker-opt] [--fast-math]
                                 [--prefetch] [--opinion-cache] [--phase2]
                                 [--target-fps N] [--warp-min N] [--warp-max N]
                                 [--coalesce-events] [--no-vsync] [--play60]
                                 [-- game args...]
  --vanilla   no injection at all
  --probe     hook and count, every call passes through (default)
  --active    throttle mid-tick renders to --hz
  --turbo     --active, plus limit main-loop rendering to --outer-hz while the
              simulation runs (paused games and menus are not limited)
  --hz N      target mid-tick render rate, 4-1000 (default 15)
  --outer-hz N  main-loop render rate while the sim runs, 4-1000, 0 = off
              (default: 0, or $BS_OUTER_RENDER_HZ, else 10, with --turbo)
  --offset S  OFFSET[:gate|:render|:entry|:call][@id],...  (hex; replaces the
              built-in hooks: redraw gate +0x973d5c, render +0x973748)
  --check     install the hooks and exit before the game starts
  --auto-cmd C  run console command(s) C (';'-separated) once the save has
              loaded (same as BS_AUTO_CMD; not with --vanilla)
  --worker-opt     workers spin briefly before parking, run at P-core QoS
              (BS_WORKER_OPT=1; BS_WORKER_SPIN_US, default 50)
  --fast-math      bit-exact sine, integer sqrt and modifier scan kernels
              (BS_FAST_MATH=1; BS_FAST_SIN/_SQRT/_MODSCAN=0 drops one)
  --prefetch       prefetch ahead in the per-ship weapon loop (BS_PREFETCH=1)
  --opinion-cache  per-tick GetOpinion memo; not bit-identical to vanilla
              (BS_OPINION_CACHE=1)
  --phase2         all four of the above
  --target-fps N   adaptive governor: batch sim ticks while keeping N FPS
                   (1-60; BS_TARGET_FPS). Acts at fastest speed in single player,
                   also with --probe. Implies --coalesce-events; use --no-vsync
  --warp-min N / --warp-max N  batch limits (default 1 and 16; BS_WARP_MIN_N/MAX_N)
  --coalesce-events  poll OS events at most every 16 ms between batched ticks
                   (BS_COALESCE_EVENTS=1)
  --no-vsync       force the GL swap interval to 0 (BS_NO_VSYNC=1)
  --play60         --active --hz 60 --target-fps 60 --coalesce-events --no-vsync
                   --phase2
  (none of the patches work with --vanilla)
Rendered FPS is logged as fps(periodic)/fps(exit) in every injected mode.
  -- ARGS     passed to the game, e.g. -- -continuelastsave
Env: STELLARIS_DIR overrides the Steam install directory.
Log: /tmp/blood_stellaris.log
EOF
}

mode=probe hz=15 turbo=0 outer="" check=0 offset="${BS_HOOK_OFFSET:-}" auto="${BS_AUTO_CMD:-}"
target="${BS_TARGET_FPS:-}" wmin="${BS_WARP_MIN_N:-}" wmax="${BS_WARP_MAX_N:-}"
coalesce="${BS_COALESCE_EVENTS:-}" novsync="${BS_NO_VSYNC:-0}"
worker="${BS_WORKER_OPT:-0}" math="${BS_FAST_MATH:-0}" prefetch="${BS_PREFETCH:-0}" opinion="${BS_OPINION_CACHE:-0}"
while [ $# -gt 0 ]; do
    case "$1" in
        --vanilla) mode=vanilla turbo=0 ;;
        --probe) mode=probe turbo=0 ;;
        --active) mode=active turbo=0 ;;
        --turbo) mode=active turbo=1 ;;
        --outer-hz) [ $# -ge 2 ] || { usage >&2; exit 2; }; outer="$2"; shift ;;
        --hz) [ $# -ge 2 ] || { usage >&2; exit 2; }; hz="$2"; shift ;;
        --offset) [ $# -ge 2 ] || { usage >&2; exit 2; }; offset="$2"; shift ;;
        --check) check=1 ;;
        --worker-opt) worker=1 ;;
        --fast-math) math=1 ;;
        --prefetch) prefetch=1 ;;
        --opinion-cache) opinion=1 ;;
        --phase2) worker=1 math=1 prefetch=1 opinion=1 ;;
        --target-fps) [ $# -ge 2 ] || { usage >&2; exit 2; }; target="$2"; shift ;;
        --warp-min) [ $# -ge 2 ] || { usage >&2; exit 2; }; wmin="$2"; shift ;;
        --warp-max) [ $# -ge 2 ] || { usage >&2; exit 2; }; wmax="$2"; shift ;;
        --coalesce-events) coalesce=1 ;;
        --no-vsync) novsync=1 ;;
        --play60) mode=active turbo=0 hz=60 target=60 coalesce=1 novsync=1
                  worker=1 math=1 prefetch=1 opinion=1 ;;
        --auto-cmd) [ $# -ge 2 ] || { usage >&2; exit 2; }; auto="$2"; shift ;;
        -h|--help) usage; exit 0 ;;
        --) shift; break ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done
[[ "$hz" =~ ^[0-9]{1,4}$ ]] && ((10#$hz >= 4 && 10#$hz <= 1000)) ||
    { echo "--hz must be 4-1000" >&2; exit 2; }
if [ -z "$outer" ]; then
    if [ "$turbo" = 1 ]; then outer="${BS_OUTER_RENDER_HZ:-10}"; else outer=0; fi
fi
[[ "$outer" =~ ^[0-9]{1,4}$ ]] && ((10#$outer == 0 || (10#$outer >= 4 && 10#$outer <= 1000))) ||
    { echo "--outer-hz must be 0 or 4-1000" >&2; exit 2; }
if [ "$check" = 1 ] && [ "$mode" = vanilla ]; then
    echo "--check needs --probe, --active or --turbo" >&2; exit 2
fi

[ -z "$target" ] || { [[ "$target" =~ ^[0-9]{1,2}$ ]] && ((10#$target <= 60)); } ||
    { echo "--target-fps must be 1-60 (0 = off)" >&2; exit 2; }
for n in "$wmin" "$wmax"; do
    [ -z "$n" ] || { [[ "$n" =~ ^[0-9]{1,3}$ ]] && ((10#$n >= 1 && 10#$n <= 300)); } ||
        { echo "--warp-min/--warp-max must be 1-300" >&2; exit 2; }
done

# A Rosetta shell would start the x86_64 slice, which these dylibs can't enter.
if [ "$(sysctl -n sysctl.proc_translated 2>/dev/null || echo 0)" = 1 ]; then
    echo "Run this from a native arm64 terminal (this shell is under Rosetta)." >&2
    exit 1
fi

root="$(cd "$(dirname "$0")/.." && pwd)"
game="${STELLARIS_DIR:-$HOME/Library/Application Support/Steam/steamapps/common/Stellaris}"
bin="$game/stellaris.app/Contents/MacOS/stellaris"
[ -x "$bin" ] || { echo "Stellaris not found: $bin" >&2; exit 1; }
pgrep -xq steam_osx || echo "warning: Steam does not seem to be running" >&2

# Keeps steam_api from relaunching the game through Steam (which drops DYLD_*).
export SteamAppId=281990 SteamGameId=281990

args=(-gdpr-compliant "$@")

if [ "$mode" = vanilla ]; then
    [ -z "$auto" ] || { echo "--auto-cmd/BS_AUTO_CMD needs the shim; use --probe" >&2; exit 2; }
    case "$worker$math$prefetch$opinion$novsync$coalesce${target#0}" in
        *[1-9]*) echo "performance patches need the shim; use --probe or --turbo" >&2; exit 2 ;;
    esac
    unset DYLD_INSERT_LIBRARIES
    cd "$game"
    exec "$bin" "${args[@]}"
fi

make -s -C "$root/shim" >&2
shim="$root/build/libstellaris_hook.dylib"
[ -f "$root/build/libblood_stellaris.dylib" ] || [ -n "${BS_BLOOD_LIB:-}" ] ||
    echo "warning: build/libblood_stellaris.dylib missing; nothing will be throttled" >&2

export BS_MODE="$mode" BS_SIM_RENDER_HZ="$hz" BS_OUTER_RENDER_HZ="$outer" BS_HOOK_OFFSET="$offset" BS_AUTO_CMD="$auto"
export BS_WORKER_OPT="$worker" BS_FAST_MATH="$math" BS_PREFETCH="$prefetch" BS_OPINION_CACHE="$opinion"
export BS_TARGET_FPS="$target" BS_WARP_MIN_N="$wmin" BS_WARP_MAX_N="$wmax"
export BS_COALESCE_EVENTS="$coalesce" BS_NO_VSYNC="$novsync"
if [ "$check" = 1 ]; then export BS_DRY_RUN=1; else unset BS_DRY_RUN; fi
unset BS_SKIP_UUID_CHECK

cd "$game"
# Assigned on the exec line itself: SIP-protected tools (env, arch) strip DYLD_*.
DYLD_INSERT_LIBRARIES="$shim" exec "$bin" "${args[@]}"
