#!/bin/bash
# End-to-end: inject build/libstellaris_hook.dylib into test_target.
set -euo pipefail
cd "$(dirname "$0")"
SHIM="$(cd ../build && pwd)/libstellaris_hook.dylib"
STUB="$PWD/libblood_stub.dylib"
LOG="$(mktemp -t bs_test_log)"
trap 'rm -f "$LOG"' EXIT
fail() { echo "FAIL: $*"; cat "$LOG"; exit 1; }

./test_hook
./test_perf
./test_play
./test_mesh
./test_inst
./test_gl
./test_gfx

read -r HOT ADRP SITE GATE RENDER <<<"$(./test_target --offsets)"
OFFSETS="$HOT:entry,$ADRP,$SITE"

run() { # mode blood_lib [extra env assignments are read from the caller]
    : >"$LOG"
    DYLD_INSERT_LIBRARIES="$SHIM" BS_SKIP_UUID_CHECK="${SKIP:-1}" BS_LOG_PATH="$LOG" \
    BS_MODE="$1" BS_BLOOD_LIB="$2" BS_SIM_RENDER_HZ=15 BS_HOOK_OFFSET="$OFFSETS" \
    BS_HOOK_RETVAL=0x5151 ./test_target ${3:-$1} 2>/dev/null
}

run probe "$STUB" || fail probe
[ "$(grep -c ' installed (' "$LOG")" = 3 ] || fail "probe: hooks not installed"
grep -q 'stats(exit) mode=probe .*skipped=0 off_main=100' "$LOG" || fail "probe: stats"

run active "$STUB" || fail active
grep -q 'stats(exit) blood total=' "$LOG" || fail "active: blood stats"
grep -E 'stats\(exit\)' "$LOG" | sed 's/^/    /'

run off "$STUB" || fail off
! grep -q ' installed (' "$LOG" || fail "off: patched anyway"

BS_STUB_TRAP=1 run active "$STUB" probe || fail "trapping Blood must fail open"
grep -q 'Blood trapped' "$LOG" || fail "trap: no log"

run active /nonexistent.dylib probe || fail "missing lib must fail open"
grep -q 'Blood library not loaded' "$LOG" || fail "missing lib: no log"

SKIP=0 run active "$STUB" probe || fail "uuid mismatch must be inert"
grep -q 'UUID mismatch' "$LOG" || fail "uuid: no log"
! grep -q ' installed (' "$LOG" || fail "uuid: patched anyway"

# Typed gate hook.
all="$OFFSETS"
OFFSETS="$GATE:gate"
for m in probe active; do
    run "$m" "$STUB" "gate $m" || fail "gate $m"
    grep -q ' installed (gate' "$LOG" || fail "gate: not installed"
done
OFFSETS="$GATE:gate,$RENDER:render"
for m in probe active; do
    BS_OUTER_RENDER_HZ=10 run "$m" "$STUB" "render $m" || fail "render $m"
    grep -q ' installed (render' "$LOG" || fail "render: not installed"
done
BS_STUB_TRAP=1 BS_OUTER_RENDER_HZ=10 run active "$STUB" "render probe" ||
    fail "trapping Blood must not skip renders"
OFFSETS="$all"

OFFSETS="$HOT:entry"
# Perf patches must refuse a binary whose bytes differ (the test target).
rc=0
BS_DRY_RUN=1 BS_WORKER_OPT=1 BS_FAST_MATH=1 BS_PREFETCH=1 BS_OPINION_CACHE=1 \
    BS_NO_TARGET_COPY=1 BS_GL_ORPHAN=1 BS_ADAPTIVE_LOD=1 \
    run probe "$STUB" >/dev/null || rc=$?
[ "$rc" = 3 ] || fail "perf: dry run must report refused patches (rc=$rc)"
grep -q 'perf: 0/' "$LOG" || fail "perf: something was patched"
grep -q 'gl_opt: 0/2 patches' "$LOG" || fail "gl_opt: something was patched"
! grep -q 'verified and installed' "$LOG" || fail "perf: patched a foreign binary"
OFFSETS="$all"

