/***************************************************************************
 *   fheroes2: https://github.com/ihhub/fheroes2                           *
 *   Copyright (C) 2019 - 2026                                             *
 *                                                                         *
 *   Free Heroes2 Engine: http://sourceforge.net/projects/fheroes2         *
 *   Copyright (C) 2009 by Andrey Afletdinov <fheroes2@gmail.com>          *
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
#include <cctype>
#include <cstdint>
#include <ctime>
#include <iostream>
#include <ostream>
#include <utility>
#include <vector>

#include "campaign_savedata.h"
#include "campaign_scenariodata.h"
#include "color.h"
#include "dialog.h"
#include "game.h"
#include "game_language.h"
#include "game_over.h"
#include "game_turn_orders.h"
#include "logging.h"
#include "army.h"
#include "maps_tiles.h"
#include "skill.h"
#include "monster.h"
#include "artifact.h"
#include "army_troop.h"
#include "castle.h"
#include "resource.h"
#include "heroes.h"
#include "kingdom.h"
#include "maps.h"
#include "maps_fileinfo.h"
#include "players.h"
#include "rand.h"
#include "save_format_version.h"
#include "serialize.h"
#include "settings.h"
#include "system.h"
#include "translations.h"
#include "ui_dialog.h"
#include "ui_font.h"
#include "ui_language.h"
#include "world.h"
#include "zzlib.h"

namespace
{
    const std::string autoSaveName{ "AUTOSAVE" };

    const std::string quickSaveName{ "QUICKSAVE" };

    const uint16_t saveFileMagicNumber{ 0xFF03 };

    uint16_t versionOfCurrentSaveFile = CURRENT_FORMAT_VERSION;

    std::string lastSaveName;

    struct HeaderSAV final
    {
        enum
        {
            REQUIRES_POL_RESOURCES = 0x4000
        };

        HeaderSAV() = default;

        HeaderSAV( const Maps::FileInfo & fi, const int32_t type, const uint32_t worldDay, const uint32_t worldWeek, const uint32_t worldMonth )
            : info( fi )
            , gameType( type )
        {
            time_t rawtime;
            std::time( &rawtime );

            info.timestamp = static_cast<uint32_t>( rawtime );
            info.worldDay = worldDay;
            info.worldWeek = worldWeek;
            info.worldMonth = worldMonth;

            if ( fi.version != GameVersion::SUCCESSION_WARS ) {
                requirements |= REQUIRES_POL_RESOURCES;
            }
        }

        uint16_t requirements{ 0 };
        Maps::FileInfo info;
        int32_t gameType{ 0 };
    };

    OStreamBase & operator<<( OStreamBase & stream, const HeaderSAV & hdr )
    {
        return stream << hdr.requirements << hdr.info << hdr.gameType;
    }

    IStreamBase & operator>>( IStreamBase & stream, HeaderSAV & hdr )
    {
        return stream >> hdr.requirements >> hdr.info >> hdr.gameType;
    }
}

bool Game::AutoSave()
{
    return Game::Save( System::concatPath( GetSaveDir(), autoSaveName + GetSaveFileExtension() ), true );
}

bool Game::QuickSave()
{
    return Game::Save( System::concatPath( GetSaveDir(), quickSaveName + GetSaveFileExtension() ), false );
}

bool Game::Save( const std::string & filePath, const bool autoSave /* = false */ )
{
    DEBUG_LOG( DBG_GAME, DBG_INFO, filePath )

    StreamFile fileStream;
    fileStream.setBigendian( true );

    if ( !fileStream.open( filePath, "wb" ) ) {
        DEBUG_LOG( DBG_GAME, DBG_WARN, "Error opening the file " << filePath )
        return false;
    }

    // Always use the latest version of the file save format
    SetVersionOfCurrentSaveFile( CURRENT_FORMAT_VERSION );
    const uint16_t saveFileVersion = CURRENT_FORMAT_VERSION;

    // Header
    const Settings & conf = Settings::Get();

    fileStream << saveFileMagicNumber << std::to_string( saveFileVersion ) << saveFileVersion
               << HeaderSAV( conf.getCurrentMapInfo(), conf.GameType(), world.GetDay(), world.GetWeek(), world.GetMonth() );
    if ( fileStream.fail() ) {
        return false;
    }

    RWStreamBuf dataStream;
    dataStream.setBigendian( true );

    dataStream << World::Get() << conf << GameOver::Result::Get();
    if ( dataStream.fail() ) {
        return false;
    }

    if ( conf.isCampaignGameType() ) {
        dataStream << Campaign::CampaignSaveData::Get();
    }

    // End-of-data marker
    dataStream << saveFileMagicNumber;
    if ( dataStream.fail() || !Compression::zipStreamBuf( dataStream, fileStream ) ) {
        return false;
    }

    if ( !autoSave ) {
        Game::SetLastSaveName( filePath );
    }

    return true;
}

