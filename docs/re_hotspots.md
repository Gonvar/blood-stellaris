# Stellaris 4.6.2 (arm64): reverse engineering and hotspot map

Target: arm64 slice, UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`, `__TEXT` = `0x100000000`, ad-hoc linker-signed, no hardened runtime.
All offsets below are from `__TEXT` base. Runtime address = image base + offset.

Method: static analysis (`otool -tv`, `LC_FUNCTION_STARTS`, RTTI/vtables, string xrefs; prologue spot-checked in `lldb -b`) plus `profiles/baseline_one_year.sample.txt`.
**Nothing here has been hooked or run yet.** Behaviour notes come from disassembly and the sample. Class and function names come from RTTI and log strings; names without those are inferred and marked "(inferred)".

## 1. Summary

**Recommended hook: `+0x973d5c`, the in-simulation redraw gate.** All 106 calls to the pump `+0x7b3ce4` are preceded by a call to this gate. It does not affect the normal main loop.

| Main thread (3338 samples) | Samples | % |
|---|---|---|
| Inside pump `+0x7b3ce4` (nested frames during sim) | 2007 | 60.1 |
| ├ nested render `+0x973748` | 1584 | 47.5 |
| ├─ GUI draw `+0x2531aec` | 613 | 18.4 |
| └─ present `+0x2531e94` (includes GL flush wait) | 576 | 17.3 |
| Session update `+0x24e5b28`, excluding pump | 755 | 22.6 |
| Outer (normal main loop) render | 315 | 9.4 |

Removing the pump gives at most about 2.5x on main-thread time. **Actual wall-clock gain will be lower**, because some pumps run while workers are computing in parallel. Measure it against the 78 s baseline.

Call chain:

```
+0x248343c main loop
 └ +0x2482bdc(app, 1)                    one frame: events, steam, idler, frame counter
    └ CGameIdler::Idle +0x7ab9e8(idler,1)          vtable +0x60
       ├ +0x63d1c8 → +0x63d204           installs pump callbacks on the session
       │   └ +0x24e51bc → +0x24e5b28     session update (session.cpp)
       │       ├ CGameState tick +0x7c6a5c (gamestate.cpp "TICK: %s : %d")
       │       │   ├ DailyUpdate   +0x7c9140
       │       │   ├ MicroUpdate   +0x7c7de0
       │       │   ├ MonthlyUpdate +0x7db430
       │       │   └ +0x7c8f1c → UpdateAIParallel +0x106c270
       │       └ pump +0x7b3ce4 → +0x2482bdc(app, 0) → Idle(idler,0): no sim, render only
       └ +0x7acecc (vtable +0xb0) → tail-calls CInGameIdler::Render +0x973748 (vtable +0x130)
