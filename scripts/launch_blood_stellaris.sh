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
                                 [--gl-orphan|--no-gl-orphan] [--gl-vbo-ring]
                                 [--no-target-copy|--target-copy]
                                 [--cursor-dedup|--no-cursor-dedup]
                                 [--adaptive-lod] [--threads N]
                                 [--mesh-sort|--no-mesh-sort] [--mesh-lod]
                                 [--mesh-census] [--gl-mt]
                                 [--gl-single-data|--no-gl-single-data]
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
                                 [--mesh-lod-px F] [--mesh-lod-ratio F]
                                 [--mesh-lod-max-r F] [--no-target-memo]
                                 [--vblank-pace] [--battle-fps N]
                                 [--stutter-guard MS|--no-stutter-guard]
                                 [--no-smooth-autosave] [--no-tick-type-ema]
                                 [--wake-one-opt|--no-wake-one-opt]
                                 [--range-prefilter|--no-range-prefilter]
                                 [--range-prefilter-shadow]
                                 [--blood-hyperlane|--blood-hyperlane-shadow]
                                 [--hyperlane-probe] [--prefetch-handles]
                                 [--no-mesh-inst-anim] [--mtl-profile]
                                 [--tex-rotate|--no-tex-rotate]
                                 [--glyph-pbo|--no-glyph-pbo]
                                 [--no-backbuffer-msaa|--keep-backbuffer-msaa]
                                 [--skin-blend|--no-skin-blend]
                                 [--no-blood-hyperlane]
                                 [--gui-batch|--no-gui-batch] [--gui-batch-record-only]
                                 [--gfx-scan-tick|--no-gfx-scan-tick]
                                 [--locator-memo|--locator-memo-shadow|--no-locator-memo]
                                 [--entity-ensure-tick|--no-entity-ensure-tick]
                                 [--ship-half-rate|--no-ship-half-rate]
                                 [--no-half-rate-fx]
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
  --play60         100% lossless 60 FPS Fastest-speed play (lossless visuals;
              --opinion-cache makes the sim not bit-identical). Sets:
              --active --hz 60 --target-fps 60 --coalesce-events --no-vsync
                   --phase2 --gl-orphan --no-target-copy --cursor-dedup
                   --gl-single-data --mesh-sort --no-idle-sleep
                   --chunk-opt --target-memo --country-pair-memo --damage-memo
                   --deadline-cut --mesh-instance and BS_GL_ORPHAN_ALL=1
                   and BS_EMITTER_GUARD=1 (drop dead emitters before drawing)
                   --glyph-pbo --no-backbuffer-msaa --skin-blend
                   --blood-hyperlane --gui-batch --gfx-scan-tick --locator-memo
                   --entity-ensure-tick
                   A BS_* variable set to 0 still wins, e.g. BS_GL_ORPHAN=0
  --play60-max     3,200-ship mega-battle preset, 100% ship hulls visible:
              --play60 --mesh-lod --mesh-lod-max-r 1.35 --mesh-batch
              --particle-cap 120 --trail-thin 4 --sim-share 0.30
              --ship-half-rate
              (most FPS in big battles; fewer effects and turrets)
  --particle-cap N thin crowded particle types, keeping about min(12, max(4,
                   N/10)) emitters of each; small types stay whole (0 = off;
                   BS_PARTICLE_CAP). Turns BS_EMITTER_GUARD on; with it set to
                   0, instead add no emitters after N batches (flickers)
  --trail-thin K   with over 100 trails, draw 1 in K (0 = off; BS_TRAIL_THIN)
  --half-rate-fx   over 16 ms per frame, simulate particles every other frame
                   with the full time step (BS_HALF_RATE_FX=1; opt-in: particles
                   and star lights flicker)
  --mesh-batch     draw rigid groups sub-mesh first (BS_MESH_BATCH=1)
  --mesh-instance  draw identical rigid ships instanced (BS_MESH_INSTANCE=1;
              on in --play60; BS_DUMP_SHADERS=dir saves the shaders)
  --no-mesh-instance  BS_MESH_INSTANCE=0, also from --play60/--play60-max
  --mesh-lod-px F / --mesh-lod-ratio F / --mesh-lod-max-r F
                   BS_MESH_LOD_PX / _RATIO / _MAX_R
  --gl-orphan      orphan the trail/particle vertex buffers before each upload
                   (BS_GL_ORPHAN=1; BS_GL_ORPHAN_ALL=1 adds small VBs)
  --gl-vbo-ring    rotate 16 buffers per trail/particle VB (BS_GL_VBO_RING=1)
  --no-target-copy skip the per-ship copy of fleet targets (BS_NO_TARGET_COPY=1)
  --cursor-dedup   drop repeated -[NSCursor set] (BS_CURSOR_DEDUP=1)
  --adaptive-lod   hide trails, then particles, while p90 frame time > 18 ms
                   (BS_ADAPTIVE_LOD=1; off by default)
  --no-gl-orphan / --target-copy / --no-cursor-dedup
                   leave that patch out, also from --play60
  --gl-single-data one glBufferData per one-chunk upload, needs orphaning
                   (BS_GL_SINGLE_DATA=1)
  --mesh-sort      group the opaque ship queue by mesh (BS_MESH_SORT=1)
  --mesh-lod       drop sub-2.5px meshes when > 500 are queued (BS_MESH_LOD=1;
                   changes visuals, off by default; BS_MESH_LOD_PX/_MIN/_MAX_R,
                   BS_MESH_MAX_DRAWS=N caps the draws for A/B)
  --mesh-census    count the queue and projected sizes only (BS_MESH_CENSUS=1)
  --gl-mt          CGL multithreaded engine experiment (BS_GL_MT=1; off)
  --no-idle-sleep  skip Idle's frame-limiter sleep in an unpaused fastest-speed
                   game and time the save wait (BS_NO_IDLE_SLEEP=1)
  --no-mesh-sort / --no-gl-single-data / --allow-idle-sleep
                   leave that patch out, also from --play60
  --chunk-opt      ship-update jobs of 16 ships instead of ~450 (BS_CHUNK_OPT=1;
              --ship-chunk N / BS_SHIP_CHUNK)
  --target-memo    per-tick target-data memo, fill runs serially
              (BS_TARGET_MEMO=1; in --play60, --no-target-memo leaves it out)
  --target-memo-shadow  compare the memo with the original, change nothing
              (BS_TARGET_MEMO_SHADOW=1; wins over --target-memo)
  --country-pair-memo  per-tick country-pair flags (BS_COUNTRY_PAIR_MEMO=1)
  --damage-memo    per-thread weapon damage memo (BS_DAMAGE_MEMO=1;
              --damage-memo-shadow / BS_DAMAGE_MEMO_SHADOW=1 only compares)
  --deadline-cut   end each tick batch when the frame budget is spent, down to
              one tick (BS_DEADLINE_CUT=1; needs --target-fps)
  --sim-share F    let heavy ticks draw frames, sim share at least F, 0-0.9
              (BS_SIM_SHARE_MIN; default 0 = off)
  --prefer P       fps: 1/target budget (default); speed: 4/3 of it (BS_PREFER)
  --no-chunk-opt / --no-country-pair-memo / --no-deadline-cut / --no-target-memo
                   leave that patch out, also from --play60
  --vblank-pace    pace frames to the display refresh (BS_VBLANK_PACE=1; needs
                   --deadline-cut)
  --battle-fps N   frame-rate lock for battles, 1-60, 0 = off (BS_BATTLE_FPS)
  --stutter-guard MS  render mid-tick after MS without a frame, 1-1000
                   (BS_STUTTER_GUARD_MS; on at 14 with --deadline-cut)
  --no-stutter-guard / --no-smooth-autosave / --no-tick-type-ema
                   turn that default off (BS_STUTTER_GUARD_MS=0,
                   BS_SMOOTH_AUTOSAVE=0, BS_TICK_TYPE_EMA=0)
  --wake-one-opt / --no-wake-one-opt  lock-free wake of a spinning worker
                   (BS_WAKE_ONE_OPT; on with --worker-opt)
  --range-prefilter  drop far-off weapon targets early (BS_RANGE_PREFILTER=1;
                   on in --play60/--play60-max)
  --no-range-prefilter  leave it off, also in the presets
  --range-prefilter-shadow  only compare it with the original (wins)
  --hyperlane-probe  count and time hop-count lookup misses
                   (BS_HYPERLANE_PROBE=1; changes nothing)
  --blood-hyperlane-shadow  also solve misses with Blood and compare
                   (BS_BLOOD_HYPERLANE_SHADOW=1; wins)
  --blood-hyperlane  answer misses from Blood (BS_BLOOD_HYPERLANE=1; on in
                   --play60/--play60-max)
  --gui-batch      record GUI draws and merge them (BS_GUI_BATCH=1; on in
              --play60*; --gui-batch-record-only / BS_GUI_BATCH_RECORD_ONLY=1
              records and logs without batched drawing)
  --gfx-scan-tick  scan the galaxy's ships once per tick (BS_GFX_SCAN_TICK=1;
              on in --play60*)
  --locator-memo   memo locator name lookups (BS_LOCATOR_MEMO=1; on in --play60*;
              --locator-memo-shadow / BS_LOCATOR_MEMO_SHADOW=1 checks every hit)
  --entity-ensure-tick  re-check ship entities once per tick
              (BS_ENTITY_ENSURE_TICK=1; on in --play60*)
  --ship-half-rate update small distant ships every other frame; visual
              (BS_SHIP_HALF_RATE=1; on in --play60-max only, needs --mesh-lod)
  --no-blood-hyperlane / --no-gui-batch / --no-gfx-scan-tick /
  --no-locator-memo / --no-entity-ensure-tick / --no-ship-half-rate /
  --no-half-rate-fx
                   leave that patch out, also from the presets and the environment
  --prefetch-handles  also prefetch in the ship, fleet and ship-list loops
                   (BS_PREFETCH_HANDLES=1; needs --prefetch)
  --no-mesh-inst-anim  leave animated ships out of instancing
                   (BS_MESH_INST_ANIM=0)
  --mtl-profile    log Metal commits, render passes and GPU time (BS_MTL_PROFILE=1)
  --tex-rotate     rotate the light textures (BS_TEX_ROTATE=1; opt-in: no measured
                   gain and may flicker lights)
  --glyph-pbo      upload glyphs through a buffer (BS_GLYPH_PBO=1; on in --play60*)
  --no-backbuffer-msaa  no MSAA on the window back buffer, which only gets the
              composite and the GUI (BS_BACKBUFFER_MSAA=0; on in --play60*)
  --skin-blend     instanced skinned ships blend one bone matrix
              (BS_SKIN_BLEND=1; on by default with instancing and in --play60*)
  --no-tex-rotate / --no-glyph-pbo / --keep-backbuffer-msaa / --no-skin-blend
                   leave that patch out, also from --play60
  --threads N      pass threads=N to the game (job worker count, 1-64)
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
orphan="${BS_GL_ORPHAN:-0}" ring="${BS_GL_VBO_RING:-0}" nocopy="${BS_NO_TARGET_COPY:-0}"
cursor="${BS_CURSOR_DEDUP:-0}" lod="${BS_ADAPTIVE_LOD:-0}"
orphan_all="${BS_GL_ORPHAN_ALL:-0}" single="${BS_GL_SINGLE_DATA:-0}" glmt="${BS_GL_MT:-0}"
msort="${BS_MESH_SORT:-0}" mlod="${BS_MESH_LOD:-0}" census="${BS_MESH_CENSUS:-0}" nosleep="${BS_NO_IDLE_SLEEP:-0}"
chunk="${BS_CHUNK_OPT:-0}" schunk="${BS_SHIP_CHUNK:-16}" tmemo="${BS_TARGET_MEMO:-0}"
tshadow="${BS_TARGET_MEMO_SHADOW:-0}" pmemo="${BS_COUNTRY_PAIR_MEMO:-0}" dmemo="${BS_DAMAGE_MEMO:-0}"
dshadow="${BS_DAMAGE_MEMO_SHADOW:-0}" deadline="${BS_DEADLINE_CUT:-0}" share="${BS_SIM_SHARE_MIN:-0}"
prefer="${BS_PREFER:-fps}" no_chunk=0 no_pmemo=0 no_deadline=0
mbatch="${BS_MESH_BATCH:-0}" minst="${BS_MESH_INSTANCE:-0}" eguard="${BS_EMITTER_GUARD:-0}"
pcap="${BS_PARTICLE_CAP:-0}" tthin="${BS_TRAIL_THIN:-0}" halffx="${BS_HALF_RATE_FX:-0}"
# Phase 10. o_ holds the explicit flags.
guib="${BS_GUI_BATCH:-0}" guirec="${BS_GUI_BATCH_RECORD_ONLY:-0}" gscan="${BS_GFX_SCAN_TICK:-0}"
lmemo="${BS_LOCATOR_MEMO:-0}" lshadow="${BS_LOCATOR_MEMO_SHADOW:-0}"
ensure="${BS_ENTITY_ENSURE_TICK:-0}" shiphalf="${BS_SHIP_HALF_RATE:-0}"
o_guib="" o_gscan="" o_lmemo="" o_ensure="" o_shiphalf="" o_halffx="" no_hyper=0
lodpx="${BS_MESH_LOD_PX:-}" lodratio="${BS_MESH_LOD_RATIO:-}" lodmaxr="${BS_MESH_LOD_MAX_R:-}"
# Explicit flags, applied after the loop so that a later preset cannot undo them.
o_pcap="" o_tthin="" o_share="" no_tmemo=0 no_minst=0
# Phase 7/8. An empty value leaves the shim's own default.
vblank="${BS_VBLANK_PACE:-0}" battle="${BS_BATTLE_FPS:-0}" guard="${BS_STUTTER_GUARD_MS:-}"
smooth="${BS_SMOOTH_AUTOSAVE:-}" typeema="${BS_TICK_TYPE_EMA:-}" wake="${BS_WAKE_ONE_OPT:-}"
range="${BS_RANGE_PREFILTER:-0}" rshadow="${BS_RANGE_PREFILTER_SHADOW:-0}"
hyper="${BS_BLOOD_HYPERLANE:-0}" hshadow="${BS_BLOOD_HYPERLANE_SHADOW:-0}"
hprobe="${BS_HYPERLANE_PROBE:-0}" phandles="${BS_PREFETCH_HANDLES:-0}" instanim="${BS_MESH_INST_ANIM:-}"
no_range=0
# Phase 9. Empty leaves the shim's own default; o_ holds the explicit flags.
mtlprof="${BS_MTL_PROFILE:-}" texrot="${BS_TEX_ROTATE:-}" glyph="${BS_GLYPH_PBO:-}"
bbmsaa="${BS_BACKBUFFER_MSAA:-}" skinblend="${BS_SKIN_BLEND:-}"
o_texrot="" o_glyph="" o_bbmsaa="" o_skinblend=""
threads="" no_orphan=0 keep_copy=0 no_cursor=0 no_msort=0 no_single=0 keep_sleep=0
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
        --phase2) worker="${BS_WORKER_OPT:-1}" math="${BS_FAST_MATH:-1}"
                  prefetch="${BS_PREFETCH:-1}" opinion="${BS_OPINION_CACHE:-1}" ;;
        --gl-orphan) orphan=1 ;;
        --no-gl-orphan) no_orphan=1 ;;
        --gl-vbo-ring) ring=1 ;;
        --no-target-copy) nocopy=1 ;;
        --target-copy) keep_copy=1 ;;
        --cursor-dedup) cursor=1 ;;
        --no-cursor-dedup) no_cursor=1 ;;
        --adaptive-lod) lod=1 ;;
        --mesh-sort) msort=1 ;;
        --no-mesh-sort) no_msort=1 ;;
        --mesh-lod) mlod=1 ;;
        --mesh-census) census=1 ;;
        --gl-single-data) single=1 ;;
        --no-gl-single-data) no_single=1 ;;
        --gl-mt) glmt=1 ;;
        --no-idle-sleep) nosleep=1 ;;
        --allow-idle-sleep) keep_sleep=1 ;;
        --threads) [ $# -ge 2 ] || { usage >&2; exit 2; }; threads="$2"; shift ;;
        --target-fps) [ $# -ge 2 ] || { usage >&2; exit 2; }; target="$2"; shift ;;
        --warp-min) [ $# -ge 2 ] || { usage >&2; exit 2; }; wmin="$2"; shift ;;
        --warp-max) [ $# -ge 2 ] || { usage >&2; exit 2; }; wmax="$2"; shift ;;
        --coalesce-events) coalesce=1 ;;
        --no-vsync) novsync=1 ;;
        --particle-cap) [ $# -ge 2 ] || { usage >&2; exit 2; }; o_pcap="$2"; shift ;;
        --trail-thin) [ $# -ge 2 ] || { usage >&2; exit 2; }; o_tthin="$2"; shift ;;
        --half-rate-fx) o_halffx=1 ;;
        --no-half-rate-fx) o_halffx=0 ;;
        --no-blood-hyperlane) no_hyper=1 ;;
        --gui-batch) o_guib=1 ;;
        --no-gui-batch) o_guib=0 ;;
        --gui-batch-record-only) guirec=1 ;;
        --gfx-scan-tick) o_gscan=1 ;;
        --no-gfx-scan-tick) o_gscan=0 ;;
        --locator-memo) o_lmemo=1 ;;
        --locator-memo-shadow) lshadow=1 ;;
        --no-locator-memo) o_lmemo=0 ;;
        --entity-ensure-tick) o_ensure=1 ;;
        --no-entity-ensure-tick) o_ensure=0 ;;
        --ship-half-rate) o_shiphalf=1 ;;
        --no-ship-half-rate) o_shiphalf=0 ;;
        --mesh-batch) mbatch=1 ;;
        --mesh-instance) minst=1 ;;
        --no-mesh-instance) no_minst=1 ;;
        --mesh-lod-px) [ $# -ge 2 ] || { usage >&2; exit 2; }; lodpx="$2"; shift ;;
        --mesh-lod-ratio) [ $# -ge 2 ] || { usage >&2; exit 2; }; lodratio="$2"; shift ;;
        --mesh-lod-max-r) [ $# -ge 2 ] || { usage >&2; exit 2; }; lodmaxr="$2"; shift ;;
        --no-target-memo) no_tmemo=1 ;;
        --vblank-pace) vblank=1 ;;
        --battle-fps) [ $# -ge 2 ] || { usage >&2; exit 2; }; battle="$2"; shift ;;
        --stutter-guard) [ $# -ge 2 ] || { usage >&2; exit 2; }; guard="$2"; shift ;;
        --no-stutter-guard) guard=0 ;;
        --no-smooth-autosave) smooth=0 ;;
        --no-tick-type-ema) typeema=0 ;;
        --wake-one-opt) wake=1 ;;
        --no-wake-one-opt) wake=0 ;;
        --range-prefilter) range=1 ;;
        --no-range-prefilter) no_range=1 ;;
        --range-prefilter-shadow) rshadow=1 ;;
        --blood-hyperlane) hyper=1 ;;
        --blood-hyperlane-shadow) hshadow=1 ;;
        --hyperlane-probe) hprobe=1 ;;
        --prefetch-handles) phandles=1 ;;
        --no-mesh-inst-anim) instanim=0 ;;
        --mtl-profile) mtlprof=1 ;;
        --tex-rotate) o_texrot=1 ;;
        --no-tex-rotate) o_texrot=0 ;;
        --glyph-pbo) o_glyph=1 ;;
        --no-glyph-pbo) o_glyph=0 ;;
        --no-backbuffer-msaa) o_bbmsaa=0 ;;
        --keep-backbuffer-msaa) o_bbmsaa=1 ;;
        --skin-blend) o_skinblend=1 ;;
        --no-skin-blend) o_skinblend=0 ;;
        --play60|--play60-max)
                  if [ "$1" = --play60-max ]; then
                      mlod="${BS_MESH_LOD:-1}" mbatch="${BS_MESH_BATCH:-1}"
                      pcap="${BS_PARTICLE_CAP:-120}" tthin="${BS_TRAIL_THIN:-4}"
                      share="${BS_SIM_SHARE_MIN:-0.30}"
                      # Turrets are r 0.81-1.15, the smallest ship hull 1.66.
                      lodmaxr="${lodmaxr:-1.35}"
                      shiphalf="${BS_SHIP_HALF_RATE:-1}"
                  fi
                  mode=active turbo=0 hz=60 target=60
                  eguard="${BS_EMITTER_GUARD:-1}"
                  coalesce="${BS_COALESCE_EVENTS:-1}" novsync="${BS_NO_VSYNC:-1}"
                  worker="${BS_WORKER_OPT:-1}" math="${BS_FAST_MATH:-1}"
                  prefetch="${BS_PREFETCH:-1}" opinion="${BS_OPINION_CACHE:-1}"
                  orphan="${BS_GL_ORPHAN:-1}" nocopy="${BS_NO_TARGET_COPY:-1}"
                  cursor="${BS_CURSOR_DEDUP:-1}"
                  orphan_all="${BS_GL_ORPHAN_ALL:-1}" single="${BS_GL_SINGLE_DATA:-1}"
                  msort="${BS_MESH_SORT:-1}" nosleep="${BS_NO_IDLE_SLEEP:-1}"
                  chunk="${BS_CHUNK_OPT:-1}" pmemo="${BS_COUNTRY_PAIR_MEMO:-1}"
                  dmemo="${BS_DAMAGE_MEMO:-1}" deadline="${BS_DEADLINE_CUT:-1}"
                  tmemo="${BS_TARGET_MEMO:-1}" minst="${BS_MESH_INSTANCE:-1}"
                  range="${BS_RANGE_PREFILTER:-1}"
                  texrot="${BS_TEX_ROTATE:-0}" glyph="${BS_GLYPH_PBO:-1}"
                  bbmsaa="${BS_BACKBUFFER_MSAA:-0}" skinblend="${BS_SKIN_BLEND:-1}"
                  hyper="${BS_BLOOD_HYPERLANE:-1}" guib="${BS_GUI_BATCH:-1}"
                  gscan="${BS_GFX_SCAN_TICK:-1}" lmemo="${BS_LOCATOR_MEMO:-1}"
                  ensure="${BS_ENTITY_ENSURE_TICK:-1}" ;;
        --chunk-opt) chunk=1 ;;
        --no-chunk-opt) no_chunk=1 ;;
        --ship-chunk) [ $# -ge 2 ] || { usage >&2; exit 2; }; schunk="$2"; shift ;;
        --target-memo) tmemo=1 ;;
        --target-memo-shadow) tshadow=1 ;;
        --country-pair-memo) pmemo=1 ;;
        --no-country-pair-memo) no_pmemo=1 ;;
        --damage-memo) dmemo=1 ;;
        --damage-memo-shadow) dshadow=1 ;;
        --deadline-cut) deadline=1 ;;
        --no-deadline-cut) no_deadline=1 ;;
        --sim-share) [ $# -ge 2 ] || { usage >&2; exit 2; }; o_share="$2"; shift ;;
        --prefer) [ $# -ge 2 ] || { usage >&2; exit 2; }; prefer="$2"; shift ;;
        --auto-cmd) [ $# -ge 2 ] || { usage >&2; exit 2; }; auto="$2"; shift ;;
        -h|--help) usage; exit 0 ;;
        --) shift; break ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done
