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

## Step 3 — simultaneous blind order window (one process)

- Added `Game::TYPE_SIMULTANEOUS = 0x40` in `src/fheroes2/game/game.h:50`.
  `Game::NewHotSeat( 0 )` (the 2-human hot-seat menu entry) now sets
  `TYPE_HOTSEAT | TYPE_SIMULTANEOUS` (`src/fheroes2/game/game_newgame.cpp:176`);
  3-6 player hot-seat still uses sequential `TYPE_HOTSEAT`.
  `isSimultaneousTurnMode( conf )` (`game_turn_orders.cpp:...`) requires both
  bits.
- Rewrote the human phase in `Interface::AdventureMap::StartGame()`
  (`src/fheroes2/game/game_startgame.cpp`):
  - Before either window, applies `kingdom.ActionBeforeTurn()` and
    `kingdom.ActionNewDayResourceUpdate( nullptr )` for all human players so
    both order windows see the same pre-turn World state (no orders resolved
    yet). Also autosaves once at day start if configured.
  - Collects a `TurnOrders` window for each human player in sorted-player order
    (`SortPlayers`: human players first, ascending player color = player 0 then
    player 1). Before each window: resets audio, sets `conf.CurrentColor`,
    recenters/hides panels, covers map with fog via
    `Maps::updateFogDirectionsInArea(..., 0)`, shows the existing
    `Game::DialogPlayers( color, "", "%{color} player's turn." )` pass-keyboard
    dialog, and calls `HumanTurn( ..., isOrderCollectionOnly=true )` so no
    World state is mutated by collection.
  - After both windows return `END_TURN`, resolves each `TurnOrders` in fixed
    order player 0 then player 1 via `Game::ResolveTurnOrders(...)`
    (interactive animation), checking `GameOver::Result::checkGameOver()`
    between them. Human players are skipped in the following main player loop
    while AI players continue in the existing order/branch.
- Added `prepareHeroMovePath()` in `game_turn_orders.cpp` (declared in
  `game_turn_orders.h`) and changed `Game::ResolveTurnOrders()` to a single
  free entry point (`game.h`, `game_startgame.cpp`):
  - Validates each planned `Route::Step` against current World state. A step is
    blocked if the tile is no longer passable, occupied by another hero, or the
    destination object type/ownership changed since collection (covers tile
    occupied, mine taken/captured, monster killed).
  - On a blocked path, keeps the valid prefix, stops the hero at the last valid
    point, records the hero id in `TurnResolutionResult::blockedHeroIds`, and in
    interactive mode shows `Game::DialogPlayers( heroColor, "Path blocked",
    "%{color} player, the hero's path was blocked." )`. No bouncing/rerouting.
  - Interactive mode delegates to `Interface::AdventureMap::ResolveTurnOrders`
    (same `_startHeroMove` / `Heroes::Move` / `Action` animation path). Headless
    mode executes the same `Heroes::SetMove/Move/Action` loop without display or
    input, with a safety step bound (`world.getSize() * 2 + 100`).
- Added headless guard `Game::isHeadlessMode()` / `Game::setHeadlessMode()`
  (`game.h/.cpp`, enabled for the CLI harness modes in `fheroes2.cpp`) and
  guarded UI-only effects in `Heroes::ScoutRadar()` and `Heroes::Action()`
  (`heroes_action.cpp`) plus `Game::DialogPlayers()` so scripted tests can run
  without SDL/assets.
- Added `--simultaneous-turns-selftest` in `fheroes2.cpp`, implemented by
  `Game::RunSimultaneousTurnsSelfTest()` in `game_io.cpp`. It loads
  `maps/7_deserts.fh2m`, promotes the first two map players to human, relocates
  the two chosen heroes to a 5-tile open land run (test fixture only), and:
  - **Blocked-path test:** both players target the same free tile; player 0
    resolves first and occupies it, player 1 must stop at the last valid point
    and report blocked.
  - **Scripted multi-turn test:** runs 3 consecutive turns, both players collect
    and resolve move orders each turn (alternating adjacent open tiles), checks
    heroes moved to destinations, no unexpected blocked paths, and after every
    turn verifies full-state serialize -> deserialize -> hash round-trip.
- Acceptance output:
  - `./fheroes2 --state-hash-selftest maps/7_deserts.fh2m`:
    `round-trip: PASS`, `repeat-run: PASS`,
    `order collection (no world mutation): PASS` (initial/round-trip/second-run
    hash `2573283188749910865`, 281036 bytes).
  - `./fheroes2 --simultaneous-turns-selftest maps/7_deserts.fh2m`:
    `blocked-path (occupied tile): PASS (start=450, stopped=449,
    contested=448, reported=1)`;
    `scripted simultaneous turn 1: PASS (day=1, bytes=281601)`;
    `scripted simultaneous turn 2: PASS (day=2, bytes=281601)`;
    `scripted simultaneous turn 3: PASS (day=3, bytes=281036)`.
- Decisions a human might want to overrule:
  - Simultaneous mode is automatically enabled for the 2-human hot-seat menu
    entry; there is no separate menu/setting/lobby.
  - Hero movement is the only order type collected. Other actions (castle/hero
    dialogs, adventure spells, digging, `EventDefaultAction`, sleeping toggle)
    still mutate World immediately if used during an order window, which can
    break strict blindness for those actions. This is a known limitation.
  - At start of simultaneous day, per-player income/events are applied to both
    players before the first window (`ActionNewDayResourceUpdate(nullptr)`), so
    event resource dialogs are not shown for humans in this mode; new-week
    dialog is also skipped for collection windows.
  - Blocked-path destination-object check is tested via occupied-tile case;
    mine-taken/monster-dead use the same destination type/ownership comparison
    but were not separately exercised by the headless test.
- Could NOT verify interactive GUI flow/animation/pass-keyboard feel because
  original `DATA`/`ANIM`/`MUSIC` assets are absent in this workspace. Headless
  tests cover order collection, blocked-path resolution, multi-turn scripted
  resolution, and state round-trip; a human must playtest the actual 2-player
  hot-seat UI.

## Step 4 — move playback

- Skipped. Steps 0-3 are committed green and the headless resolver tests pass,
  but interactive playback animation can only be judged with the GUI/assets
  which are not present in this workspace; per the prompt, leaving a clean
  Step 3 is preferable to an unverified flaky playback implementation.

## Post-Step 3 fix — immediate movement in sequential play

- Report: during normal play the player could not start hero movement
  immediately because Step 2 deferred all human move orders until End Turn.
  Also `collectHeroMoveOrder()` rejected sleeping heroes via
  `MayStillMove( true, false )`, unlike the original input path which ignored
  sleeper mode when starting movement.
- Fix:
  - `HumanTurn()` tracks `_ordersAreDeferred` (only true for simultaneous
    order windows) and `_resolveOrdersRequested`. In sequential mode, confirming
    an already-previewed path (second click on the same tile, `M`/move button,
    or repeated arrow-key target) requests immediate resolution and breaks out
    of the input loop.
  - `StartGame()` handles that request outside `HumanTurn()`: it extracts the
    focused hero's order, calls `Game::ResolveTurnOrders( ..., true )` to animate
    it, then re-enters `HumanTurn( true, ... )` (preserving focus and skipping
    day-start setup again) for the rest of the same turn. Other queued hero
    orders remain collected until confirmed or End Turn.
  - `collectHeroMoveOrder()` now uses `MayStillMove( true, true )` so a sleeping
    hero can be ordered to move (movement wakes it via `SetMove(true)`, matching
    the original `MayStillMove( false, true )` behavior).
- Verification: rebuilt successfully; both headless harnesses still pass with
  the same outputs (`round-trip/repeat-run/order collection: PASS`;
  `blocked-path: PASS`; 3 scripted simultaneous turns `PASS`). Interactive
  immediate movement and sleeping-hero movement still need human GUI playtest.

## Order model phase 1 — unified hero action orders

- Replaced the move-only order vector with a unified ordered stream:
  `OrderType` (`MoveHero`, `DefaultHeroAction`, `DigArtifact`, `CastSpell`,
  `ToggleSleep`) + `PlayerOrder` in `game_turn_orders.h/.cpp`. A player's
  orders now preserve submission order and are dispatched sequentially by
  `Game::ResolveTurnOrders()`.
- Converted remaining direct hero adventure-map input mutations to order
  collection:
  - Default hero action / revisit object (`OrderType::DefaultHeroAction`) via
    `EventDefaultAction`.
  - Dig for Ultimate Artifact (`OrderType::DigArtifact`) via
    `EventDigArtifact`; read-only validation was split into
    `Heroes::CanDigArtifact()` and execution into `Heroes::ActionDigArtifact()`
    (headless-safe).
  - Adventure spell casting (`OrderType::CastSpell`) via `EventCastSpell`;
    Dimension Door and Town Portal target selection now happens during
    collection and target tile is stored in the order. `Heroes::ActionSpellCast`
    accepts an optional pre-selected target index.
  - Hero sleep toggle (`OrderType::ToggleSleep`) via
    `EventSwitchHeroSleeping`.
  - Sequential single-player/turn confirmation still resolves the focused
    hero's pending orders immediately outside the input loop; simultaneous mode
    defers them.
- Headless verification:
  - `./fheroes2 --state-hash-selftest maps/7_deserts.fh2m`:
    `round-trip: PASS`, `repeat-run: PASS`,
    `order collection (no world mutation): PASS`,
    `hero action order (collect + resolve): PASS`.
  - `./fheroes2 --simultaneous-turns-selftest maps/7_deserts.fh2m`:
    `blocked-path (occupied tile): PASS`; scripted simultaneous turns 1-3
    `PASS`.
- Still NOT orders (next work): castle/hero dialog mutations (building,
  recruitment, spell book/mage guild, marketplace/well/tavern, army/artifact
  transfers, dismiss/patrol), event/choice dialogs during resolution, and
  interactive battles. Those still mutate World immediately during an order
  window and must be converted before true network multiplayer.

## Order model phase 2 — castle/hero management orders + deferred sandbox

- Added simultaneous-window sandboxing:
  - `StartGame()` snapshots the post-day-start state with
    `Game::SerializeWorldState()` before the two human order windows.
  - Before player 1's window and before resolution, the snapshot is restored
    with `Game::DeserializeWorldState()`, discarding temporary preview
    mutations made by dialogs during the previous window. Both players
    therefore collect against the same pre-turn World state, and resolution
    replays recorded orders from that pristine state.
  - `setActiveOrderCollection()`/`activeOrderCollection()` in
    `game_turn_orders` provide the recording context while a deferred window
    is active. Sequential immediate play leaves it null (dialogs still apply
    immediately there).
- Added management order types in `game_turn_orders.h/.cpp`:
  `BuildCastle`, `RecruitCastleMonster`, `RecruitCastleHero`,
  `BuyCastleBoat`, `BuySpellBook`, `MarketplaceTrade`, `DismissHero`,
  `SetHeroArmy`, `SetHeroArtifacts`, `SetCastleArmy`.
  - Recording hooks added in `Castle::BuyBuilding`, `Castle::RecruitMonster`,
    `Castle::RecruitHero`, `Castle::BuyBoat`, `Heroes::BuySpellBook`,
    `Heroes::Dismiss`, `Dialog::Marketplace` trade, castle/hero army bars
    (`castle_dialog.cpp`, `heroes_dialog.cpp`, `castle_town.cpp`,
    `kingdom_overview.cpp`), and hero artifact bars.
  - Army/artifact edits are stored as serialized `Army` / `BagArtifacts`
    payloads in `PlayerOrder::payload`; `BuySpellBook` accepts an optional
    confirmation flag so replay is quiet.
  - `applyManagementOrder()` in `game_startgame.cpp` dispatches these through
    the same mutation methods (`BuyBuilding`, `RecruitMonster`, `RecruitHero`,
    `BuyBoat`, `BuySpellBook`, `Dismiss`, funds deltas, deserialize state).
- Headless verification:
  - `./fheroes2 --state-hash-selftest maps/7_deserts.fh2m`:
    `round-trip`, `repeat-run`, `order collection`, and
    `hero action order` all `PASS`.
  - `./fheroes2 --simultaneous-turns-selftest maps/7_deserts.fh2m`:
    blocked-path `PASS`; scripted turns 1-3 `PASS`;
    `marketplace trade order (record + restore + replay): PASS`;
    `castle army state order (serialize + restore + replay): PASS`;
    `hero army state order (serialize + restore + replay): PASS`.
- Still NOT orders (next work): resolution-time choice dialogs (chests,
  monster joining, level-up skills, meetings, object actions), interactive
  battles, and sequential-mode dialog orders (sequential currently applies
  dialog changes immediately without recording).

## Order model phase 3 — order serialization

- Added versioned wire representation for `TurnOrders`/`PlayerOrder` in
  `game_turn_orders.h/.cpp`: stream operators plus
  `serializeTurnOrders()` / `deserializeTurnOrders()` using the existing
  big-endian `RWStreamBuf`/`ROStreamBuf` serialization (all fields, route
  steps, destination snapshots, army/artifact payloads). Format version is
  `turnOrdersFormatVersion = 1`; independent of the savegame format.
- Headless verification:
  - `turn order serialization: PASS` in `--state-hash-selftest` (round-trip
    re-encoding equality including move/action/payload orders).
  - All earlier harness checks still pass.
- Still NOT orders / next work: resolution-time choice dialogs (chests,
  monster joining, level-up skills, meetings, object actions), interactive
  battles, and sequential-mode dialog actions remaining direct local mutations.

## Order model phase 4 — resolution decision orders

- Added explicit resolution-time `DecisionOrder` representation and
  `ResolutionDecisionScope` in `game_turn_orders.h/.cpp`:
  - `TurnResolutionResult` now records `decisions`.
  - `tryResolveDialogButtons()` consumes supplied decision orders in headless /
    automated runs (or suppresses UI for informational dialogs) and
    `recordDialogButtonDecision()` records interactive choices.
  - `consumeResolutionDecision()` / `recordResolutionDecision()` support
    count/skill/monster-recruit decisions.
- Wrapped standard dialogs (`fheroes2::showMessage` in `ui_dialog.cpp`) and
  custom choice dialogs through the decision-order layer:
  `Dialog::SelectCount`, `Dialog::ArmyJoinWithCost`,
  `Dialog::RecruitMonster`, `Dialog::LevelUpSelectSkill`,
  `Dialog::SelectSkillFromArena`, and `Dialog::SelectGoldOrExp` (treasure
  chests). `Dialog::ArmyJoinFree` already goes through
  `showStandardTextMessage`.
  - Headless runs without a provided decision queue return safe default
    responses instead of blocking/crashing; callers can pass
    `providedDecisions` to `Game::ResolveTurnOrders` for scripted choices.
- Launch check: confirmed original assets are present under
  `~/.fheroes2` and `~/Library/Application Support/fheroes2`; `./fheroes2`
  launches and stays running (no missing-assets dialog). Visual/input
  automation is not available in this terminal session.
- Headless verification:
  - `resolution decision order: PASS` (button choice + `SelectCount` consumed
    from provided decisions and recorded into `TurnResolutionResult`).
  - All prior harness checks still pass.
- Still TODO: remaining resolution decisions (`Heroes::MeetingDialog`, artifact
  selection in movement actions, battle UI), sequential-mode dialog actions,
  and full battle command ordering.

## Order model phase 4 follow-up — marketplace/meeting decisions

- `DecisionOrder` now supports `MarketplaceTrade`; `Dialog::Marketplace` in
  automated/headless resolution consumes a provided trade sequence and returns
  without UI, while interactive resolution records each trade decision.
- `Heroes::MeetingDialog` returns immediately in automated/headless resolution
  (no trade UI); interactive meeting trades are still direct UI mutations.
- Headless verification: `resolution marketplace decision: PASS` plus all
  previous checks passing.
- GUI launch automation finding: screen capture works after permission grant
  (`screencapture` can capture the fheroes2 window), but synthetic keyboard/
  mouse injection does not: `CGPreflightPostEventAccess() == false` and
  `AXIsProcessTrusted() == false`. Launching via `open -n ./fheroes2` puts the
  game in front, and it reaches the main menu after intro videos, but OS input
  events are still ignored without Accessibility permission.

## Automated order tests (no GUI automation)

- Added unified test entry point `./fheroes2 --order-tests [map]` which runs
  both headless self-test suites (default `maps/7_deserts.fh2m`).
- Expanded `--state-hash-selftest` coverage:
  - Serialization round-trip now exercises all 15 `OrderType` values, fields,
    route steps, destination snapshots, and payloads.
  - Resolution decision tests cover standard button dialogs, `SelectCount`,
    `SelectGoldOrExp`, `ArmyJoinWithCost`, `RecruitMonster`,
    `SelectSkillFromArena`, `LevelUpSelectSkill`, and `Marketplace` decision
    sequences.
- Expanded `--simultaneous-turns-selftest` coverage:
  - Blocked path due destination object/owner change (mine/monster state rule)
    in addition to occupied-tile blocking.
  - Hero artifact state orders (serialize + restore + replay).
  - Hero dismiss orders (record + restore + replay, with fixed harness RNG for
    the randomized default dismissal army).
  - Hero dig artifact order executed headlessly.
  - Existing scripted 3-turn simultaneous run, marketplace trade, castle army,
    hero army, and blocked-path checks remain.
- Full run: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> all checks PASS,
  exit 0.

## Test harness refactor — named isolated tests and filtering

