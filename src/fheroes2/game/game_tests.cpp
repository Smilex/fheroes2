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

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ai_hero_action.h"
#include "army.h"
#include "army_troop.h"
#include "artifact.h"
#include "battle.h"
#include "battle_arena.h"
#include "battle_army.h"
#include "battle_command.h"
#include "castle.h"
#include "color.h"
#include "dialog.h"
#include "direction.h"
#include "game.h"
#include "game_bot_playtest.h"
#include "game_io.h"
#include "game_messages.h"
#include "game_network.h"
#include "game_over.h"
#include "game_session.h"
#include "game_turn_orders.h"
#include "gns_transport.h"
#include "ground.h"
#include "heroes.h"
#include "kingdom.h"
#include "lobby.h"
#include "loopback_transport.h"
#include "map_format_info.h"
#include "maps.h"
#include "maps_fileinfo.h"
#include "maps_tiles.h"
#include "maps_tiles_helper.h"
#include "monster.h"
#include "mp2.h"
#include "players.h"
#include "port_mapping.h"
#include "protocol.h"
#include "puzzle.h"
#include "rand.h"
#include "resource.h"
#include "route.h"
#include "serialize.h"
#include "session.h"
#include "settings.h"
#include "skill.h"
#include "spell.h"
#include "system.h"
#include "ui_dialog.h"
#include "world.h"

namespace
{
    using TestBody = std::function<bool()>;

    struct TestCase
    {
        std::string name;
        TestBody run;
    };

    void resetHarnessRandom()
    {
        Rand::CurrentThreadRandomDevice() = Rand::PCG32( 0x5F3759DFULL );
    }

    bool loadMapFixture( const std::string & mapPath, std::vector<PlayerColor> & humanColors )
    {
        resetHarnessRandom();

        Settings & conf = Settings::Get();
        World & currentWorld = World::Get();

        Maps::FileInfo mapInfo;
        if ( !mapInfo.readResurrectionMap( mapPath, false, fheroes2::SupportedLanguage::English ) ) {
            std::cerr << "Failed to read map file: " << mapPath << std::endl;
            return false;
        }

        conf.SetGameType( Game::TYPE_HOTSEAT | Game::TYPE_SIMULTANEOUS );
        if ( !isSimultaneousTurnMode( conf ) ) {
            std::cerr << "Simultaneous turn mode flag is not active." << std::endl;
            return false;
        }

        conf.setCurrentMapInfo( std::move( mapInfo ) );

        int humanCount = 0;
        for ( Player * player : conf.GetPlayers() ) {
            if ( humanCount < 2 ) {
                player->SetControl( CONTROL_HUMAN );
                ++humanCount;
            }
            else {
                player->SetControl( CONTROL_AI );
            }
        }

        if ( humanCount < 2 ) {
            std::cerr << "Map does not provide at least two players: " << mapPath << std::endl;
            return false;
        }

        conf.GetPlayers().SetStartGame();

        if ( !currentWorld.loadResurrectionMap( conf.getCurrentMapInfo().filename ) ) {
            std::cerr << "Failed to load map into world: " << mapPath << std::endl;
            return false;
        }

        GameOver::Result::Get().Reset();
        currentWorld.NewDay();

        for ( const PlayerColor color : { PlayerColor::BLUE, PlayerColor::GREEN, PlayerColor::RED, PlayerColor::YELLOW, PlayerColor::ORANGE,
                                          PlayerColor::PURPLE, PlayerColor::NONE } ) {
            currentWorld.GetKingdom( color ).PuzzleMaps().resetTileOrder();
        }

        humanColors = PlayerColorsVector( conf.GetPlayers().GetColors( CONTROL_HUMAN ) );
        for ( const PlayerColor color : humanColors ) {
            currentWorld.ClearFog( color );
        }

        return !humanColors.empty();
    }

    Heroes * findHeroForColor( const PlayerColor color, const int32_t heroId = -1, const bool mustBeMovable = false )
    {
        for ( Heroes * hero : World::Get().GetKingdom( color ).GetHeroes() ) {
            if ( hero == nullptr || !hero->isActive() ) {
                continue;
            }
            if ( heroId >= 0 && hero->GetID() != heroId ) {
                continue;
            }
            if ( mustBeMovable && !hero->MayStillMove( true, true ) ) {
                continue;
            }
            return hero;
        }
        return nullptr;
    }

    bool isSafeTile( const int32_t index )
    {
        World & currentWorld = World::Get();
        if ( !Maps::isValidAbsIndex( index ) ) {
            return false;
        }

        const Maps::Tile & tile = currentWorld.getTile( index );
        if ( tile.getHero() != nullptr ) {
            return false;
        }
        if ( MP2::isInGameActionObject( tile.getMainObjectType(), false ) || MP2::isPickupObject( tile.getMainObjectType() )
             || tile.getMainObjectType() == MP2::OBJ_MONSTER || tile.getMainObjectType() == MP2::OBJ_CASTLE ) {
            return false;
        }
        if ( !Maps::getMonstersProtectingTile( index, false ).empty() ) {
            return false;
        }

        return tile.getMainObjectType() == MP2::OBJ_NONE;
    }

    bool orderIsSafe( const Heroes & hero, const PlayerOrder & order )
    {
        if ( order.path.empty() || !isSafeTile( order.tileIndex ) ) {
            return false;
        }

        for ( const Route::Step & step : order.path ) {
            if ( !isSafeTile( step.GetIndex() ) || !Maps::getMonstersProtectingTile( step.GetIndex(), false ).empty() ) {
                return false;
            }
        }

        return hero.GetColor() != PlayerColor::NONE;
    }

    int32_t findOpenHorizontalRun()
    {
        World & currentWorld = World::Get();
        const int32_t mapWidth = currentWorld.w();
        const int32_t mapHeight = currentWorld.h();

        for ( int32_t y = 0; y < mapHeight; ++y ) {
            for ( int32_t x = 0; x + 4 < mapWidth; ++x ) {
                bool runIsOpen = true;
                for ( int32_t offset = 0; offset < 5; ++offset ) {
                    const int32_t index = y * mapWidth + x + offset;
                    if ( !isSafeTile( index ) || currentWorld.getTile( index ).isWater() ) {
                        runIsOpen = false;
                        break;
                    }
                }

                if ( runIsOpen ) {
                    return y * mapWidth + x;
                }
            }
        }

        return -1;
    }

    int32_t findHiddenOpenRun( const PlayerColorsSet observerColors )
    {
        World & currentWorld = World::Get();
        const int32_t mapWidth = currentWorld.w();
        const int32_t mapHeight = currentWorld.h();

        for ( int32_t y = 0; y < mapHeight; ++y ) {
            for ( int32_t x = 0; x + 4 < mapWidth; ++x ) {
                bool runIsOpen = true;
                for ( int32_t offset = 0; offset < 5; ++offset ) {
                    const int32_t index = y * mapWidth + x + offset;
                    if ( !isSafeTile( index ) || currentWorld.getTile( index ).isWater() || Maps::isTileVisibleForColors( index, observerColors ) ) {
                        runIsOpen = false;
                        break;
                    }
                }

                if ( runIsOpen ) {
                    return y * mapWidth + x;
                }
            }
        }

        return -1;
    }

    void relocateHeroesToOpenRun( Heroes & hero0, Heroes & hero1, const int32_t runStart )
    {
        World & currentWorld = World::Get();

        hero0.GetPath().Reset();
        hero0.SetMove( false );
        hero1.GetPath().Reset();
        hero1.SetMove( false );

        hero0.Move2Dest( runStart );
        hero1.Move2Dest( runStart + 4 );

        currentWorld.resetPathfinder();

        for ( const PlayerColor color : PlayerColorsVector( Settings::Get().GetPlayers().GetColors( CONTROL_HUMAN ) ) ) {
            currentWorld.ClearFog( color );
        }
    }

    bool makeOrderFromCandidates( TurnOrders & orders, Heroes & hero, const std::vector<int32_t> & candidates, int32_t & destinationOut )
    {
        if ( !hero.MayStillMove( true, true ) ) {
            return false;
        }

        for ( const int32_t destination : candidates ) {
            if ( destination == hero.GetIndex() ) {
                continue;
            }

            TurnOrders candidate;
            candidate.color = orders.color;
            if ( !collectHeroMoveOrder( candidate, hero, destination ) ) {
                continue;
            }

            const PlayerOrder * order = candidate.findHeroMove( hero.GetID() );
            if ( order == nullptr || !orderIsSafe( hero, *order ) ) {
                continue;
            }

            if ( Route::calculatePathPenalty( order->path ) > hero.GetMovePoints() ) {
                continue;
            }

            orders = std::move( candidate );
            destinationOut = destination;
            return true;
        }

        return false;
    }

    int runTestCases( const std::vector<TestCase> & cases, const std::string & filter )
    {
        int passed = 0;
        int failed = 0;
        int skipped = 0;

        for ( const TestCase & test : cases ) {
            if ( !filter.empty() && test.name.find( filter ) == std::string::npos ) {
                ++skipped;
                continue;
            }

            std::cout << "[ RUN      ] " << test.name << '\n';

            const auto start = std::chrono::steady_clock::now();
            bool result = false;
            try {
                result = test.run();
            }
            catch ( const std::exception & ex ) {
                std::cerr << "Exception: " << ex.what() << '\n';
            }
            catch ( ... ) {
                std::cerr << "Unknown exception\n";
            }

            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - start ).count();
            if ( result ) {
                std::cout << "[       OK ] " << test.name << " (" << elapsed << " ms)\n";
                ++passed;
            }
            else {
                std::cout << "[  FAILED  ] " << test.name << " (" << elapsed << " ms)\n";
                ++failed;
            }
        }

        std::cout << "[==========] " << passed << " passed, " << failed << " failed, " << skipped << " filtered out\n";

        if ( passed + failed == 0 ) {
            std::cerr << "No tests matched filter '" << filter << "'." << std::endl;
            return false;
        }

        return failed == 0;
    }

    bool testStateSerializationRoundtrip( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        const uint64_t initialHash = Game::HashWorldState();
        const std::vector<uint8_t> serialized = Game::SerializeWorldState();
        if ( serialized.empty() || initialHash == 0 ) {
            return false;
        }

        if ( !Game::DeserializeWorldState( serialized ) ) {
            return false;
        }

        const uint64_t roundTripHash = Game::HashWorldState();
        std::cout << "  serialized bytes: " << serialized.size() << ", hash: " << initialHash << '\n';
        return roundTripHash == initialHash && currentWorld.GetDay() > 0;
    }

    bool testStateRepeatRun( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }
        const uint64_t firstHash = Game::HashWorldState();

        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }
        const uint64_t secondHash = Game::HashWorldState();

        return firstHash != 0 && firstHash == secondHash;
    }

    bool testOrderCollectionNoMutation( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        const uint64_t beforeHash = Game::HashWorldState();
        bool created = false;

        for ( const PlayerColor color : humanColors ) {
            for ( Heroes * hero : currentWorld.GetKingdom( color ).GetHeroes() ) {
                if ( hero == nullptr || !hero->MayStillMove( true, true ) ) {
                    continue;
                }

                TurnOrders orders;
                orders.color = color;
                for ( size_t tileIndex = 0; tileIndex < currentWorld.getSize(); ++tileIndex ) {
                    if ( collectHeroMoveOrder( orders, *hero, static_cast<int32_t>( tileIndex ) ) ) {
                        created = true;
                        break;
                    }
                }
                if ( created ) {
                    break;
                }
            }
            if ( created ) {
                break;
            }
        }

        return created && ( Game::HashWorldState() == beforeHash );
    }

    bool testHeroSleepOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        const bool wasSleeping = hero->Modes( Heroes::SLEEPER );
        TurnOrders orders;
        orders.color = hero->GetColor();
        const uint64_t beforeHash = Game::HashWorldState();
        setActiveOrderCollection( &orders );
        const bool collected = collectHeroActionOrder( orders, *hero, OrderType::ToggleSleep );
        const bool pendingSleeping = hero->isSleeping();
        setActiveOrderCollection( nullptr );
        if ( !collected || Game::HashWorldState() != beforeHash || pendingSleeping == wasSleeping ) {
            return false;
        }

        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        return mode == fheroes2::GameMode::CANCEL && ( hero->Modes( Heroes::SLEEPER ) != wasSleeping ) && hero->isSleeping() == pendingSleeping;
    }

    bool testOrderSerialization( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        const std::array<OrderType, 15> allOrderTypes = { OrderType::MoveHero,         OrderType::DefaultHeroAction, OrderType::DigArtifact,
                                                          OrderType::CastSpell,        OrderType::ToggleSleep,       OrderType::BuildCastle,
                                                          OrderType::RecruitCastleMonster, OrderType::RecruitCastleHero, OrderType::BuyCastleBoat,
                                                          OrderType::BuySpellBook,     OrderType::MarketplaceTrade,  OrderType::DismissHero,
                                                          OrderType::SetHeroArmy,      OrderType::SetHeroArtifacts,  OrderType::SetCastleArmy };

        TurnOrders wireOrders;
        wireOrders.color = humanColors[0];

        for ( size_t i = 0; i < allOrderTypes.size(); ++i ) {
            PlayerOrder order;
            order.type = allOrderTypes[i];
            order.heroId = static_cast<int32_t>( i );
            order.tileIndex = static_cast<int32_t>( i + 100 );
            order.spellId = static_cast<int32_t>( i + 1 );
            order.targetIndex = static_cast<int32_t>( i + 2 );
            order.objectIndex = static_cast<int32_t>( i + 3 );
            order.secondaryIndex = static_cast<int32_t>( i + 4 );
            order.count = static_cast<uint32_t>( i + 5 );
            order.count2 = static_cast<uint32_t>( i + 6 );
            order.pathShown = ( i % 2 == 0 );
            order.payload = { static_cast<uint8_t>( i ), 0xAB, 0xCD };
            order.destinationObjectType = MP2::OBJ_MONSTER;
            order.destinationObjectOwner = ( i % 2 == 0 ) ? PlayerColor::BLUE : PlayerColor::NONE;
            const int32_t stepFrom = static_cast<int32_t>( i + 200 ) + World::Get().w();
            order.path.push_back( Route::Step( static_cast<int32_t>( i + 200 ), stepFrom, Direction::TOP, static_cast<uint32_t>( i + 7 ) ) );
            wireOrders.orders.push_back( std::move( order ) );
        }

        const std::vector<uint8_t> wireBytes = serializeTurnOrders( wireOrders );
        TurnOrders decoded;
        if ( wireBytes.empty() || !deserializeTurnOrders( wireBytes, decoded ) || decoded.orders.size() != allOrderTypes.size() ) {
            return false;
        }

        for ( size_t i = 0; i < allOrderTypes.size(); ++i ) {
            const PlayerOrder & order = decoded.orders[i];
            if ( order.type != allOrderTypes[i] || order.heroId != static_cast<int32_t>( i ) || order.tileIndex != static_cast<int32_t>( i + 100 )
                 || order.spellId != static_cast<int32_t>( i + 1 ) || order.targetIndex != static_cast<int32_t>( i + 2 )
                 || order.objectIndex != static_cast<int32_t>( i + 3 ) || order.secondaryIndex != static_cast<int32_t>( i + 4 )
                 || order.count != static_cast<uint32_t>( i + 5 ) || order.count2 != static_cast<uint32_t>( i + 6 )
                 || order.pathShown != ( i % 2 == 0 ) || order.payload.size() != 3 || order.path.size() != 1
                 || order.path.front().GetIndex() != static_cast<int32_t>( i + 200 ) || order.path.front().GetFrom() != static_cast<int32_t>( i + 200 ) + World::Get().w()
                 || order.path.front().GetPenalty() != static_cast<uint32_t>( i + 7 ) || order.destinationObjectType != MP2::OBJ_MONSTER
                 || order.destinationObjectOwner != ( ( i % 2 == 0 ) ? PlayerColor::BLUE : PlayerColor::NONE )
                 || order.payload != std::vector<uint8_t>{ static_cast<uint8_t>( i ), 0xAB, 0xCD } ) {
                return false;
            }
        }

        return serializeTurnOrders( decoded ) == wireBytes;
    }

    bool testDecisionButtonsAndCount( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        TurnResolutionResult result;
        std::vector<DecisionOrder> provided;
        DecisionOrder yes;
        yes.type = DecisionType::ButtonChoice;
        yes.value = Dialog::YES;
        provided.push_back( yes );

        DecisionOrder count;
        count.type = DecisionType::IntegerChoice;
        count.value = 7;
        count.accepted = true;
        provided.push_back( count );

        const ResolutionDecisionScope scope( result, &provided );
        const int choice = fheroes2::showStandardTextMessage( "test", "yes or no", Dialog::YES | Dialog::NO );
        const int acknowledgement = fheroes2::showStandardTextMessage( "test", "ok", Dialog::OK );
        int32_t selectedCount = 0;
        const bool countAccepted = Dialog::SelectCount( "test count", 1, 10, selectedCount );

        return choice == Dialog::YES && acknowledgement == Dialog::OK && countAccepted && selectedCount == 7 && result.decisions.size() == 2
               && result.decisions[0].type == DecisionType::ButtonChoice && result.decisions[0].value == Dialog::YES
               && result.decisions[1].type == DecisionType::IntegerChoice && result.decisions[1].value == 7;
    }

    bool testDecisionTextInputForwarding( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        bool sawPrompt = false;
        const ResolutionPromptRequester requester = [&sawPrompt]( const ResolutionPrompt & prompt ) -> std::optional<std::vector<DecisionOrder>> {
            if ( prompt.type != ResolutionPromptType::TextInput || prompt.header != "Riddle" || prompt.maxLength != 0 || prompt.multiLine ) {
                return std::nullopt;
            }
            sawPrompt = true;
            DecisionOrder decision;
            decision.type = DecisionType::TextInput;
            decision.accepted = true;
            const std::string answer = "Sword";
            decision.payload.assign( answer.begin(), answer.end() );
            return std::vector<DecisionOrder>{ decision };
        };

        TurnResolutionResult result;
        std::string answer;
        bool accepted = false;
        {
            const ResolutionDecisionScope decisionScope( result );
            const ResolutionPromptRequesterScope requesterScope( &requester );
            accepted = Dialog::inputString( fheroes2::Text{ "Riddle", fheroes2::FontType::normalYellow() },
                                            fheroes2::Text{ "Your answer?", fheroes2::FontType::normalWhite() }, answer, 0, false, {} );
        }

        return sawPrompt && accepted && answer == "Sword" && result.decisions.size() == 1 && result.decisions[0].type == DecisionType::TextInput
               && result.decisions[0].accepted
               && std::string( result.decisions[0].payload.begin(), result.decisions[0].payload.end() ) == "Sword";
    }

    bool testDecisionMarketplace( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Kingdom & kingdom = currentWorld.GetKingdom( humanColors[0] );
        kingdom.AddFundsResource( Funds( Resource::WOOD, 10 ) );

        const int32_t woodBefore = kingdom.GetFunds().wood;
        const int32_t goldBefore = kingdom.GetFunds().gold;

        TurnResolutionResult result;
        std::vector<DecisionOrder> provided;
        DecisionOrder trade;
        trade.type = DecisionType::MarketplaceTrade;
        trade.objectIndex = Resource::WOOD;
        trade.secondaryIndex = Resource::GOLD;
        trade.count = 1;
        trade.count2 = 7;
        provided.push_back( trade );

        {
            const ResolutionDecisionScope scope( result, &provided );
            Dialog::Marketplace( kingdom, false );
        }

        return static_cast<int32_t>( kingdom.GetFunds().wood ) == woodBefore - 1 && static_cast<int32_t>( kingdom.GetFunds().gold ) == goldBefore + 7
               && result.decisions.size() == 1 && result.decisions[0].type == DecisionType::MarketplaceTrade
               && result.decisions[0].objectIndex == Resource::WOOD && result.decisions[0].secondaryIndex == Resource::GOLD && result.decisions[0].count == 1
               && result.decisions[0].count2 == 7;
    }

    bool testDecisionMarketplaceDuringOrderCollection( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Kingdom & kingdom = currentWorld.GetKingdom( humanColors[0] );
        kingdom.AddFundsResource( Funds( Resource::WOOD, 10 ) );

        TurnOrders activeOrders;
        activeOrders.color = humanColors[0];
        setActiveOrderCollection( &activeOrders );

        TurnResolutionResult result;
        bool traded = false;
        {
            const ResolutionDecisionScope scope( result, nullptr );
            traded = executeMarketplaceTrade( kingdom, Resource::WOOD, Resource::GOLD, 1, 7 );
        }
        setActiveOrderCollection( nullptr );

        return traded && activeOrders.orders.empty() && result.decisions.size() == 1 && result.decisions[0].type == DecisionType::MarketplaceTrade
               && result.decisions[0].objectIndex == Resource::WOOD && result.decisions[0].secondaryIndex == Resource::GOLD
               && result.decisions[0].count == 1 && result.decisions[0].count2 == 7;
    }

    bool testDecisionArmyJoinWithCost( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        TurnResolutionResult result;
        std::vector<DecisionOrder> provided;
        DecisionOrder join;
        join.type = DecisionType::ButtonChoice;
        join.value = Dialog::YES;
        provided.push_back( join );

        bool joined = false;
        {
            const ResolutionDecisionScope scope( result, &provided );
            joined = Dialog::ArmyJoinWithCost( Troop( Monster( Monster::PEASANT ), 10 ), 10, 100 ) == Dialog::YES;
        }

        return joined && result.decisions.size() == 1 && result.decisions[0].type == DecisionType::ButtonChoice && result.decisions[0].value == Dialog::YES;
    }

    bool testDiplomacyMonsterJoin( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.empty() ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( runStart < 0 || hero == nullptr ) {
            return false;
        }

        hero->GetPath().Reset();
        hero->SetMove( false );
        hero->Move2Dest( runStart );
        currentWorld.ClearFog( hero->GetColor() );
        hero->GetArmy().Clean();
        hero->GetArmy().JoinTroop( Monster( Monster::PEASANT ), 100, false );
        hero->LearnSkill( Skill::Secondary( Skill::Secondary::DIPLOMACY, Skill::Level::EXPERT ) );
        hero->GetKingdom().AddFundsResource( Funds( Resource::GOLD, 10000 ) );

        const int32_t monsterTileIndex = runStart + 1;
        Maps::setMonsterOnTile( currentWorld.getTile( monsterTileIndex ), Monster( Monster::PEASANT ), 5 );
        Maps::setMonsterOnTileJoinCondition( currentWorld.getTile( monsterTileIndex ), Monster::JOIN_CONDITION_MONEY );
        currentWorld.resetPathfinder();

        const uint32_t peasantCountBefore = hero->GetArmy().GetCountMonsters( Monster( Monster::PEASANT ) );
        const int32_t goldBefore = hero->GetKingdom().GetFunds().gold;

        TurnOrders orders;
        orders.color = hero->GetColor();
        if ( !collectHeroMoveOrder( orders, *hero, monsterTileIndex ) ) {
            return false;
        }

        std::vector<DecisionOrder> provided;
        DecisionOrder join;
        join.type = DecisionType::ButtonChoice;
        join.value = Dialog::YES;
        provided.push_back( join );

        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false, &provided );
        const uint32_t peasantCountAfter = hero->GetArmy().GetCountMonsters( Monster( Monster::PEASANT ) );
        return mode == fheroes2::GameMode::CANCEL && peasantCountAfter == peasantCountBefore + 5 && hero->GetKingdom().GetFunds().gold < goldBefore
               && currentWorld.getTile( monsterTileIndex ).getMainObjectType() != MP2::OBJ_MONSTER && !result.decisions.empty()
               && result.decisions.front().type == DecisionType::ButtonChoice && result.decisions.front().value == Dialog::YES;
    }

    bool testDecisionGoldOrExp( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        TurnResolutionResult result;
        std::vector<DecisionOrder> provided;
        DecisionOrder gold;
        gold.type = DecisionType::ButtonChoice;
        gold.value = Dialog::YES;
        provided.push_back( gold );

        bool tookGold = false;
        {
            const ResolutionDecisionScope scope( result, &provided );
            tookGold = Dialog::SelectGoldOrExp( "test", "test", 100, 100, *hero );
        }

        return tookGold && result.decisions.size() == 1 && result.decisions[0].type == DecisionType::ButtonChoice && result.decisions[0].value == Dialog::YES;
    }

    bool testDecisionRecruitMonster( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        TurnResolutionResult result;
        std::vector<DecisionOrder> provided;
        DecisionOrder recruit;
        recruit.type = DecisionType::RecruitMonster;
        recruit.objectIndex = Monster::PEASANT;
        recruit.count = 5;
        provided.push_back( recruit );

        Troop recruited;
        {
            const ResolutionDecisionScope scope( result, &provided );
            recruited = Dialog::RecruitMonster( Monster( Monster::PEASANT ), 10, false, 0 );
        }

        return recruited.GetCount() == 5 && recruited.GetID() == Monster::PEASANT && result.decisions.size() == 1
               && result.decisions[0].type == DecisionType::RecruitMonster && result.decisions[0].objectIndex == Monster::PEASANT && result.decisions[0].count == 5;
    }

    bool testDecisionArenaSkill( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        TurnResolutionResult result;
        std::vector<DecisionOrder> provided;
        DecisionOrder skill;
        skill.type = DecisionType::IntegerChoice;
        skill.value = Skill::Primary::DEFENSE;
        skill.accepted = true;
        provided.push_back( skill );

        int selected = Skill::Primary::UNKNOWN;
        {
            const ResolutionDecisionScope scope( result, &provided );
            selected = Dialog::SelectSkillFromArena();
        }

        return selected == Skill::Primary::DEFENSE && result.decisions.size() == 1 && result.decisions[0].type == DecisionType::IntegerChoice
               && result.decisions[0].value == Skill::Primary::DEFENSE;
    }

    bool testDecisionLevelUpSkill( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        TurnResolutionResult result;
        std::vector<DecisionOrder> provided;
        DecisionOrder skill;
        skill.type = DecisionType::IntegerChoice;
        skill.value = Skill::Secondary::WISDOM;
        skill.accepted = true;
        provided.push_back( skill );

        int selected = Skill::Secondary::UNKNOWN;
        {
            const ResolutionDecisionScope scope( result, &provided );
            selected = Dialog::LevelUpSelectSkill( "test", Skill::Primary::ATTACK, Skill::Secondary(), Skill::Secondary(), *hero );
        }

        return selected == Skill::Secondary::WISDOM && result.decisions.size() == 1 && result.decisions[0].type == DecisionType::IntegerChoice
               && result.decisions[0].value == Skill::Secondary::WISDOM;
    }

    void configureCastle( Castle & castle, const std::vector<uint32_t> & builtBuildings )
    {
        Maps::Map_Format::CastleMetadata metadata;
        metadata.customBuildings = true;
        metadata.builtBuildings = builtBuildings;
        castle.loadFromResurrectionMap( metadata );
    }

    bool findMeetingHeroes( const std::vector<PlayerColor> & humanColors, Heroes *& first, Heroes *& second )
    {
        World & currentWorld = World::Get();
        for ( const PlayerColor color : humanColors ) {
            first = nullptr;
            second = nullptr;
            for ( Heroes * hero : currentWorld.GetKingdom( color ).GetHeroes() ) {
                if ( hero == nullptr || !hero->isActive() || !hero->GetArmy().isValid() ) {
                    continue;
                }
                if ( first == nullptr ) {
                    first = hero;
                }
                else if ( second == nullptr ) {
                    second = hero;
                    break;
                }
            }
            if ( first != nullptr && second != nullptr ) {
                return true;
            }
        }

        first = nullptr;
        second = nullptr;
        return false;
    }

    void configureMeetingHeroes( Heroes & first, Heroes & second )
    {
        first.GetArmy().Clean();
        second.GetArmy().Clean();
        first.GetArmy().JoinTroop( Monster( Monster::PEASANT ), 10, false );
        second.GetArmy().JoinTroop( Monster( Monster::ARCHER ), 7, false );

        first.GetBagArtifacts() = BagArtifacts();
        second.GetBagArtifacts() = BagArtifacts();
        first.GetBagArtifacts().PushArtifact( Artifact( Artifact::ULTIMATE_SWORD ) );
        first.GetBagArtifacts().PushArtifact( Artifact( Artifact::MAGIC_BOOK ) );
        second.GetBagArtifacts().PushArtifact( Artifact( Artifact::GAMBLER_LUCKY_COIN ) );
    }

    bool testMeetingDecisionActions( const std::string & mapPath )
    {
        const std::array<MeetingAction, 6> actions = { MeetingAction::MoveArmyToFirst,      MeetingAction::MoveArmyToSecond,
                                                       MeetingAction::SwapArmies,           MeetingAction::MoveArtifactsToFirst,
                                                       MeetingAction::MoveArtifactsToSecond, MeetingAction::SwapArtifacts };

        for ( const MeetingAction action : actions ) {
            std::vector<PlayerColor> humanColors;
            if ( !loadMapFixture( mapPath, humanColors ) ) {
                return false;
            }

            Heroes * first = nullptr;
            Heroes * second = nullptr;
            if ( !findMeetingHeroes( humanColors, first, second ) ) {
                return false;
            }

            configureMeetingHeroes( *first, *second );

            const std::vector<uint8_t> preState = Game::SerializeWorldState();
            const uint64_t preHash = Game::HashWorldState();

            TurnOrders orders;
            orders.color = first->GetColor();
            if ( !collectHeroActionOrder( orders, *first, OrderType::DefaultHeroAction, second->GetIndex() ) ) {
                return false;
            }

            const DecisionOrder decision = makeMeetingActionDecision( action );
            std::vector<DecisionOrder> provided{ decision };
            TurnResolutionResult result;
            const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false, &provided );
            const uint64_t postHash = Game::HashWorldState();

            bool actionApplied = false;
            switch ( action ) {
            case MeetingAction::MoveArmyToFirst:
                actionApplied = first->GetArmy().GetCountMonsters( Monster( Monster::PEASANT ) ) == 10
                                && first->GetArmy().GetCountMonsters( Monster( Monster::ARCHER ) ) == 6
                                && second->GetArmy().GetCountMonsters( Monster( Monster::ARCHER ) ) == 1;
                break;
            case MeetingAction::MoveArmyToSecond:
                actionApplied = first->GetArmy().GetCountMonsters( Monster( Monster::PEASANT ) ) == 1
                                && second->GetArmy().GetCountMonsters( Monster( Monster::PEASANT ) ) == 9
                                && second->GetArmy().GetCountMonsters( Monster( Monster::ARCHER ) ) == 7;
                break;
            case MeetingAction::SwapArmies:
                actionApplied = first->GetArmy().GetCountMonsters( Monster( Monster::ARCHER ) ) == 7
                                && second->GetArmy().GetCountMonsters( Monster( Monster::PEASANT ) ) == 10;
                break;
            case MeetingAction::MoveArtifactsToFirst:
                actionApplied = first->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::ULTIMATE_SWORD ) )
                                && first->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::GAMBLER_LUCKY_COIN ) )
                                && first->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::MAGIC_BOOK ) )
                                && second->GetBagArtifacts().CountArtifacts() == 0;
                break;
            case MeetingAction::MoveArtifactsToSecond:
                actionApplied = first->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::MAGIC_BOOK ) )
                                && !first->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::ULTIMATE_SWORD ) )
                                && second->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::ULTIMATE_SWORD ) )
                                && second->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::GAMBLER_LUCKY_COIN ) );
                break;
            case MeetingAction::SwapArtifacts:
                actionApplied = first->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::MAGIC_BOOK ) )
                                && first->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::GAMBLER_LUCKY_COIN ) )
                                && !first->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::ULTIMATE_SWORD ) )
                                && second->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::ULTIMATE_SWORD ) )
                                && !second->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::MAGIC_BOOK ) );
                break;
            default:
                break;
            }

            if ( !actionApplied || mode != fheroes2::GameMode::CANCEL || postHash == preHash || result.decisions.size() != 1
                 || result.decisions[0].type != DecisionType::MeetingAction || result.decisions[0].value != static_cast<int32_t>( action ) ) {
                return false;
            }

            if ( !Game::DeserializeWorldState( preState ) ) {
                return false;
            }

            std::vector<DecisionOrder> replayProvided{ decision };
            TurnResolutionResult replayResult;
            if ( Game::ResolveTurnOrders( orders, replayResult, false, &replayProvided ) != fheroes2::GameMode::CANCEL
                 || Game::HashWorldState() != postHash || replayResult.decisions.size() != 1
                 || replayResult.decisions[0].type != DecisionType::MeetingAction || replayResult.decisions[0].value != static_cast<int32_t>( action ) ) {
                return false;
            }
        }

        return true;
    }

    bool testMeetingDecisionSequence( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        Heroes * first = nullptr;
        Heroes * second = nullptr;
        if ( !findMeetingHeroes( humanColors, first, second ) ) {
            return false;
        }

        configureMeetingHeroes( *first, *second );

        const std::vector<uint8_t> preState = Game::SerializeWorldState();
        const uint64_t preHash = Game::HashWorldState();

        TurnOrders orders;
        orders.color = first->GetColor();
        if ( !collectHeroActionOrder( orders, *first, OrderType::DefaultHeroAction, second->GetIndex() ) ) {
            return false;
        }

        DecisionOrder trailingButton;
        trailingButton.type = DecisionType::ButtonChoice;
        trailingButton.value = Dialog::YES;

        std::vector<DecisionOrder> provided{ makeMeetingActionDecision( MeetingAction::MoveArmyToSecond ),
                                             makeMeetingActionDecision( MeetingAction::MoveArtifactsToSecond ), trailingButton };

        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false, &provided );
        const uint64_t postHash = Game::HashWorldState();

        const bool sequenceApplied = mode == fheroes2::GameMode::CANCEL && postHash != preHash && result.decisions.size() == 2
                                     && result.decisions[0].type == DecisionType::MeetingAction
                                     && result.decisions[0].value == static_cast<int32_t>( MeetingAction::MoveArmyToSecond )
                                     && result.decisions[1].type == DecisionType::MeetingAction
                                     && result.decisions[1].value == static_cast<int32_t>( MeetingAction::MoveArtifactsToSecond )
                                     && first->GetArmy().GetCountMonsters( Monster( Monster::PEASANT ) ) == 1
                                     && second->GetArmy().GetCountMonsters( Monster( Monster::PEASANT ) ) == 9
                                     && !first->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::ULTIMATE_SWORD ) )
                                     && second->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::ULTIMATE_SWORD ) );
        if ( !sequenceApplied ) {
            return false;
        }

        if ( !Game::DeserializeWorldState( preState ) ) {
            return false;
        }

        std::vector<DecisionOrder> replayProvided{ provided[0], provided[1], trailingButton };
        TurnResolutionResult replayResult;
        return Game::ResolveTurnOrders( orders, replayResult, false, &replayProvided ) == fheroes2::GameMode::CANCEL
               && Game::HashWorldState() == postHash && replayResult.decisions.size() == 2
               && replayResult.decisions[0].value == static_cast<int32_t>( MeetingAction::MoveArmyToSecond )
               && replayResult.decisions[1].value == static_cast<int32_t>( MeetingAction::MoveArtifactsToSecond );
    }

    bool testMeetingSlotSyncDecisions( const std::string & mapPath )
    {
        for ( const bool artifacts : { false, true } ) {
            std::vector<PlayerColor> humanColors;
            if ( !loadMapFixture( mapPath, humanColors ) ) {
                return false;
            }

            Heroes * first = nullptr;
            Heroes * second = nullptr;
            if ( !findMeetingHeroes( humanColors, first, second ) ) {
                return false;
            }

            configureMeetingHeroes( *first, *second );

            const int32_t firstId = first->GetID();
            const int32_t secondId = second->GetID();
            const PlayerColor playerColor = first->GetColor();
            const int32_t secondIndex = second->GetIndex();
            const std::vector<uint8_t> preState = Game::SerializeWorldState();
            const uint64_t preHash = Game::HashWorldState();

            // Simulate individual per-slot bar mutations from the meeting dialog.
            if ( artifacts ) {
                std::swap( first->GetBagArtifacts()[1], second->GetBagArtifacts()[0] );
            }
            else {
                Army::SwapTroops( *first->GetArmy().GetTroop( 0 ), *second->GetArmy().GetTroop( 0 ) );
            }

            const DecisionOrder syncDecision = makeMeetingStateDecision( *first, *second, artifacts );
            const uint64_t targetHash = Game::HashWorldState();
            const int32_t expectedAction = static_cast<int32_t>( artifacts ? MeetingAction::SyncArtifacts : MeetingAction::SyncArmies );
            if ( syncDecision.type != DecisionType::MeetingAction || syncDecision.value != expectedAction || syncDecision.payload.empty()
                 || targetHash == preHash ) {
                return false;
            }

            if ( !Game::DeserializeWorldState( preState ) ) {
                return false;
            }

            Heroes * restoredFirst = World::Get().GetHeroes( firstId );
            Heroes * restoredSecond = World::Get().GetHeroes( secondId );
            if ( restoredFirst == nullptr || restoredSecond == nullptr || restoredSecond->GetIndex() != secondIndex ) {
                return false;
            }

            TurnOrders orders;
            orders.color = playerColor;
            if ( !collectHeroActionOrder( orders, *restoredFirst, OrderType::DefaultHeroAction, restoredSecond->GetIndex() ) ) {
                return false;
            }

            std::vector<DecisionOrder> provided{ syncDecision };
            TurnResolutionResult result;
            if ( Game::ResolveTurnOrders( orders, result, false, &provided ) != fheroes2::GameMode::CANCEL ) {
                return false;
            }

            const uint64_t postHash = Game::HashWorldState();
            const Heroes * firstAfter = World::Get().GetHeroes( firstId );
            const Heroes * secondAfter = World::Get().GetHeroes( secondId );
            if ( firstAfter == nullptr || secondAfter == nullptr || postHash == preHash || result.decisions.size() != 1
                 || result.decisions[0].type != DecisionType::MeetingAction || result.decisions[0].value != expectedAction
                 || result.decisions[0].payload != syncDecision.payload ) {
                return false;
            }

            const bool stateApplied = artifacts
                                          ? ( firstAfter->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::MAGIC_BOOK ) )
                                              && firstAfter->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::GAMBLER_LUCKY_COIN ) )
                                              && !firstAfter->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::ULTIMATE_SWORD ) )
                                              && secondAfter->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::ULTIMATE_SWORD ) )
                                              && !secondAfter->GetBagArtifacts().isPresentArtifact( Artifact( Artifact::GAMBLER_LUCKY_COIN ) ) )
                                          : ( firstAfter->GetArmy().GetCountMonsters( Monster( Monster::ARCHER ) ) == 7
                                              && secondAfter->GetArmy().GetCountMonsters( Monster( Monster::PEASANT ) ) == 10 );
            if ( !stateApplied ) {
                return false;
            }

            if ( !Game::DeserializeWorldState( preState ) ) {
                return false;
            }

            std::vector<DecisionOrder> replayProvided{ syncDecision };
            TurnResolutionResult replayResult;
            if ( Game::ResolveTurnOrders( orders, replayResult, false, &replayProvided ) != fheroes2::GameMode::CANCEL
                 || Game::HashWorldState() != postHash || replayResult.decisions.size() != 1
                 || replayResult.decisions[0].payload != syncDecision.payload ) {
                return false;
            }

            if ( !Game::DeserializeWorldState( preState ) ) {
                return false;
            }
            Heroes * recFirst = World::Get().GetHeroes( firstId );
            Heroes * recSecond = World::Get().GetHeroes( secondId );
            if ( recFirst == nullptr || recSecond == nullptr ) {
                return false;
            }
            if ( artifacts ) {
                std::swap( recFirst->GetBagArtifacts()[1], recSecond->GetBagArtifacts()[0] );
            }
            else {
                Army::SwapTroops( *recFirst->GetArmy().GetTroop( 0 ), *recSecond->GetArmy().GetTroop( 0 ) );
            }
            const DecisionOrder recordedDecision = makeMeetingStateDecision( *recFirst, *recSecond, artifacts );
            TurnResolutionResult recordedResult;
            {
                const ResolutionDecisionScope scope( recordedResult, nullptr );
                recordResolutionDecision( recordedDecision );
            }
            if ( recordedResult.decisions.size() != 1 || recordedResult.decisions[0].value != expectedAction
                 || recordedResult.decisions[0].payload != syncDecision.payload ) {
                return false;
            }
        }

        return true;
    }

    bool testMeetingDecisionNegativePaths( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        Heroes * first = nullptr;
        Heroes * second = nullptr;
        if ( !findMeetingHeroes( humanColors, first, second ) ) {
            return false;
        }

        configureMeetingHeroes( *first, *second );
        const uint64_t initialHash = Game::HashWorldState();

        DecisionOrder wrongType;
        wrongType.type = DecisionType::ButtonChoice;
        wrongType.value = Dialog::YES;
        if ( applyMeetingAction( *first, *second, wrongType ) || Game::HashWorldState() != initialHash ) {
            return false;
        }

        DecisionOrder invalidAction = makeMeetingActionDecision( static_cast<MeetingAction>( 999 ) );
        if ( applyMeetingAction( *first, *second, invalidAction ) || Game::HashWorldState() != initialHash ) {
            return false;
        }

        if ( applyMeetingAction( *first, *first, makeMeetingActionDecision( MeetingAction::SwapArmies ) ) || Game::HashWorldState() != initialHash ) {
            return false;
        }

        DecisionOrder emptyArmies = makeMeetingActionDecision( MeetingAction::SyncArmies );
        if ( applyMeetingAction( *first, *second, emptyArmies ) || Game::HashWorldState() != initialHash ) {
            return false;
        }

        DecisionOrder truncateArmies = makeMeetingStateDecision( *first, *second, false );
        truncateArmies.payload.pop_back();
        if ( applyMeetingAction( *first, *second, truncateArmies ) || Game::HashWorldState() != initialHash ) {
            return false;
        }

        DecisionOrder trailingArmies = makeMeetingStateDecision( *first, *second, false );
        trailingArmies.payload.push_back( 0 );
        if ( applyMeetingAction( *first, *second, trailingArmies ) || Game::HashWorldState() != initialHash ) {
            return false;
        }

        DecisionOrder emptyArtifacts = makeMeetingActionDecision( MeetingAction::SyncArtifacts );
        if ( applyMeetingAction( *first, *second, emptyArtifacts ) || Game::HashWorldState() != initialHash ) {
            return false;
        }

        DecisionOrder corruptArtifacts = makeMeetingActionDecision( MeetingAction::SyncArtifacts );
        corruptArtifacts.payload = { 0xFF, 0xFF, 0xFF, 0xFF };
        if ( applyMeetingAction( *first, *second, corruptArtifacts ) || Game::HashWorldState() != initialHash ) {
            return false;
        }

        TurnResolutionResult sequenceResult;
        std::vector<DecisionOrder> sequenceQueue{ makeMeetingActionDecision( MeetingAction::MoveArmyToSecond ), wrongType };
        bool sequenceStopOk = false;
        {
            const ResolutionDecisionScope scope( sequenceResult, &sequenceQueue );
            std::vector<DecisionOrder> consumed;
            const bool consumedMeeting = consumeResolutionDecisionSequence( DecisionType::MeetingAction, consumed );
            const int buttonAnswer = fheroes2::showStandardTextMessage( "test", "queued", Dialog::YES | Dialog::NO );
            sequenceStopOk = consumedMeeting && consumed.size() == 1 && consumed[0].type == DecisionType::MeetingAction && buttonAnswer == Dialog::YES
                             && sequenceResult.decisions.size() == 2 && sequenceResult.decisions[0].type == DecisionType::MeetingAction
                             && sequenceResult.decisions[1].type == DecisionType::ButtonChoice && Game::HashWorldState() == initialHash;
        }
        if ( !sequenceStopOk ) {
            return false;
        }

        const std::vector<uint8_t> preRecordedState = Game::SerializeWorldState();
        const uint64_t preRecordedHash = Game::HashWorldState();
        TurnResolutionResult recordedResult;
        {
            const ResolutionDecisionScope scope( recordedResult, nullptr );
            if ( !executeMeetingAction( *first, *second, makeMeetingActionDecision( MeetingAction::SwapArmies ) )
                 || Game::HashWorldState() == preRecordedHash ) {
                return false;
            }
        }
        if ( recordedResult.decisions.size() != 1 || recordedResult.decisions[0].type != DecisionType::MeetingAction
             || recordedResult.decisions[0].value != static_cast<int32_t>( MeetingAction::SwapArmies ) ) {
            return false;
        }
        if ( !Game::DeserializeWorldState( preRecordedState ) ) {
            return false;
        }

        TurnResolutionResult wrongFrontResult;
        std::vector<DecisionOrder> wrongFrontQueue{ wrongType };
        bool wrongFrontOk = false;
        {
            const ResolutionDecisionScope scope( wrongFrontResult, &wrongFrontQueue );
            std::vector<DecisionOrder> consumed;
            const bool consumedMeeting = consumeResolutionDecisionSequence( DecisionType::MeetingAction, consumed );
            const int buttonAnswer = fheroes2::showStandardTextMessage( "test", "wrong front", Dialog::YES | Dialog::NO );
            wrongFrontOk = !consumedMeeting && consumed.empty() && buttonAnswer == Dialog::YES && wrongFrontResult.decisions.size() == 1
                           && wrongFrontResult.decisions[0].type == DecisionType::ButtonChoice && Game::HashWorldState() == initialHash;
        }

        return wrongFrontOk;
    }

    bool testHeadlessActionUiGuards( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        hero->setAlphaValue( 255 );
        hero->FadeOut();
        const bool fadedOut = hero->getAlphaValue() == 0;
        hero->FadeIn();
        const bool fadedIn = hero->getAlphaValue() == 255;

        std::string text = "unchanged";
        const bool inputAccepted = Dialog::inputString( fheroes2::Text{ "title", fheroes2::FontType::normalYellow() },
                                                        fheroes2::Text{ "body", fheroes2::FontType::normalWhite() }, text, 0, false, {} );
        return fadedOut && fadedIn && !inputAccepted && text.empty();
    }

    bool testCastleBuildOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        for ( const PlayerColor color : humanColors ) {
            Kingdom & kingdom = currentWorld.GetKingdom( color );
            kingdom.AddFundsResource( Funds( 100000, 100000, 100000, 100000, 100000, 100000, 100000 ) );

            for ( Castle * castle : kingdom.GetCastles() ) {
                if ( castle == nullptr ) {
                    continue;
                }

                configureCastle( *castle, { BUILD_CASTLE, DWELLING_MONSTER1 } );
                castle->ActionNewDay();

                const uint32_t building = BUILD_THIEVESGUILD;
                if ( castle->CheckBuyBuilding( building ) != BuildingStatus::ALLOW_BUILD ) {
                    continue;
                }

                const std::vector<uint8_t> preState = Game::SerializeWorldState();
                const uint64_t preHash = Game::HashWorldState();

                TurnOrders orders;
                orders.color = castle->GetColor();
                setActiveOrderCollection( &orders );
                const bool built = castle->BuyBuilding( building );
                setActiveOrderCollection( nullptr );

                const uint64_t postHash = Game::HashWorldState();
                if ( !built || orders.empty() || orders.orders[0].type != OrderType::BuildCastle || postHash == preHash ) {
                    return false;
                }

                if ( !Game::DeserializeWorldState( preState ) ) {
                    return false;
                }

                TurnResolutionResult result;
                return Game::ResolveTurnOrders( orders, result, false ) == fheroes2::GameMode::CANCEL
                       && Game::HashWorldState() == postHash;
            }
        }

        return false;
    }

    bool testCastleRecruitMonsterOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        for ( const PlayerColor color : humanColors ) {
            Kingdom & kingdom = currentWorld.GetKingdom( color );
            kingdom.AddFundsResource( Funds( 100000, 100000, 100000, 100000, 100000, 100000, 100000 ) );

            for ( Castle * castle : kingdom.GetCastles() ) {
                if ( castle == nullptr ) {
                    continue;
                }

                configureCastle( *castle, { BUILD_CASTLE, DWELLING_MONSTER1 } );

                const uint32_t dwelling = DWELLING_MONSTER1;
                const Monster monster( castle->GetRace(), dwelling );
                if ( !monster.isValid() || castle->getMonstersInDwelling( dwelling ) == 0 ) {
                    continue;
                }

                const std::vector<uint8_t> preState = Game::SerializeWorldState();
                const uint64_t preHash = Game::HashWorldState();

                TurnOrders orders;
                orders.color = castle->GetColor();
                setActiveOrderCollection( &orders );
                const bool recruited = castle->RecruitMonster( Troop( monster, 1 ), false );
                setActiveOrderCollection( nullptr );

                const uint64_t postHash = Game::HashWorldState();
                if ( !recruited || orders.empty() || orders.orders[0].type != OrderType::RecruitCastleMonster || postHash == preHash ) {
                    return false;
                }

                if ( !Game::DeserializeWorldState( preState ) ) {
                    return false;
                }

                TurnResolutionResult result;
                return Game::ResolveTurnOrders( orders, result, false ) == fheroes2::GameMode::CANCEL
                       && Game::HashWorldState() == postHash;
            }
        }

        return false;
    }

    bool testCastleRecruitHeroOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        for ( const PlayerColor color : humanColors ) {
            Kingdom & kingdom = currentWorld.GetKingdom( color );
            kingdom.AddFundsResource( Funds( 100000, 100000, 100000, 100000, 100000, 100000, 100000 ) );

            for ( Castle * castle : kingdom.GetCastles() ) {
                if ( castle == nullptr || currentWorld.GetHero( *castle ) != nullptr ) {
                    continue;
                }

                Heroes * candidate = currentWorld.GetHeroForHire( Race::NONE );
                if ( candidate == nullptr ) {
                    continue;
                }

                const std::vector<uint8_t> preState = Game::SerializeWorldState();
                const uint64_t preHash = Game::HashWorldState();

                TurnOrders orders;
                orders.color = castle->GetColor();
                setActiveOrderCollection( &orders );
                Heroes * recruited = castle->RecruitHero( candidate );
                setActiveOrderCollection( nullptr );

                const uint64_t postHash = Game::HashWorldState();
                if ( recruited == nullptr ) {
                    continue;
                }
                if ( orders.empty() || orders.orders[0].type != OrderType::RecruitCastleHero || postHash == preHash ) {
                    return false;
                }

                if ( !Game::DeserializeWorldState( preState ) ) {
                    return false;
                }

                TurnResolutionResult result;
                return Game::ResolveTurnOrders( orders, result, false ) == fheroes2::GameMode::CANCEL
                       && Game::HashWorldState() == postHash;
            }
        }

        return false;
    }

    bool testCastleBuyBoatOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        for ( const PlayerColor color : humanColors ) {
            Kingdom & kingdom = currentWorld.GetKingdom( color );
            kingdom.AddFundsResource( Funds( 100000, 100000, 100000, 100000, 100000, 100000, 100000 ) );

            for ( Castle * castle : kingdom.GetCastles() ) {
                if ( castle == nullptr ) {
                    continue;
                }

                // The map fixture has no coastline next to owned castles. Turn the tile below
                // the castle into open water so that the shipyard and boat purchase paths are exercisable.
                const fheroes2::Point seaPoint = castle->GetCenter() + fheroes2::Point( 0, 2 );
                if ( !Maps::isValidAbsPoint( seaPoint.x, seaPoint.y ) ) {
                    continue;
                }
                Maps::Tile & seaTile = currentWorld.getTile( Maps::GetIndexFromAbsPoint( seaPoint.x, seaPoint.y ) );
                if ( seaTile.getHero() != nullptr ) {
                    continue;
                }
                seaTile.setTerrain( Maps::Ground::WATER_START_IMAGE_INDEX, 0 );
                seaTile.getMainObjectPart() = {};
                seaTile.setMainObjectType( MP2::OBJ_NONE );

                configureCastle( *castle, { BUILD_CASTLE, BUILD_SHIPYARD } );
                if ( !castle->AllowBuyBoat( true ) ) {
                    continue;
                }

                const std::vector<uint8_t> preState = Game::SerializeWorldState();
                const uint64_t preHash = Game::HashWorldState();

                TurnOrders orders;
                orders.color = castle->GetColor();
                setActiveOrderCollection( &orders );
                const bool bought = castle->BuyBoat();
                setActiveOrderCollection( nullptr );

                const uint64_t postHash = Game::HashWorldState();
                if ( !bought || orders.empty() || orders.orders[0].type != OrderType::BuyCastleBoat || postHash == preHash ) {
                    return false;
                }

                if ( !Game::DeserializeWorldState( preState ) ) {
                    return false;
                }

                TurnResolutionResult result;
                return Game::ResolveTurnOrders( orders, result, false ) == fheroes2::GameMode::CANCEL
                       && Game::HashWorldState() == postHash;
            }
        }

        return false;
    }

    bool testHeroBuySpellBookOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        for ( const PlayerColor color : humanColors ) {
            Kingdom & kingdom = currentWorld.GetKingdom( color );
            kingdom.AddFundsResource( Funds( 100000, 100000, 100000, 100000, 100000, 100000, 100000 ) );

            for ( Heroes * hero : kingdom.GetHeroes() ) {
                if ( hero == nullptr || !hero->isActive() ) {
                    continue;
                }

                for ( Castle * castle : kingdom.GetCastles() ) {
                    if ( castle == nullptr ) {
                        continue;
                    }

                    configureCastle( *castle, { BUILD_CASTLE, BUILD_MAGEGUILD1 } );
                    if ( castle->GetLevelMageGuild() < 1 ) {
                        continue;
                    }

                    hero->SpellBookDeactivate();
                    if ( hero->HaveSpellBook() ) {
                        return false;
                    }

                    const std::vector<uint8_t> preState = Game::SerializeWorldState();
                    const uint64_t preHash = Game::HashWorldState();

                    TurnOrders orders;
                    orders.color = hero->GetColor();
                    setActiveOrderCollection( &orders );
                    const bool bought = hero->BuySpellBook( *castle, false );
                    setActiveOrderCollection( nullptr );

                    const uint64_t postHash = Game::HashWorldState();
                    if ( !bought ) {
                        continue;
                    }
                    if ( orders.empty() || orders.orders[0].type != OrderType::BuySpellBook || postHash == preHash ) {
                        return false;
                    }

                    if ( !Game::DeserializeWorldState( preState ) ) {
                        return false;
                    }

                    TurnResolutionResult result;
                    return Game::ResolveTurnOrders( orders, result, false ) == fheroes2::GameMode::CANCEL
                           && Game::HashWorldState() == postHash;
                }
            }
        }

        return false;
    }

    bool testHeroCastSpellOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        const Spell spell( Spell::IDENTIFYHERO );
        hero->SpellBookActivate();
        hero->SetSpellPoints( 100 );
        if ( !hero->HaveSpell( spell ) ) {
            hero->AppendSpellToBook( spell, true );
        }

        const std::vector<uint8_t> preState = Game::SerializeWorldState();
        const uint64_t preHash = Game::HashWorldState();

        TurnOrders orders;
        orders.color = hero->GetColor();
        if ( !collectHeroActionOrder( orders, *hero, OrderType::CastSpell, -1, spell.GetID(), -1 ) || Game::HashWorldState() != preHash ) {
            return false;
        }
        if ( orders.orders.size() != 1 || orders.orders[0].type != OrderType::CastSpell || orders.orders[0].spellId != spell.GetID() ) {
            return false;
        }

        TurnResolutionResult firstResult;
        if ( Game::ResolveTurnOrders( orders, firstResult, false ) != fheroes2::GameMode::CANCEL ) {
            return false;
        }
        const uint64_t postHash = Game::HashWorldState();
        if ( postHash == preHash || !World::Get().GetKingdom( hero->GetColor() ).Modes( Kingdom::IDENTIFYHERO ) ) {
            return false;
        }

        if ( !Game::DeserializeWorldState( preState ) ) {
            return false;
        }

        TurnResolutionResult replayResult;
        return Game::ResolveTurnOrders( orders, replayResult, false ) == fheroes2::GameMode::CANCEL && Game::HashWorldState() == postHash;
    }

    bool testHeroDefaultActionOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        int32_t actionTile = -1;
        for ( size_t index = 0; index < currentWorld.getSize(); ++index ) {
            const int32_t tileIndex = static_cast<int32_t>( index );
            if ( currentWorld.getTile( tileIndex ).getMainObjectType() == MP2::OBJ_MAGIC_WELL && currentWorld.getTile( tileIndex ).getHero() == nullptr ) {
                actionTile = tileIndex;
                break;
            }
        }
        if ( actionTile < 0 ) {
            return false;
        }

        hero->GetPath().Reset();
        hero->Move2Dest( actionTile );
        hero->SetSpellPoints( 0 );
        if ( hero->GetMaxSpellPoints() == 0 ) {
            return false;
        }

        const std::vector<uint8_t> preState = Game::SerializeWorldState();
        TurnOrders orders;
        orders.color = hero->GetColor();
        if ( !collectHeroActionOrder( orders, *hero, OrderType::DefaultHeroAction, actionTile ) ) {
            return false;
        }

        const uint64_t preHash = Game::HashWorldState();
        TurnResolutionResult firstResult;
        if ( Game::ResolveTurnOrders( orders, firstResult, false ) == fheroes2::GameMode::QUIT_GAME ) {
            return false;
        }
        const uint64_t postHash = Game::HashWorldState();
        if ( postHash == preHash || orders.orders[0].type != OrderType::DefaultHeroAction ) {
            return false;
        }

        if ( !Game::DeserializeWorldState( preState ) ) {
            return false;
        }

        TurnResolutionResult replayResult;
        return Game::ResolveTurnOrders( orders, replayResult, false ) == fheroes2::GameMode::CANCEL && Game::HashWorldState() == postHash;
    }

    bool testMoveIntoActionObjectTriggersAction( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( runStart < 0 || hero == nullptr || !Maps::isValidAbsIndex( runStart + 1 ) ) {
            return false;
        }

        hero->GetPath().Reset();
        hero->Move2Dest( runStart );
        const int32_t targetTile = runStart + 1;
        currentWorld.getTile( targetTile ).setMainObjectType( MP2::OBJ_HUT_OF_MAGI );
        currentWorld.ClearFog( hero->GetColor() );
        currentWorld.resetPathfinder();

        TurnOrders orders;
        orders.color = hero->GetColor();
        if ( !collectHeroMoveOrder( orders, *hero, targetTile ) || orders.orders.size() != 1 || orders.orders.front().type != OrderType::MoveHero ) {
            return false;
        }

        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        return mode == fheroes2::GameMode::CANCEL && hero->GetIndex() == targetTile
               && currentWorld.GetKingdom( hero->GetColor() ).isVisited( MP2::OBJ_HUT_OF_MAGI );
    }

    bool testCastleArmyBarChangeHook( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Castle * castle = nullptr;
        Heroes * guest = nullptr;
        for ( const PlayerColor color : humanColors ) {
            for ( Castle * candidate : currentWorld.GetKingdom( color ).GetCastles() ) {
                if ( candidate == nullptr ) {
                    continue;
                }
                Heroes * hero = findHeroForColor( color );
                if ( hero != nullptr && candidate->GetArmy().GetTroop( 0 ) != nullptr && candidate->GetArmy().GetTroop( 0 )->isValid()
                     && hero->GetArmy().GetTroop( 0 ) != nullptr && hero->GetArmy().GetTroop( 0 )->isValid() ) {
                    castle = candidate;
                    guest = hero;
                    break;
                }
            }
            if ( castle != nullptr ) {
                break;
            }
        }
        if ( castle == nullptr || guest == nullptr ) {
            return false;
        }

        const uint32_t castleCountBefore = castle->GetArmy().GetTroop( 0 )->GetCount();
        const uint32_t heroCountBefore = guest->GetArmy().GetTroop( 0 )->GetCount();
        const std::vector<uint8_t> preState = Game::SerializeWorldState();
        const uint64_t preHash = Game::HashWorldState();

        TurnOrders orders;
        orders.color = guest->GetColor();
        setActiveOrderCollection( &orders );
        swapCastleAndHeroArmies( *castle, *guest );
        setActiveOrderCollection( nullptr );

        const uint64_t postHash = Game::HashWorldState();
        if ( orders.orders.size() != 2 || orders.orders[0].type != OrderType::SetCastleArmy || orders.orders[1].type != OrderType::SetHeroArmy
             || postHash == preHash || castle->GetArmy().GetTroop( 0 ) == nullptr || guest->GetArmy().GetTroop( 0 ) == nullptr
             || castle->GetArmy().GetTroop( 0 )->GetCount() != heroCountBefore || guest->GetArmy().GetTroop( 0 )->GetCount() != castleCountBefore ) {
            return false;
        }

        if ( !Game::DeserializeWorldState( preState ) ) {
            return false;
        }

        TurnResolutionResult result;
        return Game::ResolveTurnOrders( orders, result, false ) == fheroes2::GameMode::CANCEL && Game::HashWorldState() == postHash;
    }

    bool testArmyFormationOrderHelpers( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        const bool heroSpreadBefore = hero->GetArmy().isSpreadFormation();
        const std::vector<uint8_t> heroPreState = Game::SerializeWorldState();
        const uint64_t heroPreHash = Game::HashWorldState();

        TurnOrders heroOrders;
        heroOrders.color = hero->GetColor();
        setActiveOrderCollection( &heroOrders );
        setHeroArmySpreadFormation( *hero, !heroSpreadBefore );
        setActiveOrderCollection( nullptr );

        const uint64_t heroPostHash = Game::HashWorldState();
        if ( heroOrders.orders.size() != 1 || heroOrders.orders[0].type != OrderType::SetHeroArmy || heroPostHash == heroPreHash
             || hero->GetArmy().isSpreadFormation() == heroSpreadBefore ) {
            return false;
        }

        if ( !Game::DeserializeWorldState( heroPreState ) ) {
            return false;
        }

        TurnResolutionResult heroResult;
        if ( Game::ResolveTurnOrders( heroOrders, heroResult, false ) != fheroes2::GameMode::CANCEL || Game::HashWorldState() != heroPostHash ) {
            return false;
        }

        World & currentWorld = World::Get();
        Castle * castle = nullptr;
        for ( const PlayerColor color : humanColors ) {
            for ( Castle * candidate : currentWorld.GetKingdom( color ).GetCastles() ) {
                if ( candidate != nullptr ) {
                    castle = candidate;
                    break;
                }
            }
            if ( castle != nullptr ) {
                break;
            }
        }
        if ( castle == nullptr ) {
            return false;
        }

        const bool castleSpreadBefore = castle->GetArmy().isSpreadFormation();
        const std::vector<uint8_t> castlePreState = Game::SerializeWorldState();
        const uint64_t castlePreHash = Game::HashWorldState();

        TurnOrders castleOrders;
        castleOrders.color = castle->GetColor();
        setActiveOrderCollection( &castleOrders );
        setCastleArmySpreadFormation( *castle, !castleSpreadBefore );
        setActiveOrderCollection( nullptr );

        const uint64_t castlePostHash = Game::HashWorldState();
        if ( castleOrders.orders.size() != 1 || castleOrders.orders[0].type != OrderType::SetCastleArmy || castlePostHash == castlePreHash
             || castle->GetArmy().isSpreadFormation() == castleSpreadBefore ) {
            return false;
        }

        if ( !Game::DeserializeWorldState( castlePreState ) ) {
            return false;
        }

        TurnResolutionResult castleResult;
        return Game::ResolveTurnOrders( castleOrders, castleResult, false ) == fheroes2::GameMode::CANCEL
               && Game::HashWorldState() == castlePostHash;
    }

    bool testBattleTraceReplay( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        const int32_t battleTile = findOpenHorizontalRun();
        if ( battleTile < 0 ) {
            return false;
        }

        const PlayerColor attackerColor = humanColors[0];
        const PlayerColor defenderColor = humanColors[1];
        Players::SetPlayerControl( attackerColor, CONTROL_AI );
        Players::SetPlayerControl( defenderColor, CONTROL_AI );

        const auto makeArmies = [attackerColor, defenderColor]( Army & attacker, Army & defender ) {
            attacker.SetColor( attackerColor );
            attacker.JoinTroop( Monster( Monster::PEASANT ), 40, false );
            attacker.JoinTroop( Monster( Monster::ARCHER ), 15, false );

            defender.SetColor( defenderColor );
            defender.JoinTroop( Monster( Monster::PEASANT ), 30, false );
            defender.JoinTroop( Monster( Monster::ARCHER ), 10, false );
        };

        Army attacker;
        Army defender;
        makeArmies( attacker, defender );

        Battle::Trace trace;
        const Battle::Result result = Battle::Loader( attacker, defender, battleTile, &trace );
        if ( trace.battleSeed == 0 || trace.entries.empty() || trace.setup.tileIndex != battleTile || trace.setup.attackerArmy.empty()
             || trace.setup.defenderArmy.empty() ) {
            return false;
        }

        const std::vector<uint8_t> traceBytes = Battle::serializeBattleTrace( trace );
        Battle::Trace decodedTrace;
        if ( traceBytes.empty() || !Battle::deserializeBattleTrace( traceBytes, decodedTrace )
             || Battle::serializeBattleTrace( decodedTrace ) != traceBytes || decodedTrace.battleSeed != trace.battleSeed
             || decodedTrace.setup.tileIndex != trace.setup.tileIndex || decodedTrace.entries.size() != trace.entries.size() ) {
            return false;
        }

        Battle::Trace invalidTrace;
        if ( Battle::deserializeBattleTrace( {}, invalidTrace ) ) {
            return false;
        }
        std::vector<uint8_t> wrongVersion = traceBytes;
        wrongVersion[0] = static_cast<uint8_t>( wrongVersion[0] + 1 );
        if ( Battle::deserializeBattleTrace( wrongVersion, invalidTrace ) ) {
            return false;
        }
        std::vector<uint8_t> truncatedTrace = traceBytes;
        truncatedTrace.pop_back();
        if ( Battle::deserializeBattleTrace( truncatedTrace, invalidTrace ) ) {
            return false;
        }
        std::vector<uint8_t> trailingTrace = traceBytes;
        trailingTrace.push_back( 0 );
        if ( Battle::deserializeBattleTrace( trailingTrace, invalidTrace ) ) {
            return false;
        }

        const Battle::Result decodedResult = Battle::Replay( decodedTrace, false );
        if ( result.attacker != decodedResult.attacker || result.defender != decodedResult.defender
             || result.attackerExperience != decodedResult.attackerExperience || result.defenderExperience != decodedResult.defenderExperience
             || result.numOfDeadUnitsForNecromancy != decodedResult.numOfDeadUnitsForNecromancy ) {
            return false;
        }

        Army replayAttacker;
        Army replayDefender;
        makeArmies( replayAttacker, replayDefender );

        const Battle::Result replayResult = Battle::Replay( replayAttacker, replayDefender, battleTile, trace, false );
        if ( result.attacker != replayResult.attacker || result.defender != replayResult.defender
             || result.attackerExperience != replayResult.attackerExperience || result.defenderExperience != replayResult.defenderExperience
             || result.numOfDeadUnitsForNecromancy != replayResult.numOfDeadUnitsForNecromancy ) {
            return false;
        }

        for ( size_t i = 0; i < Army::maximumTroopCount; ++i ) {
            const Troop * attackerTroop = attacker.GetTroop( i );
            const Troop * replayAttackerTroop = replayAttacker.GetTroop( i );
            const Troop * defenderTroop = defender.GetTroop( i );
            const Troop * replayDefenderTroop = replayDefender.GetTroop( i );
            if ( attackerTroop == nullptr || replayAttackerTroop == nullptr || defenderTroop == nullptr || replayDefenderTroop == nullptr ) {
                return false;
            }
            if ( attackerTroop->isValid() != replayAttackerTroop->isValid() || defenderTroop->isValid() != replayDefenderTroop->isValid() ) {
                return false;
            }
            if ( attackerTroop->isValid()
                 && ( attackerTroop->GetID() != replayAttackerTroop->GetID() || attackerTroop->GetCount() != replayAttackerTroop->GetCount() ) ) {
                return false;
            }
            if ( defenderTroop->isValid()
                 && ( defenderTroop->GetID() != replayDefenderTroop->GetID() || defenderTroop->GetCount() != replayDefenderTroop->GetCount() ) ) {
                return false;
            }
        }

        return true;
    }

    bool testBattleHeroTraceReplay( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr || !hero->GetArmy().isValid() ) {
            return false;
        }

        const int32_t battleTile = findOpenHorizontalRun();
        if ( battleTile < 0 ) {
            return false;
        }

        Players::SetPlayerControl( humanColors[0], CONTROL_AI );
        Players::SetPlayerControl( humanColors[1], CONTROL_AI );

        Army enemyArmy;
        enemyArmy.SetColor( humanColors[1] );
        enemyArmy.JoinTroop( Monster( Monster::PEASANT ), 20, false );
        enemyArmy.JoinTroop( Monster( Monster::SKELETON ), 10, false );

        Battle::Trace trace;
        const Battle::Result result = Battle::Loader( hero->GetArmy(), enemyArmy, battleTile, &trace );
        if ( trace.entries.empty() || trace.setup.attackerCommander != Battle::CommanderKind::Hero || trace.setup.attackerHero.empty() ) {
            return false;
        }

        const std::vector<uint8_t> bytes = Battle::serializeBattleTrace( trace );
        Battle::Trace decoded;
        if ( bytes.empty() || !Battle::deserializeBattleTrace( bytes, decoded ) ) {
            return false;
        }

        const Battle::Result replayResult = Battle::Replay( decoded, false );
        return result.attacker == replayResult.attacker && result.defender == replayResult.defender
               && result.attackerExperience == replayResult.attackerExperience && result.defenderExperience == replayResult.defenderExperience
               && result.numOfDeadUnitsForNecromancy == replayResult.numOfDeadUnitsForNecromancy;
    }

    bool testBattleResolutionOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }

        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        hero->GetArmy().Clean();
        hero->GetArmy().JoinTroop( Monster( Monster::PEASANT ), 5, false );

        const int32_t targetTile = runStart + 1;
        Maps::Tile & monsterTile = currentWorld.getTile( targetTile );
        Maps::setMonsterOnTile( monsterTile, Monster( Monster::PEASANT ), 2 );
        Maps::setMonsterOnTileJoinCondition( monsterTile, Monster::JOIN_CONDITION_SKIP );

        const int32_t heroId = hero->GetID();
        const PlayerColor playerColor = hero->GetColor();

        PlayerOrder order;
        order.type = OrderType::DefaultHeroAction;
        order.heroId = heroId;
        order.tileIndex = targetTile;

        Players::SetPlayerControl( playerColor, CONTROL_AI );

        Army monsterArmy( monsterTile );
        Battle::TraceObserver observer;
        bool observerSetup = false;
        size_t observerEntries = 0;
        observer.onSetup = [&observerSetup]( const uint64_t, const Battle::Setup & ) { observerSetup = true; };
        observer.onEntry = [&observerEntries]( const Battle::TraceEntry & ) { ++observerEntries; };

        TurnResolutionResult result;
        {
            const ResolutionDecisionScope decisionScope( result, nullptr );
            const ResolutionOrderScope orderScope( order, playerColor );
            const BattleTraceObserverScope observerScope( &observer );
            const Battle::Result battleResult = Game::BattleLoader( hero->GetArmy(), monsterArmy, targetTile );
            if ( battleResult.attacker == 0 && battleResult.defender == 0 ) {
                return false;
            }
        }
        if ( !observerSetup ) {
            return false;
        }

        if ( result.battles.size() != 1 ) {
            return false;
        }

        const ResolvedBattle & battle = result.battles[0];
        if ( battle.playerColor != playerColor || battle.initiatingOrderType != OrderType::DefaultHeroAction || battle.initiatingHeroId != heroId
             || battle.trace.setup.tileIndex != targetTile || battle.trace.entries.empty() || observerEntries != battle.trace.entries.size()
             || battle.trace.setup.attackerCommander != Battle::CommanderKind::Hero
             || ( battle.result.attacker == 0 && battle.result.defender == 0 ) ) {
            return false;
        }

        const std::vector<uint8_t> bytes = Battle::serializeBattleTrace( battle.trace );
        Battle::Trace decoded;
        if ( bytes.empty() || !Battle::deserializeBattleTrace( bytes, decoded ) ) {
            return false;
        }

        const Battle::Result replayResult = Battle::Replay( decoded, false );
        return battle.result.attacker == replayResult.attacker && battle.result.defender == replayResult.defender
               && battle.result.attackerExperience == replayResult.attackerExperience && battle.result.defenderExperience == replayResult.defenderExperience;
    }

    bool testBattleSpectatorStream( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        const int32_t battleTile = findOpenHorizontalRun();
        if ( battleTile < 0 ) {
            return false;
        }

        const PlayerColor attackerColor = humanColors[0];
        const PlayerColor defenderColor = humanColors[1];
        Players::SetPlayerControl( attackerColor, CONTROL_AI );
        Players::SetPlayerControl( defenderColor, CONTROL_AI );

        Army attacker;
        attacker.SetColor( attackerColor );
        attacker.JoinTroop( Monster( Monster::PEASANT ), 40, false );
        attacker.JoinTroop( Monster( Monster::ARCHER ), 15, false );

        Army defender;
        defender.SetColor( defenderColor );
        defender.JoinTroop( Monster( Monster::PEASANT ), 30, false );
        defender.JoinTroop( Monster( Monster::ARCHER ), 10, false );

        bool setupReceived = false;
        bool setupBeforeEntries = true;
        bool setupCalledTwice = false;
        uint64_t observedSeed = 0;
        Battle::Setup observedSetup;
        std::vector<Battle::TraceEntry> observedEntries;

        Battle::TraceObserver observer;
        observer.onSetup = [&]( const uint64_t seed, const Battle::Setup & setup ) {
            if ( setupReceived ) {
                setupCalledTwice = true;
            }
            observedSeed = seed;
            observedSetup = setup;
            setupReceived = true;
        };
        observer.onEntry = [&]( const Battle::TraceEntry & entry ) {
            if ( !setupReceived ) {
                setupBeforeEntries = false;
            }
            observedEntries.push_back( entry );
        };

        Battle::Trace recorded;
        const Battle::Result result = Battle::Loader( attacker, defender, battleTile, &recorded, &observer );

        if ( !setupReceived || !setupBeforeEntries || setupCalledTwice || recorded.entries.empty() || observedSeed != recorded.battleSeed
             || observedEntries.size() != recorded.entries.size() || observedSetup.tileIndex != recorded.setup.tileIndex
             || observedSetup.attackerArmy != recorded.setup.attackerArmy || observedSetup.defenderArmy != recorded.setup.defenderArmy ) {
            return false;
        }

        // Feed a live stream incrementally through a spectator session.
        Battle::Trace setupOnly;
        setupOnly.battleSeed = observedSeed;
        setupOnly.setup = observedSetup;

        Battle::Result liveResult;
        {
            Battle::SpectatorSession liveSession( false );
            if ( !liveSession.start( setupOnly ) || !liveSession.isStarted() || liveSession.isFinished() ) {
                return false;
            }

            std::vector<Battle::TraceEntry> batch;
            for ( const Battle::TraceEntry & entry : observedEntries ) {
                batch.push_back( entry );
                if ( batch.size() == 3 ) {
                    if ( !liveSession.feed( batch ) ) {
                        return false;
                    }
                    batch.clear();
                }
            }
            if ( !batch.empty() && !liveSession.feed( batch ) ) {
                return false;
            }

            if ( !liveSession.isFinished() ) {
                return false;
            }

            liveResult = liveSession.getResult();
        }
        if ( result.attacker != liveResult.attacker || result.defender != liveResult.defender
             || result.attackerExperience != liveResult.attackerExperience || result.defenderExperience != liveResult.defenderExperience ) {
            return false;
        }

        // Late join: start from setup plus a prefix of already recorded entries,
        // then receive the remainder in batches.
        const size_t splitIndex = recorded.entries.size() / 2;
        Battle::Trace prefix;
        prefix.battleSeed = recorded.battleSeed;
        prefix.setup = recorded.setup;
        prefix.entries.assign( recorded.entries.begin(), recorded.entries.begin() + static_cast<std::ptrdiff_t>( splitIndex ) );

        Battle::Result lateResult;
        {
            Battle::SpectatorSession lateSession( false );
            if ( !lateSession.start( prefix ) || !lateSession.isStarted() ) {
                return false;
            }

            std::vector<Battle::TraceEntry> lateBatch;
            for ( size_t i = splitIndex; i < recorded.entries.size(); ++i ) {
                lateBatch.push_back( recorded.entries[i] );
                if ( lateBatch.size() == 2 ) {
                    if ( !lateSession.feed( lateBatch ) ) {
                        return false;
                    }
                    lateBatch.clear();
                }
            }
            if ( !lateBatch.empty() && !lateSession.feed( lateBatch ) ) {
                return false;
            }

            if ( !lateSession.isFinished() ) {
                return false;
            }

            lateResult = lateSession.getResult();

            if ( !recorded.entries.empty() && lateSession.feed( recorded.entries.back() ) ) {
                return false;
            }
        }
        if ( result.attacker != lateResult.attacker || result.defender != lateResult.defender
             || result.attackerExperience != lateResult.attackerExperience || result.defenderExperience != lateResult.defenderExperience ) {
            return false;
        }

        Battle::SpectatorSession invalidSession( false );
        return !invalidSession.start( Battle::Trace() );
    }

    bool testBattleSpectatorQuickCombat( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        const int32_t battleTile = findOpenHorizontalRun();
        if ( battleTile < 0 ) {
            return false;
        }

        const PlayerColor attackerColor = humanColors[0];
        const PlayerColor defenderColor = humanColors[1];
        Players::SetPlayerControl( attackerColor, CONTROL_AI );
        Players::SetPlayerControl( defenderColor, CONTROL_AI );

        Army attacker;
        attacker.SetColor( attackerColor );
        attacker.JoinTroop( Monster( Monster::PEASANT ), 30, false );
        attacker.JoinTroop( Monster( Monster::ARCHER ), 10, false );
        Army defender;
        defender.SetColor( defenderColor );
        defender.JoinTroop( Monster( Monster::PEASANT ), 20, false );
        defender.JoinTroop( Monster( Monster::ARCHER ), 6, false );

        Battle::Trace trace;
        const Battle::Result referenceResult = Battle::Loader( attacker, defender, battleTile, &trace );
        if ( trace.entries.empty() || ( referenceResult.attacker == 0 && referenceResult.defender == 0 ) ) {
            return false;
        }

        Battle::Trace setupOnly;
        setupOnly.battleSeed = trace.battleSeed;
        setupOnly.setup = trace.setup;

        Battle::SpectatorSession session( false );
        if ( !session.start( setupOnly ) || session.isFinished() ) {
            return false;
        }

        // Simulate the original player choosing Quick Combat in the UI.
        Players::SetPlayerControl( attackerColor, CONTROL_HUMAN );
        Players::SetPlayerControl( defenderColor, CONTROL_HUMAN );
        Battle::TraceEntry quickEntry = trace.entries.front();
        quickEntry.command = Battle::Command( Battle::Command::QUICK_COMBAT );
        if ( !session.feed( quickEntry ) || !session.isQuickCombatResolved() ) {
            return false;
        }

        for ( const Battle::TraceEntry & entry : trace.entries ) {
            if ( !session.feed( entry ) ) {
                return false;
            }
        }
        const Battle::Result replayResult = session.getResult();
        return session.isFinished() && replayResult.attacker == referenceResult.attacker && replayResult.defender == referenceResult.defender
               && replayResult.attackerExperience == referenceResult.attackerExperience
               && replayResult.defenderExperience == referenceResult.defenderExperience;
    }

    bool testBattleEventFraming( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        const int32_t battleTile = findOpenHorizontalRun();
        if ( battleTile < 0 ) {
            return false;
        }

        const PlayerColor attackerColor = humanColors[0];
        const PlayerColor defenderColor = humanColors[1];
        Players::SetPlayerControl( attackerColor, CONTROL_AI );
        Players::SetPlayerControl( defenderColor, CONTROL_AI );

        Army attacker;
        attacker.SetColor( attackerColor );
        attacker.JoinTroop( Monster( Monster::PEASANT ), 35, false );
        attacker.JoinTroop( Monster( Monster::ARCHER ), 12, false );

        Army defender;
        defender.SetColor( defenderColor );
        defender.JoinTroop( Monster( Monster::PEASANT ), 25, false );
        defender.JoinTroop( Monster( Monster::ARCHER ), 8, false );

        std::vector<uint8_t> streamBytes;
        bool framingOk = true;
        bool setupSeen = false;
        uint64_t observedSeed = 0;
        Battle::Setup setupEventSetup;
        std::vector<Battle::TraceEvent> expectedEvents;
        Battle::Result observedResult;

        const auto appendFrame = [&]( const Battle::TraceEvent & event ) {
            const std::vector<uint8_t> frame = Battle::serializeTraceEvent( event );
            if ( frame.empty() ) {
                framingOk = false;
                return;
            }
            streamBytes.insert( streamBytes.end(), frame.begin(), frame.end() );
            expectedEvents.push_back( event );
        };

        Battle::TraceObserver observer;
        observer.onSetup = [&]( const uint64_t seed, const Battle::Setup & setup ) {
            setupSeen = true;
            observedSeed = seed;
            setupEventSetup = setup;

            Battle::TraceEvent event;
            event.type = Battle::TraceEventType::Setup;
            event.battleSeed = seed;
            event.setup = setup;
            appendFrame( event );
        };
        observer.onEntry = [&]( const Battle::TraceEntry & entry ) {
            if ( !setupSeen ) {
                framingOk = false;
            }

            Battle::TraceEvent event;
            event.type = Battle::TraceEventType::Entry;
            event.battleSeed = observedSeed;
            event.entry = entry;
            appendFrame( event );
        };
        observer.onResult = [&]( const Battle::Result & result ) {
            if ( !setupSeen || ( result.attacker == 0 && result.defender == 0 ) ) {
                framingOk = false;
            }

            observedResult = result;

            Battle::TraceEvent event;
            event.type = Battle::TraceEventType::Result;
            event.battleSeed = observedSeed;
            event.result = result;
            appendFrame( event );
        };

        const Battle::Result result = Battle::Loader( attacker, defender, battleTile, nullptr, &observer );
        if ( !framingOk || streamBytes.empty() || expectedEvents.size() < 3 || !setupSeen || observedResult.attacker != result.attacker
             || observedResult.defender != result.defender ) {
            return false;
        }

        // Validate each frame type and reject malformed frames.
        for ( const Battle::TraceEvent & expected : expectedEvents ) {
            const std::vector<uint8_t> frame = Battle::serializeTraceEvent( expected );
            Battle::TraceEvent decoded;
            if ( frame.size() < 5 || !Battle::deserializeTraceEvent( frame, decoded ) || decoded.type != expected.type
                 || decoded.battleSeed != expected.battleSeed ) {
                return false;
            }

            std::vector<uint8_t> wrongVersion = frame;
            wrongVersion[4] = static_cast<uint8_t>( wrongVersion[4] + 1 );
            if ( Battle::deserializeTraceEvent( wrongVersion, decoded ) ) {
                return false;
            }

            std::vector<uint8_t> truncated = frame;
            truncated.pop_back();
            if ( Battle::deserializeTraceEvent( truncated, decoded ) ) {
                return false;
            }

            std::vector<uint8_t> trailing = frame;
            trailing.push_back( 0 );
            if ( Battle::deserializeTraceEvent( trailing, decoded ) ) {
                return false;
            }

            std::vector<uint8_t> unknownType = frame;
            unknownType[5] = 0xFF;
            if ( Battle::deserializeTraceEvent( unknownType, decoded ) ) {
                return false;
            }
        }

        // Decode the concatenated stream fed in arbitrary small chunks.
        Battle::TraceEventDecoder decoder;
        std::vector<Battle::TraceEvent> decodedEvents;
        size_t offset = 0;
        const std::array<size_t, 5> chunkPattern = { 1, 3, 2, 5, 7 };
        size_t patternIndex = 0;

        while ( offset < streamBytes.size() ) {
            const size_t chunkSize = std::min( chunkPattern[patternIndex % chunkPattern.size()], streamBytes.size() - offset );
            ++patternIndex;
            decoder.feed( streamBytes.data() + offset, chunkSize );
            offset += chunkSize;

            while ( true ) {
                Battle::TraceEvent event;
                const Battle::TraceEventDecodeStatus status = decoder.nextEvent( event );
                if ( status == Battle::TraceEventDecodeStatus::NeedMoreData ) {
                    break;
                }
                if ( status == Battle::TraceEventDecodeStatus::Invalid || decoder.hasError() ) {
                    return false;
                }
                decodedEvents.push_back( std::move( event ) );
            }
        }

        if ( decoder.hasError() || decodedEvents.size() != expectedEvents.size() ) {
            return false;
        }

        Battle::TraceEvent trailingCheckEvent;
        if ( decoder.nextEvent( trailingCheckEvent ) != Battle::TraceEventDecodeStatus::NeedMoreData ) {
            return false;
        }

        for ( size_t i = 0; i < decodedEvents.size(); ++i ) {
            const Battle::TraceEvent & decoded = decodedEvents[i];
            const Battle::TraceEvent & expected = expectedEvents[i];
            if ( decoded.type != expected.type || decoded.battleSeed != expected.battleSeed ) {
                return false;
            }
        }

        // Drive a spectator session from the decoded setup/entry/result events.
        const Battle::TraceEvent & setupEvent = decodedEvents.front();
        if ( setupEvent.type != Battle::TraceEventType::Setup || setupEvent.setup.tileIndex != battleTile
             || setupEvent.setup.attackerArmy != setupEventSetup.attackerArmy ) {
            return false;
        }

        Battle::Trace initialTrace;
        initialTrace.battleSeed = setupEvent.battleSeed;
        initialTrace.setup = setupEvent.setup;

        Battle::Result sessionResult;
        {
            Battle::SpectatorSession session( false );
            if ( !session.start( initialTrace ) ) {
                return false;
            }

            for ( size_t i = 1; i + 1 < decodedEvents.size(); ++i ) {
                if ( decodedEvents[i].type != Battle::TraceEventType::Entry || !session.feed( decodedEvents[i].entry ) ) {
                    return false;
                }
            }

            if ( !session.isFinished() ) {
                return false;
            }
            sessionResult = session.getResult();
        }

        const Battle::TraceEvent & resultEvent = decodedEvents.back();
        if ( resultEvent.type != Battle::TraceEventType::Result || resultEvent.result.attacker != result.attacker
             || resultEvent.result.defender != result.defender || sessionResult.attacker != result.attacker || sessionResult.defender != result.defender ) {
            return false;
        }

        // Invalid decoder states.
        Battle::TraceEventDecoder invalidDecoder;
        Battle::TraceEvent event;
        const std::vector<uint8_t> invalidSize = { 0x7F, 0xFF, 0xFF, 0xFF };
        invalidDecoder.feed( invalidSize );
        if ( invalidDecoder.nextEvent( event ) != Battle::TraceEventDecodeStatus::Invalid || !invalidDecoder.hasError() ) {
            return false;
        }

        Battle::TraceEventDecoder partialDecoder;
        const std::vector<uint8_t> firstFrame = Battle::serializeTraceEvent( expectedEvents.front() );
        if ( firstFrame.size() < 3 ) {
            return false;
        }
        partialDecoder.feed( std::vector<uint8_t>( firstFrame.begin(), firstFrame.begin() + 3 ) );
        if ( partialDecoder.nextEvent( event ) != Battle::TraceEventDecodeStatus::NeedMoreData ) {
            return false;
        }
        partialDecoder.feed( std::vector<uint8_t>( firstFrame.begin() + 3, firstFrame.end() ) );
        if ( partialDecoder.nextEvent( event ) != Battle::TraceEventDecodeStatus::EventReady || event.type != Battle::TraceEventType::Setup ) {
            return false;
        }

        return true;
    }

    bool testBattleCommandOrders( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        const int32_t battleTile = findOpenHorizontalRun();
        if ( battleTile < 0 ) {
            return false;
        }

        const PlayerColor attackerColor = humanColors[0];
        const PlayerColor defenderColor = humanColors[1];
        Players::SetPlayerControl( attackerColor, CONTROL_AI );
        Players::SetPlayerControl( defenderColor, CONTROL_AI );

        Army attacker;
        attacker.SetColor( attackerColor );
        attacker.JoinTroop( Monster( Monster::PEASANT ), 25, false );
        attacker.JoinTroop( Monster( Monster::ARCHER ), 10, false );

        Army defender;
        defender.SetColor( defenderColor );
        defender.JoinTroop( Monster( Monster::PEASANT ), 20, false );
        defender.JoinTroop( Monster( Monster::ARCHER ), 8, false );

        bool providerCalled = false;
        uint32_t orderedUnitUid = 0;

        Battle::CommandProvider provider = [&]( const Battle::Arena &, const Battle::Unit & unit, Battle::Actions & actions ) {
            if ( providerCalled ) {
                return false;
            }

            providerCalled = true;
            orderedUnitUid = unit.GetUID();
            actions.emplace_back( Battle::Command::SKIP, orderedUnitUid );
            return true;
        };

        PlayerOrder order;
        order.type = OrderType::DefaultHeroAction;
        order.heroId = 1;
        order.tileIndex = battleTile;

        TurnResolutionResult result;
        {
            const ResolutionDecisionScope decisionScope( result, nullptr );
            const ResolutionOrderScope orderScope( order, attackerColor );
            const BattleCommandProviderScope providerScope( &provider );
            const Battle::Result battleResult = Game::BattleLoader( attacker, defender, battleTile );
            if ( battleResult.attacker == 0 && battleResult.defender == 0 ) {
                return false;
            }
        }

        if ( !providerCalled || result.battles.size() != 1 ) {
            return false;
        }

        const ResolvedBattle & battle = result.battles[0];
        if ( battle.trace.entries.empty() || battle.trace.entries.front().command.GetType() != Battle::CommandType::SKIP
             || battle.trace.entries.front().currentUnitUid != orderedUnitUid || battle.trace.entries.front().command.empty() ) {
            return false;
        }

        const std::vector<uint8_t> bytes = Battle::serializeBattleTrace( battle.trace );
        Battle::Trace decoded;
        if ( bytes.empty() || !Battle::deserializeBattleTrace( bytes, decoded ) ) {
            return false;
        }

        const Battle::Result replayResult = Battle::Replay( decoded, false );
        return battle.result.attacker == replayResult.attacker && battle.result.defender == replayResult.defender
               && battle.result.attackerExperience == replayResult.attackerExperience && battle.result.defenderExperience == replayResult.defenderExperience;
    }

    bool testBattleInteractiveBatches( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        const int32_t battleTile = findOpenHorizontalRun();
        if ( battleTile < 0 ) {
            return false;
        }

        const PlayerColor attackerColor = humanColors[0];
        const PlayerColor defenderColor = humanColors[1];

        const auto makeArmies = [attackerColor, defenderColor]( Army & attacker, Army & defender ) {
            attacker.SetColor( attackerColor );
            attacker.JoinTroop( Monster( Monster::PEASANT ), 25, false );
            attacker.JoinTroop( Monster( Monster::ARCHER ), 10, false );
            defender.SetColor( defenderColor );
            defender.JoinTroop( Monster( Monster::PEASANT ), 20, false );
            defender.JoinTroop( Monster( Monster::ARCHER ), 8, false );
        };

        const bool previousAutoResolve = Settings::Get().BattleAutoResolve();
        Settings::Get().setBattleAutoResolve( true );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        Army attacker;
        Army defender;
        makeArmies( attacker, defender );
        Battle::Trace trace;
        const Battle::Result initialResult = Battle::Loader( attacker, defender, battleTile, &trace );
        if ( initialResult.attacker == 0 && initialResult.defender == 0 ) {
            return false;
        }

        Battle::Trace setupTrace;
        setupTrace.battleSeed = trace.battleSeed;
        setupTrace.setup = trace.setup;
        std::vector<Battle::CommandBatch> batches;
        const Battle::Result interactiveResult = Battle::RunInteractiveSnapshot( setupTrace, batches, attackerColor );
        if ( batches.empty() ) {
            return false;
        }

        const std::vector<uint8_t> batchBytes = Battle::serializeCommandBatches( batches );
        std::vector<Battle::CommandBatch> decodedBatches;
        if ( batchBytes.empty() || !Battle::deserializeCommandBatches( batchBytes, decodedBatches ) || decodedBatches.size() != batches.size() ) {
            return false;
        }
        for ( size_t i = 0; i < batches.size(); ++i ) {
            if ( decodedBatches[i].turnNumber != batches[i].turnNumber || decodedBatches[i].unitUid != batches[i].unitUid
                 || decodedBatches[i].commands.size() != batches[i].commands.size() ) {
                return false;
            }
            for ( size_t j = 0; j < batches[i].commands.size(); ++j ) {
                if ( decodedBatches[i].commands[j].GetType() != batches[i].commands[j].GetType()
                     || static_cast<const std::vector<int> &>( decodedBatches[i].commands[j] )
                            != static_cast<const std::vector<int> &>( batches[i].commands[j] ) ) {
                    return false;
                }
            }
        }

        Army replayAttacker;
        Army replayDefender;
        makeArmies( replayAttacker, replayDefender );

        size_t batchIndex = 0;
        bool mismatch = false;
        Battle::CommandProvider provider = [&]( const Battle::Arena & arena, const Battle::Unit & unit, Battle::Actions & actions ) {
            if ( batchIndex >= batches.size() ) {
                mismatch = true;
                return false;
            }
            const Battle::CommandBatch & batch = batches[batchIndex];
            if ( batch.turnNumber != arena.GetTurnNumber() || batch.unitUid != unit.GetUID() ) {
                mismatch = true;
                return false;
            }
            for ( const Battle::Command & command : batch.commands ) {
                actions.push_back( command );
            }
            ++batchIndex;
            return true;
        };

        Battle::Trace replayTrace;
        const Battle::Result replayResult = Battle::Loader( replayAttacker, replayDefender, battleTile, &replayTrace, nullptr, &provider );
        if ( mismatch || batchIndex != batches.size() || interactiveResult.attacker != replayResult.attacker
             || interactiveResult.defender != replayResult.defender || interactiveResult.attackerExperience != replayResult.attackerExperience
             || interactiveResult.defenderExperience != replayResult.defenderExperience
             || interactiveResult.numOfDeadUnitsForNecromancy != replayResult.numOfDeadUnitsForNecromancy ) {
            return false;
        }

        Army previewAttacker;
        Army previewDefender;
        makeArmies( previewAttacker, previewDefender );
        const uint32_t previewIndexBefore = previewAttacker.GetTroop( 0 )->GetCount();
        const bool previousPreviewMode = Game::isNetworkPreviewMode();
        Game::setNetworkPreviewMode( true );
        const Battle::Result previewResult = Game::BattleLoader( previewAttacker, previewDefender, battleTile );
        const bool previewBattle = Game::isNetworkPreviewBattle();
        Game::setNetworkPreviewMode( previousPreviewMode );
        return previewBattle && previewResult.attacker == 0 && previewResult.defender == 0
               && previewAttacker.GetTroop( 0 )->GetCount() == previewIndexBefore;
    }

    bool testNetworkAllyBattleViewer( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        const bool previousAutoResolve = Settings::Get().BattleAutoResolve();
        Settings::Get().setBattleAutoResolve( false );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        const PlayerColor hostColor = humanColors[0];
        const PlayerColor allyColor = humanColors[1];
        Player * hostPlayer = Players::Get( hostColor );
        Player * allyPlayer = Players::Get( allyColor );
        if ( hostPlayer == nullptr || allyPlayer == nullptr ) {
            return false;
        }
        const PlayerColorsSet hostFriendsBefore = hostPlayer->GetFriends();
        const PlayerColorsSet allyFriendsBefore = allyPlayer->GetFriends();
        hostPlayer->SetFriends( static_cast<PlayerColorsSet>( hostColor ) | allyColor );
        allyPlayer->SetFriends( static_cast<PlayerColorsSet>( hostColor ) | allyColor );
        struct FriendsRestorer
        {
            PlayerColor hostColor;
            PlayerColor allyColor;
            PlayerColorsSet hostFriends;
            PlayerColorsSet allyFriends;

            ~FriendsRestorer()
            {
                if ( Player * host = Players::Get( hostColor ) ) {
                    host->SetFriends( hostFriends );
                }
                if ( Player * ally = Players::Get( allyColor ) ) {
                    ally->SetFriends( allyFriends );
                }
            }
        };
        const FriendsRestorer friendsRestorer{ hostColor, allyColor, hostFriendsBefore, allyFriendsBefore };

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "ally-battle-map", humanColors, "HostAlly" );
        Network::ClientGameSession client( *clientTransport, "ally-battle-map", "Ally", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24695 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.localColor() != allyColor ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        Heroes * hero = findHeroForColor( hostColor );
        if ( runStart < 0 || hero == nullptr ) {
            return false;
        }

        hero->GetArmy().Clean();
        hero->GetArmy().JoinTroop( Monster( Monster::PEASANT ), 5, false );
        const int32_t targetTile = runStart + 1;
        Maps::Tile & monsterTile = currentWorld.getTile( targetTile );
        Maps::setMonsterOnTile( monsterTile, Monster( Monster::PEASANT ), 2 );
        Maps::setMonsterOnTileJoinCondition( monsterTile, Monster::JOIN_CONDITION_SKIP );

        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        PlayerOrder order;
        order.type = OrderType::DefaultHeroAction;
        order.heroId = hero->GetID();
        order.tileIndex = targetTile;
        hostOrders.orders.push_back( order );

        TurnOrders allyOrders;
        allyOrders.color = allyColor;
        host.beginTurn();
        if ( !host.submitLocalOrders( hostOrders ) || !client.submitOrders( allyOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        std::vector<TurnResolutionResult> results;
        if ( !host.resolveTurn( results, false, false ) || results.size() != 2 ) {
            return false;
        }

        bool allyPlaybackObserved = false;
        for ( int i = 0; i < 12; ++i ) {
            client.process();
            if ( client.isWatchingAllyBattle() ) {
                allyPlaybackObserved = true;
            }
            if ( client.closeFinishedAllyBattle() ) {
                allyPlaybackObserved = true;
            }
        }

        client.shutdown();
        host.shutdown();
        return allyPlaybackObserved;
    }

    class FailingConnectionTransport final : public Network::Transport
    {
    public:
        bool listen( const Network::Endpoint & /* endpoint */ ) override
        {
            return true;
        }

        bool connect( const Network::Endpoint & /* endpoint */ ) override
        {
            _connected = true;
            return true;
        }

        void shutdown() override
        {
            _connected = false;
            _events.clear();
        }

        void poll() override
        {
            if ( !_connected ) {
                return;
            }
            _connected = false;
            Network::Event event;
            event.type = Network::Event::Type::ConnectionFailed;
            event.peer = 1;
            event.reason = 123;
            event.text = "Connection timed out.";
            _events.push_back( std::move( event ) );
        }

        bool send( const Network::PeerId /* peer */, const Network::Channel /* channel */, const Network::SendMode /* mode */,
                   const std::vector<uint8_t> & /* payload */ ) override
        {
            return true;
        }

        bool broadcast( const Network::Channel /* channel */, const Network::SendMode /* mode */, const std::vector<uint8_t> & /* payload */,
                        const Network::PeerId /* exceptPeer */ = Network::INVALID_PEER_ID ) override
        {
            return true;
        }

        void disconnect( const Network::PeerId /* peer */ ) override {}

        std::vector<Network::Event> takeEvents() override
        {
            std::vector<Network::Event> events;
            events.swap( _events );
            return events;
        }

        std::vector<Network::PeerId> peers() const override
        {
            return {};
        }

        Network::TransportServiceStatus serviceStatus() const override
        {
            Network::TransportServiceStatus status;
            status.state = Network::TransportServiceState::Failed;
            status.message = "Rendezvous server unavailable.";
            return status;
        }

    private:
        bool _connected{ false };
        std::vector<Network::Event> _events;
    };

    bool testNetworkConnectionDiagnostics( const std::string & mapPath )
    {
        (void)mapPath;

        auto transport = std::make_unique<FailingConnectionTransport>();
        Network::ClientLobby client( std::move( transport ), std::string(), "Alice", std::vector<PlayerColor>() );
        const Network::Endpoint endpoint{ "relay.example.com", 24568 };
        if ( !client.connect( endpoint ) || !client.connectionFailureReason().empty() || client.isConnectionFailed() ) {
            return false;
        }

        const Network::TransportServiceStatus initialStatus = client.serviceStatus();
        if ( initialStatus.state != Network::TransportServiceState::Failed || initialStatus.message != "Rendezvous server unavailable." ) {
            return false;
        }

        client.process();
        if ( !client.isConnectionFailed() || client.connectionFailureReason() != "Connection timed out." || client.isJoined()
             || client.connectionDiagnostics().path != Network::ConnectionPath::Unknown ) {
            return false;
        }

        client.shutdown();
        return !client.isConnectionFailed() && client.connectionFailureReason().empty();
    }

    bool testNetworkReconnectResume( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "reconnect-map", humanColors, "HostReconnect" );
        Network::ClientGameSession client( *clientTransport, "reconnect-map", "RemoteReconnect", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24710 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 16 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        const PlayerColor remoteColor = client.localColor();
        if ( remoteColor != humanColors[1] || !host.broadcastLobbyStart() ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.isGameStarted(); ++i ) {
            client.process();
        }
        if ( !client.isGameStarted() ) {
            return false;
        }

        if ( !host.requestOrders() ) {
            return false;
        }
        host.beginTurn();
        for ( int i = 0; i < 8 && client.turnStarts() == 0; ++i ) {
            client.process();
        }
        if ( client.turnStarts() == 0 ) {
            return false;
        }

        network.simulateNetworkDrop();
        for ( int i = 0; i < 12 && ( !host.isPlayerReconnecting( remoteColor ) || !client.isConnectionFailed() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.isPlayerReconnecting( remoteColor ) || !host.allPlayersJoined() || !client.isConnectionFailed() || client.isJoined() ) {
            return false;
        }

        const uint32_t updatesBeforeReconnect = client.worldStateUpdates();
        if ( !client.reconnect() ) {
            return false;
        }
        for ( int i = 0; i < 40 && ( host.isPlayerReconnecting( remoteColor ) || !client.isJoined() || !client.isGameStarted() || !client.isWorldSynced() ); ++i ) {
            host.process();
            client.process();
        }
        if ( host.isPlayerReconnecting( remoteColor ) || !client.isJoined() || !client.isGameStarted() || !client.isWorldSynced() || client.localColor() != remoteColor
             || client.worldStateUpdates() <= updatesBeforeReconnect ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.hasResumedOrderRequest(); ++i ) {
            host.process();
            client.process();
        }
        if ( !client.hasResumedOrderRequest() ) {
            return false;
        }
        client.clearResumedOrderRequest();

        Heroes * hostHero = findHeroForColor( humanColors[0] );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }
        TurnOrders hostOrders;
        hostOrders.color = humanColors[0];
        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        if ( !collectHeroActionOrder( hostOrders, *hostHero, OrderType::ToggleSleep ) || !collectHeroActionOrder( remoteOrders, *remoteHero, OrderType::ToggleSleep )
             || !host.submitLocalOrders( hostOrders ) || !client.submitOrders( remoteOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        std::vector<TurnResolutionResult> results;
        if ( !host.resolveTurn( results, false, true ) || results.size() != 2 ) {
            return false;
        }
        const uint32_t updatesBeforeResolution = client.worldStateUpdates();
        for ( int i = 0; i < 12 && client.worldStateUpdates() == updatesBeforeResolution; ++i ) {
            client.process();
        }
        const bool resolvedStateDelivered = client.worldStateUpdates() > updatesBeforeResolution;

        client.shutdown();
        host.shutdown();
        return resolvedStateDelivered;
    }

    bool testNetworkDisconnectSave( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousPriceOfLoyaltySupport = conf.isPriceOfLoyaltySupported();
        conf.EnablePriceOfLoyaltySupport( true );
        struct PriceOfLoyaltySupportRestorer
        {
            bool previous;

            ~PriceOfLoyaltySupportRestorer()
            {
                Settings::Get().EnablePriceOfLoyaltySupport( previous );
            }
        };
        const PriceOfLoyaltySupportRestorer priceOfLoyaltySupportRestorer{ previousPriceOfLoyaltySupport };

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "disconnect-save-map", humanColors, "HostSave" );
        Network::ClientGameSession client( *clientTransport, "disconnect-save-map", "RemoteSave", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24713 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 16 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        const PlayerColor remoteColor = client.localColor();
        if ( remoteColor != humanColors[1] || !host.broadcastLobbyStart() ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.isGameStarted(); ++i ) {
            client.process();
        }
        if ( !client.isGameStarted() || !host.requestOrders() ) {
            return false;
        }
        host.beginTurn();
        for ( int i = 0; i < 8 && client.turnStarts() == 0; ++i ) {
            client.process();
        }
        if ( client.turnStarts() == 0 ) {
            return false;
        }

        network.simulateNetworkDrop();
        for ( int i = 0; i < 12 && ( !host.isPlayerReconnecting( remoteColor ) || !client.isConnectionFailed() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.isPlayerReconnecting( remoteColor ) || !host.canSaveGameState() || !host.consumePlayerDisconnectedFlag() || host.consumePlayerDisconnectedFlag() ) {
            return false;
        }

        const int32_t savedGold = World::Get().GetKingdom( humanColors[0] ).GetFunds().gold;
        const uint32_t savedDay = World::Get().GetDay();
        const std::string savePath = "/tmp/fh2_network_disconnect_save_test.savm";
        std::remove( savePath.c_str() );
        const bool saved = Game::Save( savePath );
        client.shutdown();
        host.shutdown();
        if ( !saved ) {
            std::remove( savePath.c_str() );
            return false;
        }

        // Mutate the live world so loading must restore the saved disconnect-time state.
        Funds extraGold;
        extraGold.gold = 123;
        World::Get().GetKingdom( humanColors[0] ).AddFundsResource( extraGold );

        const fheroes2::GameMode loadMode = Game::LoadNetworkSave( savePath );
        std::remove( savePath.c_str() );
        if ( loadMode != fheroes2::GameMode::START_GAME || !conf.LoadedGameVersion() || !conf.IsGameType( Game::TYPE_NETWORK )
             || Game::GetSaveFileExtension( Game::TYPE_NETWORK ) != ".savm" ) {
            return false;
        }
        if ( World::Get().GetKingdom( humanColors[0] ).GetFunds().gold != savedGold || World::Get().GetDay() != savedDay ) {
            return false;
        }

        std::vector<PlayerColor> expectedHumanColors{ humanColors[0], remoteColor };
        std::sort( expectedHumanColors.begin(), expectedHumanColors.end() );
        const std::vector<PlayerColor> loadedHumanColors = PlayerColorsVector( conf.GetPlayers().GetColors( CONTROL_HUMAN, true ) );
        return loadedHumanColors == expectedHumanColors && Players::Get( remoteColor ) != nullptr && Players::Get( remoteColor )->GetControl() == CONTROL_HUMAN;
    }

    bool testAutoSaveRotation( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.empty() ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        const std::string extension = Game::GetSaveFileExtension();
        const std::string savePath = System::concatPath( Game::GetSaveDir(), std::string( "AUTOSAVE" ) + extension );
        const std::string previousPath = System::concatPath( Game::GetSaveDir(), std::string( "AUTOSAVE_PREVIOUS" ) + extension );
        struct FileBackup
        {
            std::string path;
            std::string bytes;
            bool existed{ false };

            ~FileBackup()
            {
                std::remove( path.c_str() );
                if ( existed ) {
                    std::ofstream output( path, std::ios::binary | std::ios::trunc );
                    output.write( bytes.data(), static_cast<std::streamsize>( bytes.size() ) );
                }
            }
        };
        const auto readBytes = []( const std::string & path, std::string & bytes ) {
            bytes.clear();
            std::ifstream input( path, std::ios::binary | std::ios::ate );
            if ( !input ) {
                return false;
            }
            const std::streamoff size = input.tellg();
            if ( size > 0 ) {
                bytes.resize( static_cast<size_t>( size ) );
                input.seekg( 0 );
                input.read( bytes.data(), size );
            }
            return static_cast<bool>( input ) || size == 0;
        };
        FileBackup saveBackup{ savePath, {}, System::IsFile( savePath ) };
        if ( saveBackup.existed ) {
            readBytes( savePath, saveBackup.bytes );
        }
        FileBackup previousBackup{ previousPath, {}, System::IsFile( previousPath ) };
        if ( previousBackup.existed ) {
            readBytes( previousPath, previousBackup.bytes );
        }

        if ( !Game::AutoSave() ) {
            return false;
        }
        std::string firstSave;
        if ( !System::IsFile( savePath ) || !readBytes( savePath, firstSave ) || firstSave.empty() ) {
            return false;
        }

        Funds extraGold;
        extraGold.gold = 321;
        World::Get().GetKingdom( humanColors[0] ).AddFundsResource( extraGold );
        if ( !Game::AutoSave() ) {
            return false;
        }

        std::string secondSave;
        std::string rotatedPrevious;
        if ( !System::IsFile( savePath ) || !System::IsFile( previousPath ) || !readBytes( savePath, secondSave ) || !readBytes( previousPath, rotatedPrevious ) ) {
            return false;
        }
        return rotatedPrevious == firstSave && secondSave != firstSave;
    }

    bool testNetworkHostReplaceDisconnectedWithAI( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "replace-ai-map", humanColors, "HostReplace" );
        Network::ClientGameSession client( *clientTransport, "replace-ai-map", "RemoteReplace", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24715 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 16 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        const PlayerColor remoteColor = client.localColor();
        if ( remoteColor != humanColors[1] || !host.broadcastLobbyStart() ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.isGameStarted(); ++i ) {
            client.process();
        }
        if ( !client.isGameStarted() || !host.requestOrders() ) {
            return false;
        }
        host.beginTurn();
        TurnOrders hostOrders;
        hostOrders.color = humanColors[0];
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.turnStarts() == 0; ++i ) {
            client.process();
        }
        if ( client.turnStarts() == 0 ) {
            return false;
        }

        network.simulateNetworkDrop();
        for ( int i = 0; i < 12 && ( !host.isPlayerReconnecting( remoteColor ) || !client.isConnectionFailed() ); ++i ) {
            host.process();
            client.process();
        }
        const std::vector<PlayerColor> disconnected = host.disconnectedPlayerColors();
        if ( !host.isPlayerReconnecting( remoteColor ) || disconnected.size() != 1 || disconnected.front() != remoteColor || !host.consumePlayerDisconnectedFlag()
             || host.allOrdersReady() ) {
            return false;
        }

        if ( host.replaceDisconnectedPlayersWithAI() != 1 || host.isPlayerReconnecting( remoteColor ) || !host.isPlayerReplacedByAI( remoteColor )
             || !host.disconnectedPlayerColors().empty() || host.humanColors().size() != humanColors.size() || !host.allPlayersJoined() || !host.allOrdersReady()
             || Players::Get( remoteColor ) == nullptr || Players::Get( remoteColor )->GetControl() != CONTROL_AI ) {
            return false;
        }

        if ( client.reconnect() ) {
            for ( int i = 0; i < 24 && !client.isRejected(); ++i ) {
                host.process();
                client.process();
            }
        }
        if ( !client.isRejected() || client.isJoined() ) {
            return false;
        }

        std::vector<TurnResolutionResult> results;
        if ( !host.resolveTurn( results, false, true ) || results.size() != 1 || Players::Get( remoteColor ) == nullptr
             || Players::Get( remoteColor )->GetControl() != CONTROL_AI || !host.isPlayerReplacedByAI( remoteColor ) ) {
            return false;
        }

        host.requestHostEndGame();
        const bool endGameRequested = host.consumeHostEndGameRequest() && !host.consumeHostEndGameRequest();

        client.shutdown();
        host.shutdown();
        return endGameRequested;
    }

    bool testNetworkSpectatorReconnect( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        auto spectatorTransport = network.createTransport();
        if ( !hostTransport || !clientTransport || !spectatorTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "spectator-reconnect-map", humanColors, "HostSpectator" );
        Network::ClientGameSession client( *clientTransport, "spectator-reconnect-map", "RemotePlayer", humanColors );
        Network::ClientGameSession spectator( *spectatorTransport, "spectator-reconnect-map", "Watcher", humanColors, true, false, true );
        const Network::Endpoint endpoint{ "127.0.0.1", 24716 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) || !spectator.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 16 && ( !host.allPlayersJoined() || !client.isJoined() || !spectator.isJoined() ); ++i ) {
            host.process();
            client.process();
            spectator.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !spectator.isJoined() || !spectator.isSpectator() || spectator.localColor() != PlayerColor::NONE
             || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && ( client.worldStateUpdates() == 0 || spectator.worldStateUpdates() == 0 ); ++i ) {
            client.process();
            spectator.process();
        }
        if ( client.worldStateUpdates() == 0 || spectator.worldStateUpdates() == 0 || !host.broadcastLobbyStart() ) {
            return false;
        }
        for ( int i = 0; i < 8 && ( !client.isGameStarted() || !spectator.isGameStarted() ); ++i ) {
            client.process();
            spectator.process();
        }
        if ( !client.isGameStarted() || !spectator.isGameStarted() || !host.requestOrders() ) {
            return false;
        }
        host.beginTurn();
        for ( int i = 0; i < 8 && ( client.turnStarts() == 0 || spectator.turnStarts() == 0 ); ++i ) {
            client.process();
            spectator.process();
        }
        if ( client.turnStarts() == 0 || spectator.turnStarts() == 0 ) {
            return false;
        }

        const uint32_t spectatorUpdatesBeforeDrop = spectator.worldStateUpdates();
        network.simulateNetworkDrop();
        for ( int i = 0; i < 12 && ( !spectator.isConnectionFailed() || !client.isConnectionFailed() ); ++i ) {
            host.process();
            client.process();
            spectator.process();
        }
        if ( spectator.isJoined() || !spectator.isConnectionFailed() || !spectator.reconnect() ) {
            return false;
        }
        for ( int i = 0; i < 24 && ( !spectator.isJoined() || !spectator.isGameStarted() || !spectator.isWorldSynced() ); ++i ) {
            host.process();
            spectator.process();
        }
        if ( !spectator.isJoined() || !spectator.isSpectator() || spectator.localColor() != PlayerColor::NONE || !spectator.isGameStarted() || !spectator.isWorldSynced()
             || spectator.worldStateUpdates() <= spectatorUpdatesBeforeDrop || host.spectatorPeers().size() != 1 ) {
            return false;
        }

        const uint32_t spectatorUpdatesAfterReconnect = spectator.worldStateUpdates();
        if ( !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && spectator.worldStateUpdates() == spectatorUpdatesAfterReconnect; ++i ) {
            host.process();
            spectator.process();
        }
        const bool liveUpdateDelivered = spectator.worldStateUpdates() > spectatorUpdatesAfterReconnect;

        client.shutdown();
        spectator.shutdown();
        host.shutdown();
        return liveUpdateDelivered;
    }

    bool testNetworkHostLossRecovery( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousPriceOfLoyaltySupport = conf.isPriceOfLoyaltySupported();
        conf.EnablePriceOfLoyaltySupport( true );
        struct PriceOfLoyaltySupportRestorer
        {
            bool previous;

            ~PriceOfLoyaltySupportRestorer()
            {
                Settings::Get().EnablePriceOfLoyaltySupport( previous );
            }
        };
        const PriceOfLoyaltySupportRestorer priceOfLoyaltySupportRestorer{ previousPriceOfLoyaltySupport };

        const std::string recoveryPath = Game::GetNetworkRecoverySavePath();
        std::string previousRecovery;
        bool hadPreviousRecovery = false;
        if ( System::IsFile( recoveryPath ) ) {
            std::ifstream existing( recoveryPath, std::ios::binary | std::ios::ate );
            if ( existing ) {
                const std::streamoff size = existing.tellg();
                if ( size > 0 ) {
                    previousRecovery.resize( static_cast<size_t>( size ) );
                    existing.seekg( 0 );
                    existing.read( previousRecovery.data(), size );
                }
                hadPreviousRecovery = true;
            }
        }
        struct RecoveryFileRestorer
        {
            std::string path;
            std::string previous;
            bool existed;

            ~RecoveryFileRestorer()
            {
                if ( existed ) {
                    std::ofstream restored( path, std::ios::binary | std::ios::trunc );
                    if ( !previous.empty() ) {
                        restored.write( previous.data(), static_cast<std::streamsize>( previous.size() ) );
                    }
                }
                else {
                    std::remove( path.c_str() );
                }
            }
        };
        const RecoveryFileRestorer recoveryFileRestorer{ recoveryPath, previousRecovery, hadPreviousRecovery };

        const std::string mapId = System::GetFileName( conf.getCurrentMapInfo().filename );
        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, mapId, humanColors, "HostLossHost" );
        Network::ClientGameSession client( *clientTransport, mapId, "HostLossClient", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24714 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 16 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        const PlayerColor remoteColor = client.localColor();
        if ( remoteColor != humanColors[1] || !host.broadcastLobbyStart() ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.isGameStarted(); ++i ) {
            client.process();
        }
        if ( !client.isGameStarted() || !host.requestOrders() ) {
            return false;
        }
        host.beginTurn();
        for ( int i = 0; i < 8 && client.turnStarts() == 0; ++i ) {
            client.process();
        }
        if ( client.turnStarts() == 0 ) {
            return false;
        }
        const uint32_t turnStartsBeforeLoss = client.turnStarts();
        const int32_t savedGold = World::Get().GetKingdom( humanColors[0] ).GetFunds().gold;
        const uint32_t savedDay = World::Get().GetDay();

        host.shutdown();
        for ( int i = 0; i < 12 && !client.isHostShutdown(); ++i ) {
            client.process();
        }
        if ( !client.isHostShutdown() || client.isJoined() || !client.hasRecoverableWorldState() ) {
            return false;
        }

        // Mutate the live world so recovery must restore the last authoritative snapshot.
        Funds extraGold;
        extraGold.gold = 77;
        World::Get().GetKingdom( humanColors[0] ).AddFundsResource( extraGold );
        if ( !client.restoreLastAuthoritativeWorldState() || !Game::SaveNetworkRecoveryCopy() || !System::IsFile( recoveryPath )
             || recoveryPath.find( ".savm" ) == std::string::npos ) {
            return false;
        }

        const fheroes2::GameMode loadMode = Game::LoadNetworkSave( recoveryPath );
        if ( loadMode != fheroes2::GameMode::START_GAME || !conf.LoadedGameVersion() || !conf.IsGameType( Game::TYPE_NETWORK ) || World::Get().GetDay() != savedDay
             || World::Get().GetKingdom( humanColors[0] ).GetFunds().gold != savedGold ) {
            return false;
        }
        std::vector<PlayerColor> expectedHumanColors{ humanColors[0], remoteColor };
        std::sort( expectedHumanColors.begin(), expectedHumanColors.end() );
        const std::vector<PlayerColor> loadedHumanColors = PlayerColorsVector( conf.GetPlayers().GetColors( CONTROL_HUMAN, true ) );
        if ( loadedHumanColors != expectedHumanColors ) {
            return false;
        }

        auto recoveredHostTransport = network.createTransport();
        if ( !recoveredHostTransport ) {
            return false;
        }
        Network::HostLobby recoveredHost( std::move( recoveredHostTransport ), mapId, "RecoveredHost", loadedHumanColors, true );
        const Network::Endpoint recoveredEndpoint{ "127.0.0.1", 24714 };
        if ( !recoveredHost.start( recoveredEndpoint ) || !client.reconnect() ) {
            return false;
        }
        for ( int i = 0; i < 16 && ( !recoveredHost.allPlayersJoined() || !client.isJoined() ); ++i ) {
            recoveredHost.process();
            client.process();
        }
        if ( !recoveredHost.allPlayersJoined() || !client.isJoined() || client.localColor() != remoteColor || !client.setLocalReady( true ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && !recoveredHost.allClientsReady(); ++i ) {
            recoveredHost.process();
            client.process();
        }
        if ( !recoveredHost.allClientsReady() || !recoveredHost.startGame() ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !client.isGameStarted() || !client.isWorldSynced() ); ++i ) {
            client.process();
        }
        if ( !client.isGameStarted() || !client.isWorldSynced() || client.localColor() != remoteColor || World::Get().GetDay() != savedDay
             || World::Get().GetKingdom( humanColors[0] ).GetFunds().gold != savedGold ) {
            return false;
        }
        if ( !recoveredHost.gameSession().requestOrders() ) {
            return false;
        }
        recoveredHost.gameSession().beginTurn();
        for ( int i = 0; i < 12 && client.turnStarts() <= turnStartsBeforeLoss; ++i ) {
            client.process();
        }
        const bool resumedTurns = client.turnStarts() > turnStartsBeforeLoss;

        client.shutdown();
        recoveredHost.shutdown();
        return resumedTurns;
    }

    bool testNetworkReconnectPendingDecision( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        conf.setBattleAutoResolve( true );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }
        const int32_t remoteHeroId = remoteHero->GetID();
        hostHero->GetPath().Reset();
        hostHero->SetMove( false );
        remoteHero->GetPath().Reset();
        remoteHero->SetMove( false );
        remoteHero->Move2Dest( runStart );
        const int32_t targetTile = runStart + 1;
        currentWorld.getTile( targetTile ).setMainObjectType( MP2::OBJ_HUT_OF_MAGI );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "reconnect-decision-map", humanColors, "HostDecision" );
        Network::ClientGameSession client( *clientTransport, "reconnect-decision-map", "RemoteDecision", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24711 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor || !host.broadcastLobbyStart() ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.isGameStarted(); ++i ) {
            client.process();
        }

        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        PlayerOrder actionOrder;
        actionOrder.type = OrderType::DefaultHeroAction;
        actionOrder.heroId = remoteHeroId;
        actionOrder.tileIndex = targetTile;
        remoteOrders.orders.push_back( actionOrder );
        if ( !client.submitOrders( remoteOrders ) ) {
            return false;
        }

        host.beginTurn();
        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        int phase = 0;
        bool sawReconnecting = false;
        bool receivedRequest = false;
        bool sentResponse = false;
        uint32_t requestId = 0;
        uint32_t reconnectedWorldUpdates = 0;

        host.setWaitUiCallback( [&]( const std::string & ) -> bool {
            if ( phase == 0 ) {
                network.simulateNetworkDrop();
                client.process();
                ++phase;
                return true;
            }
            if ( phase == 1 ) {
                for ( int i = 0; i < 12 && ( !host.isPlayerReconnecting( remoteColor ) || !client.isConnectionFailed() ); ++i ) {
                    host.process();
                    client.process();
                }
                sawReconnecting = host.isPlayerReconnecting( remoteColor ) && client.isConnectionFailed() && !client.isJoined();
                if ( !sawReconnecting || !client.reconnect() ) {
                    phase = 4;
                    return true;
                }
                ++phase;
                return true;
            }
            if ( phase == 2 ) {
                client.process();
                Network::PendingResolutionDecision request;
                if ( client.takePendingResolutionDecision( request ) ) {
                    receivedRequest = true;
                    requestId = request.requestId;
                    reconnectedWorldUpdates = client.worldStateUpdates();
                    sentResponse = client.submitResolutionDecision( request.requestId, Dialog::OK );
                    ++phase;
                }
                return true;
            }
            for ( int i = 0; i < 4 && !sentResponse; ++i ) {
                client.process();
                Network::PendingResolutionDecision request;
                if ( client.takePendingResolutionDecision( request ) ) {
                    receivedRequest = request.requestId == requestId;
                    sentResponse = client.submitResolutionDecision( request.requestId, Dialog::OK );
                    ++phase;
                }
            }
            return true;
        } );

        std::vector<TurnResolutionResult> results;
        const bool resolved = host.resolveTurn( results, false, false );
        const bool ok = resolved && results.size() == 2 && sawReconnecting && client.isJoined() && client.localColor() == remoteColor && receivedRequest && sentResponse
                        && reconnectedWorldUpdates > 0 && phase == 3;

        client.shutdown();
        host.shutdown();
        return ok;
    }

    bool testNetworkReconnectInteractiveBattle( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        conf.setBattleAutoResolve( false );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }
        hostHero->GetPath().Reset();
        hostHero->SetMove( false );
        remoteHero->GetPath().Reset();
        remoteHero->SetMove( false );
        hostHero->Move2Dest( runStart + 1 );
        remoteHero->Move2Dest( runStart );
        hostHero->GetArmy().Clean();
        hostHero->GetArmy().JoinTroop( Monster( Monster::PEASANT ), 5, false );
        remoteHero->GetArmy().Clean();
        remoteHero->GetArmy().JoinTroop( Monster( Monster::ARCHER ), 5, false );
        currentWorld.ClearFog( hostColor );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();

        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        if ( !collectHeroActionOrder( remoteOrders, *remoteHero, OrderType::DefaultHeroAction, hostHero->GetIndex() ) ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        auto spectatorTransport = network.createTransport();
        if ( !hostTransport || !clientTransport || !spectatorTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "reconnect-battle-map", humanColors, "HostBattle" );
        Network::ClientGameSession client( *clientTransport, "reconnect-battle-map", "RemoteBattle", humanColors );
        Network::ClientGameSession spectator( *spectatorTransport, "reconnect-battle-map", "BattleWatcher", humanColors, false, false, true );
        const Network::Endpoint endpoint{ "127.0.0.1", 24712 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) || !spectator.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() || !spectator.isJoined() ); ++i ) {
            host.process();
            client.process();
            spectator.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !spectator.isJoined() || !host.syncWorldState() || !host.broadcastLobbyStart() ) {
            return false;
        }
        for ( int i = 0; i < 8 && ( client.worldStateUpdates() == 0 || !client.isGameStarted() || spectator.worldStateUpdates() == 0 || !spectator.isGameStarted() );
              ++i ) {
            client.process();
            spectator.process();
        }
        if ( client.worldStateUpdates() == 0 || client.localColor() != remoteColor || !client.submitOrders( remoteOrders ) ) {
            return false;
        }

        host.beginTurn();
        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        int phase = 0;
        bool sawReconnecting = false;
        bool sawSpectatorReconnecting = false;
        bool receivedResumeStart = false;
        bool sentResponse = false;
        uint32_t interactiveBattleId = 0;
        uint32_t requestedTurnNumber = 0;
        uint32_t requestedUnitUid = 0;

        host.setWaitUiCallback( [&]( const std::string & ) -> bool {
            if ( phase == 0 ) {
                network.simulateNetworkDrop();
                client.process();
                spectator.process();
                ++phase;
                return true;
            }
            if ( phase == 1 ) {
                for ( int i = 0; i < 12 && ( !host.isPlayerReconnecting( remoteColor ) || !client.isConnectionFailed() || !spectator.isConnectionFailed() ); ++i ) {
                    host.process();
                    client.process();
                    spectator.process();
                }
                sawReconnecting = host.isPlayerReconnecting( remoteColor ) && client.isConnectionFailed() && !client.isJoined();
                sawSpectatorReconnecting = spectator.isConnectionFailed() && !spectator.isJoined();
                if ( !sawReconnecting || !sawSpectatorReconnecting || !client.reconnect() || !spectator.reconnect() ) {
                    phase = 4;
                    return true;
                }
                spectator.takeBattleEvents();
                ++phase;
                return true;
            }
            if ( phase >= 2 && phase < 4 ) {
                for ( int i = 0; i < 12 && !sentResponse; ++i ) {
                    client.process();
                    spectator.process();
                    Network::PendingInteractiveBattle start;
                    if ( !receivedResumeStart && client.takePendingInteractiveBattle( start ) ) {
                        receivedResumeStart = true;
                        interactiveBattleId = start.battleId;
                    }
                    Network::PendingInteractiveBattleTurn turn;
                    if ( client.takePendingInteractiveBattleTurn( turn ) ) {
                        requestedTurnNumber = turn.turnNumber;
                        requestedUnitUid = turn.unitUid;
                        Battle::CommandBatch batch;
                        batch.turnNumber = turn.turnNumber;
                        batch.unitUid = turn.unitUid;
                        batch.commands.emplace_back( Battle::Command::RETREAT );
                        sentResponse = client.submitBattleTurnResponse( turn.battleId, batch ) && turn.battleId == interactiveBattleId;
                    }
                }
                if ( sentResponse ) {
                    phase = 4;
                }
                else {
                    ++phase;
                }
            }
            return true;
        } );

        std::vector<TurnResolutionResult> results;
        const bool resolved = host.resolveTurn( results, false, false );
        std::vector<Battle::TraceEvent> spectatorBattleEvents;
        for ( int i = 0; i < 16; ++i ) {
            client.process();
            spectator.process();
            const std::vector<Battle::TraceEvent> received = spectator.takeBattleEvents();
            spectatorBattleEvents.insert( spectatorBattleEvents.end(), received.begin(), received.end() );
            if ( !spectatorBattleEvents.empty() && spectatorBattleEvents.back().type == Battle::TraceEventType::Result ) {
                break;
            }
        }
        bool retreatRecorded = false;
        for ( const TurnResolutionResult & result : results ) {
            for ( const ResolvedBattle & battle : result.battles ) {
                if ( ( battle.result.attacker & Battle::RESULT_RETREAT ) != 0 ) {
                    retreatRecorded = true;
                }
            }
        }
        const bool spectatorResumedBattle = sawSpectatorReconnecting && !spectatorBattleEvents.empty()
                                            && spectatorBattleEvents.front().type == Battle::TraceEventType::Setup
                                            && spectatorBattleEvents.back().type == Battle::TraceEventType::Result && spectatorBattleEvents.front().battleSeed != 0;
        const bool ok = resolved && results.size() == 2 && sawReconnecting && receivedResumeStart && sentResponse && interactiveBattleId != 0 && requestedTurnNumber >= 1
                        && requestedUnitUid != 0 && retreatRecorded && client.isJoined() && client.localColor() == remoteColor && spectator.isJoined()
                        && spectator.isSpectator() && spectator.isGameStarted() && spectator.isWorldSynced() && spectatorResumedBattle;

        client.shutdown();
        spectator.shutdown();
        host.shutdown();
        return ok;
    }

    std::string getTestEnvironmentVariable( const char * name )
    {
        const char * value = std::getenv( name );
        return value != nullptr ? std::string( value ) : std::string();
    }

    bool testNetworkPortMappingProtocol( const std::string & mapPath )
    {
        (void)mapPath;

        const std::string description = "<root><URLBase>http://192.168.1.1:5000/</URLBase><device><deviceList><device>"
                                        "<serviceList><service><serviceType>urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1</serviceType>"
                                        "<controlURL>/ctl/CmnIfCfg</controlURL></service></serviceList>"
                                        "<device><serviceList><service><serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>"
                                        "<controlURL>/ctl/IPConn</controlURL></service></serviceList></device>"
                                        "</device></deviceList></device></root>";
        std::string controlUrl;
        std::string serviceType;
        if ( !Network::PortMapping::parseUpnpIgdDescription( description, "http://192.168.1.1:5000/rootDesc.xml", controlUrl, serviceType )
             || controlUrl != "http://192.168.1.1:5000/ctl/IPConn" || serviceType != "urn:schemas-upnp-org:service:WANIPConnection:1" ) {
            return false;
        }
        if ( Network::PortMapping::resolveUpnpUrl( "http://192.168.1.1:5000/rootDesc.xml", "ctl/IPConn" ) != "http://192.168.1.1:5000/ctl/IPConn" ) {
            return false;
        }

        const std::string pppDescription = "<root><device><serviceList><service><serviceType>urn:schemas-upnp-org:service:WANPPPConnection:1</serviceType>"
                                           "<controlURL>http://192.168.1.1:5000/ppp</controlURL></service></serviceList></device></root>";
        if ( !Network::PortMapping::parseUpnpIgdDescription( pppDescription, "http://192.168.1.1:5000/rootDesc.xml", controlUrl, serviceType )
             || controlUrl != "http://192.168.1.1:5000/ppp" || serviceType != "urn:schemas-upnp-org:service:WANPPPConnection:1" ) {
            return false;
        }

        const std::vector<uint8_t> externalRequest = Network::PortMapping::buildNatPmpExternalAddressRequest();
        if ( externalRequest != std::vector<uint8_t>{ 0, 0 } ) {
            return false;
        }
        const std::vector<uint8_t> mapRequest = Network::PortMapping::buildNatPmpPortMapRequest( true, 24567, 24567, 3600 );
        if ( mapRequest != std::vector<uint8_t>{ 0, 1, 0, 0, 0x5F, 0xF7, 0x5F, 0xF7, 0, 0, 0x0E, 0x10 } ) {
            return false;
        }
        const std::vector<uint8_t> deleteRequest = Network::PortMapping::buildNatPmpDeleteRequest( true, 24567 );
        if ( deleteRequest != std::vector<uint8_t>{ 0, 1, 0, 0, 0x5F, 0xF7, 0, 0, 0, 0, 0, 0 } ) {
            return false;
        }

        std::string externalAddress;
        if ( !Network::PortMapping::parseNatPmpExternalAddressResponse( { 0, 128, 0, 0, 0, 0, 0, 1, 203, 0, 113, 5 }, externalAddress )
             || externalAddress != "203.0.113.5"
             || Network::PortMapping::parseNatPmpExternalAddressResponse( { 0, 128, 0, 1, 0, 0, 0, 1, 203, 0, 113, 5 }, externalAddress )
             || Network::PortMapping::parseNatPmpExternalAddressResponse( { 0, 128, 0, 0 }, externalAddress ) ) {
            return false;
        }

        Network::PortMapping::NatPmpMapResponse mapResponse;
        if ( !Network::PortMapping::parseNatPmpPortMapResponse( { 0, 129, 0, 0, 0, 0, 0, 2, 0x5F, 0xF7, 0x5F, 0xF8, 0, 0, 0x0E, 0x10 }, mapResponse )
             || mapResponse.resultCode != 0 || mapResponse.internalPort != 24567 || mapResponse.externalPort != 24568 || mapResponse.lifetimeSeconds != 3600 ) {
            return false;
        }
        if ( !Network::PortMapping::parseNatPmpPortMapResponse( { 0, 129, 0, 2, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0 }, mapResponse ) || mapResponse.resultCode != 2
             || mapResponse.externalPort != 0 ) {
            return false;
        }
        if ( Network::PortMapping::parseNatPmpPortMapResponse( { 0, 129, 0, 0 }, mapResponse ) ) {
            return false;
        }
        return true;
    }

    bool testNetworkPortMappingLocalRouter( const std::string & mapPath )
    {
        (void)mapPath;

        const std::string upnpUrl = getTestEnvironmentVariable( "FHEROES2_TEST_UPNP_URL" );
        const std::string natPmpPortText = getTestEnvironmentVariable( "FHEROES2_TEST_NATPMP_PORT" );
        if ( upnpUrl.empty() && natPmpPortText.empty() ) {
            return true;
        }

        if ( !upnpUrl.empty() ) {
            Network::PortMappingOptions options;
            options.upnpDescriptionUrl = upnpUrl;
            options.natPmpGateway = "127.0.0.1";
            options.natPmpPort = 1;
            Network::PortMapper mapper;
            if ( !mapper.mapUdpPort( 24567, options ) ) {
                return false;
            }
            const Network::PortMappingResult & result = mapper.result();
            if ( !result.mapped || result.method != Network::PortMappingMethod::UPnP || result.internalPort != 24567 || result.externalPort != 24567
                 || result.externalAddress != "198.51.100.9" ) {
                return false;
            }
            mapper.unmap();
        }

        if ( !natPmpPortText.empty() ) {
            char * end = nullptr;
            const long natPmpPortValue = std::strtol( natPmpPortText.c_str(), &end, 10 );
            if ( end == nullptr || *end != '\0' || natPmpPortValue <= 0 || natPmpPortValue > 65535 ) {
                return false;
            }
            Network::PortMappingOptions options;
            options.upnpDescriptionUrl = "http://127.0.0.1:1/rootDesc.xml";
            options.natPmpGateway = "127.0.0.1";
            options.natPmpPort = static_cast<uint16_t>( natPmpPortValue );
            Network::PortMapper mapper;
            if ( !mapper.mapUdpPort( 24568, options ) ) {
                return false;
            }
            const Network::PortMappingResult & result = mapper.result();
            if ( !result.mapped || result.method != Network::PortMappingMethod::NATPMP || result.internalPort != 24568 || result.externalPort != 24568
                 || result.externalAddress != "203.0.113.7" || result.gateway != "127.0.0.1" ) {
                return false;
            }
            mapper.unmap();
        }

        return true;
    }

    bool testNetworkConnectionFieldsPersistence( const std::string & mapPath )
    {
        (void)mapPath;
        Settings & conf = Settings::Get();
        const std::string previousName = conf.getNetworkPlayerName();
        const std::string previousAddress = conf.getNetworkHostAddress();
        const uint16_t previousPort = conf.getNetworkPort();
        const std::string previousRelay = conf.getNetworkRelayServer();
        const std::string previousRoom = conf.getNetworkRoom();
        const std::string previousStun = conf.getNetworkStunServers();
        const std::string previousTurn = conf.getNetworkTurnServer();
        const std::string previousTurnUser = conf.getNetworkTurnUser();
        const std::string previousTurnPassword = conf.getNetworkTurnPassword();
        const uint64_t previousReconnectToken = conf.getNetworkReconnectToken();
        const std::string previousReconnectAddress = conf.getNetworkReconnectAddress();
        const uint16_t previousReconnectPort = conf.getNetworkReconnectPort();
        const std::string previousReconnectRoom = conf.getNetworkReconnectRoom();
        const std::string previousReconnectPlayer = conf.getNetworkReconnectPlayerName();
        const std::string previousReconnectStun = conf.getNetworkReconnectStunServers();
        const std::string previousReconnectTurn = conf.getNetworkReconnectTurnServer();
        const std::string previousReconnectTurnUser = conf.getNetworkReconnectTurnUser();
        const std::string previousReconnectTurnPassword = conf.getNetworkReconnectTurnPassword();
        const bool previousReconnectSpectator = conf.isNetworkReconnectSpectator();

        conf.setNetworkPlayerName( "AliceNet" );
        conf.setNetworkHostAddress( "192.168.10.25" );
        conf.setNetworkPort( 24655 );
        conf.setNetworkRelayServer( "relay.example.com:24568" );
        conf.setNetworkRoom( "island42" );
        conf.setNetworkStunServers( "stun.example.com:3478" );
        conf.setNetworkTurnServer( "turn.example.com:3478" );
        conf.setNetworkTurnUser( "alice" );
        conf.setNetworkTurnPassword( "secret" );
        conf.setNetworkReconnectToken( 0x123456789ABCDEF0ULL );
        conf.setNetworkReconnectAddress( "relay.example.com" );
        conf.setNetworkReconnectPort( 24568 );
        conf.setNetworkReconnectRoom( "island42" );
        conf.setNetworkReconnectPlayerName( "AliceNet" );
        conf.setNetworkReconnectStunServers( "stun.example.com:3478" );
        conf.setNetworkReconnectTurnServer( "turn.example.com:3478" );
        conf.setNetworkReconnectTurnUser( "rejoin-user" );
        conf.setNetworkReconnectTurnPassword( "rejoin-secret" );
        conf.setNetworkReconnectSpectator( true );

        const std::string options = conf.getOptionsString();
        const bool present
            = options.find( "network player name = AliceNet" ) != std::string::npos && options.find( "network host address = 192.168.10.25" ) != std::string::npos
              && options.find( "network port = 24655" ) != std::string::npos && options.find( "network relay server = relay.example.com:24568" ) != std::string::npos
              && options.find( "network room = island42" ) != std::string::npos && options.find( "network stun servers = stun.example.com:3478" ) != std::string::npos
              && options.find( "network turn server = turn.example.com:3478" ) != std::string::npos
              && options.find( "network turn username = alice" ) != std::string::npos && options.find( "network turn password = secret" ) != std::string::npos
              && conf.getNetworkPlayerName() == "AliceNet" && conf.getNetworkHostAddress() == "192.168.10.25" && conf.getNetworkPort() == 24655
              && conf.getNetworkRelayServer() == "relay.example.com:24568" && conf.getNetworkRoom() == "island42"
              && conf.getNetworkStunServers() == "stun.example.com:3478" && conf.getNetworkTurnServer() == "turn.example.com:3478" && conf.getNetworkTurnUser() == "alice"
              && conf.getNetworkTurnPassword() == "secret" && options.find( "network reconnect token = 1311768467463790320" ) != std::string::npos
              && options.find( "network reconnect address = relay.example.com" ) != std::string::npos
              && options.find( "network reconnect port = 24568" ) != std::string::npos && options.find( "network reconnect room = island42" ) != std::string::npos
              && options.find( "network reconnect player name = AliceNet" ) != std::string::npos && conf.getNetworkReconnectToken() == 0x123456789ABCDEF0ULL
              && conf.getNetworkReconnectAddress() == "relay.example.com" && conf.getNetworkReconnectPort() == 24568 && conf.getNetworkReconnectRoom() == "island42"
              && conf.getNetworkReconnectPlayerName() == "AliceNet" && options.find( "network reconnect stun servers = stun.example.com:3478" ) != std::string::npos
              && options.find( "network reconnect turn server = turn.example.com:3478" ) != std::string::npos
              && options.find( "network reconnect turn username = rejoin-user" ) != std::string::npos
              && options.find( "network reconnect turn password = rejoin-secret" ) != std::string::npos
              && options.find( "network reconnect spectator = on" ) != std::string::npos && conf.getNetworkReconnectStunServers() == "stun.example.com:3478"
              && conf.getNetworkReconnectTurnServer() == "turn.example.com:3478" && conf.getNetworkReconnectTurnUser() == "rejoin-user"
              && conf.getNetworkReconnectTurnPassword() == "rejoin-secret" && conf.isNetworkReconnectSpectator();

        Game::setNetworkLaunchOptions( Game::NetworkLaunchOptions{} );
        const bool storedSessionAvailable = Game::hasStoredNetworkReconnectSession();
        const bool rejoinConfigured = Game::configureNetworkRejoinFromSession();
        const bool launchQueued = Game::hasNetworkLaunchOptions();
        Game::setNetworkLaunchOptions( Game::NetworkLaunchOptions{} );
        Game::clearStoredNetworkReconnectSession();
        const bool clearedSession = !Game::hasStoredNetworkReconnectSession() && conf.getNetworkReconnectToken() == 0 && conf.getNetworkReconnectAddress().empty()
                                    && conf.getNetworkReconnectPort() == 0 && !conf.isNetworkReconnectSpectator();
        const bool sessionHelpersOk = storedSessionAvailable && rejoinConfigured && launchQueued && clearedSession;

        conf.setNetworkPlayerName( previousName );
        conf.setNetworkHostAddress( previousAddress );
        conf.setNetworkPort( previousPort );
        conf.setNetworkRelayServer( previousRelay );
        conf.setNetworkRoom( previousRoom );
        conf.setNetworkStunServers( previousStun );
        conf.setNetworkTurnServer( previousTurn );
        conf.setNetworkTurnUser( previousTurnUser );
        conf.setNetworkTurnPassword( previousTurnPassword );
        conf.setNetworkReconnectToken( previousReconnectToken );
        conf.setNetworkReconnectAddress( previousReconnectAddress );
        conf.setNetworkReconnectPort( previousReconnectPort );
        conf.setNetworkReconnectRoom( previousReconnectRoom );
        conf.setNetworkReconnectPlayerName( previousReconnectPlayer );
        conf.setNetworkReconnectStunServers( previousReconnectStun );
        conf.setNetworkReconnectTurnServer( previousReconnectTurn );
        conf.setNetworkReconnectTurnUser( previousReconnectTurnUser );
        conf.setNetworkReconnectTurnPassword( previousReconnectTurnPassword );
        conf.setNetworkReconnectSpectator( previousReconnectSpectator );
        return present && sessionHelpersOk;
    }

    bool testNetworkLoopbackTransport( const std::string & mapPath )
    {
        (void)mapPath;

        Network::LoopbackNetwork network;
        auto host = network.createTransport();
        auto client = network.createTransport();
        auto otherClient = network.createTransport();
        auto duplicate = network.createTransport();
        if ( !host || !client || !otherClient || !duplicate ) {
            return false;
        }

        const Network::Endpoint endpoint{ "127.0.0.1", 12345 };
        if ( !host->listen( endpoint ) || host->listen( endpoint ) || duplicate->listen( endpoint ) ) {
            return false;
        }

        const Network::Endpoint missing{ "127.0.0.1", 12347 };
        if ( client->connect( missing ) || !client->connect( endpoint ) || !otherClient->connect( endpoint ) ) {
            return false;
        }

        host->poll();
        client->poll();
        otherClient->poll();

        const std::vector<Network::Event> hostConnected = host->takeEvents();
        if ( hostConnected.size() != 2 || hostConnected[0].type != Network::Event::Type::Connected || hostConnected[0].peer != 1
             || hostConnected[1].type != Network::Event::Type::Connected || hostConnected[1].peer != 2 ) {
            return false;
        }

        const std::vector<Network::Event> clientConnected = client->takeEvents();
        const std::vector<Network::Event> otherConnected = otherClient->takeEvents();
        if ( clientConnected.size() != 1 || clientConnected[0].type != Network::Event::Type::Connected || clientConnected[0].peer != 1
             || otherConnected.size() != 1 || otherConnected[0].type != Network::Event::Type::Connected || otherConnected[0].peer != 1 ) {
            return false;
        }

        if ( host->peers() != std::vector<Network::PeerId>{ 1, 2 } || client->peers() != std::vector<Network::PeerId>{ 1 }
             || otherClient->peers() != std::vector<Network::PeerId>{ 1 } ) {
            return false;
        }

        const Network::ConnectionDiagnostics hostDiagnostics = host->connectionDiagnostics( 1 );
        const Network::ConnectionDiagnostics clientDiagnostics = client->connectionDiagnostics( 1 );
        if ( hostDiagnostics.path != Network::ConnectionPath::Direct || hostDiagnostics.remoteAddress != "Loopback"
             || clientDiagnostics.path != Network::ConnectionPath::Direct || clientDiagnostics.remoteAddress != "Loopback"
             || host->connectionDiagnostics( 999 ).path != Network::ConnectionPath::Unknown ) {
            return false;
        }

        if ( !host->send( 1, Network::Channel::Orders, Network::SendMode::ReliableOrdered, { 1, 2, 3 } )
             || !host->broadcast( Network::Channel::Control, Network::SendMode::Unreliable, { 9 }, 1 )
             || host->send( 999, Network::Channel::Orders, Network::SendMode::ReliableOrdered, { 0 } )
             || !client->send( 1, Network::Channel::Battle, Network::SendMode::ReliableUnordered, { 7, 8 } ) ) {
            return false;
        }

        host->poll();
        client->poll();
        otherClient->poll();

        const std::vector<Network::Event> hostMessages = host->takeEvents();
        if ( hostMessages.size() != 1 || hostMessages[0].type != Network::Event::Type::MessageReceived || hostMessages[0].peer != 1
             || hostMessages[0].message.sender != 1 || hostMessages[0].message.channel != Network::Channel::Battle
             || hostMessages[0].message.mode != Network::SendMode::ReliableUnordered
             || hostMessages[0].message.payload != std::vector<uint8_t>{ 7, 8 } ) {
            return false;
        }

        const std::vector<Network::Event> clientMessages = client->takeEvents();
        if ( clientMessages.size() != 1 || clientMessages[0].type != Network::Event::Type::MessageReceived || clientMessages[0].peer != 1
             || clientMessages[0].message.channel != Network::Channel::Orders || clientMessages[0].message.mode != Network::SendMode::ReliableOrdered
             || clientMessages[0].message.payload != std::vector<uint8_t>{ 1, 2, 3 } ) {
            return false;
        }

        const std::vector<Network::Event> otherMessages = otherClient->takeEvents();
        if ( otherMessages.size() != 1 || otherMessages[0].type != Network::Event::Type::MessageReceived || otherMessages[0].peer != 1
             || otherMessages[0].message.channel != Network::Channel::Control || otherMessages[0].message.mode != Network::SendMode::Unreliable
             || otherMessages[0].message.payload != std::vector<uint8_t>{ 9 } ) {
            return false;
        }

        if ( !host->broadcast( Network::Channel::Spectator, Network::SendMode::ReliableOrdered, { 42 } ) ) {
            return false;
        }

        if ( client->takeEvents().size() != 1 || otherClient->takeEvents().size() != 1 ) {
            return false;
        }

        host->disconnect( 1 );
        client->poll();
        const std::vector<Network::Event> clientDisconnected = client->takeEvents();
        if ( clientDisconnected.size() != 1 || clientDisconnected[0].type != Network::Event::Type::Disconnected || clientDisconnected[0].peer != 1
             || !client->peers().empty() || host->peers() != std::vector<Network::PeerId>{ 2 }
             || host->send( 1, Network::Channel::Orders, Network::SendMode::ReliableOrdered, { 0 } ) ) {
            return false;
        }

        otherClient->shutdown();
        host->poll();
        const std::vector<Network::Event> hostDisconnected = host->takeEvents();
        if ( hostDisconnected.size() != 1 || hostDisconnected[0].type != Network::Event::Type::Disconnected || hostDisconnected[0].peer != 2
             || !host->peers().empty() ) {
            return false;
        }

        host->shutdown();
        duplicate->shutdown();
        return true;
    }

    bool networkPayloadIsReject( const std::vector<uint8_t> & payload, const std::string & expectedReason )
    {
        Network::ProtocolMessage message;
        if ( !Network::deserializeProtocolMessage( payload, message ) || message.type != Network::MessageType::Reject ) {
            return false;
        }

        Network::RejectMessage reject;
        return Network::deserializeReject( message.payload, reject ) && reject.reason == expectedReason;
    }

    bool testNetworkProtocolSession( const std::string & mapPath )
    {
        (void)mapPath;

        // Protocol envelope round-trip and malformed input guards.
        Network::ProtocolMessage message;
        message.type = Network::MessageType::TurnOrders;
        message.sequence = 7;
        message.payload = { 1, 2, 3 };

        const std::vector<uint8_t> encoded = Network::serializeProtocolMessage( message );
        Network::ProtocolMessage decoded;
        if ( encoded.empty() || !Network::deserializeProtocolMessage( encoded, decoded ) || decoded.type != message.type
             || decoded.sequence != message.sequence || decoded.payload != message.payload ) {
return false;
        }

        if ( Network::deserializeProtocolMessage( {}, decoded ) ) {
return false;
        }

        std::vector<uint8_t> invalid = encoded;
        invalid[0] = static_cast<uint8_t>( invalid[0] + 1 );
        if ( Network::deserializeProtocolMessage( invalid, decoded ) ) {
return false;
        }

        invalid = encoded;
        invalid[5] = static_cast<uint8_t>( invalid[5] + 1 );
        if ( Network::deserializeProtocolMessage( invalid, decoded ) ) {
return false;
        }

        invalid = encoded;
        invalid[6] = 0xFF;
        if ( Network::deserializeProtocolMessage( invalid, decoded ) ) {
return false;
        }

        invalid = encoded;
        invalid.pop_back();
        if ( Network::deserializeProtocolMessage( invalid, decoded ) ) {
return false;
        }

        invalid = encoded;
        invalid.push_back( 0 );
        if ( Network::deserializeProtocolMessage( invalid, decoded ) ) {
return false;
        }

        invalid = encoded;
        invalid[7] = 0x02;
        if ( Network::deserializeProtocolMessage( invalid, decoded ) ) {
            return false;
        }

        invalid = encoded;
        invalid[12] = 0x7F;
        invalid[13] = 0xFF;
        invalid[14] = 0xFF;
        invalid[15] = 0xFF;
        if ( Network::deserializeProtocolMessage( invalid, decoded ) ) {
            return false;
        }

        invalid = encoded;
        invalid[16] = 0x01;
        if ( Network::deserializeProtocolMessage( invalid, decoded ) ) {
            return false;
        }

        Network::HelloMessage hello;
        hello.mapId = "map-A";
        hello.playerName = "Alice";
        hello.spectator = true;
        hello.autoResolveBattles = false;
        hello.reconnectToken = 0x123456789ABCDEF0ULL;
        Network::HelloMessage helloOut;
        if ( !Network::deserializeHello( Network::serializeHello( hello ), helloOut ) || helloOut.mapId != hello.mapId || helloOut.playerName != hello.playerName
             || helloOut.spectator != hello.spectator || helloOut.autoResolveBattles != hello.autoResolveBattles || helloOut.reconnectToken != hello.reconnectToken ) {
            return false;
        }
        std::vector<uint8_t> truncatedHello = Network::serializeHello( hello );
        truncatedHello.pop_back();
        if ( Network::deserializeHello( truncatedHello, helloOut ) ) {
            return false;
        }

        Network::WelcomeMessage welcome;
        welcome.mapId = "map-A";
        welcome.playerSlot = 3;
        welcome.spectator = true;
        welcome.reconnectToken = 0x0FEDCBA987654321ULL;
        Network::WelcomeMessage welcomeOut;
        if ( !Network::deserializeWelcome( Network::serializeWelcome( welcome ), welcomeOut ) || welcomeOut.mapId != welcome.mapId
             || welcomeOut.playerSlot != welcome.playerSlot || welcomeOut.spectator != welcome.spectator || welcomeOut.reconnectToken != welcome.reconnectToken ) {
            return false;
        }
        std::vector<uint8_t> truncatedWelcome = Network::serializeWelcome( welcome );
        truncatedWelcome.pop_back();
        if ( Network::deserializeWelcome( truncatedWelcome, welcomeOut ) ) {
            return false;
        }

        Network::RejectMessage reject;
        reject.reason = "map mismatch";
        Network::RejectMessage rejectOut;
        if ( !Network::deserializeReject( Network::serializeReject( reject ), rejectOut ) || rejectOut.reason != reject.reason ) {
return false;
        }

        Network::LobbyStateMessage lobbyState;
        lobbyState.hostName = "HostPlayer";
        lobbyState.mapId = "map-A";
        Network::LobbySlotInfo hostSlot;
        hostSlot.color = static_cast<uint8_t>( PlayerColor::BLUE );
        hostSlot.human = true;
        hostSlot.humanAllowed = true;
        hostSlot.aiAllowed = false;
        hostSlot.occupied = true;
        hostSlot.ready = true;
        hostSlot.playerSlot = 0;
        hostSlot.team = 1;
        hostSlot.playerName = "HostPlayer";
        lobbyState.slots.push_back( hostSlot );

        Network::LobbySlotInfo openSlot;
        openSlot.color = static_cast<uint8_t>( PlayerColor::GREEN );
        openSlot.human = true;
        openSlot.humanAllowed = true;
        openSlot.aiAllowed = true;
        openSlot.occupied = false;
        openSlot.ready = false;
        openSlot.playerSlot = -1;
        openSlot.team = 2;
        lobbyState.slots.push_back( openSlot );

        const std::vector<uint8_t> lobbyStateEncoded = Network::serializeLobbyState( lobbyState );
        Network::LobbyStateMessage lobbyStateDecoded;
        if ( lobbyStateEncoded.empty() || !Network::deserializeLobbyState( lobbyStateEncoded, lobbyStateDecoded )
             || lobbyStateDecoded.hostName != lobbyState.hostName || lobbyStateDecoded.mapId != lobbyState.mapId
             || lobbyStateDecoded.slots.size() != 2 ) {
return false;
        }
        const Network::LobbySlotInfo & hostSlotDecoded = lobbyStateDecoded.slots[0];
        const Network::LobbySlotInfo & openSlotDecoded = lobbyStateDecoded.slots[1];
        if ( hostSlotDecoded.color != hostSlot.color || !hostSlotDecoded.human || !hostSlotDecoded.humanAllowed || hostSlotDecoded.aiAllowed
             || !hostSlotDecoded.occupied || hostSlotDecoded.playerSlot != 0 || hostSlotDecoded.team != 1 || hostSlotDecoded.playerName != "HostPlayer" ) {
return false;
        }
        if ( openSlotDecoded.color != openSlot.color || !openSlotDecoded.human || !openSlotDecoded.humanAllowed || !openSlotDecoded.aiAllowed
             || openSlotDecoded.occupied || openSlotDecoded.playerSlot != -1 || openSlotDecoded.team != 2 || !openSlotDecoded.playerName.empty() ) {
return false;
        }

        std::vector<uint8_t> invalidLobby = lobbyStateEncoded;
        invalidLobby[23] = 0;
        if ( Network::deserializeLobbyState( invalidLobby, lobbyStateDecoded )
             || Network::deserializeLobbyState( std::vector<uint8_t>( lobbyStateEncoded.begin(), lobbyStateEncoded.end() - 1 ), lobbyStateDecoded ) ) {
return false;
        }
        Network::LobbyStateMessage invalidLobbyMessage = lobbyState;
        invalidLobbyMessage.slots[0].color = 0;
        if ( !Network::serializeLobbyState( invalidLobbyMessage ).empty() ) {
return false;
        }
        invalidLobbyMessage = lobbyState;
        invalidLobbyMessage.slots[0].team = 0;
        if ( !Network::serializeLobbyState( invalidLobbyMessage ).empty() ) {
return false;
        }

        Network::TurnStatusMessage turnStatus;
        turnStatus.state = Network::TurnStatusState::Battle;
        turnStatus.colors = { static_cast<uint8_t>( PlayerColor::BLUE ), static_cast<uint8_t>( PlayerColor::GREEN ) };
        const std::vector<uint8_t> turnStatusEncoded = Network::serializeTurnStatus( turnStatus );
        Network::TurnStatusMessage turnStatusDecoded;
        if ( turnStatusEncoded.empty() || !Network::deserializeTurnStatus( turnStatusEncoded, turnStatusDecoded )
             || turnStatusDecoded.state != turnStatus.state || turnStatusDecoded.colors != turnStatus.colors ) {
return false;
        }
        Network::TurnStatusMessage invalidTurnStatus = turnStatus;
        invalidTurnStatus.state = static_cast<Network::TurnStatusState>( 100 );
        if ( !Network::serializeTurnStatus( invalidTurnStatus ).empty() ) {
return false;
        }
        invalidTurnStatus = turnStatus;
        invalidTurnStatus.colors = { static_cast<uint8_t>( PlayerColor::BLUE ), static_cast<uint8_t>( PlayerColor::BLUE ) };
        if ( !Network::serializeTurnStatus( invalidTurnStatus ).empty()
             || Network::deserializeTurnStatus( std::vector<uint8_t>( turnStatusEncoded.begin(), turnStatusEncoded.end() - 1 ), turnStatusDecoded )
             || Network::deserializeTurnStatus( { 1, 99, 0 }, turnStatusDecoded ) ) {
return false;
        }

        // Session handshake, authority checks and messaging over loopback.
        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        auto badTransport = network.createTransport();
        auto rawTransport = network.createTransport();
        if ( !hostTransport || !clientTransport || !badTransport || !rawTransport ) {
return false;
        }

        Network::HostSession host( *hostTransport, "map-A" );
        Network::ClientSession client( *clientTransport, "map-A", "Alice" );
        Network::ClientSession badClient( *badTransport, "map-B", "Bob" );

        const Network::Endpoint endpoint{ "127.0.0.1", 23456 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) || client.connect( endpoint ) ) {
return false;
        }
        if ( !badClient.connect( endpoint ) ) {
return false;
        }

        host.process();
        client.process();
        badClient.process();
        host.process();
        client.process();
        badClient.process();

        if ( !host.isJoined( 1 ) || host.isJoined( 2 ) || host.joinedPeers() != std::vector<Network::PeerId>{ 1 } || !client.isJoined() || client.isRejected()
             || client.hostPeer() != 1 || client.playerSlot() != 0 || !badClient.isRejected() || badClient.isJoined() ) {
return false;
        }

        const std::vector<Network::SessionEvent> hostHandshakeEvents = host.takeEvents();
        bool sawHostJoined = false;
        bool sawHostRejected = false;
        for ( const Network::SessionEvent & event : hostHandshakeEvents ) {
            if ( event.type == Network::SessionEventType::Joined && event.peer == 1 && event.text == "Alice" && event.playerSlot == 0 ) {
                sawHostJoined = true;
            }
            if ( event.type == Network::SessionEventType::Rejected && event.peer == 2 && event.text == "map mismatch" ) {
                sawHostRejected = true;
            }
        }
        if ( !sawHostJoined || !sawHostRejected ) {
return false;
        }

        const std::vector<Network::SessionEvent> clientHandshakeEvents = client.takeEvents();
        if ( clientHandshakeEvents.size() != 2 || clientHandshakeEvents[0].type != Network::SessionEventType::Connected
             || clientHandshakeEvents[1].type != Network::SessionEventType::Joined || clientHandshakeEvents[1].playerSlot != 0 ) {
return false;
        }

        const std::vector<Network::SessionEvent> badEvents = badClient.takeEvents();
        bool sawBadRejected = false;
        for ( const Network::SessionEvent & event : badEvents ) {
            if ( event.type == Network::SessionEventType::Rejected && event.text == "map mismatch" ) {
                sawBadRejected = true;
            }
        }
        if ( !sawBadRejected ) {
return false;
        }

        if ( client.send( Network::MessageType::TurnOrders, { 9, 8 }, Network::Channel::Orders ) == false ) {
return false;
        }

        host.process();
        const std::vector<Network::SessionEvent> hostMessages = host.takeEvents();
        if ( hostMessages.size() != 1 || hostMessages[0].type != Network::SessionEventType::MessageReceived || hostMessages[0].peer != 1
             || hostMessages[0].message.type != Network::MessageType::TurnOrders || hostMessages[0].message.sequence != 2
             || hostMessages[0].message.payload != std::vector<uint8_t>{ 9, 8 } ) {
return false;
        }

        if ( !host.send( 1, Network::MessageType::ResolutionResult, { 7, 6 }, Network::Channel::Orders ) ) {
return false;
        }

        client.process();
        const std::vector<Network::SessionEvent> clientMessages = client.takeEvents();
        if ( clientMessages.size() != 1 || clientMessages[0].type != Network::SessionEventType::MessageReceived || clientMessages[0].peer != 1
             || clientMessages[0].message.type != Network::MessageType::ResolutionResult || clientMessages[0].message.sequence != 3
             || clientMessages[0].message.payload != std::vector<uint8_t>{ 7, 6 } ) {
return false;
        }

        if ( client.send( Network::MessageType::Ping, {} ) == false ) {
return false;
        }
        host.process();
        host.takeEvents();

        if ( !host.broadcast( Network::MessageType::SpectatorSubscribe, { 5 }, Network::Channel::Spectator ) ) {
return false;
        }
        client.process();
        const std::vector<Network::SessionEvent> clientBroadcast = client.takeEvents();
        if ( clientBroadcast.size() != 1 || clientBroadcast[0].type != Network::SessionEventType::MessageReceived
             || clientBroadcast[0].message.type != Network::MessageType::SpectatorSubscribe || clientBroadcast[0].message.payload != std::vector<uint8_t>{ 5 } ) {
return false;
        }

        if ( !rawTransport->connect( endpoint ) ) {
return false;
        }
        host.process();
        host.takeEvents();

        if ( !rawTransport->send( 1, Network::Channel::Control, Network::SendMode::ReliableOrdered, { 1, 2, 3 } ) ) {
return false;
        }
        host.process();
        const std::vector<Network::SessionEvent> hostMalformed = host.takeEvents();
        if ( hostMalformed.size() != 1 || hostMalformed[0].type != Network::SessionEventType::Rejected || hostMalformed[0].peer != 3
             || hostMalformed[0].text != "malformed message" ) {
return false;
        }

        const std::vector<Network::Event> rawEvents = rawTransport->takeEvents();
        bool sawRejectFrame = false;
        for ( const Network::Event & event : rawEvents ) {
            if ( event.type == Network::Event::Type::MessageReceived ) {
                Network::ProtocolMessage rawMessage;
                if ( networkPayloadIsReject( event.message.payload, "malformed message" ) ) {
                    sawRejectFrame = true;
                }
            }
        }
        if ( !sawRejectFrame ) {
return false;
        }

        client.shutdown();
        host.process();
        const std::vector<Network::SessionEvent> hostDisconnected = host.takeEvents();
        if ( hostDisconnected.size() != 1 || hostDisconnected[0].type != Network::SessionEventType::Disconnected || hostDisconnected[0].peer != 1
             || !host.joinedPeers().empty() || host.send( 1, Network::MessageType::Ping, {} ) ) {
return false;
        }

        host.shutdown();
        return true;
    }

    bool testNetworkStreamCompression( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        const std::vector<uint8_t> worldState = Game::SerializeWorldState();
        if ( worldState.size() < 4096 ) {
            return false;
        }

        Network::ProtocolMessage message;
        message.type = Network::MessageType::WorldState;
        message.sequence = 17;
        message.payload = worldState;
        const std::vector<uint8_t> encoded = Network::serializeProtocolMessage( message );
        if ( encoded.empty() || encoded.size() >= worldState.size() || ( encoded[7] & 0x01 ) == 0 ) {
            return false;
        }

        Network::ProtocolMessage decoded;
        if ( !Network::deserializeProtocolMessage( encoded, decoded ) || decoded.type != message.type || decoded.sequence != message.sequence
             || decoded.payload != worldState ) {
            return false;
        }

        std::vector<uint8_t> malformed = encoded;
        malformed[20] ^= 0xFF;
        if ( Network::deserializeProtocolMessage( malformed, decoded ) ) {
            return false;
        }

        malformed = encoded;
        malformed.pop_back();
        if ( Network::deserializeProtocolMessage( malformed, decoded ) ) {
            return false;
        }

        malformed = encoded;
        malformed[16] = 0x01;
        malformed[17] = 0x00;
        malformed[18] = 0x00;
        malformed[19] = 0x00;
        if ( Network::deserializeProtocolMessage( malformed, decoded ) ) {
            return false;
        }

        // Large payloads that do not benefit from compression still round-trip.
        Network::ProtocolMessage incompressible;
        incompressible.type = Network::MessageType::WorldState;
        incompressible.sequence = 18;
        incompressible.payload.resize( 8192 );
        uint32_t state = 0x12345678U;
        for ( uint8_t & byte : incompressible.payload ) {
            state = state * 1664525U + 1013904223U;
            byte = static_cast<uint8_t>( state >> 24 );
        }
        const std::vector<uint8_t> incompressibleEncoded = Network::serializeProtocolMessage( incompressible );
        if ( incompressibleEncoded.empty() || !Network::deserializeProtocolMessage( incompressibleEncoded, decoded ) || decoded.payload != incompressible.payload ) {
            return false;
        }

        return true;
    }

    bool testNetworkGameMessages( const std::string & mapPath )
    {
        (void)mapPath;

        TurnOrders orders;
        orders.color = PlayerColor::BLUE;
        PlayerOrder moveOrder;
        moveOrder.type = OrderType::MoveHero;
        moveOrder.heroId = 11;
        moveOrder.tileIndex = 77;
        moveOrder.path.push_back( Route::Step( 77, 76, Direction::RIGHT, 150 ) );
        orders.orders.push_back( moveOrder );

        PlayerOrder sleepOrder;
        sleepOrder.type = OrderType::ToggleSleep;
        sleepOrder.heroId = 12;
        sleepOrder.tileIndex = 88;
        orders.orders.push_back( sleepOrder );

        const std::vector<uint8_t> turnOrdersPayload = Network::serializeTurnOrdersPayload( orders );
        TurnOrders decodedOrders;
        if ( turnOrdersPayload.empty() || !Network::deserializeTurnOrdersPayload( turnOrdersPayload, decodedOrders ) || decodedOrders.color != orders.color
             || decodedOrders.orders.size() != 2 || decodedOrders.orders[0].type != OrderType::MoveHero || decodedOrders.orders[0].heroId != 11
             || decodedOrders.orders[0].tileIndex != 77 || decodedOrders.orders[0].path.size() != 1 || decodedOrders.orders[1].type != OrderType::ToggleSleep
             || decodedOrders.orders[1].heroId != 12 ) {
            return false;
        }

        Battle::Trace trace;
        trace.battleSeed = 12345;
        trace.setup.tileIndex = 42;
        trace.setup.attackerCommander = Battle::CommanderKind::None;
        trace.setup.defenderCommander = Battle::CommanderKind::None;
        trace.entries.emplace_back( Battle::Command( Battle::Command::SKIP, 7 ), 1, 7, PlayerColor::BLUE, 111, 222 );

        TurnResolutionResult result;
        result.blockedHeroIds = { 3, 4 };

        DecisionOrder buttonDecision;
        buttonDecision.type = DecisionType::ButtonChoice;
        buttonDecision.value = Dialog::YES;
        buttonDecision.objectIndex = 2;
        buttonDecision.secondaryIndex = 3;
        buttonDecision.count = 4;
        buttonDecision.count2 = 5;
        buttonDecision.accepted = true;
        buttonDecision.payload = { 1, 2, 3 };
        result.decisions.push_back( buttonDecision );

        DecisionOrder meetingDecision;
        meetingDecision.type = DecisionType::MeetingAction;
        meetingDecision.value = static_cast<int32_t>( MeetingAction::SyncArmies );
        meetingDecision.payload = { 9, 8 };
        result.decisions.push_back( meetingDecision );

        ResolvedBattle battle;
        battle.playerColor = PlayerColor::BLUE;
        battle.initiatingOrderType = OrderType::DefaultHeroAction;
        battle.initiatingHeroId = 5;
        battle.trace = trace;
        battle.result.attacker = Battle::RESULT_WINS;
        battle.result.defender = Battle::RESULT_LOSS;
        battle.result.attackerExperience = 100;
        battle.result.defenderExperience = 200;
        battle.result.numOfDeadUnitsForNecromancy = 3;
        result.battles.push_back( battle );

        const std::vector<uint8_t> resolutionPayload = Network::serializeResolutionResultPayload( result );
        TurnResolutionResult decodedResult;
        if ( resolutionPayload.empty() || !Network::deserializeResolutionResultPayload( resolutionPayload, decodedResult )
             || decodedResult.blockedHeroIds != result.blockedHeroIds || decodedResult.decisions.size() != 2 || decodedResult.battles.size() != 1 ) {
            return false;
        }

        const DecisionOrder & decodedButton = decodedResult.decisions[0];
        if ( decodedButton.type != DecisionType::ButtonChoice || decodedButton.value != Dialog::YES || decodedButton.objectIndex != 2
             || decodedButton.secondaryIndex != 3 || decodedButton.count != 4 || decodedButton.count2 != 5 || !decodedButton.accepted
             || decodedButton.payload != buttonDecision.payload ) {
            return false;
        }

        const DecisionOrder & decodedMeeting = decodedResult.decisions[1];
        if ( decodedMeeting.type != DecisionType::MeetingAction || decodedMeeting.value != static_cast<int32_t>( MeetingAction::SyncArmies )
             || decodedMeeting.payload != meetingDecision.payload ) {
            return false;
        }

        const ResolvedBattle & decodedBattle = decodedResult.battles[0];
        if ( decodedBattle.playerColor != PlayerColor::BLUE || decodedBattle.initiatingOrderType != OrderType::DefaultHeroAction
             || decodedBattle.initiatingHeroId != 5 || decodedBattle.result.attacker != battle.result.attacker
             || decodedBattle.result.defender != battle.result.defender || decodedBattle.result.attackerExperience != 100
             || decodedBattle.result.defenderExperience != 200 || decodedBattle.result.numOfDeadUnitsForNecromancy != 3
             || Battle::serializeBattleTrace( decodedBattle.trace ) != Battle::serializeBattleTrace( trace ) ) {
            return false;
        }

        Battle::TraceEvent setupEvent;
        setupEvent.type = Battle::TraceEventType::Setup;
        setupEvent.battleSeed = 12345;
        setupEvent.setup = trace.setup;
        Battle::TraceEvent entryEvent;
        entryEvent.type = Battle::TraceEventType::Entry;
        entryEvent.battleSeed = 12345;
        entryEvent.entry = trace.entries.front();
        Battle::TraceEvent resultEvent;
        resultEvent.type = Battle::TraceEventType::Result;
        resultEvent.battleSeed = 12345;
        resultEvent.result = battle.result;

        for ( const Battle::TraceEvent & expectedEvent : { setupEvent, entryEvent, resultEvent } ) {
            const std::vector<uint8_t> eventPayload = Network::serializeBattleEventPayload( expectedEvent );
            Battle::TraceEvent decodedEvent;
            if ( eventPayload.empty() || !Network::deserializeBattleEventPayload( eventPayload, decodedEvent ) || decodedEvent.type != expectedEvent.type
                 || decodedEvent.battleSeed != expectedEvent.battleSeed ) {
                return false;
            }
        }

        std::vector<uint8_t> malformedResolution = resolutionPayload;
        malformedResolution[0] = static_cast<uint8_t>( malformedResolution[0] + 1 );
        if ( Network::deserializeResolutionResultPayload( malformedResolution, decodedResult ) ) {
            return false;
        }
        malformedResolution = resolutionPayload;
        malformedResolution.pop_back();
        if ( Network::deserializeResolutionResultPayload( malformedResolution, decodedResult ) ) {
            return false;
        }
        malformedResolution = resolutionPayload;
        malformedResolution.push_back( 0 );
        if ( Network::deserializeResolutionResultPayload( malformedResolution, decodedResult ) ) {
            return false;
        }

        // End-to-end game message exchange over the loopback session layer.
        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostSession host( *hostTransport, "map-A" );
        Network::ClientSession client( *clientTransport, "map-A", "Alice" );
        const Network::Endpoint endpoint{ "127.0.0.1", 23457 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }

        host.process();
        client.process();
        host.process();
        client.process();
        if ( !host.isJoined( 1 ) || !client.isJoined() ) {
            return false;
        }
        host.takeEvents();
        client.takeEvents();

        if ( !client.send( Network::MessageType::TurnOrders, turnOrdersPayload, Network::Channel::Orders ) ) {
            return false;
        }
        host.process();
        const std::vector<Network::SessionEvent> hostMessages = host.takeEvents();
        if ( hostMessages.size() != 1 || hostMessages[0].type != Network::SessionEventType::MessageReceived
             || hostMessages[0].message.type != Network::MessageType::TurnOrders
             || !Network::deserializeTurnOrdersPayload( hostMessages[0].message.payload, decodedOrders ) || decodedOrders.orders.size() != 2
             || decodedOrders.orders[1].heroId != 12 ) {
            return false;
        }

        if ( !host.send( 1, Network::MessageType::ResolutionResult, resolutionPayload, Network::Channel::Orders ) ) {
            return false;
        }
        client.process();
        const std::vector<Network::SessionEvent> clientMessages = client.takeEvents();
        if ( clientMessages.size() != 1 || clientMessages[0].type != Network::SessionEventType::MessageReceived
             || clientMessages[0].message.type != Network::MessageType::ResolutionResult
             || !Network::deserializeResolutionResultPayload( clientMessages[0].message.payload, decodedResult )
             || decodedResult.battles.size() != 1 || decodedResult.battles[0].initiatingHeroId != 5 ) {
            return false;
        }

        const std::vector<uint8_t> eventPayload = Network::serializeBattleEventPayload( entryEvent );
        if ( !host.broadcast( Network::MessageType::BattleEvent, eventPayload, Network::Channel::Spectator ) ) {
            return false;
        }
        client.process();
        const std::vector<Network::SessionEvent> clientBattleEvents = client.takeEvents();
        Battle::TraceEvent decodedEvent;
        if ( clientBattleEvents.size() != 1 || clientBattleEvents[0].type != Network::SessionEventType::MessageReceived
             || clientBattleEvents[0].message.type != Network::MessageType::BattleEvent
             || !Network::deserializeBattleEventPayload( clientBattleEvents[0].message.payload, decodedEvent )
             || decodedEvent.type != Battle::TraceEventType::Entry || decodedEvent.entry.command.GetType() != Battle::CommandType::SKIP
             || decodedEvent.entry.currentUnitUid != 7 ) {
            return false;
        }

        const std::vector<uint8_t> interactiveStartPayload = Network::serializeInteractiveBattleStart( 9, trace.battleSeed, trace.setup );
        uint32_t decodedBattleId = 0;
        uint64_t decodedSeed = 0;
        Battle::Setup decodedSetup;
        if ( interactiveStartPayload.empty()
             || !Network::deserializeInteractiveBattleStart( interactiveStartPayload, decodedBattleId, decodedSeed, decodedSetup )
             || decodedBattleId != 9 || decodedSeed != trace.battleSeed || decodedSetup.tileIndex != trace.setup.tileIndex ) {
            return false;
        }
        std::vector<uint8_t> malformedInteractiveStart = interactiveStartPayload;
        malformedInteractiveStart[0] = static_cast<uint8_t>( malformedInteractiveStart[0] + 1 );
        if ( Network::deserializeInteractiveBattleStart( malformedInteractiveStart, decodedBattleId, decodedSeed, decodedSetup )
             || Network::deserializeInteractiveBattleStart( std::vector<uint8_t>( interactiveStartPayload.begin(), interactiveStartPayload.end() - 1 ),
                                                            decodedBattleId, decodedSeed, decodedSetup ) ) {
            return false;
        }

        std::vector<Battle::CommandBatch> batches( 1 );
        batches[0].turnNumber = 3;
        batches[0].unitUid = 7;
        batches[0].commands.emplace_back( Battle::Command::SKIP, 7 );
        const std::vector<uint8_t> interactiveResultPayload = Network::serializeInteractiveBattleResult( 9, batches );
        std::vector<Battle::CommandBatch> decodedBatches;
        if ( interactiveResultPayload.empty()
             || !Network::deserializeInteractiveBattleResult( interactiveResultPayload, decodedBattleId, decodedBatches ) || decodedBattleId != 9
             || decodedBatches.size() != 1 || decodedBatches[0].turnNumber != 3 || decodedBatches[0].unitUid != 7 || decodedBatches[0].commands.size() != 1
             || decodedBatches[0].commands[0].GetType() != Battle::CommandType::SKIP ) {
            return false;
        }
        std::vector<uint8_t> malformedInteractiveResult = interactiveResultPayload;
        malformedInteractiveResult.push_back( 0 );
        if ( Network::deserializeInteractiveBattleResult( malformedInteractiveResult, decodedBattleId, decodedBatches ) ) {
            return false;
        }

        Network::BattleViewMessage battleView;
        battleView.attackerColor = static_cast<uint8_t>( PlayerColor::BLUE );
        battleView.defenderColor = static_cast<uint8_t>( PlayerColor::NONE );
        battleView.interactive = true;
        Network::BattleViewMessage decodedBattleView;
        const std::vector<uint8_t> battleViewPayload = Network::serializeBattleView( battleView );
        if ( battleViewPayload.empty() || !Network::deserializeBattleView( battleViewPayload, decodedBattleView )
             || decodedBattleView.attackerColor != battleView.attackerColor || decodedBattleView.defenderColor != battleView.defenderColor
             || !decodedBattleView.interactive ) {
            return false;
        }
        std::vector<uint8_t> malformedBattleView = battleViewPayload;
        malformedBattleView[1] = 3;
        if ( !Network::serializeBattleView( Network::BattleViewMessage{ 3, 0, true } ).empty()
             || Network::deserializeBattleView( malformedBattleView, decodedBattleView ) ) {
            return false;
        }

        Battle::TraceEvent relayedSource = entryEvent;
        const std::vector<uint8_t> relayedPayload = Network::serializeRelayedBattleEvent( 17, relayedSource );
        uint32_t relayedBattleId = 0;
        Battle::TraceEvent relayedDecoded;
        if ( relayedPayload.empty() || !Network::deserializeRelayedBattleEvent( relayedPayload, relayedBattleId, relayedDecoded )
             || relayedBattleId != 17 || relayedDecoded.type != relayedSource.type || relayedDecoded.battleSeed != relayedSource.battleSeed ) {
            return false;
        }
        std::vector<uint8_t> malformedRelayed = relayedPayload;
        malformedRelayed.push_back( 0 );
        if ( Network::deserializeRelayedBattleEvent( malformedRelayed, relayedBattleId, relayedDecoded ) ) {
            return false;
        }

        Network::WorldStateMessage worldStateMessage;
        worldStateMessage.revision = 42;
        worldStateMessage.stateHash = 0x123456789ABCDEF0ULL;
        worldStateMessage.fullResync = true;
        worldStateMessage.worldState = { 1, 2, 3, 4 };
        const std::vector<uint8_t> worldStatePayload = Network::serializeWorldStateMessage( worldStateMessage );
        Network::WorldStateMessage decodedWorldStateMessage;
        if ( worldStatePayload.empty() || !Network::deserializeWorldStateMessage( worldStatePayload, decodedWorldStateMessage )
             || decodedWorldStateMessage.revision != worldStateMessage.revision || decodedWorldStateMessage.stateHash != worldStateMessage.stateHash
             || !decodedWorldStateMessage.fullResync || decodedWorldStateMessage.worldState != worldStateMessage.worldState ) {
            return false;
        }
        std::vector<uint8_t> malformedWorldState = worldStatePayload;
        malformedWorldState.push_back( 0 );
        if ( Network::deserializeWorldStateMessage( malformedWorldState, decodedWorldStateMessage )
             || Network::deserializeWorldStateMessage( std::vector<uint8_t>( worldStatePayload.begin(), worldStatePayload.end() - 1 ),
                                                       decodedWorldStateMessage ) ) {
            return false;
        }
        Network::WorldStateMessage emptyWorldState = worldStateMessage;
        emptyWorldState.worldState.clear();
        if ( !Network::serializeWorldStateMessage( emptyWorldState ).empty() ) {
            return false;
        }

        Network::StateHashReport stateHashReport;
        stateHashReport.revision = 99;
        stateHashReport.stateHash = 0x0FEDCBA987654321ULL;
        stateHashReport.day = 7;
        const std::vector<uint8_t> stateHashPayload = Network::serializeStateHashReport( stateHashReport );
        Network::StateHashReport decodedStateHashReport;
        if ( stateHashPayload.empty() || !Network::deserializeStateHashReport( stateHashPayload, decodedStateHashReport )
             || decodedStateHashReport.revision != stateHashReport.revision || decodedStateHashReport.stateHash != stateHashReport.stateHash
             || decodedStateHashReport.day != stateHashReport.day ) {
            return false;
        }
        std::vector<uint8_t> malformedStateHash = stateHashPayload;
        malformedStateHash.push_back( 0 );
        if ( Network::deserializeStateHashReport( malformedStateHash, decodedStateHashReport )
             || Network::deserializeStateHashReport( std::vector<uint8_t>( stateHashPayload.begin(), stateHashPayload.end() - 1 ),
                                                     decodedStateHashReport ) ) {
            return false;
        }

        client.shutdown();
        host.shutdown();
        return true;
    }

#ifdef FHEROES2_WITH_GAMENETWORKINGSOCKETS
    bool parseTestHostPort( const std::string & text, std::string & host, uint16_t & port )
    {
        const size_t colon = text.rfind( ':' );
        if ( colon == std::string::npos || colon == 0 || colon + 1 >= text.size() ) {
            return false;
        }
        host = text.substr( 0, colon );
        if ( host.size() >= 2 && host.front() == '[' && host.back() == ']' ) {
            host = host.substr( 1, host.size() - 2 );
        }
        char * end = nullptr;
        const long value = std::strtol( text.c_str() + colon + 1, &end, 10 );
        if ( end == nullptr || *end != '\0' || value <= 0 || value > 65535 ) {
            return false;
        }
        port = static_cast<uint16_t>( value );
        return !host.empty();
    }

    bool readGnsRendezvousEndpoint( Network::Endpoint & endpoint, const std::string & roomSuffix, const bool relayOnly )
    {
        const std::string server = getTestEnvironmentVariable( "FHEROES2_TEST_RENDEZVOUS" );
        const std::string room = getTestEnvironmentVariable( "FHEROES2_TEST_RENDEZVOUS_ROOM" );
        if ( room.empty() || !parseTestHostPort( server, endpoint.address, endpoint.port ) ) {
            return false;
        }
        endpoint.room = room + roomSuffix;
        endpoint.stunServers = getTestEnvironmentVariable( "FHEROES2_TEST_STUN_SERVER" );
        endpoint.turnServers = getTestEnvironmentVariable( "FHEROES2_TEST_TURN_SERVER" );
        endpoint.turnUser = getTestEnvironmentVariable( "FHEROES2_TEST_TURN_USER" );
        endpoint.turnPassword = getTestEnvironmentVariable( "FHEROES2_TEST_TURN_PASSWORD" );
        endpoint.relayOnly = relayOnly;
        return true;
    }

    bool waitGnsRendezvousConnection( Network::Transport & host, Network::Transport & client, const Network::ConnectionPath expectedPath, const int maxIterations )
    {
        for ( int i = 0; i < maxIterations; ++i ) {
            host.poll();
            client.poll();
            const std::vector<Network::PeerId> hostPeers = host.peers();
            const std::vector<Network::PeerId> clientPeers = client.peers();
            if ( !hostPeers.empty() && !clientPeers.empty() && host.connectionDiagnostics( hostPeers.front() ).path == expectedPath
                 && client.connectionDiagnostics( clientPeers.front() ).path == expectedPath ) {
                return true;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }
        return false;
    }

    bool exchangeGnsTestMessages( Network::Transport & host, Network::Transport & client )
    {
        const std::vector<Network::PeerId> hostPeers = host.peers();
        const std::vector<Network::PeerId> clientPeers = client.peers();
        if ( hostPeers.empty() || clientPeers.empty() ) {
            return false;
        }
        host.takeEvents();
        client.takeEvents();
        if ( !host.send( hostPeers.front(), Network::Channel::Orders, Network::SendMode::ReliableOrdered, { 1, 2, 3 } )
             || !client.send( clientPeers.front(), Network::Channel::Battle, Network::SendMode::ReliableOrdered, { 4, 5, 6 } ) ) {
            return false;
        }
        bool hostReceived = false;
        bool clientReceived = false;
        for ( int i = 0; i < 800; ++i ) {
            host.poll();
            client.poll();
            for ( const Network::Event & event : host.takeEvents() ) {
                if ( event.type == Network::Event::Type::MessageReceived && event.message.payload == std::vector<uint8_t>{ 4, 5, 6 } ) {
                    hostReceived = true;
                }
            }
            for ( const Network::Event & event : client.takeEvents() ) {
                if ( event.type == Network::Event::Type::MessageReceived && event.message.payload == std::vector<uint8_t>{ 1, 2, 3 } ) {
                    clientReceived = true;
                }
            }
            if ( hostReceived && clientReceived ) {
                return true;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }
        return false;
    }

    bool testNetworkGnsRendezvousDirect( const std::string & mapPath )
    {
        (void)mapPath;
        if ( getTestEnvironmentVariable( "FHEROES2_TEST_RENDEZVOUS" ).empty() ) {
            return true;
        }
        Network::Endpoint endpoint;
        if ( !readGnsRendezvousEndpoint( endpoint, "-direct", false ) ) {
            return false;
        }
        auto host = Network::createGameNetworkingSocketsTransport();
        auto client = Network::createGameNetworkingSocketsTransport();
        if ( !host || !client || !host->listen( endpoint ) || !client->connect( endpoint ) ) {
            return false;
        }
        const bool connected = waitGnsRendezvousConnection( *host, *client, Network::ConnectionPath::Direct, 1600 );
        const bool serviceConnected
            = host->serviceStatus().state == Network::TransportServiceState::Connected && client->serviceStatus().state == Network::TransportServiceState::Connected;
        const bool exchanged = connected && serviceConnected && exchangeGnsTestMessages( *host, *client );
        client->shutdown();
        host->shutdown();
        return connected && serviceConnected && exchanged;
    }

    bool testNetworkGnsRendezvousRelay( const std::string & mapPath )
    {
        (void)mapPath;
        if ( getTestEnvironmentVariable( "FHEROES2_TEST_RENDEZVOUS" ).empty() ) {
            return true;
        }
        Network::Endpoint endpoint;
        if ( !readGnsRendezvousEndpoint( endpoint, "-relay", true ) ) {
            return false;
        }
        auto host = Network::createGameNetworkingSocketsTransport();
        auto client = Network::createGameNetworkingSocketsTransport();
        if ( !host || !client || !host->listen( endpoint ) || !client->connect( endpoint ) ) {
            return false;
        }
        const bool connected = waitGnsRendezvousConnection( *host, *client, Network::ConnectionPath::Relayed, 2400 );
        const bool exchanged = connected && exchangeGnsTestMessages( *host, *client );
        client->shutdown();
        host->shutdown();
        return connected && exchanged;
    }

    bool testNetworkGnsRendezvousDisabledRelay( const std::string & mapPath )
    {
        (void)mapPath;
        if ( getTestEnvironmentVariable( "FHEROES2_TEST_RENDEZVOUS" ).empty() ) {
            return true;
        }
        Network::Endpoint endpoint;
        if ( !readGnsRendezvousEndpoint( endpoint, "-relay-denied", true ) ) {
            return false;
        }
        auto host = Network::createGameNetworkingSocketsTransport();
        auto client = Network::createGameNetworkingSocketsTransport();
        if ( !host || !client || !host->listen( endpoint ) || !client->connect( endpoint ) ) {
            return false;
        }
        bool sawFailure = false;
        bool unexpectedlyConnected = false;
        for ( int i = 0; i < 1600 && !sawFailure && !unexpectedlyConnected; ++i ) {
            host->poll();
            client->poll();
            if ( !host->peers().empty() || !client->peers().empty() ) {
                unexpectedlyConnected = true;
                break;
            }
            for ( const Network::Event & event : client->takeEvents() ) {
                if ( event.type == Network::Event::Type::ConnectionFailed ) {
                    sawFailure = true;
                }
            }
            host->takeEvents();
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }
        client->shutdown();
        host->shutdown();
        return !unexpectedlyConnected;
    }

    bool testNetworkGnsRendezvousOutage( const std::string & mapPath )
    {
        (void)mapPath;
        const std::string controlDir = getTestEnvironmentVariable( "FHEROES2_TEST_RENDEZVOUS_CONTROL_DIR" );
        if ( controlDir.empty() || getTestEnvironmentVariable( "FHEROES2_TEST_RENDEZVOUS" ).empty() ) {
            return true;
        }
        Network::Endpoint endpoint;
        if ( !readGnsRendezvousEndpoint( endpoint, "-outage", false ) ) {
            return false;
        }
        auto host = Network::createGameNetworkingSocketsTransport();
        auto client = Network::createGameNetworkingSocketsTransport();
        if ( !host || !client || !host->listen( endpoint ) || !client->connect( endpoint ) ) {
            return false;
        }
        if ( !waitGnsRendezvousConnection( *host, *client, Network::ConnectionPath::Direct, 1600 ) || !exchangeGnsTestMessages( *host, *client ) ) {
            client->shutdown();
            host->shutdown();
            return false;
        }

        const auto writeMarker = [&controlDir]( const char * name ) {
            std::ofstream marker( System::concatPath( controlDir, name ), std::ios::binary | std::ios::trunc );
            marker << "1";
            return static_cast<bool>( marker );
        };
        const auto waitMarker = [&controlDir]( const char * name, const int maxIterations ) {
            const std::string path = System::concatPath( controlDir, name );
            for ( int i = 0; i < maxIterations; ++i ) {
                if ( System::IsFile( path ) ) {
                    return true;
                }
                std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
            }
            return false;
        };

        if ( !writeMarker( "connected" ) || !waitMarker( "server_stopped", 2400 ) ) {
            client->shutdown();
            host->shutdown();
            return false;
        }

        bool hostFailed = false;
        bool clientFailed = false;
        for ( int i = 0; i < 1600 && ( !hostFailed || !clientFailed ); ++i ) {
            host->poll();
            client->poll();
            hostFailed = host->serviceStatus().state == Network::TransportServiceState::Failed;
            clientFailed = client->serviceStatus().state == Network::TransportServiceState::Failed;
            host->takeEvents();
            client->takeEvents();
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }
        const bool stillConnected = !host->peers().empty() && !client->peers().empty()
                                    && host->connectionDiagnostics( host->peers().front() ).path == Network::ConnectionPath::Direct
                                    && exchangeGnsTestMessages( *host, *client );
        if ( !hostFailed || !clientFailed || !stillConnected || !writeMarker( "outage_detected" ) ) {
            client->shutdown();
            host->shutdown();
            return false;
        }

        bool reconnected = false;
        for ( int i = 0; i < 5000 && !reconnected; ++i ) {
            host->poll();
            client->poll();
            host->takeEvents();
            client->takeEvents();
            reconnected
                = host->serviceStatus().state == Network::TransportServiceState::Connected && client->serviceStatus().state == Network::TransportServiceState::Connected;
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }
        const bool exchangedAfterRestart = reconnected && exchangeGnsTestMessages( *host, *client );
        client->shutdown();
        host->shutdown();
        return reconnected && exchangedAfterRestart;
    }

    bool testNetworkGnsSmoke( const std::string & mapPath )
    {
        (void)mapPath;

        auto host = Network::createGameNetworkingSocketsTransport();
        auto client = Network::createGameNetworkingSocketsTransport();
        if ( !host || !client ) {
            return false;
        }

        const Network::Endpoint endpoint{ "127.0.0.1", 24567 };
        if ( !host->listen( endpoint ) || !client->connect( endpoint ) ) {
            return false;
        }

        std::vector<Network::Event> hostEvents;
        std::vector<Network::Event> clientEvents;
        bool hostConnected = false;
        bool clientConnected = false;

        for ( int i = 0; i < 300; ++i ) {
            host->poll();
            client->poll();

            std::vector<Network::Event> events = host->takeEvents();
            hostEvents.insert( hostEvents.end(), events.begin(), events.end() );
            events = client->takeEvents();
            clientEvents.insert( clientEvents.end(), events.begin(), events.end() );

            for ( const Network::Event & event : hostEvents ) {
                if ( event.type == Network::Event::Type::Connected ) {
                    hostConnected = true;
                }
            }
            for ( const Network::Event & event : clientEvents ) {
                if ( event.type == Network::Event::Type::Connected ) {
                    clientConnected = true;
                }
            }

            if ( hostConnected && clientConnected && !host->peers().empty() && !client->peers().empty() ) {
                break;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }

        if ( !hostConnected || !clientConnected || host->peers().empty() || client->peers().empty() ) {
            host->shutdown();
            client->shutdown();
            return false;
        }

        const Network::PeerId hostSidePeer = host->peers().front();
        const Network::PeerId clientSidePeer = client->peers().front();
        if ( host->connectionDiagnostics( hostSidePeer ).path != Network::ConnectionPath::Direct
             || client->connectionDiagnostics( clientSidePeer ).path != Network::ConnectionPath::Direct ) {
            host->shutdown();
            client->shutdown();
            return false;
        }

        if ( !host->send( hostSidePeer, Network::Channel::Orders, Network::SendMode::ReliableOrdered, { 1, 2, 3 } )
             || !client->send( clientSidePeer, Network::Channel::Battle, Network::SendMode::Unreliable, { 4, 5 } ) ) {
            host->shutdown();
            client->shutdown();
            return false;
        }

        bool hostReceived = false;
        bool clientReceived = false;

        for ( int i = 0; i < 300; ++i ) {
            host->poll();
            client->poll();

            std::vector<Network::Event> events = host->takeEvents();
            hostEvents.insert( hostEvents.end(), events.begin(), events.end() );
            events = client->takeEvents();
            clientEvents.insert( clientEvents.end(), events.begin(), events.end() );

            for ( const Network::Event & event : hostEvents ) {
                if ( event.type == Network::Event::Type::MessageReceived && event.message.channel == Network::Channel::Battle
                     && event.message.mode == Network::SendMode::Unreliable && event.message.payload == std::vector<uint8_t>{ 4, 5 } ) {
                    hostReceived = true;
                }
            }
            for ( const Network::Event & event : clientEvents ) {
                if ( event.type == Network::Event::Type::MessageReceived && event.message.channel == Network::Channel::Orders
                     && event.message.mode == Network::SendMode::ReliableOrdered && event.message.payload == std::vector<uint8_t>{ 1, 2, 3 } ) {
                    clientReceived = true;
                }
            }

            if ( hostReceived && clientReceived ) {
                break;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }

        if ( !hostReceived || !clientReceived ) {
            host->shutdown();
            client->shutdown();
            return false;
        }

        // Payloads larger than GameNetworkingSockets' 512 KiB single-message
        // limit must be fragmented and reassembled transparently.
        std::vector<uint8_t> largePayload( 700U * 1024U );
        for ( size_t i = 0; i < largePayload.size(); ++i ) {
            largePayload[i] = static_cast<uint8_t>( ( i * 31U + 7U ) & 0xFFU );
        }

        if ( !host->send( hostSidePeer, Network::Channel::Spectator, Network::SendMode::ReliableOrdered, largePayload )
             || !client->send( clientSidePeer, Network::Channel::Orders, Network::SendMode::ReliableOrdered, largePayload ) ) {
            host->shutdown();
            client->shutdown();
            return false;
        }

        bool hostLargeReceived = false;
        bool clientLargeReceived = false;
        for ( int i = 0; i < 600 && ( !hostLargeReceived || !clientLargeReceived ); ++i ) {
            host->poll();
            client->poll();

            std::vector<Network::Event> events = host->takeEvents();
            hostEvents.insert( hostEvents.end(), events.begin(), events.end() );
            events = client->takeEvents();
            clientEvents.insert( clientEvents.end(), events.begin(), events.end() );

            for ( const Network::Event & event : hostEvents ) {
                if ( event.type == Network::Event::Type::MessageReceived && event.message.channel == Network::Channel::Orders
                     && event.message.mode == Network::SendMode::ReliableOrdered && event.message.payload == largePayload ) {
                    hostLargeReceived = true;
                }
            }
            for ( const Network::Event & event : clientEvents ) {
                if ( event.type == Network::Event::Type::MessageReceived && event.message.channel == Network::Channel::Spectator
                     && event.message.mode == Network::SendMode::ReliableOrdered && event.message.payload == largePayload ) {
                    clientLargeReceived = true;
                }
            }

            if ( hostLargeReceived && clientLargeReceived ) {
                break;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }

        if ( !hostLargeReceived || !clientLargeReceived ) {
            host->shutdown();
            client->shutdown();
            return false;
        }

        // A subsequent small message must still arrive normally after reassembly.
        if ( !host->send( hostSidePeer, Network::Channel::Control, Network::SendMode::ReliableOrdered, { 9, 8, 7 } ) ) {
            host->shutdown();
            client->shutdown();
            return false;
        }

        bool postLargeReceived = false;
        for ( int i = 0; i < 300 && !postLargeReceived; ++i ) {
            host->poll();
            client->poll();
            const std::vector<Network::Event> events = client->takeEvents();
            for ( const Network::Event & event : events ) {
                if ( event.type == Network::Event::Type::MessageReceived && event.message.channel == Network::Channel::Control
                     && event.message.mode == Network::SendMode::ReliableOrdered && event.message.payload == std::vector<uint8_t>{ 9, 8, 7 } ) {
                    postLargeReceived = true;
                }
            }
            if ( !postLargeReceived ) {
                std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
            }
        }

        if ( !postLargeReceived ) {
            host->shutdown();
            client->shutdown();
            return false;
        }

        client->shutdown();
        bool hostDisconnected = false;
        for ( int i = 0; i < 200; ++i ) {
            host->poll();
            std::vector<Network::Event> events = host->takeEvents();
            hostEvents.insert( hostEvents.end(), events.begin(), events.end() );
            for ( const Network::Event & event : hostEvents ) {
                if ( event.type == Network::Event::Type::Disconnected ) {
                    hostDisconnected = true;
                }
            }
            if ( hostDisconnected ) {
                break;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }

        host->shutdown();
        return hostReceived && clientReceived && hostDisconnected;
    }

    bool testNetworkGnsGameFlow( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        auto hostTransport = Network::createGameNetworkingSocketsTransport();
        auto clientTransport = Network::createGameNetworkingSocketsTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "gns-map", humanColors );
        Network::ClientGameSession client( *clientTransport, "gns-map", "Alice", humanColors );

        const Network::Endpoint endpoint{ "127.0.0.1", 24568 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }

        const auto pump = [&]( const std::function<bool()> & condition, const int maxIterations = 400 ) {
            for ( int i = 0; i < maxIterations; ++i ) {
                host.process();
                client.process();
                if ( condition() ) {
                    return true;
                }
                std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
            }
            return false;
        };

        if ( !pump( [&]() { return host.allPlayersJoined() && client.isJoined(); } ) || !host.syncWorldState()
             || !pump( [&]() { return client.worldStateUpdates() >= 1; } ) ) {
            host.shutdown();
            client.shutdown();
            return false;
        }

        Heroes * hostHero = findHeroForColor( humanColors[0] );
        Heroes * clientHero = findHeroForColor( humanColors[1] );
        if ( hostHero == nullptr || clientHero == nullptr ) {
            host.shutdown();
            client.shutdown();
            return false;
        }

        TurnOrders hostOrders;
        hostOrders.color = humanColors[0];
        if ( !collectHeroActionOrder( hostOrders, *hostHero, OrderType::ToggleSleep ) ) {
            host.shutdown();
            client.shutdown();
            return false;
        }

        TurnOrders clientOrders;
        clientOrders.color = humanColors[1];
        if ( !collectHeroActionOrder( clientOrders, *clientHero, OrderType::ToggleSleep ) ) {
            host.shutdown();
            client.shutdown();
            return false;
        }

        host.beginTurn();
        if ( !host.submitLocalOrders( hostOrders ) || !client.submitOrders( clientOrders )
             || !pump( [&]() { return host.allOrdersReady(); } ) ) {
            host.shutdown();
            client.shutdown();
            return false;
        }

        std::vector<TurnResolutionResult> hostResults;
        if ( !host.resolveTurn( hostResults, false ) || hostResults.size() != 2 ) {
            host.shutdown();
            client.shutdown();
            return false;
        }

        std::vector<TurnResolutionResult> clientResults;
        if ( !pump( [&]() {
                 const std::vector<TurnResolutionResult> received = client.takeResolutionResults();
                 clientResults.insert( clientResults.end(), received.begin(), received.end() );
                 return clientResults.size() >= 2 && client.worldStateUpdates() >= 2;
             } ) ) {
            host.shutdown();
            client.shutdown();
            return false;
        }

        Players::SetPlayerControl( humanColors[0], CONTROL_AI );
        Players::SetPlayerControl( humanColors[1], CONTROL_AI );

        Army attacker;
        attacker.SetColor( humanColors[0] );
        attacker.JoinTroop( Monster( Monster::PEASANT ), 20, false );
        attacker.JoinTroop( Monster( Monster::ARCHER ), 8, false );

        Army defender;
        defender.SetColor( humanColors[1] );
        defender.JoinTroop( Monster( Monster::PEASANT ), 15, false );
        defender.JoinTroop( Monster( Monster::ARCHER ), 5, false );

        const int32_t battleTile = findOpenHorizontalRun();
        if ( battleTile < 0 ) {
            host.shutdown();
            client.shutdown();
            return false;
        }

        Battle::Result battleResult;
        {
            const BattleTraceObserverScope observerScope( &host.battleObserver() );
            battleResult = Game::BattleLoader( attacker, defender, battleTile );
        }
        if ( battleResult.attacker == 0 && battleResult.defender == 0 ) {
            host.shutdown();
            client.shutdown();
            return false;
        }

        std::vector<Battle::TraceEvent> clientBattleEvents;
        if ( !pump( [&]() {
                 const std::vector<Battle::TraceEvent> received = client.takeBattleEvents();
                 clientBattleEvents.insert( clientBattleEvents.end(), received.begin(), received.end() );
                 return clientBattleEvents.size() >= 3 && clientBattleEvents.back().type == Battle::TraceEventType::Result;
             } ) ) {
            host.shutdown();
            client.shutdown();
            return false;
        }

        client.shutdown();
        host.shutdown();
        return clientBattleEvents.front().type == Battle::TraceEventType::Setup && clientBattleEvents.front().battleSeed != 0;
    }
    bool testNetworkGnsHostShutdownMessage( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        auto hostTransport = Network::createGameNetworkingSocketsTransport();
        auto clientTransport = Network::createGameNetworkingSocketsTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        auto host = std::make_unique<Network::HostGameSession>( *hostTransport, "gns-shutdown-map", humanColors, "GnsHost" );
        Network::ClientGameSession client( *clientTransport, "gns-shutdown-map", "GnsClient", humanColors );

        const Network::Endpoint endpoint{ "127.0.0.1", 24569 };
        if ( !host->start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }

        for ( int i = 0; i < 400 && ( !host->allPlayersJoined() || !client.isJoined() ); ++i ) {
            host->process();
            client.process();
            if ( !host->allPlayersJoined() || !client.isJoined() ) {
                std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
            }
        }
        if ( !host->allPlayersJoined() || !client.isJoined() ) {
            host->shutdown();
            client.shutdown();
            return false;
        }

        bool shutdownSeen = false;
        std::thread clientPump( [&client, &shutdownSeen]() {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 5 );
            while ( !shutdownSeen && std::chrono::steady_clock::now() < deadline ) {
                client.process();
                if ( client.isHostShutdown() ) {
                    shutdownSeen = true;
                    break;
                }
                std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
            }
        } );

        host->shutdown();
        clientPump.join();
        host.reset();

        const bool delivered = shutdownSeen && client.isHostShutdown() && !client.isJoined();
        client.shutdown();
        return delivered;
    }
#endif

    bool parseNetworkCli( std::initializer_list<const char *> args, Game::NetworkLaunchOptions & options )
    {
        std::vector<std::string> storage;
        storage.reserve( args.size() + 1 );
        storage.emplace_back( "fheroes2" );
        for ( const char * arg : args ) {
            storage.emplace_back( arg );
        }
        std::vector<char *> argv;
        argv.reserve( storage.size() );
        for ( std::string & arg : storage ) {
            argv.push_back( arg.empty() ? nullptr : &arg[0] );
        }
        return Game::parseNetworkCommandLineOptions( static_cast<int>( argv.size() ), argv.data(), options );
    }

    bool testNetworkCommandLineOptions( const std::string & mapPath )
    {
        Maps::FileInfo resolvedMap;
        if ( !Game::resolveNetworkMapForCli( mapPath, resolvedMap ) || resolvedMap.width == 0 || resolvedMap.name.empty() ) {
            return false;
        }
        Maps::FileInfo missingMap;
        if ( Game::resolveNetworkMapForCli( "definitely-missing-network-map.fh2m", missingMap ) ) {
            return false;
        }

        Game::NetworkLaunchOptions hostOptions;
        if ( !parseNetworkCli( { "--network-host", "4_dimensions.fh2m", "--network-port", "25000", "--network-name", "HostA", "--network-players", "3",
                                 "--network-auto-start", "--network-cheat", "explore-fog" },
                               hostOptions )
             || hostOptions.mode != Game::NetworkLaunchOptions::Mode::Host || hostOptions.mapQuery != "4_dimensions.fh2m" || hostOptions.port != 25000
             || hostOptions.playerName != "HostA" || hostOptions.humanPlayerCount != 3 || hostOptions.spectator || !hostOptions.autoStart
             || hostOptions.cheats.size() != 1 || hostOptions.cheats[0] != Game::NetworkCheat::ExploreAllFog ) {
            return false;
        }

        Game::NetworkLaunchOptions defaultPlayers;
        if ( !parseNetworkCli( { "--network-host=map.fh2m" }, defaultPlayers ) || defaultPlayers.humanPlayerCount != 2 || defaultPlayers.loadSaveRequested ) {
            return false;
        }

        Game::NetworkLaunchOptions loadOptions;
        if ( !parseNetworkCli( { "--network-load", "savegame.savm", "--network-port", "25002" }, loadOptions )
             || loadOptions.mode != Game::NetworkLaunchOptions::Mode::Host || loadOptions.mapQuery != "savegame.savm" || !loadOptions.loadSaveRequested
             || loadOptions.port != 25002 ) {
            return false;
        }

        Game::NetworkLaunchOptions joinOptions;
        if ( !parseNetworkCli( { "--network-join=127.0.0.1:24600", "--network-name=Bob", "--network-spectator" }, joinOptions )
             || joinOptions.mode != Game::NetworkLaunchOptions::Mode::Join || joinOptions.address != "127.0.0.1" || joinOptions.port != 24600
             || joinOptions.playerName != "Bob" || !joinOptions.spectator || joinOptions.autoStart ) {
            return false;
        }

        Game::NetworkLaunchOptions overridePort;
        if ( !parseNetworkCli( { "--network-join", "localhost:24601", "--network-port", "25001" }, overridePort )
             || overridePort.mode != Game::NetworkLaunchOptions::Mode::Join || overridePort.address != "localhost" || overridePort.port != 25001
             || overridePort.playerName != "Player" || overridePort.spectator ) {
            return false;
        }

        Game::NetworkLaunchOptions relayHost;
        if ( !parseNetworkCli( { "--network-host", "map.fh2m", "--network-relay", "relay.example.com:25010", "--network-room", "island42", "--network-stun",
                                 "stun.example.com:3478", "--network-turn", "turn.example.com:3478", "--network-turn-user", "alice", "--network-turn-password",
                                 "secret" },
                               relayHost )
             || relayHost.mode != Game::NetworkLaunchOptions::Mode::Host || relayHost.relayServer != "relay.example.com:25010" || relayHost.room != "island42"
             || relayHost.stunServers != "stun.example.com:3478" || relayHost.turnServer != "turn.example.com:3478" || relayHost.turnUser != "alice"
             || relayHost.turnPassword != "secret" ) {
            return false;
        }

        Game::NetworkLaunchOptions relayHostDefaultRoom;
        if ( !parseNetworkCli( { "--network-host", "map.fh2m", "--network-relay", "relay.example.com" }, relayHostDefaultRoom )
             || relayHostDefaultRoom.mode != Game::NetworkLaunchOptions::Mode::Host || relayHostDefaultRoom.relayServer != "relay.example.com"
             || relayHostDefaultRoom.room != "24567" ) {
            return false;
        }

        Game::NetworkLaunchOptions relayJoin;
        if ( !parseNetworkCli( { "--network-join", "relay.example.com:25010", "--network-room", "island42" }, relayJoin )
             || relayJoin.mode != Game::NetworkLaunchOptions::Mode::Join || relayJoin.address != "relay.example.com:25010"
             || relayJoin.relayServer != "relay.example.com:25010" || relayJoin.room != "island42" ) {
            return false;
        }

        Game::NetworkLaunchOptions implicitRelayJoin;
        if ( !parseNetworkCli( { "--network-relay", "relay.example.com", "--network-room", "island42", "--network-spectator" }, implicitRelayJoin )
             || implicitRelayJoin.mode != Game::NetworkLaunchOptions::Mode::Join || implicitRelayJoin.relayServer != "relay.example.com"
             || implicitRelayJoin.address != "relay.example.com" || implicitRelayJoin.room != "island42" || !implicitRelayJoin.spectator ) {
            return false;
        }

        Game::NetworkLaunchOptions invalid;
        if ( parseNetworkCli( { "--network-host" }, invalid ) || parseNetworkCli( { "--network-host", "map", "--network-port", "0" }, invalid )
             || parseNetworkCli( { "--network-join", "127.0.0.1", "--network-port", "70000" }, invalid )
             || parseNetworkCli( { "--network-host", "map", "--network-spectator" }, invalid )
             || parseNetworkCli( { "--network-host", "map", "--network-join", "127.0.0.1" }, invalid )
             || parseNetworkCli( { "--network-join", "127.0.0.1", "--network-cheat", "explore-fog" }, invalid )
             || parseNetworkCli( { "--network-host", "map", "--network-cheat", "unknown" }, invalid )
             || parseNetworkCli( { "--network-host", "map", "--network-players", "1" }, invalid )
             || parseNetworkCli( { "--network-host", "map", "--network-players", "7" }, invalid )
             || parseNetworkCli( { "--network-host", "map", "--network-players", "abc" }, invalid )
             || parseNetworkCli( { "--network-join", "127.0.0.1", "--network-players", "3" }, invalid )
             || parseNetworkCli( { "--network-host", "map", "--network-load", "save.savm" }, invalid )
             || parseNetworkCli( { "--network-host", "map", "--network-room", "island42" }, invalid )
             || parseNetworkCli( { "--network-host", "map", "--network-relay", "relay.example.com:0" }, invalid )
             || parseNetworkCli( { "--network-host", "map", "--network-relay", "relay.example.com", "--network-room", "bad room" }, invalid )
             || parseNetworkCli( { "--network-join", "relay.example.com", "--network-room", "island42", "--network-relay", "other.example.com" }, invalid )
             || parseNetworkCli( { "--network-join", "127.0.0.1", "--network-turn", "turn.example.com:3478" }, invalid ) ) {
            return false;
        }

        return true;
    }

    bool testNetworkCheats( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.empty() ) {
            return false;
        }

        Settings::Get().SetGameType( Game::TYPE_NETWORK );
        World & currentWorld = World::Get();
        bool hadFog = false;
        for ( const PlayerColor color : humanColors ) {
            for ( int32_t index = 0; index < static_cast<int32_t>( currentWorld.getSize() ); ++index ) {
                if ( currentWorld.getTile( index ).isFog( color ) ) {
                    hadFog = true;
                    break;
                }
            }
            if ( hadFog ) {
                break;
            }
        }
        if ( !hadFog ) {
            return false;
        }

        const std::vector<uint8_t> cheatedStateBefore = Game::SerializeWorldState();
        if ( !Game::applyNetworkCheat( Game::NetworkCheat::ExploreAllFog, humanColors ) ) {
            return false;
        }

        for ( const PlayerColor color : humanColors ) {
            for ( int32_t index = 0; index < static_cast<int32_t>( currentWorld.getSize() ); ++index ) {
                if ( currentWorld.getTile( index ).isFog( color ) || currentWorld.getTile( index ).getFogDirection() != Direction::UNKNOWN ) {
                    return false;
                }
            }
        }

        const std::vector<uint8_t> cheatedState = Game::SerializeWorldState();
        if ( cheatedState.empty() || cheatedState == cheatedStateBefore ) {
            return false;
        }

        // Verify the cleared fog survives serialization/deserialization and is
        // propagated by the host's world-state broadcast to connected clients.
        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostLobby host( std::move( hostTransport ), "cheat-map", "HostCheat", humanColors );
        Network::ClientLobby client( std::move( clientTransport ), std::string(), "ClientCheat", std::vector<PlayerColor>() );

        const Network::Endpoint endpoint{ "127.0.0.1", 24683 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() ) {
            return false;
        }

        if ( !client.setLocalReady( true ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allClientsReady(); ++i ) {
            host.process();
            client.process();
        }

        // Snapshot the cheated state first, then restore the pre-cheat fog so
        // the client must observe the cheat from the host's synchronized snapshot.
        if ( !host.startGame() || !Game::DeserializeWorldState( cheatedStateBefore ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.isReadyToStart(); ++i ) {
            client.process();
        }
        if ( !client.isReadyToStart() || client.localColor() != humanColors[1] ) {
            return false;
        }

        for ( const PlayerColor color : humanColors ) {
            for ( int32_t index = 0; index < static_cast<int32_t>( currentWorld.getSize() ); ++index ) {
                if ( currentWorld.getTile( index ).isFog( color ) ) {
                    return false;
                }
            }
        }

        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkCheatPersistence( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostLobby host( std::move( hostTransport ), "cheat-persist-map", "HostCheat", humanColors );
        Network::ClientLobby client( std::move( clientTransport ), std::string(), "ClientCheat", std::vector<PlayerColor>() );
        const Network::Endpoint endpoint{ "127.0.0.1", 24684 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !client.setLocalReady( true ) ) {
            std::cerr << "fog move: join/start fail" << std::endl;
            return false;
        }
        for ( int i = 0; i < 8 && !host.allClientsReady(); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allClientsReady() || !host.startGame() ) {
            std::cerr << "fog move: join/start fail" << std::endl;
            return false;
        }
        for ( int i = 0; i < 8 && !client.isReadyToStart(); ++i ) {
            client.process();
        }
        if ( !client.isReadyToStart() || client.localColor() != humanColors[1] ) {
            return false;
        }

        // Activate the cheat after beginTurn() has captured the pre-turn snapshot.
        // Resolution must restore the snapshot and then re-apply persistent cheats.
        host.gameSession().beginTurn();
        if ( !host.gameSession().applyCheat( Game::NetworkCheat::ExploreAllFog ) ) {
            return false;
        }

        TurnOrders hostOrders;
        hostOrders.color = humanColors[0];
        TurnOrders clientOrders;
        clientOrders.color = client.localColor();
        if ( !host.gameSession().submitLocalOrders( hostOrders ) || !client.gameSession().submitOrders( clientOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.gameSession().allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.gameSession().allOrdersReady() ) {
            return false;
        }

        std::vector<TurnResolutionResult> results;
        if ( !host.gameSession().resolveTurn( results, false, false ) || results.size() != 2 ) {
            return false;
        }

        World & currentWorld = World::Get();
        for ( const PlayerColor color : humanColors ) {
            for ( int32_t index = 0; index < static_cast<int32_t>( currentWorld.getSize() ); ++index ) {
                if ( currentWorld.getTile( index ).isFog( color ) ) {
                    return false;
                }
            }
        }

        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkLiveManagementSync( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor clientColor = humanColors[1];
        Kingdom & hostKingdom = currentWorld.GetKingdom( hostColor );
        Kingdom & clientKingdom = currentWorld.GetKingdom( clientColor );
        hostKingdom.AddFundsResource( Funds( Resource::WOOD, 10 ) );
        clientKingdom.AddFundsResource( Funds( Resource::WOOD, 10 ) );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }
        Network::HostGameSession host( *hostTransport, "live-management-map", humanColors, "HostLiveManage" );
        Network::ClientGameSession client( *clientTransport, "live-management-map", "ClientLiveManage", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24763 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() == 0 || client.localColor() != clientColor ) {
            return false;
        }

        host.beginTurn();

        // Host-side management preview changes are queued as live management
        // orders, removed from the pending final batch, applied authoritatively
        // and broadcast without waiting for End Turn.
        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        setActiveOrderCollection( &hostOrders );
        Game::setActiveNetworkSessionsForTests( &host, nullptr );
        const int32_t hostGoldBefore = hostKingdom.GetFunds().gold;
        const int32_t hostWoodBefore = hostKingdom.GetFunds().wood;
        const bool hostTraded = executeMarketplaceTrade( hostKingdom, Resource::WOOD, Resource::GOLD, 1, 7 );
        const uint32_t updatesBeforeHostLive = client.worldStateUpdates();
        const bool hostQueued = hostTraded && hostOrders.empty();
        const bool hostLocalProcessed = hostTraded && host.processPendingLiveMove();
        const bool hostLiveApplied = hostLocalProcessed && hostKingdom.GetFunds().wood == hostWoodBefore - 1 && hostKingdom.GetFunds().gold == hostGoldBefore + 7;
        for ( int i = 0; i < 8 && client.worldStateUpdates() == updatesBeforeHostLive; ++i ) {
            client.process();
        }
        const bool clientSawHostLive = client.worldStateUpdates() > updatesBeforeHostLive;
        Game::setActiveNetworkSessionsForTests( nullptr, nullptr );
        setActiveOrderCollection( nullptr );

        // Remote client management preview changes are streamed to the host and
        // applied on the authoritative world before the final order batch.
        TurnOrders clientOrders;
        clientOrders.color = clientColor;
        setActiveOrderCollection( &clientOrders );
        Game::setActiveNetworkSessionsForTests( nullptr, &client );
        const int32_t clientGoldBefore = clientKingdom.GetFunds().gold;
        const int32_t clientWoodBefore = clientKingdom.GetFunds().wood;
        const bool clientTraded = executeMarketplaceTrade( clientKingdom, Resource::WOOD, Resource::GOLD, 1, 7 );
        const bool clientPendingUntilAck = clientTraded && clientOrders.orders.size() == 1 && clientOrders.orders.front().clientOrderId != 0;
        for ( int i = 0; i < 8; ++i ) {
            host.process();
        }
        const bool hostProcessedRemote = host.processPendingLiveMove();
        const bool remoteLiveApplied = hostProcessedRemote && clientKingdom.GetFunds().wood == clientWoodBefore - 1
                                       && clientKingdom.GetFunds().gold == clientGoldBefore + 7;
        for ( int i = 0; i < 8 && !clientOrders.empty(); ++i ) {
            client.process();
        }
        const bool clientConfirmedAndCleared = clientOrders.empty();
        Game::setActiveNetworkSessionsForTests( nullptr, nullptr );
        setActiveOrderCollection( nullptr );

        client.shutdown();
        host.shutdown();
        return hostTraded && hostQueued && hostLiveApplied && clientSawHostLive && clientTraded && clientPendingUntilAck && remoteLiveApplied
               && clientConfirmedAndCleared;
    }

    bool testNetworkWorldObjectIdentityPreserved( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.empty() ) {
            return false;
        }

        World & currentWorld = World::Get();
        Heroes * hero = findHeroForColor( humanColors[0] );
        Castle * castle = nullptr;
        for ( Castle * candidate : currentWorld.GetKingdom( humanColors[0] ).GetCastles() ) {
            if ( candidate != nullptr ) {
                castle = candidate;
                break;
            }
        }
        if ( hero == nullptr || castle == nullptr ) {
            return false;
        }

        const int32_t heroId = hero->GetID();
        const fheroes2::Point castleCenter = castle->GetCenter();
        const std::vector<uint8_t> state = Game::SerializeWorldState();
        const uint64_t hashBefore = Game::HashWorldState();
        if ( state.empty() || !Game::DeserializeWorldState( state, true ) ) {
            return false;
        }

        return currentWorld.GetHeroes( heroId ) == hero && currentWorld.getCastle( castleCenter ) == castle
               && Game::HashWorldState() == hashBefore;
    }

    bool testNetworkHostLocalPreviewPreserved( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }

        const int32_t remoteHeroId = remoteHero->GetID();
        relocateHeroesToOpenRun( *remoteHero, *hostHero, runStart );
        const int32_t remoteStart = remoteHero->GetIndex();
        const int32_t remoteDestination = runStart + 1;
        TurnOrders remoteLive;
        remoteLive.color = remoteColor;
        if ( !collectHeroMoveOrder( remoteLive, *remoteHero, remoteDestination ) || remoteLive.orders.size() != 1 ) {
            return false;
        }

        Kingdom & hostKingdom = currentWorld.GetKingdom( hostColor );
        hostKingdom.AddFundsResource( Funds( Resource::WOOD, 10 ) );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "preview-map", humanColors, "HostPreview" );
        Network::ClientGameSession client( *clientTransport, "preview-map", "RemotePreview", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24721 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor ) {
            return false;
        }

        const int32_t hostWoodBefore = hostKingdom.GetFunds().wood;
        const int32_t hostGoldBefore = hostKingdom.GetFunds().gold;
        host.beginTurn();

        TurnOrders hostLocalOrders;
        hostLocalOrders.color = hostColor;
        setActiveOrderCollection( &hostLocalOrders );
        const bool traded = executeMarketplaceTrade( hostKingdom, Resource::WOOD, Resource::GOLD, 1, 7 );
        const int32_t hostWoodPreview = hostKingdom.GetFunds().wood;
        const int32_t hostGoldPreview = hostKingdom.GetFunds().gold;
        if ( !traded || hostLocalOrders.orders.size() != 1 || hostLocalOrders.orders.front().type != OrderType::MarketplaceTrade
             || hostWoodPreview != hostWoodBefore - 1 || hostGoldPreview != hostGoldBefore + 7 ) {
            setActiveOrderCollection( nullptr );
            client.shutdown();
            host.shutdown();
            return false;
        }

        if ( !client.submitLiveMove( remoteLive.orders.front() ) ) {
            setActiveOrderCollection( nullptr );
            client.shutdown();
            host.shutdown();
            return false;
        }
        Game::setActiveNetworkSessionsForTests( &host, nullptr );
        for ( int i = 0; i < 8; ++i ) {
            Game::processNetworkEventsDuringModalUi( true );
        }
        Game::setActiveNetworkSessionsForTests( nullptr, nullptr );
        const bool hostPreviewPreserved = hostKingdom.GetFunds().wood == hostWoodPreview && hostKingdom.GetFunds().gold == hostGoldPreview
                                          && hostLocalOrders.orders.size() == 1 && activeOrderCollection() == &hostLocalOrders
                                          && currentWorld.GetHeroes( remoteHeroId ) != nullptr
                                          && currentWorld.GetHeroes( remoteHeroId )->GetIndex() == remoteDestination
                                          && remoteDestination != remoteStart;
        setActiveOrderCollection( nullptr );

        for ( int i = 0; i < 8; ++i ) {
            client.process();
            TurnOrders pendingMove;
            while ( client.takePendingLiveMove( pendingMove ) ) {
                client.applyNextDeferredWorldState();
            }
            client.applyDeferredWorldStates();
        }
        const bool clientGotCleanState = client.worldStateUpdates() >= 2 && hostKingdom.GetFunds().wood == hostWoodBefore
                                         && hostKingdom.GetFunds().gold == hostGoldBefore;

        client.shutdown();
        host.shutdown();
        return hostPreviewPreserved && clientGotCleanState;
    }

    bool testNetworkModalLiveMoveDeferred( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        conf.setBattleAutoResolve( true );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }

        const int32_t remoteHeroId = remoteHero->GetID();
        relocateHeroesToOpenRun( *remoteHero, *hostHero, runStart );
        remoteHero->GetArmy().Clean();
        remoteHero->GetArmy().JoinTroop( Monster( Monster::PEASANT ), 8, false );
        const int32_t targetTile = runStart + 1;
        Maps::Tile & monsterTile = currentWorld.getTile( targetTile );
        Maps::setMonsterOnTile( monsterTile, Monster( Monster::PEASANT ), 2 );
        Maps::setMonsterOnTileJoinCondition( monsterTile, Monster::JOIN_CONDITION_SKIP );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();

        TurnOrders remoteMove;
        remoteMove.color = remoteColor;
        if ( !collectHeroMoveOrder( remoteMove, *remoteHero, targetTile ) || remoteMove.orders.size() != 1 ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "modal-live-map", humanColors, "HostModal" );
        Network::ClientGameSession client( *clientTransport, "modal-live-map", "RemoteModal", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24722 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor ) {
            return false;
        }

        host.beginTurn();
        TurnOrders hostModalOrders;
        hostModalOrders.color = hostColor;
        setActiveOrderCollection( &hostModalOrders );
        if ( !client.submitLiveMove( remoteMove.orders.front() ) ) {
            setActiveOrderCollection( nullptr );
            return false;
        }
        const int32_t remoteStartIndex = remoteHero->GetIndex();
        const uint64_t stateBeforeDeferred = Game::HashAuthoritativeWorldState();
        Game::setActiveNetworkSessionsForTests( &host, nullptr );
        for ( int i = 0; i < 8; ++i ) {
            Game::processNetworkEventsDuringModalUi( true );
        }
        Game::setActiveNetworkSessionsForTests( nullptr, nullptr );
        const Heroes * deferredHero = currentWorld.GetHeroes( remoteHeroId );
        const bool untouched = deferredHero != nullptr && deferredHero->GetIndex() == remoteStartIndex
                               && Game::HashAuthoritativeWorldState() == stateBeforeDeferred
                               && activeOrderCollection() == &hostModalOrders && hostModalOrders.empty();
        setActiveOrderCollection( nullptr );
        if ( !untouched ) {
            client.shutdown();
            host.shutdown();
            return false;
        }

        const bool processed = host.processPendingLiveMove();
        const Heroes * resolvedHero = currentWorld.GetHeroes( remoteHeroId );
        const bool resolved = resolvedHero != nullptr && resolvedHero->isActive()
                              && currentWorld.getTile( targetTile ).getMainObjectType() != MP2::OBJ_MONSTER;

        client.shutdown();
        host.shutdown();
        return processed && resolved;
    }

    bool testNetworkHostRemoteMoveInputLocked( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }

        const int32_t remoteHeroId = remoteHero->GetID();
        relocateHeroesToOpenRun( *remoteHero, *hostHero, runStart );
        const int32_t remoteStart = remoteHero->GetIndex();
        const int32_t remoteDestination = runStart + 2;
        TurnOrders remoteMove;
        remoteMove.color = remoteColor;
        if ( !collectHeroMoveOrder( remoteMove, *remoteHero, remoteDestination ) || remoteMove.orders.size() != 1
             || remoteMove.orders.front().path.size() < 2 ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "input-lock-map", humanColors, "HostInputLock" );
        Network::ClientGameSession client( *clientTransport, "input-lock-map", "RemoteInputLock", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24723 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor ) {
            return false;
        }

        host.beginTurn();
        if ( !client.submitLiveMove( remoteMove.orders.front() ) ) {
            return false;
        }
        for ( int i = 0; i < 8; ++i ) {
            host.process();
        }

        bool lockObserved = false;
        bool inputStopAllowed = true;
        bool truncated = false;
        const Network::HostGameSession::LiveMoveAnimator animator = [&]( const PlayerColor color, const PlayerOrder & order ) {
            if ( color == remoteColor ) {
                lockObserved = Game::isNetworkLiveMoveInputLocked();
                inputStopAllowed = Game::shouldStopHeroMovementOnInput();
            }

            TurnOrders orders;
            orders.color = color;
            orders.orders.push_back( order );
            if ( color == remoteColor && order.type == OrderType::MoveHero && Game::shouldStopHeroMovementOnInput() && !order.path.empty() ) {
                PlayerOrder partial = order;
                const auto first = order.path.begin();
                partial.path.assign( first, std::next( first ) );
                partial.tileIndex = partial.path.back().GetIndex();
                partial.destinationObjectType = currentWorld.getTile( partial.tileIndex ).getMainObjectType();
                partial.destinationObjectOwner = currentWorld.ColorCapturedObject( partial.tileIndex );
                orders.orders.front() = std::move( partial );
                truncated = true;
            }

            TurnResolutionResult result;
            Game::ResolveTurnOrders( orders, result, false );
        };

        const bool processed = host.processPendingLiveMove( animator );
        const Heroes * movedHero = currentWorld.GetHeroes( remoteHeroId );
        const bool reachedDestination = movedHero != nullptr && movedHero->GetIndex() == remoteDestination && remoteDestination != remoteStart;
        const bool lockCleared = !Game::isNetworkLiveMoveInputLocked();

        const bool previousPreview = Game::isNetworkPreviewMode();
        const bool previousLock = Game::isNetworkLiveMoveInputLocked();
        Game::setNetworkPreviewMode( false );
        Game::setNetworkLiveMoveInputLocked( true );
        const bool lockedRejectsStop = !Game::shouldStopHeroMovementOnInput();
        Game::setNetworkLiveMoveInputLocked( false );
        const bool unlockedAllowsStop = Game::shouldStopHeroMovementOnInput();
        Game::setNetworkPreviewMode( true );
        const bool previewRejectsStop = !Game::shouldStopHeroMovementOnInput();
        Game::setNetworkPreviewMode( previousPreview );
        Game::setNetworkLiveMoveInputLocked( previousLock );

        client.shutdown();
        host.shutdown();
        return processed && lockObserved && !inputStopAllowed && !truncated && reachedDestination && lockCleared && lockedRejectsStop && unlockedAllowsStop
               && previewRejectsStop;
    }

    bool testNetworkModalDecisionPump( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        conf.setBattleAutoResolve( true );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }
        hostHero->GetPath().Reset();
        hostHero->SetMove( false );
        remoteHero->GetPath().Reset();
        remoteHero->SetMove( false );
        hostHero->Move2Dest( runStart + 4 );
        remoteHero->Move2Dest( runStart );
        const int32_t targetTile = runStart + 1;
        Maps::Tile & chestTile = currentWorld.getTile( targetTile );
        chestTile.getMainObjectPart() = Maps::ObjectPart( Maps::OBJECT_LAYER, 424242U, MP2::OBJ_ICN_TYPE_OBJNRSRC, 19 );
        chestTile.setMainObjectType( MP2::OBJ_TREASURE_CHEST );
        chestTile.metadata()[0] = Artifact::UNKNOWN;
        chestTile.metadata()[1] = 1500;
        currentWorld.ClearFog( hostColor );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();

        TurnOrders remoteMove;
        remoteMove.color = remoteColor;
        if ( !collectHeroMoveOrder( remoteMove, *remoteHero, targetTile ) || remoteMove.orders.size() != 1 ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "modal-decision-map", humanColors, "HostModalDecision" );
        Network::ClientGameSession client( *clientTransport, "modal-decision-map", "RemoteModalDecision", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24724 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor ) {
            return false;
        }

        Kingdom & remoteKingdom = currentWorld.GetKingdom( remoteColor );
        const int32_t baseWood = remoteKingdom.GetFunds().wood;
        const int32_t baseGold = remoteKingdom.GetFunds().gold;
        host.beginTurn();

        TurnOrders clientPreviewOrders;
        clientPreviewOrders.color = remoteColor;
        setActiveOrderCollection( &clientPreviewOrders );

        bool decisionRequested = false;
        ResolutionPromptType requestedType = ResolutionPromptType::TextButtons;
        Game::setNetworkDecisionProvider( [&]( const ResolutionPrompt & prompt ) {
            decisionRequested = true;
            requestedType = prompt.type;
            DecisionOrder decision;
            decision.type = DecisionType::ButtonChoice;
            decision.value = Dialog::YES;
            return std::vector<DecisionOrder>{ decision };
        } );
        struct DecisionProviderRestorer
        {
            ~DecisionProviderRestorer()
            {
                Game::setNetworkDecisionProvider( {} );
            }
        };
        const DecisionProviderRestorer decisionProviderRestorer;

        int waitTicks = 0;
        host.setWaitUiCallback( [&]( const std::string & ) -> bool {
            for ( int i = 0; i < 8; ++i ) {
                Game::processNetworkEventsDuringModalUi( true );
            }
            return ++waitTicks < 200;
        } );

        if ( !client.submitLiveMove( remoteMove.orders.front() ) ) {
            setActiveOrderCollection( nullptr );
            client.shutdown();
            host.shutdown();
            return false;
        }
        for ( int i = 0; i < 8; ++i ) {
            host.process();
        }
        Game::setActiveNetworkSessionsForTests( nullptr, &client );
        const bool processed = host.processPendingLiveMove();
        for ( int i = 0; i < 8; ++i ) {
            Game::processNetworkEventsDuringModalUi( true );
        }
        Game::setActiveNetworkSessionsForTests( nullptr, nullptr );

        const bool promptCompleted
            = activeOrderCollection() == &clientPreviewOrders && clientPreviewOrders.orders.empty()
              && remoteKingdom.GetFunds().wood == baseWood && remoteKingdom.GetFunds().gold == baseGold + 1500;
        setActiveOrderCollection( nullptr );

        client.shutdown();
        host.shutdown();
        return processed && decisionRequested && requestedType == ResolutionPromptType::SelectGoldOrExp && promptCompleted;
    }

    bool testNetworkClientPromptPreviewPreserved( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        const PlayerColor remoteColor = humanColors[1];
        Kingdom & remoteKingdom = currentWorld.GetKingdom( remoteColor );
        remoteKingdom.AddFundsResource( Funds( Resource::WOOD, 10 ) );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "prompt-preview-map", humanColors, "HostPromptPreview" );
        Network::ClientGameSession client( *clientTransport, "prompt-preview-map", "RemotePromptPreview", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24726 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor ) {
            return false;
        }

        const std::vector<uint8_t> cleanHostState = Game::SerializeWorldState();
        const int32_t baseWood = remoteKingdom.GetFunds().wood;
        const int32_t baseGold = remoteKingdom.GetFunds().gold;
        if ( cleanHostState.empty() ) {
            return false;
        }

        TurnOrders clientPreviewOrders;
        clientPreviewOrders.color = remoteColor;
        setActiveOrderCollection( &clientPreviewOrders );
        const bool traded = executeMarketplaceTrade( remoteKingdom, Resource::WOOD, Resource::GOLD, 1, 7 );
        const bool previewApplied = traded && clientPreviewOrders.orders.size() == 1 && remoteKingdom.GetFunds().wood == baseWood - 1
                                    && remoteKingdom.GetFunds().gold == baseGold + 7;
        const bool promptStateApplied = previewApplied && client.applyResolutionPromptWorldState( cleanHostState );
        const bool previewPreserved = promptStateApplied && activeOrderCollection() == &clientPreviewOrders
                                      && clientPreviewOrders.orders.size() == 1 && remoteKingdom.GetFunds().wood == baseWood - 1
                                      && remoteKingdom.GetFunds().gold == baseGold + 7;

        setActiveOrderCollection( nullptr );
        client.shutdown();
        host.shutdown();
        return previewPreserved;
    }

    bool testNetworkModalInteractiveBattleDeferred( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        conf.setBattleAutoResolve( false );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }
        hostHero->GetPath().Reset();
        hostHero->SetMove( false );
        remoteHero->GetPath().Reset();
        remoteHero->SetMove( false );
        hostHero->Move2Dest( runStart + 1 );
        remoteHero->Move2Dest( runStart );
        hostHero->GetArmy().Clean();
        hostHero->GetArmy().JoinTroop( Monster( Monster::PEASANT ), 5, false );
        remoteHero->GetArmy().Clean();
        remoteHero->GetArmy().JoinTroop( Monster( Monster::ARCHER ), 5, false );
        currentWorld.ClearFog( hostColor );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();

        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        if ( !collectHeroActionOrder( remoteOrders, *remoteHero, OrderType::DefaultHeroAction, hostHero->GetIndex() ) ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "modal-battle-map", humanColors, "HostModalBattle" );
        Network::ClientGameSession client( *clientTransport, "modal-battle-map", "RemoteModalBattle", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24725 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor || !client.submitOrders( remoteOrders ) ) {
            return false;
        }

        host.beginTurn();
        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        TurnOrders clientModalOrders;
        clientModalOrders.color = remoteColor;
        setActiveOrderCollection( &clientModalOrders );

        bool sawBattlePendingDuringModal = false;
        bool startConsumedAfterModal = false;
        bool sentRetreat = false;
        bool modalClosed = false;
        int modalPumps = 0;
        host.setWaitUiCallback( [&]( const std::string & ) -> bool {
            if ( !modalClosed ) {
                for ( int i = 0; i < 2; ++i ) {
                    Game::processNetworkEventsDuringModalUi( true );
                }
                if ( client.isInteractiveBattleActive() ) {
                    sawBattlePendingDuringModal = true;
                }
                if ( ++modalPumps >= 4 ) {
                    setActiveOrderCollection( nullptr );
                    modalClosed = true;
                }
                return true;
            }

            for ( int i = 0; i < 8 && ( !startConsumedAfterModal || !sentRetreat ); ++i ) {
                client.process();
                Network::PendingInteractiveBattle start;
                if ( !startConsumedAfterModal && client.takePendingInteractiveBattle( start ) ) {
                    startConsumedAfterModal = true;
                }
                Network::PendingInteractiveBattleTurn turn;
                if ( !sentRetreat && client.takePendingInteractiveBattleTurn( turn ) ) {
                    Battle::CommandBatch batch;
                    batch.turnNumber = turn.turnNumber;
                    batch.unitUid = turn.unitUid;
                    batch.commands.emplace_back( Battle::Command::RETREAT );
                    sentRetreat = client.submitBattleTurnResponse( turn.battleId, batch );
                }
            }
            return true;
        } );

        Game::setActiveNetworkSessionsForTests( nullptr, &client );
        std::vector<TurnResolutionResult> results;
        const bool resolved = host.resolveTurn( results, false, false ) && results.size() == 2;
        Game::setActiveNetworkSessionsForTests( nullptr, nullptr );
        bool retreatRecorded = false;
        for ( const TurnResolutionResult & result : results ) {
            for ( const ResolvedBattle & battle : result.battles ) {
                if ( ( battle.result.attacker & Battle::RESULT_RETREAT ) != 0 ) {
                    retreatRecorded = true;
                }
            }
        }

        setActiveOrderCollection( nullptr );
        client.shutdown();
        host.shutdown();
        return resolved && sawBattlePendingDuringModal && startConsumedAfterModal && sentRetreat && retreatRecorded;
    }

    bool testNetworkLiveMove( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        Heroes * hostHero = findHeroForColor( humanColors[0] );
        Heroes * clientHero = findHeroForColor( humanColors[1] );
        if ( runStart < 0 || hostHero == nullptr || clientHero == nullptr ) {
            return false;
        }
        const int32_t hostHeroId = hostHero->GetID();
        const int32_t clientHeroId = clientHero->GetID();
        relocateHeroesToOpenRun( *hostHero, *clientHero, runStart );
        const int32_t hostStart = hostHero->GetIndex();
        const int32_t clientStart = clientHero->GetIndex();

        TurnOrders hostOrders;
        hostOrders.color = humanColors[0];
        TurnOrders clientOrders;
        clientOrders.color = humanColors[1];
        int32_t hostDest = -1;
        int32_t clientDest = -1;
        if ( !makeOrderFromCandidates( hostOrders, *hostHero, { runStart, runStart + 1 }, hostDest )
             || !makeOrderFromCandidates( clientOrders, *clientHero, { runStart + 4, runStart + 3 }, clientDest ) ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }
        Network::HostLobby host( std::move( hostTransport ), "live-move-map", "HostLive", humanColors );
        Network::ClientLobby client( std::move( clientTransport ), std::string(), "ClientLive", std::vector<PlayerColor>() );
        const Network::Endpoint endpoint{ "127.0.0.1", 24686 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !client.setLocalReady( true ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allClientsReady(); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allClientsReady() || !host.startGame() ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.isReadyToStart(); ++i ) {
            client.process();
        }
        if ( !client.isReadyToStart() || client.localColor() != humanColors[1] ) {
            return false;
        }

        host.gameSession().beginTurn();
        if ( !host.gameSession().submitLocalLiveMove( hostOrders.orders.front() )
             || !client.gameSession().submitLiveMove( clientOrders.orders.front() ) || !client.gameSession().hasPendingLocalLiveMove() ) {
            return false;
        }
        host.process();

        // Only one live action is resolved per host tick; the other waits.
        int hostAnimatorCalls = 0;
        const Network::HostGameSession::LiveMoveAnimator testAnimator = [&hostAnimatorCalls]( const PlayerColor color, const PlayerOrder & order ) {
            ++hostAnimatorCalls;
            TurnOrders orders;
            orders.color = color;
            orders.orders.push_back( order );
            TurnResolutionResult result;
            Game::ResolveTurnOrders( orders, result, false );
        };
        if ( !host.gameSession().processPendingLiveMove( testAnimator ) || hostAnimatorCalls != 1 ) {
            return false;
        }
        Heroes * hostHeroAfterFirst = currentWorld.GetHeroes( hostHeroId );
        Heroes * clientHeroAfterFirst = currentWorld.GetHeroes( clientHeroId );
        if ( hostHeroAfterFirst == nullptr || clientHeroAfterFirst == nullptr || hostHeroAfterFirst->GetIndex() != hostDest
             || clientHeroAfterFirst->GetIndex() != clientStart ) {
            return false;
        }
        for ( int i = 0; i < 4; ++i ) {
            client.process();
        }
        TurnOrders pendingLiveMove;
        if ( !client.gameSession().takePendingLiveMove( pendingLiveMove ) || pendingLiveMove.color != humanColors[0]
             || pendingLiveMove.orders.size() != 1 || pendingLiveMove.orders.front().type != OrderType::MoveHero
             || client.gameSession().worldStateUpdates() != 1 ) {
            return false;
        }
        client.gameSession().applyDeferredWorldStates();
        if ( client.gameSession().worldStateUpdates() != 2 ) {
            return false;
        }

        const int hostAnimatorCallsBeforeRemote = hostAnimatorCalls;
        if ( !host.gameSession().processPendingLiveMove( testAnimator ) || hostAnimatorCalls != hostAnimatorCallsBeforeRemote + 1 ) {
            return false;
        }
        Heroes * hostHeroAfterSecond = currentWorld.GetHeroes( hostHeroId );
        Heroes * clientHeroAfterSecond = currentWorld.GetHeroes( clientHeroId );
        if ( hostHeroAfterSecond == nullptr || clientHeroAfterSecond == nullptr || hostHeroAfterSecond->GetIndex() != hostDest
             || clientHeroAfterSecond->GetIndex() != clientDest ) {
            return false;
        }
        for ( int i = 0; i < 4; ++i ) {
            client.process();
        }
        if ( client.gameSession().hasPendingLocalLiveMove() ) {
            return false;
        }

        // End-of-turn resolution must preserve already executed live moves.
        TurnOrders emptyHostOrders;
        emptyHostOrders.color = humanColors[0];
        TurnOrders emptyClientOrders;
        emptyClientOrders.color = humanColors[1];
        if ( !host.gameSession().submitLocalOrders( emptyHostOrders ) || !client.gameSession().submitOrders( emptyClientOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.gameSession().allOrdersReady(); ++i ) {
            host.process();
        }
        std::vector<TurnResolutionResult> results;
        if ( !host.gameSession().allOrdersReady() || !host.gameSession().resolveTurn( results, false, false ) || results.size() != 2 ) {
            return false;
        }
        hostHero = currentWorld.GetHeroes( hostHeroId );
        clientHero = currentWorld.GetHeroes( clientHeroId );
        if ( hostHero == nullptr || clientHero == nullptr || hostHero->GetIndex() != hostDest || clientHero->GetIndex() != clientDest
             || hostStart == hostDest || clientStart == clientDest ) {
            return false;
        }

        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkLiveMoveWithPendingOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.empty() ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        const PlayerColor hostColor = humanColors[0];
        Kingdom & kingdom = currentWorld.GetKingdom( hostColor );
        kingdom.AddFundsResource( Funds( 100000, 100000, 100000, 100000, 100000, 100000, 100000 ) );

        Network::LoopbackNetwork network;
        auto transport = network.createTransport();
        if ( !transport ) {
            return false;
        }

        Network::HostGameSession host( *transport, "pending-live-map", humanColors );
        host.beginTurn();

        TurnOrders liveOrders;
        bool created = false;
        int32_t heroId = -1;
        int32_t destination = -1;

        for ( Castle * castle : kingdom.GetCastles() ) {
            if ( castle == nullptr || currentWorld.GetHero( *castle ) != nullptr ) {
                continue;
            }

            Heroes * candidate = currentWorld.GetHeroForHire( Race::NONE );
            if ( candidate == nullptr ) {
                continue;
            }

            TurnOrders recruitOrders;
            recruitOrders.color = hostColor;
            setActiveOrderCollection( &recruitOrders );
            Heroes * recruited = castle->RecruitHero( candidate );
            setActiveOrderCollection( nullptr );
            if ( recruited == nullptr || recruitOrders.orders.empty() || recruitOrders.orders.front().type != OrderType::RecruitCastleHero ) {
                continue;
            }

            TurnOrders moveOrders;
            moveOrders.color = hostColor;
            const fheroes2::Point heroCenter = recruited->GetCenter();
            const int32_t mapWidth = currentWorld.w();
            const int32_t mapHeight = currentWorld.h();
            for ( int32_t radius = 1; radius <= 12 && destination < 0; ++radius ) {
                for ( int32_t dy = -radius; dy <= radius && destination < 0; ++dy ) {
                    for ( int32_t dx = -radius; dx <= radius && destination < 0; ++dx ) {
                        if ( std::abs( dx ) != radius && std::abs( dy ) != radius ) {
                            continue;
                        }
                        const int32_t tx = heroCenter.x + dx;
                        const int32_t ty = heroCenter.y + dy;
                        if ( tx < 0 || ty < 0 || tx >= mapWidth || ty >= mapHeight ) {
                            continue;
                        }
                        const int32_t candidateIndex = ty * mapWidth + tx;
                        if ( !isSafeTile( candidateIndex ) ) {
                            continue;
                        }
                        TurnOrders candidateOrders;
                        candidateOrders.color = hostColor;
                        if ( collectHeroMoveOrder( candidateOrders, *recruited, candidateIndex )
                             && orderIsSafe( *recruited, candidateOrders.orders.front() ) ) {
                            moveOrders = std::move( candidateOrders );
                            destination = candidateIndex;
                        }
                    }
                }
            }
            if ( destination < 0 || moveOrders.orders.empty() ) {
                continue;
            }

            heroId = recruited->GetID();
            liveOrders = std::move( recruitOrders );
            liveOrders.orders.push_back( moveOrders.orders.front() );
            created = true;
            break;
        }

        if ( !created || heroId < 0 || destination < 0 || !host.submitLocalLiveMove( liveOrders ) ) {
            return false;
        }

        // The authoritative turn-start snapshot does not contain the recruited
        // hero yet. Processing must apply the preceding non-move orders before
        // validating the live move instead of resetting the client view.
        if ( !host.processPendingLiveMove() ) {
            return false;
        }

        const Heroes * movedHero = currentWorld.GetHeroes( heroId );
        return movedHero != nullptr && movedHero->isActive() && movedHero->GetIndex() == destination;
    }

    bool testNetworkMoveSync( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        Heroes * hostHero = findHeroForColor( humanColors[0] );
        Heroes * clientHero = findHeroForColor( humanColors[1] );
        if ( runStart < 0 || hostHero == nullptr || clientHero == nullptr ) {
            return false;
        }
        const int32_t hostHeroId = hostHero->GetID();
        const int32_t clientHeroId = clientHero->GetID();
        relocateHeroesToOpenRun( *hostHero, *clientHero, runStart );
        const int32_t hostStart = hostHero->GetIndex();
        const int32_t clientStart = clientHero->GetIndex();

        TurnOrders hostOrders;
        hostOrders.color = humanColors[0];
        TurnOrders clientOrders;
        clientOrders.color = humanColors[1];
        int32_t hostDest = -1;
        int32_t clientDest = -1;
        if ( !makeOrderFromCandidates( hostOrders, *hostHero, { runStart, runStart + 1 }, hostDest )
             || !makeOrderFromCandidates( clientOrders, *clientHero, { runStart + 4, runStart + 3 }, clientDest ) ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }
        Network::HostLobby host( std::move( hostTransport ), "move-map", "HostMove", humanColors );
        Network::ClientLobby client( std::move( clientTransport ), std::string(), "ClientMove", std::vector<PlayerColor>() );
        const Network::Endpoint endpoint{ "127.0.0.1", 24685 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !client.setLocalReady( true ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allClientsReady(); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allClientsReady() || !host.startGame() ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.isReadyToStart(); ++i ) {
            client.process();
        }
        if ( !client.isReadyToStart() || client.localColor() != humanColors[1] ) {
            return false;
        }

        host.gameSession().beginTurn();
        if ( !host.gameSession().submitLocalOrders( hostOrders ) || !client.gameSession().submitOrders( clientOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.gameSession().allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.gameSession().allOrdersReady() ) {
            return false;
        }

        std::vector<TurnResolutionResult> results;
        if ( !host.gameSession().resolveTurn( results, false, false ) || results.size() != 2 ) {
            return false;
        }

        Heroes * hostHeroAfter = currentWorld.GetHeroes( hostHeroId );
        Heroes * clientHeroAfter = currentWorld.GetHeroes( clientHeroId );
        if ( hostHeroAfter == nullptr || clientHeroAfter == nullptr || hostHeroAfter->GetIndex() == hostStart
             || clientHeroAfter->GetIndex() == clientStart || hostHeroAfter->GetIndex() != hostDest || clientHeroAfter->GetIndex() != clientDest ) {
            std::cerr << "move fail: host " << hostStart << "->" << ( hostHeroAfter ? hostHeroAfter->GetIndex() : -1 ) << " dest=" << hostDest
                      << " client " << clientStart << "->" << ( clientHeroAfter ? clientHeroAfter->GetIndex() : -1 ) << " dest=" << clientDest << std::endl;
            return false;
        }

        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkFogLiveMove( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        Heroes * hostHero = findHeroForColor( humanColors[0] );
        if ( hostHero == nullptr ) {
            return false;
        }

        const int32_t heroId = hostHero->GetID();
        TurnOrders hostOrders;
        hostOrders.color = humanColors[0];
        int32_t destination = -1;
        size_t bestPathLength = 0;
        const int32_t tilesCount = static_cast<int32_t>( currentWorld.getSize() );
        for ( int32_t index = 0; index < tilesCount; ++index ) {
            if ( currentWorld.getTile( index ).isFog( humanColors[0] ) ) {
                continue;
            }

            TurnOrders candidate;
            candidate.color = humanColors[0];
            if ( collectHeroMoveOrder( candidate, *hostHero, index ) ) {
                const PlayerOrder * order = candidate.findHeroMove( heroId );
                if ( order == nullptr || Route::calculatePathPenalty( order->path ) > hostHero->GetMovePoints() ) {
                    continue;
                }
                if ( order->path.size() > bestPathLength ) {
                    bestPathLength = order->path.size();
                    destination = index;
                    hostOrders = std::move( candidate );
                }
            }
        }
        if ( destination < 0 || bestPathLength == 0 ) {
            return false;
        }

        int32_t fogTilesBefore = 0;
        for ( int32_t index = 0; index < tilesCount; ++index ) {
            if ( currentWorld.getTile( index ).isFog( humanColors[0] ) ) {
                ++fogTilesBefore;
            }
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }
        Network::HostLobby host( std::move( hostTransport ), "fog-move-map", "HostFog", humanColors );
        Network::ClientLobby client( std::move( clientTransport ), std::string(), "ClientFog", std::vector<PlayerColor>() );
        const Network::Endpoint endpoint{ "127.0.0.1", 24687 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !client.setLocalReady( true ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allClientsReady(); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allClientsReady() || !host.startGame() ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.isReadyToStart(); ++i ) {
            client.process();
        }
        if ( !client.isReadyToStart() ) {
            return false;
        }

        host.gameSession().beginTurn();
        if ( !host.gameSession().submitLocalLiveMove( hostOrders.orders.front() ) ) {
            return false;
        }

        const auto startTime = std::chrono::steady_clock::now();
        if ( !host.gameSession().processPendingLiveMove() ) {
            return false;
        }
        const Heroes * movedHero = currentWorld.GetHeroes( heroId );
        if ( movedHero == nullptr || movedHero->GetIndex() != destination ) {
            return false;
        }

        int32_t fogTilesAfter = 0;
        for ( int32_t index = 0; index < tilesCount; ++index ) {
            if ( currentWorld.getTile( index ).isFog( humanColors[0] ) ) {
                ++fogTilesAfter;
            }
        }
        if ( fogTilesAfter >= fogTilesBefore ) {
            return false;
        }

        for ( int i = 0; i < 4; ++i ) {
            client.process();
            client.gameSession().applyDeferredWorldStates();
        }
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - startTime ).count();
        if ( client.gameSession().worldStateUpdates() < 2 || elapsedMs > 2000 ) {
            return false;
        }

        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkHiddenLiveMove( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        const PlayerColorsSet hostVisibility = Players::GetPlayerFriends( humanColors[0] );
        const PlayerColorsSet clientVisibility = Players::GetPlayerFriends( humanColors[1] );
        Heroes * clientHero = findHeroForColor( humanColors[1] );
        if ( clientHero == nullptr ) {
            return false;
        }

        const int32_t hiddenRun = findHiddenOpenRun( hostVisibility );
        if ( hiddenRun < 0 ) {
            return false;
        }

        const int32_t heroId = clientHero->GetID();
        clientHero->GetPath().Reset();
        clientHero->SetMove( false );
        clientHero->Move2Dest( hiddenRun + 2 );
        currentWorld.resetPathfinder();
        currentWorld.ClearFog( humanColors[1] );

        TurnOrders clientOrders;
        clientOrders.color = humanColors[1];
        int32_t destination = -1;
        if ( !makeOrderFromCandidates( clientOrders, *clientHero, { hiddenRun + 3, hiddenRun + 1 }, destination ) ) {
            return false;
        }

        const PlayerOrder order = clientOrders.orders.front();
        if ( isHeroMoveVisibleForColors( *clientHero, order, hostVisibility )
             || !isHeroMoveVisibleForColors( *clientHero, order, clientVisibility ) ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }
        Network::HostLobby host( std::move( hostTransport ), "hidden-live-move-map", "HostHidden", humanColors );
        Network::ClientLobby client( std::move( clientTransport ), std::string(), "ClientHidden", std::vector<PlayerColor>() );
        const Network::Endpoint endpoint{ "127.0.0.1", 24688 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !client.setLocalReady( true ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allClientsReady(); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allClientsReady() || !host.startGame() ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.isReadyToStart(); ++i ) {
            client.process();
        }
        if ( !client.isReadyToStart() || client.localColor() != humanColors[1] ) {
            return false;
        }

        host.gameSession().beginTurn();
        if ( !client.gameSession().submitLiveMove( order ) ) {
            return false;
        }
        host.process();

        int hostAnimatorCalls = 0;
        const Network::HostGameSession::LiveMoveAnimator hostAnimator = [&hostAnimatorCalls]( const PlayerColor color, const PlayerOrder & moveOrder ) {
            ++hostAnimatorCalls;
            TurnOrders orders;
            orders.color = color;
            orders.orders.push_back( moveOrder );
            TurnResolutionResult result;
            Game::ResolveTurnOrders( orders, result, false );
        };

        const auto startTime = std::chrono::steady_clock::now();
        if ( !host.gameSession().processPendingLiveMove( hostAnimator ) || hostAnimatorCalls != 0 ) {
            return false;
        }
        const int64_t elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - startTime ).count();
        const Heroes * movedHero = currentWorld.GetHeroes( heroId );
        if ( movedHero == nullptr || movedHero->GetIndex() != destination || elapsedMs > 2000 ) {
            return false;
        }

        for ( int i = 0; i < 4; ++i ) {
            client.process();
        }
        TurnOrders pendingLiveMove;
        if ( !client.gameSession().takePendingLiveMove( pendingLiveMove ) || pendingLiveMove.color != humanColors[1]
             || pendingLiveMove.orders.size() != 1 || pendingLiveMove.orders.front().type != OrderType::MoveHero
             || client.gameSession().worldStateUpdates() != 1 ) {
            return false;
        }
        if ( !client.gameSession().applyNextDeferredWorldState() || client.gameSession().worldStateUpdates() != 2 ) {
            return false;
        }

        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testAiFogMovementVisibility( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.empty() ) {
            return false;
        }

        World & currentWorld = World::Get();
        PlayerColorsSet humanAllianceColors = 0;
        for ( const PlayerColor color : humanColors ) {
            humanAllianceColors |= Players::GetPlayerFriends( color );
        }

        Heroes * aiHero = findHeroForColor( humanColors[0] );
        if ( aiHero == nullptr ) {
            return false;
        }

        const int32_t hiddenRun = findHiddenOpenRun( humanAllianceColors );
        if ( hiddenRun < 0 ) {
            return false;
        }

        aiHero->GetPath().Reset();
        aiHero->SetMove( false );
        aiHero->Move2Dest( hiddenRun + 2 );
        currentWorld.resetPathfinder();

        const int previousAiSpeed = Settings::Get().AIMoveSpeed();
        Settings::Get().SetAIMoveSpeed( 5 );
        const bool hiddenFromHumans = !AI::isHeroMovementVisibleToHumans( *aiHero );

        for ( const PlayerColor color : humanColors ) {
            Maps::ClearFog( aiHero->GetIndex(), 3, color );
        }
        const bool visibleToHumans = AI::isHeroMovementVisibleToHumans( *aiHero );
        Settings::Get().SetAIMoveSpeed( previousAiSpeed );

        return hiddenFromHumans && visibleToHumans;
    }

    bool testNetworkMultiplayerLobby( const std::string & mapPath )
    {
        bool foundMultiPlayerMap = false;
        for ( const Maps::FileInfo & info : Maps::getAllMapFileInfos( 0 ) ) {
            if ( Color::Count( info.colorsAvailableForHumans & info.kingdomColors ) >= 3 ) {
                foundMultiPlayerMap = true;
                break;
            }
        }
        if ( !foundMultiPlayerMap ) {
            return false;
        }

        std::vector<PlayerColor> initialHumanColors;
        if ( !loadMapFixture( mapPath, initialHumanColors ) || initialHumanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        Settings & conf = Settings::Get();
        Maps::FileInfo & mapInfo = conf.getCurrentMapInfo();
        Players & players = conf.GetPlayers();

        PlayerColor addedHumanColor = PlayerColor::NONE;
        for ( const PlayerColor color : PlayerColorsVector( Color::allPlayerColors() ) ) {
            if ( Players::Get( color ) == nullptr ) {
                addedHumanColor = color;
                break;
            }
        }
        if ( addedHumanColor == PlayerColor::NONE ) {
            return false;
        }

        Player * addedPlayer = new Player( addedHumanColor );
        addedPlayer->SetRace( Race::KNGT );
        addedPlayer->SetControl( CONTROL_AI );
        addedPlayer->SetFriends( static_cast<PlayerColorsSet>( addedHumanColor ) );
        addedPlayer->SetPlay( true );
        players.push_back( addedPlayer );
        Players::Set( addedHumanColor, addedPlayer );
        mapInfo.kingdomColors |= addedHumanColor;
        mapInfo.colorsAvailableForHumans |= addedHumanColor;
        mapInfo.colorsAvailableForComp |= addedHumanColor;

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto client1Transport = network.createTransport();
        auto client2Transport = network.createTransport();
        auto extraTransport = network.createTransport();
        if ( !hostTransport || !client1Transport || !client2Transport || !extraTransport ) {
            return false;
        }

        Network::HostLobby host( std::move( hostTransport ), "multi-lobby-map", "HostMulti", initialHumanColors );
        if ( host.slots().size() != 3 ) {
            return false;
        }

        const PlayerColor hostColor = initialHumanColors[0];
        const PlayerColor firstClientColor = initialHumanColors[1];

        // Configure a third human slot and two teams before anyone joins.
        if ( !host.setHumanSlot( addedHumanColor, true ) || !host.setTeam( hostColor, 1 ) || !host.setTeam( firstClientColor, 1 )
             || !host.setTeam( addedHumanColor, 2 ) ) {
            return false;
        }

        // All players on one team must be rejected.
        if ( host.setTeam( addedHumanColor, 1 ) || host.teamOf( addedHumanColor ) != 2 ) {
            return false;
        }

        std::vector<PlayerColor> expectedHumanColors{ hostColor, firstClientColor, addedHumanColor };
        std::sort( expectedHumanColors.begin(), expectedHumanColors.end() );
        const std::vector<Network::LobbySlot> configuredSlots = host.slots();
        bool sawHostSlot = false;
        bool sawFirstClientSlot = false;
        bool sawAddedHumanSlot = false;
        for ( const Network::LobbySlot & slot : configuredSlots ) {
            if ( slot.color == hostColor && slot.human && slot.local && slot.team == 1 ) {
                sawHostSlot = true;
            }
            else if ( slot.color == firstClientColor && slot.human && slot.team == 1 ) {
                sawFirstClientSlot = true;
            }
            else if ( slot.color == addedHumanColor && slot.human && slot.team == 2 ) {
                sawAddedHumanSlot = true;
            }
        }
        if ( !sawHostSlot || !sawFirstClientSlot || !sawAddedHumanSlot ) {
            return false;
        }
        if ( ( Players::Get( hostColor )->GetFriends() & firstClientColor ) == 0 || ( Players::Get( firstClientColor )->GetFriends() & hostColor ) == 0
             || ( Players::Get( hostColor )->GetFriends() & addedHumanColor ) != 0 ) {
            return false;
        }

        Network::ClientLobby client1( std::move( client1Transport ), std::string(), "Alice", std::vector<PlayerColor>() );
        Network::ClientLobby client2( std::move( client2Transport ), std::string(), "Bob", std::vector<PlayerColor>() );
        Network::ClientLobby extraClient( std::move( extraTransport ), std::string(), "Extra", std::vector<PlayerColor>() );

        const Network::Endpoint endpoint{ "127.0.0.1", 24689 };
        if ( !host.start( endpoint ) || !client1.connect( endpoint ) || !client2.connect( endpoint ) || !extraClient.connect( endpoint ) ) {
            return false;
        }

        for ( int i = 0; i < 24 && ( !host.allPlayersJoined() || !client1.isJoined() || !client2.isJoined() || !extraClient.isRejected() ); ++i ) {
            host.process();
            client1.process();
            client2.process();
            extraClient.process();
        }

        if ( !host.allPlayersJoined() || !client1.isJoined() || !client2.isJoined() || !extraClient.isRejected()
             || extraClient.rejectionReason() != "lobby is full" || host.setHumanSlot( addedHumanColor, false ) ) {
            return false;
        }

        for ( int i = 0; i < 8 && ( !client1.hasLobbyState() || !client2.hasLobbyState() ); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( !client1.hasLobbyState() || !client2.hasLobbyState() || client1.lobbyState().hostName != "HostMulti"
             || client1.lobbyState().slots.size() != 3 || client1.localColor() != expectedHumanColors[1]
             || client2.localColor() != expectedHumanColors[2] ) {
            return false;
        }

        const uint32_t client1Slot = client1.playerSlot();
        const PlayerColor client1InitialColor = client1.localColor();
        const PlayerColor client2InitialColor = client2.localColor();

        // Host can swap connected players between map slots; lobby state
        // streams the new assignment so each client updates its local color.
        if ( !host.assignPlayerToColor( client1Slot, client2InitialColor ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( client1.localColor() != client2InitialColor || client2.localColor() != client1InitialColor ); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( client1.localColor() != client2InitialColor || client2.localColor() != client1InitialColor ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !client1.hasLobbyState() || client1.localColor() != client2InitialColor ); ++i ) {
            host.process();
            client1.process();
        }
        bool sawSwappedAssignment = false;
        for ( const Network::LobbySlotInfo & slot : client1.lobbyState().slots ) {
            if ( slot.color == static_cast<uint8_t>( client2InitialColor ) && slot.playerSlot == static_cast<int32_t>( client1Slot ) ) {
                sawSwappedAssignment = true;
            }
        }
        if ( !sawSwappedAssignment ) {
            return false;
        }

        if ( !host.assignPlayerToColor( client1Slot, client1InitialColor ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( client1.localColor() != client1InitialColor || client2.localColor() != client2InitialColor ); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( client1.localColor() != client1InitialColor || client2.localColor() != client2InitialColor ) {
            return false;
        }

        // Clients signal readiness; changing assignments resets readiness.
        if ( !client1.setLocalReady( true ) || !client2.setLocalReady( true ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && !host.allClientsReady(); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( !host.allClientsReady() ) {
            return false;
        }
        if ( !host.assignPlayerToColor( client1Slot, client2InitialColor ) ) {
            return false;
        }
        host.process();
        for ( int i = 0; i < 12 && ( client1.isLocalReady() || client2.isLocalReady() ); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( host.allClientsReady() || client1.isLocalReady() || client2.isLocalReady() ) {
            return false;
        }
        if ( !host.assignPlayerToColor( client1Slot, client1InitialColor ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( client1.localColor() != client1InitialColor || client2.localColor() != client2InitialColor ); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        bool sawSyncedTeam1 = false;
        bool sawSyncedTeam2 = false;
        for ( const Network::LobbySlotInfo & slot : client1.lobbyState().slots ) {
            if ( slot.color == static_cast<uint8_t>( hostColor ) && slot.team == 1 && slot.playerSlot == 0 ) {
                sawSyncedTeam1 = true;
            }
            if ( slot.color == static_cast<uint8_t>( addedHumanColor ) && slot.team == 2 ) {
                sawSyncedTeam2 = true;
            }
        }
        if ( !sawSyncedTeam1 || !sawSyncedTeam2 ) {
            return false;
        }

        // Host cannot start until connected players have signaled readiness.
        if ( !host.setTeam( firstClientColor, 2 ) || host.startGame() || host.isStarted() ) {
            return false;
        }
        if ( !client1.setLocalReady( true ) || !client2.setLocalReady( true ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && !host.allClientsReady(); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( !host.allClientsReady() || !host.startGame() || !host.isStarted() ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !client1.isGameStarted() || !client2.isGameStarted() ); ++i ) {
            client1.process();
            client2.process();
        }
        if ( !client1.isGameStarted() || !client2.isGameStarted() || !client1.isReadyToStart() || !client2.isReadyToStart()
             || client1.localColor() != expectedHumanColors[1] || client2.localColor() != expectedHumanColors[2] ) {
            return false;
        }
        if ( ( Players::Get( hostColor )->GetFriends() & firstClientColor ) != 0
             || ( Players::Get( firstClientColor )->GetFriends() & addedHumanColor ) == 0 ) {
            return false;
        }

        extraClient.shutdown();
        client2.shutdown();
        client1.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkSaveLoadLobby( const std::string & mapPath )
    {
        std::vector<PlayerColor> initialHumanColors;
        if ( !loadMapFixture( mapPath, initialHumanColors ) || initialHumanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        Settings & conf = Settings::Get();
        const bool previousPriceOfLoyaltySupport = conf.isPriceOfLoyaltySupported();
        conf.EnablePriceOfLoyaltySupport( true );
        struct PriceOfLoyaltySupportRestorer
        {
            bool previous;

            ~PriceOfLoyaltySupportRestorer()
            {
                Settings::Get().EnablePriceOfLoyaltySupport( previous );
            }
        };
        const PriceOfLoyaltySupportRestorer priceOfLoyaltySupportRestorer{ previousPriceOfLoyaltySupport };

        Maps::FileInfo & mapInfo = conf.getCurrentMapInfo();
        Players & players = conf.GetPlayers();

        PlayerColor addedHumanColor = PlayerColor::NONE;
        for ( const PlayerColor color : PlayerColorsVector( Color::allPlayerColors() ) ) {
            if ( Players::Get( color ) == nullptr ) {
                addedHumanColor = color;
                break;
            }
        }
        if ( addedHumanColor == PlayerColor::NONE ) {
            return false;
        }

        Player * addedPlayer = new Player( addedHumanColor );
        addedPlayer->SetRace( Race::KNGT );
        addedPlayer->SetControl( CONTROL_AI );
        addedPlayer->SetFriends( static_cast<PlayerColorsSet>( addedHumanColor ) );
        addedPlayer->SetPlay( true );
        players.push_back( addedPlayer );
        Players::Set( addedHumanColor, addedPlayer );
        mapInfo.kingdomColors |= addedHumanColor;
        mapInfo.colorsAvailableForHumans |= addedHumanColor;
        mapInfo.colorsAvailableForComp |= addedHumanColor;

        const PlayerColor hostColor = initialHumanColors[0];
        const PlayerColor alliedColor = initialHumanColors[1];

        Network::LoopbackNetwork network;
        auto sourceTransport = network.createTransport();
        if ( !sourceTransport ) {
            return false;
        }
        {
            Network::HostLobby sourceHost( std::move( sourceTransport ), "save-lobby-map", "HostSave", initialHumanColors );
            if ( sourceHost.slots().size() != 3 || !sourceHost.setHumanSlot( addedHumanColor, true ) || !sourceHost.setTeam( hostColor, 1 )
                 || !sourceHost.setTeam( alliedColor, 1 ) || !sourceHost.setTeam( addedHumanColor, 2 ) ) {
                return false;
            }
        }

        Funds funds;
        funds.gold = 4321;
        World::Get().GetKingdom( hostColor ).AddFundsResource( funds );
        const int32_t savedGold = World::Get().GetKingdom( hostColor ).GetFunds().gold;
        const uint32_t savedDay = World::Get().GetDay();
        const uint32_t savedWeek = World::Get().GetWeek();
        const uint32_t savedMonth = World::Get().GetMonth();

        const std::string savePath = "/tmp/fh2_network_save_test.savm";
        std::remove( savePath.c_str() );
        if ( Game::GetSaveFileExtension( Game::TYPE_NETWORK ) != ".savm" || !Game::Save( savePath ) ) {
            std::remove( savePath.c_str() );
            return false;
        }

        // Mutate the live world and player relationships to ensure loading
        // restores the saved state instead of keeping current values.
        Funds extraGold;
        extraGold.gold = 111;
        World::Get().GetKingdom( hostColor ).AddFundsResource( extraGold );
        Players::Get( hostColor )->SetFriends( static_cast<PlayerColorsSet>( hostColor ) );
        Players::SetPlayerControl( addedHumanColor, CONTROL_AI );

        const fheroes2::GameMode loadMode = Game::LoadNetworkSave( savePath );
        std::remove( savePath.c_str() );
        if ( loadMode != fheroes2::GameMode::START_GAME || !conf.LoadedGameVersion() || !conf.IsGameType( Game::TYPE_NETWORK ) ) {
            return false;
        }
        if ( World::Get().GetKingdom( hostColor ).GetFunds().gold != savedGold || World::Get().GetDay() != savedDay || World::Get().GetWeek() != savedWeek
             || World::Get().GetMonth() != savedMonth ) {
            return false;
        }

        std::vector<PlayerColor> expectedHumanColors{ hostColor, alliedColor, addedHumanColor };
        std::sort( expectedHumanColors.begin(), expectedHumanColors.end() );
        const std::vector<PlayerColor> loadedHumanColors = PlayerColorsVector( conf.GetPlayers().GetColors( CONTROL_HUMAN, true ) );
        if ( loadedHumanColors != expectedHumanColors || loadedHumanColors.size() != 3 ) {
            return false;
        }
        if ( ( Players::Get( hostColor )->GetFriends() & alliedColor ) == 0 || ( Players::Get( hostColor )->GetFriends() & addedHumanColor ) != 0 ) {
            return false;
        }

        auto hostTransport = network.createTransport();
        auto client1Transport = network.createTransport();
        auto client2Transport = network.createTransport();
        if ( !hostTransport || !client1Transport || !client2Transport ) {
            return false;
        }

        const std::string mapId = System::GetFileName( conf.getCurrentMapInfo().filename );
        Network::HostLobby host( std::move( hostTransport ), mapId, "HostReload", loadedHumanColors, true );
        const std::vector<Network::LobbySlot> loadedSlots = host.slots();
        uint32_t hostTeam = 0;
        uint32_t allyTeam = 0;
        uint32_t thirdTeam = 0;
        for ( const Network::LobbySlot & slot : loadedSlots ) {
            if ( slot.color == hostColor ) {
                hostTeam = slot.team;
            }
            else if ( slot.color == alliedColor ) {
                allyTeam = slot.team;
            }
            else if ( slot.color == addedHumanColor ) {
                thirdTeam = slot.team;
            }
        }
        if ( loadedSlots.size() != 3 || hostTeam == 0 || hostTeam != allyTeam || hostTeam == thirdTeam ) {
            return false;
        }

        Network::ClientLobby client1( std::move( client1Transport ), std::string(), "ReloadA", std::vector<PlayerColor>() );
        Network::ClientLobby client2( std::move( client2Transport ), std::string(), "ReloadB", std::vector<PlayerColor>() );
        const Network::Endpoint endpoint{ "127.0.0.1", 24692 };
        if ( !host.start( endpoint ) || !client1.connect( endpoint ) || !client2.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 20 && ( !host.allPlayersJoined() || !client1.isJoined() || !client2.isJoined() ); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( !host.allPlayersJoined() || !client1.setLocalReady( true ) || !client2.setLocalReady( true ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && !host.allClientsReady(); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( !host.allClientsReady() || !host.startGame() ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !client1.isReadyToStart() || !client2.isReadyToStart() ); ++i ) {
            client1.process();
            client2.process();
        }
        if ( !client1.isReadyToStart() || !client2.isReadyToStart() || client1.localColor() != expectedHumanColors[1]
             || client2.localColor() != expectedHumanColors[2] || World::Get().GetKingdom( hostColor ).GetFunds().gold != savedGold ) {
            return false;
        }

        client2.shutdown();
        client1.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkLobbyMapAfterConnect( const std::string & mapPath )
    {
        std::vector<PlayerColor> initialHumanColors;
        if ( !loadMapFixture( mapPath, initialHumanColors ) || initialHumanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        Settings & conf = Settings::Get();
        Maps::FileInfo & mapInfo = conf.getCurrentMapInfo();
        Players & players = conf.GetPlayers();

        PlayerColor addedHumanColor = PlayerColor::NONE;
        for ( const PlayerColor color : PlayerColorsVector( Color::allPlayerColors() ) ) {
            if ( Players::Get( color ) == nullptr ) {
                addedHumanColor = color;
                break;
            }
        }
        if ( addedHumanColor == PlayerColor::NONE ) {
            return false;
        }

        Player * addedPlayer = new Player( addedHumanColor );
        addedPlayer->SetRace( Race::KNGT );
        addedPlayer->SetControl( CONTROL_AI );
        addedPlayer->SetFriends( static_cast<PlayerColorsSet>( addedHumanColor ) );
        addedPlayer->SetPlay( true );
        players.push_back( addedPlayer );
        Players::Set( addedHumanColor, addedPlayer );
        mapInfo.kingdomColors |= addedHumanColor;
        mapInfo.colorsAvailableForHumans |= addedHumanColor;
        mapInfo.colorsAvailableForComp |= addedHumanColor;

        std::vector<PlayerColor> expectedHumanColors{ initialHumanColors[0], initialHumanColors[1], addedHumanColor };
        std::sort( expectedHumanColors.begin(), expectedHumanColors.end() );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto client1Transport = network.createTransport();
        auto client2Transport = network.createTransport();
        if ( !hostTransport || !client1Transport || !client2Transport ) {
            return false;
        }

        Network::HostLobby host( std::move( hostTransport ), std::string(), "HostLateMap", std::vector<PlayerColor>() );
        Network::ClientLobby client1( std::move( client1Transport ), std::string(), "LateA", std::vector<PlayerColor>() );
        Network::ClientLobby client2( std::move( client2Transport ), std::string(), "LateB", std::vector<PlayerColor>() );
        const Network::Endpoint endpoint{ "127.0.0.1", 24693 };
        if ( !host.start( endpoint ) || !client1.connect( endpoint ) || !client2.connect( endpoint ) ) {
            return false;
        }

        for ( int i = 0; i < 20 && ( !client1.isJoined() || !client2.isJoined() ); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( !client1.isJoined() || !client2.isJoined() || host.allPlayersJoined() || !host.slots().empty() || host.requiredHumanSlots() != 3 ) {
            return false;
        }
        for ( int i = 0; i < 8 && ( !client1.hasLobbyState() || !client2.hasLobbyState() ); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( !client1.hasLobbyState() || !client2.hasLobbyState() || client1.lobbyState().hostName != "HostLateMap"
             || !client1.lobbyState().mapId.empty() || client1.localColor() != PlayerColor::NONE ) {
            return false;
        }

        if ( !host.applyMapConfiguration( "late-map", expectedHumanColors, false ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && ( client1.localColor() == PlayerColor::NONE || client2.localColor() == PlayerColor::NONE ); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( client1.lobbyState().mapId != "late-map" || client1.localColor() != expectedHumanColors[1]
             || client2.localColor() != expectedHumanColors[2] || host.requiredHumanSlots() != 3 ) {
            return false;
        }
        if ( !host.allPlayersJoined() || !client1.setLocalReady( true ) || !client2.setLocalReady( true ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && !host.allClientsReady(); ++i ) {
            host.process();
            client1.process();
            client2.process();
        }
        if ( !host.allClientsReady() || !host.startGame() ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !client1.isReadyToStart() || !client2.isReadyToStart() ); ++i ) {
            client1.process();
            client2.process();
        }
        if ( !client1.isReadyToStart() || !client2.isReadyToStart() ) {
            return false;
        }

        client2.shutdown();
        client1.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkLobby( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        auto spectatorTransport = network.createTransport();
        auto badTransport = network.createTransport();
        if ( !hostTransport || !clientTransport || !spectatorTransport || !badTransport ) {
            return false;
        }

        Network::HostLobby host( std::move( hostTransport ), "test-map", "HostPlayer", humanColors );
        Network::ClientLobby client( std::move( clientTransport ), std::string(), "Alice", std::vector<PlayerColor>() );
        Network::ClientLobby spectator( std::move( spectatorTransport ), std::string(), "Watcher", std::vector<PlayerColor>(), true );
        Network::ClientLobby badClient( std::move( badTransport ), "wrong-map", "Bob", humanColors );

        const Network::Endpoint endpoint{ "127.0.0.1", 24681 };
        if ( !host.start( endpoint ) || !spectator.connect( endpoint ) ) {
            return false;
        }

        for ( int i = 0; i < 6 && !spectator.isJoined(); ++i ) {
            host.process();
            spectator.process();
        }
        if ( !spectator.isJoined() || host.allPlayersJoined() || host.startGame() || host.isStarted() ) {
            return false;
        }

        if ( !client.connect( endpoint ) || !badClient.connect( endpoint ) ) {
            return false;
        }

        for ( int i = 0; i < 12; ++i ) {
            host.process();
            client.process();
            spectator.process();
            badClient.process();
            if ( host.allPlayersJoined() && client.isJoined() && badClient.isRejected() ) {
                break;
            }
        }

        if ( host.mapId() != "test-map" || host.playerName() != "HostPlayer" || !host.allPlayersJoined() || host.isStarted() || !client.isJoined()
             || !badClient.isRejected() || badClient.rejectionReason() != "map mismatch" || client.playerSlot() != 1 || client.mapId() != "test-map"
             || client.localColor() != humanColors[1] || !client.hasLobbyState() || !spectator.isSpectator() || spectator.playerSlot() != 0
             || spectator.mapId() != "test-map" || spectator.localColor() != PlayerColor::NONE || !spectator.hasLobbyState()
             || client.connectionDiagnostics().path != Network::ConnectionPath::Direct || client.serviceStatus().state != Network::TransportServiceState::Unavailable
             || host.serviceStatus().state != Network::TransportServiceState::Unavailable || host.portMappingResult().mapped
             || !host.portMappingResult().error.empty() ) {
            return false;
        }
        if ( client.lobbyState().hostName != "HostPlayer" || client.lobbyState().slots.empty() ) {
            return false;
        }

        const std::vector<Network::LobbyPlayer> players = host.players();
        if ( players.size() != 3 ) {
            return false;
        }

        bool sawHost = false;
        bool sawClient = false;
        bool sawSpectator = false;
        for ( const Network::LobbyPlayer & player : players ) {
            if ( player.name == "HostPlayer" && player.slot == 0 && player.color == humanColors[0] && player.local && !player.spectator ) {
                sawHost = true;
            }
            else if ( player.name == "Alice" && player.slot == 1 && player.color == humanColors[1] && !player.local && !player.spectator
                      && player.connectionPath == Network::ConnectionPath::Direct ) {
                sawClient = true;
            }
            else if ( player.name == "Watcher" && player.slot == 0 && player.color == PlayerColor::NONE && !player.local && player.spectator
                      && player.connectionPath == Network::ConnectionPath::Direct ) {
                sawSpectator = true;
            }
        }
        if ( !sawHost || !sawClient || !sawSpectator ) {
            return false;
        }
        bool sawDirectSlot = false;
        for ( const Network::LobbySlot & slot : host.slots() ) {
            if ( slot.occupied && !slot.local && slot.connectionPath == Network::ConnectionPath::Direct ) {
                sawDirectSlot = true;
            }
        }
        if ( !sawDirectSlot ) {
            return false;
        }

        if ( client.isReadyToStart() || spectator.isReadyToStart() || host.startGame() || host.isStarted() || !client.setLocalReady( true ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allClientsReady(); ++i ) {
            host.process();
            client.process();
        }
        if ( spectator.isLocalReady() || !host.allClientsReady() || !host.startGame() || !host.isStarted() || host.startGame() ) {
            return false;
        }

        for ( int i = 0; i < 8 && ( !client.isReadyToStart() || !spectator.isReadyToStart() ); ++i ) {
            client.process();
            spectator.process();
        }
        if ( !client.isReadyToStart() || !spectator.isReadyToStart() || client.localColor() != humanColors[1]
             || spectator.localColor() != PlayerColor::NONE || client.gameSession().worldStateUpdates() != 1
             || spectator.gameSession().worldStateUpdates() != 1 || !host.gameSession().requestOrders() ) {
            return false;
        }

        for ( int i = 0; i < 4 && ( client.gameSession().turnStarts() == 0 || spectator.gameSession().turnStarts() == 0 ); ++i ) {
            client.process();
            spectator.process();
        }
        if ( client.gameSession().turnStarts() != 1 || spectator.gameSession().turnStarts() != 1 ) {
            return false;
        }

        client.shutdown();
        spectator.shutdown();
        badClient.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkTurnStatus( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );
        Settings::Get().setBattleAutoResolve( true );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "status-map", humanColors, "HostStatus" );
        Network::ClientGameSession client( *clientTransport, "status-map", "Alice", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24694 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() ) {
            return false;
        }

        const PlayerColor hostColor = humanColors[0];
        const PlayerColor clientColor = humanColors[1];
        host.beginTurn();
        host.process();
        for ( int i = 0; i < 8 && client.turnStatus().state != Network::TurnStatusState::WaitingOrders; ++i ) {
            client.process();
        }
        if ( client.turnStatus().state != Network::TurnStatusState::WaitingOrders || client.turnStatus().colors.size() != 2 ) {
            return false;
        }

        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        TurnOrders clientOrders;
        clientOrders.color = clientColor;
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && ( client.turnStatus().colors.size() != 1 || client.turnStatus().colors.front() != static_cast<uint8_t>( clientColor ) ); ++i ) {
            client.process();
        }
        if ( client.turnStatus().state != Network::TurnStatusState::WaitingOrders || client.turnStatus().colors.size() != 1
             || client.turnStatus().colors.front() != static_cast<uint8_t>( clientColor ) ) {
            return false;
        }

        if ( !client.submitOrders( clientOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        std::vector<TurnResolutionResult> results;
        if ( !host.resolveTurn( results, false, false ) || results.size() != 2 ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.turnStatus().state != Network::TurnStatusState::Resolving; ++i ) {
            client.process();
        }
        if ( client.turnStatus().state != Network::TurnStatusState::Resolving || client.turnStatus().colors.size() != 1 ) {
            return false;
        }

        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkEagerOrderResolution( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );
        Settings::Get().setBattleAutoResolve( true );

        World & currentWorld = World::Get();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor clientColor = humanColors[1];
        Kingdom & hostKingdom = currentWorld.GetKingdom( hostColor );
        Kingdom & clientKingdom = currentWorld.GetKingdom( clientColor );
        hostKingdom.AddFundsResource( Funds( Resource::WOOD, 10 ) );
        clientKingdom.AddFundsResource( Funds( Resource::WOOD, 10 ) );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "eager-map", humanColors, "HostEager" );
        Network::ClientGameSession client( *clientTransport, "eager-map", "ClientEager", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24751 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() == 0 ) {
            return false;
        }

        const int32_t hostWoodBefore = hostKingdom.GetFunds().wood;
        const int32_t hostGoldBefore = hostKingdom.GetFunds().gold;
        host.beginTurn();
        host.process();

        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        PlayerOrder hostTrade;
        hostTrade.type = OrderType::MarketplaceTrade;
        hostTrade.objectIndex = Resource::WOOD;
        hostTrade.secondaryIndex = Resource::GOLD;
        hostTrade.count = 1;
        hostTrade.count2 = 7;
        hostOrders.orders.push_back( hostTrade );
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }

        std::vector<TurnResolutionResult> results;
        bool resolvedAny = false;
        if ( !host.resolveReadyOrders( results, false, true, false, &resolvedAny ) || !resolvedAny || results.size() != 1 || host.allOrdersReady() ) {
            client.shutdown();
            host.shutdown();
            return false;
        }
        const bool hostAppliedEarly = hostKingdom.GetFunds().wood == hostWoodBefore - 1 && hostKingdom.GetFunds().gold == hostGoldBefore + 7;

        Heroes * clientHero = findHeroForColor( clientColor );
        if ( clientHero == nullptr ) {
            client.shutdown();
            host.shutdown();
            return false;
        }
        const int32_t clientWoodBefore = clientKingdom.GetFunds().wood;
        const int32_t clientGoldBefore = clientKingdom.GetFunds().gold;

        TurnOrders clientOrders;
        clientOrders.color = clientColor;
        PlayerOrder clientTrade;
        clientTrade.type = OrderType::MarketplaceTrade;
        clientTrade.objectIndex = Resource::WOOD;
        clientTrade.secondaryIndex = Resource::GOLD;
        clientTrade.count = 1;
        clientTrade.count2 = 7;
        PlayerOrder clientDig;
        clientDig.type = OrderType::DigArtifact;
        clientDig.heroId = clientHero->GetID();
        clientDig.tileIndex = clientHero->GetIndex();
        clientOrders.orders.push_back( clientTrade );
        clientOrders.orders.push_back( clientDig );
        if ( !client.submitOrders( clientOrders ) ) {
            client.shutdown();
            host.shutdown();
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            client.shutdown();
            host.shutdown();
            return false;
        }

        std::vector<TurnResolutionResult> safeOnlyResults;
        bool safeOnlyResolved = false;
        if ( !host.resolveReadyOrders( safeOnlyResults, false, true, true, &safeOnlyResolved ) || safeOnlyResolved || !safeOnlyResults.empty()
             || clientKingdom.GetFunds().wood != clientWoodBefore || clientKingdom.GetFunds().gold != clientGoldBefore ) {
            client.shutdown();
            host.shutdown();
            return false;
        }

        std::vector<TurnResolutionResult> clientResults;
        resolvedAny = false;
        if ( !host.resolveReadyOrders( clientResults, false, true, false, &resolvedAny ) || !resolvedAny || clientResults.size() != 1
             || clientKingdom.GetFunds().wood != clientWoodBefore - 1 || clientKingdom.GetFunds().gold != clientGoldBefore + 7 ) {
            client.shutdown();
            host.shutdown();
            return false;
        }

        std::vector<TurnResolutionResult> finalResults;
        const bool finalResolved = host.resolveTurn( finalResults, false, true );
        client.shutdown();
        host.shutdown();
        return finalResolved && finalResults.empty() && hostAppliedEarly;
    }

    bool testNetworkAllyLiveSnapshotVisible( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }

        Player * hostPlayer = Players::Get( hostColor );
        Player * remotePlayer = Players::Get( remoteColor );
        if ( hostPlayer == nullptr || remotePlayer == nullptr ) {
            return false;
        }
        hostPlayer->SetFriends( static_cast<PlayerColorsSet>( hostColor ) | remoteColor );
        remotePlayer->SetFriends( static_cast<PlayerColorsSet>( hostColor ) | remoteColor );

        const int32_t remoteHeroId = remoteHero->GetID();
        relocateHeroesToOpenRun( *remoteHero, *hostHero, runStart );
        const int32_t remoteStart = remoteHero->GetIndex();
        const int32_t remoteDestination = runStart + 2;
        TurnOrders remoteMove;
        remoteMove.color = remoteColor;
        if ( !collectHeroMoveOrder( remoteMove, *remoteHero, remoteDestination ) || remoteMove.orders.size() != 1 ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }
        Network::HostGameSession host( *hostTransport, "ally-snapshot-map", humanColors, "HostAlly" );
        Network::ClientGameSession client( *clientTransport, "ally-snapshot-map", "ClientAlly", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24761 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() == 0 || client.localColor() != remoteColor ) {
            return false;
        }

        const std::vector<uint8_t> preState = Game::SerializeWorldState();
        host.beginTurn();
        if ( !client.submitLiveMove( remoteMove.orders.front() ) ) {
            return false;
        }
        for ( int i = 0; i < 8; ++i ) {
            host.process();
        }
        const Network::HostGameSession::LiveMoveAnimator silentAnimator = []( const PlayerColor color, const PlayerOrder & order ) {
            TurnOrders orders;
            orders.color = color;
            orders.orders.push_back( order );
            TurnResolutionResult result;
            Game::ResolveTurnOrders( orders, result, false );
        };
        if ( !host.processPendingLiveMove( silentAnimator ) ) {
            return false;
        }
        const bool hostTileOk = currentWorld.getTile( remoteStart ).getHero() == nullptr
                                && currentWorld.getTile( remoteDestination ).getHero() == currentWorld.GetHeroes( remoteHeroId );

        if ( !Game::DeserializeWorldState( preState, true ) ) {
            return false;
        }
        TurnOrders clientOrders;
        clientOrders.color = remoteColor;
        setActiveOrderCollection( &clientOrders );
        for ( int i = 0; i < 8; ++i ) {
            client.process();
        }
        TurnOrders pendingMove;
        while ( client.takePendingLiveMove( pendingMove ) ) {
            client.applyNextDeferredWorldState();
        }
        client.applyDeferredWorldStates();
        Settings::Get().SetCurrentColor( hostColor );
        Maps::updateFogDirectionsInArea( { 0, 0 }, { currentWorld.w(), currentWorld.h() }, Players::GetPlayerFriends( hostColor ) );
        Heroes * remoteAfter = currentWorld.GetHeroes( remoteHeroId );
        const bool clientWorldOk = remoteAfter != nullptr && remoteAfter->GetIndex() == remoteDestination
                                   && currentWorld.getTile( remoteDestination ).getHero() == remoteAfter
                                   && currentWorld.getTile( remoteStart ).getHero() == nullptr
                                   && currentWorld.getTile( remoteDestination ).getFogDirection() != DIRECTION_ALL
                                   && activeOrderCollection() == &clientOrders && client.liveMoveAcks() > 0;
        setActiveOrderCollection( nullptr );

        client.shutdown();
        host.shutdown();
        return hostTileOk && clientWorldOk;
    }

    bool testNetworkAITurnStream( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        auto spectatorTransport = network.createTransport();
        if ( !hostTransport || !clientTransport || !spectatorTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "ai-stream-map", humanColors );
        Network::ClientGameSession client( *clientTransport, "ai-stream-map", "Alice", humanColors );
        Network::ClientGameSession spectator( *spectatorTransport, "ai-stream-map", "Watcher", humanColors, false, false, true );
        const Network::Endpoint endpoint{ "127.0.0.1", 24690 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) || !spectator.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() || !spectator.isJoined() ); ++i ) {
            host.process();
            client.process();
            spectator.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !spectator.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && ( client.worldStateUpdates() == 0 || spectator.worldStateUpdates() == 0 ); ++i ) {
            client.process();
            spectator.process();
        }
        if ( client.worldStateUpdates() != 1 || spectator.worldStateUpdates() != 1 ) {
            return false;
        }

        const PlayerColor aiColor = humanColors[1];
        if ( !host.broadcastAITurnStart( aiColor ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && ( client.activeAITurnColor() != aiColor || spectator.activeAITurnColor() != aiColor ); ++i ) {
            client.process();
            spectator.process();
        }
        if ( client.activeAITurnColor() != aiColor || spectator.activeAITurnColor() != aiColor ) {
            return false;
        }

        Funds funds;
        funds.gold = 777;
        World::Get().GetKingdom( humanColors[0] ).AddFundsResource( funds );
        if ( !host.syncWorldStateIfChanged() ) {
            return false;
        }
        for ( int i = 0; i < 8 && ( client.worldStateUpdates() < 2 || spectator.worldStateUpdates() < 2 ); ++i ) {
            client.process();
            spectator.process();
        }
        if ( client.worldStateUpdates() != 2 || spectator.worldStateUpdates() != 2 ) {
            return false;
        }

        if ( !host.syncWorldStateIfChanged() ) {
            return false;
        }
        for ( int i = 0; i < 4; ++i ) {
            client.process();
            spectator.process();
        }
        if ( client.worldStateUpdates() != 2 || spectator.worldStateUpdates() != 2 ) {
            return false;
        }

        // Multiple AI snapshots queued in one network batch should collapse to
        // the latest authoritative state instead of deserializing every update.
        const int32_t goldBeforeBatch = World::Get().GetKingdom( humanColors[0] ).GetFunds().gold;
        Funds secondFunds;
        secondFunds.gold = 888;
        World::Get().GetKingdom( humanColors[0] ).AddFundsResource( secondFunds );
        if ( !host.syncWorldStateIfChanged() ) {
            return false;
        }
        Funds thirdFunds;
        thirdFunds.gold = 999;
        World::Get().GetKingdom( humanColors[0] ).AddFundsResource( thirdFunds );
        if ( !host.syncWorldStateIfChanged() ) {
            return false;
        }
        client.process();
        spectator.process();
        if ( client.worldStateUpdates() != 3 || spectator.worldStateUpdates() != 3
             || World::Get().GetKingdom( humanColors[0] ).GetFunds().gold != goldBeforeBatch + 888 + 999 ) {
            return false;
        }

        Heroes * aiHero = findHeroForColor( aiColor );
        const int32_t openRun = findOpenHorizontalRun();
        if ( aiHero == nullptr || openRun < 0 ) {
            return false;
        }
        const int32_t aiHeroId = aiHero->GetID();
        const std::vector<uint8_t> beforeMoveState = Game::SerializeWorldState();
        aiHero->GetPath().Reset();
        aiHero->SetMove( false );
        aiHero->Move2Dest( openRun );
        if ( !host.syncWorldStateIfChanged() || !Game::DeserializeWorldState( beforeMoveState ) ) {
            return false;
        }
        const uint32_t updatesBeforeAIMove = client.worldStateUpdates();
        for ( int i = 0; i < 8 && client.worldStateUpdates() == updatesBeforeAIMove; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() <= updatesBeforeAIMove || client.lastChangedAIHeroId() != aiHeroId ) {
            return false;
        }

        if ( !host.broadcastAITurnEnd() ) {
            return false;
        }
        for ( int i = 0; i < 8 && ( client.activeAITurnColor() != PlayerColor::NONE || spectator.activeAITurnColor() != PlayerColor::NONE ); ++i ) {
            client.process();
            spectator.process();
        }
        if ( client.activeAITurnColor() != PlayerColor::NONE || spectator.activeAITurnColor() != PlayerColor::NONE ) {
            return false;
        }

        spectator.shutdown();
        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkRemoteManualBattleRequest( const std::string & mapPath, const bool hostUiAlly = false )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        conf.setBattleAutoResolve( false );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }

        Player * hostPlayer = Players::Get( hostColor );
        Player * remotePlayer = Players::Get( remoteColor );
        if ( hostPlayer == nullptr || remotePlayer == nullptr ) {
            return false;
        }
        const PlayerColorsSet hostFriendsBefore = hostPlayer->GetFriends();
        const PlayerColorsSet remoteFriendsBefore = remotePlayer->GetFriends();
        if ( hostUiAlly ) {
            hostPlayer->SetFriends( static_cast<PlayerColorsSet>( hostColor ) | remoteColor );
            remotePlayer->SetFriends( static_cast<PlayerColorsSet>( hostColor ) | remoteColor );
        }
        struct FriendsRestorer
        {
            PlayerColor hostColor;
            PlayerColor remoteColor;
            PlayerColorsSet hostFriends;
            PlayerColorsSet remoteFriends;

            ~FriendsRestorer()
            {
                if ( Player * host = Players::Get( hostColor ) ) {
                    host->SetFriends( hostFriends );
                }
                if ( Player * remote = Players::Get( remoteColor ) ) {
                    remote->SetFriends( remoteFriends );
                }
            }
        };
        const FriendsRestorer friendsRestorer{ hostColor, remoteColor, hostFriendsBefore, remoteFriendsBefore };

        const int32_t remoteHeroId = remoteHero->GetID();
        relocateHeroesToOpenRun( *remoteHero, *hostHero, runStart );
        remoteHero->GetArmy().Clean();
        remoteHero->GetArmy().JoinTroop( Monster( Monster::PEASANT ), 8, false );
        const int32_t targetTile = runStart + 1;
        Maps::Tile & monsterTile = currentWorld.getTile( targetTile );
        Maps::setMonsterOnTile( monsterTile, Monster( Monster::PEASANT ), 2 );
        Maps::setMonsterOnTileJoinCondition( monsterTile, Monster::JOIN_CONDITION_SKIP );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "remote-manual-battle-map", humanColors, "HostManual" );
        Network::ClientGameSession client( *clientTransport, "remote-manual-battle-map", "RemoteManual", humanColors );
        if ( hostUiAlly ) {
            host.setHostUiEnabled( true );
        }
        const Network::Endpoint endpoint{ "127.0.0.1", 24701 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor ) {
            return false;
        }

        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        if ( !collectHeroMoveOrder( remoteOrders, *currentWorld.GetHeroes( remoteHeroId ), targetTile ) || !client.submitOrders( remoteOrders ) ) {
            return false;
        }
        host.beginTurn();
        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        struct ManualBattleProbe
        {
        };
        bool receivedInteractiveRequest = false;
        PlayerColor requestedOwnerColor = PlayerColor::NONE;
        std::string requestedOwnerName;

        host.setWaitUiCallback( [&client, &receivedInteractiveRequest, &requestedOwnerColor, &requestedOwnerName]( const std::string & ownerName ) -> bool {
            for ( int i = 0; i < 8 && !receivedInteractiveRequest; ++i ) {
                client.process();
                Network::PendingInteractiveBattle request;
                if ( client.takePendingInteractiveBattle( request ) ) {
                    receivedInteractiveRequest = true;
                    requestedOwnerColor = request.ownerColor;
                    requestedOwnerName = ownerName;
                    throw ManualBattleProbe{};
                }
            }
            return true;
        } );

        std::vector<TurnResolutionResult> results;
        bool caughtProbe = false;
        try {
            host.resolveTurn( results, false, false );
        }
        catch ( const ManualBattleProbe & ) {
            caughtProbe = true;
        }

        client.shutdown();
        host.shutdown();
        return caughtProbe && receivedInteractiveRequest && requestedOwnerColor == remoteColor && requestedOwnerName == "RemoteManual";
    }

    bool testBattleInteractiveSessionTurns( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        const int32_t battleTile = findOpenHorizontalRun();
        if ( battleTile < 0 ) {
            return false;
        }

        const PlayerColor attackerColor = humanColors[0];
        const PlayerColor defenderColor = humanColors[1];

        Army attacker;
        attacker.SetColor( attackerColor );
        attacker.JoinTroop( Monster( Monster::PEASANT ), 25, false );
        attacker.JoinTroop( Monster( Monster::ARCHER ), 10, false );

        Army defender;
        defender.SetColor( defenderColor );
        defender.JoinTroop( Monster( Monster::PEASANT ), 20, false );
        defender.JoinTroop( Monster( Monster::ARCHER ), 8, false );

        const bool previousAutoResolve = Settings::Get().BattleAutoResolve();
        Settings::Get().setBattleAutoResolve( true );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        Battle::Trace trace;
        const Battle::Result referenceResult = Battle::Loader( attacker, defender, battleTile, &trace );
        if ( trace.entries.empty() || ( referenceResult.attacker == 0 && referenceResult.defender == 0 ) ) {
            return false;
        }

        size_t firstUnitEntryIndex = trace.entries.size();
        for ( size_t i = 0; i < trace.entries.size(); ++i ) {
            if ( trace.entries[i].currentUnitUid != 0 ) {
                firstUnitEntryIndex = i;
                break;
            }
        }
        if ( firstUnitEntryIndex == trace.entries.size() ) {
            return false;
        }

        Battle::Trace setupTrace;
        setupTrace.battleSeed = trace.battleSeed;
        setupTrace.setup = trace.setup;

        Battle::InteractiveSession session( false );
        if ( !session.start( setupTrace ) || session.isFinished() ) {
            return false;
        }
        for ( size_t i = 0; i < firstUnitEntryIndex; ++i ) {
            if ( !session.feed( trace.entries[i] ) ) {
                return false;
            }
        }

        const Battle::TraceEntry & firstEntry = trace.entries[firstUnitEntryIndex];
        if ( !session.prepareTurn( firstEntry.turnNumber, firstEntry.currentUnitUid, firstEntry.lastActiveUnitArmyColor ) ) {
            return false;
        }

        Battle::Actions actions;
        if ( !session.collectTurnActions( actions ) || actions.empty() ) {
            return false;
        }

        Battle::CommandBatch batch;
        batch.turnNumber = firstEntry.turnNumber;
        batch.unitUid = firstEntry.currentUnitUid;
        batch.commands.assign( actions.begin(), actions.end() );
        const std::vector<uint8_t> batchBytes = Battle::serializeCommandBatches( std::vector<Battle::CommandBatch>{ batch } );
        return !batchBytes.empty();
    }

    bool testNetworkRemotePvpBattleTurnExchange( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        // Battle turn request/response codec round-trip and malformed guards.
        Network::BattleTurnRequest turnRequest;
        turnRequest.battleId = 7;
        turnRequest.turnNumber = 3;
        turnRequest.unitUid = 42;
        turnRequest.lastActiveUnitArmyColor = PlayerColor::GREEN;
        const std::vector<uint8_t> requestBytes = Network::serializeBattleTurnRequest( turnRequest );
        Network::BattleTurnRequest decodedRequest;
        if ( requestBytes.empty() || !Network::deserializeBattleTurnRequest( requestBytes, decodedRequest ) || decodedRequest.battleId != 7
             || decodedRequest.turnNumber != 3 || decodedRequest.unitUid != 42 || decodedRequest.lastActiveUnitArmyColor != PlayerColor::GREEN ) {
            return false;
        }
        std::vector<uint8_t> malformed = requestBytes;
        malformed.pop_back();
        if ( Network::deserializeBattleTurnRequest( malformed, decodedRequest ) ) {
            return false;
        }
        malformed = requestBytes;
        malformed.push_back( 0 );
        if ( Network::deserializeBattleTurnRequest( malformed, decodedRequest ) ) {
            return false;
        }

        Network::BattleTurnResponse turnResponse;
        turnResponse.battleId = 7;
        turnResponse.batch.turnNumber = 3;
        turnResponse.batch.unitUid = 42;
        turnResponse.batch.commands.emplace_back( Battle::Command::RETREAT );
        const std::vector<uint8_t> responseBytes = Network::serializeBattleTurnResponse( turnResponse );
        Network::BattleTurnResponse decodedResponse;
        if ( responseBytes.empty() || !Network::deserializeBattleTurnResponse( responseBytes, decodedResponse ) || decodedResponse.battleId != 7
             || decodedResponse.batch.turnNumber != 3 || decodedResponse.batch.unitUid != 42 || decodedResponse.batch.commands.size() != 1
             || decodedResponse.batch.commands.front().GetType() != Battle::CommandType::RETREAT ) {
            return false;
        }
        malformed = responseBytes;
        malformed.pop_back();
        if ( Network::deserializeBattleTurnResponse( malformed, decodedResponse ) ) {
            return false;
        }

        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        conf.setBattleAutoResolve( false );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }

        hostHero->GetPath().Reset();
        hostHero->SetMove( false );
        remoteHero->GetPath().Reset();
        remoteHero->SetMove( false );
        hostHero->Move2Dest( runStart + 1 );
        remoteHero->Move2Dest( runStart );
        hostHero->GetArmy().Clean();
        hostHero->GetArmy().JoinTroop( Monster( Monster::PEASANT ), 5, false );
        remoteHero->GetArmy().Clean();
        remoteHero->GetArmy().JoinTroop( Monster( Monster::ARCHER ), 5, false );
        currentWorld.ClearFog( hostColor );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();

        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        if ( !collectHeroActionOrder( remoteOrders, *remoteHero, OrderType::DefaultHeroAction, hostHero->GetIndex() ) ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "pvp-turn-map", humanColors, "HostPvP" );
        Network::ClientGameSession client( *clientTransport, "pvp-turn-map", "RemotePvP", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24704 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor ) {
            return false;
        }
        if ( !client.submitOrders( remoteOrders ) ) {
            return false;
        }

        host.beginTurn();
        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        bool receivedStart = false;
        bool sentResponse = false;
        uint32_t interactiveBattleId = 0;
        PlayerColor startOwnerColor = PlayerColor::NONE;
        uint32_t requestedTurnNumber = 0;
        uint32_t requestedUnitUid = 0;
        std::string waitingName;

        host.setWaitUiCallback( [&]( const std::string & playerName ) -> bool {
            waitingName = playerName;
            for ( int i = 0; i < 16 && !sentResponse; ++i ) {
                client.process();
                Network::PendingInteractiveBattle start;
                if ( !receivedStart && client.takePendingInteractiveBattle( start ) ) {
                    receivedStart = true;
                    interactiveBattleId = start.battleId;
                    startOwnerColor = start.ownerColor;
                }
                Network::PendingInteractiveBattleTurn turn;
                if ( client.takePendingInteractiveBattleTurn( turn ) ) {
                    requestedTurnNumber = turn.turnNumber;
                    requestedUnitUid = turn.unitUid;
                    Battle::CommandBatch batch;
                    batch.turnNumber = turn.turnNumber;
                    batch.unitUid = turn.unitUid;
                    batch.commands.emplace_back( Battle::Command::RETREAT );
                    sentResponse = client.submitBattleTurnResponse( turn.battleId, batch ) && turn.battleId == interactiveBattleId;
                }
            }
            return true;
        } );

        std::vector<TurnResolutionResult> results;
        if ( !host.resolveTurn( results, false, false ) || results.size() != 2 ) {
            return false;
        }

        bool sawResultEvent = false;
        for ( int i = 0; i < 16 && !sawResultEvent; ++i ) {
            client.process();
            const std::vector<Battle::TraceEvent> events = client.takeBattleEvents();
            for ( const Battle::TraceEvent & event : events ) {
                if ( event.type == Battle::TraceEventType::Result ) {
                    sawResultEvent = true;
                }
            }
        }

        bool retreatRecorded = false;
        for ( const TurnResolutionResult & result : results ) {
            for ( const ResolvedBattle & battle : result.battles ) {
                if ( ( battle.result.attacker & Battle::RESULT_RETREAT ) != 0 ) {
                    retreatRecorded = true;
                }
            }
        }

        const bool noDuplicateAutoResult = client.takeLocalBattleResults().empty();

        client.shutdown();
        host.shutdown();
        return receivedStart && sentResponse && interactiveBattleId != 0 && startOwnerColor == remoteColor && requestedTurnNumber >= 1 && requestedUnitUid != 0
               && waitingName == "RemotePvP" && sawResultEvent && retreatRecorded && noDuplicateAutoResult;
    }

    bool testNetworkRemoteResolutionDialog( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        conf.setBattleAutoResolve( true );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }
        const int32_t remoteHeroId = remoteHero->GetID();
        hostHero->GetPath().Reset();
        hostHero->SetMove( false );
        remoteHero->GetPath().Reset();
        remoteHero->SetMove( false );
        remoteHero->Move2Dest( runStart );
        const int32_t targetTile = runStart + 1;
        currentWorld.getTile( targetTile ).setMainObjectType( MP2::OBJ_HUT_OF_MAGI );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "remote-dialog-map", humanColors, "HostDialog" );
        Network::ClientGameSession client( *clientTransport, "remote-dialog-map", "RemoteDialog", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24702 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor ) {
            return false;
        }

        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        PlayerOrder actionOrder;
        actionOrder.type = OrderType::DefaultHeroAction;
        actionOrder.heroId = remoteHeroId;
        actionOrder.tileIndex = targetTile;
        remoteOrders.orders.push_back( actionOrder );
        if ( !client.submitOrders( remoteOrders ) ) {
            return false;
        }

        host.beginTurn();
        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        bool receivedRequest = false;
        bool sentResponse = false;
        std::string requestHeader;
        std::string requestBody;
        int32_t requestButtons = 0;

        host.setWaitUiCallback( [&]( const std::string & ) -> bool {
            for ( int i = 0; i < 8 && !sentResponse; ++i ) {
                client.process();
                Network::PendingResolutionDecision request;
                if ( client.takePendingResolutionDecision( request ) ) {
                    receivedRequest = true;
                    requestHeader = request.prompt.header;
                    requestBody = request.prompt.body;
                    requestButtons = request.prompt.buttons;
                    sentResponse = client.submitResolutionDecision( request.requestId, Dialog::OK );
                }
            }
            return true;
        } );

        std::vector<TurnResolutionResult> results;
        if ( !host.resolveTurn( results, false, false ) || results.size() != 2 ) {
            return false;
        }

        client.shutdown();
        host.shutdown();
        return receivedRequest && sentResponse && requestHeader == "Hut of the Magi" && requestButtons == Dialog::OK
               && requestBody.find( "rickety hut" ) != std::string::npos;
    }

    bool testNetworkResolutionDecisionCodec()
    {
        Network::ResolutionDecisionRequest request;
        request.requestId = 42;
        request.prompt.type = ResolutionPromptType::LevelUpSkill;
        request.prompt.buttons = Dialog::YES | Dialog::NO;
        request.prompt.header = "header";
        request.prompt.body = "body";
        request.prompt.minValue = 1;
        request.prompt.maxValue = 9;
        request.prompt.step = 2;
        request.prompt.selectedValue = 3;
        request.prompt.gold = 100;
        request.prompt.experience = 200;
        request.prompt.totalGold = 300;
        request.prompt.neededExperience = 400;
        request.prompt.heroId = 5;
        request.prompt.secondHeroId = 6;
        request.prompt.primarySkill = Skill::Primary::DEFENSE;
        request.prompt.secondarySkill1 = Skill::Secondary::WISDOM;
        request.prompt.secondaryLevel1 = 2;
        request.prompt.secondarySkill2 = Skill::Secondary::LOGISTICS;
        request.prompt.secondaryLevel2 = 3;
        request.prompt.monsterId = Monster::PEASANT;
        request.prompt.available = 11;
        request.prompt.allowDowngradedMonster = true;
        request.prompt.fromTradingPost = true;
        request.prompt.maxLength = 64;
        request.prompt.multiLine = true;
        request.worldState = { 4, 5, 6 };

        const std::vector<uint8_t> requestBytes = Network::serializeResolutionDecisionRequest( request );
        Network::ResolutionDecisionRequest decodedRequest;
        if ( requestBytes.empty() || !Network::deserializeResolutionDecisionRequest( requestBytes, decodedRequest ) || decodedRequest.requestId != 42
             || decodedRequest.prompt.type != request.prompt.type || decodedRequest.prompt.buttons != request.prompt.buttons
             || decodedRequest.prompt.header != "header" || decodedRequest.prompt.body != "body" || decodedRequest.prompt.minValue != 1
             || decodedRequest.prompt.maxValue != 9 || decodedRequest.prompt.step != 2 || decodedRequest.prompt.selectedValue != 3
             || decodedRequest.prompt.gold != 100 || decodedRequest.prompt.experience != 200 || decodedRequest.prompt.totalGold != 300
             || decodedRequest.prompt.neededExperience != 400 || decodedRequest.prompt.heroId != 5 || decodedRequest.prompt.secondHeroId != 6
             || decodedRequest.prompt.primarySkill != Skill::Primary::DEFENSE || decodedRequest.prompt.secondarySkill1 != Skill::Secondary::WISDOM
             || decodedRequest.prompt.secondaryLevel1 != 2 || decodedRequest.prompt.secondarySkill2 != Skill::Secondary::LOGISTICS
             || decodedRequest.prompt.secondaryLevel2 != 3 || decodedRequest.prompt.monsterId != Monster::PEASANT || decodedRequest.prompt.available != 11
             || !decodedRequest.prompt.allowDowngradedMonster || !decodedRequest.prompt.fromTradingPost || decodedRequest.prompt.maxLength != 64
             || !decodedRequest.prompt.multiLine || decodedRequest.worldState != std::vector<uint8_t>{ 4, 5, 6 } ) {
            return false;
        }

        std::vector<DecisionOrder> decisions( 2 );
        decisions[0].type = DecisionType::IntegerChoice;
        decisions[0].value = 7;
        decisions[0].accepted = true;
        decisions[0].payload = { 1, 2 };
        decisions[1].type = DecisionType::MarketplaceTrade;
        decisions[1].objectIndex = Resource::WOOD;
        decisions[1].secondaryIndex = Resource::GOLD;
        decisions[1].count = 3;

        const std::vector<uint8_t> responseBytes = Network::serializeResolutionDecisionResponse( 9, decisions );
        uint32_t responseRequestId = 0;
        std::vector<DecisionOrder> decodedDecisions;
        if ( responseBytes.empty() || !Network::deserializeResolutionDecisionResponse( responseBytes, responseRequestId, decodedDecisions )
             || responseRequestId != 9 || decodedDecisions.size() != 2 || decodedDecisions[0].type != DecisionType::IntegerChoice
             || decodedDecisions[0].value != 7 || !decodedDecisions[0].accepted || decodedDecisions[0].payload != std::vector<uint8_t>{ 1, 2 }
             || decodedDecisions[1].type != DecisionType::MarketplaceTrade || decodedDecisions[1].objectIndex != Resource::WOOD
             || decodedDecisions[1].secondaryIndex != Resource::GOLD || decodedDecisions[1].count != 3 ) {
            return false;
        }

        std::vector<uint8_t> malformed = requestBytes;
        malformed[0] = static_cast<uint8_t>( malformed[0] + 1 );
        if ( Network::deserializeResolutionDecisionRequest( malformed, decodedRequest ) ) {
            return false;
        }
        malformed = requestBytes;
        malformed.pop_back();
        if ( Network::deserializeResolutionDecisionRequest( malformed, decodedRequest ) ) {
            return false;
        }
        malformed = requestBytes;
        malformed.push_back( 0 );
        if ( Network::deserializeResolutionDecisionRequest( malformed, decodedRequest ) ) {
            return false;
        }

        malformed = responseBytes;
        malformed[0] = static_cast<uint8_t>( malformed[0] + 1 );
        if ( Network::deserializeResolutionDecisionResponse( malformed, responseRequestId, decodedDecisions ) ) {
            return false;
        }
        malformed = responseBytes;
        malformed.pop_back();
        if ( Network::deserializeResolutionDecisionResponse( malformed, responseRequestId, decodedDecisions ) ) {
            return false;
        }
        malformed = responseBytes;
        malformed.push_back( 0 );
        if ( Network::deserializeResolutionDecisionResponse( malformed, responseRequestId, decodedDecisions ) ) {
            return false;
        }

        return true;
    }

    bool testNetworkRemoteCustomResolutionDialog( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        conf.setBattleAutoResolve( true );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }
        const int32_t remoteHeroId = remoteHero->GetID();
        hostHero->GetPath().Reset();
        hostHero->SetMove( false );
        remoteHero->GetPath().Reset();
        remoteHero->SetMove( false );
        remoteHero->Move2Dest( runStart );
        const int32_t targetTile = runStart + 1;
        currentWorld.getTile( targetTile ).setMainObjectType( MP2::OBJ_ARENA );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();
        const int remoteDefenseBefore = remoteHero->GetDefense();

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "remote-custom-dialog-map", humanColors, "HostCustomDialog" );
        Network::ClientGameSession client( *clientTransport, "remote-custom-dialog-map", "RemoteCustomDialog", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24703 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor ) {
            return false;
        }

        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        PlayerOrder actionOrder;
        actionOrder.type = OrderType::DefaultHeroAction;
        actionOrder.heroId = remoteHeroId;
        actionOrder.tileIndex = targetTile;
        remoteOrders.orders.push_back( actionOrder );
        if ( !client.submitOrders( remoteOrders ) ) {
            return false;
        }

        host.beginTurn();
        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        bool receivedRequest = false;
        bool sentResponse = false;
        ResolutionPromptType requestType = ResolutionPromptType::TextButtons;

        host.setWaitUiCallback( [&]( const std::string & ) -> bool {
            for ( int i = 0; i < 8 && !sentResponse; ++i ) {
                client.process();
                Network::PendingResolutionDecision request;
                if ( client.takePendingResolutionDecision( request ) ) {
                    receivedRequest = true;
                    requestType = request.prompt.type;

                    DecisionOrder decision;
                    decision.type = DecisionType::IntegerChoice;
                    decision.value = Skill::Primary::DEFENSE;
                    decision.accepted = true;
                    sentResponse = client.submitResolutionDecision( request.requestId, std::vector<DecisionOrder>{ decision } );
                }
            }
            return true;
        } );

        std::vector<TurnResolutionResult> results;
        if ( !host.resolveTurn( results, false, false ) || results.size() != 2 ) {
            return false;
        }

        Heroes * resolvedHero = currentWorld.GetHeroes( remoteHeroId );
        const bool applied = resolvedHero != nullptr && resolvedHero->GetDefense() == remoteDefenseBefore + 1;

        client.shutdown();
        host.shutdown();
        return receivedRequest && sentResponse && requestType == ResolutionPromptType::ArenaSkill && applied;
    }

    bool testNetworkRemoteRewardChest( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        conf.setBattleAutoResolve( true );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }
        const int32_t remoteHeroId = remoteHero->GetID();
        hostHero->Move2Dest( runStart + 4 );
        remoteHero->Move2Dest( runStart );
        const int32_t targetTile = runStart + 1;
        Maps::Tile & chestTile = currentWorld.getTile( targetTile );
        chestTile.getMainObjectPart() = Maps::ObjectPart( Maps::OBJECT_LAYER, 424242U, MP2::OBJ_ICN_TYPE_OBJNRSRC, 19 );
        chestTile.setMainObjectType( MP2::OBJ_TREASURE_CHEST );
        chestTile.metadata()[0] = Artifact::UNKNOWN;
        chestTile.metadata()[1] = 1500;
        currentWorld.ClearFog( hostColor );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();
        const int32_t remoteGoldBefore = currentWorld.GetKingdom( remoteColor ).GetFunds().gold;

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }
        Network::HostGameSession host( *hostTransport, "remote-reward-map", humanColors, "HostReward" );
        Network::ClientGameSession client( *clientTransport, "remote-reward-map", "RemoteReward", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24706 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor ) {
            return false;
        }

        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        PlayerOrder actionOrder;
        actionOrder.type = OrderType::DefaultHeroAction;
        actionOrder.heroId = remoteHeroId;
        actionOrder.tileIndex = targetTile;
        remoteOrders.orders.push_back( actionOrder );
        if ( !client.submitOrders( remoteOrders ) ) {
            return false;
        }
        host.beginTurn();
        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        bool receivedRequest = false;
        bool sentResponse = false;
        ResolutionPromptType requestType = ResolutionPromptType::TextButtons;
        host.setWaitUiCallback( [&]( const std::string & ) -> bool {
            for ( int i = 0; i < 8 && !sentResponse; ++i ) {
                client.process();
                Network::PendingResolutionDecision request;
                if ( client.takePendingResolutionDecision( request ) ) {
                    receivedRequest = true;
                    requestType = request.prompt.type;
                    sentResponse = client.submitResolutionDecision( request.requestId, Dialog::YES );
                }
            }
            return true;
        } );

        const std::vector<uint8_t> preTurnState = Game::SerializeWorldState();
        std::vector<TurnResolutionResult> results;
        if ( !host.resolveTurn( results, false, true ) || results.size() != 2 ) {
            return false;
        }

        const bool hostRewarded = currentWorld.GetKingdom( remoteColor ).GetFunds().gold == remoteGoldBefore + 1500;
        if ( !Game::DeserializeWorldState( preTurnState ) ) {
            return false;
        }
        const uint32_t updatesBefore = client.worldStateUpdates();
        for ( int i = 0; i < 8 && client.worldStateUpdates() == updatesBefore; ++i ) {
            client.process();
        }
        const bool clientRewarded = client.worldStateUpdates() > updatesBefore
                                    && currentWorld.GetKingdom( remoteColor ).GetFunds().gold == remoteGoldBefore + 1500;

        client.shutdown();
        host.shutdown();
        return receivedRequest && sentResponse && requestType == ResolutionPromptType::SelectGoldOrExp && hostRewarded && clientRewarded;
    }

    bool testNetworkClientFocusAndBattleSettings( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };
        conf.setBattleAutoResolve( true );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "focus-map", humanColors, "HostFocus" );
        Network::ClientGameSession client( *clientTransport, "focus-map", "ClientFocus", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24700 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 ) {
            return false;
        }

        const PlayerColor localColor = client.localColor();
        Heroes * localHero = findHeroForColor( localColor );
        Player * localPlayer = Players::Get( localColor );
        if ( localColor == PlayerColor::NONE || localHero == nullptr || localPlayer == nullptr ) {
            return false;
        }
        const int32_t localHeroId = localHero->GetID();

        // Serialize a host snapshot with an unset local-player focus, then give
        // the client its own local focus before applying the snapshot.
        localPlayer->GetFocus().Reset();
        const int32_t hostGoldBefore = World::Get().GetKingdom( humanColors[0] ).GetFunds().gold;
        Funds goldUpdate;
        goldUpdate.gold = 123;
        World::Get().GetKingdom( humanColors[0] ).AddFundsResource( goldUpdate );
        const int32_t authoritativeGold = hostGoldBefore + 123;
        if ( !host.syncWorldState() ) {
            return false;
        }
        localPlayer->GetFocus().Set( localHero );
        conf.SetCurrentColor( localColor );

        for ( int i = 0; i < 8 && client.worldStateUpdates() == 1; ++i ) {
            client.process();
        }
        localPlayer = Players::Get( localColor );
        if ( client.worldStateUpdates() != 2 || localPlayer == nullptr || conf.CurrentColor() != localColor
             || localPlayer->GetFocus().GetHeroes() == nullptr || localPlayer->GetFocus().GetHeroes()->GetID() != localHeroId
             || World::Get().GetKingdom( humanColors[0] ).GetFunds().gold != authoritativeGold ) {
            return false;
        }

        // Restoring the latest authoritative snapshot after sleeping must keep
        // host updates from this turn while discarding local preview mutations.
        Funds previewGold;
        previewGold.gold = 999;
        World::Get().GetKingdom( humanColors[0] ).AddFundsResource( previewGold );
        if ( !client.restoreLastAuthoritativeWorldState() ) {
            return false;
        }
        localPlayer = Players::Get( localColor );
        if ( World::Get().GetKingdom( humanColors[0] ).GetFunds().gold != authoritativeGold || localPlayer == nullptr
             || conf.CurrentColor() != localColor || localPlayer->GetFocus().GetHeroes() == nullptr
             || localPlayer->GetFocus().GetHeroes()->GetID() != localHeroId ) {
            return false;
        }

        // Battle settings changes are published explicitly to the host.
        conf.setBattleAutoResolve( false );
        if ( !client.submitBattleSettings() ) {
            return false;
        }
        host.process();
        bool foundRemoteSetting = false;
        for ( const Network::JoinedPlayerInfo & info : host.joinedPlayerInfo() ) {
            if ( !info.spectator && info.color == localColor ) {
                foundRemoteSetting = !info.autoResolveBattles;
                break;
            }
        }
        if ( !foundRemoteSetting ) {
            return false;
        }

        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkCameraSleepState( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "camera-sleep-map", humanColors, "HostCamera" );
        Network::ClientGameSession client( *clientTransport, "camera-sleep-map", "ClientCamera", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24699 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || client.isPlayerSleeping() || client.hasCameraMovedAfterSleep() ) {
            return false;
        }

        const PlayerColor localColor = client.localColor();
        const PlayerColor otherColor = humanColors[0];
        if ( localColor == PlayerColor::NONE || localColor == otherColor ) {
            return false;
        }

        // Camera movement tracking is only active while the player is sleeping.
        client.markCameraMovedAfterSleep();
        if ( client.hasCameraMovedAfterSleep() || client.shouldFollowCamera( localColor, otherColor )
             || !client.shouldFollowCamera( localColor, localColor ) ) {
            return false;
        }
        client.setPlayerSleeping( true );
        if ( !client.isPlayerSleeping() || client.hasCameraMovedAfterSleep() || !client.shouldFollowCamera( localColor, otherColor ) ) {
            return false;
        }
        client.markCameraMovedAfterSleep();
        if ( !client.hasCameraMovedAfterSleep() || client.shouldFollowCamera( localColor, otherColor )
             || !client.shouldFollowCamera( localColor, localColor ) ) {
            return false;
        }

        // Starting the next turn resets the sleeping camera-moved boolean.
        if ( !host.requestOrders() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.turnStarts() == 0; ++i ) {
            client.process();
        }
        if ( client.turnStarts() != 1 || client.isPlayerSleeping() || client.hasCameraMovedAfterSleep()
             || client.shouldFollowCamera( localColor, otherColor ) ) {
            return false;
        }

        client.setPlayerSleeping( true );
        if ( !client.shouldFollowCamera( localColor, otherColor ) ) {
            return false;
        }
        client.markCameraMovedAfterSleep();
        if ( !client.hasCameraMovedAfterSleep() || !host.requestOrders() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.turnStarts() == 1; ++i ) {
            client.process();
        }
        const bool resetAgain = client.turnStarts() == 2 && !client.hasCameraMovedAfterSleep();

        client.shutdown();
        host.shutdown();
        return resetAgain;
    }

    bool testNetworkHostShutdownMessage( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        auto host = std::make_unique<Network::HostGameSession>( *hostTransport, "shutdown-map", humanColors, "HostShutdown" );
        Network::ClientGameSession client( *clientTransport, "shutdown-map", "ClientShutdown", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24698 };
        if ( !host->start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host->allPlayersJoined() || !client.isJoined() ); ++i ) {
            host->process();
            client.process();
        }
        if ( !host->allPlayersJoined() || !client.isJoined() || client.isHostShutdown() ) {
            return false;
        }

        // Destroying the host session (normal host shutdown/exit) must notify clients.
        host.reset();
        for ( int i = 0; i < 8 && !client.isHostShutdown(); ++i ) {
            client.process();
        }
        if ( !client.isHostShutdown() || client.isJoined() ) {
            return false;
        }

        // The explicit shutdown message must still be reported after transport disconnect events.
        client.process();
        return client.isHostShutdown() && !client.isJoined();
    }

    bool testNetworkSubmittedMoveAnimationStream( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }

        const int32_t hostHeroId = hostHero->GetID();
        const int32_t remoteHeroId = remoteHero->GetID();
        hostHero->GetPath().Reset();
        hostHero->SetMove( false );
        remoteHero->GetPath().Reset();
        remoteHero->SetMove( false );
        hostHero->Move2Dest( runStart + 4 );
        remoteHero->Move2Dest( runStart );
        for ( const PlayerColor color : humanColors ) {
            currentWorld.ClearFog( color );
        }
        currentWorld.resetPathfinder();

        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        if ( !collectHeroMoveOrder( hostOrders, *hostHero, runStart + 3 ) ) {
            return false;
        }
        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        if ( !collectHeroMoveOrder( remoteOrders, *remoteHero, runStart + 1 ) ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "queued-move-map", humanColors, "HostQueued" );
        Network::ClientGameSession client( *clientTransport, "queued-move-map", "RemoteQueued", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24705 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != remoteColor ) {
            return false;
        }
        if ( !client.submitOrders( remoteOrders ) ) {
            return false;
        }

        host.beginTurn();
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        const std::vector<uint8_t> preTurnState = Game::SerializeWorldState();
        std::vector<TurnResolutionResult> results;
        if ( !host.resolveTurn( results, false, false ) || results.size() != 2 ) {
            return false;
        }

        if ( !Game::DeserializeWorldState( preTurnState ) ) {
            return false;
        }

        const uint32_t updatesBefore = client.worldStateUpdates();
        client.process();
        if ( client.worldStateUpdates() != updatesBefore ) {
            return false;
        }

        TurnOrders firstMove;
        TurnOrders secondMove;
        if ( !client.takePendingLiveMove( firstMove ) || !client.takePendingLiveMove( secondMove ) || firstMove.orders.size() != 1
             || secondMove.orders.size() != 1 ) {
            return false;
        }

        const PlayerOrder & firstOrder = firstMove.orders.front();
        const PlayerOrder & secondOrder = secondMove.orders.front();
        if ( firstMove.color != hostColor || firstOrder.type != OrderType::MoveHero || firstOrder.heroId != hostHeroId
             || firstOrder.tileIndex != runStart + 3 || firstOrder.path.empty() || firstOrder.path.front().GetFrom() != runStart + 4
             || firstOrder.path.front().GetIndex() != runStart + 3 || secondMove.color != remoteColor || secondOrder.type != OrderType::MoveHero
             || secondOrder.heroId != remoteHeroId || secondOrder.tileIndex != runStart + 1 || secondOrder.path.empty()
             || secondOrder.path.front().GetFrom() != runStart || secondOrder.path.front().GetIndex() != runStart + 1 ) {
            return false;
        }

        if ( !client.applyNextDeferredWorldState() || client.worldStateUpdates() != updatesBefore + 1 ) {
            return false;
        }
        if ( !client.applyNextDeferredWorldState() || client.worldStateUpdates() != updatesBefore + 2 ) {
            return false;
        }

        const Heroes * movedHostHero = currentWorld.GetHeroes( hostHeroId );
        const Heroes * movedRemoteHero = currentWorld.GetHeroes( remoteHeroId );
        if ( movedHostHero == nullptr || movedRemoteHero == nullptr || movedHostHero->GetIndex() != runStart + 3
             || movedRemoteHero->GetIndex() != runStart + 1 ) {
            return false;
        }

        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkAIMoveAnimationStream( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        Settings::Get().SetGameType( Game::TYPE_NETWORK );

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor aiColor = humanColors[1];
        Heroes * aiHero = findHeroForColor( aiColor );
        if ( runStart < 0 || aiHero == nullptr ) {
            return false;
        }

        const int32_t aiHeroId = aiHero->GetID();
        aiHero->GetPath().Reset();
        aiHero->SetMove( false );
        aiHero->Move2Dest( runStart );
        for ( const PlayerColor color : humanColors ) {
            currentWorld.ClearFog( color );
        }
        currentWorld.resetPathfinder();

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "ai-animation-map", humanColors, "HostAI" );
        Network::ClientGameSession client( *clientTransport, "ai-animation-map", "RemoteAI", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24697 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != 1 || client.localColor() != humanColors[1] ) {
            return false;
        }

        aiHero = currentWorld.GetHeroes( aiHeroId );
        if ( aiHero == nullptr ) {
            return false;
        }

        TurnOrders pathOrders;
        pathOrders.color = aiColor;
        if ( !collectHeroMoveOrder( pathOrders, *aiHero, runStart + 1 ) ) {
            return false;
        }
        const PlayerOrder * pathOrder = pathOrders.findHeroMove( aiHeroId );
        if ( pathOrder == nullptr || pathOrder->path.empty() ) {
            return false;
        }

        PlayerOrder stepOrder = *pathOrder;
        stepOrder.path.clear();
        stepOrder.path.push_back( pathOrder->path.front() );
        stepOrder.tileIndex = stepOrder.path.front().GetIndex();
        stepOrder.pathShown = false;
        stepOrder.destinationObjectType = currentWorld.getTile( stepOrder.tileIndex ).getMainObjectType();
        stepOrder.destinationObjectOwner = currentWorld.ColorCapturedObject( stepOrder.tileIndex );

        if ( !host.broadcastAITurnStart( aiColor ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.activeAITurnColor() != aiColor; ++i ) {
            client.process();
        }
        if ( client.activeAITurnColor() != aiColor ) {
            return false;
        }

        const int32_t fromIndex = aiHero->GetIndex();
        const std::vector<uint8_t> beforeMoveState = Game::SerializeWorldState();
        if ( !host.broadcastHeroMoveStart( aiColor, stepOrder ) ) {
            return false;
        }

        // Apply the authoritative step and broadcast the matching snapshot.
        aiHero->Move2Dest( stepOrder.tileIndex );
        if ( !host.syncWorldState() ) {
            return false;
        }

        // Simulate the client's pre-step world so the deferred snapshot detects
        // the AI hero position change after the move event is consumed.
        if ( !Game::DeserializeWorldState( beforeMoveState ) ) {
            return false;
        }

        const uint32_t updatesBeforeMove = client.worldStateUpdates();
        for ( int i = 0; i < 8 && client.worldStateUpdates() == updatesBeforeMove; ++i ) {
            client.process();
        }

        TurnOrders pendingMove;
        if ( !client.takePendingLiveMove( pendingMove ) || pendingMove.color != aiColor || pendingMove.orders.size() != 1
             || pendingMove.orders.front().type != OrderType::MoveHero || pendingMove.orders.front().heroId != aiHeroId
             || pendingMove.orders.front().path.size() != 1 || pendingMove.orders.front().path.front().GetFrom() != fromIndex
             || pendingMove.orders.front().path.front().GetIndex() != stepOrder.tileIndex || pendingMove.orders.front().tileIndex != stepOrder.tileIndex
             || pendingMove.orders.front().destinationObjectType != stepOrder.destinationObjectType
             || pendingMove.orders.front().destinationObjectOwner != stepOrder.destinationObjectOwner ) {
            return false;
        }

        // The matching snapshot must be deferred until the animation event is consumed.
        if ( client.worldStateUpdates() != updatesBeforeMove ) {
            return false;
        }
        if ( !client.applyNextDeferredWorldState() || client.worldStateUpdates() != updatesBeforeMove + 1 ) {
            return false;
        }
        const Heroes * movedAIHero = currentWorld.GetHeroes( aiHeroId );
        if ( movedAIHero == nullptr || movedAIHero->GetIndex() != stepOrder.tileIndex || client.lastChangedAIHeroId() != aiHeroId ) {
            return false;
        }

        // A snapshot without a hero position change must clear stale AI hero tracking.
        if ( !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == updatesBeforeMove + 1; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() != updatesBeforeMove + 2 || client.lastChangedAIHeroId() != -1 ) {
            return false;
        }

        if ( !host.broadcastAITurnEnd() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.activeAITurnColor() != PlayerColor::NONE; ++i ) {
            client.process();
        }
        if ( client.activeAITurnColor() != PlayerColor::NONE ) {
            return false;
        }

        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkGameFlow( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        auto spectatorTransport = network.createTransport();
        auto badTransport = network.createTransport();
        if ( !hostTransport || !clientTransport || !spectatorTransport || !badTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "test-map", humanColors );
        Network::ClientGameSession client( *clientTransport, "test-map", "Alice", humanColors, true, false );
        Network::ClientGameSession spectator( *spectatorTransport, "test-map", "Watcher", humanColors, false, false, true );
        Network::ClientGameSession badClient( *badTransport, "wrong-map", "Bob", humanColors );

        const Network::Endpoint endpoint{ "127.0.0.1", 24680 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) || !spectator.connect( endpoint ) || !badClient.connect( endpoint ) ) {
            return false;
        }

        for ( int i = 0; i < 12; ++i ) {
            host.process();
            client.process();
            spectator.process();
            badClient.process();
            if ( host.allPlayersJoined() && client.isJoined() && spectator.isJoined() && badClient.isRejected() ) {
                break;
            }
        }

        if ( !host.allPlayersJoined() || !client.isJoined() || !spectator.isJoined() || !badClient.isRejected() || host.joinedPeers().size() != 1
             || host.spectatorPeers().size() != 1 || host.localColor() != humanColors[0] || client.localColor() != humanColors[1]
             || client.playerSlot() != 1 || !spectator.isSpectator() || spectator.localColor() != PlayerColor::NONE ) {
            return false;
        }

        if ( !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 4 && ( client.worldStateUpdates() == 0 || spectator.worldStateUpdates() == 0 ); ++i ) {
            client.process();
            spectator.process();
        }
        if ( !client.isWorldSynced() || client.worldStateUpdates() != 1 || !spectator.isWorldSynced() || spectator.worldStateUpdates() != 1 ) {
            return false;
        }

        Heroes * hostHero = findHeroForColor( humanColors[0] );
        Heroes * clientHero = findHeroForColor( humanColors[1] );
        if ( hostHero == nullptr || clientHero == nullptr ) {
            return false;
        }

        const bool hostWasSleeping = hostHero->Modes( Heroes::SLEEPER );
        const bool clientWasSleeping = clientHero->Modes( Heroes::SLEEPER );

        TurnOrders hostOrders;
        hostOrders.color = humanColors[0];
        if ( !collectHeroActionOrder( hostOrders, *hostHero, OrderType::ToggleSleep ) ) {
            return false;
        }

        TurnOrders clientOrders;
        clientOrders.color = humanColors[1];
        if ( !collectHeroActionOrder( clientOrders, *clientHero, OrderType::ToggleSleep ) ) {
            return false;
        }

        if ( spectator.submitOrders( clientOrders ) ) {
            return false;
        }

        host.beginTurn();
        if ( !host.submitLocalOrders( hostOrders ) || host.allOrdersReady() || host.missingOrderColors() != std::vector<PlayerColor>{ humanColors[1] } ) {
            return false;
        }

        if ( !client.submitOrders( clientOrders ) ) {
            return false;
        }

        for ( int i = 0; i < 6 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() || !host.missingOrderColors().empty() ) {
            return false;
        }

        Settings::Get().setBattleAutoResolve( false );
        std::vector<TurnResolutionResult> hostResults;
        if ( !host.resolveTurn( hostResults, false, false ) || hostResults.size() != 2 || Settings::Get().BattleAutoResolve() ) {
            return false;
        }

        std::vector<TurnResolutionResult> clientResults;
        std::vector<TurnResolutionResult> spectatorResults;
        for ( int i = 0; i < 8; ++i ) {
            client.process();
            spectator.process();
            std::vector<TurnResolutionResult> received = client.takeResolutionResults();
            clientResults.insert( clientResults.end(), received.begin(), received.end() );
            received = spectator.takeResolutionResults();
            spectatorResults.insert( spectatorResults.end(), received.begin(), received.end() );
            if ( clientResults.size() >= 2 && spectatorResults.size() >= 2 ) {
                break;
            }
        }

        if ( clientResults.size() != 2 || spectatorResults.size() != 2 || client.worldStateUpdates() != 1 || spectator.worldStateUpdates() != 1 ) {
            return false;
        }

        const uint32_t updatesBeforeTurnEnd = client.worldStateUpdates();
        const uint32_t spectatorUpdatesBeforeTurnEnd = spectator.worldStateUpdates();
        if ( !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8; ++i ) {
            client.process();
            spectator.process();
            if ( client.worldStateUpdates() > updatesBeforeTurnEnd && spectator.worldStateUpdates() > spectatorUpdatesBeforeTurnEnd ) {
                break;
            }
        }

        if ( client.worldStateUpdates() != 2 || spectator.worldStateUpdates() != 2 ) {
            return false;
        }

        hostHero = findHeroForColor( humanColors[0] );
        clientHero = findHeroForColor( humanColors[1] );
        if ( hostHero == nullptr || clientHero == nullptr || hostHero->Modes( Heroes::SLEEPER ) == hostWasSleeping
             || clientHero->Modes( Heroes::SLEEPER ) == clientWasSleeping ) {
            return false;
        }

        // Battle trace events are broadcast live from the host battle observer.
        Players::SetPlayerControl( humanColors[0], CONTROL_AI );
        Players::SetPlayerControl( humanColors[1], CONTROL_AI );

        Army attacker;
        attacker.SetColor( humanColors[0] );
        attacker.JoinTroop( Monster( Monster::PEASANT ), 20, false );
        attacker.JoinTroop( Monster( Monster::ARCHER ), 8, false );

        Army defender;
        defender.SetColor( humanColors[1] );
        defender.JoinTroop( Monster( Monster::PEASANT ), 15, false );
        defender.JoinTroop( Monster( Monster::ARCHER ), 5, false );

        const int32_t battleTile = findOpenHorizontalRun();
        if ( battleTile < 0 ) {
            return false;
        }

        Battle::Result battleResult;
        {
            const BattleTraceObserverScope observerScope( &host.battleObserver() );
            battleResult = Game::BattleLoader( attacker, defender, battleTile );
        }
        if ( battleResult.attacker == 0 && battleResult.defender == 0 ) {
            return false;
        }

        std::vector<Battle::TraceEvent> clientBattleEvents;
        std::vector<Battle::TraceEvent> spectatorBattleEvents;
        for ( int i = 0; i < 8; ++i ) {
            client.process();
            spectator.process();
            std::vector<Battle::TraceEvent> received = client.takeBattleEvents();
            clientBattleEvents.insert( clientBattleEvents.end(), received.begin(), received.end() );
            received = spectator.takeBattleEvents();
            spectatorBattleEvents.insert( spectatorBattleEvents.end(), received.begin(), received.end() );
            if ( clientBattleEvents.size() >= 3 && spectatorBattleEvents.size() >= 3 ) {
                break;
            }
        }

        if ( spectatorBattleEvents.size() < 3 || spectatorBattleEvents.front().type != Battle::TraceEventType::Setup
             || spectatorBattleEvents.back().type != Battle::TraceEventType::Result || clientBattleEvents.size() < 3
             || clientBattleEvents.front().type != Battle::TraceEventType::Setup
             || clientBattleEvents.back().type != Battle::TraceEventType::Result || clientBattleEvents.front().battleSeed == 0 ) {
            return false;
        }

        for ( const Battle::TraceEvent & event : clientBattleEvents ) {
            if ( event.battleSeed != clientBattleEvents.front().battleSeed ) {
                return false;
            }
        }

        bool sawEntry = false;
        for ( const Battle::TraceEvent & event : clientBattleEvents ) {
            if ( event.type == Battle::TraceEventType::Entry ) {
                sawEntry = true;
                break;
            }
        }
        if ( !sawEntry ) {
            return false;
        }

        const Network::BattleSpectatorStream * spectatorStream = client.spectatorStream();
        if ( spectatorStream == nullptr || !spectatorStream->isFinished() || !spectatorStream->hasResult() || spectatorStream->receivedEntryCount() == 0
             || spectatorStream->result().attacker != battleResult.attacker || spectatorStream->result().defender != battleResult.defender
             || spectatorStream->simulatedResult().attacker != battleResult.attacker
             || spectatorStream->simulatedResult().defender != battleResult.defender ) {
            return false;
        }

        client.shutdown();
        spectator.shutdown();
        badClient.shutdown();
        host.shutdown();
        return true;
    }

    bool testNetworkBotLoopback( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        conf.setBattleAutoResolve( true );
        for ( const PlayerColor color : { PlayerColor::BLUE, PlayerColor::GREEN, PlayerColor::RED, PlayerColor::YELLOW, PlayerColor::ORANGE,
                                          PlayerColor::PURPLE } ) {
            World::Get().GetKingdom( color ).PuzzleMaps().resetTileOrder();
        }
        World::Get().NewDay();

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "bot-loopback-map", humanColors, "HostBot" );
        Network::ClientGameSession client( *clientTransport, "bot-loopback-map", "ClientBot", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24705 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 16 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || client.localColor() != humanColors[1] || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.worldStateUpdates() == 0 ) {
            return false;
        }

        host.setWaitUiCallback( [&client]( const std::string & ) -> bool {
            for ( int i = 0; i < 8; ++i ) {
                client.process();
                Network::PendingResolutionDecision request;
                if ( !client.takePendingResolutionDecision( request ) ) {
                    break;
                }
                const std::vector<DecisionOrder> decisions = Game::Bot::makeDecision( request.prompt, 0xB07B07ULL ^ request.requestId );
                if ( !client.submitResolutionDecision( request.requestId, decisions ) ) {
                    return false;
                }
            }
            return true;
        } );

        uint32_t totalOrders = 0;
        for ( uint32_t day = 0; day < 2; ++day ) {
            if ( day > 0 ) {
                World::Get().NewDay();
                if ( !host.syncWorldState() ) {
                    return false;
                }
                for ( int i = 0; i < 8; ++i ) {
                    client.process();
                }
            }

            host.beginTurn();
            TurnOrders hostOrders;
            Game::Bot::collectOrders( host.localColor(), hostOrders, 0xB07B07ULL, day + 1 );
            TurnOrders clientOrders;
            Game::Bot::collectOrders( client.localColor(), clientOrders, 0xB07B07ULL, day + 1 );
            totalOrders += static_cast<uint32_t>( hostOrders.orders.size() + clientOrders.orders.size() );
            if ( !host.submitLocalOrders( hostOrders ) || !client.submitOrders( clientOrders ) ) {
                return false;
            }
            for ( int i = 0; i < 16 && !host.allOrdersReady(); ++i ) {
                host.process();
                client.process();
            }
            if ( !host.allOrdersReady() ) {
                return false;
            }

            const uint32_t updatesBefore = client.worldStateUpdates();
            std::vector<TurnResolutionResult> results;
            if ( !host.resolveTurn( results, false, true ) || results.size() != 2 ) {
                client.shutdown();
                host.shutdown();
                return false;
            }
            for ( int i = 0; i < 16 && client.worldStateUpdates() == updatesBefore; ++i ) {
                client.process();
                TurnOrders pendingMove;
                while ( client.takePendingLiveMove( pendingMove ) ) {
                }
                client.applyDeferredWorldStates();
            }
            if ( client.worldStateUpdates() == updatesBefore ) {
                client.shutdown();
                host.shutdown();
                return false;
            }
        }

        client.shutdown();
        host.shutdown();
        return totalOrders > 0;
    }

    class StateCorruptingTransport final : public Network::Transport
    {
    public:
        StateCorruptingTransport( std::unique_ptr<Network::Transport> inner, const PlayerColor color )
            : _inner( std::move( inner ) )
            , _color( color )
        {}

        uint32_t corruptionsRemaining{ 0 };

        bool listen( const Network::Endpoint & endpoint ) override
        {
            return _inner->listen( endpoint );
        }

        bool connect( const Network::Endpoint & endpoint ) override
        {
            return _inner->connect( endpoint );
        }

        void shutdown() override
        {
            _inner->shutdown();
        }

        void poll() override
        {
            _inner->poll();
        }

        bool send( const Network::PeerId peer, const Network::Channel channel, const Network::SendMode mode, const std::vector<uint8_t> & payload ) override
        {
            return _inner->send( peer, channel, mode, payload );
        }

        bool broadcast( const Network::Channel channel, const Network::SendMode mode, const std::vector<uint8_t> & payload,
                        const Network::PeerId exceptPeer = Network::INVALID_PEER_ID ) override
        {
            return _inner->broadcast( channel, mode, payload, exceptPeer );
        }

        void disconnect( const Network::PeerId peer ) override
        {
            _inner->disconnect( peer );
        }

        std::vector<Network::Event> takeEvents() override
        {
            std::vector<Network::Event> events = _inner->takeEvents();
            if ( corruptionsRemaining == 0 ) {
                return events;
            }

            for ( Network::Event & event : events ) {
                if ( event.type != Network::Event::Type::MessageReceived ) {
                    continue;
                }

                Network::ProtocolMessage protocolMessage;
                if ( !Network::deserializeProtocolMessage( event.message.payload, protocolMessage )
                     || protocolMessage.type != Network::MessageType::WorldState ) {
                    continue;
                }

                Network::WorldStateMessage worldStateMessage;
                if ( !Network::deserializeWorldStateMessage( protocolMessage.payload, worldStateMessage )
                     || !Game::DeserializeWorldState( worldStateMessage.worldState ) ) {
                    continue;
                }

                World::Get().GetKingdom( _color ).AddFundsResource( Funds( Resource::GOLD, 77 ) );
                worldStateMessage.worldState = Game::SerializeWorldState();
                protocolMessage.payload = Network::serializeWorldStateMessage( worldStateMessage );
                if ( protocolMessage.payload.empty() ) {
                    continue;
                }
                const std::vector<uint8_t> encodedMessage = Network::serializeProtocolMessage( protocolMessage );
                if ( encodedMessage.empty() ) {
                    continue;
                }

                event.message.payload = encodedMessage;
                --corruptionsRemaining;
                break;
            }
            return events;
        }

        std::vector<Network::PeerId> peers() const override
        {
            return _inner->peers();
        }

        Network::ConnectionDiagnostics connectionDiagnostics( const Network::PeerId peer ) const override
        {
            return _inner->connectionDiagnostics( peer );
        }

        Network::TransportServiceStatus serviceStatus() const override
        {
            return _inner->serviceStatus();
        }

        Network::PortMappingResult portMappingResult() const override
        {
            return _inner->portMappingResult();
        }

    private:
        std::unique_ptr<Network::Transport> _inner;
        PlayerColor _color{ PlayerColor::NONE };
    };

    bool testNetworkStateHashResync( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        conf.setBattleAutoResolve( true );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto rawClientTransport = network.createTransport();
        if ( !hostTransport || !rawClientTransport ) {
            return false;
        }
        auto clientTransport = std::make_unique<StateCorruptingTransport>( std::move( rawClientTransport ), humanColors[0] );
        StateCorruptingTransport & fault = *clientTransport;

        Network::HostGameSession host( *hostTransport, "hash-resync-map", humanColors, "HostHash" );
        Network::ClientGameSession client( *clientTransport, "hash-resync-map", "ClientHash", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24706 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 16 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() ) {
            return false;
        }

        if ( !host.syncWorldState() ) {
            return false;
        }
        client.process();
        host.process();
        if ( host.stateHashMatches() != 1 || host.stateHashMismatches() != 0 || host.stateResyncsStarted() != 0 || client.stateHashMismatchCount() != 0
             || !client.isWorldSynced() || client.lastStateHash() == 0 ) {
            return false;
        }

        const std::vector<uint8_t> expectedState = Game::SerializeWorldState();
        const uint64_t expectedHash = Game::HashAuthoritativeWorldState();
        fault.corruptionsRemaining = 1;
        if ( !host.syncWorldState() ) {
            return false;
        }
        client.process();
        if ( !Game::DeserializeWorldState( expectedState ) ) {
            return false;
        }
        host.process();
        if ( client.stateHashMismatchCount() != 1 || !client.isResyncing() || host.stateHashMismatches() != 1 || host.stateResyncsStarted() != 1
             || host.lastStateMismatch().empty() ) {
            return false;
        }

        client.process();
        if ( client.isResyncing() || client.stateResyncCompletedCount() != 1 || client.lastStateHash() != expectedHash ) {
            return false;
        }
        host.process();
        if ( host.stateResyncFailures() != 0 || host.stateHashMatches() < 2 ) {
            return false;
        }

        fault.corruptionsRemaining = 10;
        if ( !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && !client.isConnectionFailed(); ++i ) {
            client.process();
            host.process();
        }
        if ( host.stateResyncFailures() == 0 || !client.isConnectionFailed() ) {
            return false;
        }

        client.shutdown();
        host.shutdown();
        return true;
    }
    bool testNetworkBotManualPvpPolicy( const std::string & mapPath )
    {
        const auto runScenario = [&mapPath]( const bool pvpBattle, bool & sawInteractiveBattle, bool & battleResolved ) -> bool {
            std::vector<PlayerColor> humanColors;
            if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
                return false;
            }

            Settings & conf = Settings::Get();
            conf.SetGameType( Game::TYPE_NETWORK );
            conf.setBattleAutoResolve( true );

            World & currentWorld = World::Get();
            const int32_t runStart = findOpenHorizontalRun();
            const PlayerColor hostColor = humanColors[0];
            const PlayerColor remoteColor = humanColors[1];
            Heroes * hostHero = findHeroForColor( hostColor );
            Heroes * remoteHero = findHeroForColor( remoteColor );
            if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
                return false;
            }

            hostHero->GetPath().Reset();
            hostHero->SetMove( false );
            remoteHero->GetPath().Reset();
            remoteHero->SetMove( false );
            hostHero->GetArmy().Clean();
            hostHero->GetArmy().JoinTroop( Monster( Monster::PEASANT ), 8, false );
            remoteHero->GetArmy().Clean();
            remoteHero->GetArmy().JoinTroop( Monster( Monster::ARCHER ), 6, false );

            int32_t targetTile = -1;
            if ( pvpBattle ) {
                hostHero->Move2Dest( runStart + 1 );
                remoteHero->Move2Dest( runStart );
                targetTile = hostHero->GetIndex();
            }
            else {
                hostHero->Move2Dest( runStart + 3 );
                remoteHero->Move2Dest( runStart );
                targetTile = runStart + 1;
                Maps::Tile & monsterTile = currentWorld.getTile( targetTile );
                Maps::setMonsterOnTile( monsterTile, Monster( Monster::PEASANT ), 2 );
                Maps::setMonsterOnTileJoinCondition( monsterTile, Monster::JOIN_CONDITION_SKIP );
            }
            currentWorld.ClearFog( hostColor );
            currentWorld.ClearFog( remoteColor );
            currentWorld.resetPathfinder();

            TurnOrders remoteOrders;
            remoteOrders.color = remoteColor;
            if ( !collectHeroActionOrder( remoteOrders, *remoteHero, OrderType::DefaultHeroAction, targetTile ) ) {
                return false;
            }

            Network::LoopbackNetwork network;
            auto hostTransport = network.createTransport();
            auto clientTransport = network.createTransport();
            if ( !hostTransport || !clientTransport ) {
                return false;
            }

            Network::HostGameSession host( *hostTransport, "bot-pvp-policy-map", humanColors, "HostPvP" );
            host.setManualPvpBattlesOnly( true );
            Network::ClientGameSession client( *clientTransport, "bot-pvp-policy-map", "RemotePvP", humanColors );
            const Network::Endpoint endpoint{ "127.0.0.1", 24719 };
            if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
                return false;
            }
            for ( int i = 0; i < 16 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
                host.process();
                client.process();
            }
            if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
                return false;
            }
            client.process();
            host.process();
            if ( !client.submitOrders( remoteOrders ) ) {
                return false;
            }

            host.beginTurn();
            TurnOrders hostOrders;
            hostOrders.color = hostColor;
            if ( !host.submitLocalOrders( hostOrders ) ) {
                return false;
            }
            for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
                host.process();
            }
            if ( !host.allOrdersReady() ) {
                return false;
            }

            sawInteractiveBattle = false;
            int callbacks = 0;
            int battleResponses = 0;
            host.setWaitUiCallback( [&]( const std::string & ) -> bool {
                if ( ++callbacks > 2000 ) {
                    return false;
                }
                for ( int i = 0; i < 8; ++i ) {
                    client.process();
                    Network::PendingResolutionDecision decisionRequest;
                    if ( client.takePendingResolutionDecision( decisionRequest ) ) {
                        const std::vector<DecisionOrder> decisions = Game::Bot::makeDecision( decisionRequest.prompt, 0x1234ULL );
                        client.submitResolutionDecision( decisionRequest.requestId, decisions );
                    }
                    Network::PendingInteractiveBattle start;
                    if ( client.takePendingInteractiveBattle( start ) ) {
                        sawInteractiveBattle = true;
                    }
                    Network::PendingInteractiveBattleTurn turn;
                    if ( client.takePendingInteractiveBattleTurn( turn ) ) {
                        Battle::CommandBatch batch;
                        batch.turnNumber = turn.turnNumber;
                        batch.unitUid = turn.unitUid;
                        batch.commands.emplace_back( Battle::Command::RETREAT );
                        if ( client.submitBattleTurnResponse( turn.battleId, batch ) ) {
                            ++battleResponses;
                        }
                    }
                }
                return true;
            } );

            std::vector<TurnResolutionResult> results;
            host.resolveTurn( results, false, false );
            for ( int i = 0; i < 16; ++i ) {
                client.process();
            }

            battleResolved = false;
            for ( const TurnResolutionResult & result : results ) {
                if ( !result.battles.empty() ) {
                    battleResolved = true;
                }
            }
            if ( ( pvpBattle && battleResponses == 0 ) || ( !pvpBattle && battleResponses != 0 ) ) {
                battleResolved = false;
            }
            client.shutdown();
            host.shutdown();
            return battleResolved;
        };

        bool pvpInteractive = false;
        bool pvpResolved = false;
        if ( !runScenario( true, pvpInteractive, pvpResolved ) || !pvpInteractive || !pvpResolved ) {
            return false;
        }

        bool neutralInteractive = false;
        bool neutralResolved = false;
        if ( !runScenario( false, neutralInteractive, neutralResolved ) || neutralInteractive || !neutralResolved ) {
            return false;
        }

        return true;
    }

    bool testNetworkStateHashResyncPendingDecision( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        conf.setBattleAutoResolve( true );

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        Heroes * hostHero = findHeroForColor( hostColor );
        Heroes * remoteHero = findHeroForColor( remoteColor );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }

        const int32_t remoteHeroId = remoteHero->GetID();
        hostHero->GetPath().Reset();
        hostHero->SetMove( false );
        remoteHero->GetPath().Reset();
        remoteHero->SetMove( false );
        remoteHero->Move2Dest( runStart );
        const int32_t targetTile = runStart + 1;
        currentWorld.getTile( targetTile ).setMainObjectType( MP2::OBJ_ARENA );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();
        const int remoteDefenseBefore = remoteHero->GetDefense();

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto rawClientTransport = network.createTransport();
        if ( !hostTransport || !rawClientTransport ) {
            return false;
        }
        auto clientTransport = std::make_unique<StateCorruptingTransport>( std::move( rawClientTransport ), hostColor );

        Network::HostGameSession host( *hostTransport, "hash-resync-decision-map", humanColors, "HostResyncDecision" );
        Network::ClientGameSession client( *clientTransport, "hash-resync-decision-map", "ClientResyncDecision", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24717 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 16 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        client.process();
        host.process();
        if ( host.stateHashMatches() != 1 || host.stateHashMismatches() != 0 || client.localColor() != remoteColor ) {
            return false;
        }

        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        PlayerOrder actionOrder;
        actionOrder.type = OrderType::DefaultHeroAction;
        actionOrder.heroId = remoteHeroId;
        actionOrder.tileIndex = targetTile;
        remoteOrders.orders.push_back( actionOrder );
        if ( !client.submitOrders( remoteOrders ) ) {
            return false;
        }

        host.beginTurn();
        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        clientTransport->corruptionsRemaining = 1;
        if ( !host.syncWorldState() ) {
            return false;
        }
        client.process();

        bool receivedRequest = false;
        bool sentResponse = false;
        ResolutionPromptType requestType = ResolutionPromptType::TextButtons;
        host.setWaitUiCallback( [&]( const std::string & ) -> bool {
            for ( int i = 0; i < 16 && !sentResponse; ++i ) {
                client.process();
                Network::PendingResolutionDecision request;
                if ( client.takePendingResolutionDecision( request ) ) {
                    receivedRequest = true;
                    requestType = request.prompt.type;
                    if ( !request.worldState.empty() && !client.applyResolutionPromptWorldState( request.worldState ) ) {
                        return false;
                    }

                    DecisionOrder decision;
                    decision.type = DecisionType::IntegerChoice;
                    decision.value = Skill::Primary::DEFENSE;
                    decision.accepted = true;
                    sentResponse = client.submitResolutionDecision( request.requestId, std::vector<DecisionOrder>{ decision } );
                }
            }
            return true;
        } );

        std::vector<TurnResolutionResult> results;
        if ( !host.resolveTurn( results, false, true ) || results.size() != 2 ) {
            return false;
        }
        const uint32_t updatesBefore = client.worldStateUpdates();
        for ( int i = 0; i < 16 && client.worldStateUpdates() == updatesBefore; ++i ) {
            client.process();
            TurnOrders liveMove;
            while ( client.takePendingLiveMove( liveMove ) ) {
            }
            client.applyDeferredWorldStates();
        }
        host.process();

        Heroes * resolvedHero = currentWorld.GetHeroes( remoteHeroId );
        const bool applied = resolvedHero != nullptr && resolvedHero->GetDefense() == remoteDefenseBefore + 1;
        const bool recovered = host.stateHashMismatches() >= 1 && host.stateResyncsStarted() >= 1 && host.stateResyncFailures() == 0
                               && client.stateHashMismatchCount() >= 1 && client.stateResyncCompletedCount() >= 1 && !client.isResyncing()
                               && host.stateHashMatches() >= 2;

        client.shutdown();
        host.shutdown();
        return receivedRequest && sentResponse && requestType == ResolutionPromptType::ArenaSkill && applied && recovered;
    }

    bool testNetworkStateHashResyncSpectator( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        conf.setBattleAutoResolve( true );

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        auto rawSpectatorTransport = network.createTransport();
        if ( !hostTransport || !clientTransport || !rawSpectatorTransport ) {
            return false;
        }
        auto spectatorTransport = std::make_unique<StateCorruptingTransport>( std::move( rawSpectatorTransport ), humanColors[0] );
        StateCorruptingTransport & fault = *spectatorTransport;

        Network::HostGameSession host( *hostTransport, "hash-resync-spectator-map", humanColors, "HostSpectatorHash" );
        Network::ClientGameSession client( *clientTransport, "hash-resync-spectator-map", "ClientSpectatorHash", humanColors );
        Network::ClientGameSession spectator( *spectatorTransport, "hash-resync-spectator-map", "SpectatorHash", humanColors, false, false, true );
        const Network::Endpoint endpoint{ "127.0.0.1", 24718 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) || !spectator.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 16 && ( !host.allPlayersJoined() || !client.isJoined() || !spectator.isJoined() ); ++i ) {
            host.process();
            client.process();
            spectator.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !spectator.isJoined() || !spectator.isSpectator() || !host.syncWorldState() ) {
            return false;
        }
        client.process();
        spectator.process();
        host.process();
        if ( host.stateHashMatches() < 2 || host.stateHashMismatches() != 0 || !host.allPeersHashVerified() || spectator.lastStateHash() == 0 ) {
            return false;
        }

        fault.corruptionsRemaining = 1;
        if ( !host.syncWorldState() ) {
            return false;
        }
        client.process();
        spectator.process();
        host.process();
        if ( host.stateHashMismatches() != 1 || host.stateResyncsStarted() != 1 || host.stateResyncFailures() != 0 || spectator.stateHashMismatchCount() != 1
             || !spectator.isResyncing() ) {
            return false;
        }

        spectator.process();
        host.process();
        if ( !spectator.isWorldSynced() || spectator.isResyncing() || spectator.stateResyncCompletedCount() != 1 || host.stateResyncFailures() != 0
             || !host.allPeersHashVerified() || spectator.lastStateHash() != client.lastStateHash() ) {
            return false;
        }

        spectator.shutdown();
        client.shutdown();
        host.shutdown();
        return true;
    }

    bool testMarketplaceTradeHelper( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Kingdom & kingdom = currentWorld.GetKingdom( humanColors[0] );
        kingdom.AddFundsResource( Funds( Resource::WOOD, 5 ) );

        const uint64_t beforeHash = Game::HashWorldState();
        if ( applyMarketplaceTrade( kingdom, Resource::GOLD, Resource::WOOD, 100000000U, 1 ) || Game::HashWorldState() != beforeHash ) {
            return false;
        }

        TurnOrders rejectedOrders;
        rejectedOrders.color = humanColors[0];
        setActiveOrderCollection( &rejectedOrders );
        const bool rejectedExecute = executeMarketplaceTrade( kingdom, Resource::GOLD, Resource::WOOD, 100000000U, 1 );
        setActiveOrderCollection( nullptr );
        if ( rejectedExecute || !rejectedOrders.empty() || Game::HashWorldState() != beforeHash ) {
            return false;
        }

        const int32_t woodBefore = kingdom.GetFunds().wood;
        const int32_t goldBefore = kingdom.GetFunds().gold;
        const std::vector<uint8_t> preState = Game::SerializeWorldState();
        const uint64_t preHash = Game::HashWorldState();

        TurnOrders orders;
        orders.color = humanColors[0];
        setActiveOrderCollection( &orders );
        const bool traded = executeMarketplaceTrade( kingdom, Resource::WOOD, Resource::GOLD, 2, 14 );
        setActiveOrderCollection( nullptr );

        const uint64_t postHash = Game::HashWorldState();
        if ( !traded || orders.orders.size() != 1 || orders.orders[0].type != OrderType::MarketplaceTrade || orders.orders[0].objectIndex != Resource::WOOD
             || orders.orders[0].secondaryIndex != Resource::GOLD || orders.orders[0].count != 2 || orders.orders[0].count2 != 14
             || static_cast<int32_t>( kingdom.GetFunds().wood ) != woodBefore - 2 || static_cast<int32_t>( kingdom.GetFunds().gold ) != goldBefore + 14
             || postHash == preHash ) {
            return false;
        }

        if ( !Game::DeserializeWorldState( preState ) ) {
            return false;
        }

        TurnResolutionResult result;
        return Game::ResolveTurnOrders( orders, result, false ) == fheroes2::GameMode::CANCEL && Game::HashWorldState() == postHash;
    }

    bool testBlockedOccupiedTile( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }

        Heroes * hero0 = findHeroForColor( humanColors[0] );
        Heroes * hero1 = findHeroForColor( humanColors[1] );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }

        relocateHeroesToOpenRun( *hero0, *hero1, runStart );
        const int32_t destination = runStart + 2;

        TurnOrders orders0;
        orders0.color = humanColors[0];
        if ( !collectHeroMoveOrder( orders0, *hero0, destination ) ) {
            return false;
        }

        TurnOrders orders1;
        orders1.color = humanColors[1];
        if ( !collectHeroMoveOrder( orders1, *hero1, destination ) ) {
            return false;
        }

        const PlayerOrder * order1 = orders1.findHeroMove( hero1->GetID() );
        if ( order1 == nullptr || order1->path.size() < 2 ) {
            return false;
        }

        const int32_t player1Start = hero1->GetIndex();
        TurnResolutionResult result0;
        if ( Game::ResolveTurnOrders( orders0, result0, false ) != fheroes2::GameMode::CANCEL || result0.isPathBlocked( hero0->GetID() )
             || hero0->GetIndex() != destination ) {
            return false;
        }

        TurnResolutionResult result1;
        if ( Game::ResolveTurnOrders( orders1, result1, false ) != fheroes2::GameMode::CANCEL ) {
            return false;
        }

        return result1.isPathBlocked( hero1->GetID() ) && hero1->isActive() && hero1->GetIndex() == destination + 1 && hero1->GetIndex() != player1Start
               && currentWorld.getTile( hero1->GetIndex() ).getHero() == hero1;
    }

    bool testBlockedDestinationChanged( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }

        Heroes * hero0 = findHeroForColor( humanColors[0] );
        Heroes * hero1 = findHeroForColor( humanColors[1] );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }

        relocateHeroesToOpenRun( *hero0, *hero1, runStart );
        const int32_t destination = runStart + 2;

        TurnOrders orders;
        orders.color = humanColors[0];
        if ( !collectHeroMoveOrder( orders, *hero0, destination ) ) {
            return false;
        }

        PlayerOrder * order = orders.findHeroMove( hero0->GetID() );
        if ( order == nullptr || order->path.size() < 2 ) {
            return false;
        }

        order->destinationObjectOwner = ( order->destinationObjectOwner == PlayerColor::NONE ? PlayerColor::BLUE : PlayerColor::NONE );

        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        return mode == fheroes2::GameMode::CANCEL && result.isPathBlocked( hero0->GetID() ) && hero0->isActive() && hero0->GetIndex() == destination - 1;
    }

    bool testScriptedSimultaneousTurns( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }

        Heroes * hero0 = findHeroForColor( humanColors[0] );
        Heroes * hero1 = findHeroForColor( humanColors[1] );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }

        const int32_t hero0Id = hero0->GetID();
        const int32_t hero1Id = hero1->GetID();
        const PlayerColor color0 = hero0->GetColor();
        const PlayerColor color1 = hero1->GetColor();
        relocateHeroesToOpenRun( *hero0, *hero1, runStart );

        for ( int turn = 0; turn < 3; ++turn ) {
            if ( turn > 0 ) {
                currentWorld.NewDay();
            }

            for ( const PlayerColor color : { color0, color1 } ) {
                currentWorld.ClearFog( color );
                Kingdom & kingdom = currentWorld.GetKingdom( color );
                kingdom.ActionBeforeTurn();
                kingdom.ActionNewDayResourceUpdate( nullptr );
            }

            Heroes * first = currentWorld.GetHeroes( hero0Id );
            Heroes * second = currentWorld.GetHeroes( hero1Id );
            if ( first == nullptr || second == nullptr ) {
                return false;
            }

            const int32_t firstStart = first->GetIndex();
            const int32_t secondStart = second->GetIndex();

            TurnOrders orders0;
            orders0.color = color0;
            TurnOrders orders1;
            orders1.color = color1;
            int32_t destination0 = -1;
            int32_t destination1 = -1;

            if ( !makeOrderFromCandidates( orders0, *first, { runStart, runStart + 1 }, destination0 )
                 || !makeOrderFromCandidates( orders1, *second, { runStart + 4, runStart + 3 }, destination1 ) ) {
                return false;
            }

            TurnResolutionResult result0;
            TurnResolutionResult result1;
            const fheroes2::GameMode mode0 = Game::ResolveTurnOrders( orders0, result0, false );
            const fheroes2::GameMode mode1 = Game::ResolveTurnOrders( orders1, result1, false );

            if ( mode0 != fheroes2::GameMode::CANCEL || mode1 != fheroes2::GameMode::CANCEL || result0.isPathBlocked( hero0Id )
                 || result1.isPathBlocked( hero1Id ) || !first->isActive() || !second->isActive() || first->GetIndex() != destination0
                 || second->GetIndex() != destination1 || first->GetIndex() == firstStart || second->GetIndex() == secondStart ) {
                return false;
            }

            if ( currentWorld.CountDay() != static_cast<uint32_t>( turn + 1 ) ) {
                return false;
            }

            const uint64_t stateHash = Game::HashWorldState();
            const std::vector<uint8_t> stateBytes = Game::SerializeWorldState();
            if ( stateBytes.empty() || !Game::DeserializeWorldState( stateBytes ) || Game::HashWorldState() != stateHash ) {
                return false;
            }
        }

        return true;
    }

    bool testSimultaneousSessionRestoresWindows( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        World & currentWorld = World::Get();
        Heroes * hero0 = findHeroForColor( humanColors[0] );
        if ( hero0 == nullptr ) {
            return false;
        }

        const int32_t hero0Id = hero0->GetID();
        const bool wasSleeping = hero0->Modes( Heroes::SLEEPER );
        const uint64_t initialHash = Game::HashWorldState();

        const int32_t player0GoldBefore = currentWorld.GetKingdom( humanColors[0] ).GetFunds().gold;
        const int32_t player1WoodBefore = currentWorld.GetKingdom( humanColors[1] ).GetFunds().wood;

        bool player0SawInitialState = false;
        bool player1SawRestoredState = false;

        SimultaneousTurnSessionCallbacks callbacks;
        callbacks.collectOrders = [&]( const PlayerColor color, TurnOrders & orders, const bool ) -> fheroes2::GameMode {
            if ( color == humanColors[0] ) {
                player0SawInitialState = ( Game::HashWorldState() == initialHash );

                Heroes * hero = World::Get().GetHeroes( hero0Id );
                if ( hero != nullptr ) {
                    collectHeroActionOrder( orders, *hero, OrderType::ToggleSleep );
                }

                // Unrecorded temporary mutation must be discarded before player 1's window.
                World::Get().GetKingdom( color ).AddFundsResource( Funds( Resource::GOLD, 999 ) );
            }
            else if ( color == humanColors[1] ) {
                player1SawRestoredState = ( Game::HashWorldState() == initialHash );

                // Unrecorded temporary mutation must be discarded before resolution.
                World::Get().GetKingdom( color ).AddFundsResource( Funds( Resource::WOOD, 321 ) );
            }

            return fheroes2::GameMode::END_TURN;
        };

        const SimultaneousTurnSessionResult result = RunSimultaneousTurnSession( humanColors, false, false, std::move( callbacks ) );

        const Heroes * heroAfter = currentWorld.GetHeroes( hero0Id );
        if ( heroAfter == nullptr ) {
            return false;
        }

        const bool stateRestored = player0SawInitialState && player1SawRestoredState;
        const bool ordersResolved = result.mode == fheroes2::GameMode::END_TURN && result.collectedColors.size() == humanColors.size()
                                    && result.resolutionResults.size() == humanColors.size();
        const bool sleepToggled = heroAfter->Modes( Heroes::SLEEPER ) != wasSleeping;
        const bool tempMutationsDiscarded = currentWorld.GetKingdom( humanColors[0] ).GetFunds().gold == player0GoldBefore
                                            && currentWorld.GetKingdom( humanColors[1] ).GetFunds().wood == player1WoodBefore;

        return stateRestored && ordersResolved && sleepToggled && tempMutationsDiscarded;
    }

    bool testSimultaneousSessionBlockedOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }

        Heroes * hero0 = findHeroForColor( humanColors[0] );
        Heroes * hero1 = findHeroForColor( humanColors[1] );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }

        const int32_t hero0Id = hero0->GetID();
        const int32_t hero1Id = hero1->GetID();
        const int32_t hero1Start = runStart + 4;
        const int32_t destination = runStart + 2;
        relocateHeroesToOpenRun( *hero0, *hero1, runStart );

        SimultaneousTurnSessionCallbacks callbacks;
        callbacks.collectOrders = [&]( const PlayerColor color, TurnOrders & orders, const bool ) -> fheroes2::GameMode {
            const int32_t heroId = ( color == humanColors[0] ? hero0Id : hero1Id );
            Heroes * hero = currentWorld.GetHeroes( heroId );
            if ( hero == nullptr ) {
                return fheroes2::GameMode::MAIN_MENU;
            }

            if ( !collectHeroMoveOrder( orders, *hero, destination ) ) {
                return fheroes2::GameMode::MAIN_MENU;
            }

            return fheroes2::GameMode::END_TURN;
        };

        const SimultaneousTurnSessionResult result = RunSimultaneousTurnSession( humanColors, false, false, std::move( callbacks ) );
        if ( result.mode != fheroes2::GameMode::END_TURN || result.resolutionResults.size() != 2 ) {
            return false;
        }

        const Heroes * resolvedHero0 = currentWorld.GetHeroes( hero0Id );
        const Heroes * resolvedHero1 = currentWorld.GetHeroes( hero1Id );
        if ( resolvedHero0 == nullptr || resolvedHero1 == nullptr ) {
            return false;
        }

        return !result.resolutionResults[0].isPathBlocked( hero0Id ) && resolvedHero0->isActive() && resolvedHero0->GetIndex() == destination
               && result.resolutionResults[1].isPathBlocked( hero1Id ) && resolvedHero1->isActive() && resolvedHero1->GetIndex() == destination + 1
               && resolvedHero1->GetIndex() != hero1Start;
    }

    bool testSerializationInvalidInputs( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        TurnOrders valid;
        valid.color = humanColors[0];
        PlayerOrder order;
        order.type = OrderType::ToggleSleep;
        order.heroId = 7;
        order.tileIndex = 123;
        valid.orders.push_back( order );

        const std::vector<uint8_t> bytes = serializeTurnOrders( valid );
        if ( bytes.empty() ) {
            return false;
        }

        TurnOrders out;
        if ( deserializeTurnOrders( {}, out ) ) {
            return false;
        }

        std::vector<uint8_t> wrongVersion = bytes;
        wrongVersion[0] = static_cast<uint8_t>( wrongVersion[0] + 1 );
        if ( deserializeTurnOrders( wrongVersion, out ) ) {
            return false;
        }

        std::vector<uint8_t> zeroVersion = bytes;
        zeroVersion[0] = 0;
        if ( deserializeTurnOrders( zeroVersion, out ) ) {
            return false;
        }

        const std::vector<uint8_t> versionOnly( bytes.begin(), bytes.begin() + 1 );
        if ( deserializeTurnOrders( versionOnly, out ) ) {
            return false;
        }

        std::vector<uint8_t> halfway( bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>( bytes.size() / 2 ) );
        if ( deserializeTurnOrders( halfway, out ) ) {
            return false;
        }

        std::vector<uint8_t> truncated = bytes;
        truncated.pop_back();
        if ( deserializeTurnOrders( truncated, out ) ) {
            return false;
        }

        std::vector<uint8_t> trailing = bytes;
        trailing.push_back( 0 );
        trailing.push_back( 0xFF );
        if ( deserializeTurnOrders( trailing, out ) ) {
            return false;
        }

        return deserializeTurnOrders( bytes, out ) && out.orders.size() == 1 && out.orders[0].type == OrderType::ToggleSleep && out.orders[0].heroId == 7;
    }

    bool testDecisionNegativeGuards( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        // Wrong provided type must not be consumed by a button decision.
        TurnResolutionResult mismatchResult;
        std::vector<DecisionOrder> mismatchQueue;
        DecisionOrder wrongType;
        wrongType.type = DecisionType::IntegerChoice;
        wrongType.value = 5;
        mismatchQueue.push_back( wrongType );

        bool wrongTypeLeftUnconsumed = false;
        {
            const ResolutionDecisionScope scope( mismatchResult, &mismatchQueue );
            const int answer = fheroes2::showStandardTextMessage( "test", "yes or no", Dialog::YES | Dialog::NO );
            DecisionOrder consumed;
            wrongTypeLeftUnconsumed = ( answer == Dialog::NO ) && mismatchResult.decisions.empty()
                                       && consumeResolutionDecision( DecisionType::IntegerChoice, consumed ) && consumed.value == 5
                                       && mismatchResult.decisions.size() == 1;
        }
        if ( !wrongTypeLeftUnconsumed ) {
            return false;
        }

        // A button decision whose value is not one of the shown buttons must not be consumed.
        TurnResolutionResult invalidButtonResult;
        std::vector<DecisionOrder> invalidButtonQueue;
        DecisionOrder cancelChoice;
        cancelChoice.type = DecisionType::ButtonChoice;
        cancelChoice.value = Dialog::CANCEL;
        invalidButtonQueue.push_back( cancelChoice );

        bool invalidButtonLeftUnconsumed = false;
        {
            const ResolutionDecisionScope scope( invalidButtonResult, &invalidButtonQueue );
            const int firstAnswer = fheroes2::showStandardTextMessage( "test", "yes or no", Dialog::YES | Dialog::NO );
            const int secondAnswer = fheroes2::showStandardTextMessage( "test", "yes, no or cancel", Dialog::YES | Dialog::NO | Dialog::CANCEL );
            invalidButtonLeftUnconsumed = firstAnswer == Dialog::NO && secondAnswer == Dialog::CANCEL && invalidButtonResult.decisions.size() == 1
                                          && invalidButtonResult.decisions[0].value == Dialog::CANCEL;
        }
        if ( !invalidButtonLeftUnconsumed ) {
            return false;
        }

        // Exhausted queue falls back to the headless default and does not invent decisions.
        TurnResolutionResult exhaustedResult;
        std::vector<DecisionOrder> oneDecision;
        DecisionOrder yes;
        yes.type = DecisionType::ButtonChoice;
        yes.value = Dialog::YES;
        oneDecision.push_back( yes );

        bool exhaustionOk = false;
        {
            const ResolutionDecisionScope scope( exhaustedResult, &oneDecision );
            const int first = fheroes2::showStandardTextMessage( "test", "first", Dialog::YES | Dialog::NO );
            const int second = fheroes2::showStandardTextMessage( "test", "second", Dialog::YES | Dialog::NO );
            exhaustionOk = first == Dialog::YES && second == Dialog::NO && exhaustedResult.decisions.size() == 1;
        }
        if ( !exhaustionOk ) {
            return false;
        }

        // Decisions are consumed strictly in FIFO order. A later decision must not
        // be consumed by an earlier different-type dialog.
        TurnResolutionResult outOfOrderResult;
        std::vector<DecisionOrder> outOfOrderQueue;
        DecisionOrder queuedYes;
        queuedYes.type = DecisionType::ButtonChoice;
        queuedYes.value = Dialog::YES;
        DecisionOrder queuedCount;
        queuedCount.type = DecisionType::IntegerChoice;
        queuedCount.value = 9;
        queuedCount.accepted = true;
        outOfOrderQueue.push_back( queuedYes );
        outOfOrderQueue.push_back( queuedCount );

        bool outOfOrderOk = false;
        {
            const ResolutionDecisionScope scope( outOfOrderResult, &outOfOrderQueue );

            int32_t selectedBefore = -1;
            const bool countBeforeButton = Dialog::SelectCount( "test count", 1, 10, selectedBefore );

            const int buttonAnswer = fheroes2::showStandardTextMessage( "test", "queued button", Dialog::YES | Dialog::NO );

            int32_t selectedAfter = 0;
            const bool countAfterButton = Dialog::SelectCount( "test count", 1, 10, selectedAfter );

            const int exhaustedDefault = fheroes2::showStandardTextMessage( "test", "exhausted", Dialog::YES | Dialog::NO );

            outOfOrderOk = !countBeforeButton && selectedBefore == -1 && buttonAnswer == Dialog::YES && countAfterButton && selectedAfter == 9
                           && exhaustedDefault == Dialog::NO && outOfOrderResult.decisions.size() == 2
                           && outOfOrderResult.decisions[0].type == DecisionType::ButtonChoice && outOfOrderResult.decisions[0].value == Dialog::YES
                           && outOfOrderResult.decisions[1].type == DecisionType::IntegerChoice && outOfOrderResult.decisions[1].value == 9;
        }
        if ( !outOfOrderOk ) {
            return false;
        }

        // Direct interactive recording helpers record choices inside a resolution
        // scope, ignore informational dialogs, and ignore calls outside any scope.
        DecisionOrder integerRecorded;
        integerRecorded.type = DecisionType::IntegerChoice;
        integerRecorded.value = 3;
        integerRecorded.accepted = true;

        TurnResolutionResult recordedResult;
        {
            const ResolutionDecisionScope scope( recordedResult, nullptr );
            recordDialogButtonDecision( Dialog::YES | Dialog::NO, Dialog::YES );
            recordDialogButtonDecision( Dialog::OK, Dialog::OK );
            recordDialogButtonDecision( Dialog::ZERO, Dialog::ZERO );
            recordResolutionDecision( integerRecorded );
        }
        recordDialogButtonDecision( Dialog::YES | Dialog::NO, Dialog::NO );
        recordResolutionDecision( integerRecorded );

        return recordedResult.decisions.size() == 2 && recordedResult.decisions[0].type == DecisionType::ButtonChoice
               && recordedResult.decisions[0].value == Dialog::YES && recordedResult.decisions[1].type == DecisionType::IntegerChoice
               && recordedResult.decisions[1].value == 3;
    }

    bool testOrderFailurePaths( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        World & currentWorld = World::Get();
        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        TurnOrders collectionOrders;
        collectionOrders.color = hero->GetColor();
        const bool invalidDestinationRejected = !collectHeroMoveOrder( collectionOrders, *hero, static_cast<int32_t>( currentWorld.getSize() + 100 ) );
        TurnOrders wrongColorOrders;
        wrongColorOrders.color = humanColors[1];
        const bool wrongColorActionRejected = !collectHeroActionOrder( wrongColorOrders, *hero, OrderType::ToggleSleep );
        const bool moveAsActionRejected = !collectHeroActionOrder( collectionOrders, *hero, OrderType::MoveHero );
        const bool removeMissingRejected = !removeHeroMoveOrder( collectionOrders, 999999 );

        TurnOrders stripOrders;
        PlayerOrder moveToStrip;
        moveToStrip.type = OrderType::MoveHero;
        moveToStrip.heroId = hero->GetID();
        stripOrders.orders.push_back( moveToStrip );
        PlayerOrder sleepToKeep;
        sleepToKeep.type = OrderType::ToggleSleep;
        sleepToKeep.heroId = hero->GetID();
        stripOrders.orders.push_back( sleepToKeep );
        removeAllHeroMoveOrders( stripOrders );
        const bool moveOrdersStripped = stripOrders.orders.size() == 1 && stripOrders.orders.front().type == OrderType::ToggleSleep;

        const uint64_t initialHash = Game::HashWorldState();

        TurnOrders invalidOrders;
        invalidOrders.color = humanColors[0];

        PlayerOrder missingHero;
        missingHero.type = OrderType::MoveHero;
        missingHero.heroId = 999999;
        missingHero.tileIndex = hero->GetIndex();
        invalidOrders.orders.push_back( missingHero );

        PlayerOrder emptyPath;
        emptyPath.type = OrderType::MoveHero;
        emptyPath.heroId = hero->GetID();
        emptyPath.tileIndex = hero->GetIndex();
        invalidOrders.orders.push_back( emptyPath );

        PlayerOrder missingCastle;
        missingCastle.type = OrderType::BuildCastle;
        missingCastle.tileIndex = -1;
        missingCastle.objectIndex = BUILD_THIEVESGUILD;
        invalidOrders.orders.push_back( missingCastle );

        PlayerOrder unaffordableTrade;
        unaffordableTrade.type = OrderType::MarketplaceTrade;
        unaffordableTrade.objectIndex = Resource::GOLD;
        unaffordableTrade.secondaryIndex = Resource::WOOD;
        unaffordableTrade.count = 100000000U;
        unaffordableTrade.count2 = 1;
        invalidOrders.orders.push_back( unaffordableTrade );

        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( invalidOrders, result, false );
        const bool unchanged = ( Game::HashWorldState() == initialHash );
        if ( !invalidDestinationRejected || !wrongColorActionRejected || !moveAsActionRejected || !removeMissingRejected || !moveOrdersStripped
             || mode != fheroes2::GameMode::CANCEL || !unchanged || !result.isPathBlocked( hero->GetID() ) ) {
            return false;
        }

        // A valid action order attributed to the wrong player must be ignored.
        PlayerOrder wrongColorAction;
        wrongColorAction.type = OrderType::ToggleSleep;
        wrongColorAction.heroId = hero->GetID();
        wrongColorAction.tileIndex = hero->GetIndex();
        wrongColorOrders.orders.push_back( wrongColorAction );

        TurnResolutionResult wrongColorResult;
        if ( Game::ResolveTurnOrders( wrongColorOrders, wrongColorResult, false ) != fheroes2::GameMode::CANCEL || Game::HashWorldState() != initialHash
             || !wrongColorResult.blockedHeroIds.empty() ) {
            return false;
        }

        // Management orders must not mutate state when the kingdom cannot pay.
        bool insufficientFundsOk = false;
        for ( const PlayerColor color : humanColors ) {
            Kingdom & kingdom = currentWorld.GetKingdom( color );
            for ( Castle * castle : kingdom.GetCastles() ) {
                if ( castle == nullptr ) {
                    continue;
                }

                configureCastle( *castle, { BUILD_CASTLE, DWELLING_MONSTER1 } );
                if ( castle->CheckBuyBuilding( BUILD_THIEVESGUILD ) != BuildingStatus::ALLOW_BUILD ) {
                    continue;
                }

                kingdom.OddFundsResource( kingdom.GetFunds() );
                const uint64_t preHash = Game::HashWorldState();

                TurnOrders unpaidOrders;
                unpaidOrders.color = castle->GetColor();
                PlayerOrder buildOrder;
                buildOrder.type = OrderType::BuildCastle;
                buildOrder.tileIndex = castle->GetIndex();
                buildOrder.objectIndex = BUILD_THIEVESGUILD;
                unpaidOrders.orders.push_back( buildOrder );

                TurnResolutionResult unpaidResult;
                insufficientFundsOk = Game::ResolveTurnOrders( unpaidOrders, unpaidResult, false ) == fheroes2::GameMode::CANCEL
                                      && Game::HashWorldState() == preHash && !castle->isBuild( BUILD_THIEVESGUILD )
                                      && Game::ResolveTurnOrders( unpaidOrders, unpaidResult, false ) == fheroes2::GameMode::CANCEL
                                      && Game::HashWorldState() == preHash;
                break;
            }
            if ( insufficientFundsOk ) {
                break;
            }
        }
        if ( !insufficientFundsOk ) {
            return false;
        }

        // Orders for a dismissed (inactive) hero must be ignored.
        Heroes * dismissedHero = findHeroForColor( humanColors[0] );
        if ( dismissedHero == nullptr ) {
            return false;
        }
        const int32_t dismissedHeroId = dismissedHero->GetID();
        dismissedHero->Dismiss( 0 );
        if ( dismissedHero->isActive() ) {
            return false;
        }

        const uint64_t dismissedHash = Game::HashWorldState();
        TurnOrders dismissedOrders;
        dismissedOrders.color = humanColors[0];
        PlayerOrder dismissedAction;
        dismissedAction.type = OrderType::ToggleSleep;
        dismissedAction.heroId = dismissedHeroId;
        dismissedAction.tileIndex = 0;
        dismissedOrders.orders.push_back( dismissedAction );

        TurnResolutionResult dismissedResult;
        return Game::ResolveTurnOrders( dismissedOrders, dismissedResult, false ) == fheroes2::GameMode::CANCEL
               && Game::HashWorldState() == dismissedHash;
    }

    bool testOrderReplayDeterminism( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }

        Heroes * hero0 = findHeroForColor( humanColors[0] );
        Heroes * hero1 = findHeroForColor( humanColors[1] );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }

        relocateHeroesToOpenRun( *hero0, *hero1, runStart );

        TurnOrders orders;
        orders.color = humanColors[0];
        if ( !collectHeroMoveOrder( orders, *hero0, runStart + 1 ) || !collectHeroActionOrder( orders, *hero0, OrderType::ToggleSleep ) ) {
            return false;
        }

        const std::vector<uint8_t> bytes = serializeTurnOrders( orders );
        TurnOrders decoded;
        if ( bytes.empty() || !deserializeTurnOrders( bytes, decoded ) ) {
            return false;
        }

        const std::vector<uint8_t> preState = Game::SerializeWorldState();
        const uint64_t preHash = Game::HashWorldState();
        if ( preState.empty() || preHash == 0 ) {
            return false;
        }

        TurnResolutionResult firstResult;
        if ( Game::ResolveTurnOrders( decoded, firstResult, false ) != fheroes2::GameMode::CANCEL ) {
            return false;
        }
        const uint64_t postHash = Game::HashWorldState();
        if ( postHash == preHash ) {
            return false;
        }

        for ( int replay = 0; replay < 2; ++replay ) {
            if ( !Game::DeserializeWorldState( preState ) ) {
                return false;
            }

            TurnResolutionResult replayResult;
            if ( Game::ResolveTurnOrders( decoded, replayResult, false ) != fheroes2::GameMode::CANCEL || Game::HashWorldState() != postHash ) {
                return false;
            }
        }

        return true;
    }

    bool testOrderSequenceAndReplacement( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }

        Heroes * hero0 = findHeroForColor( humanColors[0] );
        Heroes * hero1 = findHeroForColor( humanColors[1] );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }

        relocateHeroesToOpenRun( *hero0, *hero1, runStart );
        const bool wasSleeping = hero0->Modes( Heroes::SLEEPER );

        TurnOrders orders;
        orders.color = hero0->GetColor();
        if ( !collectHeroMoveOrder( orders, *hero0, runStart + 1 ) || !collectHeroActionOrder( orders, *hero0, OrderType::ToggleSleep ) ) {
            return false;
        }
        if ( orders.orders.size() != 2 || orders.orders[0].type != OrderType::MoveHero || orders.orders[1].type != OrderType::ToggleSleep ) {
            return false;
        }

        TurnResolutionResult result;
        if ( Game::ResolveTurnOrders( orders, result, false ) != fheroes2::GameMode::CANCEL || hero0->Modes( Heroes::SLEEPER ) == wasSleeping
             || hero0->GetIndex() != runStart + 1 ) {
            return false;
        }

        // Replacing a move order keeps a single latest order and goes to the new destination.
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }
        hero0 = findHeroForColor( humanColors[0] );
        hero1 = findHeroForColor( humanColors[1] );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }
        relocateHeroesToOpenRun( *hero0, *hero1, runStart );

        TurnOrders replacement;
        replacement.color = hero0->GetColor();
        if ( !collectHeroMoveOrder( replacement, *hero0, runStart + 1 ) || !collectHeroMoveOrder( replacement, *hero0, runStart + 2 ) ) {
            return false;
        }
        if ( replacement.orders.size() != 1 || replacement.orders[0].tileIndex != runStart + 2 ) {
            return false;
        }

        TurnResolutionResult replacementResult;
        if ( Game::ResolveTurnOrders( replacement, replacementResult, false ) != fheroes2::GameMode::CANCEL || hero0->GetIndex() != runStart + 2 ) {
            return false;
        }

        if ( !removeHeroMoveOrder( replacement, hero0->GetID() ) || !replacement.empty() ) {
            return false;
        }

        return true;
    }

    bool testBlockedActualMineCaptured( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }

        Heroes * hero0 = findHeroForColor( humanColors[0] );
        Heroes * hero1 = findHeroForColor( humanColors[1] );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }

        relocateHeroesToOpenRun( *hero0, *hero1, runStart );
        const int32_t destination = runStart + 2;
        currentWorld.getTile( destination ).setMainObjectType( MP2::OBJ_MINE );

        TurnOrders orders;
        orders.color = humanColors[0];
        if ( !collectHeroMoveOrder( orders, *hero0, destination ) ) {
            return false;
        }
        const PlayerOrder * order = orders.findHeroMove( hero0->GetID() );
        if ( order == nullptr || order->path.size() < 2 || order->destinationObjectType != MP2::OBJ_MINE ) {
            return false;
        }

        const PlayerColor newOwner = ( order->destinationObjectOwner == PlayerColor::BLUE ? PlayerColor::GREEN : PlayerColor::BLUE );
        currentWorld.CaptureObject( destination, newOwner );

        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        return mode == fheroes2::GameMode::CANCEL && result.isPathBlocked( hero0->GetID() ) && hero0->isActive() && hero0->GetIndex() == destination - 1;
    }

    bool testBlockedActualMonsterRemoved( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }

        Heroes * hero0 = findHeroForColor( humanColors[0] );
        Heroes * hero1 = findHeroForColor( humanColors[1] );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }

        relocateHeroesToOpenRun( *hero0, *hero1, runStart );
        const int32_t destination = runStart + 2;
        currentWorld.getTile( destination ).setMainObjectType( MP2::OBJ_MONSTER );

        TurnOrders orders;
        orders.color = humanColors[0];
        if ( !collectHeroMoveOrder( orders, *hero0, destination ) ) {
            return false;
        }
        const PlayerOrder * order = orders.findHeroMove( hero0->GetID() );
        if ( order == nullptr || order->path.size() < 2 || order->destinationObjectType != MP2::OBJ_MONSTER ) {
            return false;
        }

        // Simulate player 0 killing the monster before this order resolves.
        currentWorld.getTile( destination ).setMainObjectType( MP2::OBJ_NONE );

        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        return mode == fheroes2::GameMode::CANCEL && result.isPathBlocked( hero0->GetID() ) && hero0->isActive() && hero0->GetIndex() == destination - 1;
    }

    bool testNextTurnPathPlanning( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }

        Heroes * hero0 = findHeroForColor( humanColors[0] );
        Heroes * hero1 = findHeroForColor( humanColors[1] );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }
        const int32_t hero0Id = hero0->GetID();
        const int32_t hero1Id = hero1->GetID();
        const PlayerColor heroColor = hero0->GetColor();
        relocateHeroesToOpenRun( *hero0, *hero1, runStart );
        const int32_t destination = runStart + 2;

        // A hero with no movement points can still plan a route for next turn.
        hero0->GetPath().Reset();
        hero0->ResetMovePoints();

        TurnOrders plannedOrders;
        plannedOrders.color = heroColor;
        if ( !collectHeroMoveOrder( plannedOrders, *hero0, destination ) ) {
            return false;
        }
        const PlayerOrder * plannedOrder = plannedOrders.findHeroMove( hero0Id );
        if ( plannedOrder == nullptr || plannedOrder->path.size() < 2 || !plannedOrder->pathShown ) {
            return false;
        }

        Route::Path preview( *hero0 );
        preview.setPath( plannedOrder->path );
        preview.Show();
        if ( !preview.isValidForMovement() || preview.GetAllowedSteps() != 0 || !preview.isShow() ) {
            return false;
        }

        // Resolution keeps the entirely red plan on the hero for the next turn.
        TurnResolutionResult plannedResult;
        if ( Game::ResolveTurnOrders( plannedOrders, plannedResult, false ) != fheroes2::GameMode::CANCEL || plannedResult.isPathBlocked( hero0Id )
             || hero0->GetIndex() != runStart || hero0->GetPath().GetDestinationIndex() != destination || !hero0->GetPath().isShow()
             || hero0->GetPath().GetAllowedSteps() != 0 ) {
            return false;
        }

        const std::vector<uint8_t> plannedState = Game::SerializeWorldState();
        const uint64_t plannedHash = Game::HashWorldState();
        if ( plannedState.empty() || !Game::DeserializeWorldState( plannedState ) ) {
            return false;
        }
        Heroes * plannedHero = currentWorld.GetHeroes( hero0Id );
        if ( plannedHero == nullptr || Game::HashWorldState() != plannedHash || plannedHero->GetPath().GetDestinationIndex() != destination
             || !plannedHero->GetPath().isShow() || plannedHero->GetPath().GetAllowedSteps() != 0 ) {
            return false;
        }

        // Next day the retained plan receives green steps and can be executed.
        currentWorld.NewDay();
        currentWorld.GetKingdom( heroColor ).ActionBeforeTurn();
        plannedHero = currentWorld.GetHeroes( hero0Id );
        if ( plannedHero == nullptr || plannedHero->GetIndex() != runStart || !plannedHero->GetPath().isValidForMovement()
             || plannedHero->GetPath().GetDestinationIndex() != destination || plannedHero->GetPath().GetAllowedSteps() <= 0 ) {
            return false;
        }

        TurnOrders nextTurnOrders;
        nextTurnOrders.color = heroColor;
        if ( !collectHeroMoveOrder( nextTurnOrders, *plannedHero, destination ) ) {
            return false;
        }
        TurnResolutionResult nextTurnResult;
        if ( Game::ResolveTurnOrders( nextTurnOrders, nextTurnResult, false ) != fheroes2::GameMode::CANCEL || nextTurnResult.isPathBlocked( hero0Id )
             || plannedHero->GetIndex() != destination ) {
            return false;
        }

        // A partially executed multi-turn path keeps the red remainder.
        hero0 = currentWorld.GetHeroes( hero0Id );
        hero1 = currentWorld.GetHeroes( hero1Id );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }
        relocateHeroesToOpenRun( *hero0, *hero1, runStart );
        hero0->GetPath().Reset();
        hero0->ResetMovePoints();

        TurnOrders partialOrders;
        partialOrders.color = heroColor;
        const int32_t partialDestination = runStart + 3;
        if ( !collectHeroMoveOrder( partialOrders, *hero0, partialDestination ) ) {
            return false;
        }
        const PlayerOrder * partialOrder = partialOrders.findHeroMove( hero0Id );
        if ( partialOrder == nullptr || partialOrder->path.size() < 2 ) {
            return false;
        }
        const int32_t firstStepIndex = partialOrder->path.front().GetIndex();
        const size_t originalStepCount = partialOrder->path.size();
        hero0->IncreaseMovePoints( partialOrder->path.front().GetPenalty() );

        TurnResolutionResult partialResult;
        if ( Game::ResolveTurnOrders( partialOrders, partialResult, false ) != fheroes2::GameMode::CANCEL || partialResult.isPathBlocked( hero0Id )
             || hero0->GetIndex() != firstStepIndex || hero0->GetPath().empty() || hero0->GetPath().size() != originalStepCount - 1
             || hero0->GetPath().GetDestinationIndex() != partialDestination || !hero0->GetPath().isShow()
             || hero0->GetPath().GetAllowedSteps() != 0 ) {
            return false;
        }

        currentWorld.NewDay();
        currentWorld.GetKingdom( heroColor ).ActionBeforeTurn();
        Heroes * partialHero = currentWorld.GetHeroes( hero0Id );
        if ( partialHero == nullptr || partialHero->GetIndex() != firstStepIndex || !partialHero->GetPath().isValidForMovement()
             || partialHero->GetPath().GetDestinationIndex() != partialDestination || partialHero->GetPath().GetAllowedSteps() <= 0 ) {
            return false;
        }

        TurnOrders remainderOrders;
        remainderOrders.color = heroColor;
        if ( !collectHeroMoveOrder( remainderOrders, *partialHero, partialDestination ) ) {
            return false;
        }
        TurnResolutionResult remainderResult;
        return Game::ResolveTurnOrders( remainderOrders, remainderResult, false ) == fheroes2::GameMode::CANCEL
               && !remainderResult.isPathBlocked( hero0Id ) && partialHero->GetIndex() == partialDestination;
    }

    bool testPlannedPathRefreshAfterAuthoritativeMove( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        Heroes * hero0 = findHeroForColor( humanColors[0] );
        Heroes * hero1 = findHeroForColor( humanColors[1] );
        if ( runStart < 0 || hero0 == nullptr || hero1 == nullptr ) {
            return false;
        }

        relocateHeroesToOpenRun( *hero0, *hero1, runStart );
        const int32_t destination = runStart + 3;
        TurnOrders orders;
        orders.color = hero0->GetColor();
        if ( !collectHeroMoveOrder( orders, *hero0, destination ) ) {
            return false;
        }
        PlayerOrder * order = orders.findHeroMove( hero0->GetID() );
        if ( order == nullptr || !isHeroMoveOrderPathValid( *hero0, *order ) || order->path.front().GetFrom() != runStart ) {
            return false;
        }

        // Simulate an authoritative live move advancing the hero by one tile.
        hero0->Move2Dest( runStart + 1 );
        currentWorld.resetPathfinder();
        if ( isHeroMoveOrderPathValid( *hero0, *order ) ) {
            return false;
        }

        refreshHeroMoveOrders( orders );
        order = orders.findHeroMove( hero0->GetID() );
        if ( order == nullptr || !isHeroMoveOrderPathValid( *hero0, *order ) || order->path.size() != 2
             || order->path.front().GetFrom() != runStart + 1 || order->path.back().GetIndex() != destination || !order->pathShown ) {
            return false;
        }

        // Once the hero reaches the planned destination, the stale order is dropped.
        hero0->Move2Dest( destination );
        currentWorld.resetPathfinder();
        refreshHeroMoveOrders( orders );
        return orders.findHeroMove( hero0->GetID() ) == nullptr;
    }

    bool testRemoteBattleMonsterRemoved( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.size() < 2 ) {
            return false;
        }

        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        const bool previousAutoResolve = conf.BattleAutoResolve();
        conf.setBattleAutoResolve( true );
        struct AutoResolveRestorer
        {
            bool previous;

            ~AutoResolveRestorer()
            {
                Settings::Get().setBattleAutoResolve( previous );
            }
        };
        const AutoResolveRestorer autoResolveRestorer{ previousAutoResolve };

        World & currentWorld = World::Get();
        const int32_t runStart = findOpenHorizontalRun();
        Heroes * hostHero = findHeroForColor( humanColors[0] );
        Heroes * remoteHero = findHeroForColor( humanColors[1] );
        if ( runStart < 0 || hostHero == nullptr || remoteHero == nullptr ) {
            return false;
        }

        const PlayerColor hostColor = humanColors[0];
        const PlayerColor remoteColor = humanColors[1];
        const int32_t remoteHeroId = remoteHero->GetID();
        relocateHeroesToOpenRun( *remoteHero, *hostHero, runStart );

        remoteHero->GetArmy().Clean();
        remoteHero->GetArmy().JoinTroop( Monster( Monster::PEASANT ), 8, false );

        const int32_t targetTile = runStart + 1;
        Maps::Tile & monsterTile = currentWorld.getTile( targetTile );
        Maps::setMonsterOnTile( monsterTile, Monster( Monster::PEASANT ), 2 );
        Maps::setMonsterOnTileJoinCondition( monsterTile, Monster::JOIN_CONDITION_SKIP );
        currentWorld.ClearFog( remoteColor );
        currentWorld.resetPathfinder();

        Network::LoopbackNetwork network;
        auto hostTransport = network.createTransport();
        auto clientTransport = network.createTransport();
        if ( !hostTransport || !clientTransport ) {
            return false;
        }

        Network::HostGameSession host( *hostTransport, "remote-battle-map", humanColors, "HostBattle" );
        Network::ClientGameSession client( *clientTransport, "remote-battle-map", "RemoteBattle", humanColors );
        const Network::Endpoint endpoint{ "127.0.0.1", 24696 };
        if ( !host.start( endpoint ) || !client.connect( endpoint ) ) {
            return false;
        }
        for ( int i = 0; i < 12 && ( !host.allPlayersJoined() || !client.isJoined() ); ++i ) {
            host.process();
            client.process();
        }
        if ( !host.allPlayersJoined() || !client.isJoined() || !host.syncWorldState() ) {
            return false;
        }
        for ( int i = 0; i < 8 && client.worldStateUpdates() == 0; ++i ) {
            client.process();
        }
        if ( client.localColor() != remoteColor || currentWorld.GetHeroes( remoteHeroId ) == nullptr ) {
            return false;
        }

        TurnOrders remoteOrders;
        remoteOrders.color = remoteColor;
        if ( !collectHeroMoveOrder( remoteOrders, *currentWorld.GetHeroes( remoteHeroId ), targetTile ) || !client.submitOrders( remoteOrders ) ) {
            return false;
        }

        host.beginTurn();
        TurnOrders hostOrders;
        hostOrders.color = hostColor;
        if ( !host.submitLocalOrders( hostOrders ) ) {
            return false;
        }
        for ( int i = 0; i < 8 && !host.allOrdersReady(); ++i ) {
            host.process();
        }
        if ( !host.allOrdersReady() ) {
            return false;
        }

        std::vector<TurnResolutionResult> results;
        if ( !host.resolveTurn( results, false, false ) || results.size() != 2 ) {
            return false;
        }

        bool battleRecorded = false;
        bool remoteHeroWon = false;
        Battle::Result hostBattleResult;
        for ( const TurnResolutionResult & result : results ) {
            for ( const ResolvedBattle & battle : result.battles ) {
                if ( battle.initiatingHeroId == remoteHeroId ) {
                    battleRecorded = true;
                    remoteHeroWon = remoteHeroWon || battle.result.isAttackerWin();
                    hostBattleResult = battle.result;
                }
            }
        }
        if ( !battleRecorded || !remoteHeroWon ) {
            return false;
        }

        // The remote player owns this auto-resolved battle and must receive
        // the recorded trace/result so the client can show the summary dialog.
        std::vector<Network::LocalBattleResult> localResults;
        for ( int i = 0; i < 16 && localResults.empty(); ++i ) {
            client.process();
            const std::vector<Network::LocalBattleResult> received = client.takeLocalBattleResults();
            localResults.insert( localResults.end(), received.begin(), received.end() );
        }
        const bool localResultForwarded
            = localResults.size() == 1 && localResults.front().trace.setup.tileIndex == targetTile
              && ( localResults.front().trace.setup.attackerColor == remoteColor || localResults.front().trace.setup.defenderColor == remoteColor )
              && localResults.front().result.attacker == hostBattleResult.attacker && localResults.front().result.defender == hostBattleResult.defender
              && localResults.front().result.attackerExperience == hostBattleResult.attackerExperience
              && localResults.front().result.defenderExperience == hostBattleResult.defenderExperience && !localResults.front().trace.entries.empty();
        if ( !localResultForwarded ) {
            return false;
        }

        // Replaying the forwarded trace to build the summary must be safe and
        // must respect the headless guard without opening UI.
        const bool summaryHeadlessSafe = !Battle::ShowBattleSummary( localResults.front().trace, localResults.front().result, false );

        Heroes * resolvedHero = currentWorld.GetHeroes( remoteHeroId );
        if ( resolvedHero == nullptr || !resolvedHero->isActive() ) {
            return false;
        }

        Maps::Tile & resolvedTile = currentWorld.getTile( targetTile );
        if ( resolvedTile.getMainObjectType() == MP2::OBJ_MONSTER ) {
            return false;
        }
        for ( const uint32_t value : resolvedTile.metadata() ) {
            if ( value != 0 ) {
                return false;
            }
        }

        // After the NPC is gone the tile must be walkable without triggering a
        // stale monster action or crashing.
        resolvedHero->GetPath().Reset();
        resolvedHero->ResetMovePoints();
        resolvedHero->IncreaseMovePoints( resolvedHero->GetMaxMovePoints() );
        currentWorld.resetPathfinder();

        TurnOrders followupOrders;
        followupOrders.color = remoteColor;
        if ( !collectHeroMoveOrder( followupOrders, *resolvedHero, targetTile ) ) {
            return false;
        }
        TurnResolutionResult followupResult;
        const bool movedOntoTile = Game::ResolveTurnOrders( followupOrders, followupResult, false ) == fheroes2::GameMode::CANCEL
                                   && !followupResult.isPathBlocked( remoteHeroId ) && resolvedHero->GetIndex() == targetTile
                                   && currentWorld.getTile( targetTile ).getHero() == resolvedHero;

        client.shutdown();
        host.shutdown();
        return movedOntoTile && summaryHeadlessSafe;
    }

    bool testMultiHeroOrders( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        PlayerColor multiHeroColor = PlayerColor::NONE;
        std::vector<Heroes *> heroes;
        for ( const PlayerColor color : humanColors ) {
            heroes.clear();
            for ( Heroes * hero : World::Get().GetKingdom( color ).GetHeroes() ) {
                if ( hero != nullptr && hero->isActive() && hero->MayStillMove( true, true ) ) {
                    heroes.push_back( hero );
                }
            }
            if ( heroes.size() >= 2 ) {
                multiHeroColor = color;
                break;
            }
        }
        if ( multiHeroColor == PlayerColor::NONE ) {
            return false;
        }

        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }

        Heroes * heroA = heroes[0];
        Heroes * heroB = heroes[1];
        const int32_t heroAId = heroA->GetID();
        const int32_t heroBId = heroB->GetID();

        heroA->GetPath().Reset();
        heroA->SetMove( false );
        heroB->GetPath().Reset();
        heroB->SetMove( false );
        heroA->Move2Dest( runStart );
        heroB->Move2Dest( runStart + 4 );
        World::Get().resetPathfinder();
        World::Get().ClearFog( multiHeroColor );

        TurnOrders orders;
        orders.color = multiHeroColor;
        if ( !collectHeroMoveOrder( orders, *heroA, runStart + 1 ) || !collectHeroMoveOrder( orders, *heroB, runStart + 3 ) ) {
            return false;
        }
        if ( orders.orders.size() != 2 || orders.orders[0].heroId != heroAId || orders.orders[1].heroId != heroBId ) {
            return false;
        }

        TurnResolutionResult result;
        if ( Game::ResolveTurnOrders( orders, result, false ) != fheroes2::GameMode::CANCEL ) {
            return false;
        }

        const Heroes * resolvedA = World::Get().GetHeroes( heroAId );
        const Heroes * resolvedB = World::Get().GetHeroes( heroBId );
        return resolvedA != nullptr && resolvedB != nullptr && resolvedA->GetIndex() == runStart + 1 && resolvedB->GetIndex() == runStart + 3;
    }

    bool testMarketplaceTradeOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Kingdom & kingdom = currentWorld.GetKingdom( humanColors[0] );
        kingdom.AddFundsResource( Funds( Resource::WOOD, 100000 ) );

        const uint64_t preHash = Game::HashWorldState();
        const std::vector<uint8_t> preState = Game::SerializeWorldState();

        TurnOrders orders;
        orders.color = humanColors[0];
        setActiveOrderCollection( &orders );
        const bool traded = executeMarketplaceTrade( kingdom, Resource::WOOD, Resource::GOLD, 1, 7 );
        setActiveOrderCollection( nullptr );

        const uint64_t postHash = Game::HashWorldState();
        if ( !traded || orders.orders.size() != 1 || orders.orders[0].type != OrderType::MarketplaceTrade || postHash == preHash ) {
            return false;
        }

        const bool restored = Game::DeserializeWorldState( preState );
        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        return restored && mode == fheroes2::GameMode::CANCEL && Game::HashWorldState() == postHash;
    }

    bool testCastleArmyStateOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Castle * castle = nullptr;
        for ( const PlayerColor color : humanColors ) {
            for ( Castle * candidate : currentWorld.GetKingdom( color ).GetCastles() ) {
                if ( candidate != nullptr && candidate->GetArmy().GetTroop( 0 ) != nullptr && candidate->GetArmy().GetTroop( 0 )->isValid() ) {
                    castle = candidate;
                    break;
                }
            }
            if ( castle != nullptr ) {
                break;
            }
        }
        if ( castle == nullptr ) {
            return false;
        }

        const std::vector<uint8_t> preState = Game::SerializeWorldState();
        castle->GetArmy().GetTroop( 0 )->SetCount( castle->GetArmy().GetTroop( 0 )->GetCount() + 1 );

        TurnOrders orders;
        orders.color = castle->GetColor();
        setActiveOrderCollection( &orders );
        recordCastleArmyStateOrder( *castle );
        setActiveOrderCollection( nullptr );

        const uint64_t postHash = Game::HashWorldState();
        const bool restored = Game::DeserializeWorldState( preState );
        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        return !orders.empty() && restored && mode == fheroes2::GameMode::CANCEL && Game::HashWorldState() == postHash;
    }

    bool testHeroArmyStateOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Heroes * hero = nullptr;
        for ( const PlayerColor color : humanColors ) {
            for ( Heroes * candidate : currentWorld.GetKingdom( color ).GetHeroes() ) {
                if ( candidate != nullptr && candidate->isActive() && candidate->GetArmy().GetTroop( 0 ) != nullptr
                     && candidate->GetArmy().GetTroop( 0 )->isValid() ) {
                    hero = candidate;
                    break;
                }
            }
            if ( hero != nullptr ) {
                break;
            }
        }
        if ( hero == nullptr ) {
            return false;
        }

        const std::vector<uint8_t> preState = Game::SerializeWorldState();
        hero->GetArmy().GetTroop( 0 )->SetCount( hero->GetArmy().GetTroop( 0 )->GetCount() + 1 );

        TurnOrders orders;
        orders.color = hero->GetColor();
        setActiveOrderCollection( &orders );
        recordHeroArmyStateOrder( *hero );
        setActiveOrderCollection( nullptr );

        const uint64_t postHash = Game::HashWorldState();
        const bool restored = Game::DeserializeWorldState( preState );
        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        return !orders.empty() && restored && mode == fheroes2::GameMode::CANCEL && Game::HashWorldState() == postHash;
    }

    bool testHeroArtifactsStateOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        const std::vector<uint8_t> preState = Game::SerializeWorldState();
        const int newArtifactId = ( hero->GetBagArtifacts()[0].GetID() == Artifact::GAMBLER_LUCKY_COIN ) ? Artifact::ULTIMATE_SWORD : Artifact::GAMBLER_LUCKY_COIN;
        hero->GetBagArtifacts()[0] = Artifact( newArtifactId );

        TurnOrders orders;
        orders.color = hero->GetColor();
        setActiveOrderCollection( &orders );
        recordHeroArtifactsStateOrder( *hero );
        setActiveOrderCollection( nullptr );

        const uint64_t postHash = Game::HashWorldState();
        const bool restored = Game::DeserializeWorldState( preState );
        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        return !orders.empty() && restored && mode == fheroes2::GameMode::CANCEL && Game::HashWorldState() == postHash;
    }

    bool testHeroDismissOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        const int32_t heroId = hero->GetID();
        const std::vector<uint8_t> preState = Game::SerializeWorldState();

        TurnOrders orders;
        orders.color = hero->GetColor();
        resetHarnessRandom();
        setActiveOrderCollection( &orders );
        hero->Dismiss( 0 );
        setActiveOrderCollection( nullptr );

        const bool recorded = !orders.empty();
        const uint64_t postHash = Game::HashWorldState();

        const bool restored = Game::DeserializeWorldState( preState );
        resetHarnessRandom();
        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        const Heroes * dismissedHero = currentWorld.GetHeroes( heroId );
        return recorded && restored && mode == fheroes2::GameMode::CANCEL && dismissedHero != nullptr && !dismissedHero->isActive()
               && Game::HashWorldState() == postHash;
    }

    bool testHeroMeetingMoveOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Heroes * first = nullptr;
        Heroes * second = nullptr;
        if ( !findMeetingHeroes( humanColors, first, second ) || first->GetColor() != second->GetColor() ) {
            return false;
        }
        configureMeetingHeroes( *first, *second );

        const int32_t runStart = findOpenHorizontalRun();
        if ( runStart < 0 ) {
            return false;
        }
        first->GetPath().Reset();
        first->SetMove( false );
        second->GetPath().Reset();
        second->SetMove( false );
        first->Move2Dest( runStart );
        second->Move2Dest( runStart + 1 );
        currentWorld.resetPathfinder();

        TurnOrders orders;
        orders.color = first->GetColor();
        if ( !collectHeroMoveOrder( orders, *first, second->GetIndex() ) ) {
            return false;
        }

        const std::vector<DecisionOrder> provided{ makeMeetingActionDecision( MeetingAction::SwapArmies ) };
        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false, &provided );
        if ( mode != fheroes2::GameMode::CANCEL || result.isPathBlocked( first->GetID() ) ) {
            return false;
        }

        const Troops & firstArmy = first->GetArmy();
        const Troops & secondArmy = second->GetArmy();
        return firstArmy.GetCountMonsters( Monster( Monster::ARCHER ) ) == 7 && secondArmy.GetCountMonsters( Monster( Monster::PEASANT ) ) == 10;
    }

    bool testHeroRehireMovementPoints( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        const PlayerColor color = hero->GetColor();
        const fheroes2::Point center = hero->GetCenter();
        hero->ResetMovePoints();
        hero->IncreaseMovePoints( 2 );

        hero->Dismiss( Battle::RESULT_RETREAT );
        if ( hero->GetColor() != PlayerColor::NONE || hero->GetMovePoints() != 2 ) {
            return false;
        }

        if ( !hero->Recruit( color, center ) ) {
            return false;
        }

        return hero->GetColor() == color && hero->GetMovePoints() == hero->GetMaxMovePoints()
               && currentWorld.getTile( center.x, center.y ).getHero() == hero;
    }

    bool testHeroDigOrder( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        Heroes * hero = findHeroForColor( humanColors[0] );
        if ( hero == nullptr ) {
            return false;
        }

        int32_t digTileIndex = -1;
        for ( size_t index = 0; index < currentWorld.getSize(); ++index ) {
            const int32_t tileIndex = static_cast<int32_t>( index );
            if ( isSafeTile( tileIndex ) && currentWorld.getTile( tileIndex ).isSuitableForUltimateArtifact() ) {
                digTileIndex = tileIndex;
                break;
            }
        }
        if ( digTileIndex < 0 ) {
            return false;
        }

        hero->GetPath().Reset();
        hero->Move2Dest( digTileIndex );

        TurnOrders orders;
        orders.color = hero->GetColor();
        if ( !collectHeroActionOrder( orders, *hero, OrderType::DigArtifact, digTileIndex ) ) {
            return false;
        }

        const uint64_t preHash = Game::HashWorldState();
        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        return mode != fheroes2::GameMode::QUIT_GAME && hero->GetMovePoints() == 0 && Game::HashWorldState() != preHash;
    }

    bool testBotManagementOrders( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) ) {
            return false;
        }

        World & currentWorld = World::Get();
        const PlayerColor color = humanColors[0];
        Kingdom & kingdom = currentWorld.GetKingdom( color );
        Castle * target = nullptr;
        for ( Castle * castle : kingdom.GetCastles() ) {
            if ( castle != nullptr && castle->GetColor() == color ) {
                target = castle;
                break;
            }
        }
        if ( target == nullptr ) {
            return false;
        }

        kingdom.AddFundsResource( Funds( 100000, 100000, 100000, 100000, 100000, 100000, 100000 ) );
        configureCastle( *target, { BUILD_CASTLE, DWELLING_MONSTER1 } );
        target->ActionNewDay();

        const uint64_t beforeHash = Game::HashAuthoritativeWorldState();
        TurnOrders orders;
        Game::Bot::collectOrders( color, orders, 0xABCDEFULL, 1 );
        if ( Game::HashAuthoritativeWorldState() != beforeHash ) {
            return false;
        }

        bool sawBuild = false;
        bool sawRecruit = false;
        for ( const PlayerOrder & order : orders.orders ) {
            if ( order.tileIndex != target->GetIndex() ) {
                continue;
            }
            if ( order.type == OrderType::BuildCastle ) {
                sawBuild = true;
            }
            else if ( order.type == OrderType::RecruitCastleMonster && order.count > 0 && order.objectIndex >= 0 ) {
                sawRecruit = true;
            }
        }
        return sawBuild && sawRecruit;
    }

    bool testBotRecruitHero( const std::string & mapPath )
    {
        std::vector<PlayerColor> humanColors;
        if ( !loadMapFixture( mapPath, humanColors ) || humanColors.empty() ) {
            return false;
        }

        World & currentWorld = World::Get();
        const PlayerColor color = humanColors[0];
        Kingdom & kingdom = currentWorld.GetKingdom( color );
        kingdom.AddFundsResource( Funds( 100000, 100000, 100000, 100000, 100000, 100000, 100000 ) );

        Castle * target = nullptr;
        for ( Castle * castle : kingdom.GetCastles() ) {
            if ( castle == nullptr || castle->GetColor() != color ) {
                continue;
            }
            if ( currentWorld.GetHero( *castle ) == nullptr ) {
                target = castle;
                break;
            }
        }
        if ( target == nullptr ) {
            const int32_t runStart = findOpenHorizontalRun();
            for ( Castle * castle : kingdom.GetCastles() ) {
                if ( castle == nullptr || castle->GetColor() != color ) {
                    continue;
                }
                Heroes * hero = currentWorld.GetHero( *castle );
                if ( runStart < 0 || hero == nullptr ) {
                    continue;
                }
                hero->GetPath().Reset();
                hero->SetMove( false );
                hero->Move2Dest( runStart );
                currentWorld.resetPathfinder();
                target = castle;
                break;
            }
        }
        if ( target == nullptr || !target->AllowBuyHero() ) {
            return false;
        }

        const Recruits & recruits = kingdom.GetRecruits();
        if ( recruits.GetHero1() == nullptr && recruits.GetHero2() == nullptr ) {
            return false;
        }

        const size_t heroCountBefore = kingdom.GetHeroes().size();
        TurnOrders orders;
        Game::Bot::collectManagementOrders( color, orders );

        const PlayerOrder * recruitOrder = nullptr;
        for ( const PlayerOrder & order : orders.orders ) {
            if ( order.type == OrderType::RecruitCastleHero && order.tileIndex == target->GetIndex() ) {
                recruitOrder = &order;
                break;
            }
        }
        if ( recruitOrder == nullptr ) {
            return false;
        }

        const int32_t recruitedHeroId = recruitOrder->targetIndex;
        TurnResolutionResult result;
        if ( Game::ResolveTurnOrders( orders, result, false ) != fheroes2::GameMode::CANCEL ) {
            return false;
        }

        const Heroes * recruitedHero = currentWorld.GetHeroes( recruitedHeroId );
        return kingdom.GetHeroes().size() > heroCountBefore && recruitedHero != nullptr && recruitedHero->GetColor() == color
               && currentWorld.GetHero( *target ) == recruitedHero;
    }

    bool testBotPlaytestDeterministic( const std::string & mapPath )
    {
        Game::BotPlayOptions options;
        options.mapPath = mapPath;
        options.maxDays = 3;
        options.seed = 0x123456789ABCDEFULL;
        options.playerCount = 2;

        Game::BotPlayResult first;
        Game::BotPlayResult second;
        if ( !Game::RunBotPlaytest( options, first ) || !Game::RunBotPlaytest( options, second ) ) {
            return false;
        }

        return first.days == 3 && first.days == second.days && first.ordersSubmitted > 0 && first.ordersSubmitted == second.ordersSubmitted
               && first.promptResponses == second.promptResponses && first.resolvedBattles == second.resolvedBattles && first.finalStateHash != 0
               && first.finalStateHash == second.finalStateHash;
    }
}

bool Game::RunOrderTests( const std::string & mapPath, const std::string & filter )
{
    const std::vector<TestCase> tests = {
        { "state.serialization_roundtrip", [&mapPath]() { return testStateSerializationRoundtrip( mapPath ); } },
        { "state.repeat_run", [&mapPath]() { return testStateRepeatRun( mapPath ); } },
        { "state.order_collection_no_mutation", [&mapPath]() { return testOrderCollectionNoMutation( mapPath ); } },
        { "state.hero_sleep_order", [&mapPath]() { return testHeroSleepOrder( mapPath ); } },
        { "state.order_serialization", [&mapPath]() { return testOrderSerialization( mapPath ); } },
        { "state.serialization_invalid_inputs", [&mapPath]() { return testSerializationInvalidInputs( mapPath ); } },
        { "state.orders.failure_paths", [&mapPath]() { return testOrderFailurePaths( mapPath ); } },
        { "state.orders.headless_ui_guards", [&mapPath]() { return testHeadlessActionUiGuards( mapPath ); } },
        { "state.orders.move_into_action_triggers", [&mapPath]() { return testMoveIntoActionObjectTriggersAction( mapPath ); } },
        { "state.orders.sequence_and_replacement", [&mapPath]() { return testOrderSequenceAndReplacement( mapPath ); } },
        { "state.orders.replay_determinism", [&mapPath]() { return testOrderReplayDeterminism( mapPath ); } },
        { "state.battle.trace_replay", [&mapPath]() { return testBattleTraceReplay( mapPath ); } },
        { "state.battle.hero_trace_replay", [&mapPath]() { return testBattleHeroTraceReplay( mapPath ); } },
        { "state.battle.resolution_order", [&mapPath]() { return testBattleResolutionOrder( mapPath ); } },
        { "state.battle.spectator_stream", [&mapPath]() { return testBattleSpectatorStream( mapPath ); } },
        { "state.battle.spectator_quick_combat", [&mapPath]() { return testBattleSpectatorQuickCombat( mapPath ); } },
        { "state.battle.event_framing", [&mapPath]() { return testBattleEventFraming( mapPath ); } },
        { "state.battle.command_orders", [&mapPath]() { return testBattleCommandOrders( mapPath ); } },
        { "state.battle.interactive_batches", [&mapPath]() { return testBattleInteractiveBatches( mapPath ); } },
        { "state.network.loopback_transport", [&mapPath]() { return testNetworkLoopbackTransport( mapPath ); } },
        { "state.network.connection_diagnostics", [&mapPath]() { return testNetworkConnectionDiagnostics( mapPath ); } },
        { "state.network.port_mapping_protocol", [&mapPath]() { return testNetworkPortMappingProtocol( mapPath ); } },
        { "state.network.port_mapping_local_router", [&mapPath]() { return testNetworkPortMappingLocalRouter( mapPath ); } },
        { "state.network.reconnect_resume", [&mapPath]() { return testNetworkReconnectResume( mapPath ); } },
        { "state.network.reconnect_pending_decision", [&mapPath]() { return testNetworkReconnectPendingDecision( mapPath ); } },
        { "state.network.reconnect_interactive_battle", [&mapPath]() { return testNetworkReconnectInteractiveBattle( mapPath ); } },
        { "state.network.disconnect_save", [&mapPath]() { return testNetworkDisconnectSave( mapPath ); } },
        { "state.network.autosave_rotation", [&mapPath]() { return testAutoSaveRotation( mapPath ); } },
        { "state.network.host_loss_recovery", [&mapPath]() { return testNetworkHostLossRecovery( mapPath ); } },
        { "state.network.spectator_reconnect", [&mapPath]() { return testNetworkSpectatorReconnect( mapPath ); } },
        { "state.network.host_replace_disconnected_ai", [&mapPath]() { return testNetworkHostReplaceDisconnectedWithAI( mapPath ); } },
        { "state.network.connection_fields_persistence", [&mapPath]() { return testNetworkConnectionFieldsPersistence( mapPath ); } },
        { "state.network.protocol_session", [&mapPath]() { return testNetworkProtocolSession( mapPath ); } },
        { "state.network.stream_compression", [&mapPath]() { return testNetworkStreamCompression( mapPath ); } },
        { "state.network.game_messages", [&mapPath]() { return testNetworkGameMessages( mapPath ); } },
        { "state.network.cli_options", [&mapPath]() { return testNetworkCommandLineOptions( mapPath ); } },
        { "state.network.cheats", [&mapPath]() { return testNetworkCheats( mapPath ); } },
        { "state.network.cheat_persistence", [&mapPath]() { return testNetworkCheatPersistence( mapPath ); } },
        { "state.network.move_sync", [&mapPath]() { return testNetworkMoveSync( mapPath ); } },
        { "state.network.live_move", [&mapPath]() { return testNetworkLiveMove( mapPath ); } },
        { "state.network.object_identity_preserved", [&mapPath]() { return testNetworkWorldObjectIdentityPreserved( mapPath ); } },
        { "state.network.live_management_sync", [&mapPath]() { return testNetworkLiveManagementSync( mapPath ); } },
        { "state.network.host_local_preview_preserved", [&mapPath]() { return testNetworkHostLocalPreviewPreserved( mapPath ); } },
        { "state.network.modal_live_move_deferred", [&mapPath]() { return testNetworkModalLiveMoveDeferred( mapPath ); } },
        { "state.network.host_remote_move_input_locked", [&mapPath]() { return testNetworkHostRemoteMoveInputLocked( mapPath ); } },
        { "state.network.modal_decision_pump", [&mapPath]() { return testNetworkModalDecisionPump( mapPath ); } },
        { "state.network.client_prompt_preview_preserved", [&mapPath]() { return testNetworkClientPromptPreviewPreserved( mapPath ); } },
        { "state.network.modal_battle_deferred", [&mapPath]() { return testNetworkModalInteractiveBattleDeferred( mapPath ); } },
        { "state.network.live_move_pending_order", [&mapPath]() { return testNetworkLiveMoveWithPendingOrder( mapPath ); } },
        { "state.network.fog_live_move", [&mapPath]() { return testNetworkFogLiveMove( mapPath ); } },
        { "state.network.hidden_live_move", [&mapPath]() { return testNetworkHiddenLiveMove( mapPath ); } },
        { "state.ai.fog_movement_visibility", [&mapPath]() { return testAiFogMovementVisibility( mapPath ); } },
        { "state.network.lobby", [&mapPath]() { return testNetworkLobby( mapPath ); } },
        { "state.network.multiplayer_lobby", [&mapPath]() { return testNetworkMultiplayerLobby( mapPath ); } },
        { "state.network.save_load_lobby", [&mapPath]() { return testNetworkSaveLoadLobby( mapPath ); } },
        { "state.network.lobby_map_after_connect", [&mapPath]() { return testNetworkLobbyMapAfterConnect( mapPath ); } },
        { "state.network.turn_status", [&mapPath]() { return testNetworkTurnStatus( mapPath ); } },
        { "state.network.eager_order_resolution", [&mapPath]() { return testNetworkEagerOrderResolution( mapPath ); } },
        { "state.network.ally_live_snapshot_visible", [&mapPath]() { return testNetworkAllyLiveSnapshotVisible( mapPath ); } },
        { "state.network.ally_battle_viewer", [&mapPath]() { return testNetworkAllyBattleViewer( mapPath ); } },
        { "state.network.remote_battle_monster_removed", [&mapPath]() { return testRemoteBattleMonsterRemoved( mapPath ); } },
        { "state.network.ai_turn_stream", [&mapPath]() { return testNetworkAITurnStream( mapPath ); } },
        { "state.network.ai_move_animation_stream", [&mapPath]() { return testNetworkAIMoveAnimationStream( mapPath ); } },
        { "state.network.submitted_move_animation_stream", [&mapPath]() { return testNetworkSubmittedMoveAnimationStream( mapPath ); } },
        { "state.network.host_shutdown_message", [&mapPath]() { return testNetworkHostShutdownMessage( mapPath ); } },
        { "state.network.camera_sleep_state", [&mapPath]() { return testNetworkCameraSleepState( mapPath ); } },
        { "state.network.client_focus_and_battle_settings", [&mapPath]() { return testNetworkClientFocusAndBattleSettings( mapPath ); } },
        { "state.network.remote_manual_battle_request", [&mapPath]() { return testNetworkRemoteManualBattleRequest( mapPath ); } },
        { "state.network.host_ally_battle_watch", [&mapPath]() { return testNetworkRemoteManualBattleRequest( mapPath, true ); } },
        { "state.battle.interactive_session_turns", [&mapPath]() { return testBattleInteractiveSessionTurns( mapPath ); } },
        { "state.network.pvp_battle_turn_exchange", [&mapPath]() { return testNetworkRemotePvpBattleTurnExchange( mapPath ); } },
        { "state.network.remote_resolution_dialog", [&mapPath]() { return testNetworkRemoteResolutionDialog( mapPath ); } },
        { "state.network.resolution_decision_codec", []() { return testNetworkResolutionDecisionCodec(); } },
        { "state.network.remote_custom_resolution_dialog", [&mapPath]() { return testNetworkRemoteCustomResolutionDialog( mapPath ); } },
        { "state.network.remote_reward_chest", [&mapPath]() { return testNetworkRemoteRewardChest( mapPath ); } },
        { "state.network.game_flow", [&mapPath]() { return testNetworkGameFlow( mapPath ); } },
        { "state.network.bot_loopback", [&mapPath]() { return testNetworkBotLoopback( mapPath ); } },
        { "state.network.state_hash_resync", [&mapPath]() { return testNetworkStateHashResync( mapPath ); } },
        { "state.network.bot_manual_pvp_policy", [&mapPath]() { return testNetworkBotManualPvpPolicy( mapPath ); } },
        { "state.network.state_hash_resync_pending_decision", [&mapPath]() { return testNetworkStateHashResyncPendingDecision( mapPath ); } },
        { "state.network.state_hash_resync_spectator", [&mapPath]() { return testNetworkStateHashResyncSpectator( mapPath ); } },
#ifdef FHEROES2_WITH_GAMENETWORKINGSOCKETS
        { "state.network.gns_smoke", [&mapPath]() { return testNetworkGnsSmoke( mapPath ); } },
        { "state.network.gns_game_flow", [&mapPath]() { return testNetworkGnsGameFlow( mapPath ); } },
        { "state.network.gns_host_shutdown_message", [&mapPath]() { return testNetworkGnsHostShutdownMessage( mapPath ); } },
        { "state.network.gns_rendezvous_direct", [&mapPath]() { return testNetworkGnsRendezvousDirect( mapPath ); } },
        { "state.network.gns_rendezvous_relay", [&mapPath]() { return testNetworkGnsRendezvousRelay( mapPath ); } },
        { "state.network.gns_rendezvous_disabled_relay", [&mapPath]() { return testNetworkGnsRendezvousDisabledRelay( mapPath ); } },
        { "state.network.gns_rendezvous_outage", [&mapPath]() { return testNetworkGnsRendezvousOutage( mapPath ); } },
#endif
        { "state.orders.planned_path_refresh", [&mapPath]() { return testPlannedPathRefreshAfterAuthoritativeMove( mapPath ); } },
        { "state.orders.castle_build", [&mapPath]() { return testCastleBuildOrder( mapPath ); } },
        { "state.orders.castle_recruit_monster", [&mapPath]() { return testCastleRecruitMonsterOrder( mapPath ); } },
        { "state.orders.castle_recruit_hero", [&mapPath]() { return testCastleRecruitHeroOrder( mapPath ); } },
        { "state.orders.castle_buy_boat", [&mapPath]() { return testCastleBuyBoatOrder( mapPath ); } },
        { "state.orders.hero_buy_spellbook", [&mapPath]() { return testHeroBuySpellBookOrder( mapPath ); } },
        { "state.orders.hero_cast_spell", [&mapPath]() { return testHeroCastSpellOrder( mapPath ); } },
        { "state.orders.hero_default_action", [&mapPath]() { return testHeroDefaultActionOrder( mapPath ); } },
        { "state.orders.castle_army_bar_hook", [&mapPath]() { return testCastleArmyBarChangeHook( mapPath ); } },
        { "state.orders.army_formation_helpers", [&mapPath]() { return testArmyFormationOrderHelpers( mapPath ); } },
        { "state.orders.marketplace_trade_helper", [&mapPath]() { return testMarketplaceTradeHelper( mapPath ); } },
        { "state.decision.buttons_and_count", [&mapPath]() { return testDecisionButtonsAndCount( mapPath ); } },
        { "state.decision.text_input_forwarding", [&mapPath]() { return testDecisionTextInputForwarding( mapPath ); } },
        { "state.decision.marketplace_sequence", [&mapPath]() { return testDecisionMarketplace( mapPath ); } },
        { "state.decision.marketplace_during_order_collection", [&mapPath]() { return testDecisionMarketplaceDuringOrderCollection( mapPath ); } },
        { "state.decision.army_join_with_cost", [&mapPath]() { return testDecisionArmyJoinWithCost( mapPath ); } },
        { "state.decision.diplomacy_monster_join", [&mapPath]() { return testDiplomacyMonsterJoin( mapPath ); } },
        { "state.decision.gold_or_exp", [&mapPath]() { return testDecisionGoldOrExp( mapPath ); } },
        { "state.decision.recruit_monster", [&mapPath]() { return testDecisionRecruitMonster( mapPath ); } },
        { "state.decision.arena_skill", [&mapPath]() { return testDecisionArenaSkill( mapPath ); } },
        { "state.decision.level_up_skill", [&mapPath]() { return testDecisionLevelUpSkill( mapPath ); } },
        { "state.decision.negative_guards", [&mapPath]() { return testDecisionNegativeGuards( mapPath ); } },
        { "state.decision.meeting_actions", [&mapPath]() { return testMeetingDecisionActions( mapPath ); } },
        { "state.decision.meeting_slot_sync", [&mapPath]() { return testMeetingSlotSyncDecisions( mapPath ); } },
        { "state.decision.meeting_sequence", [&mapPath]() { return testMeetingDecisionSequence( mapPath ); } },
        { "state.decision.meeting_negative_paths", [&mapPath]() { return testMeetingDecisionNegativePaths( mapPath ); } },
        { "simultaneous.blocked_occupied_tile", [&mapPath]() { return testBlockedOccupiedTile( mapPath ); } },
        { "simultaneous.blocked_destination_changed", [&mapPath]() { return testBlockedDestinationChanged( mapPath ); } },
        { "simultaneous.blocked_mine_captured", [&mapPath]() { return testBlockedActualMineCaptured( mapPath ); } },
        { "simultaneous.blocked_monster_removed", [&mapPath]() { return testBlockedActualMonsterRemoved( mapPath ); } },
        { "simultaneous.scripted_turns", [&mapPath]() { return testScriptedSimultaneousTurns( mapPath ); } },
        { "simultaneous.next_turn_path_planning", [&mapPath]() { return testNextTurnPathPlanning( mapPath ); } },
        { "simultaneous.session_restores_windows", [&mapPath]() { return testSimultaneousSessionRestoresWindows( mapPath ); } },
        { "simultaneous.session_blocked_order", [&mapPath]() { return testSimultaneousSessionBlockedOrder( mapPath ); } },
        { "simultaneous.multi_hero_orders", [&mapPath]() { return testMultiHeroOrders( mapPath ); } },
        { "simultaneous.marketplace_trade_order", [&mapPath]() { return testMarketplaceTradeOrder( mapPath ); } },
        { "simultaneous.castle_army_state_order", [&mapPath]() { return testCastleArmyStateOrder( mapPath ); } },
        { "simultaneous.hero_army_state_order", [&mapPath]() { return testHeroArmyStateOrder( mapPath ); } },
        { "simultaneous.hero_artifacts_state_order", [&mapPath]() { return testHeroArtifactsStateOrder( mapPath ); } },
        { "simultaneous.hero_dismiss_order", [&mapPath]() { return testHeroDismissOrder( mapPath ); } },
        { "state.orders.hero_rehire_movement_points", [&mapPath]() { return testHeroRehireMovementPoints( mapPath ); } },
        { "state.orders.hero_meeting_move", [&mapPath]() { return testHeroMeetingMoveOrder( mapPath ); } },
        { "simultaneous.hero_dig_order", [&mapPath]() { return testHeroDigOrder( mapPath ); } },
        { "state.bot.management_orders", [&mapPath]() { return testBotManagementOrders( mapPath ); } },
        { "state.bot.recruit_hero", [&mapPath]() { return testBotRecruitHero( mapPath ); } },
        { "state.bot.playtest_deterministic", [&mapPath]() { return testBotPlaytestDeterministic( mapPath ); } },
    };

    return runTestCases( tests, filter );
}

bool Game::RunStateHashSelfTest( const std::string & mapPath )
{
    return RunOrderTests( mapPath, "state." );
}

bool Game::RunSimultaneousTurnsSelfTest( const std::string & mapPath )
{
    return RunOrderTests( mapPath, "simultaneous." );
}