[ "$no_orphan" = 0 ] || orphan=0
[ "$keep_copy" = 0 ] || nocopy=0
[ "$no_cursor" = 0 ] || cursor=0
[ "$no_msort" = 0 ] || msort=0
[ "$no_single" = 0 ] || single=0
[ "$keep_sleep" = 0 ] || nosleep=0
[ "$no_chunk" = 0 ] || chunk=0
[ "$no_pmemo" = 0 ] || pmemo=0
[ "$no_deadline" = 0 ] || deadline=0
[ "$no_tmemo" = 0 ] || tmemo=0
[ "$no_minst" = 0 ] || minst=0
[ "$no_range" = 0 ] || range=0
[ "$no_hyper" = 0 ] || hyper=0
guib="${o_guib:-$guib}" gscan="${o_gscan:-$gscan}" lmemo="${o_lmemo:-$lmemo}"
ensure="${o_ensure:-$ensure}" shiphalf="${o_shiphalf:-$shiphalf}" halffx="${o_halffx:-$halffx}"
# --no-locator-memo also drops the shadow mode, which would install the hook.
[ "$o_lmemo" != 0 ] || lshadow=0
texrot="${o_texrot:-$texrot}" glyph="${o_glyph:-$glyph}"
bbmsaa="${o_bbmsaa:-$bbmsaa}" skinblend="${o_skinblend:-$skinblend}"
pcap="${o_pcap:-$pcap}" tthin="${o_tthin:-$tthin}" share="${o_share:-$share}"
[[ "$pcap" =~ ^[0-9]{1,6}$ ]] || { echo "--particle-cap must be a count (0 = off)" >&2; exit 2; }
# The cap thins through the emitter guard; without it, it cuts and flickers.
[ -n "${BS_EMITTER_GUARD:-}" ] || [ "$pcap" -eq 0 ] || eguard=1
[[ "$tthin" =~ ^[0-9]{1,4}$ ]] || { echo "--trail-thin must be 0-1000" >&2; exit 2; }
for f in "$lodpx" "$lodratio" "$lodmaxr"; do
    [ -z "$f" ] || [[ "$f" =~ ^([0-9]+(\.[0-9]*)?|\.[0-9]+)$ ]] ||
        { echo "--mesh-lod-px/-ratio/-max-r must be numbers" >&2; exit 2; }
