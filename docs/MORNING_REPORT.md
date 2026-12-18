# Morning Report: Simultaneous Turns

Branch: `simultaneous-turns` (4 commits: Steps 0-3; Step 4 skipped).

## 1. What is committed (one line per step + acceptance evidence)

- **step 0: turn loop map** (`8227c402f`) — `docs/simultaneous_turns_map.md`
  answers all six mapping questions with file:line citations (turn loop,
  input/mutation, AI ordering, battle lifecycle, save/load state reachability,
  RNG/outside state). No source files changed.
- **step 1: state hash harness** (`47202aaba`) — `Game::SerializeWorldState`,
  `DeserializeWorldState`, `HashWorldState`, `RunStateHashSelfTest` in-memory
  big-endian state buffer + FNV-1a hash; CLI `--state-hash-selftest`.
  Evidence: `Initial state hash: 2573283188749910865`, `Round-trip hash:
  2573283188749910865`, `Second run hash: 2573283188749910865`, `round-trip:
  PASS`, `repeat-run: PASS` (two separate processes also produced the same
  hash).
- **step 2: orders separated from resolution** (`a84fc6117`) — added
  `game_turn_orders.h/.cpp` (`HeroMoveOrder`, `TurnOrders`,
  `TurnResolutionResult`, `collectHeroMoveOrder`), external route preview,
  `Game::ResolveTurnOrders` using the same hero path/movement/action path;
  collection writes only to `TurnOrders`. Evidence: Step 1 harness passes and
  `order collection (no world mutation): PASS`.
- **step 3: simultaneous blind turn** (`fa5303c61`) — added
  `TYPE_SIMULTANEOUS` (2-human hot-seat entry), two blind order windows with a
  pass-keyboard dialog, fixed player-0-then-player-1 resolution, blocked-path
  truncation + "Path blocked" reporting, headless CLI
  `--simultaneous-turns-selftest`. Evidence:
  `blocked-path (occupied tile): PASS (start=450, stopped=449, contested=448,
  reported=1)`; `scripted simultaneous turn 1: PASS (day=1, bytes=281601)`;
  `scripted simultaneous turn 2: PASS (day=2, bytes=281601)`;
  `scripted simultaneous turn 3: PASS (day=3, bytes=281036)`.

## 2. What is NOT done / failed / blockers

- **Step 4 (move playback) was intentionally skipped.** Steps 0-3 are green,
  but playback animation cannot be verified without a human watching the GUI,
  and the prompt allows an empty Step 4.
- **Interactive GUI flow was not run.** The workspace lacks the original game
  assets (`DATA`, `ANIM`, `MUSIC`); only `MAPS` and `maps/*.fh2m` are present,
  so the SDL game cannot be launched here. All automated verification is
  headless. Human playtest is required for pass-keyboard dialog, fog/blindness,
  resolution animation, and overall feel.
- **Only hero movement orders are modeled.** Castle/hero dialogs, adventure
  spells, digging, `EventDefaultAction`, and sleeping toggles still mutate the
  World immediately if used during an order window; they are not deferred
  orders. This can break strict "same pre-turn state" for those actions.
- **Not separately tested:** mine-taken/monster-dead blocked-path paths (they
  use the same destination type/owner comparison as the tested occupied-tile
  path, but the headless test only exercises occupied-tile blocking);
  save/load mid-simultaneous-turn (save format was not changed, but loaded
  turn state `skipTurns` was not exercised); 3+ human hot-seat remains
  sequential.

## 3. Decisions made alone that a human might overrule

- Simultaneous mode is enabled automatically for the existing **2-human
  hot-seat menu entry** (`Game::TYPE_HOTSEAT | TYPE_SIMULTANEOUS`); there is no
  new menu, lobby, or setting.
- In simultaneous mode, human hero moves are deferred until both players end
  their order window and resolve in player 0 then player 1 order. In normal
  sequential single-player / 3+ player hot-seat, confirming a hero's path
  resolves that hero immediately (outside the input loop through
  `Game::ResolveTurnOrders`) and re-enters the map input loop, preserving the
  original immediate-movement feel. An initial implementation deferred all
  modes; that was fixed after play feedback.
- At the start of a simultaneous day, `ActionBeforeTurn()` and
  `ActionNewDayResourceUpdate( nullptr )` run for all human players **before**
  either order window so both windows share the same pre-turn state; as a
  result human event resource dialogs and the new-week dialog are suppressed in
  simultaneous collection windows.
- Blocked path behavior stops at the last valid prefix of the planned path,
  reports the hero in `TurnResolutionResult::blockedHeroIds`, and shows
  `"Path blocked"` to the owning player in interactive mode. No rerouting or
  bouncing.
- For the headless harness only: puzzle reveal order is reset to default,
  the process RNG seed is fixed, and the scripted test relocates two heroes to
  an open 5-tile run as a fixture. None of these change normal gameplay except
  `Puzzle::resetTileOrder()` existing as a helper.

## 4. What a human must manually verify

1. Install original assets (`DATA`, `ANIM`, `MAPS`, `MUSIC`) or run
   `script/demo/download_demo_version.sh` in a build with the demo map.
2. Start the game, press `N` (New Game), then `H` (Hot seat game), then `2`
   (two human players), choose a 2+ player map, confirm and start.
3. Confirm the **pass-the-keyboard dialog** appears before player 1's window
   (and player 2's window), and player 2 cannot see player 1's planned path
   or any movement before both players end their turns.
4. For each human: click a hero, click a destination tile (path preview should
   appear from the new order storage), optionally click another destination to
   change it, then press `E` (End Turn).
5. After both press End Turn, confirm hero moves animate in player 0 then
   player 1 order, actions/battles still work, and only then does the AI turn
   run.
6. Blocked-path playtest: have player 0 order a hero onto a tile that is on
   player 1's ordered path/destination; after resolution, player 1's hero
   should stop at the last valid tile and player 1 should see a **"Path
   blocked"**/dialog message.
7. Single-player regression: New Game (`N` -> `S` standard), order a hero,
   press `E`, confirm the hero moves/animation/battle resolves as before
   (remembering movement now resolves on End Turn).
8. Check that non-deferred actions (castle dialog, spell cast, dig) during an
   order window are acknowledged as a known limitation until modeled.

## 5. How to run build and harness

Build (macOS; use `make -j"$(nproc)"` on Linux):

```shell
make -j"$(sysctl -n hw.logicalcpu)"
```

Run both harnesses (Step 1 state hash + Step 3 simultaneous/blocked-path):

```shell
./fheroes2 --state-hash-selftest maps/7_deserts.fh2m && ./fheroes2 --simultaneous-turns-selftest maps/7_deserts.fh2m
```
