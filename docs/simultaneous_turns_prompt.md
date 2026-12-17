# Task: make fheroes2 ready for simultaneous (blind) turns — autonomous overnight run

Repository: the fheroes2 working copy in this directory.

You are working unattended. Nobody will answer questions before morning. Do not ask
for confirmation; make the call, write down what you decided, and keep going.

## Goal and definition of done

Restructure the turn loop so two human players can submit orders for the same turn
*blind* (neither sees the other's moves until both are committed), then one
resolution step applies both orders and produces the new state.

Done means: a full simultaneous-turn game is playable hot-seat in one process, and
the boundary "orders come in → new state goes out" exists explicitly in the code, so
a socket can be dropped in later without touching gameplay. That is the whole job.

## Hard OUT OF SCOPE — if you find yourself building any of this, stop and revert

- Sockets, network threads, packets, wire format, lobbies, reconnect.
- Determinism, lockstep, RNG call-order matching, cross-platform float work.
  We sync by shipping full state. Determinism is NOT needed. Do not chase it.
- Fog of war, visibility systems, live-visible movement of the other player.
- Savegame format changes on disk. AI improvements. Unrelated refactors.
- Any class named NetworkManager, Lobby, Session, Packet, or similar.

## Git discipline — this is how the work survives and gets reviewed

- Work on branch `simultaneous-turns`. Create it first. Never commit to master/main.
- One commit per completed step, message `step N: <what>`. Commit ONLY when that
  step's acceptance test passes.
- Before starting a step, the tree must build. If you cannot get a step to pass after
  ~45 minutes of work, `git checkout -- .` back to the last green commit, write down
  what failed and why in the log, and move to the next step (or stop if it blocks
  later steps). Never leave a broken tree, never leave half-applied work behind.
- Never rewrite or amend commits you already made.

## State on disk — your memory, because context will not survive the night

- `docs/simultaneous_turns_prompt.md` — this prompt verbatim, saved first.
- `docs/simultaneous_turns_log.md` — append after every step: what you did, the
  acceptance-test output, decisions you made that a human might overrule, what you
  could NOT verify and why. Re-read this file at the start of every step.
- `docs/simultaneous_turns_map.md` — the Step 0 map.
- `docs/MORNING_REPORT.md` — written last, see below.

## Truthfulness rules — the whole point of the overnight run

- Never declare a step done because it compiles. Each step has an acceptance test;
  that test is the definition of done.
- Never claim a function, file or API exists without grepping for it first. Cite
  file:line for every claim about existing code.
- If you could not verify something, say so explicitly in the log and the report. An
  honest "compiles, harness passes, human playtest needed" is worth more than a false
  "done". Do not write "tested and works" for anything you did not run.
- If you discover the turn loop is inseparable from input handling all the way down,
  that is a valid and important finding: STOP, write it up in detail, do not work
  around it with hacks. Better to deliver Steps 0-1 and a clear blocker than a
  fragile fake Step 3.

## The ladder

### Step 0 — read-only map (no source edits)

Write `docs/simultaneous_turns_map.md`, with file:line citations for every claim:
- Where does a human player's turn begin and end? Which function owns the loop?
- Where is player input read (hero select, movement, pathing) and where does that
  input mutate state?
- Where does the AI turn run, and what is the player ordering around it?
- Where is a battle started, resolved, and its outcome written back to world state?
- How is the savegame serialized and read back? Is the full world state reachable
  from one object, or scattered?
- Where is RNG seeded; is any state held outside the serialized object?

Acceptance: all six answered with citations. Commit `step 0: turn loop map`.
Then plan the split of Steps 1-3 in <= 10 bullets in the log and continue.

### Step 1 — state hash + round-trip harness (no gameplay changes)

Add a debug path (not a new subsystem) that serializes the full world state to an
in-memory byte buffer (not a file), deserializes it back, and computes a stable hash.

Acceptance, both must pass and be shown in the log:
- hash(state) == hash(deserialize(serialize(state))) on a mid-game state.
- two runs of the same session produce the same hash for the same state.

Do NOT attempt "same input on two machines gives the same state" — that is
determinism, out of scope. Commit `step 1: state hash harness`.

### Step 2 — separate order collection from order resolution

Introduce an explicit representation of a human player's turn orders. Collecting
orders must not mutate the world. Applying orders must be one callable entry point,
invoked from outside the input loop, going through the same code path local input
uses today.

Acceptance: normal single-player turn behaves identically in code path, and the
Step 1 harness still passes. Commit `step 2: orders separated from resolution`.

### Step 3 — simultaneous blind order window, one process

Both human players collect orders against the same pre-turn state; neither sees the
other's moves; then one resolution step applies both.

Implement exactly these rules — do not redesign them:
- Resolve in fixed player-index order (player 0, then 1).
- If player 1's move is blocked by player 0's resolved result (tile occupied, mine
  taken, monster already dead), player 1's hero stops at the last valid point and
  that player is told "path blocked". No bouncing, no fairness rules.
- A "pass the keyboard" screen between the two order windows is enough to make it
  blind in hot-seat. Do not build any visibility system.

Acceptance: harness passes; a scripted run of several consecutive turns completes
without hanging or losing state; the blocked-path case is exercised by a test.

Note: the game is a GUI app, so you may be unable to verify the interactive feel.
If so, verify what you can headless and say clearly in the report what needs a
human playtest. Commit `step 3: simultaneous blind turn`.

### Step 4 — playback of the other player's moves. ONLY if Steps 0-3 are committed green.

Replay the other player's orders as a short non-interactive animation after
resolution.

Acceptance: playback produces the same resulting state as the resolver (hash
comparison). If you cannot verify it at all without a human watching, skip it and
say so — a clean Step 3 beats a flaky bonus. Commit `step 4: move playback`.

### Stop here.

## Time discipline

Steps 0-3 are the deliverable. Do not start Step 4 before 0-3 are committed green.
If you are running long, deliver fewer steps committed clean over more steps broken.
An empty Step 4 is fine.

## Final task, before you finish

Write `docs/MORNING_REPORT.md`:
1. What is committed on the branch, one line per step, with the acceptance-test
   evidence for each.
2. What is NOT done, what failed, and the exact error/blocker.
3. Decisions you made alone that a human might want to overrule.
4. What a human must manually verify (playtest steps, exact keys/screens).
5. How to run the harness and the build, in two shell commands.

Then stop. Do not start anything new.