done
[[ "$schunk" =~ ^[0-9]{1,5}$ ]] && ((10#$schunk >= 1)) ||
    { echo "--ship-chunk must be 1-99999" >&2; exit 2; }
[[ "$share" =~ ^(0|0?\.[0-9]+)$ ]] && awk -v s="$share" 'BEGIN { exit !(s <= 0.9) }' ||
    { echo "--sim-share must be 0-0.9" >&2; exit 2; }
case "$prefer" in fps|speed) ;; *) echo "--prefer must be fps or speed" >&2; exit 2 ;; esac
[[ "$battle" =~ ^[0-9]{1,2}$ ]] && ((10#$battle <= 60)) ||
    { echo "--battle-fps must be 1-60 (0 = off)" >&2; exit 2; }
[ -z "$guard" ] || { [[ "$guard" =~ ^[0-9]{1,4}$ ]] && ((10#$guard <= 1000)); } ||
    { echo "--stutter-guard must be 1-1000 ms (0 = off)" >&2; exit 2; }
[ -z "$threads" ] || { [[ "$threads" =~ ^[0-9]{1,2}$ ]] && ((10#$threads >= 1 && 10#$threads <= 64)); } ||
    { echo "--threads must be 1-64" >&2; exit 2; }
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
[ -z "$threads" ] || args+=("threads=$threads")

if [ "$mode" = vanilla ]; then
    [ -z "$auto" ] || { echo "--auto-cmd/BS_AUTO_CMD needs the shim; use --probe" >&2; exit 2; }
    case "$worker$math$prefetch$opinion$novsync$coalesce$orphan$ring$nocopy$cursor$lod$orphan_all$single$glmt$msort$mlod$census$nosleep$chunk$tmemo$tshadow$pmemo$dmemo$dshadow$deadline$mbatch$minst$eguard$halffx${pcap#0}${tthin#0}${share#0}${target#0}$vblank${battle#0}$range$rshadow$hyper$hshadow$hprobe$phandles${mtlprof#0}${texrot#0}${glyph#0}${skinblend#0}$([ "$bbmsaa" != 0 ] || echo 1)$guib$guirec$gscan$lmemo$lshadow$ensure$shiphalf" in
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
export BS_GL_ORPHAN="$orphan" BS_GL_VBO_RING="$ring" BS_NO_TARGET_COPY="$nocopy"
export BS_CURSOR_DEDUP="$cursor" BS_ADAPTIVE_LOD="$lod"
export BS_GL_ORPHAN_ALL="$orphan_all" BS_GL_SINGLE_DATA="$single" BS_GL_MT="$glmt"
export BS_MESH_SORT="$msort" BS_MESH_LOD="$mlod" BS_MESH_CENSUS="$census" BS_NO_IDLE_SLEEP="$nosleep"
export BS_MESH_BATCH="$mbatch" BS_MESH_INSTANCE="$minst" BS_EMITTER_GUARD="$eguard"
export BS_PARTICLE_CAP="$pcap" BS_TRAIL_THIN="$tthin" BS_HALF_RATE_FX="$halffx"
[ -z "$lodpx" ] || export BS_MESH_LOD_PX="$lodpx"
[ -z "$lodratio" ] || export BS_MESH_LOD_RATIO="$lodratio"
[ -z "$lodmaxr" ] || export BS_MESH_LOD_MAX_R="$lodmaxr"
export BS_CHUNK_OPT="$chunk" BS_SHIP_CHUNK="$schunk" BS_COUNTRY_PAIR_MEMO="$pmemo"
export BS_TARGET_MEMO="$tmemo" BS_TARGET_MEMO_SHADOW="$tshadow"
export BS_DAMAGE_MEMO="$dmemo" BS_DAMAGE_MEMO_SHADOW="$dshadow"
export BS_DEADLINE_CUT="$deadline" BS_SIM_SHARE_MIN="$share" BS_PREFER="$prefer"
export BS_VBLANK_PACE="$vblank" BS_BATTLE_FPS="$battle" BS_PREFETCH_HANDLES="$phandles"
export BS_RANGE_PREFILTER="$range" BS_RANGE_PREFILTER_SHADOW="$rshadow"
export BS_BLOOD_HYPERLANE="$hyper" BS_BLOOD_HYPERLANE_SHADOW="$hshadow" BS_HYPERLANE_PROBE="$hprobe"
export BS_GUI_BATCH="$guib" BS_GUI_BATCH_RECORD_ONLY="$guirec" BS_GFX_SCAN_TICK="$gscan"
export BS_LOCATOR_MEMO="$lmemo" BS_LOCATOR_MEMO_SHADOW="$lshadow"
export BS_ENTITY_ENSURE_TICK="$ensure" BS_SHIP_HALF_RATE="$shiphalf"
[ -z "$guard" ] || export BS_STUTTER_GUARD_MS="$guard"
[ -z "$smooth" ] || export BS_SMOOTH_AUTOSAVE="$smooth"
[ -z "$typeema" ] || export BS_TICK_TYPE_EMA="$typeema"
[ -z "$wake" ] || export BS_WAKE_ONE_OPT="$wake"
[ -z "$instanim" ] || export BS_MESH_INST_ANIM="$instanim"
[ -z "$mtlprof" ] || export BS_MTL_PROFILE="$mtlprof"
[ -z "$texrot" ] || export BS_TEX_ROTATE="$texrot"
[ -z "$glyph" ] || export BS_GLYPH_PBO="$glyph"
[ -z "$bbmsaa" ] || export BS_BACKBUFFER_MSAA="$bbmsaa"
[ -z "$skinblend" ] || export BS_SKIN_BLEND="$skinblend"
if [ "$check" = 1 ]; then export BS_DRY_RUN=1; else unset BS_DRY_RUN; fi
unset BS_SKIP_UUID_CHECK

cd "$game"
# Assigned on the exec line itself: SIP-protected tools (env, arch) strip DYLD_*.
DYLD_INSERT_LIBRARIES="$shim" exec "$bin" "${args[@]}"