fheroes2::GameMode Game::Load( const std::string & filePath )
{
    DEBUG_LOG( DBG_GAME, DBG_INFO, filePath )

    const auto showGenericErrorMessage = []() { fheroes2::showStandardTextMessage( _( "Error" ), _( "The save file is corrupted." ), Dialog::OK ); };

    StreamFile fileStream;
    fileStream.setBigendian( true );

    if ( !fileStream.open( filePath, "rb" ) ) {
        DEBUG_LOG( DBG_GAME, DBG_WARN, "Error opening the file " << filePath )

        showGenericErrorMessage();

        return fheroes2::GameMode::CANCEL;
    }

    uint16_t magicNumber = 0;
    fileStream >> magicNumber;

    if ( magicNumber != saveFileMagicNumber ) {
        DEBUG_LOG( DBG_GAME, DBG_WARN, "Invalid file identifier in the file " << filePath )

        showGenericErrorMessage();

        return fheroes2::GameMode::CANCEL;
    }

    std::string saveFileVersionStr;
    uint16_t saveFileVersion = 0;

    fileStream >> saveFileVersionStr >> saveFileVersion;
    if ( fileStream.fail() ) {
        showGenericErrorMessage();
        return fheroes2::GameMode::CANCEL;
    }

    DEBUG_LOG( DBG_GAME, DBG_TRACE, "Version of the file " << filePath << ": " << saveFileVersion )

    if ( saveFileVersion > CURRENT_FORMAT_VERSION || saveFileVersion < LAST_SUPPORTED_FORMAT_VERSION ) {
        std::string errorMessage( _( "Unsupported save format: " ) );
        errorMessage += std::to_string( saveFileVersion );
        errorMessage += ".\n";
        errorMessage += _( "Current game version: " );
        errorMessage += std::to_string( CURRENT_FORMAT_VERSION );
        errorMessage += ".\n";
        errorMessage += _( "Last supported version: " );
        errorMessage += std::to_string( LAST_SUPPORTED_FORMAT_VERSION );
        errorMessage += ".\n";

        fheroes2::showStandardTextMessage( _( "Error" ), errorMessage, Dialog::OK );

        return fheroes2::GameMode::CANCEL;
    }

    SetVersionOfCurrentSaveFile( saveFileVersion );

    HeaderSAV header;
    fileStream >> header;

    Settings & conf = Settings::Get();
    if ( ( conf.GameType() & header.gameType ) == 0 ) {
        fheroes2::showStandardTextMessage( _( "Error" ), _( "This file contains a save with an invalid game type." ), Dialog::OK );

        return fheroes2::GameMode::CANCEL;
    }

    RWStreamBuf dataStream;
    dataStream.setBigendian( true );

    if ( !Compression::unzipStream( fileStream, dataStream ) ) {
        showGenericErrorMessage();
        return fheroes2::GameMode::CANCEL;
    }

    if ( ( header.requirements & HeaderSAV::REQUIRES_POL_RESOURCES ) && !conf.isPriceOfLoyaltySupported() ) {
        fheroes2::showStandardTextMessage( _( "Error" ),
                                           _( "This save file requires \"The Price of Loyalty\" game assets, but they have not been provided to the engine." ),
                                           Dialog::OK );

        return fheroes2::GameMode::CANCEL;
    }

    dataStream >> World::Get() >> conf >> GameOver::Result::Get();
    if ( dataStream.fail() ) {
        showGenericErrorMessage();
        return fheroes2::GameMode::CANCEL;
    }

    fheroes2::GameMode returnValue = fheroes2::GameMode::START_GAME;

    if ( conf.isCampaignGameType() ) {
        Campaign::CampaignSaveData & saveData = Campaign::CampaignSaveData::Get();
        dataStream >> saveData;

        if ( !saveData.isStarting() && saveData.getCurrentScenarioInfoId() == saveData.getLastCompletedScenarioInfoID() ) {
            // This is the end of the current scenario. We should show next scenario selection.
            returnValue = fheroes2::GameMode::COMPLETE_CAMPAIGN_SCENARIO_FROM_LOAD_FILE;
        }
    }

    uint16_t endOfDataMarker = 0;
    dataStream >> endOfDataMarker;
    if ( dataStream.fail() || endOfDataMarker != saveFileMagicNumber ) {
        showGenericErrorMessage();
        return fheroes2::GameMode::CANCEL;
    }

    // Settings should contain the full path to the current map file, if this map is available
    conf.getCurrentMapInfo().filename = Settings::GetLastFile( "maps", System::GetFileName( conf.getCurrentMapInfo().filename ) );

    if ( !conf.loadedFileLanguage().empty() && conf.loadedFileLanguage() != "en" && conf.loadedFileLanguage() != conf.getGameLanguage() ) {
        std::string warningMessage( _( "This saved game is localized to '" ) );
        warningMessage.append( fheroes2::getLanguageName( fheroes2::getLanguageFromAbbreviation( conf.loadedFileLanguage() ) ) );
        warningMessage.append( _( "' language, but the current language of the game is '" ) );
        warningMessage.append( fheroes2::getLanguageName( fheroes2::getLanguageFromAbbreviation( conf.getGameLanguage() ) ) );
        warningMessage += "'.";

        fheroes2::showStandardTextMessage( _( "Warning" ), warningMessage, Dialog::OK );
    }

    Game::SetLastSaveName( filePath );
    conf.SetGameType( conf.GameType() | Game::TYPE_LOADFILE );

    static_assert( LAST_SUPPORTED_FORMAT_VERSION < FORMAT_VERSION_1109_RELEASE, "Remove the logic below." );
    if ( Game::GetVersionOfCurrentSaveFile() < FORMAT_VERSION_1109_RELEASE && header.info.version != GameVersion::RESURRECTION
         && fheroes2::getCurrentLanguage() == fheroes2::SupportedLanguage::French && fheroes2::getResourceLanguage() == fheroes2::SupportedLanguage::French ) {
        // Text strings should not contain special ASCII characters. These characters can appear by 2 reasons:
        // - hacked maps
        // - using a French version of the original Editor
        // Therefore, we try to fix them here.

        fheroes2::fixFrenchCharactersForMP2Map( header.info.name );
        fheroes2::fixFrenchCharactersForMP2Map( header.info.description );

        world.fixFrenchCharactersInStrings();
    }

    return returnValue;
}

bool Game::LoadSAV2FileInfo( std::string filePath, Maps::FileInfo & fileInfo )
{
    DEBUG_LOG( DBG_GAME, DBG_INFO, filePath )

    StreamFile fs;
    fs.setBigendian( true );

    if ( !fs.open( filePath, "rb" ) ) {
        DEBUG_LOG( DBG_GAME, DBG_WARN, "Error opening the file " << filePath )
        return false;
    }

    uint16_t magicNumber = 0;
    fs >> magicNumber;

    if ( magicNumber != saveFileMagicNumber ) {
        DEBUG_LOG( DBG_GAME, DBG_WARN, "Invalid file identifier in the file " << filePath )
        return false;
    }

    std::string saveFileVersionStr;
    uint16_t saveFileVersion = 0;

    fs >> saveFileVersionStr >> saveFileVersion;

    DEBUG_LOG( DBG_GAME, DBG_TRACE, "Version of the file " << filePath << ": " << saveFileVersion )

    if ( saveFileVersion > CURRENT_FORMAT_VERSION || saveFileVersion < LAST_SUPPORTED_FORMAT_VERSION ) {
        return false;
    }

    SetVersionOfCurrentSaveFile( saveFileVersion );

    HeaderSAV header;
    fs >> header;

    if ( fs.fail() ) {
        return false;
    }

    if ( ( Settings::Get().GameType() & header.gameType ) == 0 ) {
        return false;
    }

    fileInfo = std::move( header.info );
    fileInfo.filename = std::move( filePath );

    return true;
}

void Game::SetVersionOfCurrentSaveFile( const uint16_t version )
{
    versionOfCurrentSaveFile = version;
}

uint16_t Game::GetVersionOfCurrentSaveFile()
{
    return versionOfCurrentSaveFile;
}

const std::string & Game::GetLastSaveName()
{
    return lastSaveName;
}

void Game::SetLastSaveName( const std::string & name )
{
    lastSaveName = name;
}

std::string Game::GetSaveDir()
{
    return System::concatPath( System::concatPath( System::GetDataDirectory( "fheroes2" ), "files" ), "save" );
}

std::vector<uint8_t> Game::SerializeWorldState()
{
    RWStreamBuf dataStream;
    dataStream.setBigendian( true );

    dataStream << World::Get() << Settings::Get() << GameOver::Result::Get();
    if ( Settings::Get().isCampaignGameType() ) {
        dataStream << Campaign::CampaignSaveData::Get();
    }

    if ( dataStream.fail() ) {
        return {};
    }

    return dataStream.getRaw( 0 );
}

bool Game::DeserializeWorldState( const std::vector<uint8_t> & buffer )
{
    if ( buffer.empty() ) {
        return false;
    }

    ROStreamBuf dataStream( buffer );
    dataStream.setBigendian( true );

    const uint16_t previousVersion = Game::GetVersionOfCurrentSaveFile();
    Game::SetVersionOfCurrentSaveFile( CURRENT_FORMAT_VERSION );

    dataStream >> World::Get() >> Settings::Get() >> GameOver::Result::Get();
    if ( !dataStream.fail() && Settings::Get().isCampaignGameType() ) {
        dataStream >> Campaign::CampaignSaveData::Get();
    }

    Game::SetVersionOfCurrentSaveFile( previousVersion );

    return !dataStream.fail();
}

