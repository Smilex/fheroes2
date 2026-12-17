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
