# Simultaneous Turns: Step 0 Code Map

All line numbers are against the tree at commit `e591cc1e5` (branch point before
`step 0`). This is a read-only map; no source files were changed.

## 1. Where a human player's turn begins and ends; who owns the loop

- The day/turn loop is owned by `Interface::AdventureMap::StartGame()` in
  `src/fheroes2/game/game_startgame.cpp`.
  - `StartGame()` starts at `src/fheroes2/game/game_startgame.cpp:731`.
  - The outer day loop is `while ( res == fheroes2::GameMode::END_TURN )` at
    `src/fheroes2/game/game_startgame.cpp:790`.
  - A new day starts with `world.NewDay()` at
    `src/fheroes2/game/game_startgame.cpp:792` (skipped when loading a save).
  - Players are ordered by `SortPlayers` (`src/fheroes2/game/game_startgame.cpp:93-97`):
    all human players first, then AI, and by `PlayerColor` numeric value within each
    group. Sorting happens at `src/fheroes2/game/game_startgame.cpp:765`.
  - The per-player loop is `for ( const Player * player : sortedPlayers )` at
    `src/fheroes2/game/game_startgame.cpp:815`.
- A human player's turn begins at the `case CONTROL_HUMAN:` branch
  (`src/fheroes2/game/game_startgame.cpp:844`): it sets the current color
  (`:851`), shows the hot-seat "player's turn" dialog (`:872`), runs
  `kingdom.ActionBeforeTurn()` (`:878`), shows icons, and calls
  `HumanTurn( isLoadedFromSave )` (`src/fheroes2/game/game_startgame.cpp:882`).
- `Interface::AdventureMap::HumanTurn()` is the human-turn owner:
  `src/fheroes2/game/game_startgame.cpp:1007`.
  - Its interactive loop is `while ( res == fheroes2::GameMode::CANCEL )` at
    `src/fheroes2/game/game_startgame.cpp:1104`.
  - It exits when a handler returns something other than `CANCEL`, e.g.
    `EventEndTurn()` returning `END_TURN` from the End Turn hotkey
    (`src/fheroes2/game/game_startgame.cpp:1147`) or from the buttons/panel
    (`src/fheroes2/game/game_startgame.cpp:1349`), or when the kingdom is no
    longer playable (`src/fheroes2/game/game_startgame.cpp:1562-1564`).
  - End-of-turn cleanup/final action is `if ( res == fheroes2::GameMode::END_TURN )`
    at `src/fheroes2/game/game_startgame.cpp:1584-1610`; `HumanTurn()` returns `res`
    at `:1612`.
- Back in `StartGame()`, the `CONTROL_AI` branch is
  `src/fheroes2/game/game_startgame.cpp:893`, and after every player it calls
  `gameResult.checkGameOver()` (`:965`) before the next player / next day.
- `EventEndTurn()` is in `src/fheroes2/gui/interface_events.cpp:244-260`; it only
  confirms ending when heroes can still move and returns `END_TURN`.

## 2. Where player input is read and where it mutates state

- Input polling is `LocalEvent::Get().HandleEvents(...)` at
  `src/fheroes2/game/game_startgame.cpp:1105` inside `HumanTurn()`.
- Keyboard hotkeys are dispatched in the same function, e.g. End Turn `:1147`,
  Next Hero `:1150`, Save `:1160`, Cast Spell `:1185`, Hero Movement `:1209`,
  Dig Artifact `:1212`, arrow keys `:1218-1239`, Default Action `:1259`.
  `EventKeyArrowPress` is in `src/fheroes2/gui/interface_events.cpp:592-600`.
- Mouse input on the map enters via `GameArea` calls to
  `Interface::AdventureMap::mouseCursorAreaClickLeft`
  (`src/fheroes2/game/game_startgame.cpp:1615`, called from
  `src/fheroes2/gui/interface_gamearea.cpp:1143`) and
  `mouseCursorAreaPressRight` (`src/fheroes2/game/game_startgame.cpp:1684`).
  For a move/fight cursor theme, left click calls
  `ShowPathOrStartMoveHero( focusedHero, tileIndex )`
  (`src/fheroes2/game/game_startgame.cpp:1674`).
