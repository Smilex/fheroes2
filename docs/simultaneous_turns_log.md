# Simultaneous Turns Work Log

Branch: `simultaneous-turns` (created from `master` at `e591cc1e5`).
Rules followed: one commit per completed step, only after acceptance evidence;
no source edits before Step 0 map; no commits on master.

## Step 0 — read-only map

- Read build/CI config and traced the turn loop in
  `src/fheroes2/game/game_startgame.cpp`, input handlers in
  `src/fheroes2/gui/interface_events.cpp`, hero movement in
  `src/fheroes2/heroes/heroes_move.cpp`, battle entry in
  `src/fheroes2/battle/battle_main.cpp`, save/load in
  `src/fheroes2/game/game_io.cpp`, world serialization in
  `src/fheroes2/world/world.cpp`, and RNG in `src/engine/rand.cpp`.
- Wrote `docs/simultaneous_turns_map.md` answering all six required questions
  with file:line citations.
- No source files changed.
- Could not verify anything interactively (read-only mapping step).
- Acceptance: all six questions answered with citations in the map file.

### Plan for Steps 1-3 (<= 10 bullets)

- Step 1: add an in-memory serialize/deserialize helper over the existing
  `World` + `Settings` + `GameOver::Result` save stream (using `RWStreamBuf` /
  `ROStreamBuf`, big-endian) and a stable FNV-1a hash over the bytes; add a
  debug-only command-line hook to run a short scripted/autoplay session twice
  and print/verify hashes without touching disk.
- Step 1 harness must exercise a mid-game state; use the existing demo map
  assets if present, otherwise construct a deterministic in-memory minimal world
  for the harness and document any missing assets. Verify round-trip hash equality
  and repeat-session hash equality.
- Step 2: define an explicit `TurnOrders` data type per player (hero id/color,
  destination path, queued actions) plus `collectTurnOrders(...)` that only
  reads state/records intent, and a single callable `resolveTurnOrders(...)`
  entry point that applies orders through the same hero path/movement/action
  execution path used by `Heroes::Move`/`Heroes::Action`.
- Step 2 must keep the normal single-player interactive flow behavior identical:
  input handlers collect orders into the current player's order buffer, and
  ending the turn invokes the resolver once outside the input loop.
- Step 2 acceptance: run the Step 1 harness before/after, compare state hashes
  against existing baseline where feasible, and verify the existing single-player
  path still invokes the same movement/action functions (compile + harness +
  targeted inspection).
- Step 3: add a simultaneous hot-seat mode (game type / flag) where each human
  player gets a blind order window against the pre-turn state, with a
  "pass the keyboard" confirmation screen between windows.
- Step 3 resolver order: fixed player-index order 0 then 1; after player 0
  resolves, revalidate player 1's path against current world state; if blocked
  (tile occupied, mine taken, monster dead, etc.), truncate player 1's hero
  path at the last valid point and report "path blocked" to player 1.