```

The simulation runs **synchronously on the main thread inside `Idle`**. The "mid-tick pump" is a full nested frame with `runSim = 0`.

## 2. Frame and pump functions

### 2.1 Gate `+0x973d5c` – **PRIMARY HOOK**

- Range: `+0x973d5c` – `+0x973df0`
- Signature: `typedef bool (*redraw_gate_fn)(void *ingame_idler /*x0*/, double slack_sec /*d0*/);` returns `w0` (0/1)
- Behaviour: `fps = max(30, min(a, b))` from two graphics settings (`+0x253ad60`, `+0x253ae74`). Returns `now - [[idler+0xd8]+0xd0] >= 1/fps - slack`. The timestamp is written by present (`+0x2531e94`). Callers pass `slack = 0.001`. It has no side effects.
- So the game redraws at the fps cap (at least 30 Hz) **all through the simulation**.
- Callers: 107 sites; 106 are pump gates. The other is the predicate `+0x7b3c18` ("should pump now", no direct callers found).

First 24 bytes: `e9 23 bd 6d f4 4f 01 a9 fd 7b 02 a9 fd 83 00 91 08 40 60 1e f3 03 00 aa`

```
+973d5c stp d9, d8, [sp, #-0x30]!
+973d60 stp x20, x19, [sp, #0x10]
+973d64 stp x29, x30, [sp, #0x20]
+973d68 add x29, sp, #0x20
+973d6c fmov d8, d0
+973d70 mov x19, x0
```
**No PC-relative instructions in the first 24 bytes** (first `bl` is at `+0x973d74`).

Suggested replacement:

```c
static redraw_gate_fn orig_gate;
static uint64_t last_ns;                       // main thread only
static uint64_t min_ns = 100000000ull;         // 10 Hz; make configurable

static bool hk_gate(void *idler, double slack) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now - last_ns < min_ns) return false;
    if (!orig_gate(idler, slack)) return false;
    last_ns = now;
    return true;
}
```
Use your own clock. The game's timestamp is not updated when present is skipped (`[gfx+0x90] == 0`).
`last_ns` is stamped when a redraw is *allowed*; the other conditions at the call site may still reject it, which only delays the next redraw by `min_ns`.

Safety:
- Returning `false` is a path the game takes constantly. Every caller just continues the simulation.
- Thread: call sites in parallel-for bodies first check `+0x279c210` (true on the main/render thread, inferred), so treat it as main-thread. A plain static is enough; `_Atomic` costs nothing if you prefer.
- No gamestate writes, so save and determinism behaviour of the sim should be unchanged. Frame-rate dependent code (`[app+0x3a0]` delta time) sees longer deltas.
- Keep `min_ns` at 250 ms or less. The pump is also what polls macOS events during a tick; too long a gap gives a beachball and laggy input.

### 2.2 Pump `+0x7b3ce4` – fallback hook

- Range: `+0x7b3ce4` – `+0x7b3ddc` (`+0x7b3d4c` is the return address of `bl +0x2482bdc`)
- Signature: `typedef void (*pump_fn)(void);` (reads no argument registers; loads the global idler `[+0x35f81e0]`, app = `[idler+0x130]`)
- Behaviour: saves and sets `idler+0x5b8`, byte `+0x35b5cf8`, byte `+0x35b5cb8` (gamestate access flags, inferred); calls `+0x2482bdc(app, 0)`, `app->vtbl[+0x78]()`, `+0x24e6a14`; restores flags.

First 24 bytes: `fc 6f ba a9 fa 67 01 a9 f8 5f 02 a9 f6 57 03 a9 f4 4f 04 a9 fd 7b 05 a9` (six `stp`, **no PC-relative**; first `adrp` is at `+0x7b3d00`).

Returning early is safe (void, nothing touched yet). Use the same time throttle, never an unconditional return. Hooking the gate is better because it leaves the other call-site conditions intact.

Pump entry points, all gated by `+0x973d5c`: `+0x7c1820` (session callback stored at `session+0x910`, invoked at `+0x24e6304`), `+0x7b3b34` (parallel-for, no args used), `+0x7b3ddc` (bool), `+0x7b3eb8` (`ctx, bool, file, line`), and inline gates in `+0x7c6a5c`, `+0x7c7de0`, `+0x7c9140` (68 sites), `+0x7db430`, `+0x879290` etc.
Call-site conditions besides the gate: `idler+0x5b8 != 0`, byte `+0x35b5d00 != 0`, int `+0x35b5cfc == 1`, `[gamestate+0x98] != 0`.

### 2.3 Frame function `+0x2482bdc` (do not hook for throttling)

- Range: `+0x2482bdc` – `+0x2482ee8`. `+0x2482d68` is the return address of `idler->vtbl[+0x60](idler, runSim)`.
- Signature: `void (*)(void *app /*x0*/, bool run_sim /*w1*/);`
- Behaviour: Steam callbacks (`+0x29cbd28`), event polling (`+0x24ef994` → `nextEventMatchingMask`, result at `app+0x388` = quit), delta time, `Idle`, idler state switch, frame counter `app+0x3a8++`.
- Prologue: `e9 23 bb 6d f8 5f 01 a9 f6 57 02 a9 f4 4f 03 a9 fd 7b 04 a9 fd 03 01 91` (`stp`×5, `add x29`; no PC-relative).
- Skipping it for `run_sim == 0` also skips events and quit handling. Skipping it for `run_sim == 1` stops the simulation.

### 2.4 `+0x7ab9e8`, the function containing `+0x7ac774`

- `CGameIdler::Idle`, range `+0x7ab9e8` – `+0x7acaf0`, vtable `+0x60` of CInGameIdler, CFrontEndIdler, CGameIdler, CCombatDebugIdler.
- Signature: `void (*)(void *idler, bool run_sim);`
- Order: if `run_sim`, sim (`bl +0x63d1c8` at `+0x7aba2c`); input/audio/GUI update; fps-cap `sleep_for` (`+0x7ac1c8`); `vtbl[+0xb0](idler, run_sim)` = render (`blr` at `+0x7ac770`, returns at `+0x7ac774`). Do not hook.
- Prologue: `ff c3 07 d1 e9 23 18 6d fc 6f 19 a9 fa 67 1a a9 f8 5f 1b a9 f6 57 1c a9`.

### 2.5 `+0x973b28` and `+0x973c5c` are return addresses inside CInGameIdler::Render

`+0x973748` – `+0x973d5c`, `void (*)(void *idler, bool run_sim)`, vtable `+0x130`.
- `+0x973b24 bl +0x2531aec(idler->gfx)` (GUI draw; returns at `+0x973b28`)
- `+0x973c58 bl +0x2531e94(idler->gfx)` (present; returns at `+0x973c5c`)

| Function | Range | Signature | First 24 bytes |
|---|---|---|---|
| Render thunk | `+0x7acecc`–`+0x7acfb8` | `void(idler, bool)` | `f6 57 bd a9 f4 4f 01 a9 fd 7b 02 a9 fd 83 00 91 f3 03 01 aa f4 03 00 aa` |
| Render | `+0x973748`–`+0x973d5c` | `void(idler, bool)` | `ff 83 04 d1 e9 23 0b 6d fc 6f 0c a9 fa 67 0d a9 f8 5f 0e a9 f6 57 0f a9` |
| GUI draw | `+0x2531aec`–`+0x2531b70` | `void(gfx)` (tail call) | `f6 57 bd a9 f4 4f 01 a9 fd 7b 02 a9 fd 83 00 91 f3 03 00 aa 00 2c 40 f9` |
| Present | `+0x2531e94`–`+0x2531fd4` | `void(gfx)` | `eb 2b bc 6d e9 23 01 6d f4 4f 02 a9 fd 7b 03 a9 fd c3 00 91 f3 03 00 aa` |
| GUI tree walk | `+0x287ce34`–`+0x287d14c` | recursive, `x0..x6` | `ff 43 03 d1 e9 23 06 6d fc 6f 07 a9 fa 67 08 a9 f8 5f 09 a9 f6 57 0a a9` |

None of these first 24 bytes are PC-relative. `+0x287ceb0` is inside the GUI tree walk (return from its self-call at `+0x287ceac`).
The cvwait under present is `+0x26d212c` (a `pthread_cond_wait` wrapper) called from the GL thread sync `+0x26c587c`. `+0x26d212c` has `cbz` at byte 12; do not hook it.

**Do not skip Render or present on their own.** Present writes the gate's timestamp. If you skip it, the stock gate stays true and the pump runs at every call site, the screen freezes, and the render thunk's bookkeeping is lost.

## 3. Simulation hotspots

### 3.1 Main thread

"Own" = inclusive minus pump.

| Offset (sample) | Function | Incl. | Pump | Own |
|---|---|---|---|---|
| `+0x24e54d8` (in `+0x24e51bc`) | session update wrapper, returns bool | 2612 | 1856 | ~756 |
| `+0x24e5dac` (in `+0x24e5b28`) | `vcall` into the game-state tick (session.cpp command loop) | 2281 | 1597 | 684 |
| `+0x7c7060` → `+0x7c9140` | **CGameState::DailyUpdate** | 954 | 676 | 278 |
| `+0x7c6e98` → `+0x7c7de0` | **CGameState::MicroUpdate** | 775 | 563 | 212 |
| `+0x7c71e4` → `+0x7db430` | **CGameState::MonthlyUpdate** | 317 | 166 | 151 |
| `+0x7c6f30` → `+0x7c8f1c` | AI update → `+0x106c270` UpdateAIParallel | 118 | 96 | 22 |

`+0x7c7060` and `+0x7c6e98` are call sites inside the tick function `+0x7c6a5c`.
Under MicroUpdate: ship update parallel `+0x7de540` (238, mostly pump), fleet movement `+0x11aa858` (76).
Job system (inferred): kick/wait helpers `+0x2796970`, `+0x2796b70`, `+0x2799c48`.

### 3.2 Workers

| Sample offset | Function (start) | Identity | Incl. samples |
|---|---|---|---|
| `+0x11b6d60` | `+0x11b6c80` (via `+0x11b6bf8`) | parallel-for `SShipMoveUpdateFunc`: per-fleet movement and order upkeep | 199 |
| `+0x8930ac` | `+0x892f84` | parallel-for `CCountry::MonthlyUpdateStrategy` (country AI) | 187 |
| `+0x106e8d8` | `+0x106e798` (via `+0x106e710`) | `CUpdateAIFunctor` parallel-for with frame pumping | 132 |
| `+0x879408` | `+0x879290` | `CGameState::DailyUpdate()::$_123`, per country → `+0x25f364` (empire size / navy) | 103 |
| `+0x87c658` | `+0x87c5d8` | `CGameState::DailyUpdate()::$_127` → `+0x261990` (purpose not identified) | 100 |

Other worker costs:
- **Triggers/scripts:** `+0xe34000`, `+0xe36068` (CRootTrigger evaluate, 379/365), `+0x2336cb4` (CScriptedTrigger), `+0x232e458` (COrTrigger), `+0x233311c` (CContextTrigger).
- **AI:** `+0xf33404` (CCountryAI) → `+0xf34f64`; `+0x1069558` MakeAIDiplomaticAction.
- **Hyperlane pathfinding:** `+0x310fe0` (139 samples, 86 self), `CAStarAlgorithm<CAStarHyperlaneWithBypassConfigPolicy<...>>`, reached from `+0xf34f64` → `+0x5bc110` → `+0x2c53cc` during MonthlyUpdateStrategy. RTTI also shows `CFleet::DailyUpdateHandleOrderPathfinding` jobs.
- **Modifiers:** `modifier_node_manager.h`: `+0x808838`, `+0x80a2dc` (parallel update), `+0x808614` (BuildDependencyGraph), `+0x48fc84` (Update).
- **Planets/pops:** `+0x12b2914` CPlanetManager::DailyUpdate. No pop-job or pop-group calculation stands out in this sample.

The 18 `Task_*` threads are mostly idle (busy samples per thread: 0–292 of 3338). Parallelising sim phases is a much larger and riskier job than the gate hook.

### 3.3 Simulation hook targets (instrumentation only)

Changing or skipping these changes game results and can corrupt saves or desync multiplayer. Use them only for timing: forward all arguments unchanged and return the original value. Pointer types are opaque.

| Offset | Typedef | Thread |
|---|---|---|
| `+0x24e51bc` | `bool (*)(void *session)` | main |
| `+0x24e5b28` | `void (*)(void *session)` | main |
| `+0x7c6a5c` | `void (*)(void *gamestate, void *arg1)` | main |
| `+0x7c9140` | `void (*)(void *gamestate)` | main |
| `+0x7c7de0` | `void (*)(void *gamestate)` | main |
| `+0x7db430` | `void (*)(void *gamestate)` | main |
| `+0x892f84`, `+0x879290`, `+0x87c5d8` | `void (*)(void *std_function_impl)` | main and workers |
| `+0x11b6c80`, `+0x106e798` | `void (*)(void *parallel_job)` | main and workers |
| `+0x310fe0` | `uint64_t (*)(x0, x1, x2, x3, x4, x5)` (return type unverified) | workers; reentrant |

`x1..` for the game-state functions beyond those listed were not traced; a pass-through shim should preserve `x0..x7`, `d0..d7` and `x8`.

Prologues (first 24 bytes; **none PC-relative**):

| Offset | Bytes | Instructions |
|---|---|---|
| `+0x24e51bc` | `ff 83 05 d1 fc 6f 13 a9 f4 4f 14 a9 fd 7b 15 a9 fd 43 05 91 f3 03 00 aa` | `sub sp,#0x160; stp×3; add x29; mov x19,x0` |
| `+0x24e5b28` | `e9 23 b9 6d fc 6f 01 a9 fa 67 02 a9 f8 5f 03 a9 f6 57 04 a9 f4 4f 05 a9` | `stp d9,d8,[sp,#-0x70]!; stp×5` |
| `+0x7c6a5c`, `+0x7c7de0`, `+0x7db430`, `+0x106e798`, `+0x310fe0` | `fc 6f ba a9 fa 67 01 a9 f8 5f 02 a9 f6 57 03 a9 f4 4f 04 a9 fd 7b 05 a9` | `stp x28,x27,[sp,#-0x60]!; stp×5` |
| `+0x7c9140` | `e9 23 b9 6d fc 6f 01 a9 fa 67 02 a9 f8 5f 03 a9 f6 57 04 a9 f4 4f 05 a9` | `stp d9,d8,[sp,#-0x70]!; stp×5` (`adrp x16` / `__chkstk_darwin` follows at `+0x7c9164`) |
| `+0x892f84`, `+0x11b6c80`, `+0x879290` | `ff c3 01 d1 fc 6f 01 a9 fa 67 02 a9 f8 5f 03 a9 f6 57 04 a9 f4 4f 05 a9` | `sub sp,#0x70; stp×5` |
| `+0x87c5d8` | `fa 67 bb a9 f8 5f 01 a9 f6 57 02 a9 f4 4f 03 a9 fd 7b 04 a9 fd 03 01 91` | `stp x26,x25,[sp,#-0x50]!; stp×4; add x29` |

## 4. Shim notes

- Verify the image UUID before patching and do nothing on mismatch. Also compare the 24 prologue bytes.
- Only the arm64 slice matches these offsets; no-op under Rosetta/x86_64.
- A 16-byte trampoline (`ldr x16, #8; br x16; .quad addr`) fits in all listed prologues. Install before the first game tick (constructor in the injected dylib), flip page protection with `VM_PROT_COPY`, and call `sys_icache_invalidate`. Whether patching `__TEXT` of this ad-hoc signed binary is accepted by the running macOS has **not been tested**.
- C++ exceptions can unwind through several of these functions; keep hooks as plain frames that do not catch or swallow them.

## 5. Suggested test

1. Hook `+0x973d5c` only, at 10 Hz. Rerun `one_year` and compare with 78 s.
2. Check during a run: window stays responsive, pause/speed keys work, quit works, save then reload succeeds.
3. Try 4 Hz and 30 Hz to see the sensitivity, then resample. The next costs to look at are the outer render (~9%) and the main thread's serial DailyUpdate/MicroUpdate work.