- Moved headless tests out of `game_io.cpp` into
  `src/fheroes2/game/game_tests.cpp` with a small self-contained test runner:
  - Each test runs from a fresh map fixture (`loadMapFixture()` resets RNG,
    players, world, game-over state, puzzle orders, fog, and advances day 1).
  - Per-test `[ RUN ]` / `[ OK ]` / `[ FAILED ]` reporting with timing and a
    final passed/failed/filtered summary; a failure no longer aborts the rest.
  - `--order-tests [map] [--test-filter <substring>]` (also
    `--test-filter=<substring>`); no matching tests returns failure.
  - Legacy `--state-hash-selftest` delegates with filter `state.`;
    `--simultaneous-turns-selftest` delegates with filter `simultaneous.`.
- Split the previous monoliths into 21 named tests:
  `state.serialization_roundtrip`, `state.repeat_run`,
  `state.order_collection_no_mutation`, `state.hero_sleep_order`,
  `state.order_serialization`, `state.decision.*` (7 dialog/decision tests),
  `simultaneous.blocked_occupied_tile`,
  `simultaneous.blocked_destination_changed`, `simultaneous.scripted_turns`,
  and five management/action replay tests.
- Tightened tests: order serialization now checks decoded field values; blocked
  occupied-tile checks the exact last valid tile; blocked destination test
  checks exact prefix stop.