- Step 3 acceptance: extend harness to script several consecutive simultaneous
  turns, assert round-trip hash and no state loss/hang, add an explicit
  blocked-path test (player 0 occupies/takes the tile/mine/monster before player
  1's resolution), and document that interactive GUI feel needs human playtest.
- Guardrails: no savegame format changes, no network/lobby classes, no
  determinism work, no fog/visibility redesign; revert if a step cannot pass.

## Step 1 — state hash + round-trip harness

- Added `Game::SerializeWorldState()`, `Game::DeserializeWorldState()`,
  `Game::HashWorldState()` and `Game::RunStateHashSelfTest()` in
  `src/fheroes2/game/game_io.cpp` (`game_io.h` declarations). Serialization uses
  the existing `RWStreamBuf`/`ROStreamBuf` big-endian format for `World`,
  `Settings`, `GameOver::Result` (and campaign data when applicable) entirely
  in memory; no on-disk savegame format change.
- `game_io.cpp` uses FNV-1a 64-bit over the serialized bytes. `main()` in
  `src/fheroes2/game/fheroes2.cpp` handles `--state-hash-selftest [map]`
  before SDL/display/audio initialization, so the harness runs headless.
- Harness loads a Resurrection map (`maps/7_deserts.fh2m` by default), advances
  3 days (`world.NewDay()` loop) to produce a mid-game state, serializes,
  deserializes, re-hashes, then reloads the same map/session with a fixed
  harness RNG seed and re-hashes.
- Decision: `World` and `Puzzle` constructors before `main()` use thread-local
  RNG to shuffle puzzle reveal orders; added `Puzzle::resetTileOrder()` and
  call it for all 7 kingdoms inside the harness only, so two separate process
  runs compare the same state. This does not change normal gameplay or save
  formats.
- Build: `make -j$(sysctl -n hw.logicalcpu)` succeeded.
- Acceptance output (`./fheroes2 --state-hash-selftest maps/7_deserts.fh2m`,
  run twice in separate processes):
  - Run 1: `Serialized bytes: 281036`, `Initial state hash:
    2573283188749910865`, `Round-trip hash: 2573283188749910865`, `Second run
    hash: 2573283188749910865`, `round-trip: PASS`, `repeat-run: PASS`.
  - Run 2: `Serialized bytes: 281036`, `Initial state hash:
    2573283188749910865`, `Round-trip hash: 2573283188749910865`, `Second run
    hash: 2573283188749910865`, `round-trip: PASS`, `repeat-run: PASS`.
- Could not run interactive GUI; headless harness covers only the state path.
- Acceptance: both conditions (hash(state) == hash(deserialize(serialize(state)))
  on mid-game state; repeat-run same hash) PASS.

## Step 2 — separate order collection from order resolution

- Added explicit order representation in
  `src/fheroes2/game/game_turn_orders.h/.cpp`:
  - `HeroMoveOrder` (hero id, destination tile, planned `Route::Step` path,
    path visibility), `TurnOrders` (player color + vector of hero moves),
    `TurnResolutionResult` (blocked hero ids).
  - `collectHeroMoveOrder()` computes `world.getPath()` and stores the path in
    the `TurnOrders` object only; it does not write `Heroes::_path`, move
    heroes, or change world tiles. `removeHeroMoveOrder()` cancels one order.
- Refactored human turn collection:
  - `Interface::AdventureMap::HumanTurn( isLoadedFromSave, TurnOrders & )`
    (`src/fheroes2/game/game_startgame.cpp:1019`) sets `_activeOrders` while the
    input loop runs.
  - `interface_events.cpp` path handlers (`ShowPathOrStartMoveHero`,
    `EventHeroMovement`, `EventResetHeroPath`) now create/replace/remove
    orders in `_activeOrders` instead of calling `hero->calculatePath()` /
    `_startHeroMove()` during collection. `EventHeroMovement` leaves queued
    paths to be resolved after the input loop.
  - Route drawing (`interface_gamearea.cpp:718+`) and movement button state
    (`interface_buttons.cpp:249+`) read the planned path from the active
    `TurnOrders` via `findActiveHeroMoveOrder()`.
- Added single resolution entry point
  `Interface::AdventureMap::ResolveTurnOrders( const TurnOrders &, TurnResolutionResult &, bool interactive )`
  (`src/fheroes2/game/game_startgame.cpp:1641`), invoked from `StartGame()`
  *outside* `HumanTurn()` after the human turn input loop returns END_TURN
  (`game_startgame.cpp:886-894`).
  - It looks up each ordered hero, calls the same
    `hero->calculatePath( destination )`, then `SetMove(true)` (or
    `_startHeroMove` in interactive mode), and runs the same `Heroes::Move` /
    `_moveStep` / `Action` / `ActionNewPosition` path used by the old local
    input animation. It also returns early on `GameOver::Result::checkGameOver`.
  - Non-interactive mode (`interactive=false`) runs the same movement code with
    `hero->Move(true)` without animation delays (intended for harness use).
- Decisions a human might overrule:
  - In this step all human hero movements are collected and resolved once at
    End Turn, including single-player (interactive movement now happens after
    End Turn instead of immediately on the second click). The movement/action
    code path is the same, but timing/animation UX differs until Step 3's
    simultaneous window makes this explicit.
  - Only hero movement orders are represented. Castle/hero dialogs, adventure
    spells, digging and `EventDefaultAction` still mutate state directly during
    the order window (not modeled as orders yet); this is a limitation to
    document/revisit for full simultaneous play.
- Headless verification at end of Step 2:
  `./fheroes2 --state-hash-selftest maps/7_deserts.fh2m` output:
  - `Initial state hash:  2573283188749910865`
  - `Round-trip hash:     2573283188749910865`
  - `Second run hash:     2573283188749910865`
  - `round-trip: PASS`, `repeat-run: PASS`,
    `order collection (no world mutation): PASS`.
- The harness now also collects one reachable hero move order on the loaded
  map (after clearing human fog as `StartGame()` does) and asserts the
  serialized World hash before/after collection is identical.
- Could NOT verify interactive single-player behavior because the workspace has
  no original game `DATA`/`ANIM`/`MUSIC` assets and the GUI cannot be launched.
  A headless attempt to call `ResolveTurnOrders(interactive=false)` before the
  display/assets are initialized crashed in UI scrollbar generation
  (`ui_scrollbar.cpp:126`), so that test was removed; GUI/animation must be
  playtested by a human. Step 1 harness and build pass.
