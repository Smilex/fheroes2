/***************************************************************************
 *   fheroes2: https://github.com/ihhub/fheroes2                           *
 *   Copyright (C) 2026                                                    *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.             *
 ***************************************************************************/

#include "game_bot_playtest.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ai_planner.h"
#include "battle_arena.h"
#include "battle_army.h"
#include "battle_troop.h"
#include "castle.h"
#include "dialog.h"
#include "game.h"
#include "game_io.h"
#include "game_language.h"
#include "game_over.h"
#include "heroes.h"
#include "kingdom.h"
#include "maps.h"
#include "maps_fileinfo.h"
#include "maps_tiles.h"
#include "monster.h"
#include "mp2.h"
#include "payment.h"
#include "players.h"
#include "rand.h"
#include "resource.h"
#include "route.h"
#include "settings.h"
#include "skill.h"
#include "world.h"

namespace
{
    uint64_t mixSeed( uint64_t value )
    {
        value += 0x9E3779B97F4A7C15ULL;
        value = ( value ^ ( value >> 30 ) ) * 0xBF58476D1CE4E5B9ULL;
        value = ( value ^ ( value >> 27 ) ) * 0x94D049BB133111EBULL;
        return value ^ ( value >> 31 );
    }

    bool isActionCandidate( const Maps::Tile & tile )
    {
        const MP2::MapObjectType objectType = tile.getMainObjectType( false );
        return MP2::isInGameActionObject( objectType, false ) || MP2::isPickupObject( objectType ) || objectType == MP2::OBJ_MONSTER || objectType == MP2::OBJ_CASTLE;
    }

    struct BotCandidate
    {
        int32_t index{ -1 };
        bool action{ false };
        bool visited{ false };
        uint64_t order{ 0 };
    };

    bool isBetterCandidate( const BotCandidate & lhs, const BotCandidate & rhs )
    {
        if ( lhs.action != rhs.action ) {
            return lhs.action;
        }
        if ( lhs.visited != rhs.visited ) {
            return !lhs.visited;
        }
        return lhs.order > rhs.order;
    }

    bool selectMoveDestination( const Heroes & hero, const PlayerColorsSet visibilityColors, const uint64_t seed, const uint32_t day, const std::set<int32_t> & reserved,
                                const std::set<int32_t> * excludedDestinations, int32_t & destination )
    {
        World & currentWorld = World::Get();
        std::vector<BotCandidate> candidates;
        candidates.reserve( 256 );

        const size_t mapSize = currentWorld.getSize();
        for ( size_t tileIndex = 0; tileIndex < mapSize; ++tileIndex ) {
            const int32_t index = static_cast<int32_t>( tileIndex );
            if ( index == hero.GetIndex() || reserved.find( index ) != reserved.end()
                 || ( excludedDestinations != nullptr && excludedDestinations->find( index ) != excludedDestinations->end() )
                 || !Maps::isTileVisibleForColors( index, visibilityColors ) ) {
                continue;
            }

            const Maps::Tile & tile = currentWorld.getTile( index );
            if ( tile.getHero() != nullptr || tile.isWater() ) {
                continue;
            }

            BotCandidate candidate;
            candidate.index = index;
            candidate.action = isActionCandidate( tile );
            candidate.visited = candidate.action && hero.isVisited( tile );
            candidate.order = mixSeed( seed ^ ( static_cast<uint64_t>( day ) << 32 ) ^ ( static_cast<uint64_t>( hero.GetID() ) << 16 ) ^ static_cast<uint64_t>( index ) );
            candidates.push_back( candidate );
        }

        std::sort( candidates.begin(), candidates.end(), isBetterCandidate );

        for ( const BotCandidate & candidate : candidates ) {
            TurnOrders preview;
            preview.color = hero.GetColor();
            if ( !collectHeroMoveOrder( preview, hero, candidate.index ) ) {
                continue;
            }

            const PlayerOrder * order = preview.findHeroMove( hero.GetID() );
            if ( order == nullptr || order->path.empty() ) {
                continue;
            }

            destination = candidate.index;
            return true;
        }

        return false;
    }

