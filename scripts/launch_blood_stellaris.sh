#!/bin/bash
# Launch native ARM64 Stellaris directly (no Paradox Launcher).
# Steam must be running.
set -euo pipefail

usage() {
    cat <<'EOF'
usage: launch_blood_stellaris.sh [--vanilla|--probe|--active] [--hz N]
                                 [--offset SPEC] [--check] [-- game args...]
  --vanilla   no injection at all
  --probe     hook and count, every call passes through (default)
  --active    throttle mid-tick renders to --hz
  --hz N      target mid-tick render rate, 4-1000 (default 15)
  --offset S  OFFSET[:gate|:entry|:call][@id],...  (hex; replaces the built-in
              redraw gate hook at +0x973d5c)
  --check     install the hooks and exit before the game starts
Env: STELLARIS_DIR overrides the Steam install directory.
Log: /tmp/blood_stellaris.log
EOF
}

mode=probe hz=15 check=0 offset="${BS_HOOK_OFFSET:-}"
while [ $# -gt 0 ]; do
    case "$1" in
        --vanilla) mode=vanilla ;;
        --probe) mode=probe ;;
        --active) mode=active ;;
        --hz) [ $# -ge 2 ] || { usage >&2; exit 2; }; hz="$2"; shift ;;
        --offset) [ $# -ge 2 ] || { usage >&2; exit 2; }; offset="$2"; shift ;;
        --check) check=1 ;;
        -h|--help) usage; exit 0 ;;
        --) shift; break ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done
[[ "$hz" =~ ^[0-9]{1,4}$ ]] && ((10#$hz >= 4 && 10#$hz <= 1000)) ||
    { echo "--hz must be 4-1000" >&2; exit 2; }
if [ "$check" = 1 ] && [ "$mode" = vanilla ]; then
    echo "--check needs --probe or --active" >&2; exit 2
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
    unset DYLD_INSERT_LIBRARIES
    cd "$game"
    exec "$bin" "${args[@]}"
fi

make -s -C "$root/shim" >&2
shim="$root/build/libstellaris_hook.dylib"
[ -f "$root/build/libblood_stellaris.dylib" ] || [ -n "${BS_BLOOD_LIB:-}" ] ||
    echo "warning: build/libblood_stellaris.dylib missing; nothing will be throttled" >&2

export BS_MODE="$mode" BS_SIM_RENDER_HZ="$hz" BS_HOOK_OFFSET="$offset"
if [ "$check" = 1 ]; then export BS_DRY_RUN=1; else unset BS_DRY_RUN; fi
unset BS_SKIP_UUID_CHECK

cd "$game"
# Assigned on the exec line itself: SIP-protected tools (env, arch) strip DYLD_*.
DYLD_INSERT_LIBRARIES="$shim" exec "$bin" "${args[@]}"
