# Research notes

The working notes behind the patches. You don't need any of this to play; start at the [main README](../../README.md).

These are snapshots from the time they were written. Plans and estimates may be out of date; measured results live in [benchmark_results.md](../benchmark_results.md). Offsets apply only to Stellaris 4.6.2 (9281) arm64. The CPU sample files they mention (`profiles/`) are local captures and are not published.

## Reverse engineering

| Note | What's inside |
|---|---|
| [re_hotspots.md](re_hotspots.md) | The first hotspot map of the arm64 binary |
| [re_60fps_render.md](re_60fps_render.md) | Render loop, GUI and armada hook blueprint |
| [re_opengl_metal_layer.md](re_opengl_metal_layer.md) | Apple's OpenGL 2.1 over Metal layer and the buffer upload stall |
| [re_armada_combat_sim.md](re_armada_combat_sim.md) | How combat scales with ship count, and the deep-copy waste |
| [re_hyperlane_wire.md](re_hyperlane_wire.md) | Plugging the Blood hop solver into the game's pathfinding |
| [phase1_profile_analysis.md](phase1_profile_analysis.md) | Pure-simulation profile after the first hook |

## Architecture and roadmaps

| Note | What's inside |
|---|---|
| [opus_perf_roadmap.md](opus_perf_roadmap.md) | Performance roadmap after Phase 1 |
| [opus_60fps_armada_plan.md](opus_60fps_armada_plan.md) | Phase 4: the 3,200-ship battle from 10.6 FPS toward 60 |
| [astra_opengl_60fps_plan.md](astra_opengl_60fps_plan.md) | Phase 4: OpenGL submission and ship instancing |
| [opus_gl_metal_deep_dive.md](opus_gl_metal_deep_dive.md) | What was left in OpenGL to Metal after Phase 8 |
| [opus_phase10_battle_cpu.md](opus_phase10_battle_cpu.md) | Phase 10: GUI batcher and per-frame graphics updates |

## Physical-ceiling braintrust

Three independent takes on "how far can this machine actually go?"

| Note | What's inside |
|---|---|
| [ideas_astra_ceiling.md](ideas_astra_ceiling.md) | Eight experiments for smooth Fastest play and full battles |
| [ideas_opus_ceiling.md](ideas_opus_ceiling.md) | Where the frame drops come from and where the limit is |
| [ideas_fable_ceiling.md](ideas_fable_ceiling.md) | Smoothness first: hitches, autosaves, 120 Hz pacing |
