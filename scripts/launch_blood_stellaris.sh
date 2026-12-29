#!/bin/bash
# Launch native ARM64 Stellaris directly (no Paradox Launcher).
# Steam must be running.
set -euo pipefail

usage() {
    cat <<'EOF'
usage: launch_blood_stellaris.sh [--vanilla|--probe|--active|--turbo] [--hz N]
                                 [--outer-hz N] [--offset SPEC] [--check]
                                 [--auto-cmd CMD]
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
  -- ARGS     passed to the game, e.g. -- -continuelastsave
Env: STELLARIS_DIR overrides the Steam install directory.
Log: /tmp/blood_stellaris.log
EOF
}

mode=probe hz=15 turbo=0 outer="" check=0 offset="${BS_HOOK_OFFSET:-}" auto="${BS_AUTO_CMD:-}"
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
    unset DYLD_INSERT_LIBRARIES
    cd "$game"
    exec "$bin" "${args[@]}"
fi

make -s -C "$root/shim" >&2
shim="$root/build/libstellaris_hook.dylib"
[ -f "$root/build/libblood_stellaris.dylib" ] || [ -n "${BS_BLOOD_LIB:-}" ] ||
    echo "warning: build/libblood_stellaris.dylib missing; nothing will be throttled" >&2

export BS_MODE="$mode" BS_SIM_RENDER_HZ="$hz" BS_OUTER_RENDER_HZ="$outer" BS_HOOK_OFFSET="$offset" BS_AUTO_CMD="$auto"
if [ "$check" = 1 ]; then export BS_DRY_RUN=1; else unset BS_DRY_RUN; fi
unset BS_SKIP_UUID_CHECK

cd "$game"
# Assigned on the exec line itself: SIP-protected tools (env, arch) strip DYLD_*.
DYLD_INSERT_LIBRARIES="$shim" exec "$bin" "${args[@]}"