- Pathing and hero-move start:
  - `Interface::AdventureMap::ShowPathOrStartMoveHero` is
    `src/fheroes2/gui/interface_events.cpp:77-100`. First click on a new
    destination calls `hero->calculatePath( destinationIdx )` (`:86`) and only
    mutates the hero's route path; clicking the same destination starts movement
    via `_startHeroMove( *hero )` (`:95`).
  - `Heroes::calculatePath` is `src/fheroes2/heroes/heroes.cpp:1223-1246`; it
    builds `_path` via `world.getPath( *this, dstIdx )` (`:1239`).
  - `_startHeroMove` is `src/fheroes2/gui/interface_events.cpp:120-131`: it sets
    focus and `hero.SetMove( true )` (`:125`).
  - Arrow-key movement builds/extends path through `MoveHeroFromArrowKeys`
    (`src/fheroes2/gui/interface_events.cpp:102-118`), which calls
    `ShowPathOrStartMoveHero` (`:117`) after checking `isPassableFrom` (`:112`).
  - `EventHeroMovement` (`src/fheroes2/gui/interface_events.cpp:181-218`) starts
    the focused hero's queued path.
- Movement mutation (the actual state mutation while a hero walks):
  - `HumanTurn()` animation branch calls `hero->Move(...)` at
    `src/fheroes2/game/game_startgame.cpp:1449`.
  - `Heroes::Move` is `src/fheroes2/heroes/heroes_move.cpp:596-630`; it consumes
    `_path` one step at a time through `_moveStep`.
  - `Heroes::_moveStep` is `src/fheroes2/heroes/heroes_move.cpp:205-300`. It
    either pops a blocked destination and calls `Action( nextStepIndex )`
    (`:220`), or calls `Move2Dest( nextStepIndex )` (`:230`), then
    `ActionNewPosition( true )` (`:235`), pops the path (`:239`) and calls
    `Action( nextStepIndex )` (`:238` in the non-movement branch, `:246` after a
    normal step). `Action` eventually mutates world tiles/heroes/resources via
    the action handlers.
  - `Heroes::Move2Dest` is `src/fheroes2/heroes/heroes.cpp:2048-2058`: clears
    the old tile hero pointer, calls `SetIndex`, updates the new tile's hero
    pointer, and updates `world` tiles directly.
  - `isNeedStayFrontObject` (`src/fheroes2/heroes/heroes_move.cpp:162-180`)
    decides whether the hero may enter a tile or must stop in front of it
    (castles, disembark, action objects).
  - Other direct input mutations in `interface_events.cpp`: `EventDefaultAction`
    calls `hero->Action( hero->GetIndex() )` (`src/fheroes2/gui/interface_events.cpp:487`);
    `EventCastSpell` calls `hero->ActionSpellCast( spell )` (`:239`);
    `EventDigArtifact` resets move points / path and digs (`:440-460`).
  - `Heroes` state (path, movement points, position, modes) lives in the
    `vec_heroes` of `World`; `World::getTile(...).setHero(...)` updates tile
    pointers.

## 3. Where the AI turn runs and player ordering around it

- Player ordering across all players is `SortPlayers`
  (`src/fheroes2/game/game_startgame.cpp:93-97`) applied at `:765`:
  humans before AI, then ascending `PlayerColor`.
- In `StartGame()`, each player's `kingdom.isPlay()` is checked at
  `src/fheroes2/game/game_startgame.cpp:825`; the AI branch is
  `case CONTROL_AI:` at `src/fheroes2/game/game_startgame.cpp:893`.
  - It resets UI/status (`:903-916`), updates fog for hot-seat/autoplay (`:921`),
    runs `kingdom.ActionNewDayResourceUpdate( nullptr )` when not loading (`:928`),
    `kingdom.ActionBeforeTurn()` (`:932`), optional autosave (`:932-946`), then
    `res = AI::Planner::Get().KingdomTurn( kingdom )` at
    `src/fheroes2/game/game_startgame.cpp:938`.
  - AI turns only return `END_TURN`/game-over modes; assertion at `:939-940`.
  - AI autoplay/interruption handling is `:948-952`.