- Verified:
  - `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 21 passed, 0 failed.
  - `--test-filter blocked` -> 2 passed, 19 filtered out.
  - Unknown filter -> 0 passed, exit 1.

## Simultaneous turn session extraction + tests

- Extracted the simultaneous window lifecycle from
  `Interface::AdventureMap::StartGame()` into
  `RunSimultaneousTurnSession()` (`game_turn_orders.h/.cpp`):
  - snapshots pre-turn state,
  - runs each human collection window with `collectOrders` callback,
  - restores the pre-turn snapshot before the next window and before resolution,
  - resolves windows in collection/player order, checks game over after each,
  - reports collected colors and per-window resolution results.
  - `StartGame()` now supplies UI callbacks (window prep, color/music/dialog,
    restore/reset UI) and uses the same session function.
- Added two session tests:
  - `simultaneous.session_restores_windows`: verifies player 0's unrecorded
    temporary mutation is discarded before player 1's window, player 1's
    unrecorded mutation is discarded before resolution, and recorded sleep
    order survives restore/replay.
  - `simultaneous.session_blocked_order`: drives both move orders through the
    session callbacks and verifies fixed resolution order and blocked stop.
- Verified `./fheroes2 --order-tests maps/7_deserts.fh2m`: 23 passed, 0 failed.

## Order test hardening (critique items 4-8)

- Item 4: added malformed/truncated/wrong-version/trailing-byte order
  serialization tests (`state.serialization_invalid_inputs`) and strengthened
  field-by-field round-trip assertions, including route steps, destination
  snapshot and payload bytes. `deserializeTurnOrders()` now rejects trailing
  bytes after a valid payload.
- Item 5: added record -> snapshot restore -> resolution replay tests for
  `BuildCastle`, `RecruitCastleMonster`, `RecruitCastleHero`,
  `BuyCastleBoat`, `BuySpellBook`, `CastSpell`, `DefaultHeroAction`,
  `MarketplaceTrade`, `SetCastleArmy`, `SetHeroArmy`, `SetHeroArtifacts`,
  `DismissHero`, `DigArtifact`, `MoveHero` and `ToggleSleep`. Fixtures use
  `Castle::loadFromResurrectionMap()` to build valid castle states where the map
  itself bans construction, and create a coastal tile below a castle for the
  shipyard/boat path.
- Item 6: extracted non-UI mutation helpers used by the actual dialogs
  (`executeMarketplaceTrade`, `swapCastleAndHeroArmies`,
  `setHeroArmySpreadFormation`, `setCastleArmySpreadFormation`,
  `recordCastleArmyBarChange`) and tested those helpers instead of only calling
  recording functions directly. Tests assert the recorded order types and
  replay the resulting state.
- Item 7: expanded failure-path and sequencing coverage: invalid destinations,
  wrong player, dismissed hero, unaffordable management orders, missing
  entities, multi-order/step sequencing, move-order replacement, multi-hero
  resolution, real mine-capture and monster-removal destination changes, and
  repeated replay determinism (`state.orders.replay_determinism`).
- Item 8: added decision negative guards for wrong decision types, invalid
  button values, exhausted queues, strict FIFO/out-of-order decisions, and the
  interactive recording helpers (including calls outside a resolution scope).
  Decision consumers now advance only when the queued decision actually matches.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 41 passed,
  0 failed, 0 filtered out. Legacy filtered runs (`state.` and `simultaneous.`)
  also pass.

## Resolution meeting decisions

- Extended resolution-time decisions with `DecisionType::MeetingAction` and
  `MeetingAction` variants for hero meeting operations:
  `MoveArmyToFirst`, `MoveArmyToSecond`, `SwapArmies`,
  `MoveArtifactsToFirst`, `MoveArtifactsToSecond`, and `SwapArtifacts`.
- Extracted meeting army/artifact mutation helpers so the real
  `Heroes::MeetingDialog` UI buttons and automated resolution execute the same
  code path. Interactive meeting operations now record a `MeetingAction`
  decision into `TurnResolutionResult::decisions`; automated/headless runs
  consume consecutive provided `MeetingAction` decisions until the next
  decision type and return immediately, matching the marketplace decision
  model.
- Artifact transfers preserve Magic Books; artifact swaps avoid moving Magic
  Books between heroes.
- Added headless tests:
  - `state.decision.meeting_actions` exercises all six meeting actions through
    an actual `DefaultHeroAction` meeting flow, checks exact resulting armies
    and artifact bags, and replays each from a state snapshot.
  - `state.decision.meeting_sequence` verifies multiple meeting actions in one
    decision queue, stopping before a trailing non-meeting decision, with
    deterministic replay.
  - `state.decision.meeting_negative_paths` checks wrong decision type, invalid
    action value, self-action, sequence boundaries, and the interactive
    recording helper.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 44 passed,
  0 failed, 0 filtered out.

## Meeting per-slot bar decisions

- Added `MeetingAction::SyncArmies` and `MeetingAction::SyncArtifacts` with
  serialized two-hero payloads to capture individual per-slot army/artifact bar
  operations (drag/swap/merge, set assembly) as explicit decisions.
- `Heroes::MeetingDialog()` now snapshots army/artifact state before and after
  bar event processing. When a bar mutation changes state, it records a
  `SyncArmies` or `SyncArtifacts` decision into the resolution decision log;
  automated/headless resolution applies these payloads before/alongside the
  existing high-level meeting actions.
- Payload validation rejects empty, truncated, trailing-byte, wrong-size and
  malformed state payloads without mutating either hero.
- Added `state.decision.meeting_slot_sync`: simulates an individual troop-slot
  swap and an individual artifact-slot swap, verifies decision payloads and
  exact resulting hero state through a real meeting resolution, replays from a
  snapshot, and checks the interactive recording path.
- Extended meeting negative tests with invalid/truncated/trailing sync payloads.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 45 passed,
  0 failed, 0 filtered out.

## Battle trace/replay foundation for spectators

- Added deterministic battle command tracing (`Battle::Trace` /
  `Battle::TraceEntry`) with a versioned starting battle seed, each applied
  `Battle::Command`, turn number, active unit UID, last-active army color, and
  PCG32 state/stream snapshot before command application. This is groundwork
  for replaying a battle for other players in real time.
- Exposed read/write access to the PCG32 internal state so a replay can
  reproduce damage/luck/other random outcomes exactly.
- Extended `Battle::Loader(..., Trace * trace)` to record commands and added
  `Battle::Replay(...)` plus `Arena::replayTrace()` to execute a recorded trace
  on a fresh battle arena. Replay handles turn boundaries, active-unit context,
  and morale prerequisites for recorded morale commands.
- Added `state.battle.trace_replay`: runs an AI-vs-AI battle with tracing,
  replays the trace on fresh armies, and verifies identical battle result,
  experience/necromancy results, and surviving army compositions.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 46 passed,
  0 failed, 0 filtered out.

## Battle replay snapshot serialization

- Added versioned `Battle::Trace` serialization (version 1) including the
  battle seed, setup snapshot, and all recorded commands with turn/unit
  context and PCG32 state/stream snapshots. Invalid versions, malformed command
  payloads, truncation and trailing bytes are rejected.
- Added `Battle::Setup` snapshot capture: tile index, commander kinds,
  serialized attacking/defending armies, hero commander snapshots and castle
  snapshot when present.
- Added self-contained `Battle::Replay( const Trace &, bool showInterface )`
  which reconstructs commander/hero/castle/army state from the snapshot and
  runs the recorded command trace without requiring original live army objects.
- Extended `Arena` construction with an optional castle override for replay.
- Added tests:
  - `state.battle.trace_replay` now round-trips the serialized trace, validates
    malformed trace inputs, and replays the decoded snapshot.
  - `state.battle.hero_trace_replay` covers a battle with a hero commander and
    replays it from serialized hero/army snapshot data.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 47 passed,
  0 failed, 0 filtered out.

## Battle spectator playback mode

- Added `Arena` spectator-mode state and `setSpectatorMode()` /
  `isSpectatorMode()`.
- `Battle::Replay(trace, true)` now constructs and renders the battle with the
  normal UI, sets spectator mode, feeds recorded commands directly into
  `ApplyAction` with recorded unit/context/RNG snapshots, and never calls
  `HumanTurn` or `getPendingActions()` so local battle input cannot issue
  orders.
- In spectator mode, UI-only recorded commands (`TOGGLE_AUTO_COMBAT`,
  `QUICK_COMBAT`) are skipped so they cannot tear down the spectator interface
  or alter playback state.
- Header comment documents the spectator contract.

## Battle outcomes in turn resolution records

- Added `ResolvedBattle` to `TurnResolutionResult::battles` containing the
  initiating player color, initiating order type/hero id, full `Battle::Trace`
  setup/commands and `Battle::Result` outcome.
- Added `ResolutionOrderScope` so both interactive and headless order
  resolution loops set the currently resolving `PlayerOrder` and its color
  while each order executes.
- Added `Game::BattleLoader()` as the gameplay battle entry point: it wraps
  `Battle::Loader` with a trace and records the resolved battle into the active
  resolution result. All gameplay battle call sites in `heroes_action.cpp` and
  `ai_hero_action.cpp` now go through it (battle-only debug mode still uses
  `Battle::Loader` directly).
- Added a headless guard to `Arena::DialogBattleSummary()` so scripted battles
  can resolve without blocking on UI dialogs.
- Added `state.battle.resolution_order`: executes a battle under resolution
  scopes and verifies player/order/hero attribution, setup snapshot, recorded
  command trace, outcome and snapshot replay.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 48 passed,
  0 failed, 0 filtered out.

## Live battle spectator stream

- Added `Battle::TraceObserver` callbacks (`onSetup`, `onEntry`) and extended
  `Battle::Loader(..., Trace *, TraceObserver *)` to emit the battle setup
  snapshot before any command and every `TraceEntry` as soon as it is recorded.
- Added `Battle::TraceObserverScope` / `activeBattleTraceObserver()` so
  `Game::BattleLoader()` forwards live setup/entry events to a registered local
  observer during turn resolution.
- Added incremental `Arena` replay methods (`prepareReplay`,
  `applyTraceEntry`, `finalizeReplay`) while keeping `replayTrace()` as the
  batch wrapper.
- Added `Battle::SpectatorSession`:
  - starts from a setup snapshot or a setup plus a prefix of recorded entries
    for late joiners,
  - accepts entries individually or in batches and advances a spectator Arena
    incrementally,
  - tracks start/finished state and exposes the final `Battle::Result`,
  - rejects feeds after the battle finishes or before start.
- Resolution battle test now verifies live observer setup/entry callbacks.
- Added `state.battle.spectator_stream` covering:
  - observer setup-before-entry ordering and callback/trace agreement,
  - incremental batch feeding through a spectator session with matching result,
  - late-join prefix fast-forward plus remaining batches,
  - rejection of post-finished feeds and invalid setup traces.
- Architecture note: `Battle::Arena` uses a process-global active-arena pointer
  for battle action helpers, so two Arenas cannot be live in the same process at
  once. Live spectator sessions therefore run in the spectator's process while
  a separately running host process executes the battlefield being watched.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 49 passed,
  0 failed, 0 filtered out.

## Spectator event framing

- Added versioned, length-prefixed `Battle::TraceEvent` frames with types
  `Setup`, `Entry` and `Result`:
  - `serializeTraceEvent()` / `deserializeTraceEvent()` round-trip individual
    live events with strict version/type/command-shape/length validation.
  - `Battle::TraceObserver` gained `onResult()`, invoked when a battle attempt
    completes.
- Added `Battle::TraceEventDecoder` for transport-style incremental input:
  - `feed()` accepts arbitrary byte chunks,
  - `nextEvent()` returns `EventReady`, `NeedMoreData` or `Invalid`,
  - complete frames are extracted and malformed/huge-length frames are rejected.
- Refactored battle trace setup/entry serialization into shared helpers used by
  both full-trace and event-frame formats.
- Added `state.battle.event_framing` covering:
  - observer `onSetup` / `onEntry` / `onResult` event ordering,
  - per-frame validation and rejection of wrong version, truncation, trailing
    bytes and unknown event types,
  - decoding concatenated events fed in arbitrary chunk sizes,
  - driving a spectator session from decoded setup/entry events and matching
    the decoded result frame,
  - decoder invalid-frame and partial-frame behavior.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 50 passed,
  0 failed, 0 filtered out.

## Explicit battle command order injection

- Added `Battle::CommandProvider` callback:
  `bool ( const Arena &, const Unit &, Actions & )`.
  It is invoked at the exact point in `Arena::UnitTurn()` where AI or human
  command generation would occur. Returning `true` replaces that unit turn's
  generated actions with the provided explicit commands; returning `false` falls
  back to normal AI/UI generation. An empty action group returned as handled is
  converted to an explicit `SKIP` command.
- `Battle::Loader` has an optional command-provider parameter and
  `Arena::setCommandProvider()` wires it into unit turns. Supplied commands flow
  through the normal RNG-stream update / command application path and are
  recorded into the battle trace and resolution battle record like any other
  command.
- Added `BattleCommandProviderScope` / `activeBattleCommandProvider()` in turn
  resolution so `Game::BattleLoader()` forwards the active explicit battle
  command source into battles during resolution.
- Added `state.battle.command_orders`: injects an explicit `SKIP` command for
  the first unit turn through a resolution-scoped provider, verifies the
  recorded battle trace's first entry is that exact command for that unit, and
  replays the resulting trace from its serialized snapshot.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 51 passed,
  0 failed, 0 filtered out.

## Network transport abstraction and loopback transport

- Added `src/fheroes2/network/transport.h` with the transport abstraction:
  - `PeerId`, `INVALID_PEER_ID`
  - `Endpoint`, `Message`, `Event` (`Connected`, `Disconnected`,
    `MessageReceived`)
  - `SendMode` (`ReliableOrdered`, `ReliableUnordered`, `Unreliable`)
  - `Channel` (`Control`, `Orders`, `Battle`, `Spectator`)
  - `Network::Transport` interface: `listen`, `connect`, `shutdown`, `poll`,
    `send`, `broadcast`, `disconnect`, `takeEvents`, `peers`.
- Added deterministic in-memory `Network::LoopbackNetwork` transport in
  `loopback_transport.h/.cpp` for headless protocol/session development:
  - listener/connect handling with local peer IDs,
  - reliable/unreliable mode and channel metadata preservation,
  - ordered per-transport event queues,
  - unicast, broadcast with exclusion, disconnect and shutdown events,
  - invalid send/missing endpoint/duplicate listener handling.
- Added `network` to fheroes2 CMake include paths (Make build picks up the new
  source directory automatically).
- Added `state.network.loopback_transport` covering listen/connect events, peer
  IDs, unicast/broadcast delivery, channel/mode/payload preservation, invalid
  peer sends, disconnect events, shutdown events and peer lists.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 52 passed,
  0 failed, 0 filtered out.

## Versioned network protocol and session handshake

- Added `network/protocol.h/.cpp`:
  - protocol magic/version, payload size limit, bounded string lengths,
  - `MessageType` (`Hello`, `Welcome`, `Reject`, `TurnOrders`,
    `ResolutionResult`, `BattleEvent`, `SpectatorSubscribe`, `Ping`, `Pong`),
  - `ProtocolMessage` envelope with strict magic/version/type/length/trailing
    validation,
  - handshake payload codecs `HelloMessage`, `WelcomeMessage`,
    `RejectMessage`.
- Added `network/session.h/.cpp` over `Network::Transport`:
  - `HostSession`: listen, authenticate peers with map-id handshake, assign
    player slots, reject malformed/mismatched peers, broadcast authorized
    messages, track joined peers.
  - `ClientSession`: connect, send `Hello`, validate `Welcome`/`Reject`,
    expose handshake/app events and joined state.
  - monotonic per-session message sequence numbers,
  - malformed envelope handling for both handshaking and joined peers.
- Fixed loopback connection cleanup to erase only each endpoint's own local
  peer ID (previously a disconnect could erase another peer's ID when local
  peer IDs overlapped across endpoints).
- Added `state.network.protocol_session` covering envelope round-trip and
  malformed frames, handshake payload codecs, map mismatch rejection, joined
  peer slots, sequenced app messages, broadcasts, malformed raw frames from
  unauthenticated peers, disconnect handling, and post-disconnect send refusal.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 53 passed,
  0 failed, 0 filtered out.

## Game-level network message codecs

- Added `network/game_messages.h/.cpp` mapping game payloads to session
  message types:
  - `TurnOrders` payload via existing versioned order serialization.
  - `ResolutionResult` versioned payload containing blocked hero IDs,
    `DecisionOrder` entries (including payload bytes), and `ResolvedBattle`
    entries with serialized battle trace and outcome fields.
  - `BattleEvent` payload via existing versioned `Battle::TraceEvent` framing.
- Resolution-result deserialization validates version, enum ranges, collection
  sizes, bounded byte payloads, battle trace validity, and trailing bytes.
- Added `state.network.game_messages`: round-trips game message payloads,
  exercises malformed resolution payloads, and exchanges `TurnOrders`,
  `ResolutionResult`, and `BattleEvent` over a loopback host/client session.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 54 passed,
  0 failed, 0 filtered out.

## Optional GameNetworkingSockets transport adapter

- Added `network/gns_transport.h/.cpp` implementing `Network::Transport` over
  Valve GameNetworkingSockets behind compile guard
  `FHEROES2_WITH_GAMENETWORKINGSOCKETS`:
  - process-wide GNS init/shutdown refcounting with global connection-state
    callback dispatch to the owning transport via connection/listen-socket
    registries,
  - listen/connect over `ISteamNetworkingSockets` with poll-group message
    reception,
  - peer IDs directly map to GNS connection handles,
  - reliable/unreliable send modes map to GNS send flags; channel and exact
    send-mode metadata are preserved by a two-byte transport prefix inside the
    message and stripped on receive,
  - connected/disconnected events and per-transport ordered event queues
    protected against GNS callback/service-thread access,
  - clean shutdown unregisters sockets/connections and releases GNS.
- Added optional CMake integration:
  - root option `ENABLE_NETWORKING` (default OFF),
  - `find_package(GameNetworkingSockets CONFIG REQUIRED)` and automatic
    static/shared target selection in `src/fheroes2/CMakeLists.txt`,
  - defines `FHEROES2_WITH_GAMENETWORKINGSOCKETS` and links the GNS target.
  - Default Make and CMake builds compile the guarded stub and do not depend on
    GNS.
- Added guarded `state.network.gns_smoke` test: real listen/connect handshake,
  bidirectional reliable/unreliable message exchange with channel/mode/payload
  verification, and disconnect detection.
- Local validation (outside the repo build):
  - built GameNetworkingSockets 1.6.0 static library from source with
    `ENABLE_ICE=OFF`, OpenSSL 3 and Protobuf from Homebrew,
  - configured fheroes2 CMake with `-DENABLE_NETWORKING=ON` against the local
    GNS install,
  - ran `state.network.gns_smoke`: PASS; full CMake test suite with GNS: 55
    passed,
  - default Make build still passes 54 tests without GNS.

## Host-authoritative network game session integration

- Added `network/game_session.h/.cpp`:
  - `HostGameSession`:
    - wraps `HostSession` with map-id handshake and reserves player slot 0 for
      the host's local human color; connected clients receive subsequent human
      color slots.
    - tracks joined peers by player color, receives and decodes remote
      `TurnOrders`, validates order color ownership, tracks missing order colors.
    - `syncWorldState()` broadcasts the serialized world state.
    - `beginTurn()` snapshots the turn-start world state and clears order queues.
    - `resolveTurn()` restores the turn-start snapshot, resolves each human
      player's orders in color order through the existing
      `Game::ResolveTurnOrders`, broadcasts each `ResolutionResult` payload, and
      broadcasts the resulting world-state snapshot.
    - live battle trace observer broadcasts `BattleEvent` frames during actual
      `Game::BattleLoader` calls through `BattleTraceObserverScope`.
  - `ClientGameSession`:
    - connects/joins with the map-id handshake and resolves its local color/slot
      from the joined slot.
    - sends local `TurnOrders`, receives/deserializes `WorldState`,
      `ResolutionResult`, and `BattleEvent` payloads, tracks world state update
      count, and queues received resolutions/battle events for UI or spectator
      consumption.
- Added `WorldState` message type to the versioned protocol.
- Added `state.network.game_flow` covering:
  - host/client lobby handshake and wrong-map rejection,
  - host slot assignment and world-state synchronization,
  - host local + remote order collection and missing-order detection,
  - turn resolution of both players, resolution-result delivery, world-state
    resync, and sleep-order state change,
  - live battle setup/entry/result event broadcast from the host battle
    observer to the client.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 55 passed,
  0 failed, 0 filtered out.

## End-to-end host/client game flow over GameNetworkingSockets

- Added guarded `state.network.gns_game_flow` test exercising the complete
  host-authoritative network coordinator over real GameNetworkingSockets
  loopback networking:
  - GNS listen/connect handshake,
  - host/client lobby join and map-id check,
  - world-state snapshot synchronization,
  - local host + remote client `TurnOrders` submission,
  - two-player turn resolution with `ResolutionResult` delivery and world-state
    resync,
  - live `BattleEvent` setup/entry/result streaming from host battle observer to
    client.
- Local validation against GNS 1.6.0 static build:
  - CMake `-DENABLE_NETWORKING=ON` build succeeded,
  - `state.network.gns_game_flow`: PASS,
  - full GNS-enabled suite: 57 passed, 0 failed.
- Default Make build without GNS remains 55 passed, 0 failed.

## Client-side battle spectator stream consumption

- Added `network/spectator_stream.h/.cpp`:
  - `BattleSpectatorStream` consumes decoded `Battle::TraceEvent` frames.
  - `Setup` creates a `Battle::SpectatorSession` from the event snapshot.
  - `Entry` frames are fed incrementally to the spectator session and counted.
  - `Result` frames finalize the stream and retain the authoritative result.
  - exposes active/finished/result state, received entry count, authoritative
    result and simulated Arena result for UI/summary consistency checks.
- Extended `ClientGameSession` with optional spectator playback:
  - constructor can enable a `BattleSpectatorStream` with headless or visible
    interface mode,
  - received `BattleEvent` messages are decoded and optionally forwarded to the
    spectator stream while still being queued for other consumers,
  - `spectatorStream()` exposes session playback/result state.
- Extended `state.network.game_flow` to verify that client-side battle events
  drive a completed spectator playback whose authoritative and simulated
  results match the host battle result.
- Verification: `./fheroes2 --order-tests maps/7_deserts.fh2m` -> 55 passed,
  0 failed, 0 filtered out.

## Spectator role in the network handshake and game session

- Protocol version bumped to 2; `Hello`/`Welcome` messages now carry a spectator
  flag, validated symmetrically on both ends.
- `SessionEvent` and `HostSession` peer state track spectator peers separately
  from player slots:
  - spectators do not consume player slots,
  - `ClientSession` exposes `isSpectator()`,
  - `HostGameSession` exposes `spectatorPeers()` and receives spectator
    `Joined`/`Disconnected` events without assigning a player color.
- `ClientGameSession` supports spectator-only connections:
  - `isSpectator()` reports the role,
  - spectators still receive world-state snapshots, turn resolution results and
    live battle events,
  - `submitOrders()` is rejected for spectators.
- Extended `state.network.protocol_session` for spectator handshake fields and
  `state.network.game_flow` with a joined spectator verifying world-state sync,
  order rejection, resolution/world-state delivery, battle event delivery and
  playable spectator stream consistency.
- Verification: default Make build 55 passed, 0 failed; GNS-enabled CMake build
  57 passed, 0 failed.

## Network lobby controllers

- Added `network/lobby.h/.cpp`:
  - `HostLobby` owns a transport and `HostGameSession`, exposes listen/process
    lifecycle, map ID and host player name, a unified player roster including
    local host, remote players and spectators, and a gated `startGame()` that
    only broadcasts the world state once all human players have joined.
  - `ClientLobby` owns a transport and `ClientGameSession`, exposes connect,
    joined/rejected state with rejection reason, spectator role, slot/color and
    world-sync readiness before entering the game.
- Extended `HostGameSession` with `JoinedPlayerInfo` tracking names, slots,
  assigned colors and spectator flags per peer, and added rejection-reason
  propagation to the client session APIs.
- Added `state.network.lobby` covering partial-lobby start refusal, spectator
  join before players, map-ID rejection and reason, host roster details,
  single-start gating and initial world-state synchronization for player and
  spectator clients.
- Verification: default Make build 56 passed, 0 failed; GNS-enabled CMake build
  58 passed, 0 failed.

## Multiplayer menu, lobby UI and network turn loop

- Added a `NETWORK` entry to the Multi-Player new-game menu and a
  `GameMode::NETWORK_MENU` flow with host/join selection, player-name and
  endpoint input, two-player map selection, spectator role selection and
  host/client lobby screens showing map, roster/assigned color, join status,
  rejection reasons and the start gate.
- Host lobby displays local host, joined players, assigned colors and joined
  spectators; client lobby displays local player/slot state and only enables OK
  after the initial world-state snapshot arrives. Spectator clients can watch
  map updates without submitting orders.
- Added `game_network.h/.cpp` to own the active host/client lobby and session
  across menu-to-game transitions.
- Wired network games into `Interface::AdventureMap::StartGame()`:
  - host resolves its local orders and waits for remote orders over
    `HostGameSession`, resolves all human orders without intermediate world
    broadcasts, then runs AI turns and broadcasts one synchronized snapshot per
    day before human order collection,
  - clients wait for each day snapshot, collect deferred orders locally against
    the synchronized state, restore the snapshot to discard preview mutations,
    submit orders and apply the next host snapshot,
  - spectators follow host snapshots without order collection,
  - disconnects and window-close events abort back to the menu instead of
    hanging.
- Added optional `broadcastFinalState` control to
  `HostGameSession::resolveTurn()` so the host can defer world-state broadcast
  until after AI turns; `state.network.game_flow` now verifies resolution
  results are delivered without an intermediate world update and that explicit
  synchronization delivers exactly one update.
- Verification: default Make build 56 passed, 0 failed; GNS-enabled CMake build
  58 passed, 0 failed. GUI lobby/game screens were not interactively verified
  because synthetic input injection is unavailable in this environment.

## Deterministic headless host resolution

- `HostGameSession::resolveTurn()` now runs authoritative resolution in a
  scoped headless mode with battle auto-resolve forced on and restores both the
  caller's headless state and auto-resolve setting afterwards. This prevents
  remote players' battles or decision dialogs from opening on the host UI
  during authoritative resolution.
- Extended `state.network.game_flow` to verify the caller's auto-resolve
  setting is preserved across host resolution.
- Verification: default Make build 56 passed, 0 failed; GNS-enabled CMake build
  58 passed, 0 failed. Desktop network lobby/gameplay UI still lacks interactive
  verification due unavailable synthetic input.

## Interactive two-instance validation and networking fixes

- With macOS synthetic input and accessibility access enabled, the following
  desktop flow was verified interactively across two fheroes2 processes using
  the GameNetworkingSockets-enabled build:
  - main menu -> New Game -> Multi-Player -> Network,
  - Host Game and Join Game role selection,
  - map selection, player name, port and address inputs,
  - host/join lobby roster and assigned colors (Host Blue / Player Green),
  - spectator prompt and normal player join,
  - host start gate and initial world-state synchronization,
  - client lobby ready state and transition into the game map,
  - local fog rendering for the assigned client color,
  - end-turn order submission from both host and client,
  - host resolution and AI turn execution,
  - next-day world-state synchronization to the client (Day 1 -> Day 2).
- Fixes made from this validation:
  - GameNetworkingSockets transport now fragments and reassembles reliable
    payloads larger than the 512 KiB GNS single-message limit, with per-peer
    pending fragment cleanup on disconnect/shutdown and 64 MiB send/receive
    buffer configuration. This fixed silent world-state send failures on full
    maps.
  - Added `TurnStart` protocol message (protocol version 3) so clients wait for
    an explicit host order-collection phase after each world snapshot instead of
    racing initial lobby synchronization; `state.network.lobby` verifies
    `TurnStart` delivery to players and spectators.
  - Client lobby redraws immediately when the join state changes.
  - Clients rebuild derived fog directions after applying each serialized world
    snapshot so the local player's explored map is visible.
  - Network multiplayer is included in `Game::TYPE_MULTI`, fixing AI alliance
    color handling on the host during AI turns.
  - `state.network.gns_smoke` now exercises bidirectional 700 KiB payload
    fragmentation/reassembly plus a subsequent small message.
- Verification:
  - default Make build: 56 passed, 0 failed,
  - GNS-enabled CMake build: 58 passed, 0 failed,
  - interactive two-process GUI flow reached Day 2 on both host and client
    without crashes or desynchronization.

## Join-without-map-selection flow

- Fixed the join UX: clients no longer go through map selection or load a
  local map before connecting.
  - Host alone selects/configures the map and owns the authoritative map ID.
  - Join asks only for player name, address/port and spectator choice, then
    connects with an empty requested map ID.
  - `HostSession` accepts an empty map ID request and still rejects mismatched
    non-empty IDs; `ClientSession` adopts the host's map ID from `Welcome`.
  - Client lobby displays the host-provided map ID once joined.
  - `ClientGameSession` accepts an empty human-color list for join flow and
    derives its local player color from the host's first synchronized
    world-state `Settings`/`Players` snapshot.
  - `ClientLobby::isReadyToStart()` requires an assigned color for players
    (spectators remain colorless).
- Updated `state.network.lobby` so both normal client and spectator join without
  map selection or preloaded human colors, then verifies adopted map ID and
  client color assignment after world synchronization.
- Interactive GUI validation confirmed Join skips the scenario selection dialog
  entirely, displays the host map ID in the client lobby, adopts Green, and
  renders the client's explored map after entering the game.
- Verification: default Make build 56 passed, 0 failed; GNS-enabled CMake build
  58 passed, 0 failed.

## Command-line network launch shortcuts

- Added direct host/join startup options that bypass main-menu, intro videos,
  role dialogs, scenario selection, name/address/port dialogs and lobby clicks:
  - `--network-host <map>`: host with map selected by filename, basename
    (extension optional), or display map name,
  - `--network-join <address>`: join directly; accepts `address` or
    `address:port`,
  - `--network-port <port>`: optional port (default `24567`); overrides an
    inline `address:port`,
  - `--network-name <name>`: optional player name (`Host`/`Player` defaults),
  - `--network-spectator`: join as spectator,
  - `--network-auto-start`: automatically start/accept the lobby once ready,
  - supports both `--flag value` and `--flag=value` forms.
- Invalid/missing options print usage and return a failure exit code.
- Network launch mode skips startup team/video screens and enters the network
  lobby directly. Added `Game::LoadNetworkScenario()` to configure and load the
  CLI-selected host map without opening scenario UI.
- Added `state.network.cli_options` covering host parsing, inline/override join
  ports, spectator/name/auto-start options and invalid combinations.
- Interactive validation: launched host with
  `--network-host 4_dimensions.fh2m --network-port 24570 --network-name HostCli --network-auto-start`
  and client with
  `--network-join 127.0.0.1:24570 --network-name ClientCli --network-auto-start`;
  both entered Day 1 game screens with no mouse or keyboard interaction.
- Verification: default Make build 57 passed, 0 failed; GNS-enabled CMake build
  59 passed, 0 failed.

## Network bot / AI turn verification

- Verified AI-controlled player slots in a live networked two-human game on
  `4_dimensions.fh2m` with CLI auto-start host and client:
  - host AI turns executed with AI debug logging enabled; bots moved heroes,
    captured a Mine and Sawmill, picked up an Artifact, and evaluated/traded
    marketplace resources,
  - host and client both advanced to Day 2 after human order resolution and
    bot turns, with the bot-modified world state synchronized to the client,
  - the earlier multi-human AI alliance assertion fix (`Game::TYPE_MULTI`
    including `TYPE_NETWORK`) was exercised by the live two-human + two-AI map.
- Added a headless-mode guard to `Interface::StatusPanel::drawAITurnProgress()`
  so AI turns do not touch UI rendering when running in headless mode.
- Verification after the pass: default Make build 57 passed, 0 failed;
  GNS-enabled CMake build 59 passed, 0 failed.

## Multiplayer cheats: explore all fog

- Added an extensible host-side multiplayer cheat entry point:
  - `Game::NetworkCheat::ExploreAllFog` / `parseNetworkCheat()` /
    `applyNetworkCheat()`.
  - The explore-fog cheat clears the fog bits of all human colors from every
    map tile and rebuilds fog directions across the whole map, then relies on
    the normal host world-state synchronization so host, players, and
    spectators all observe the fully revealed map.
- Added host CLI option `--network-cheat <name>`:
  - `explore-fog` (aliases `explore-all-fog`, `explore_fog`,
    `explore_all_fog`),
  - applied after host map load and before the initial lobby/world-state
    broadcast, so both sides start with the full map already revealed,
  - validated as host-only and rejecting unknown cheat names.
- Added `state.network.cheats` verifying:
  - all human fog bits and fog directions are cleared across the map,
  - the cheat changes serialized world state,
  - the cleared fog is delivered from the host snapshot to a client that was
    restored to pre-cheat fog beforehand.
- Fixed CLI map lookup case-insensitive equality: the map matcher previously
  used a less-than comparator as if it were equality, which could select the
  wrong map.
- Interactive validation with host
  `--network-host 4_dimensions.fh2m --network-cheat explore-fog --network-auto-start`
  and a CLI join showed the full map revealed on both host and client (radar
  and map terrain) before testing movement synchronization.
- Verification: default Make build 58 passed, 0 failed; GNS-enabled CMake build
  60 passed, 0 failed.

## F9 multiplayer cheat menu

- Added the `WORLD_NETWORK_CHEATS` hotkey bound to **F9** in the WORLD_MAP
  category (`hotkey|multiplayer cheat menu`).
- F9 opens a centered `Multiplayer Cheats` menu with `EXPLORE ALL FOG` and
  `CANCEL` buttons:
  - host selection applies the cheat to the authoritative world and broadcasts
    the updated world state to clients/spectators,
  - closing with Cancel, Escape, or F9 leaves the world unchanged,
  - non-network games and clients get an explanatory message instead of
    applying a cheat.
- Clients now pump `ClientGameSession::process()` during adventure-map order
  collection. When a host world-state update arrives mid-turn (for example from
  the cheat menu), clients rebuild local fog directions and refresh the
  adventure map/UI immediately so the revealed fog is visible without ending
  the turn.
- The existing `--network-cheat explore-fog` CLI flag remains available for
  automated launches, but F9 is now the normal in-game entry point.
- Interactive verification: host pressed F9, opened the cheat menu, selected
  `EXPLORE ALL FOG`, and the updated map reached the connected client during
  the same order-collection turn.
- Verification: default Make build 58 passed, 0 failed; GNS-enabled CMake build
  60 passed, 0 failed.

## Preserve runtime cheats across turn resolution

- Fixed F9 explore-fog being undone when ending the turn: `HostGameSession`
  takes a pre-turn world snapshot in `beginTurn()` and restores it in
  `resolveTurn()` to discard temporary order-collection preview mutations. A
  cheat activated after `beginTurn()` was lost during that restore.
- `HostGameSession` now records persistent cheats via `applyCheat()` and
  re-applies them immediately after restoring the pre-turn snapshot, keeping
  the authoritative world, resolution path and broadcast snapshot cheated.
- Added `state.network.cheat_persistence` verifying that fog stays cleared
  after host turn resolution when the cheat was activated after `beginTurn()`.
- Interactive verification with F9 during turn collection and movement clicks
  on both host and client: both players reached Day 2 with the full map still
  revealed and both movement results synchronized.
- Verification: default Make build 59 passed, 0 failed; GNS-enabled CMake build
  61 passed, 0 failed.

## Order-collection End Turn confirmation fix

- Fixed the symptom where movement appeared to work only after putting heroes
  to sleep:
  - In deferred simultaneous/network order collection, `EventEndTurn()` was
    still prompting "One or more heroes may still move" when any hero had
    unused movement points. Sleeping the heroes suppressed that prompt, so
    pressing End Turn only advanced the turn immediately after sleeping.
  - `EventEndTurn()` now returns `END_TURN` directly while
    `_ordersAreDeferred` is active; queued move orders are resolved when both
    players finish their order-collection window. Normal single-player end-turn
    confirmation is unchanged.
- Added `state.network.move_sync` verifying both host-local and remote client
  `MoveHero` orders are submitted through the network session and result in
  both heroes reaching their destinations after host resolution.
- Interactive verification: pressing End Turn immediately after queuing moves
  on host and client advanced both to Day 2 without a confirmation dialog and
  without sleeping heroes.
- Verification: default Make build 60 passed, 0 failed; GNS-enabled CMake build
  62 passed, 0 failed.

## Double-click live movement synchronization

- Added host-authoritative live movement for network order collection:
  - first click on a destination queues the path preview as before,
  - a second click (double-click) on the same destination removes the deferred
    move order and requests immediate movement,
  - host-local moves and remote `LiveMove` requests are serialized through a
    shared host queue and resolved one at a time; queued moves wait for the
    preceding movement to finish,
  - host updates its persistent turn-start baseline after each live move so
    end-of-turn resolution preserves the movement,
  - host broadcasts a world-state snapshot after each live action; clients
    refresh the adventure map mid-turn when it arrives,
  - `MessageType::LiveMove` added (protocol version 4), reusing the versioned
    `TurnOrders` payload with a single validated `MoveHero` order.
- Increased GameNetworkingSockets send-rate clamp from the default 256 KiB/s to
  16 MiB/s so world snapshots and live movement updates are delivered promptly
  (GNS smoke test dropped from ~3 seconds to ~0.14 seconds).
- Added `state.network.live_move` covering queued host/client live moves,
  one-at-a-time processing, client world updates, and preservation across
  end-of-turn resolution.
- Verification: default Make build 61 passed, 0 failed; GNS-enabled CMake build
  63 passed, 0 failed.

## Animated live movement playback

- Live double-click moves now play through the engine's normal adventure-map
  movement animation path instead of teleporting:
  - Host broadcasts `LiveMoveStart` (protocol version 5, `TurnOrders` payload
    containing the validated single `MoveHero` order) before resolving, so
    clients start animating at the same time.
  - Both host and clients execute the move via the interactive
    `Interface::AdventureMap::ResolveTurnOrders()` animation loop
    (`_startHeroMove`, hero frame/direction state, camera scrolling and timed
    `Heroes::Move()` frames), with dialogs/decisions suppressed on connected
    clients and authority retained on the host.
  - Live moves are still serialized one at a time in the host queue; while a
    move animates, later requests wait.
  - Clients defer applying the final host `WorldState` snapshot while a
    `LiveMoveStart` is pending, animate from their pre-move state, then apply
    the authoritative snapshot afterwards so animation is not interrupted by a
    jump to the destination.
- Extended `state.network.live_move` to exercise `LiveMoveStart` delivery,
  deferred world-state application, and ordered live movement resolution.
- Interactive verification: host and client hero movements show intermediate
  animation frames and camera movement before reaching the destination.
- Verification: default Make build 61 passed, 0 failed; GNS-enabled CMake build
  63 passed, 0 failed.

## Fog movement responsiveness verification

- Added `state.network.fog_live_move` covering a live movement that explores
  previously fogged area:
  - selects the longest reachable visible move within the hero's movement
    points, performs the live move, verifies the hero reaches the destination,
    confirms the number of fogged tiles for the player decreases, and verifies
    the client synchronizes the resulting world state.
  - asserts the host resolution plus client synchronization completes within
    2 seconds in the headless loopback test (observed test duration ~10 ms).
- Verified movement through newly revealed fog continues to use the animated
  live-move path and the final fog/world state is included in the authoritative
  snapshot.
- Verification: default Make build 62 passed, 0 failed; GNS-enabled CMake build
  64 passed, 0 failed.

## Fogged live movement and unseen bot fast-forward

- Added `Maps::isTileVisibleForColors()` and
  `isHeroMoveVisibleForColors()` to decide visibility from actual per-player
  fog data instead of the global render-only fog direction state.
- Human live moves:
  - The host now broadcasts `LiveMoveStart` for validated moves and only runs
    the interactive animation when the move is visible to the host's own
    viewer colors; otherwise it resolves the order headlessly immediately.
  - Clients apply `LiveMoveStart` per move and skip animation when the hero or
    its next path tile is hidden in the local viewer's fog, consuming the
    matching authoritative `WorldState` immediately via
    `ClientGameSession::applyNextDeferredWorldState()`.
  - Visible moves still use the existing engine movement animation path.
- AI bot movement:
  - `AIIsShowAnimationForHero()` / `AIIsShowAnimationForTile()` now check
    actual fog visibility for all human/allied colors, so moves hidden from
    every human are recognized as unseen even in network games.
  - Hidden AI movement fast-forwards tile by tile without animation delay,
    map animation updates, or rendering; animation starts only when the hero
    enters visible territory.
- Added headless tests:
  - `state.network.hidden_live_move`: host skips its local animator for a
    client move hidden in host fog, resolves and broadcasts promptly, while
    the client still receives the live-move start and deferred state.
  - `state.ai.fog_movement_visibility`: verifies bot movement visibility
    switches from hidden to visible based on actual player fog bits.
  - `state.network.live_move`: verifies visible host live moves still invoke
    the local animator.
- Verification: default Make build 64 passed, 0 failed; GNS-enabled CMake build
  66 passed, 0 failed.

## Multiplayer lobby for 3+ players and host-selected alliances

- Network host map selection now lists any map supporting at least two
  human-capable colors (`Maps::getAllMapFileInfos(0)` / `SelectNetworkScenario`)
  instead of filtering exclusively for two-human maps. Hosts can choose maps
  with three to six supported human colors.
- Added `--network-players <count>` (2-6, host only) for direct CLI launches;
  default remains 2. `Game::LoadNetworkScenario()` configures the requested
  human count while respecting forced human-only and computer-only map slots.
- Host lobby is now configurable:
  - `HostLobby::slots()` exposes every map player slot (human/AI, local,
    occupied, assigned player name, team).
  - `setHumanSlot()` toggles human/AI for allowed map colors until a remote
    player joins; forced host/human-only/computer-only constraints are enforced.
  - `setTeam()` assigns arbitrary teams; matching teams are applied as mutual
    `Player::SetFriends()` alliances before the initial world-state broadcast
    (all single-player teams by default, at least two teams enforced).
  - `HostSession` enforces the configured player capacity and rejects excess
    clients with `lobby is full`; spectators remain allowed.
  - Host lobby UI displays all slots with clickable Human/AI and Team controls,
    spectator count, readiness status, and a wider layout for up to six players.
- `HostGameSession::configureHumanColors()` updates the host's human-color/slot
  mapping and transport capacity while no remote player is assigned.
- Added `state.network.multiplayer_lobby` covering a synthetic third map player,
  three human slots, host/team configuration, alliance masking, allowed
  post-join team changes, locked human-slot changes, excess client rejection,
  and two joined clients deriving the correct third-player color after world
  sync. Extended `state.network.cli_options` for `--network-players` parsing and
  validation.
- Interactive validation: host launched with `--network-players 3` on
  `4_dimensions.fh2m` plus two auto-starting clients entered Day 1 as a
  three-human network game; host lobby UI displayed all four map slots with
  Human/AI and Team controls.
- Verification: default Make build 65 passed, 0 failed; GNS-enabled CMake build
  67 passed, 0 failed.

## Live lobby state sync and streamed AI turns

- Lobby state is now synchronized from host to clients:
  - Protocol version 6 adds `LobbyState` with the host name and the full map
    slot roster (color, human/AI, allowed toggles, occupied state, assigned
    player slot, team and occupied player name).
  - `HostLobby` broadcasts the state whenever roster/config/team changes or a
    player/spectator joins/leaves; `setHumanSlot()` and `setTeam()` refresh it
    immediately, and `startGame()` sends the final state before world sync.
  - `ClientGameSession` / `ClientLobby` store the latest lobby state and derive
    the client's assigned color as soon as the lobby state arrives, before game
    start. The client lobby UI now shows all map slots, human/AI state, teams,
    host/player/you labels, and the assigned color before world sync.
- AI turns are streamed live to clients and spectators:
  - Added `AITurnStart`/`AITurnEnd` messages and client-side active AI turn color
    tracking; AI turn start/end markers frame authoritative intermediate world
    updates.
  - Host AI turns now activate the battle trace observer for the whole AI
    `KingdomTurn`, streaming AI battle setup/entry/result events to clients and
    spectators.
  - `Game::notifyNetworkHostAIUpdate()` is called from AI hero movement/actions,
    dimension door/summon boat, castle development, hero recruitment, ultimate
    artifact pickup and turn completion; `HostGameSession::syncWorldStateIfChanged()`
    broadcasts only changed authoritative states so clients/spectators see AI
    progress during the AI phase and not just at the next day boundary.
  - Host human-order resolution now broadcasts the post-resolution world state
    (`resolveTurn(..., true)`) so the AI phase starts from a synchronized state.
- Added/extended headless tests:
  - `state.network.protocol_session`: `LobbyState` serialization round-trip and
    malformed guards.
  - `state.network.lobby`: early client color/lobby-state delivery and spectator
    lobby-state delivery.
  - `state.network.multiplayer_lobby`: synced roster/team state, live team
    update delivery after join, and final alliance/world synchronization.
  - `state.network.ai_turn_stream`: AI start/end framing, changed-state
    broadcast deduplication, and client/spectator world-state updates while an
    AI turn is active.
- Interactive validation:
  - A 3-player host plus two clients showed the full slot/team roster and
    assigned color in the client lobby before the game started.
  - A 2-human + 2-AI `4_dimensions.fh2m` game advanced both host and client to
    Day 2 with AI turn streaming active.
- Verification: default Make build 66 passed, 0 failed; GNS-enabled CMake build
  68 passed, 0 failed.

## Network save/load into multiplayer lobby

- Network saves:
  - Host can save network games through the normal in-game File menu /
    save hotkey; saves use the network `.savm` extension and include the full
    authoritative World, Settings, players/alliances and GameOver state.
  - Clients cannot save the local copy; they receive a clear host-only message
    for Save Game / Quick Save actions.
- Loading into multiplayer lobby:
  - Added `Game::LoadNetworkSave()` to load network, hotseat or standard saves
    into a network host state, convert the loaded Settings to
    `TYPE_NETWORK | TYPE_LOADFILE`, restore the saved map identity and resume
    on the saved day rather than starting a new day.
  - Network host UI now offers New Game / Load Game before map selection; Load
    Game picks a `.savm` file and opens the lobby with the saved human slots,
    saved AI/human controls and saved team/alliance assignments preserved.
  - `HostLobby` has a preserve-saved-configuration mode that rebuilds teams
    from the saved player friendship masks instead of resetting all players to
    separate teams.
- Host command line:
  - `--network-host <map-or-save>` now auto-detects a save file when it is not
    a map, so a savegame can be passed directly to the host command line.
  - Added explicit `--network-load <savegame>` alias for forcing save loading.
- Added `state.network.save_load_lobby` covering:
  - creating a network `.savm` save with three human slots and saved alliances,
  - mutating live state and reloading via `Game::LoadNetworkSave()`,
  - verifying saved gold/day/week/month, human slots and friendships restore,
  - recreating the lobby with preserved teams and syncing the loaded state to
    two joining clients.
  - Extended `state.network.cli_options` for `--network-load` parsing and
    validation.
- Interactive validation: host launched with `--network-host /tmp/...savm`
  and one client joined/auto-started into the saved game state with the saved
  gold/day preserved.
- Verification: default Make build 67 passed, 0 failed; GNS-enabled CMake build
  69 passed, 0 failed.

## Lobby IP display, post-connect map selection and stability fixes

- Host lobby now shows the host's local non-loopback IPv4 addresses
  (`System::GetLocalIPv4Addresses()` via `getifaddrs()` on Unix-like systems
  and `GetAdaptersAddresses()` on Windows) and the listen port so the address
  can be shared directly.
- Changed interactive host flow:
  - Host enters name/port and opens the lobby immediately without choosing a
    map first; clients can connect and wait in the lobby.
  - Host lobby has clickable `SELECT MAP` and `LOAD GAME` controls available at
    any time before starting. Selecting a map/save updates connected clients'
    lobby state, map ID, slot roster, assigned colors and teams live.
  - Existing connected clients keep their fixed player slot numbers; map
    selection requires enough human-capable slots for all connected players
    and assigns those colors in slot order. Human/AI slot changes remain
    possible for unoccupied/eligible slots after clients join.
  - Map selection while clients are connected filters to maps supporting the
    required number of human seats. Loading a save promotes additional
    AI-capable map slots to human if needed for connected players.
  - Client lobby displays the host-selected map and waiting state before a map
    is chosen and updates when the host selects or changes it.
- Fixed host lobby mouse input: removed a bare `LocalEvent::MouseClickLeft()`
  call that consumed the click before the OK button could process it.
- Stability fixes for remote-player freezes:
  - Removed per-tile AI world-state notifications and throttled intermediate
    AI updates to at most one changed snapshot per 120 ms; the final state is
    synced explicitly at the end of each AI turn.
  - `ClientGameSession` now collapses multiple queued `WorldState` snapshots in
    one network processing batch to the latest authoritative state instead of
    deserializing every intermediate snapshot.
- Protocol version raised to 7 (`LobbyState` now also carries the selected map
  ID; empty `Welcome.mapId` is accepted for the pre-map lobby).
- Added/updated headless tests:
  - `state.network.lobby_map_after_connect`: clients connect before map
    selection, receive empty-map lobby state, then get map/color assignment and
    start after host applies map configuration.
  - `state.network.ai_turn_stream`: verifies queued AI snapshots collapse to the
    latest state.
  - `state.network.protocol_session`: updated `LobbyState` map ID round-trip
    and malformed guards.
- Interactive validation:
  - Host lobby displayed `Host IP: 192.168.0.148` and port.
  - Mouse clicks on OK worked for both host and client lobbies, launching the
    game.
- Verification: default Make build 68 passed, 0 failed; GNS-enabled CMake build
  70 passed, 0 failed.


## Slot assignment, readiness, sleep UI, pending-order live moves and manual battles

- Host lobby slot reassignment and readiness signaling:
  - Each connected player has a fixed session slot but the host can now assign
    that player to any compatible map color slot by clicking the player cell in
    the host lobby. Moving onto an occupied slot swaps the two players; moving
    into a human-allowed AI slot converts the old slot back to AI when allowed.
    Assignment changes are streamed to clients through `LobbyState`, and each
    client updates its local assigned color live.
  - Clients can toggle a `READY` / `CANCEL READY` control in the lobby. Host
    slot rows show `[Ready]` / `[Not ready]`; the host start button is enabled
    only when a map is selected, all human seats are occupied and every
    connected human client is ready. Changing map configuration or player
    assignments resets readiness.
  - Protocol version 9 adds `LobbyReady` and host `LobbyStart` messages (plus a
    ready flag in `LobbyState` slots). When the host starts, `LobbyStart` is
    broadcast and every client enters the game automatically instead of
    requiring a separate client `OK` click. CLI `--network-auto-start` clients
    automatically signal ready and wait for the host start.
- Sleeping hero UI:
  - Added effective `Heroes::isSleeping()` which combines the persisted
    `SLEEPER` state with any queued `ToggleSleep` order in the active order
    collection window without mutating the world during collection.
  - Hero portraits, hero dialog sleep popup, focus reset and `MayStillMove`
    now use the effective state, so pressing sleep immediately shows the
    sleeping icon and skips the hero for next-hero/UI movement checks in
    deferred network/simultaneous windows.
- Live movement after pending actions:
  - `LiveMove` requests now carry any preceding non-move orders that were
    already applied to the local preview (for example recruiting a hero in a
    second town) followed by the move order.
  - The host restores the turn-start snapshot, applies the preceding orders,
    updates the live baseline, and only then validates/animates the move. This
    fixes newly recruited heroes disappearing and the camera resetting to the
    first town after a double-click move.
- Manual network battles:
  - Clients publish their `BattleAutoResolve` setting in the handshake and
    refresh it before submitting turn orders or live moves; hosts track the
    setting per connected player.
  - Host-local manual battles now open the battle UI on the host instead of
    being forced into auto-resolve. Remote player manual battles send the
    authoritative battle setup snapshot to the owning client; the client plays
    the battle with the normal battle UI while recording per-turn
    `Battle::CommandBatch` decisions, then the host deterministically replays
    those batches on its authoritative arena (with the client's enemy human
    army auto-controlled when applicable). Headless test runs still force
    headless resolution.
  - Added `BattleInteractiveStart` / `BattleInteractiveResult` and
    `BattleSettings` protocol messages plus versioned command batch codecs.
    Host waiting loops pump local UI events to reduce apparent hangs while a
    remote battle is being played.
- Added/extended headless tests:
  - `state.network.live_move_pending_order`: recruit-preview + live move
    preserves the recruited hero and moves it to the destination.
  - `state.hero_sleep_order`: verifies pending sleep is reflected by
    `isSleeping()` without mutating world state.
  - `state.network.multiplayer_lobby`: slot swap assignments, readiness,
    readiness reset on assignment, and automatic client game start after
    `LobbyStart`.
  - `state.battle.interactive_batches`: records command batches from a battle
    setup snapshot, round-trips serialization, and deterministically replays
    them through `Battle::Loader` with a command provider with identical result.
  - `state.network.game_messages`: interactive battle start/result payload
    round-trips and malformed guards.
- Interactive validation: CLI auto-start host and client both started ready and
  entered Day 1 of `4_dimensions.fh2m` automatically after the host start
  signal without requiring a client OK click.
- Verification: default Make build 70 passed, 0 failed; GNS-enabled CMake build
  72 passed, 0 failed.


## Waiting UI, animated waits, visible AI movement and battle barriers

- Network waiting status and active overworld animation:
  - Protocol version 10 adds `TurnStatus` messages carrying the state
    (`WaitingOrders`, `Resolving`, `Battle`) and affected player colors. The
    host updates and broadcasts the missing-order set whenever it changes and
    broadcasts resolving/battle ownership during resolution.
  - Host and client waiting loops now animate the adventure map and render a
    top-center waiting banner naming who is being waited on (`Waiting for:
    Alice`, `Waiting for computer: Red`, `Waiting for Alice to finish
    battle...`, `Resolving: ...`). Waiting no longer freezes map animation.
  - Host waiting for remote battle now uses the same render/event-pump loop,
    so the host window stays responsive and visibly reports who is fighting
    instead of appearing frozen.
- Visible AI bot movement:
  - AI hero movement now notifies the host stream on each tile step (throttled
    by the existing network update cadence), so clients receive incremental
    world snapshots instead of one teleport per AI hero move.
  - Clients detect which AI hero changed position in each snapshot; if that
    hero is visible in the viewer's fog (or for spectators), the game area
    centers on it so remote players can watch visible bots move.
- Battle/overworld policy:
  - Adopted a VCMI-style barrier: while any battle is in progress, overworld
    movement pauses. Clients in order collection pause input and show the
    waiting banner during `Battle`, new live-move requests are rejected while
    the battle barrier is active, and the host processes live moves serially
    across the battle.
  - Client-side live-move preview animation no longer resolves battles. Added
    a network preview mode which makes `Game::BattleLoader` report an
    encountered battle without running it, and human hero action battle sites
    abort the preview before modifying the hero/monster/object. This prevents
    the attacked NPC (or hero/battle result) from disappearing on the
    overworld preview before the authoritative battle finishes.
- Added/extended headless tests:
  - `state.network.turn_status`: verifies host missing-order status updates,
    per-client waiting colors, and resolving status delivery.
  - `state.network.ai_turn_stream`: verifies client detection of a changed AI
    hero position from streamed world snapshots.
  - `state.network.game_messages`: verifies `TurnStatus` payload round-trip
    and malformed guards.
  - Preview battle guard verifies `Game::BattleLoader` under preview mode
    reports the encounter without mutating armies.
- Verification: default Make build 71 passed, 0 failed; GNS-enabled CMake build
  73 passed, 0 failed.


## Battle barrier without queued movement

- Battles now discard pending and newly arriving `LiveMove` requests instead of
  queueing them for execution after the battle. The host clears its live-move
  queue when a battle starts and ignores live moves received while a battle or
  authoritative resolution is active.
- Clients remain in the waiting/battle overlay during the battle, apply the
  authoritative post-battle world state, and then return control so players
  can choose their next moves themselves.
- Added/verified waiting status and battle-block flow via the headless test
  suite. Default Make build 71 passed, 0 failed; GNS-enabled CMake build 73
  passed, 0 failed.


## Allied battle viewing

- Added `BattleView` and `BattleRelayedEvent` protocol messages (protocol
  version 11):
  - Host announces each battle with attacker/defender colors and whether it is
    an interactive manual battle.
  - For remote manual battles, the owning client relays each played battle
    command/result event back to the host while the battle is happening; the
    host forwards those events to other clients instead of replacing them with
    a second authoritative event stream.
  - `Battle::Setup` now records attacker/defender colors (battle trace/event
    format version 2).
- Allied players and spectators now watch interactive battles through the
  battle interface:
  - Eligible humans are those allied to either participant (and not a
    participant themselves); spectators can watch interactive battles too.
  - The ally battle stream plays Setup/Entry/Result events incrementally and
    pauses normal overworld input/redraw while the battle playback UI is
    active; when the result arrives the battle UI closes and the authoritative
    map state is redrawn.
  - Hosts allied to a remote player's battle also watch that battle live using
    a temporary spectator arena while waiting for the owning client's command
    batches, then release it before creating the authoritative arena.
- Headless fixes needed for ally tests:
  - Guarded monster-action overworld UI redraws and object fade animations in
    headless mode, and removed an unnecessary interface lookup from
    `ActionToMonster` when headless.
- Added/extended tests:
  - `state.network.ally_battle_viewer`: an allied remote player receives
    `BattleView` + battle stream events, enters the ally playback path, and
    closes with a completed result after a host battle.
  - `state.network.game_messages`: `BattleView` and relayed battle event
    payload round-trips and malformed guards.
- Verification: default Make build 72 passed, 0 failed; GNS-enabled CMake build
  74 passed, 0 failed.

## Next-turn movement planning and headless NPC removal

- Next-turn movement planning:
  - `collectHeroMoveOrder()` now accepts a valid path even when the hero has no
    movement points left (or only enough for part of the route), while still
    requiring the hero to be active and owned by the ordering player.
  - `ShowPathOrStartMoveHero()` no longer submits a network live move for a
    planned path when the hero cannot move this turn; the order remains queued
    and resolves at end of turn.
  - Order resolution keeps the planned path attached to the hero with
    `ShowPath( true )` when no movement points are available this turn, and
    naturally leaves the red remainder after partially executing the green
    prefix. The retained path is persisted in world state, recalculated by
    `Kingdom::ActionBeforeTurn()` next day, and shown with `ICN::ROUTERED` for
    steps beyond the hero's remaining movement points.
- Headless battle victory cleanup:
  - `runActionObjectFadeOutAnimation()` now removes the actual map object when
    running headless instead of relying on the UI fade animation destructor.
    This fixes remote/host headless battle resolution leaving defeated
    overworld monsters on the map, which previously crashed when a hero walked
    onto the stale monster tile.
- Added headless tests:
  - `simultaneous.next_turn_path_planning`: verifies selecting and resolving a
    route with zero movement points keeps an all-red visible path, survives
    serialize/deserialize, becomes executable next day, and preserves the red
    remainder after partially executing a multi-turn path.
  - `state.network.remote_battle_monster_removed`: resolves a remote player's
    battle against an overworld monster through `HostGameSession`, verifies the
    battle and victory, checks the monster object and metadata are cleared, and
    then moves the hero onto the cleared tile.
- Verification: default Make build 74 passed, 0 failed; GNS-enabled CMake build
  76 passed, 0 failed.

## Preserve camera across battles/turns and animate streamed AI movement

- Camera preservation:
  - Added `Interface::AdventureMap::ResetFocusKeepingCamera()` which restores
    focus/UI state without changing the adventure map's center.
  - Network host/client update loops and live-move refresh paths now use it so
    authoritative updates and remote battle completion no longer jump the
    camera to the first hero or castle.
  - Network `HumanTurn()` retains the existing selected hero/castle focus and
    camera center across turn boundaries instead of resetting to the first hero.
- Animated AI movement streaming:
  - AI hero tile steps now broadcast a single-step `LiveMoveStart` event on the
    same reliable channel before the matching authoritative `WorldState`
    snapshot, so clients receive and defer the snapshot until the movement
    animation is played.
  - The host filters AI step events to steps visible to at least one human
    player and forces a matching snapshot for each animated step; hidden
    movement continues using throttled snapshots.
  - Previews for AI-controlled heroes skip `SetFocus` and the AI movement hook
    via `Heroes::SetMove( true, false )`, skip AI planner/action side effects,
    use AI animation delays/speed, and follow the moving visible bot without
    changing local player focus/UI.
  - `ClientGameSession::applyWorldStatePayload()` now clears stale changed-AI
    hero tracking before detecting the next snapshot's changed hero.
- Added headless test:
  - `state.network.ai_move_animation_stream`: verifies visible AI step
    `LiveMoveStart` payload fields, deferred matching snapshot application,
    changed AI hero detection, and clearing stale AI hero tracking on a
    subsequent unchanged snapshot.
- Verification: default Make build 75 passed, 0 failed; GNS-enabled CMake build
  77 passed, 0 failed.

## Host shutdown notification

- Protocol version 12 adds `MessageType::HostShutdown`.
  - `HostSession::shutdown()` now sends a `HostShutdown` message on the
    reliable control channel to every connected peer before shutting down the
    transport. `HostSession` destruction also performs this shutdown, so
    normal host exit returns are covered as well as explicit lobby shutdowns.
  - `ClientSession` handles `HostShutdown` before handshake completion as well
    as during gameplay, emits `SessionEventType::HostShutdown`, and disconnects
    from the host.
  - `ClientGameSession` tracks `isHostShutdown()`, resets session state, and
    keeps the flag available for UI messaging.
  - Client lobby and in-game network paths show "The host has closed the game."
    and return to the main menu instead of remaining on a stale waiting screen.
- Added headless test:
  - `state.network.host_shutdown_message`: verifies destroying the host session
    delivers the explicit shutdown notice to a client and that the notice
    remains reported after subsequent transport disconnect processing.
- Verification: default Make build 76 passed, 0 failed; GNS-enabled CMake build
  78 passed, 0 failed.

## Sleep-aware network camera follow

- Network movement animations no longer pull the camera while the local player
  is actively taking their turn. Own hero movements still center normally.
- When the local player is sleeping (after submitting orders/waiting through
  resolution and AI turns), the camera may follow the first visible remote/AI
  movement. A new `ClientGameSession` boolean tracks whether the camera has
  moved after sleeping (`hasCameraMovedAfterSleep()`), and it is reset whenever
  the next `TurnStart` arrives.
- Once that boolean is set, further streamed movement during the same sleep
  period is animated without moving the camera again, until the next turn
  starts. The host tracks equivalent waiting/camera state for remote live-move
  playback.
- Movement preview resolution accepts an `allowCameraMovement` flag so remote
  animations can run without changing focus or shifting the adventure camera.
- Added headless test:
  - `state.network.camera_sleep_state`: verifies camera movement is only
    recorded while sleeping and that the boolean resets on the next turn start.
- Verification: default Make build 77 passed, 0 failed; GNS-enabled CMake build
  79 passed, 0 failed.

## Client focus retention, latest-state restore and manual battle settings

- Remote clients now start focused on the local player's first available hero or
  castle instead of inheriting a host/default view. The initial current color,
  fog directions and focus are initialized before the first game screen render.
- `ClientGameSession::applyWorldStatePayload()` preserves the local player's
  selected hero/castle focus and current color across authoritative world
  snapshots, so host snapshots no longer reset the remote player's selection or
  make the host's focus bleed into the client view.
- Client order collection now restores the latest applied authoritative world
  snapshot when ending the turn instead of the stale turn-start snapshot. This
  keeps authoritative live-move updates received during the turn and only
  discards local preview mutations.
- Manual battle handling fixes:
  - The host captures the local player's manual/auto battle setting before the
    per-player resolution loop mutates `Settings::BattleAutoResolve`, avoiding
    mixed-setting color-order bugs.
  - Clients publish `BattleSettings` on lobby start and every turn start as
    well as before orders/live moves, keeping the host's per-player manual
    battle state synchronized.
  - Added a test confirming a remote manual battle emits an interactive battle
    request for the correct player.
- Added/extended headless tests:
  - `state.network.client_focus_and_battle_settings`: verifies local focus and
    current color survive host snapshots, latest authoritative state is restored
    on sleep without losing host updates, and battle settings reach the host.
  - `state.network.remote_manual_battle_request`: verifies a remote manual
    battle requests interactive play from the owning client.
- Verification: default Make build 79 passed, 0 failed; GNS-enabled CMake build
  81 passed, 0 failed.

## Sleep camera panning and spectator quick combat

- Waiting-state camera movement:
  - Added `GameArea::processCameraMovementEvents()` to process map drag
    panning and inertia during network waiting screens without triggering map
    clicks or hero/castle interactions.
  - Manual camera movement while waiting/sleeping now marks the local player's
    camera-moved-after-sleep boolean (and the host equivalent), so automatic
    movement-follow stops instead of fighting the player's view.
  - `ClientGameSession::shouldFollowCamera()` centralizes the rule: own hero
    moves may always move the camera, while remote/AI movement follows only
    when sleeping and the sleep camera-moved boolean is still false.
- Spectator quick combat:
  - Quick combat commands are now applied by spectator replay sessions instead
    of being ignored. Applying quick combat closes the spectator battle
    interface and fast-forwards remaining recorded entries headlessly, matching
    the original player's quick resolution.
  - Added `Battle::SpectatorSession::isQuickCombatResolved()` (backed by
    `Battle::Arena`) for verification.
  - Spectator sessions always enable spectator mode so headless verification
    follows the same UI-command handling as interactive playback.
- Added/extended headless tests:
  - `state.battle.spectator_quick_combat`: verifies a spectator fast-forwards
    after a recorded quick-combat command and finishes with the same result.
  - `state.network.camera_sleep_state`: verifies camera-follow is allowed only
    while sleeping, is disabled after camera movement, and resets next turn.
- Verification: default Make build 80 passed, 0 failed; GNS-enabled CMake build
  82 passed, 0 failed.

## Remote resolution dialogs, headless sounds and Hut actions

- Remote resolution dialogs:
  - Protocol version 13 adds `DecisionRequest` / `DecisionResponse`.
  - The host installs a `ResolutionDialogRequesterScope` while resolving remote
    player orders. Standard message/choice dialogs (including Hut of the Magi,
    Witch's Hut and joinable monster huts) are forwarded to the owning remote
    client, shown there, and the selected button result is returned to the
    host resolution.
  - The host preserves interactive UI for local player order resolution instead
    of forcing headless mode when only auto-resolve battle mode is enabled.
- Host audio:
  - `AudioManager` sound, asynchronous sound, loop sound and music playback are
    suppressed while `Game::isHeadlessMode()` is active, preventing remote
    player's invisible/far-away actions and resolution previews from playing
    sounds or music on the host.
- Hut of the Magi:
  - Added a headless path that clears Eye of Magi fog directly without touching
    host UI/camera or running the interactive animation loop.
- Added headless test:
  - `state.network.remote_resolution_dialog`: verifies a remote Hut of the Magi
    action sends a decision request to the owning client, receives its response,
    and completes resolution.
- Verification: default Make build 81 passed, 0 failed; GNS-enabled CMake build
  83 passed, 0 failed.

## Resolution icon assertion fix

- `Interface::IconsPanel::resetIcons()` now skips UI work in headless mode.
- Network host resolution now sets `Settings::CurrentColor()` to the player
  whose orders are being resolved and restores the previous color on exit, so
  host-local dialog/action UI always has a valid current player after restoring
  the turn-start state.
- Verification: default Make build 81 passed, 0 failed; GNS-enabled CMake build
  83 passed, 0 failed.

## Persistent network connection fields

- Added persistent settings for the network connection form:
  - `network player name`
  - `network host address`
  - `network port`
- `Settings::Read()` and `Settings::getOptionsString()` load/save these values
  in `fheroes2.cfg`.
- Interactive host/client network prompts now prefill the saved values and save
  changes for the next connection attempt. CLI launch options still override
  saved values without overwriting them.
- Added headless test:
  - `state.network.connection_fields_persistence`: verifies the three fields
    serialize into the configuration string and retain their values.
- Verification: default Make build 82 passed, 0 failed; GNS-enabled CMake build
  84 passed, 0 failed.

## Forward custom resolution dialogs to remote players

- Protocol version 14 extends `DecisionRequest` / `DecisionResponse` to carry
  `ResolutionPrompt` descriptors and a list of `DecisionOrder` results.
- Standard text dialogs and custom dialogs now share the same forwarding path:
  count selection, treasure chest gold/experience choice, arena skill choice,
  level-up skill choice, monster recruitment, marketplace trading and hero
  meeting interactions are shown on the owning client and their recorded
  decisions are applied authoritatively on the host.
- Intermediate host world snapshots are included with remote dialog requests so
  the owning client sees the same funds, heroes and object state while making
  choices.
- Informational and custom dialogs are no longer suppressed during interactive
  local resolution; only headless resolution auto-answers them.
- `ArmyJoinWithCost` now forwards its header and body text to remote players.
- Added headless tests:
  - `state.network.resolution_decision_codec`: request/response payload
    round-trip and malformed/truncated/trailing-byte rejection.
  - `state.network.remote_custom_resolution_dialog`: remote Arena skill choice
    is forwarded to the client and applied to the authoritative hero.
- Verification: default Make build 84 passed, 0 failed; GNS-enabled CMake build
  86 passed, 0 failed.

## Headless action UI guards and text-input forwarding

- Guarded headless order resolution against UI side effects in hero actions:
  - victory/defeat radar updates, status/icon resets, render calls and radar
    camera updates are skipped in headless mode;
  - castle dialogs, puzzle-map dialogs and Oracle/Thieves Guild dialogs are not
    opened on the host during authoritative headless resolution;
  - `Heroes::FadeOut()` / `FadeIn()` complete immediately without event loops
    in headless mode.
- Added `TextInput` resolution prompts and decisions so Sphinx riddles are shown
  on the owning remote client instead of running a local input dialog on the
  host. Obelisk puzzle maps and Oracle information are also requested on the
  owning client.
- Protocol version 15 and resolution-decision format version 3 carry the new
  text-input metadata.
- Added headless tests:
  - `state.decision.text_input_forwarding`: forwarded text input applies the
    remote answer and records the decision.
  - `state.orders.headless_ui_guards`: fade animations and input dialogs stay
    headless without touching UI.
- Verification: default Make build 86 passed, 0 failed; GNS-enabled CMake build
  88 passed, 0 failed.

## Two-player manual network battles

- Replaced the single-client precomputed battle batch flow with host-driven
  turn-by-turn battle command exchange:
  - protocol version 16 adds `BattleTurnRequest` and `BattleTurnResponse`;
  - every manual remote battle participant receives `BattleInteractiveStart`
    and is asked for commands whenever one of their units is to act;
  - the host validates and applies each returned command batch and broadcasts
    the resulting trace entries to all clients;
  - remote clients mirror the authoritative battle trace through a new
    `Battle::InteractiveSession` and show their own battle UI when requested.
- Both human sides of a manual battle can now control their own units,
  including retreat, surrender, auto combat, auto-combat interruption and quick
  combat. AI fallback is used for auto-resolved or disconnected participants.
- Local host battle participants now see the battle UI and summary even when
  the active resolution color belongs to a remote player, via a narrowly scoped
  battle interface override that also allows battle audio.
- `Battle::Arena` now supports preparing a mirrored interactive turn and
  generating automatic turns for the client-side session.
- Added headless tests:
  - `state.battle.interactive_session_turns`: mirrors a recorded battle trace
    into a client session and collects actions for the requested unit turn.
  - `state.network.pvp_battle_turn_exchange`: verifies turn request/response
    codecs plus a host-authoritative PvP battle where the remote participant
    receives a turn request and retreats through a command batch.
- Verification: default Make build 88 passed, 0 failed; GNS-enabled CMake build
  90 passed, 0 failed.

## Animate submitted hero movement on waiting clients

- Added a `HeroMoveObserver` scope around non-interactive turn resolution so
  the host streams queued `MoveHero` orders to waiting clients:
  - before each resolved move the host broadcasts a `LiveMoveStart` event with
    the actual validated path and destination;
  - after each resolved move it broadcasts the matching authoritative snapshot;
  - waiting clients reuse the existing live-move animation path, preserving
    sleep camera follow, manual camera movement tracking and deferred snapshot
    ordering.
- Added headless test:
  - `state.network.submitted_move_animation_stream`: verifies queued host and
    remote hero movement events and deferred snapshots are delivered in order
    and update both heroes after being applied.
- Verification: default Make build 89 passed, 0 failed; GNS-enabled CMake build
  91 passed, 0 failed.

## Graceful GNS host shutdown delivery

- `GnsTransport::shutdown()` now flushes queued reliable data and closes
  connections with GameNetworkingSockets lingering enabled before tearing down
  the listen socket, poll group and GNS library.
- Shutdown actively runs GNS callbacks and waits (bounded) for pending reliable
  and unacknowledged data to drain, ensuring `HostShutdown` notifications reach
  connected clients on real network transports.
- Added GNS-only test:
  - `state.network.gns_host_shutdown_message`: verifies a connected client
    receives `HostShutdown` while the host shuts down its GNS transport.
- Verification: default Make build 89 passed, 0 failed; GNS-enabled CMake build
  92 passed, 0 failed.

## Remote reward dialog capture during order collection

- Fixed marketplace trade decisions shown on a remote client while it is still
  collecting orders (for example during a live move): `recordMarketplaceTradeOrder`
  now records a resolution `DecisionOrder` whenever a resolution dialog capture
  is active instead of appending to the local player's pending order list.
- Added regression tests:
  - `state.network.remote_reward_chest`: verifies a remote treasure-chest
    choice is applied on the host and delivered to the client in the final
    authoritative snapshot.
  - `state.decision.marketplace_during_order_collection`: verifies trades
    chosen while an order list is active are captured as resolution decisions.
- Verification: default Make build 91 passed, 0 failed; GNS-enabled CMake build
  94 passed, 0 failed.

## Rendezvous NAT traversal for network games

- Extended the optional GameNetworkingSockets transport with rendezvous/ICE
  P2P support:
  - `Endpoint` can carry a rendezvous room and optional STUN/TURN settings.
  - `GnsTransport` connects outbound to a TCP rendezvous server, registers as
    host or client, exchanges opaque GNS signaling messages with room peers,
    and creates P2P listen/connect sockets through GNS custom signaling.
  - A per-process random GNS identity is generated for P2P rendezvous.
  - STUN and TURN default to `<rendezvous-host>:3478`; authenticated TURN
    credentials can be configured. ICE hole punching is attempted first and
    GNS falls back to encrypted TURN relay traffic when direct NAT traversal
    is unavailable.
  - GNS graceful shutdown keeps polling the signaling channel while draining
    reliable data so final close signals can still be delivered.
- Added a Python rendezvous server:
  - `script/network/rendezvous_server.py` provides room-based TCP signaling,
    STUN binding, and TURN allocate/refresh/create-permission/send/data relay
    with optional long-term credential authentication.
- Added network configuration and CLI/UI support:
  - New `--network-relay <server[:port]>`, `--network-room <code>`,
    `--network-stun <servers>`, `--network-turn <server>`,
    `--network-turn-user <name>` and `--network-turn-password <pass>` options.
  - Interactive host/join asks whether to use a rendezvous server, then
    collects the server address and room code.
  - Host lobby shows the rendezvous server and room instead of the local IP
    and port in rendezvous mode.
  - Persisted `network relay server`, `network room`, STUN/TURN settings and
    TURN credentials in `fheroes2.cfg`.
  - Documented setup and usage in `docs/NETWORKING.md`.
- Verification:
  - default Make build: 91 passed, 0 failed.
  - GNS-enabled CMake build rebuilt with `ENABLE_ICE=ON`: 94 passed, 0 failed.
  - separate host/client transport probes over a local rendezvous server
    connected through ICE and exchanged reliable messages, including with
    TURN authentication enabled (server built without Python dependencies
    beyond the standard library).
  - STUN binding and TURN allocation/permission/relay exchange verified
    against the bundled server script.

## Lobby connection diagnostics and failure reporting

- Added transport connection diagnostics:
  - `Transport` can report direct vs relayed peer paths, remote address,
    and auxiliary service state (rendezvous signaling connection).
  - GNS transport maps `k_nSteamNetworkConnectionInfoFlags_Relayed` to
    `Relayed`, direct UDP connections to `Direct`, and exposes rendezvous
    signaling connection/error state.
  - Transport `ConnectionFailed` events carry human-readable reasons for
    connection timeouts, NAT traversal failures, refused/unreachable relay
    servers, and dropped connections.
  - Session and lobby layers propagate connection failure state and route
    diagnostics to the UI.
  - Deferred connection cleanup in GNS keeps receive queues drainable before
    closing failed connections, and graceful shutdown keeps running callbacks
    briefly so reliable close notifications are sent reliably.
- Updated lobby UI:
  - Host and client lobbies show server/room or direct host details.
  - Host lobby adds a per-player connection column (`Local`, `Direct`,
    `Relayed`).
  - Client lobby status shows direct/relayed connection state and clear
    rendezvous-server errors.
  - Failed joins show a `Connection Failed` dialog with the failure reason
    instead of remaining stuck on `Connecting to host...`.
- Added headless tests:
  - `state.network.connection_diagnostics`: exercises connection failure
    propagation, failure reason, service status, and cleanup.
  - Extended loopback, lobby, and GNS smoke tests to verify direct route
    diagnostics and lobby slot/player route reporting.
- Verification:
  - default Make build: 92 passed, 0 failed.
  - GNS ICE-enabled CMake build: 95 passed, 0 failed.
  - repeated network-filter runs confirmed shutdown notification delivery
    stability after the deferred close/linger fix.

## Automatic UPnP IGD and NAT-PMP port mapping for direct hosts

- Added `network/port_mapping.h/.cpp`:
  - UPnP IGD discovery via SSDP multicast M-SEARCH, device description
    parsing for `WANIPConnection`/`WANPPPConnection` services, SOAP
    `AddPortMapping`/`GetExternalIPAddress`/`DeletePortMapping` actions, and
    relative `controlURL` resolution.
  - NAT-PMP external address request, UDP port mapping request, response
    parsing, default gateway discovery (Linux `/proc/net/route`, macOS/BSD
    `route`, Windows `GetBestRoute`), and delete request cleanup.
  - Tries UPnP first and falls back to NAT-PMP; stores mapping cleanup details
    and restores the router on `unmap()` or destruction.
- Integrated automatic port mapping into direct host startup:
  - Endpoint carries an `enablePortMapping` flag; `NetworkMenu` enables it for
    direct host mode only.
  - `GnsTransport` maps the listening UDP port after creating the direct listen
    socket and removes the mapping on shutdown.
  - `HostLobby` exposes the mapping result; host lobby displays `UPnP` or
    `NAT-PMP` on the port line, public IP when discovered, and a clear mapping
    error when neither method works.
  - Added Windows `ws2_32` linkage for the new socket code.
- Added headless protocol test:
  - `state.network.port_mapping_protocol`: verifies UPnP IGD XML parsing and
    URL resolution plus NAT-PMP request/response codecs and error handling.
  - Extended lobby test to verify loopback transports report no port mapping.
- Manually validated the full network code paths against local fake NAT-PMP
  and UPnP IGD servers, including mapping, external address reporting, and
  deletion on cleanup.
- Verification: default Make build 93 passed, 0 failed; GNS ICE-enabled CMake
  build 96 passed, 0 failed.

## Rendezvous server option to deny TURN relay mode

- Added `--disable-relay` (alias `--no-relay`) to
  `script/network/rendezvous_server.py`:
  - STUN binding and TCP room signaling remain available.
  - TURN `Allocate` requests are rejected with `403 Forbidden` and a
    `Relay mode disabled` error text; no relay allocations or relay sockets are
    created.
  - The server logs that only direct peer-to-peer ICE connections are allowed.
- Documented the flag and its effect in `docs/NETWORKING.md`.
- Fixed GNS transport message ordering when an incoming connection receives
  application data before its `Connected` callback is delivered: messages are
  buffered per peer and emitted immediately after the `Connected` event.
  This also keeps direct P2P connections working when TURN allocations are
  explicitly denied.
- Verification:
  - STUN binding succeeded and TURN `Allocate` returned error code `403` with
    `Relay mode disabled`.
  - Separate host/client GNS probes still connected directly and exchanged
    reliable messages against a server started with `--disable-relay`.
  - default Make build 93 passed, 0 failed; GNS ICE-enabled CMake build 96
    passed, 0 failed.

## Reconnect and resume in-progress network games

- Extended the network handshake with per-slot reconnect tokens:
  - Protocol version 17; `Hello`/`Welcome` carry a 64-bit reconnect token.
  - `HostSession` reserves a disconnected player's slot/color once the game
    is active and restores it when a client returns with the matching token.
  - `ClientSession` stores its endpoint and token and can reconnect using the
    same transport/session.
  - Game resume messages (`GameResume`) restore the client's game-started and
    order-request state without double-counting turn starts.
- Host game session keeps disconnected player state:
  - Tracks reserved disconnected players and preserves submitted orders.
  - `allPlayersJoined()` treats reserved players as accounted for so the host
    waits for reconnection instead of aborting the game.
  - On reconnect, sends `LobbyStart`, `GameResume`, an authoritative world
    snapshot, current turn status, and resumes pending interactive battle
    setup/trace entries.
  - Pending resolution-dialog requests and battle-turn requests are resent to
    the reconnected peer instead of falling back to AI or failing.
  - Preserves manual-battle settings and player names for disconnected players.
- Client automatically reconnects during gameplay:
  - Waiting/turn loops detect connection loss, show a reconnecting overlay, and
    retry the stored host/relay endpoint.
  - Resumed world state is restored, local preview orders are cleared, and
    pending order collection/battle/decision flows continue from authoritative
    state.
- Added headless tests:
  - `state.network.reconnect_resume`: disconnect/reconnect during order
    collection, resync world state and order request, submit orders, resolve
    turn.
  - `state.network.reconnect_pending_decision`: disconnect while a remote
    resolution dialog is pending; resend and apply the response after resume.
  - `state.network.reconnect_interactive_battle`: disconnect during a manual
    PvP battle turn request; resend battle setup/trace/turn request, receive
    retreat batch, and finish the battle.
  - Extended `state.network.protocol_session` with reconnect token codec checks
    and truncated payload rejection.
  - Added `LoopbackNetwork::simulateNetworkDrop()` for bidirectional headless
    disconnect simulation.
- Verification: default Make build 96 passed, 0 failed; GNS ICE-enabled CMake
  build 99 passed, 0 failed.

## Save and autosave when a network player disconnects

- Host network waiting screens now accept Save Game and Quick Save hotkeys
  while no resolution, dialog decision or battle turn is in progress.
- `HostGameSession` reports save-safe state (`canSaveGameState()`) and records
  when an active-game player disconnects (`consumePlayerDisconnectedFlag()`).
- The host automatically calls `Game::AutoSave()` when a player disconnects
  during order collection or after turn resolution. If a disconnect happens
  during resolution or an interactive battle, the flag remains pending until
  the host returns to a consistent state and then triggers the autosave.
- Added `state.network.disconnect_save` headless test: disconnecting an active
  client marks the host state as save-safe, consumes the disconnect flag once,
  saves a network `.savm` file, restores it through `LoadNetworkSave()`, and
  verifies that world state and both human player slots are preserved.
- Verification: default Make build 97 passed, 0 failed; GNS ICE-enabled CMake
  build 100 passed, 0 failed.

## Host-loss recovery

- Clients preserve their last applied host-authoritative world snapshot across
  host shutdown, disconnect and connection-failure events.
- Added `Game::GetNetworkRecoverySavePath()` / `Game::SaveNetworkRecoveryCopy()`
  to write `NETWORK_RECOVERY.savm` without changing the last manual save name.
  Clients refresh this recovery save at the start of each turn and when the host
  is lost.
- Host shutdown or cancelling reconnect (ESC) now saves the latest authoritative
  snapshot and offers to host a recovered network game. The recovered host
  reuses the previous endpoint details (direct port or rendezvous server/room)
  and opens the network lobby from the recovery save.
- Added `Game::configureNetworkRecoveryHost()` to schedule the recovered host
  lobby through the existing network launch flow.
- `HostSession` can accept unknown reconnect tokens as fresh joins for
  recovered/loaded host sessions, allowing clients still reconnecting with old
  tokens to join the new host lobby. Reconnecting clients automatically mark
  themselves ready when they land in a recovered lobby.
- Added `state.network.host_loss_recovery` headless test: host shutdown preserves
  the client's recoverable snapshot, writes/loads the recovery save, starts a
  recovered host lobby with a stale-token reconnecting client, and resumes turns.
- Verification: default Make build 98 passed, 0 failed; GNS ICE-enabled CMake
  build 101 passed, 0 failed.

## Local validation for real-network transport paths

- Added `Endpoint::relayOnly` and GNS transport support for restricting ICE
  candidates to TURN relay, allowing local validation of the relayed path
  through the bundled rendezvous/STUN/TURN server.
- Added environment-gated headless tests (no external peer required):
  - `state.network.gns_rendezvous_direct`: host/client GNS ICE connection over
    a rendezvous room with direct path and message exchange.
  - `state.network.gns_rendezvous_relay`: forced TURN relay connection with
    authenticated allocation, relayed path diagnostics, and message exchange.
  - `state.network.gns_rendezvous_disabled_relay`: forced relay does not
    connect when the server runs with `--disable-relay`.
  - `state.network.gns_rendezvous_outage`: active direct connection continues
    while the signaling server is stopped; signaling reconnects after restart.
  - `state.network.port_mapping_local_router`: real `PortMapper` UPnP and
    NAT-PMP mapping/unmapping against fake local routers.
- Added `script/network/validate_local.py`:
  - starts the bundled rendezvous server with and without `--disable-relay`;
  - checks room signaling, STUN binding, TURN auth/allocation/refresh and
    `--disable-relay` 403 rejection directly;
  - starts fake UPnP/NAT-PMP routers and verifies add/delete requests;
  - runs all local GNS tests, including stopping/restarting the rendezvous
    server during an active connection for the outage test.
- Verified locally on macOS: script passed all checks; default Make build 99
  passed, 0 failed; GNS ICE-enabled CMake build 106 passed, 0 failed.

## Compress large network payloads

- Protocol version bumped to 18; protocol envelope now carries a flags byte
  and uncompressed-size field.
- Payloads >= 4 KiB are compressed with zlib level 1 in
  `serializeProtocolMessage()` when the compressed result is smaller; otherwise
  the original payload is sent. This transparently covers `WorldState`, live
  world updates, reconnect snapshots, and resolution prompts carrying world
  state. Small control/order/battle messages remain uncompressed.
- `deserializeProtocolMessage()` validates flags, compressed/decompressed size
  limits, and exact decompressed size before accepting a payload.
- Added `Compression::zipDataWithLevel()` and tightened the destination-buffer
  `Compression::unzipData()` overload to require the exact documented output
  size.
- Added `state.network.stream_compression` test: serializes a real map world
  state, verifies compressed envelope round-trip and size reduction, rejects
  corrupted/truncated/mismatched compressed payloads, and verifies fallback for
  incompressible data. Extended protocol envelope malformed-header tests for
  the new flags/uncompressed-size fields.
- Verification: default Make build 100 passed, 0 failed; GNS ICE-enabled CMake
  build 107 passed, 0 failed; local validation script passed.

## Reconnect lifecycle controls

- Host-side controls for disconnected players:
  - Host waiting overlays show a disconnected-player hint.
  - Pressing ESC opens a dialog to KEEP WAITING, REPLACE WITH AI, or END GAME.
  - Replacing with AI preserves slot/color indexing for other clients, changes
    the player's control to AI, revokes their reserved reconnect token, stops
    waiting for their orders/decisions/manual battle turns, and reapplies AI
    control across turn-start snapshot restores.
  - Hosts can request ending the game from the dialog; resolution/wait loops
    abort cleanly back to the main menu.
  - Disconnect autosave now shows a short `Game auto-saved.` notice in the host
    waiting overlay.
- Persistent reconnect tokens:
  - `Settings` persists network reconnect token/endpoint/room/player name in
    `fheroes2.cfg`.
  - Clients save the token on successful join (except headless tests), clear it
    on normal shutdown/host shutdown/rejection, and reload it when rejoining
    the same endpoint and player name after a process restart.
  - Expired reconnect tokens now automatically fall back to a fresh join.
  - `HostSession::revokeReservedSlot()` discards reserved tokens for dropped
    players.
- Added `state.network.host_replace_disconnected_ai` test covering disconnect,
  AI replacement, token revocation, rejection of the old client token, turn
  resolution with the AI-controlled slot, and host end-game request handling.
  Extended connection field persistence checks for reconnect token fields.
- Verification: default Make build 101 passed, 0 failed; GNS ICE-enabled CMake
  build 108 passed, 0 failed; local validation script passed.

## Polish: spectator reconnect and save hardening

- Spectator reconnect/resume:
  - `BattleSpectatorStream` can reset and can start a new battle after a
    finished one.
  - `ClientGameSession` resets playback streams on join/disconnect/failure/host
    shutdown so a reconnecting spectator gets fresh state.
  - Reconnecting spectators during an active battle receive `BattleView`, the
    battle `Setup` event, and all recorded trace entries from the host.
  - Host battle trace entries are retained for all active battles, not only
    interactive battles.
  - Non-playback spectators no longer create an extra local battle playback
    stream.
- Save/autosave hardening:
  - `Game::Save()` writes to a temporary file and replaces the destination only
    after the complete compressed save succeeds.
  - `Game::AutoSave()` keeps the previous autosave as `AUTOSAVE_PREVIOUS` and
    swaps in the new autosave atomically via a staging file.
- Tests:
  - Added `state.network.spectator_reconnect` for spectator reconnect,
    authoritative state resync, and continued live world updates.
  - Extended `state.network.reconnect_interactive_battle` with a spectator that
    disconnects during a manual battle and receives setup/trace replay through
    result on reconnect.
  - Added `state.network.autosave_rotation` verifying previous autosave rotation.
- Verification: default Make build 103 passed, 0 failed; GNS ICE-enabled CMake
  build 110 passed, 0 failed; local validation script passed.

## Rejoin UX for interrupted network games

- Added startup rejoin prompt:
  - On launch with a stored reconnect session, fheroes2 shows a dialog to
    resume the last network game with the saved player name, room/server or
    direct address.
  - YES queues a join using the stored endpoint and reconnect token; NO clears
    the stored session from `fheroes2.cfg`.
- Persisted reconnect session now also stores STUN/TURN endpoint settings and
  spectator mode so relayed and spectator sessions can resume correctly.
- Reconnect tokens are persisted only after `LobbyStart`/`GameResume` confirms
  an active game, avoiding stale tokens from interrupted lobby joins.
- `Game::configureNetworkRejoinFromSession()` builds the join launch options
  from the stored session; `hasStoredNetworkReconnectSession()` and
  `clearStoredNetworkReconnectSession()` expose session lifecycle.
- Improved empty-rejection messages in client lobby and in-game reconnect
  dialogs.
- Extended `state.network.connection_fields_persistence` to cover the new
  session fields and rejoin configuration helpers.
- Verification: default Make build 103 passed, 0 failed; GNS ICE-enabled CMake
  build 110 passed, 0 failed; local validation script passed.

## Automatic player bot

- Added headless `--bot-play [map]` runner with `--bot-days`, `--bot-players`, and `--bot-seed` options.
- Human-controlled colors collect legal orders through `collectHeroMoveOrder` using only tile visibility
  available to the player; decisions are answered through the normal `ResolutionPrompt` path, and human battles
  submit commands through `Battle::CommandProvider`.
- Added deterministic bot tests:
  - `state.bot.playtest_deterministic` runs the same seed twice and checks matching order/prompt/battle counts
    and final state hash.
  - `state.network.bot_loopback` runs host and client bot orders through a loopback session, forwards remote
    resolution prompts to the client bot, drains pending live moves and deferred world updates, and verifies
    authoritative state delivery.
- Headless game-over handling now suppresses victory/defeat dialogs, videos, and audio calls so bot runs can end
  naturally without a display.
- Verification: GNS ICE-enabled CMake build 112 passed, 0 failed.

## State hash reports and resync

- Protocol version bumped to 19; added `StateHashReport` message plus codecs for wrapped `WorldStateMessage`
  (revision, state hash, full-resync flag, snapshot) and `StateHashReport` (revision, state hash, day).
- Added `Game::HashAuthoritativeWorldState()` which excludes local presentation state (current player and per-player
  focus) so host and client hashes are comparable.
- Clients compute their canonical state hash after applying each authoritative snapshot and report it to the host.
  Host keeps per-peer expected revision/hash, counts matches/mismatches, logs mismatches, and ignores stale reports.
- Host-driven in-session resync:
  - A mismatch triggers a unicast full-resync snapshot for that peer; pending decision/battle-turn requests are
    re-armed so the host can resend them after recovery.
  - While resyncing, the client blocks orders, live moves, decisions, battle commands, and battle settings, clears
    pending live-move previews and deferred snapshots, applies the snapshot, and reports the new hash.
  - After three consecutive mismatches the host records a failure and disconnects the peer through the existing
    reconnect/reserved-slot path.
- Added `HostSession::disconnectPeer()` to synthesize the normal disconnected event when resync recovery fails.
- Added `state.network.state_hash_resync` covering initial hash matches, forced client corruption, resync recovery,
  and repeated corruption leading to disconnect. Extended `state.network.game_messages` codec round-trip and
  malformed-input checks.
- Verification: GNS ICE-enabled CMake build 113 passed, 0 failed.

## Multi-process network bot runner

- Added headless network bot processes:
  - `--bot-host <map>` hosts a real GNS game, plays the local bot color, waits for remote orders, drives AI
    colors, and waits for every joined client to verify the latest authoritative state hash each day.
  - `--bot-join <host[:port]>` joins a host, handles lobby ready/start, answers forwarded resolution prompts,
    drains live-move snapshots, submits bot orders for each `TurnStart`, and reports state hashes.
  - Both accept `--bot-days`, `--bot-seed`, `--bot-port`, `--bot-name`, `--bot-timeout`, and host
    `--bot-players`.
- Host waits for `HostGameSession::allPeersHashVerified()` at turn boundaries; clients fail if their local
  state hash diverges. Host logs and fails the run after any mismatch or resync failure.
- Added `script/network/run_bot_players.py` to launch one host and N-1 clients over localhost, collect logs,
  enforce exit codes, and verify all processes report the same final state hash.
- Verified locally with two separate GNS processes on `maps/7_deserts.fh2m`: both exited successfully with
  matching final state hash and zero hash mismatches.
- Verification: default Make build 106 passed, 0 failed; GNS ICE-enabled CMake build 113 passed, 0 failed;
  `run_bot_players.py --players 2 --days 3` passed with matching host/client hashes.

## Network bot game-over resolution

- `HostGameSession::resolveTurn()` now distinguishes an authoritative resolution
  that ended the game from a real protocol/order failure. If `ResolveTurnOrders`
  returns a game-over mode, the host still broadcasts the resolution result and
  final world state, records `lastResolutionEndedGame()`, and returns failure to
  preserve existing host-loop control flow.
- The multi-process bot host treats that condition as a completed game, waits
  for clients to verify the final state hash, shuts down cleanly, and exits
  successfully instead of reporting resolution failure.
- Verified locally with separate GNS processes on real maps:
  - 3 players, `maps/Good,_Bad,_Magne.fh2m`, 2 days, game ended naturally:
    host and both clients exited 0 with matching hash `18369026275723377918`.
  - 4 players, `maps/4_dimensions.fh2m`, 1 day:
    all four exited 0 with matching hash `16784759657355305299`.
- Verification: default Make build 106 passed, 0 failed; GNS ICE-enabled CMake
  build 113 passed, 0 failed.

## Bot fault injection, resync edge cases, management orders and CI

- Bot client fault injection:
  - Added `ClientSession::dropConnection()` / `ClientGameSession::dropConnectionForReconnect()` and automatic bot
    client reconnect with preserved endpoint/token and host-reserved slot.
  - `--bot-drop-turn <n>` drops before submitting orders on turn `n`; the host's `GameResume` triggers order
    resubmission after reconnect.
  - `--bot-drop-decision` drops before answering the first forwarded resolution prompt; the host resends the prompt
    after reconnecting.
  - `run_bot_players.py` exposes `--drop-turn` and `--drop-decision` and accepts both fault paths.
- Resync edge coverage:
  - Added `state.network.state_hash_resync_pending_decision` covering forced mismatch followed by host resync and
    completion of a pending arena prompt.
  - Added `state.network.state_hash_resync_spectator` covering spectator hash reporting, mismatch resync, and final
    verification.
- Expanded bot orders:
  - Bots now also record legal castle building and monster recruitment orders through the same order types used by
    the adventure map UI, without mutating the world during order collection.
  - Added `state.bot.management_orders`.
  - Added stall detection to local bot playtests when a completed day produces no authoritative state change.
- CI/test automation:
  - Make and CMake workflows run headless order tests and a local bot game after builds on Linux/macOS.
  - Added a Linux GNS CI job that builds pinned GameNetworkingSockets with `script/network/install_gns.sh`, then runs
    headless tests, multi-process bot games, drop-turn reconnect, and drop-decision reconnect.
  - Added a Windows CMake networking job using vcpkg `gamenetworkingsockets` with warnings-as-errors and headless tests.
- Verification: debug GNS build 116 passed, 0 failed; default Make build 109 passed, 0 failed; local `run_bot_players.py`
  checks passed for normal, drop-turn, and drop-decision runs.

## Bot PvP-only manual battles

- Added `HostGameSession::setManualPvpBattlesOnly()` for bot hosts.
- In PvP-only mode, a battle is interactive/manual only when both attacker and defender colors are human-controlled
  players and at least one is the active resolving color. Human-vs-AI and human-vs-neutral battles stay auto-resolved.
- When interactive, both human participants are marked as manual battle colors so remote bot clients receive
  `BattleInteractiveStart` and per-turn requests; bot clients drive the interactive session headlessly.
- Bot host enables this policy automatically; bot clients process pending interactive battle turns during their
  normal pump loop.
- Added `state.network.bot_manual_pvp_policy` covering a human-vs-human battle (interactive requested and completed)
  and a human-vs-neutral monster battle (auto-resolved, no interactive request).
- Verification: debug GNS build 117 passed, 0 failed; default Make build 110 passed, 0 failed.

## macOS share bundle SDL3 runtime fix

- Homebrew's SDL2 is `sdl2-compat`, which dynamically loads SDL3 at runtime; because that is a `dlopen()`
  dependency, `dylibbundler` did not copy it and the shared app bundle aborted at startup on a clean machine.
- `script/macos/create_share_bundle.sh` now detects the `sdl2-compat` SDL2 runtime and bundles `libSDL3.dylib`
  inside `fheroes2.app/Contents/libs` with a bundle-relative install name before signing.
- Rebuilt and verified the arm64 share ZIP: extracted app passes strict codesign verification, contains 120 bundled
  libraries plus SDL3, has no `/opt/homebrew` or `/usr/local` runtime references, passes all 117 headless order tests,
  and runs a two-process GNS bot game with matching final state hashes.

## Network path refresh, remote battle summaries and allied host battle viewing

- Planned hero move paths are now validated against the hero's current position and refreshed after authoritative
  world-state updates during network order collection. Stale preview arrows no longer remain anchored at a previous
  tile after a live move (for example when a hero stops because it cannot walk any further).
- Network clients now collect completed battle traces for their own auto-resolved battles from the host's streamed
  `BattleEvent` setup/entry/result frames and show the normal battle summary dialog via
  `Battle::ShowBattleSummary()`. Interactive manual battles remain owned by `Battle::InteractiveSession` and do not
  produce a duplicate summary.
- Removed the host's temporary `BattleSpectatorStream` arena during allied remote battles. Creating it inside
  `Battle::Loader`'s setup callback collided with the global `Battle::Arena` singleton and triggered
  `assert( arena == nullptr )`; the host now watches the authoritative Arena through the normal battle interface
  when running with a UI.
- Added regression tests:
  - `state.orders.planned_path_refresh`: verifies stale planned paths are re-anchored after an authoritative move and
    removed once the hero reaches the destination.
  - `state.network.remote_battle_monster_removed`: also verifies the remote client receives the auto-resolved battle
    trace/result and safely replays it for the summary.
  - `state.network.host_ally_battle_watch`: verifies a host allied to a remote manual battle participant no longer
    creates a nested Arena.
  - `state.network.pvp_battle_turn_exchange`: confirms interactive manual battles do not queue duplicate summaries.
- Verification: GNS debug build 119 passed, 0 failed; default Make build 112 passed, 0 failed.

## macOS Retina HiDPI rendering

- Enabled `SDL_WINDOW_ALLOW_HIGHDPI` for desktop macOS windows so SDL creates a native-resolution drawable instead of a
  point-resolution backing surface upscaled by the window server. The renderer still scales the logical game image using
  the selected screen scaling filter, and SDL maps mouse events back to logical coordinates.
- Added `NSHighResolutionCapable` to the macOS `Info.plist` template used by both CMake and Make app bundles.
- Verified on Retina hardware with an SDL probe that a 1280x800 window produces a 2560x1600 drawable surface and that
  logical mouse coordinates remain correct. Rebuilt `fheroes2.app` contains `NSHighResolutionCapable = true`.
- Verification: GNS debug build 119 passed, 0 failed; default Make build 112 passed, 0 failed.

## Network host live-move action dialogs

- Fixed local network host live moves forcing headless mode when battle auto-resolve was enabled.
  That silently auto-answered map-object dialogs (for example Hut of the Magi); the local host now keeps
  interactive UI for its own live moves while still honoring its battle auto-resolve setting. Remote clients
  continue to receive forwarded resolution dialogs from the host.
- Added `state.orders.move_into_action_triggers` verifying a `MoveHero` order into a Hut of the Magi tile
  executes the action and marks the object visited.
- Verification: default Make build 113 passed, 0 failed; GNS debug build 120 passed, 0 failed.

## Network movement button starts queued paths

- Fixed the adventure-map hero movement button doing nothing during network order collection. Clicking the
  button now submits the focused hero's queued path as a host-authoritative live move, matching double-click
  behavior, while keeping other queued orders intact. The queued non-move prefix orders are sent and cleared
  exactly as in the double-click path.
- Fixed press-and-hold path reset on the movement button when the path is stored as an active move order rather
  than in `Heroes::GetPath()`.
- Verification: default Make build 113 passed, 0 failed; GNS debug build 120 passed, 0 failed.

## Preserve planned hero paths across turns

- Planned paths are no longer submitted and executed automatically when ending a turn. In network host/client
  order collection and sequential play, `MoveHero` path orders are retained as per-player planned paths and
  stripped from the end-of-turn order submission/resolution. Other queued orders still resolve normally.
- Planned paths are stored by the adventure-map UI, re-seeded at the start of the local player's next turn,
  refreshed against authoritative world updates, and cleared when confirmed or reset. Pressing the movement
  button on a later turn starts movement along the previous day's path.
- Recovered hero paths already stored on `Heroes::GetPath()` (for example partially executed plans or loaded
  saves) are converted into an active move order when starting movement, so the movement button works for them
  as well.
- Added stripping coverage to `state.orders.failure_paths`.
- Verification: default Make build 113 passed, 0 failed; GNS debug build 120 passed, 0 failed.

## Battle invalid-command freeze guard

- Fixed a freeze where an invalid AI/remote `ATTACK` command was rejected by `ApplyActionAttack` without advancing the
  acting unit's turn, causing `Battle::Arena::UnitTurn()` to regenerate and reject the same command indefinitely.
- Shared attack validation in `Battle::Arena::isValidAttackCommand()` is now used by both command execution and the AI
  melee planner. The planner skips invalid generated attacks instead of emitting them, and rejected commands mark the
  acting unit as skipped/moved so the unit turn loop cannot repeat forever.
- Extended the invalid-attack error log with attacker/defender names, cell positions, and unit moved state.
- Verification: default Make build 113 passed, 0 failed; GNS debug build 120 passed, 0 failed.

## Open-source GNS unsigned certificate fix

- Set `k_ESteamNetworkingConfig_IP_AllowWithoutAuth` to `2` for GameNetworkingSockets initialization.
  Open-source GNS builds have no certificate authority; value `1` still attempts authentication and fails
  connections with `Need a cert authority`, while value `2` directly permits unsigned local/network peers.
- Verification: default Make build 113 passed, 0 failed; GNS debug build 119 passed (the remaining
  `state.network.gns_smoke` test could not bind UDP port 24567 because another fheroes2 instance was running).

## Network regression batch: town previews, meetings, battles and live moves

- Persisted the rendezvous server address when switching a later connection to direct mode instead of clearing
  `network relay server` in `fheroes2.cfg`, and saved the entered network endpoints immediately.
- Preserved local order-collection previews across authoritative world-state updates. Host and client local
  management mutations (castle purchases, recruitment, army/artifact snapshots, marketplace trades, dismissals and
  similar recorded management orders) are re-applied after an authoritative refresh/broadcast so purchases made in a
  town or hero dialog no longer revert when a remote live move arrives.
- Reused existing Hero and Castle object identities when deserializing network world snapshots, so open town/hero
  dialogs keep valid pointers while authoritative state is updated underneath them.
- Kept network sessions pumping during modal UI event loops (town, hero and other dialogs) with a guarded
  `LocalEvent` pump callback, without running the callback in the main adventure loops or during resolution/battles.
  The host resolves remote live moves without the interactive input loop, so host input can no longer stop a remote
  hero mid-move.
- Sent `LiveMoveStart` on the same ordered control channel as `WorldState`, keeping move events and matching
  snapshots strictly ordered to eliminate one-tile ahead/rubber-banding artifacts while watching another player move.
- Allowed hero meeting movement: `prepareHeroMovePath()` permits the final step onto another hero of the same player
  while still blocking other occupied tiles.
- Fixed remote manual battles against NPCs: the host no longer forces battle auto-resolve for remote live moves, so
  allied hosts watch the battle UI, and the host suppresses the remote participant's post-battle summary/restart
  dialog while the owning client retains its battle result summary.
- Reset movement points to the default maximum whenever a retreated/surrendered hero is rehired.
- Fixed allied map visibility for right-click quick info and fog cursor checks by testing visibility against
  `Players::GetPlayerFriends()` instead of only the current player's color.
- Added regression tests:
  - `state.network.object_identity_preserved`
  - `state.network.host_local_preview_preserved`
  - `state.orders.hero_meeting_move`
  - `state.orders.hero_rehire_movement_points`
  - extended `state.network.live_move` to verify remote moves are not animated through the host input loop.
- Verification: default Make build 117 passed, 0 failed; GNS debug CMake build 124 passed, 0 failed; rebuilt
  `build/macos-share-arm64/fheroes2.app` (strict codesign valid) and
  `build/share/fheroes2-macos-arm64-1.1.18.zip` (SHA-256
  `1c159283f6ec4ea35ea8a52423160d1b059d9ef19c80712970aa3d1faee116c5`), which also passed all 124 headless tests.

## Network modal UI and waiting-state follow-up

- Host modal network pumping now processes only safe plain hero movements while a modal dialog is open. Moves along
  paths containing map objects, guarded tiles or interaction-triggering prefix orders are deferred until the dialog
  closes, preventing remote prompts/battles from replacing or corrupting the town/hero screen and avoiding nested
  "Waiting for Remote" wait loops inside modal UI.
- Restored smooth host-side animation for visible remote live moves. While the host animates a remote player's move,
  local input is locked from stopping the target hero early so the authoritative path still completes normally.
- While a client is in a modal dialog, pending remote resolution decisions are handled with the normal background-
  restoring dialogs, and local order-collection previews are preserved when the prompt world state is applied.
- Unified network wait-state rendering so camera movement, map animations and overlay updates remain responsive while
  waiting for another player or battle resolution, including the client battle-wait branch.
- Added `state.network.modal_live_move_deferred` verifying unsafe remote live moves stay queued during modal UI and
  resolve normally afterwards.
- Verification: default Make build 118 passed, 0 failed; GNS debug CMake build 125 passed, 0 failed; rebuilt
  `build/macos-share-arm64/fheroes2.app` (strict codesign valid) and
  `build/share/fheroes2-macos-arm64-1.1.18.zip` (SHA-256
  `e3bdc794450c35a89b5e625999d8f8a4f73e8f95c5872d894937b32046f0b72a`), which also passed all 125 headless tests.

## Network modal and animation automation

- Added headless modal-pump test hooks and coverage:
  - `state.network.modal_live_move_deferred` now drives the real modal network pump and verifies unsafe remote
    moves remain queued while a modal UI is open and resolve after the modal closes.
  - `state.network.host_local_preview_preserved` now drives the real modal network pump and verifies local preview
    mutations survive authoritative updates.
  - `state.network.modal_decision_pump` verifies a client modal UI resolves a forwarded host resolution prompt
    through the decision hook, completes the host wait loop, and preserves the modal order collection pointer.
  - `state.network.client_prompt_preview_preserved` verifies prompt world-state application preserves client local
    preview management orders.
  - `state.network.modal_battle_deferred` verifies an interactive battle request is buffered during modal UI and can
    be processed normally after the modal closes.
- Added `state.network.host_remote_move_input_locked` covering the host remote-live-move input lock and the shared
  input-stop decision helper, including a simulated host input interruption that would truncate the move if the lock
  were missing.
- Verification: default Make build 122 passed, 0 failed; rebuilt GNS app bundle
  `build/macos-share-arm64/fheroes2.app` passed all 129 tests and strict codesign verification; updated
  `build/share/fheroes2-macos-arm64-1.1.18.zip` (SHA-256
  `e203c7e8d9c2f180a47d16e32a764e969af8c0f6e49797cbbef433963cfdd305`).

## Bot live moves for one-person network testing

- Added `--bot-live-moves` and `--bot-live-delay-ms` to `--bot-join` so a headless remote bot can submit hero moves
  one at a time as host-authoritative live moves, while preserving queued management orders as the first live-move
  prefix. The bot host now processes pending live moves and broadcasts matching live-move start events while waiting
  for remote orders, allowing manually played UI clients to move live against a bot host.
- Exposed `--live-moves` and `--live-delay-ms` in `script/network/run_bot_players.py` and documented self-testing
  recipes for manual host UI vs remote bot and manual client UI vs bot host in `docs/NETWORKING.md`.
- Verification: default Make build 122 passed, 0 failed; `run_bot_players.py --live-moves --live-delay-ms 30`
  completed two GNS bot processes with matching state hash; rebuilt GNS app bundle passed all 129 tests with strict
  codesign valid, updated ZIP SHA-256 `082b226f50bbd07f9c201843dfbe6575efd7820aa3ecdd0acb84010444e5f653`.

## Network host CLI map lookup and map validation

- Fixed `--network-host` treating an existing map file as a save file when the map was not returned by the
  host-selection map scan (for example `maps/7_deserts.fh2m`, whose map metadata allows only one human player but which
  was filtered out by `getAllMapFileInfos( 2 )`). CLI map lookup now accepts direct map paths and scans maps without
  filtering by requested human count, then validates the required human slots with a clear error. Save lookup only
  treats known save extensions (`.sav`, `.savc`, `.savh`, `.savm`) as saves.
- Added `state.network.cli_options` regression coverage for CLI map lookup and updated network examples to
  `4_dimensions.fh2m`, which supports multiple human players.
- Verification: default Make build 122 passed, 0 failed; rebuilt GNS app bundle 129 passed, 0 failed with strict
  codesign valid; `run_bot_players.py` two-process check matched state hash; ZIP SHA-256
  `e986e2977427771812c99c3394e637f1c9bb08809e0db2af3e391351ce2f366e`.

## Incremental turn-order batch resolution

- `HostGameSession` now tracks completed `TurnOrders` batches in arrival order and applies each one immediately
  through `resolveReadyOrders()` instead of waiting for all human players to submit and resolving every batch only in
  the final `resolveTurn()` pass. Each applied batch broadcasts its `ResolutionResult` and updated authoritative world
  state, while preserving an active host order-collection preview during background application.
- Host waiting loops resolve ready batches as they arrive, and the host's active order-collection loop eagerly applies
  safe management/toggle-only batches while deferring hero actions and interactive resolutions until the end-of-turn
  wait or final pass. `resolveTurn()` skips already-applied colors.
- Added `state.network.eager_order_resolution` covering early host application before the remote player submits, safe
  background deferral for mixed management/hero-action batches, and final-pass completion without duplicate orders.
- Documentation describes the eager order-batch flow and its remaining day-end barrier.
- Verification: default Make build 123 passed, 0 failed; rebuilt GNS app bundle 130 passed, 0 failed with strict
  codesign valid; two-process live-move bot check matched state hash; ZIP SHA-256
  `42ed05e165310be927ed4d0e48dd33dbd433112aafd700ac7b18b08f02279c81`.

## Keep local order collection responsive while allies act

- Fixed local input stalling while an allied player was moving during the local order-collection phase. Remote live
  moves received by a host or client who is actively collecting orders now apply the authoritative world update
  immediately instead of replaying a blocking synchronous movement animation. Local-host and own-client moves still
  animate, and waiting/sleeping hosts and clients keep the smooth ally animation playback after ending their turn.
- Updated networking notes to describe the active-collection versus waiting/sleeping animation behavior.
- Verification: default Make build 123 passed, 0 failed. Rebuilt GNS app bundle passed 129 of 130 tests; the only
  failure was `state.network.gns_smoke` because a live `fheroes2 --network-host ... --network-port 24567` process
  already held UDP port 24567. ZIP SHA-256
  `b13cad0b869ecb33cf047960ce4b55f7afeacde71b3de7f2170da2fbca8659c2`.

## Interruptible active-turn ally movement playback

- Restored ally live-move animation during local order collection, but made the preview playback interruptible: local
  key or mouse input ends the preview immediately and the authoritative movement state is applied, with the click/key
  still handled by the local turn loop. On the host, any remaining path after an interrupted preview is completed
  headlessly before broadcasting the authoritative snapshot so no movement or action is lost.
- Updated networking notes to describe interruptible playback instead of skipped animation, and added
  `state.network.ally_live_snapshot_visible` covering allied host/client live-move state, tile occupant, fog visibility
  and active order-collection preservation without animation replay.
- Verification: default Make build 124 passed, 0 failed; rebuilt GNS app bundle 130 passed, 1 failed
  (`state.network.gns_smoke` blocked because a live `--network-host` process holds UDP port 24567). ZIP SHA-256
  `da354c44a73ac62a7f729db0aa14c47c06551888be753c77f674943feab9c6a0`.

## Adaptive network bot movement and hero re-hiring

- Split bot order collection into management and hero-movement passes. Network bot clients using `--bot-live-moves`
  and bot hosts now re-plan hero moves after each acknowledged authoritative live-move update, so bots continue using
  remaining movement points after actions instead of stopping after their first move. Already-attempted destinations
  are excluded during the turn to prevent repeatedly selecting an action tile that does not consume the hero's
  position.
- Added protocol message `LiveMoveAck` (protocol version 20) sent by the host after broadcasting the authoritative
  world state for a remote live move; adaptive bot clients wait for the matching ack before re-planning.
- Bot management orders now hire available offered heroes with priority before troop recruitment, covering the case
  where a player's last hero died and the bot previously never rebuilt its hero pool.
- Added `state.bot.recruit_hero` and extended `state.network.ally_live_snapshot_visible` with live-move ack coverage.
- Verification: default Make build 125 passed, 0 failed; rebuilt GNS app bundle 132 passed, 0 failed with strict codesign
  valid; `run_bot_players.py --live-moves --live-delay-ms 5` completed 3 days with matching state hash; ZIP SHA-256
  `25c0956b1f599c7e9b0c3c58c7470139a695b4f34278ed91fd01a3c4e042ade0`.

## Live management-order sync and client lobby alliances

- Added `LiveOrders` protocol message (protocol version 21) for management actions recorded during order collection.
  `appendRecordedOrder` now sends building, recruitment, hero hiring, marketplace, dismissal, hero/town army and
  artifact-state orders immediately to the host, removes them from the local final batch once queued, and the host
  applies them to the authoritative turn-start state and broadcasts a world snapshot. Both host and client modal
  network pumps process safe management-only live actions, preserving an open dialog's remaining preview.
- This makes castle upgrades and other building visuals appear immediately on remote overworlds, and hero/town army
  transfers visible to remote right-click hero information without waiting for End Turn or a live move.
- Clients now apply lobby slot controls and team friendships from every received `LobbyStateMessage`, matching the
  host's team assignments so allied AI/bot movement visibility and playback work on remote clients during sleeping
  phases instead of only on the host.
- Added `state.network.live_management_sync` covering host->client and client->host live management application and
  final-batch removal.
- Verification: default Make build 126 passed, 0 failed; rebuilt GNS app bundle 133 passed, 0 failed with strict
  codesign valid; two-process adaptive live-move bot check matched state hash; ZIP SHA-256
  `be361dfd0ecd7d621798b28fdca9cb6d95e7b23c492cf5853323458ef60b3a98`.

## Sleeping camera follow, waiting panning and intended-action preservation

- Camera follow during sleeping now follows every visible remote/AI movement until the local player manually pans the
  camera; programmatic follow no longer sets `cameraMovedAfterSleep` after the first move, so multiple bots/AI heroes
  and steps are followed. Camera follow is disabled for moves whose hero or destination tile is in fog.
- Waiting/sleeping screens now support map-edge scrolling, arrow-key scrolling and inertial drag scrolling while
  preserving the waiting overlay; manual camera movement still disables automatic follow for that sleep phase.
- Live management orders now keep their local preview until a host `LiveOrdersAck` (clients), while host-local orders are
  removed only after queuing. The host tracks applied live order IDs and filters them from the final `TurnOrders`
  batch, preventing forgotten or duplicated management actions when another player's update interrupts.
- Planned hero path display arrows are restored from active orders after authoritative world refreshes so an intended
  move is not visually forgotten when another player acts.
- Verified Diplomacy NPC joining through `state.decision.diplomacy_monster_join` (gold payment, army join, monster
  removal and forwarded YES decision). Stone-mine host waiting text was reviewed: waiting for a remote player during a
  live action/neutral battle is expected while the remote player resolves it or before they end their turn.
- Verification: default Make build 127 passed, 0 failed; rebuilt GNS app bundle 134 passed, 0 failed with strict
  codesign valid; two-process adaptive live-move bot check matched state hash; ZIP SHA-256
  `80bd9eb457643da1f76e938393bbfe4720796abe68d767b354267c886b66163f`.

## Lobby team cycling, turn-start ordering and waiting UI polish

- Host lobby team selection now cycles teams backward with right click (wrapping around) while left click keeps
  cycling forward.
- `TurnStart` is broadcast on the reliable ordered `Control` channel after the new-day world-state snapshot so sleeping
  clients always apply the day-start state before beginning the new turn.
- Client-side local live moves now keep their planned path arrows and order until the host broadcasts the matching
  `LiveMoveStart`, showing `Waiting to start movement...` while queued and preserving planned path display even while
  another hero's preview animation temporarily clears order collection.
- Waiting/sleeping screens now process safe UI interactions: status panel, hero/castle icons, radar clicks, next
  hero/town, kingdom summary, puzzle map, view-world and system-options hotkeys, plus Next Hero/Kingdom/System buttons
  while ignoring turn-mutating buttons. Camera/media/radar/icon/status redraws keep overlays stable.
- Keeping planned path display and pending-live-move feedback also reduces green path-arrow flicker during remote
  movement.
- Verification: default Make build 127 passed, 0 failed; rebuilt GNS app bundle 134 passed, 0 failed with strict
  codesign valid; two-process adaptive live-move bot check matched state hash; ZIP SHA-256
  `b58776b0504cdec2a1f42d08fe3e6c7f2966e43cd1f704e028d23592eccb68e5`.
