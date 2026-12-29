# Hyper swarm benchmark (Stellaris Corona Borealis v4.6.2)

**Status: verified live in-game on Corona Borealis v4.6.2 (see `docs/benchmark_results.md` for vanilla vs optimized FPS results).**

| File | Does |
|---|---|
| `scripts/hyper_swarm_armada.txt` | Late-game galaxy, AI swarms, Cetana (dormant), 24 player armadas at your capital |
| `scripts/hyper_swarm_clash.txt` | Cetana war, your armadas jump into her capital system, AI fleets hit enemy capitals, camera moves to Cetana |

Both are also copied to `~/Documents/Paradox Interactive/Stellaris/` (copy again after editing).

## Ship counts

| Side | Armadas | Ships |
|---|---|---|
| Player | 24 (+0–12 capital top-ups) | 2,016 (+0–120) |
| Cetana war fleets | 6 vanilla + 90 | 1,056, plus her Titan, 7 starbases and platforms |
| AI empires (total) | 32 | 1,280 |

Player + Cetana: about 3,070–3,200 mobile ships. Whole galaxy: about 4,350, plus Prethoryn and existing fleets.

Each player armada (84 ships):

| Design | Size | Per armada | Total |
|---|---|---|---|
| `NAME_Mindwarden_Corvette` | corvette | 36 | 864 |
| `NAME_Mindwarden_Frigate` | frigate | 18 | 432 |
| `NAME_Mindwarden_Destroyer` | destroyer | 14 | 336 |
| `NAME_Sage` / `NAME_Glory` (alternating) | FE escort | 8 | 192 |
| `NAME_Mindwarden_Cruiser` | cruiser | 4 | 96 |
| `NAME_Mindwarden_Battleship` | battleship | 2 | 48 |
| `NAME_Avatar` | FE battleship | 1 | 24 |
| `NAME_Eternal` | FE titan | 1 | 24 |

Small ships: 1,824. Capitals: 192.

- Fleet power could not be computed offline. If the fixed 24 armadas are below 5M, up to 12 top-up armadas (2 `NAME_Eternal` + 8 `NAME_Avatar`) spawn until it is reached. Above 5M, none spawn.
- AI armada (40 ships): 20 corvettes, 8 frigates, 8 destroyers, 3 cruisers, 1 battleship (Mindwarden designs), dealt round-robin over all AI empires.
- Cetana war fleet (11 ships): 9 `NAME_Synth_Queen_Harrier`, 2 `NAME_Synth_Queen_Royal_Guard`.
- Counts are fixed, so her fleet power depends on crisis strength.

## Make the save (`BENCH_HYPER_SWARM`)

1. New game, no Ironman, The Machine Age enabled, at least one Fallen Empire and several AI empires. Use the same galaxy settings and crisis strength for all compared runs.
2. Pause, close all windows, select nothing.
3. Console: `run hyper_swarm_armada.txt`. Expect a long freeze.
4. Check `logs/error.log`, your fleet count and that Cetana exists.
5. Save as `BENCH_HYPER_SWARM`. Run the script once per game.

Use a throwaway game: Cetana's spawn destroys a colony world.

Megastructures and state: gateways and hyper relays, a mega shipyard, strategic coordination center, art installation and interstellar assembly at each capital, colonized and populated worlds. Only you get all techs and 15 repeatable levels; AI empires get the ship and travel techs.

## Automated runs

Steam must be running. `<empire>` is the folder under `save games/`. Quit any open game first, or add `--kill-existing`.

```bash
S="save games/<empire>/BENCH_HYPER_SWARM"

# one_year, peacetime
scripts/auto_bench.sh --save "$S" --timeout 1200

# one_year, mega-battle
scripts/auto_bench.sh --save "$S" --cmd "run hyper_swarm_clash.txt;observe;one_year" --timeout 1800

# same, with a 10 s profile sample
scripts/auto_bench.sh --save "$S" --cmd "run hyper_swarm_clash.txt;observe;one_year" --timeout 1800 --profile /tmp/hyper_swarm.sample.txt
```

Add `--mode turbo` or `--mode active` for the A/B side. Do 3 runs each and compare medians.

## Live mega-battle FPS

`auto_bench.sh` stops at `Performance run took`, so launch directly:

```bash
scripts/launch_blood_stellaris.sh --probe --auto-cmd "run hyper_swarm_clash.txt" -- "-quick=save games/<empire>/BENCH_HYPER_SWARM.sav"
```

Enable Steam's FPS counter first. After the script has run, unpause at Normal speed and, once weapons fire, note average and lowest FPS over 60 s. Keep the same zoom and angle every run.

## Camera and system view

v4.6.2 has a country effect, and the clash script ends with it:

```
effect move_camera_to = { target = event_target:synth_queen_capital_system instant = yes }
```

Optional keys are `galaxy = yes/no` (default no) and `instant = yes/no`. It is listed in the game's `logs/script_documentation/effects.log`; how it frames the view is untested. Fallback: click one of your fleets in the outliner to jump to the system. Run it before `observe`, since it needs your country as scope.

## If something fails

- Cetana missing: every later line that targets `synth_queen_country_global` does nothing.
- A `run` line is silently skipped: the longest lines are about 1,100 characters; if the console truncates them, the player armada lines are the first to check.
- Lighter variant: delete some player armada lines (84 ships each) or lower `count = 32` for the AI. Delete `event crisis.199` to drop the Prethoryn.