# Phase 2C patches refuse a foreign binary too.
rc=0
BS_DRY_RUN=1 BS_TARGET_FPS=60 BS_NO_VSYNC=1 run probe "$STUB" >/dev/null || rc=$?
[ "$rc" = 3 ] || fail "play: dry run must report refused patches (rc=$rc)"
grep -q '0/4 play patches' "$LOG" || fail "play: something was patched"

# Phase 4A patches refuse a foreign binary too.
rc=0
BS_DRY_RUN=1 BS_MESH_SORT=1 BS_NO_IDLE_SLEEP=1 run probe "$STUB" >/dev/null || rc=$?
[ "$rc" = 3 ] || fail "phase4: dry run must report refused patches (rc=$rc)"
grep -q '0/1 mesh patches' "$LOG" || fail "mesh: something was patched"
grep -q '0/2 play patches' "$LOG" || fail "idle sleep: something was patched"

# Phase 4B patches refuse a foreign binary too.
rc=0
BS_DRY_RUN=1 BS_CHUNK_OPT=1 BS_TARGET_MEMO=1 BS_COUNTRY_PAIR_MEMO=1 BS_DAMAGE_MEMO=1 \
    BS_TARGET_FPS=60 BS_DEADLINE_CUT=1 run probe "$STUB" >/dev/null || rc=$?
[ "$rc" = 3 ] || fail "phase4b: dry run must report refused patches (rc=$rc)"
grep -q 'perf: 0/' "$LOG" || fail "phase4b: something was patched"
! grep -q 'verified and installed' "$LOG" || fail "phase4b: patched a foreign binary"

# Phase 9A patches refuse a foreign binary too.
rc=0
BS_DRY_RUN=1 BS_MTL_PROFILE=1 BS_TEX_ROTATE=1 BS_GLYPH_PBO=1 BS_BACKBUFFER_MSAA=0 \
    run probe "$STUB" >/dev/null || rc=$?
[ "$rc" = 3 ] || fail "phase9a: dry run must report refused patches (rc=$rc)"
grep -q 'gl_opt: 0/7 patches' "$LOG" || fail "phase9a: something was patched"
! grep -q 'verified and installed' "$LOG" || fail "phase9a: patched a foreign binary"

# Phase 10B patches refuse a foreign binary too.
rc=0
BS_DRY_RUN=1 BS_GFX_SCAN_TICK=1 BS_LOCATOR_MEMO=1 BS_ENTITY_ENSURE_TICK=1 BS_SHIP_HALF_RATE=1 \
    run probe "$STUB" >/dev/null || rc=$?
[ "$rc" = 3 ] || fail "phase10b: dry run must report refused patches (rc=$rc)"
grep -q '0/4 gfx patches' "$LOG" || fail "gfx: something was patched"
! grep -q 'verified and installed' "$LOG" || fail "phase10b: patched a foreign binary"

# Dry run: patches, then exits before main() prints anything.
out="$(BS_DRY_RUN=1 run probe "$STUB")" || fail "dry run status"
[ -z "$out" ] || fail "dry run reached main()"

REAL="$(cd ../build && pwd)/libblood_stellaris.dylib"
if [ -f "$REAL" ]; then
    echo "--- real Blood library ---"
    run probe "$REAL" || fail "real blood probe"
    run active "$REAL" || fail "real blood active"
    ! grep -Eq 'bs_init failed|Blood trapped' "$LOG" || fail "real blood errored"
    OFFSETS="$GATE:gate"; run active "$REAL" "gate active" || fail "real blood gate"
    OFFSETS="$GATE:gate,$RENDER:render"
    BS_OUTER_RENDER_HZ=10 run active "$REAL" "render active" || fail "real blood render"
    grep -E 'Blood|stats\(exit\)' "$LOG" | sed 's/^/    /'
else
    echo "(build/libblood_stellaris.dylib not present: tested with stub only)"
fi
echo "ALL SHIM TESTS PASSED"