    bool configurePlayers( const Maps::FileInfo & mapInfo, const uint8_t requestedPlayerCount, std::vector<PlayerColor> & humanColors )
    {
        Settings & conf = Settings::Get();
        const PlayerColorsSet available = mapInfo.kingdomColors;
        const int availableCount = Color::Count( available );
        if ( availableCount <= 0 ) {
            std::cerr << "Map has no playable colors." << std::endl;
            return false;
        }

        int humanCount = ( requestedPlayerCount == 0 ) ? availableCount : static_cast<int>( requestedPlayerCount );
        if ( humanCount > availableCount || humanCount <= 0 ) {
            std::cerr << "Requested bot player count (" << static_cast<int>( requestedPlayerCount ) << ") is invalid; map supports 1 to " << availableCount << " players."
                      << std::endl;
            return false;
        }

        Players & players = conf.GetPlayers();
        for ( Player * player : players ) {
            if ( player == nullptr ) {
                continue;
            }

            if ( humanCount > 0 ) {
                player->SetControl( CONTROL_HUMAN );
                --humanCount;
            }
            else {
                player->SetControl( CONTROL_AI );
            }
        }

        conf.GetPlayers().SetStartGame();
        humanColors.clear();
        for ( const Player * player : conf.GetPlayers() ) {
            if ( player != nullptr && player->GetControl() == CONTROL_HUMAN ) {
                humanColors.push_back( player->GetColor() );
            }
        }

        return !humanColors.empty();
    }

    std::vector<Player *> sortedPlayers()
    {
        std::vector<Player *> players = Settings::Get().GetPlayers().getVector();
        std::sort( players.begin(), players.end(), []( const Player * lhs, const Player * rhs ) {
            if ( lhs == nullptr || rhs == nullptr ) {
                return rhs != nullptr;
            }
            if ( lhs->isControlHuman() != rhs->isControlHuman() ) {
                return lhs->isControlHuman();
            }
            return lhs->GetColor() < rhs->GetColor();
        } );
        return players;
    }
}

namespace Game
{
    namespace Bot
    {
        void collectHeroMoveOrders( PlayerColor color, TurnOrders & orders, const uint64_t seed, const uint32_t day,
                                    const std::set<int32_t> * excludedDestinations )
        {
            Settings::Get().SetCurrentColor( color );
            Kingdom & kingdom = World::Get().GetKingdom( color );
            if ( !kingdom.isPlay() ) {
                return;
            }

            orders.color = color;
            const PlayerColorsSet visibilityColors = Players::GetPlayerFriends( color );
            std::set<int32_t> reserved;

            for ( Heroes * hero : kingdom.GetHeroes() ) {
                if ( hero == nullptr || !hero->isActive() || !hero->MayStillMove( true, true ) || hero->isSleeping() ) {
                    continue;
                }

                int32_t destination = -1;
                if ( !selectMoveDestination( *hero, visibilityColors, seed, day, reserved, excludedDestinations, destination ) ) {
                    continue;
                }

                if ( collectHeroMoveOrder( orders, *hero, destination ) ) {
                    reserved.insert( destination );
                }
            }
        }