uint64_t Game::HashWorldState()
{
    const std::vector<uint8_t> buffer = SerializeWorldState();
    if ( buffer.empty() ) {
        return 0;
    }

    // FNV-1a 64-bit hash over the serialized state bytes.
    uint64_t hash = 14695981039346656037ULL;
    for ( const uint8_t byte : buffer ) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }

    return hash;
}

bool Game::RunStateHashSelfTest( const std::string & mapPath )
{
    // Fix the process/thread RNG before the World singleton is constructed so
    // that two separate harness runs on the same map start from the same state.
    // This is not a determinism feature of the game itself.
    const auto resetHarnessRandom = []() { Rand::CurrentThreadRandomDevice() = Rand::PCG32( 0x5F3759DFULL ); };
    resetHarnessRandom();

    Settings & conf = Settings::Get();
    World & currentWorld = World::Get();

    const auto loadState = [&]() -> bool {
        resetHarnessRandom();

        Maps::FileInfo mapInfo;
        if ( !mapInfo.readResurrectionMap( mapPath, false, fheroes2::SupportedLanguage::English ) ) {
            std::cerr << "Failed to read map file: " << mapPath << std::endl;
            return false;
        }

        conf.SetGameType( Game::TYPE_STANDARD );
        conf.setCurrentMapInfo( std::move( mapInfo ) );
        conf.GetPlayers().SetStartGame();

        if ( !currentWorld.loadResurrectionMap( conf.getCurrentMapInfo().filename ) ) {
            std::cerr << "Failed to load map into world: " << mapPath << std::endl;
            return false;
        }

        // Advance a few days so the harness covers a mid-game state rather than
        // the pristine day-0 map state.
        for ( int i = 0; i < 3; ++i ) {
            currentWorld.NewDay();
        }

        // Puzzle reveal orders are shuffled when the World singleton is
        // constructed (before main). Normalize them for the harness so that
        // two separate process runs on the same map compare the same state.
        for ( const PlayerColor color : { PlayerColor::BLUE, PlayerColor::GREEN, PlayerColor::RED, PlayerColor::YELLOW, PlayerColor::ORANGE, PlayerColor::PURPLE,
                                         PlayerColor::NONE } ) {
            currentWorld.GetKingdom( color ).PuzzleMaps().resetTileOrder();
        }

        return true;
    };

    if ( !loadState() ) {
        return false;
    }

    const uint64_t initialHash = Game::HashWorldState();
    const std::vector<uint8_t> serialized = Game::SerializeWorldState();
    if ( serialized.empty() ) {
        std::cerr << "State serialization failed." << std::endl;
        return false;
    }

    if ( !Game::DeserializeWorldState( serialized ) ) {
        std::cerr << "State deserialization failed." << std::endl;
        return false;
    }

    const uint64_t roundTripHash = Game::HashWorldState();

    // Reload and replay the same short session from the fixed harness seed to
    // demonstrate that two runs of the same session produce the same hash.
    if ( !loadState() ) {
        return false;
    }

    const uint64_t secondRunHash = Game::HashWorldState();

    std::cout << "Map: " << mapPath << '\n';
    std::cout << "Serialized bytes: " << serialized.size() << '\n';
    std::cout << "Initial state hash:  " << initialHash << '\n';
    std::cout << "Round-trip hash:     " << roundTripHash << '\n';
    std::cout << "Second run hash:     " << secondRunHash << '\n';

    const bool roundTripOk = ( initialHash != 0 ) && ( initialHash == roundTripHash );
    const bool repeatRunOk = ( initialHash == secondRunHash );
    std::cout << "round-trip: " << ( roundTripOk ? "PASS" : "FAIL" ) << '\n';
    std::cout << "repeat-run: " << ( repeatRunOk ? "PASS" : "FAIL" ) << '\n';

    // Collecting a move order must not mutate the serialized World state.
    // Clear fog for human players first, as StartGame() does when a new map starts,
    // so pathfinding can actually produce a route.
    const PlayerColorsSet humanColors = conf.GetPlayers().GetColors( CONTROL_HUMAN );
    for ( const PlayerColor color : PlayerColorsVector( humanColors ) ) {
        currentWorld.ClearFog( color );
    }

    bool collectionOrderCreated = false;
    int32_t collectedHeroId = -1;
    PlayerColor collectedHeroColor = PlayerColor::NONE;
    const uint64_t beforeOrderHash = Game::HashWorldState();

    for ( const PlayerColor color : PlayerColorsVector( humanColors ) ) {
        for ( Heroes * hero : currentWorld.GetKingdom( color ).GetHeroes() ) {
            if ( hero == nullptr || !hero->MayStillMove( true, false ) ) {
                continue;
            }

            TurnOrders orders;
            orders.color = color;

            for ( size_t tileIndex = 0; tileIndex < currentWorld.getSize(); ++tileIndex ) {
                if ( collectHeroMoveOrder( orders, *hero, static_cast<int32_t>( tileIndex ) ) ) {
                    collectionOrderCreated = true;
                    collectedHeroId = hero->GetID();
                    collectedHeroColor = color;
                    break;
                }
            }

            if ( collectionOrderCreated ) {
                break;
            }
        }

        if ( collectionOrderCreated ) {
            break;
        }
    }

    const uint64_t afterOrderHash = Game::HashWorldState();
    const bool collectionNoMutation = collectionOrderCreated && beforeOrderHash == afterOrderHash;
    std::cout << "order collection (no world mutation): " << ( collectionNoMutation ? "PASS" : "FAIL" ) << '\n';

    bool actionOrderOk = false;
    if ( collectionNoMutation ) {
        Heroes * hero = currentWorld.GetHeroes( collectedHeroId );
        if ( hero != nullptr ) {
            const bool wasSleeping = hero->Modes( Heroes::SLEEPER );

            TurnOrders actionOrders;
            actionOrders.color = collectedHeroColor;
            const uint64_t beforeActionHash = Game::HashWorldState();
            const bool actionCollected = collectHeroActionOrder( actionOrders, *hero, OrderType::ToggleSleep );
            const bool actionCollectionNoMutation = actionCollected && ( Game::HashWorldState() == beforeActionHash );

            TurnResolutionResult actionResult;
            const fheroes2::GameMode actionMode = Game::ResolveTurnOrders( actionOrders, actionResult, false );
            const bool toggled = ( hero->Modes( Heroes::SLEEPER ) != wasSleeping );

            actionOrderOk = actionCollectionNoMutation && ( actionMode == fheroes2::GameMode::CANCEL ) && toggled;
        }
    }
    std::cout << "hero action order (collect + resolve): " << ( actionOrderOk ? "PASS" : "FAIL" ) << '\n';

    bool orderSerializationOk = false;
    if ( collectionNoMutation ) {
        if ( const Heroes * hero = currentWorld.GetHeroes( collectedHeroId ); hero != nullptr ) {
            TurnOrders wireOrders;
            wireOrders.color = collectedHeroColor;

            const std::array<OrderType, 15> allOrderTypes = { OrderType::MoveHero,         OrderType::DefaultHeroAction, OrderType::DigArtifact,
                                                              OrderType::CastSpell,        OrderType::ToggleSleep,       OrderType::BuildCastle,
                                                              OrderType::RecruitCastleMonster, OrderType::RecruitCastleHero, OrderType::BuyCastleBoat,
                                                              OrderType::BuySpellBook,     OrderType::MarketplaceTrade,  OrderType::DismissHero,
                                                              OrderType::SetHeroArmy,      OrderType::SetHeroArtifacts,  OrderType::SetCastleArmy };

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
                order.path.push_back( Route::Step( static_cast<int32_t>( i + 200 ), static_cast<int32_t>( i + 201 ), Direction::TOP,
                                                   static_cast<uint32_t>( i + 7 ) ) );
                wireOrders.orders.push_back( std::move( order ) );
            }

            const std::vector<uint8_t> wireBytes = serializeTurnOrders( wireOrders );
            TurnOrders decoded;
            const bool decodedOk = ( !wireBytes.empty() ) && deserializeTurnOrders( wireBytes, decoded );
            const std::vector<uint8_t> reencoded = serializeTurnOrders( decoded );
            orderSerializationOk = decodedOk && ( reencoded == wireBytes ) && ( decoded.orders.size() == wireOrders.orders.size() );
        }
    }
    std::cout << "turn order serialization: " << ( orderSerializationOk ? "PASS" : "FAIL" ) << '\n';

    bool decisionOrderOk = false;
    {
        TurnResolutionResult decisionResult;
        std::vector<DecisionOrder> providedDecisions;
        DecisionOrder yesDecision;
        yesDecision.type = DecisionType::ButtonChoice;
        yesDecision.value = Dialog::YES;
        providedDecisions.push_back( yesDecision );

        DecisionOrder countDecision;
        countDecision.type = DecisionType::IntegerChoice;
        countDecision.value = 7;
        countDecision.accepted = true;
        providedDecisions.push_back( countDecision );

        const ResolutionDecisionScope decisionScope( decisionResult, &providedDecisions );
        const int choice = fheroes2::showStandardTextMessage( "test", "yes or no", Dialog::YES | Dialog::NO );
        const int acknowledgement = fheroes2::showStandardTextMessage( "test", "ok", Dialog::OK );
        int32_t selectedCount = 0;
        const bool countAccepted = Dialog::SelectCount( "test count", 1, 10, selectedCount );

        decisionOrderOk = ( choice == Dialog::YES ) && ( acknowledgement == Dialog::OK ) && countAccepted && ( selectedCount == 7 )
                          && ( decisionResult.decisions.size() == 2 ) && ( decisionResult.decisions[0].type == DecisionType::ButtonChoice )
                          && ( decisionResult.decisions[0].value == Dialog::YES ) && ( decisionResult.decisions[1].type == DecisionType::IntegerChoice )
                          && ( decisionResult.decisions[1].value == 7 );
    }

    std::cout << "resolution decision order: " << ( decisionOrderOk ? "PASS" : "FAIL" ) << '\n';

    bool marketplaceDecisionOk = false;
    if ( collectionNoMutation ) {
        Kingdom & marketplaceKingdom = currentWorld.GetKingdom( collectedHeroColor );
        marketplaceKingdom.AddFundsResource( Funds( Resource::WOOD, 10 ) );

        const int32_t woodBefore = marketplaceKingdom.GetFunds().wood;
        const int32_t goldBefore = marketplaceKingdom.GetFunds().gold;

        TurnResolutionResult marketplaceResult;
        std::vector<DecisionOrder> providedTrades;
        DecisionOrder trade;
        trade.type = DecisionType::MarketplaceTrade;
        trade.objectIndex = Resource::WOOD;
        trade.secondaryIndex = Resource::GOLD;
        trade.count = 1;
        trade.count2 = 7;
        providedTrades.push_back( trade );

        const ResolutionDecisionScope tradeScope( marketplaceResult, &providedTrades );
        Dialog::Marketplace( marketplaceKingdom, false );

        marketplaceDecisionOk = ( static_cast<int32_t>( marketplaceKingdom.GetFunds().wood ) == woodBefore - 1 )
                                && ( static_cast<int32_t>( marketplaceKingdom.GetFunds().gold ) == goldBefore + 7 )
                                && ( marketplaceResult.decisions.size() == 1 ) && ( marketplaceResult.decisions[0].type == DecisionType::MarketplaceTrade );
    }

    std::cout << "resolution marketplace decision: " << ( marketplaceDecisionOk ? "PASS" : "FAIL" ) << '\n';

    bool customDecisionsOk = false;
    if ( collectionNoMutation ) {
        Heroes * decisionHero = currentWorld.GetHeroes( collectedHeroId );
        if ( decisionHero != nullptr ) {
            TurnResolutionResult customResult;

            std::vector<DecisionOrder> joinDecisions;
            DecisionOrder join;
            join.type = DecisionType::ButtonChoice;
            join.value = Dialog::YES;
            joinDecisions.push_back( join );

            bool joinOk = false;
            bool goldOrExpOk = false;
            bool recruitOk = false;
            bool arenaOk = false;
            bool levelUpOk = false;

            {
                const ResolutionDecisionScope scope( customResult, &joinDecisions );
                joinOk = ( Dialog::ArmyJoinWithCost( Troop( Monster( Monster::PEASANT ), 10 ), 10, 100 ) == Dialog::YES );
            }
            {
                std::vector<DecisionOrder> goldDecisions;
                DecisionOrder gold;
                gold.type = DecisionType::ButtonChoice;
                gold.value = Dialog::YES;
                goldDecisions.push_back( gold );
                const ResolutionDecisionScope scope( customResult, &goldDecisions );
                goldOrExpOk = Dialog::SelectGoldOrExp( "test", "test", 100, 100, *decisionHero );
            }
            {
                std::vector<DecisionOrder> recruitDecisions;
                DecisionOrder recruit;
                recruit.type = DecisionType::RecruitMonster;
                recruit.objectIndex = Monster::PEASANT;
                recruit.count = 5;
                recruitDecisions.push_back( recruit );
                const ResolutionDecisionScope scope( customResult, &recruitDecisions );
                const Troop recruited = Dialog::RecruitMonster( Monster( Monster::PEASANT ), 10, false, 0 );
                recruitOk = ( recruited.GetCount() == 5 ) && ( recruited.GetID() == Monster::PEASANT );
            }
            {
                std::vector<DecisionOrder> arenaDecisions;
                DecisionOrder arena;
                arena.type = DecisionType::IntegerChoice;
                arena.value = Skill::Primary::DEFENSE;
                arena.accepted = true;
                arenaDecisions.push_back( arena );
                const ResolutionDecisionScope scope( customResult, &arenaDecisions );
                arenaOk = ( Dialog::SelectSkillFromArena() == Skill::Primary::DEFENSE );
            }
            {
                std::vector<DecisionOrder> levelUpDecisions;
                DecisionOrder levelUp;
                levelUp.type = DecisionType::IntegerChoice;
                levelUp.value = Skill::Secondary::WISDOM;
                levelUp.accepted = true;
                levelUpDecisions.push_back( levelUp );
                const ResolutionDecisionScope scope( customResult, &levelUpDecisions );
                levelUpOk = ( Dialog::LevelUpSelectSkill( "test", Skill::Primary::ATTACK, Skill::Secondary(), Skill::Secondary(), *decisionHero )
                              == Skill::Secondary::WISDOM );
            }

            customDecisionsOk = joinOk && goldOrExpOk && recruitOk && arenaOk && levelUpOk && ( customResult.decisions.size() == 5 );
        }
    }
    std::cout << "resolution custom decisions: " << ( customDecisionsOk ? "PASS" : "FAIL" ) << '\n';

    return roundTripOk && repeatRunOk && collectionNoMutation && actionOrderOk && orderSerializationOk && decisionOrderOk && marketplaceDecisionOk
           && customDecisionsOk;
}

