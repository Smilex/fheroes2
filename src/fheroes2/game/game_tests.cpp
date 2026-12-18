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

#include "game_io.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "army.h"
#include "army_troop.h"
#include "artifact.h"
#include "castle.h"
#include "color.h"
#include "dialog.h"
#include "direction.h"
#include "game.h"
#include "game_over.h"
#include "game_turn_orders.h"
#include "heroes.h"
#include "kingdom.h"
#include "maps.h"
#include "maps_fileinfo.h"
#include "maps_tiles.h"
#include "monster.h"
#include "mp2.h"
#include "players.h"
#include "puzzle.h"
#include "rand.h"
#include "resource.h"
#include "route.h"
#include "serialize.h"
#include "settings.h"
#include "skill.h"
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
        if ( !collectHeroActionOrder( orders, *hero, OrderType::ToggleSleep ) || Game::HashWorldState() != beforeHash ) {
            return false;
        }

        TurnResolutionResult result;
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
        return mode == fheroes2::GameMode::CANCEL && ( hero->Modes( Heroes::SLEEPER ) != wasSleeping );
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
                 || order.path.front().GetPenalty() != static_cast<uint32_t>( i + 7 ) || order.destinationObjectType != MP2::OBJ_MONSTER ) {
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
        kingdom.OddFundsResource( Funds( Resource::WOOD, 1 ) );
        kingdom.AddFundsResource( Funds( Resource::GOLD, 7 ) );
        recordMarketplaceTradeOrder( kingdom, Resource::WOOD, Resource::GOLD, 1, 7 );
        setActiveOrderCollection( nullptr );

        const uint64_t postHash = Game::HashWorldState();
        if ( orders.empty() || postHash == preHash ) {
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
}

bool Game::RunOrderTests( const std::string & mapPath, const std::string & filter )
{
    const std::vector<TestCase> tests = {
        { "state.serialization_roundtrip", [&mapPath]() { return testStateSerializationRoundtrip( mapPath ); } },
        { "state.repeat_run", [&mapPath]() { return testStateRepeatRun( mapPath ); } },
        { "state.order_collection_no_mutation", [&mapPath]() { return testOrderCollectionNoMutation( mapPath ); } },
        { "state.hero_sleep_order", [&mapPath]() { return testHeroSleepOrder( mapPath ); } },
        { "state.order_serialization", [&mapPath]() { return testOrderSerialization( mapPath ); } },
        { "state.decision.buttons_and_count", [&mapPath]() { return testDecisionButtonsAndCount( mapPath ); } },
        { "state.decision.marketplace_sequence", [&mapPath]() { return testDecisionMarketplace( mapPath ); } },
        { "state.decision.army_join_with_cost", [&mapPath]() { return testDecisionArmyJoinWithCost( mapPath ); } },
        { "state.decision.gold_or_exp", [&mapPath]() { return testDecisionGoldOrExp( mapPath ); } },
        { "state.decision.recruit_monster", [&mapPath]() { return testDecisionRecruitMonster( mapPath ); } },
        { "state.decision.arena_skill", [&mapPath]() { return testDecisionArenaSkill( mapPath ); } },
        { "state.decision.level_up_skill", [&mapPath]() { return testDecisionLevelUpSkill( mapPath ); } },
        { "simultaneous.blocked_occupied_tile", [&mapPath]() { return testBlockedOccupiedTile( mapPath ); } },
        { "simultaneous.blocked_destination_changed", [&mapPath]() { return testBlockedDestinationChanged( mapPath ); } },
        { "simultaneous.scripted_turns", [&mapPath]() { return testScriptedSimultaneousTurns( mapPath ); } },
        { "simultaneous.session_restores_windows", [&mapPath]() { return testSimultaneousSessionRestoresWindows( mapPath ); } },
        { "simultaneous.session_blocked_order", [&mapPath]() { return testSimultaneousSessionBlockedOrder( mapPath ); } },
        { "simultaneous.marketplace_trade_order", [&mapPath]() { return testMarketplaceTradeOrder( mapPath ); } },
        { "simultaneous.castle_army_state_order", [&mapPath]() { return testCastleArmyStateOrder( mapPath ); } },
        { "simultaneous.hero_army_state_order", [&mapPath]() { return testHeroArmyStateOrder( mapPath ); } },
        { "simultaneous.hero_artifacts_state_order", [&mapPath]() { return testHeroArtifactsStateOrder( mapPath ); } },
        { "simultaneous.hero_dismiss_order", [&mapPath]() { return testHeroDismissOrder( mapPath ); } },
        { "simultaneous.hero_dig_order", [&mapPath]() { return testHeroDigOrder( mapPath ); } },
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