        void collectManagementOrders( PlayerColor color, TurnOrders & orders )
        {
            Settings::Get().SetCurrentColor( color );
            Kingdom & kingdom = World::Get().GetKingdom( color );
            if ( !kingdom.isPlay() ) {
                return;
            }

            orders.color = color;
            const std::vector<Castle *> castles = kingdom.GetCastles();

            // Hire available heroes first so a kingdom that lost its last hero
            // does not spend its gold on troops and stay hero-less.
            std::set<int32_t> reservedHeroIds;
            uint32_t hiredHeroCount = 0;
            const int32_t heroCost = PaymentConditions::RecruitHero().gold;
            const uint32_t maxHeroes = Kingdom::GetMaxHeroes();
            const uint32_t currentHeroCount = static_cast<uint32_t>( kingdom.GetHeroes().size() );
            const Recruits & recruits = kingdom.GetRecruits();
            Heroes * offeredHeroes[2] = { recruits.GetHero1(), recruits.GetHero2() };
            for ( Castle * castle : castles ) {
                if ( castle == nullptr || castle->GetColor() != color || reservedHeroIds.size() >= 2 ) {
                    continue;
                }
                if ( !castle->AllowBuyHero() || currentHeroCount + hiredHeroCount >= maxHeroes ) {
                    continue;
                }
                if ( kingdom.GetFunds().gold < heroCost * static_cast<int32_t>( hiredHeroCount + 1 ) ) {
                    continue;
                }

                Heroes * selectedHero = nullptr;
                for ( Heroes * hero : offeredHeroes ) {
                    if ( hero == nullptr || !hero->isAvailableForHire() || reservedHeroIds.find( hero->GetID() ) != reservedHeroIds.end() ) {
                        continue;
                    }
                    selectedHero = hero;
                    break;
                }
                if ( selectedHero == nullptr ) {
                    continue;
                }

                reservedHeroIds.insert( selectedHero->GetID() );
                ++hiredHeroCount;
                PlayerOrder order;
                order.type = OrderType::RecruitCastleHero;
                order.tileIndex = castle->GetIndex();
                order.targetIndex = selectedHero->GetID();
                orders.orders.push_back( std::move( order ) );
            }

            static const std::array<uint32_t, 26> buildPriority = { BUILD_CASTLE,
                                                                    DWELLING_MONSTER1,
                                                                    BUILD_TAVERN,
                                                                    BUILD_MARKETPLACE,
                                                                    BUILD_THIEVESGUILD,
                                                                    DWELLING_MONSTER2,
                                                                    BUILD_MAGEGUILD1,
                                                                    BUILD_CAPTAIN,
                                                                    BUILD_WELL,
                                                                    DWELLING_MONSTER3,
                                                                    BUILD_STATUE,
                                                                    BUILD_LEFTTURRET,
                                                                    BUILD_RIGHTTURRET,
                                                                    BUILD_MAGEGUILD2,
                                                                    DWELLING_MONSTER4,
                                                                    BUILD_WEL2,
                                                                    BUILD_SPEC,
                                                                    BUILD_MAGEGUILD3,
                                                                    DWELLING_MONSTER5,
                                                                    BUILD_MOAT,
                                                                    BUILD_MAGEGUILD4,
                                                                    DWELLING_MONSTER6,
                                                                    BUILD_MAGEGUILD5,
                                                                    DWELLING_UPGRADE2,
                                                                    DWELLING_UPGRADE3,
                                                                    BUILD_SHIPYARD };

            for ( Castle * castle : castles ) {
                if ( castle == nullptr || castle->GetColor() != color ) {
                    continue;
                }

                for ( const uint32_t building : buildPriority ) {
                    if ( !castle->AllowBuyBuilding( building ) ) {
                        continue;
                    }

                    PlayerOrder order;
                    order.type = OrderType::BuildCastle;
                    order.tileIndex = castle->GetIndex();
                    order.objectIndex = static_cast<int32_t>( building );
                    orders.orders.push_back( std::move( order ) );
                    break;
                }

                static const std::array<uint32_t, 6> dwellings = { DWELLING_MONSTER6, DWELLING_MONSTER5, DWELLING_MONSTER4,
                                                                   DWELLING_MONSTER3, DWELLING_MONSTER2, DWELLING_MONSTER1 };
                for ( const uint32_t dwelling : dwellings ) {
                    if ( !castle->isBuild( dwelling ) ) {
                        continue;
                    }

                    const Monster monster( castle->GetRace(), castle->GetActualDwelling( dwelling ) );
                    if ( !monster.isValid() ) {
                        continue;
                    }

                    const uint32_t count = castle->getRecruitLimit( monster, kingdom.GetFunds() );
                    if ( count == 0 ) {
                        continue;
                    }

                    PlayerOrder order;
                    order.type = OrderType::RecruitCastleMonster;
                    order.tileIndex = castle->GetIndex();
                    order.objectIndex = monster.GetID();
                    order.count = count;
                    orders.orders.push_back( std::move( order ) );
                    break;
                }
            }
        }