- `AI::Planner::KingdomTurn` is implemented at
  `src/fheroes2/ai/ai_planner_kingdom.cpp:623-925`. It clears planner caches
  (`:652-660`), handles loss (`:665`), draws AI progress, scans map objects,
  performs castles (`:911-917`) and ends with `return END_TURN` (`:924`).
  AI hero movement itself is `AI::HeroesMove` in
  `src/fheroes2/ai/ai_hero_action.cpp:2247-2447`, called from
  `src/fheroes2/ai/ai_planner_hero.cpp:3249` and `:3259`; it also uses
  `hero.Move(true)` (`ai_hero_action.cpp:2308`) or the timed animation loop
  (`:2368`).
- AI action dispatch from a hero tile is `AI::HeroesAction` at
  `src/fheroes2/ai/ai_hero_action.cpp:1979`, entered from
  `Heroes::Action()` when the kingdom is AI-controlled
  (`src/fheroes2/heroes/heroes_action.cpp:3805`).

## 4. Where a battle starts, resolves, and writes back to world state

- Battle entry point is `Battle::Loader( Army & attackingArmy, Army & defendingArmy,
  const int32_t tileIndex )` at `src/fheroes2/battle/battle_main.cpp:291`.
  - Early invalid-army handling is `:296-311`.
  - Pre-battle commander hooks are `:313-355`.
  - `showBattle` policy is `:357-380`.
  - Battle seed is computed at `:385` via `computeBattleSeed`
    (`src/fheroes2/battle/battle_main.cpp:134-157`), using `world.GetMapSeed()`
    plus tile index and both armies' composition.
  - `Arena arena( attackingArmy, defendingArmy, tileIndex, showBattle,
    randomGenerator )` is constructed at `:389`; `Arena` takes both armies by
    non-const reference (`src/fheroes2/battle/battle_arena.h:97`), so the battle
    mutates army state in place.
  - Turn loop `while ( arena.BattleValid() ) arena.Turns()` is `:393-395`;
    result extracted with `result = arena.GetResult()` at `:397`.
  - Post-battle hero/spell/funds adjustments and summary dialog are `:400-...`
    in `Battle::Loader`; full end of function continues past the shown slice.
- Callers apply the battle result to world state in `heroes_action.cpp`:
  - `ActionToMonster` starts at `src/fheroes2/heroes/heroes_action.cpp:351`;
    calls `Battle::Loader( hero.GetArmy(), army, dst_index )` at `:443`; on
    attacker win gives experience (`:447`), otherwise `BattleLose` (`:453`) and
    writes surviving monster count back to the tile (`:471`); on destroy it
    resets metadata (`:491`).
  - `ActionToHeroes` starts at `src/fheroes2/heroes/heroes_action.cpp:606`;
    calls `Battle::Loader( hero.GetArmy(), otherHero->GetArmy(), dstIndex )` at
    `:641`; applies `BattleLose` to losing hero (`:651`, `:656`) and experience
    (`:661`, `:666`).
  - `BattleLose` (dismiss/hero removal) is `src/fheroes2/heroes/heroes_action.cpp:207-226`.
  - Other `Battle::Loader` call sites are listed at
    `heroes_action.cpp:1184, 1404, 1745, 2155, 2208, 2492, 3205`; AI uses the
    same `Battle::Loader` from `src/fheroes2/ai/ai_hero_action.cpp` (grep
    shows `Battle::Loader` only in `battle_main.cpp`, `battle_only.cpp`, and
    `heroes_action.cpp`/AI action paths).
- The hero action dispatcher itself is `Heroes::Action( const int tileIndex )` at
  `src/fheroes2/heroes/heroes_action.cpp:3765`; it selects the object switch at
  `:3840+` and calls `ActionToMonster`/`ActionToHeroes`/`ActionToCastle` etc.

## 5. Savegame serialization/deserialization and reachability of world state

- `Game::Save( const std::string & filePath, const bool autoSave )` is
  `src/fheroes2/game/game_io.cpp:116-163`.
  - It writes magic/version/header (`:133-138`), then builds a big-endian
    `RWStreamBuf` and writes `World::Get() << conf << GameOver::Result::Get()`
    at `src/fheroes2/game/game_io.cpp:144`, campaign data at `:150`, end marker
    at `:155`, then compresses into the file stream (`:156`).
