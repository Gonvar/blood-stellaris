# Cetana vs 5M armada benchmark (Stellaris v4.6.2)

**Status: IDs and effects checked against the local install, not yet run in-game.**

Files (copied to `~/Documents/Paradox Interactive/Stellaris/`):

| File | Does |
|---|---|
| `scripts/cetana_5m_armada.txt` | Late-game galaxy, Cetana (dormant), player armada at your capital |
| `scripts/cetana_clash.txt` | Cetana turns hostile, armada jumps into her capital system |

## Make the save

1. Start a new game without Ironman, with The Machine Age enabled and at least one Fallen Empire. Galaxy size and crisis strength must be the same for every run you compare (crisis strength scales Cetana).
2. Pause, close all windows and **select nothing** (the console uses the selection as scope).
3. Open the console and run `run cetana_5m_armada.txt`. It takes a while.
4. Check your fleet power in the top bar (target about 5M).
5. Save as `BENCH_CETANA`.

Use a throwaway game: Cetana's spawn destroys a colony world (a Fallen Empire capital, relic world or tomb world; a random habitable planet if none exists).

## Big-battle FPS

1. Load `BENCH_CETANA`, stay paused, run `run cetana_clash.txt`.
2. Click one of your fleets in the outliner to jump to Cetana's system.
3. Enable the FPS counter (Steam > Settings > In Game > In-game FPS counter) before launching.
4. Unpause at Normal speed. Once weapons are firing, note average and lowest FPS over 60 s.
5. Keep the same camera zoom and angle between runs, and reload the save each time.

## `one_year`

1. Load `BENCH_CETANA`, stay paused.
2. Run `one_year` in the console.
3. Read `Performance run took N s` in `~/Documents/Paradox Interactive/Stellaris/logs/game.log`.
4. For the battle variant, reload, run `run cetana_clash.txt`, then `one_year`.

Do 3 runs per variant and compare medians. The log is rewritten on each game launch.

## What gets spawned

- **Galaxy:** everything in `fake_endgame.txt` (contacts, expansion, gateways, relays, colonies, pops, AI corvette fleets, AI wars, Prethoryn via `event crisis.199`).
- **You:** all techs plus 15 repeatable levels. Up to 60 fleets, each 2 titan-class (`NAME_Eternal` or `NAME_Alpha`) and 8 battleship-class (`NAME_Avatar` or `NAME_Supremacy`) Fallen Empire ships. Ship upkeep is zeroed. Spawning stops once your fleet power reaches 5M.
- **Cetana:** vanilla `synth_queen_spawn` (1 `NAME_Synth_Queen_Titan`, 6 war fleets, 7 starbases, platforms), plus up to 80 extra war fleets (9 Harriers + 2 Royal Guard each), stopping at 5M fleet power.

Ship counts depend on the fleet power the game computes, which could not be calculated offline. Maximum: 600 player ships and about 950 Cetana war-fleet ships.

## Adjusting

- Different size: change every `fleet_power < 5000000` in `cetana_5m_armada.txt`.
- Lighter run without the Prethoryn: delete the last line (`event crisis.199`).
- Your power far above 5M means the in-script cap did not update between spawns; reduce the number of armada lines.
- Your power below 5M after the run means 60 fleets were not enough; duplicate some armada lines.

## If something fails

Check `logs/error.log` right after `run`. The key step is `effect synth_queen_spawn = yes`; if Cetana is missing, everything after it that targets her does nothing.