        void collectOrders( PlayerColor color, TurnOrders & orders, const uint64_t seed, const uint32_t day )
        {
            collectManagementOrders( color, orders );
            collectHeroMoveOrders( color, orders, seed, day );
        }

        std::vector<DecisionOrder> makeDecision( const ResolutionPrompt & prompt, const uint64_t seed )
        {
            std::vector<DecisionOrder> decisions;

            switch ( prompt.type ) {
            case ResolutionPromptType::TextButtons: {
                DecisionOrder decision;
                decision.type = DecisionType::ButtonChoice;
                if ( ( prompt.buttons & Dialog::YES ) != 0 ) {
                    decision.value = Dialog::YES;
                }
                else if ( ( prompt.buttons & Dialog::OK ) != 0 ) {
                    decision.value = Dialog::OK;
                }
                else if ( ( prompt.buttons & Dialog::NO ) != 0 ) {
                    decision.value = Dialog::NO;
                }
                else {
                    decision.value = prompt.buttons;
                }
                decisions.push_back( decision );
                break;
            }
            case ResolutionPromptType::SelectCount: {
                DecisionOrder decision;
                decision.type = DecisionType::IntegerChoice;
                const int32_t maximum = std::max( prompt.minValue, prompt.maxValue );
                decision.value = maximum - ( ( maximum - std::min( prompt.minValue, maximum ) ) % std::max( prompt.step, 1 ) );
                decision.value = std::clamp( decision.value, prompt.minValue, maximum );
                decision.accepted = true;
                decisions.push_back( decision );
                break;
            }
            case ResolutionPromptType::SelectGoldOrExp: {
                DecisionOrder decision;
                decision.type = DecisionType::ButtonChoice;
                decision.value = ( prompt.experience > prompt.gold || prompt.neededExperience > 0 ) ? Dialog::NO : Dialog::YES;
                decisions.push_back( decision );
                break;
            }
            case ResolutionPromptType::ArenaSkill: {
                DecisionOrder decision;
                decision.type = DecisionType::IntegerChoice;
                decision.value = Skill::Primary::ATTACK + static_cast<int32_t>( seed % Skill::numOfPrimarySkills );
                decision.accepted = true;
                decisions.push_back( decision );
                break;
            }
            case ResolutionPromptType::LevelUpSkill: {
                DecisionOrder decision;
                decision.type = DecisionType::IntegerChoice;
                if ( prompt.secondarySkill1 != Skill::Secondary::UNKNOWN ) {
                    decision.value = prompt.secondarySkill1;
                }
                else if ( prompt.secondarySkill2 != Skill::Secondary::UNKNOWN ) {
                    decision.value = prompt.secondarySkill2;
                }
                else {
                    decision.value = Skill::Secondary::UNKNOWN;
                }
                decision.accepted = true;
                decisions.push_back( decision );
                break;
            }
            case ResolutionPromptType::RecruitMonster: {
                DecisionOrder decision;
                decision.type = DecisionType::RecruitMonster;
                decision.objectIndex = prompt.monsterId;
                decision.count = 0;

                const Monster monster( prompt.monsterId );
                const PlayerColor color = Settings::Get().CurrentColor();
                if ( monster.isValid() && prompt.available > 0 && color != PlayerColor::NONE ) {
                    const Kingdom & kingdom = World::Get().GetKingdom( color );
                    const Funds cost = monster.GetCost();
                    uint32_t low = 0;
                    uint32_t high = static_cast<uint32_t>( std::min<uint64_t>( prompt.available, std::numeric_limits<int32_t>::max() ) );
                    while ( low < high ) {
                        const uint32_t mid = low + ( high - low + 1 ) / 2;
                        if ( kingdom.AllowPayment( cost * mid ) ) {
                            low = mid;
                        }
                        else {
                            high = mid - 1;
                        }
                    }
                    decision.count = low;
                }

                decision.accepted = decision.count > 0;
                decisions.push_back( decision );
                break;
            }
            case ResolutionPromptType::Marketplace:
            case ResolutionPromptType::Meeting:
            case ResolutionPromptType::ObeliskPuzzle:
            case ResolutionPromptType::ThievesGuild:
                break;
            case ResolutionPromptType::TextInput: {
                DecisionOrder decision;
                decision.type = DecisionType::TextInput;
                decision.accepted = false;
                decisions.push_back( decision );
                break;
            }
            default:
                break;
            }

            return decisions;
        }