- `World` serialization is `operator<<( OStreamBase &, const World & w )` at
  `src/fheroes2/world/world.cpp:1448-1452`; fields serialized:
  `width, height, vec_tiles, vec_heroes, vec_castles, vec_kingdoms,
  _customRumors, vec_eventsday, map_captureobj, _ultimateArtifact, _day, _week,
  _month, heroIdAsWinCondition, heroIdAsLossCondition, map_objects, _seed`.
- Deserialization is `operator>>( IStreamBase &, World & w )` at
  `src/fheroes2/world/world.cpp:1454-1514`, including legacy format migrations
  and `w.PostLoad( false, true )` at `:1513`. `World::PostLoad` is
  `src/fheroes2/world/world.cpp:1194`.
- `Game::Load` is `src/fheroes2/game/game_io.cpp:166-291`: reads header
  (`:213-226`), unzips into `RWStreamBuf` (`:233-241`), reads
  `dataStream >> World::Get() >> conf >> GameOver::Result::Get()` at `:249`,
  campaign data at `:258`, validates end marker (`:263-268`).
- Reachability: the full game world is mostly centralized in the
  `World` singleton (`World::Get()` at `src/fheroes2/world/world.cpp:277-282`,
  declared `src/fheroes2/world/world.h:197-...`; friend operators at
  `world.h:548-549`), containing tiles, heroes, castles, kingdoms, objects,
  date and map seed. It is **not** literally one object: `Settings` (including
  `Players` and current color) is serialized separately via
  `Settings::operator<<` at `src/fheroes2/system/settings.cpp:1284-1287`,
  which writes `_gameLanguage, _currentMapInfo, _gameDifficulty, game_type,
  players`; `GameOver::Result` and `Campaign::CampaignSaveData` are additional
  companions (`game_io.cpp:144,150`). `Players` serialization is
  `src/fheroes2/system/players.cpp:551-563`. `World` fields and friends are
  visible around `src/fheroes2/world/world.h:197-590`.
- Non-serialized runtime state: the `Interface::AdventureMap` UI/focus/camera
  state and `Game::GetVersionOfCurrentSaveFile()` / `lastSaveName`
  (`src/fheroes2/game/game_io.cpp:51-53, 358+`), plus `LocalEvent` input state
  and audio state. RNG state outside saved world data is described next.

## 6. RNG seeding and state held outside the serialized object

- The main world map seed `World::_seed` is generated once in `World::Defaults()`
  at `src/fheroes2/world/world.cpp:291` using `Rand::Get(
  std::numeric_limits<uint32_t>::max() )`, and is persisted in the world
  serializer at `world.cpp:1451/1510`; accessor `World::GetMapSeed()` is
  `src/fheroes2/world/world.h:504-507`. It is cleared in `World::Reset()`
  (`world.cpp:335`).
- `Rand::Get` / `Rand::Shuffle` use a **process/thread-local**
  `std::random_device`-seeded `PCG32` in `Rand::CurrentThreadRandomDevice()` at
  `src/engine/rand.cpp:85-91`; `Rand::Get` is `src/engine/rand.cpp:93-100`.
  This state is **not serialized**. Call sites include pathfinding direction
  shuffle (`src/fheroes2/world/world_pathfinding.cpp:977`), map generation
  (`src/fheroes2/world/world_loadmap.cpp:933,1028,1115,1200,1266,1707,1743`),
  and teleport selection (`world.cpp:745,798`).
- Deterministic-from-seed world sub-streams: `World::NewMonth`/week code uses
  `Rand::GetWithSeed` with `_seed + _month` (`src/fheroes2/world/world.cpp:517`)
  and week seed (`world.cpp:1265`, rumor selection `:636`); battle uses a local
  `Rand::PCG32` seeded by `computeBattleSeed` from map seed + tile + armies
  (`battle_main.cpp:134-157,385-389`), so battle RNG state is also local and
  not persisted.
- Other RNG outside save state: `Rand::Get` calls in UI animation/interface
  (`src/fheroes2/battle/battle_interface.cpp`, `battle_animation.cpp`) and
  `src/fheroes2/game/game.cpp:474`; determinism is explicitly not required for
  this task.