std::string Game::GetSaveFileBaseName()
{
    std::string baseName = Settings::Get().getCurrentMapInfo().name;

    // Replace all non-ASCII characters by exclamation marks
    std::replace_if(
        baseName.begin(), baseName.end(), []( const unsigned char c ) { return ( c > 127 ); }, '!' );
    // Remove all non-printable characters
    baseName.erase( std::remove_if( baseName.begin(), baseName.end(), []( const unsigned char c ) { return !std::isprint( c ); } ), baseName.end() );
    // Replace all remaining non-alphanumeric characters (excluding exclamation marks) by underscores
    std::replace_if(
        baseName.begin(), baseName.end(), []( const unsigned char c ) { return ( c != '!' && !std::isalnum( c ) ); }, '_' );
    // If in the end there are no characters left, set the base name to "newgame"
    if ( baseName.empty() ) {
        baseName = "newgame";
    }

    return baseName;
}

std::string Game::GetSaveFileExtension()
{
    return GetSaveFileExtension( Settings::Get().GameType() );
}

std::string Game::GetSaveFileExtension( const int gameType )
{
    if ( gameType & Game::TYPE_STANDARD )
        return ".sav";
    else if ( gameType & Game::TYPE_CAMPAIGN )
        return ".savc";
    else if ( gameType & Game::TYPE_HOTSEAT )
        return ".savh";

    return ".savm";
}