        bool planBattleTurn( const Battle::Arena & arena, const Battle::Unit & unit, Battle::Actions & actions )
        {
            if ( ( arena.GetCurrentForce().GetControl() & CONTROL_HUMAN ) == 0 ) {
                return false;
            }

            arena.planAutomaticTurn( unit, actions );
            return true;
        }
    }

    bool RunBotPlaytest( const BotPlayOptions & options, BotPlayResult & result )
    {
        result = BotPlayResult{};

        if ( options.mapPath.empty() || options.maxDays == 0 ) {
            std::cerr << "Invalid bot playtest options." << std::endl;
            return false;
        }

        Settings & conf = Settings::Get();
        World & currentWorld = World::Get();

        Rand::CurrentThreadRandomDevice() = Rand::PCG32( options.seed );

        Maps::FileInfo mapInfo;
        if ( !mapInfo.readResurrectionMap( options.mapPath, false, fheroes2::SupportedLanguage::English ) ) {
            std::cerr << "Failed to read map file: " << options.mapPath << std::endl;
            return false;
        }

        const bool previousHeadless = Game::isHeadlessMode();
        const bool previousAutoResolve = conf.BattleAutoResolve();
        struct BotModeRestorer
        {
            bool headless;
            bool autoResolve;

            ~BotModeRestorer()
            {
                Game::setHeadlessMode( headless );
                Settings::Get().setBattleAutoResolve( autoResolve );
            }
        };
        const BotModeRestorer modeRestorer{ previousHeadless, previousAutoResolve };

        Game::setHeadlessMode( true );
        conf.setBattleAutoResolve( true );
        conf.SetGameType( Game::TYPE_HOTSEAT | Game::TYPE_SIMULTANEOUS );
        conf.setCurrentMapInfo( std::move( mapInfo ) );

        std::vector<PlayerColor> humanColors;
        if ( !configurePlayers( conf.getCurrentMapInfo(), options.playerCount, humanColors ) ) {
            return false;
        }

        if ( !currentWorld.loadResurrectionMap( conf.getCurrentMapInfo().filename ) ) {
            std::cerr << "Failed to load map into world: " << options.mapPath << std::endl;
            return false;
        }

        GameOver::Result::Get().Reset();
        for ( const PlayerColor color :
              { PlayerColor::BLUE, PlayerColor::GREEN, PlayerColor::RED, PlayerColor::YELLOW, PlayerColor::ORANGE, PlayerColor::PURPLE, PlayerColor::NONE } ) {
            currentWorld.GetKingdom( color ).PuzzleMaps().resetTileOrder();
        }
        for ( const Player * player : conf.GetPlayers() ) {
            if ( player != nullptr ) {
                currentWorld.ClearFog( player->GetColor() );
            }
        }

        GameOver::Result & gameResult = GameOver::Result::Get();

        uint32_t promptResponses = 0;
        ResolutionPromptRequester promptRequester = [&promptResponses, &options]( const ResolutionPrompt & prompt ) -> std::optional<std::vector<DecisionOrder>> {
            ++promptResponses;
            return Game::Bot::makeDecision( prompt, options.seed ^ promptResponses );
        };

        fheroes2::GameMode mode = fheroes2::GameMode::END_TURN;

        for ( uint32_t day = 0; day < options.maxDays; ++day ) {
            currentWorld.NewDay();
            const uint64_t dayStartHash = Game::HashAuthoritativeWorldState();

            mode = gameResult.checkGameOver();
            if ( mode != fheroes2::GameMode::CANCEL ) {
                result.gameEnded = true;
                break;
            }

            std::vector<Player *> players = sortedPlayers();

            for ( const Player * player : players ) {
                if ( player == nullptr || player->GetControl() != CONTROL_HUMAN ) {
                    continue;
                }

                Kingdom & kingdom = currentWorld.GetKingdom( player->GetColor() );
                if ( !kingdom.isPlay() ) {
                    continue;
                }

                kingdom.ActionBeforeTurn();
                kingdom.ActionNewDayResourceUpdate( nullptr );
            }

            std::vector<PlayerColor> activeHumanColors;
            for ( const PlayerColor color : humanColors ) {
                if ( currentWorld.GetKingdom( color ).isPlay() ) {
                    activeHumanColors.push_back( color );
                }
            }

            if ( !activeHumanColors.empty() ) {
                SimultaneousTurnSessionCallbacks callbacks;
                callbacks.collectOrders = [&options, day, &result]( const PlayerColor color, TurnOrders & orders, const bool ) -> fheroes2::GameMode {
                    Game::Bot::collectOrders( color, orders, options.seed, day + 1 );
                    result.ordersSubmitted += static_cast<uint32_t>( orders.orders.size() );
                    return fheroes2::GameMode::END_TURN;
                };
                callbacks.beforeResolve = []( const PlayerColor color ) { Settings::Get().SetCurrentColor( color ); };

                ResolutionPromptRequesterScope promptScope( &promptRequester );
                Battle::CommandProvider battleProvider = []( const Battle::Arena & arena, const Battle::Unit & unit, Battle::Actions & actions ) {
                    return Game::Bot::planBattleTurn( arena, unit, actions );
                };
                const BattleCommandProviderScope battleScope( &battleProvider );

                const SimultaneousTurnSessionResult sessionResult = RunSimultaneousTurnSession( activeHumanColors, false, false, std::move( callbacks ) );
                mode = sessionResult.mode;

                for ( const TurnResolutionResult & resolution : sessionResult.resolutionResults ) {
                    result.resolvedBattles += static_cast<uint32_t>( resolution.battles.size() );
                }

                if ( mode != fheroes2::GameMode::END_TURN ) {
                    result.gameEnded = true;
                    break;
                }
            }

            players = sortedPlayers();
            for ( const Player * player : players ) {
                if ( player == nullptr || player->GetControl() == CONTROL_HUMAN ) {
                    continue;
                }

                const PlayerColor color = player->GetColor();
                Kingdom & kingdom = currentWorld.GetKingdom( color );
                if ( !kingdom.isPlay() ) {
                    continue;
                }

                conf.SetCurrentColor( color );
                kingdom.ActionNewDayResourceUpdate( nullptr );
                kingdom.ActionBeforeTurn();

                mode = AI::Planner::Get().KingdomTurn( kingdom );
                if ( mode != fheroes2::GameMode::END_TURN ) {
                    result.gameEnded = true;
                    break;
                }

                mode = gameResult.checkGameOver();
                if ( mode != fheroes2::GameMode::CANCEL ) {
                    result.gameEnded = true;
                    break;
                }
            }

            if ( result.gameEnded ) {
                break;
            }

            if ( Game::HashAuthoritativeWorldState() == dayStartHash ) {
                ++result.stalledDays;
                std::cerr << "Bot playtest stalled on day " << currentWorld.CountDay() << ": no authoritative state change." << std::endl;
            }

            result.days = currentWorld.CountDay();
        }

        result.days = currentWorld.CountDay();
        result.finalStateHash = Game::HashAuthoritativeWorldState();
        result.promptResponses = promptResponses;

        std::cout << "Bot playtest: day " << result.days << ", orders " << result.ordersSubmitted << ", prompts " << result.promptResponses << ", battles "
                  << result.resolvedBattles << ", stalled days " << result.stalledDays << ", state hash " << result.finalStateHash
                  << ( result.gameEnded ? " (game ended)" : "" ) << '\n';

        return result.days > 0 && result.finalStateHash != 0 && result.stalledDays == 0;
    }
}