bool Game::SaveCompletedCampaignScenario()
{
    return Save( System::concatPath( GetSaveDir(), GetSaveFileBaseName() ) + "_Complete" + GetSaveFileExtension() );
}

bool Game::RunSimultaneousTurnsSelfTest( const std::string & mapPath )
{
    const auto resetHarnessRandom = []() { Rand::CurrentThreadRandomDevice() = Rand::PCG32( 0x5F3759DFULL ); };

    Settings & conf = Settings::Get();
    World & currentWorld = World::Get();

    const auto loadFreshState = [&]() -> bool {
        resetHarnessRandom();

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
            std::cerr << "Map does not provide at least two players for simultaneous turns: " << mapPath << std::endl;
            return false;
        }

        conf.GetPlayers().SetStartGame();

        if ( !currentWorld.loadResurrectionMap( conf.getCurrentMapInfo().filename ) ) {
            std::cerr << "Failed to load map into world: " << mapPath << std::endl;
            return false;
        }

        // Start on day 1 as StartGame() does.
        currentWorld.NewDay();

        for ( const PlayerColor color : PlayerColorsVector( conf.GetPlayers().GetColors( CONTROL_HUMAN ) ) ) {
            currentWorld.ClearFog( color );
        }

        return true;
    };

    const auto getHumanColors = [&conf]() {
        return PlayerColorsVector( conf.GetPlayers().GetColors( CONTROL_HUMAN ) );
    };

    const auto isSafeTile = [&currentWorld]( const int32_t index ) {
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
    };

    const auto orderIsSafe = [&isSafeTile]( const Heroes & hero, const PlayerOrder & order ) {
        if ( order.path.empty() || !isSafeTile( order.tileIndex ) ) {
            return false;
        }

        for ( const Route::Step & step : order.path ) {
            if ( !isSafeTile( step.GetIndex() ) || !Maps::getMonstersProtectingTile( step.GetIndex(), false ).empty() ) {
                return false;
            }
        }

        return hero.GetColor() != PlayerColor::NONE;
    };

    const auto findHeroForColor = [&currentWorld]( const PlayerColor color ) -> Heroes * {
        for ( Heroes * hero : currentWorld.GetKingdom( color ).GetHeroes() ) {
            if ( hero != nullptr && hero->isActive() && hero->MayStillMove( true, false ) ) {
                return hero;
            }
        }

        return nullptr;
    };

    const auto findOpenHorizontalRun = [&currentWorld, &isSafeTile]() -> int32_t {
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
    };

    const auto relocateHeroesToOpenRun = [&]( Heroes & hero0, Heroes & hero1, const int32_t runStart ) {
        hero0.GetPath().Reset();
        hero0.SetMove( false );
        hero1.GetPath().Reset();
        hero1.SetMove( false );

        hero0.Move2Dest( runStart );
        hero1.Move2Dest( runStart + 4 );

        currentWorld.resetPathfinder();

        for ( const PlayerColor color : PlayerColorsVector( conf.GetPlayers().GetColors( CONTROL_HUMAN ) ) ) {
            currentWorld.ClearFog( color );
        }
    };

    const auto makeOrderFromCandidates = [&orderIsSafe]( TurnOrders & orders, Heroes & hero, const std::vector<int32_t> & candidates, int32_t & destinationOut ) -> bool {
        if ( !hero.MayStillMove( true, false ) ) {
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
    };

    if ( !loadFreshState() ) {
        return false;
    }

    std::cout << "Simultaneous turns self-test\n";

    const std::vector<PlayerColor> humanColors = getHumanColors();
    if ( humanColors.size() < 2 ) {
        std::cerr << "Not enough human players for simultaneous test." << std::endl;
        return false;
    }

    // ---------------------------------------------------------------------
    // Blocked-path test: both players target the same free tile. Player 0
    // resolves first and occupies it; player 1 must stop at the last valid
    // point and be reported as blocked.
    // ---------------------------------------------------------------------
    const int32_t openRunStart = findOpenHorizontalRun();
    if ( openRunStart < 0 ) {
        std::cerr << "Failed to find an open 5-tile run for the blocked-path test." << std::endl;
        return false;
    }

    Heroes * const player0Hero = findHeroForColor( humanColors[0] );
    Heroes * const player1Hero = findHeroForColor( humanColors[1] );

    if ( player0Hero == nullptr || player1Hero == nullptr ) {
        std::cerr << "Failed to find movable heroes for both human players." << std::endl;
        return false;
    }

    relocateHeroesToOpenRun( *player0Hero, *player1Hero, openRunStart );

    const int32_t contestedDestination = openRunStart + 2;

    TurnOrders player0Orders;
    player0Orders.color = humanColors[0];
    if ( !collectHeroMoveOrder( player0Orders, *player0Hero, contestedDestination ) ) {
        std::cerr << "Failed to collect player 0 contested order." << std::endl;
        return false;
    }

    TurnOrders player1Orders;
    player1Orders.color = humanColors[1];
    if ( !collectHeroMoveOrder( player1Orders, *player1Hero, contestedDestination ) ) {
        std::cerr << "Failed to collect player 1 contested order." << std::endl;
        return false;
    }

    const PlayerOrder * const player1Order = player1Orders.findHeroMove( player1Hero->GetID() );
    if ( player1Order == nullptr || player1Order->path.size() < 2 ) {
        std::cerr << "Expected player 1 contested path to have at least two steps." << std::endl;
        return false;
    }

    const int32_t player1StartIndex = player1Hero->GetIndex();

    {
        TurnResolutionResult result0;
        if ( Game::ResolveTurnOrders( player0Orders, result0, false ) != fheroes2::GameMode::CANCEL ) {
            std::cerr << "Player 0 resolution failed unexpectedly." << std::endl;
            return false;
        }

        if ( result0.isPathBlocked( player0Hero->GetID() ) || player0Hero->GetIndex() != contestedDestination ) {
            std::cerr << "Player 0 did not reach the contested destination." << std::endl;
            return false;
        }

        TurnResolutionResult result1;
        if ( Game::ResolveTurnOrders( player1Orders, result1, false ) != fheroes2::GameMode::CANCEL ) {
            std::cerr << "Player 1 resolution failed unexpectedly." << std::endl;
            return false;
        }

        const bool blockedReported = result1.isPathBlocked( player1Hero->GetID() );
        const bool stoppedAtLastValidPoint = ( player1Hero->isActive() ) && ( player1Hero->GetIndex() != contestedDestination )
                                            && ( player1Hero->GetIndex() != player1StartIndex )
                                            && ( currentWorld.getTile( player1Hero->GetIndex() ).getHero() == player1Hero );

        std::cout << "blocked-path (occupied tile): " << ( blockedReported && stoppedAtLastValidPoint ? "PASS" : "FAIL" )
                  << " (start=" << player1StartIndex << ", stopped=" << player1Hero->GetIndex() << ", contested=" << contestedDestination
                  << ", reported=" << blockedReported << ")\n";

        if ( !blockedReported || !stoppedAtLastValidPoint ) {
            return false;
        }
    }

    // Destination object/owner changed between collection and resolution
    // (same check covers a mine taken or monster killed by player 0).
    if ( !loadFreshState() ) {
        return false;
    }

    const int32_t changedRunStart = findOpenHorizontalRun();
    if ( changedRunStart < 0 ) {
        std::cerr << "Failed to find an open run for the blocked destination test." << std::endl;
        return false;
    }

    Heroes * changedHero0 = findHeroForColor( getHumanColors()[0] );
    Heroes * changedHero1 = findHeroForColor( getHumanColors()[1] );
    if ( changedHero0 == nullptr || changedHero1 == nullptr ) {
        std::cerr << "Failed to find heroes for the blocked destination test." << std::endl;
        return false;
    }

    relocateHeroesToOpenRun( *changedHero0, *changedHero1, changedRunStart );

    TurnOrders changedOrders;
    changedOrders.color = changedHero0->GetColor();
    const int32_t changedDestination = changedRunStart + 2;
    if ( !collectHeroMoveOrder( changedOrders, *changedHero0, changedDestination ) ) {
        std::cerr << "Failed to collect changed destination order." << std::endl;
        return false;
    }

    PlayerOrder * changedOrder = changedOrders.findHeroMove( changedHero0->GetID() );
    if ( changedOrder == nullptr || changedOrder->path.size() < 2 ) {
        std::cerr << "Changed destination order has no multi-step path." << std::endl;
        return false;
    }

    const PlayerColor originalDestinationOwner = changedOrder->destinationObjectOwner;
    changedOrder->destinationObjectOwner = ( originalDestinationOwner == PlayerColor::NONE ? PlayerColor::BLUE : PlayerColor::NONE );

    TurnResolutionResult changedResult;
    const fheroes2::GameMode changedMode = Game::ResolveTurnOrders( changedOrders, changedResult, false );
    const bool changedBlocked = changedResult.isPathBlocked( changedHero0->GetID() );
    const bool changedStoppedEarly = changedHero0->isActive() && changedHero0->GetIndex() == changedRunStart + 1;

    std::cout << "blocked-path (destination changed): " << ( ( changedMode == fheroes2::GameMode::CANCEL ) && changedBlocked && changedStoppedEarly ? "PASS" : "FAIL" )
              << " (stopped=" << changedHero0->GetIndex() << ", reported=" << changedBlocked << ")\n";

    if ( changedMode != fheroes2::GameMode::CANCEL || !changedBlocked || !changedStoppedEarly ) {
        return false;
    }

    // ---------------------------------------------------------------------
    // Scripted multi-turn run: several consecutive simultaneous turns with
    // both players submitting and resolving a move order each turn.
    // ---------------------------------------------------------------------
    if ( !loadFreshState() ) {
        return false;
    }

    const int32_t scriptedRunStart = findOpenHorizontalRun();
    if ( scriptedRunStart < 0 ) {
        std::cerr << "Failed to find an open 5-tile run for the scripted turn test." << std::endl;
        return false;
    }

    Heroes * scriptedHero0 = findHeroForColor( getHumanColors()[0] );
    Heroes * scriptedHero1 = findHeroForColor( getHumanColors()[1] );
    if ( scriptedHero0 == nullptr || scriptedHero1 == nullptr ) {
        std::cerr << "Failed to find movable heroes for the scripted turn test." << std::endl;
        return false;
    }

    const int32_t scriptedHero0Id = scriptedHero0->GetID();
    const int32_t scriptedHero1Id = scriptedHero1->GetID();
    const PlayerColor scriptedColor0 = scriptedHero0->GetColor();
    const PlayerColor scriptedColor1 = scriptedHero1->GetColor();

    relocateHeroesToOpenRun( *scriptedHero0, *scriptedHero1, scriptedRunStart );

    bool scriptedTurnsOk = true;

    for ( int turn = 0; turn < 3 && scriptedTurnsOk; ++turn ) {
        if ( turn > 0 ) {
            currentWorld.NewDay();
        }

        for ( const PlayerColor color : { scriptedColor0, scriptedColor1 } ) {
            currentWorld.ClearFog( color );
            Kingdom & kingdom = currentWorld.GetKingdom( color );
            kingdom.ActionBeforeTurn();
            kingdom.ActionNewDayResourceUpdate( nullptr );
        }

        Heroes * hero0 = currentWorld.GetHeroes( scriptedHero0Id );
        Heroes * hero1 = currentWorld.GetHeroes( scriptedHero1Id );
        if ( hero0 == nullptr || hero1 == nullptr ) {
            std::cerr << "A scripted hero disappeared at turn " << turn << std::endl;
            scriptedTurnsOk = false;
            break;
        }

        const int32_t hero0Start = hero0->GetIndex();
        const int32_t hero1Start = hero1->GetIndex();

        TurnOrders orders0;
        orders0.color = scriptedColor0;
        TurnOrders orders1;
        orders1.color = scriptedColor1;

        int32_t destination0 = -1;
        int32_t destination1 = -1;

        if ( !makeOrderFromCandidates( orders0, *hero0, { scriptedRunStart, scriptedRunStart + 1 }, destination0 )
             || !makeOrderFromCandidates( orders1, *hero1, { scriptedRunStart + 4, scriptedRunStart + 3 }, destination1 ) ) {
            std::cerr << "Failed to create scripted move orders at turn " << turn << std::endl;
            scriptedTurnsOk = false;
            break;
        }

        // Resolve in fixed player-index order (player 0, then player 1).
        TurnResolutionResult result0;
        TurnResolutionResult result1;
        const fheroes2::GameMode mode0 = Game::ResolveTurnOrders( orders0, result0, false );
        const fheroes2::GameMode mode1 = Game::ResolveTurnOrders( orders1, result1, false );

        const bool ordersResolved = ( mode0 == fheroes2::GameMode::CANCEL ) && ( mode1 == fheroes2::GameMode::CANCEL );
        const bool heroesMoved = hero0->isActive() && hero1->isActive() && hero0->GetIndex() != hero0Start && hero1->GetIndex() != hero1Start
                                 && hero0->GetIndex() == destination0 && hero1->GetIndex() == destination1;
        const bool noUnexpectedBlock = !result0.isPathBlocked( scriptedHero0Id ) && !result1.isPathBlocked( scriptedHero1Id );

        if ( !ordersResolved || !heroesMoved || !noUnexpectedBlock ) {
            std::cerr << "Scripted simultaneous turn " << ( turn + 1 ) << " failed: resolved=" << ordersResolved << " moved=" << heroesMoved
                      << " blocked0=" << result0.isPathBlocked( scriptedHero0Id ) << " blocked1=" << result1.isPathBlocked( scriptedHero1Id ) << std::endl;
            scriptedTurnsOk = false;
            break;
        }

        // Verify the full state still serializes/deserializes with the same hash.
        const uint64_t stateHash = Game::HashWorldState();
        const std::vector<uint8_t> stateBytes = Game::SerializeWorldState();
        const bool stateRoundTripOk = ( !stateBytes.empty() ) && Game::DeserializeWorldState( stateBytes ) && ( Game::HashWorldState() == stateHash );

        std::cout << "scripted simultaneous turn " << ( turn + 1 ) << ": " << ( stateRoundTripOk ? "PASS" : "FAIL" ) << " (day=" << currentWorld.CountDay()
                  << ", bytes=" << stateBytes.size() << ")\n";

        if ( !stateRoundTripOk ) {
            scriptedTurnsOk = false;
        }
    }

    if ( !scriptedTurnsOk ) {
        return false;
    }

    // ---------------------------------------------------------------------
    // Management order test: temporary dialog-style mutation is recorded as an
    // order, discarded by restoring the pre-turn snapshot, and replayed to the
    // same final state.
    // ---------------------------------------------------------------------
    if ( !loadFreshState() ) {
        return false;
    }

    const std::vector<PlayerColor> managementColors = getHumanColors();

    // Kingdom management order test (marketplace trade).
    Kingdom & tradeKingdom = currentWorld.GetKingdom( managementColors[0] );
    tradeKingdom.AddFundsResource( Funds( Resource::WOOD, 100000 ) );

    const uint64_t preTradeHash = Game::HashWorldState();
    const std::vector<uint8_t> preTradeState = Game::SerializeWorldState();

    TurnOrders tradeOrders;
    tradeOrders.color = managementColors[0];
    setActiveOrderCollection( &tradeOrders );
    tradeKingdom.OddFundsResource( Funds( Resource::WOOD, 1 ) );
    tradeKingdom.AddFundsResource( Funds( Resource::GOLD, 7 ) );
    recordMarketplaceTradeOrder( tradeKingdom, Resource::WOOD, Resource::GOLD, 1, 7 );
    setActiveOrderCollection( nullptr );

    const uint64_t postTradeHash = Game::HashWorldState();
    const bool tradeRecorded = !tradeOrders.empty() && ( postTradeHash != preTradeHash );

    TurnResolutionResult tradeResult;
    const bool tradeRestored = Game::DeserializeWorldState( preTradeState );
    const fheroes2::GameMode tradeMode = Game::ResolveTurnOrders( tradeOrders, tradeResult, false );
    const bool tradeReplayOk = tradeRestored && ( tradeMode == fheroes2::GameMode::CANCEL ) && ( Game::HashWorldState() == postTradeHash );

    std::cout << "marketplace trade order (record + restore + replay): " << ( tradeRecorded && tradeReplayOk ? "PASS" : "FAIL" ) << '\n';

    if ( !tradeRecorded || !tradeReplayOk ) {
        return false;
    }

    // Castle army state order test (serialized payload).
    Castle * armyCastle = nullptr;
    for ( const PlayerColor color : managementColors ) {
        for ( Castle * castle : currentWorld.GetKingdom( color ).GetCastles() ) {
            if ( castle != nullptr && castle->GetArmy().GetTroop( 0 ) != nullptr && castle->GetArmy().GetTroop( 0 )->isValid() ) {
                armyCastle = castle;
                break;
            }
        }
        if ( armyCastle != nullptr ) {
            break;
        }
    }

    if ( armyCastle == nullptr ) {
        std::cerr << "No castle with an army available for the castle army order test." << std::endl;
        return false;
    }

    const std::vector<uint8_t> preCastleArmyState = Game::SerializeWorldState();
    armyCastle->GetArmy().GetTroop( 0 )->SetCount( armyCastle->GetArmy().GetTroop( 0 )->GetCount() + 1 );

    TurnOrders castleArmyOrders;
    castleArmyOrders.color = armyCastle->GetColor();
    setActiveOrderCollection( &castleArmyOrders );
    recordCastleArmyStateOrder( *armyCastle );
    setActiveOrderCollection( nullptr );

    const uint64_t postCastleArmyHash = Game::HashWorldState();

    TurnResolutionResult castleArmyResult;
    const bool castleArmyRestored = Game::DeserializeWorldState( preCastleArmyState );
    const fheroes2::GameMode castleArmyMode = Game::ResolveTurnOrders( castleArmyOrders, castleArmyResult, false );
    const bool castleArmyReplayOk = castleArmyRestored && ( castleArmyMode == fheroes2::GameMode::CANCEL ) && ( Game::HashWorldState() == postCastleArmyHash );

    std::cout << "castle army state order (serialize + restore + replay): " << ( castleArmyReplayOk ? "PASS" : "FAIL" ) << '\n';

    if ( !castleArmyReplayOk ) {
        return false;
    }

    // Army state order test (serialized payload).
    Heroes * armyHero = nullptr;
    for ( const PlayerColor color : managementColors ) {
        for ( Heroes * hero : currentWorld.GetKingdom( color ).GetHeroes() ) {
            if ( hero != nullptr && hero->isActive() && hero->GetArmy().GetTroop( 0 ) != nullptr && hero->GetArmy().GetTroop( 0 )->isValid() ) {
                armyHero = hero;
                break;
            }
        }
        if ( armyHero != nullptr ) {
            break;
        }
    }

    if ( armyHero == nullptr ) {
        std::cerr << "No hero with an army available for the army order test." << std::endl;
        return false;
    }

    const std::vector<uint8_t> preArmyState = Game::SerializeWorldState();
    const uint32_t originalCount = armyHero->GetArmy().GetTroop( 0 )->GetCount();
    armyHero->GetArmy().GetTroop( 0 )->SetCount( originalCount + 1 );

    TurnOrders armyOrders;
    armyOrders.color = armyHero->GetColor();
    setActiveOrderCollection( &armyOrders );
    recordHeroArmyStateOrder( *armyHero );
    setActiveOrderCollection( nullptr );

    const uint64_t postArmyHash = Game::HashWorldState();

    TurnResolutionResult armyResult;
    const bool armyRestored = Game::DeserializeWorldState( preArmyState );
    const fheroes2::GameMode armyMode = Game::ResolveTurnOrders( armyOrders, armyResult, false );
    const bool armyReplayOk = armyRestored && ( armyMode == fheroes2::GameMode::CANCEL ) && ( Game::HashWorldState() == postArmyHash );

    std::cout << "hero army state order (serialize + restore + replay): " << ( armyReplayOk ? "PASS" : "FAIL" ) << '\n';

    if ( !armyReplayOk ) {
        return false;
    }

    // ---------------------------------------------------------------------
    // Hero artifacts state order test.
    // ---------------------------------------------------------------------
    Heroes * artifactsHero = nullptr;
    for ( const PlayerColor color : managementColors ) {
        for ( Heroes * hero : currentWorld.GetKingdom( color ).GetHeroes() ) {
            if ( hero != nullptr && hero->isActive() ) {
                artifactsHero = hero;
                break;
            }
        }
        if ( artifactsHero != nullptr ) {
            break;
        }
    }

    if ( artifactsHero == nullptr ) {
        std::cerr << "No hero available for the artifact order test." << std::endl;
        return false;
    }

    const std::vector<uint8_t> preArtifactsState = Game::SerializeWorldState();
    const int newArtifactId = ( artifactsHero->GetBagArtifacts()[0].GetID() == Artifact::GAMBLER_LUCKY_COIN ) ? Artifact::ULTIMATE_SWORD
                                                                                                               : Artifact::GAMBLER_LUCKY_COIN;
    artifactsHero->GetBagArtifacts()[0] = Artifact( newArtifactId );

    TurnOrders artifactOrders;
    artifactOrders.color = artifactsHero->GetColor();
    setActiveOrderCollection( &artifactOrders );
    recordHeroArtifactsStateOrder( *artifactsHero );
    setActiveOrderCollection( nullptr );

    const uint64_t postArtifactsHash = Game::HashWorldState();

    TurnResolutionResult artifactsResult;
    const bool artifactsRestored = Game::DeserializeWorldState( preArtifactsState );
    const fheroes2::GameMode artifactsMode = Game::ResolveTurnOrders( artifactOrders, artifactsResult, false );
    const bool artifactsReplayOk = artifactsRestored && ( artifactsMode == fheroes2::GameMode::CANCEL ) && ( Game::HashWorldState() == postArtifactsHash );

    std::cout << "hero artifacts state order (serialize + restore + replay): " << ( artifactsReplayOk ? "PASS" : "FAIL" ) << '\n';

    if ( !artifactsReplayOk ) {
        return false;
    }

    // ---------------------------------------------------------------------
    // Hero dismiss order test.
    // ---------------------------------------------------------------------
    Heroes * dismissHero = nullptr;
    for ( const PlayerColor color : managementColors ) {
        for ( Heroes * hero : currentWorld.GetKingdom( color ).GetHeroes() ) {
            if ( hero != nullptr && hero->isActive() ) {
                dismissHero = hero;
                break;
            }
        }
        if ( dismissHero != nullptr ) {
            break;
        }
    }

    if ( dismissHero == nullptr ) {
        std::cerr << "No hero available for the dismiss order test." << std::endl;
        return false;
    }

    const int32_t dismissHeroId = dismissHero->GetID();
    const std::vector<uint8_t> preDismissState = Game::SerializeWorldState();

    TurnOrders dismissOrders;
    dismissOrders.color = dismissHero->GetColor();
    resetHarnessRandom();
    setActiveOrderCollection( &dismissOrders );
    dismissHero->Dismiss( 0 );
    setActiveOrderCollection( nullptr );

    const bool dismissRecorded = !dismissOrders.empty();
    const uint64_t postDismissHash = Game::HashWorldState();

    TurnResolutionResult dismissResult;
    const bool dismissRestored = Game::DeserializeWorldState( preDismissState );
    resetHarnessRandom();
    const fheroes2::GameMode dismissMode = Game::ResolveTurnOrders( dismissOrders, dismissResult, false );
    const Heroes * dismissedHeroAfter = currentWorld.GetHeroes( dismissHeroId );
    const bool dismissReplayOk = dismissRecorded && dismissRestored && ( dismissMode == fheroes2::GameMode::CANCEL )
                                 && ( Game::HashWorldState() == postDismissHash ) && ( dismissedHeroAfter != nullptr ) && !dismissedHeroAfter->isActive();

    std::cout << "hero dismiss order (record + restore + replay): " << ( dismissReplayOk ? "PASS" : "FAIL" ) << '\n';

    if ( !dismissReplayOk ) {
        return false;
    }

    // ---------------------------------------------------------------------
    // Dig artifact order test (headless action execution).
    // ---------------------------------------------------------------------
    if ( !loadFreshState() ) {
        return false;
    }

    Heroes * digHero = findHeroForColor( getHumanColors()[0] );
    if ( digHero == nullptr ) {
        std::cerr << "No hero available for the dig order test." << std::endl;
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
        std::cerr << "No suitable tile found for the dig order test." << std::endl;
        return false;
    }

    digHero->GetPath().Reset();
    digHero->Move2Dest( digTileIndex );

    TurnOrders digOrders;
    digOrders.color = digHero->GetColor();
    if ( !collectHeroActionOrder( digOrders, *digHero, OrderType::DigArtifact, digTileIndex ) ) {
        std::cerr << "Failed to collect dig order." << std::endl;
        return false;
    }

    const uint64_t preDigHash = Game::HashWorldState();
    TurnResolutionResult digResult;
    const fheroes2::GameMode digMode = Game::ResolveTurnOrders( digOrders, digResult, false );
    const bool digOk = ( digMode != fheroes2::GameMode::QUIT_GAME ) && ( digHero->GetMovePoints() == 0 )
                       && ( Game::HashWorldState() != preDigHash );

    std::cout << "hero dig artifact order (headless): " << ( digOk ? "PASS" : "FAIL" ) << '\n';

    return digOk;
}
