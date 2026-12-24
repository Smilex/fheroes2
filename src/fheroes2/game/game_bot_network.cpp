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

#include "game_bot_network.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ai_planner.h"
#include "battle_arena.h"
#include "color.h"
#include "game.h"
#include "game_bot_playtest.h"
#include "game_io.h"
#include "game_language.h"
#include "game_over.h"
#include "game_session.h"
#include "gns_transport.h"
#include "kingdom.h"
#include "lobby.h"
#include "maps_fileinfo.h"
#include "players.h"
#include "rand.h"
#include "settings.h"
#include "system.h"
#include "transport.h"
#include "world.h"

namespace
{
    using Clock = std::chrono::steady_clock;

    bool hasExpired( const Clock::time_point deadline )
    {
        return Clock::now() >= deadline;
    }

    void pumpNetworkBotClient( Game::NetworkBotResult & result, Network::ClientGameSession & session, const Game::NetworkBotOptions & options,
                               bool & droppedOnDecision )
    {
        session.process();

        TurnOrders liveMove;
        while ( session.takePendingLiveMove( liveMove ) ) {
        }
        session.applyDeferredWorldStates();

        if ( session.isInteractiveBattleActive() ) {
            session.processLocalInteractiveBattle();
        }

        if ( !session.isResyncing() ) {
            Network::PendingResolutionDecision request;
            while ( session.takePendingResolutionDecision( request ) ) {
                if ( options.dropOnDecision && !droppedOnDecision ) {
                    droppedOnDecision = true;
                    session.dropConnectionForReconnect();
                    session.process();
                    return;
                }
                if ( !request.worldState.empty() && !session.applyResolutionPromptWorldState( request.worldState ) ) {
                    session.submitResolutionDecision( request.requestId, std::vector<DecisionOrder>{} );
                    continue;
                }
                const std::vector<DecisionOrder> decisions = Game::Bot::makeDecision( request.prompt, options.seed ^ request.requestId );
                ++result.promptResponses;
                if ( !session.submitResolutionDecision( request.requestId, decisions ) ) {
                    break;
                }
            }
        }
    }

    bool reconnectNetworkBotClient( Game::NetworkBotResult & result, Network::ClientGameSession & session, const Game::NetworkBotOptions & options,
                                    const Clock::time_point deadline, bool & droppedOnDecision )
    {
        if ( !session.reconnect() ) {
            std::cerr << "Network bot client reconnect request failed." << std::endl;
            return false;
        }
        ++result.reconnects;

        while ( !hasExpired( deadline ) ) {
            pumpNetworkBotClient( result, session, options, droppedOnDecision );
            if ( session.isHostShutdown() ) {
                return false;
            }
            if ( session.isJoined() && session.isGameStarted() && session.isWorldSynced() ) {
                return true;
            }
            if ( session.isConnectionFailed() || session.isRejected() ) {
                if ( !session.reconnect() ) {
                    return false;
                }
                ++result.reconnects;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }

        std::cerr << "Timed out reconnecting network bot client." << std::endl;
        return false;
    }

    bool configureNetworkBotHost( const std::string & mapPath, const uint8_t requestedPlayerCount, std::vector<PlayerColor> & humanColors )
    {
        Settings & conf = Settings::Get();
        World & world = World::Get();

        Maps::FileInfo mapInfo;
        if ( !mapInfo.readResurrectionMap( mapPath, false, fheroes2::SupportedLanguage::English ) ) {
            std::cerr << "Failed to read map file: " << mapPath << std::endl;
            return false;
        }

        const PlayerColorsSet available = mapInfo.kingdomColors;
        const int availableCount = Color::Count( available );
        const int humanCount = ( requestedPlayerCount == 0 ) ? availableCount : static_cast<int>( requestedPlayerCount );
        if ( availableCount <= 0 || humanCount <= 0 || humanCount > availableCount ) {
            std::cerr << "Requested network bot player count (" << static_cast<int>( requestedPlayerCount ) << ") is invalid; map supports 1 to "
                      << availableCount << " players." << std::endl;
            return false;
        }

        conf.SetGameType( Game::TYPE_NETWORK );
        conf.setCurrentMapInfo( std::move( mapInfo ) );

        Players & players = conf.GetPlayers();
        int remainingHumans = humanCount;
        for ( Player * player : players ) {
            if ( player == nullptr ) {
                continue;
            }
            if ( remainingHumans > 0 ) {
                player->SetControl( CONTROL_HUMAN );
                --remainingHumans;
            }
            else {
                player->SetControl( CONTROL_AI );
            }
        }
        players.SetStartGame();

        humanColors.clear();
        for ( const Player * player : players ) {
            if ( player != nullptr && player->GetControl() == CONTROL_HUMAN ) {
                humanColors.push_back( player->GetColor() );
            }
        }
        if ( humanColors.empty() ) {
            std::cerr << "Map does not provide any human bot colors." << std::endl;
            return false;
        }

        if ( !world.loadResurrectionMap( conf.getCurrentMapInfo().filename ) ) {
            std::cerr << "Failed to load map into world: " << mapPath << std::endl;
            return false;
        }

        GameOver::Result::Get().Reset();
        for ( const PlayerColor color : { PlayerColor::BLUE, PlayerColor::GREEN, PlayerColor::RED, PlayerColor::YELLOW, PlayerColor::ORANGE, PlayerColor::PURPLE,
                                          PlayerColor::NONE } ) {
            world.GetKingdom( color ).PuzzleMaps().resetTileOrder();
        }
        for ( const Player * player : players ) {
            if ( player != nullptr ) {
                world.ClearFog( player->GetColor() );
            }
        }

        return true;
    }

    std::vector<Player *> sortedNetworkBotPlayers()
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

    bool waitForHostLobby( Network::HostLobby & lobby, const Clock::time_point deadline )
    {
        while ( !lobby.allPlayersJoined() || !lobby.allClientsReady() ) {
            lobby.process();
            if ( hasExpired( deadline ) ) {
                std::cerr << "Timed out waiting for network bot clients to join." << std::endl;
                return false;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }
        return true;
    }

    bool waitForClientLobby( Network::ClientLobby & lobby, const Clock::time_point deadline )
    {
        while ( !lobby.isGameStarted() ) {
            lobby.process();
            if ( lobby.isRejected() ) {
                std::cerr << "Network bot client rejected: " << lobby.rejectionReason() << std::endl;
                return false;
            }
            if ( lobby.isHostShutdown() ) {
                std::cerr << "Host closed the network bot lobby." << std::endl;
                return false;
            }
            if ( lobby.isConnectionFailed() ) {
                std::cerr << "Network bot client connection failed: " << lobby.connectionFailureReason() << std::endl;
                return false;
            }
            if ( lobby.canSignalReady() && !lobby.isLocalReady() ) {
                lobby.setLocalReady( true );
            }
            if ( hasExpired( deadline ) ) {
                std::cerr << "Timed out waiting for the network bot host to start the game." << std::endl;
                return false;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }
        return true;
    }

    bool waitForHashVerification( Network::HostGameSession & session, const Clock::time_point deadline )
    {
        while ( !session.allPeersHashVerified() ) {
            session.process();
            if ( session.stateResyncFailures() > 0 ) {
                return false;
            }
            if ( hasExpired( deadline ) ) {
                std::cerr << "Timed out waiting for clients to verify the authoritative state hash." << std::endl;
                return false;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }
        return true;
    }

    bool runNetworkBotHost( const Game::NetworkBotOptions & options, Game::NetworkBotResult & result )
    {
        Settings & conf = Settings::Get();
        World & world = World::Get();

        Rand::CurrentThreadRandomDevice() = Rand::PCG32( options.seed );

        std::vector<PlayerColor> humanColors;
        if ( !configureNetworkBotHost( options.mapOrAddress, options.playerCount, humanColors ) ) {
            return false;
        }

        auto transport = Network::createGameNetworkingSocketsTransport();
        if ( !transport ) {
            std::cerr << "GameNetworkingSockets support is not available in this build." << std::endl;
            return false;
        }

        Network::Endpoint endpoint;
        endpoint.port = options.port;
        endpoint.enablePortMapping = false;

        const std::string playerName = options.playerName.empty() ? std::string( "HostBot" ) : options.playerName;
        const std::string mapId = System::GetFileName( conf.getCurrentMapInfo().filename );

        Network::HostLobby host( std::move( transport ), mapId, playerName, humanColors, false );
        if ( !host.start( endpoint ) ) {
            std::cerr << "Unable to listen for network bot clients on port " << options.port << '.' << std::endl;
            return false;
        }

        std::cout << "Network bot host listening on port " << options.port << " for " << humanColors.size() << " players." << std::endl;

        const Clock::time_point deadline = Clock::now() + std::chrono::seconds( options.timeoutSeconds );
        if ( !waitForHostLobby( host, deadline ) || !host.startGame() ) {
            std::cerr << "Unable to start the network bot game." << std::endl;
            host.shutdown();
            return false;
        }

        Network::HostGameSession & session = host.gameSession();
        session.setManualPvpBattlesOnly( true );
        GameOver::Result & gameResult = GameOver::Result::Get();

        ResolutionPromptRequester promptRequester = [&result, &options]( const ResolutionPrompt & prompt ) -> std::optional<std::vector<DecisionOrder>> {
            ++result.promptResponses;
            return Game::Bot::makeDecision( prompt, options.seed ^ result.promptResponses );
        };

        bool success = true;
        for ( uint32_t day = 0; day < options.maxDays; ++day ) {
            world.NewDay();

            conf.SetCurrentColor( PlayerColor::NONE );
            const fheroes2::GameMode dayStartMode = gameResult.checkGameOver();
            if ( dayStartMode != fheroes2::GameMode::CANCEL ) {
                result.gameEnded = true;
                break;
            }

            std::vector<Player *> players = sortedNetworkBotPlayers();
            for ( const Player * player : players ) {
                if ( player == nullptr || player->GetControl() != CONTROL_HUMAN ) {
                    continue;
                }
                Kingdom & kingdom = world.GetKingdom( player->GetColor() );
                if ( !kingdom.isPlay() ) {
                    continue;
                }
                kingdom.ActionBeforeTurn();
                kingdom.ActionNewDayResourceUpdate( nullptr );
            }

            if ( !session.syncWorldState() || !session.requestOrders() ) {
                success = false;
                break;
            }
            session.beginTurn();

            const Network::HostGameSession::LiveMoveAnimator hostLiveMoveAnimator
                = []( const PlayerColor color, const PlayerOrder & order ) {
                      TurnOrders orders;
                      orders.color = color;
                      orders.orders.push_back( order );
                      TurnResolutionResult result;
                      Game::ResolveTurnOrders( orders, result, false );
                  };

            TurnOrders localOrders;
            localOrders.color = session.localColor();
            {
                TurnOrders managementOrders;
                Game::Bot::collectManagementOrders( session.localColor(), managementOrders );
                bool managementPending = !managementOrders.empty();
                std::set<int32_t> attemptedDestinations;

                const ResolutionPromptRequesterScope localPromptScope( &promptRequester );
                for ( uint32_t localMoveCount = 0; localMoveCount < 256; ++localMoveCount ) {
                    TurnOrders moveOrders;
                    Game::Bot::collectHeroMoveOrders( session.localColor(), moveOrders, options.seed, day + 1, &attemptedDestinations );
                    if ( moveOrders.empty() ) {
                        break;
                    }

                    attemptedDestinations.insert( moveOrders.orders.front().tileIndex );
                    TurnOrders liveOrders;
                    liveOrders.color = session.localColor();
                    if ( managementPending ) {
                        liveOrders.orders = managementOrders.orders;
                        managementPending = false;
                    }
                    liveOrders.orders.push_back( moveOrders.orders.front() );
                    result.ordersSubmitted += static_cast<uint32_t>( liveOrders.orders.size() );

                    if ( !session.submitLocalLiveMove( liveOrders ) ) {
                        success = false;
                        break;
                    }

                    const uint64_t hashBefore = Game::HashAuthoritativeWorldState();
                    while ( session.processPendingLiveMove( hostLiveMoveAnimator ) ) {
                    }
                    if ( Game::HashAuthoritativeWorldState() == hashBefore ) {
                        break;
                    }
                }
                if ( !success ) {
                    break;
                }

                if ( managementPending ) {
                    localOrders.orders = std::move( managementOrders.orders );
                    result.ordersSubmitted += static_cast<uint32_t>( localOrders.orders.size() );
                }
            }

            if ( !session.submitLocalOrders( localOrders ) ) {
                success = false;
                break;
            }

            while ( !session.allOrdersReady() ) {
                session.process();
                session.processPendingLiveMove( hostLiveMoveAnimator );
                if ( !session.disconnectedPlayerColors().empty() ) {
                    std::cerr << "A network bot player disconnected before submitting orders." << std::endl;
                    success = false;
                    break;
                }
                if ( hasExpired( deadline ) ) {
                    std::cerr << "Timed out waiting for network bot orders." << std::endl;
                    success = false;
                    break;
                }
                std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
            }
            if ( !success ) {
                break;
            }

            std::vector<TurnResolutionResult> results;
            bool resolved = false;
            {
                const ResolutionPromptRequesterScope promptScope( &promptRequester );
                resolved = session.resolveTurn( results, false, true );
            }
            for ( const TurnResolutionResult & resolution : results ) {
                result.resolvedBattles += static_cast<uint32_t>( resolution.battles.size() );
            }
            if ( !resolved ) {
                if ( session.lastResolutionEndedGame() ) {
                    result.gameEnded = true;
                }
                else {
                    std::cerr << "Host turn resolution failed." << std::endl;
                    success = false;
                    break;
                }
            }

            players = sortedNetworkBotPlayers();
            for ( const Player * player : players ) {
                if ( result.gameEnded ) {
                    break;
                }
                if ( player == nullptr || player->GetControl() == CONTROL_HUMAN ) {
                    continue;
                }
                const PlayerColor color = player->GetColor();
                Kingdom & kingdom = world.GetKingdom( color );
                if ( !kingdom.isPlay() ) {
                    continue;
                }

                conf.SetCurrentColor( color );
                kingdom.ActionNewDayResourceUpdate( nullptr );
                kingdom.ActionBeforeTurn();

                if ( !session.broadcastAITurnStart( color ) || !session.syncWorldStateIfChanged() ) {
                    success = false;
                    break;
                }

                fheroes2::GameMode aiMode = fheroes2::GameMode::END_TURN;
                {
                    const BattleTraceObserverScope observerScope( &session.battleObserver() );
                    aiMode = AI::Planner::Get().KingdomTurn( kingdom );
                }
                if ( !session.syncWorldStateIfChanged() || !session.broadcastAITurnEnd() ) {
                    success = false;
                    break;
                }
                if ( aiMode != fheroes2::GameMode::END_TURN ) {
                    result.gameEnded = true;
                    break;
                }

                const fheroes2::GameMode afterAIMode = gameResult.checkGameOver();
                if ( afterAIMode != fheroes2::GameMode::CANCEL ) {
                    result.gameEnded = true;
                    break;
                }
            }
            if ( !success ) {
                break;
            }

            if ( !waitForHashVerification( session, deadline ) ) {
                success = false;
                break;
            }
            result.days = world.CountDay();
            if ( result.gameEnded ) {
                break;
            }
        }

        if ( success && !session.allPeersHashVerified() && !session.joinedPeers().empty() ) {
            success = waitForHashVerification( session, deadline );
        }

        result.days = std::max( result.days, world.CountDay() );
        result.finalStateHash = Game::HashAuthoritativeWorldState();
        result.hashMatches = session.stateHashMatches();
        result.hashMismatches = session.stateHashMismatches();
        result.resyncsStarted = session.stateResyncsStarted();
        result.resyncFailures = session.stateResyncFailures();

        std::cout << "Network bot host: day " << result.days << ", orders " << result.ordersSubmitted << ", prompts " << result.promptResponses << ", battles "
                  << result.resolvedBattles << ", hash matches " << result.hashMatches << ", mismatches " << result.hashMismatches << ", resyncs "
                  << result.resyncsStarted << ", resync failures " << result.resyncFailures << ", state hash " << result.finalStateHash
                  << ( result.gameEnded ? " (game ended)" : "" ) << '\n';

        host.shutdown();

        if ( result.hashMismatches > 0 || result.resyncFailures > 0 ) {
            std::cerr << "Network bot host detected state hash divergence: " << session.lastStateMismatch() << std::endl;
            success = false;
        }
        return success && result.days > 0 && result.finalStateHash != 0;
    }

    bool runNetworkBotClient( const Game::NetworkBotOptions & options, Game::NetworkBotResult & result )
    {
        Settings & conf = Settings::Get();
        conf.SetGameType( Game::TYPE_NETWORK );
        conf.setBattleAutoResolve( true );

        auto transport = Network::createGameNetworkingSocketsTransport();
        if ( !transport ) {
            std::cerr << "GameNetworkingSockets support is not available in this build." << std::endl;
            return false;
        }

        std::string address = options.mapOrAddress;
        uint16_t port = options.port;
        if ( !address.empty() && address.front() == '[' ) {
            const size_t bracketPos = address.find( ']' );
            if ( bracketPos != std::string::npos && bracketPos + 1 < address.size() && address[bracketPos + 1] == ':' ) {
                address = address.substr( 1, bracketPos - 1 );
                const int parsedPort = std::atoi( address.c_str() + bracketPos + 2 );
                if ( parsedPort > 0 && parsedPort <= 65535 ) {
                    port = static_cast<uint16_t>( parsedPort );
                }
            }
        }
        else {
            const size_t colonPos = address.rfind( ':' );
            if ( colonPos != std::string::npos && address.find( ':' ) == colonPos ) {
                const int parsedPort = std::atoi( address.c_str() + colonPos + 1 );
                if ( parsedPort > 0 && parsedPort <= 65535 ) {
                    address.resize( colonPos );
                    port = static_cast<uint16_t>( parsedPort );
                }
            }
        }
        if ( address.empty() ) {
            address = "127.0.0.1";
        }

        const std::string playerName = options.playerName.empty() ? std::string( "ClientBot" ) : options.playerName;
        Network::Endpoint endpoint( address, port );

        Network::ClientLobby client( std::move( transport ), std::string(), playerName, std::vector<PlayerColor>(), false, false, false );
        if ( !client.connect( endpoint ) ) {
            std::cerr << "Unable to connect network bot client to " << address << ':' << port << '.' << std::endl;
            return false;
        }

        const Clock::time_point deadline = Clock::now() + std::chrono::seconds( options.timeoutSeconds );
        if ( !waitForClientLobby( client, deadline ) ) {
            client.shutdown();
            return false;
        }

        Network::ClientGameSession & session = client.gameSession();
        uint32_t processedTurns = 0;
        uint32_t observedTurnStarts = session.turnStarts();
        bool orderSubmittedForCurrentTurn = false;
        bool droppedOnDecision = false;
        bool droppedOnTurn = false;
        bool success = true;

        while ( !session.isHostShutdown() ) {
            pumpNetworkBotClient( result, session, options, droppedOnDecision );
            if ( session.isHostShutdown() ) {
                break;
            }
            if ( session.isConnectionFailed() || !session.isJoined() || !session.isGameStarted() ) {
                if ( !reconnectNetworkBotClient( result, session, options, deadline, droppedOnDecision ) ) {
                    if ( session.isHostShutdown() ) {
                        break;
                    }
                    if ( session.isConnectionFailed() ) {
                        std::cerr << "Network bot client lost connection: " << session.connectionFailureReason() << std::endl;
                    }
                    success = false;
                    break;
                }
                continue;
            }

            if ( session.hasResumedOrderRequest() ) {
                session.clearResumedOrderRequest();
                orderSubmittedForCurrentTurn = false;
            }
            if ( session.turnStarts() != observedTurnStarts ) {
                observedTurnStarts = session.turnStarts();
                orderSubmittedForCurrentTurn = false;
            }

            if ( !orderSubmittedForCurrentTurn && observedTurnStarts > 0 ) {
                while ( session.isResyncing() && !hasExpired( deadline ) ) {
                    pumpNetworkBotClient( result, session, options, droppedOnDecision );
                    if ( session.isConnectionFailed() || session.isHostShutdown() ) {
                        break;
                    }
                    std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
                }
                if ( session.isConnectionFailed() || session.isHostShutdown() ) {
                    if ( !session.isHostShutdown() ) {
                        if ( !reconnectNetworkBotClient( result, session, options, deadline, droppedOnDecision ) ) {
                            success = false;
                            break;
                        }
                        continue;
                    }
                    break;
                }

                const uint32_t nextTurn = processedTurns + 1;
                if ( options.dropOnTurn == nextTurn && !droppedOnTurn ) {
                    droppedOnTurn = true;
                    session.dropConnectionForReconnect();
                    session.process();
                    continue;
                }

                TurnOrders orders;
                orders.color = session.localColor();
                bool submitted = false;
                if ( options.liveMoves ) {
                    TurnOrders managementOrders;
                    Game::Bot::collectManagementOrders( session.localColor(), managementOrders );
                    bool managementPending = !managementOrders.empty();
                    std::set<int32_t> attemptedDestinations;

                    const auto submitOne = [&]( TurnOrders & liveOrders ) -> bool {
                        const Clock::time_point submitDeadline = Clock::now() + std::chrono::seconds( 5 );
                        while ( !hasExpired( submitDeadline ) ) {
                            if ( session.submitLiveMove( liveOrders ) ) {
                                return true;
                            }
                            pumpNetworkBotClient( result, session, options, droppedOnDecision );
                            if ( session.isConnectionFailed() || session.isHostShutdown() ) {
                                return false;
                            }
                            std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
                        }
                        return false;
                    };

                    bool liveFailed = false;
                    for ( uint32_t liveMoveCount = 0; liveMoveCount < 256; ++liveMoveCount ) {
                        TurnOrders moveOrders;
                        Game::Bot::collectHeroMoveOrders( session.localColor(), moveOrders, options.seed, nextTurn, &attemptedDestinations );
                        if ( moveOrders.empty() ) {
                            break;
                        }

                        attemptedDestinations.insert( moveOrders.orders.front().tileIndex );
                        TurnOrders liveOrders;
                        liveOrders.color = session.localColor();
                        if ( managementPending ) {
                            liveOrders.orders = managementOrders.orders;
                            managementPending = false;
                        }
                        liveOrders.orders.push_back( moveOrders.orders.front() );
                        result.ordersSubmitted += static_cast<uint32_t>( liveOrders.orders.size() );

                        const uint32_t acksBefore = session.liveMoveAcks();
                        const uint64_t hashBefore = Game::HashAuthoritativeWorldState();
                        if ( !submitOne( liveOrders ) ) {
                            liveFailed = true;
                            break;
                        }

                        const Clock::time_point delayDeadline = Clock::now() + std::chrono::milliseconds( options.liveMoveDelayMs );
                        bool ackObserved = false;
                        while ( !session.isHostShutdown() && !session.isConnectionFailed() && !hasExpired( deadline ) ) {
                            pumpNetworkBotClient( result, session, options, droppedOnDecision );
                            if ( session.liveMoveAcks() != acksBefore ) {
                                ackObserved = true;
                            }
                            if ( ackObserved && !hasExpired( delayDeadline ) ) {
                                std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
                                continue;
                            }
                            if ( ackObserved ) {
                                break;
                            }
                            std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
                        }
                        if ( session.isHostShutdown() || session.isConnectionFailed() || !ackObserved ) {
                            liveFailed = true;
                            break;
                        }
                        if ( Game::HashAuthoritativeWorldState() == hashBefore ) {
                            break;
                        }
                    }

                    if ( liveFailed ) {
                        if ( !session.isHostShutdown() ) {
                            if ( !reconnectNetworkBotClient( result, session, options, deadline, droppedOnDecision ) ) {
                                std::cerr << "Network bot client failed to submit live move for turn " << nextTurn << '.' << std::endl;
                                success = false;
                                break;
                            }
                            continue;
                        }
                        break;
                    }

                    if ( managementPending ) {
                        orders.orders = std::move( managementOrders.orders );
                    }
                    result.ordersSubmitted += static_cast<uint32_t>( orders.orders.size() );
                }
                else {
                    Game::Bot::collectOrders( session.localColor(), orders, options.seed, nextTurn );
                    result.ordersSubmitted += static_cast<uint32_t>( orders.orders.size() );
                }

                const Clock::time_point submitDeadline = Clock::now() + std::chrono::seconds( 5 );
                while ( !submitted && !hasExpired( submitDeadline ) ) {
                    submitted = session.submitOrders( orders );
                    if ( !submitted ) {
                        pumpNetworkBotClient( result, session, options, droppedOnDecision );
                        if ( session.isConnectionFailed() || session.isHostShutdown() ) {
                            break;
                        }
                        std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
                    }
                }
                if ( !submitted ) {
                    if ( !session.isHostShutdown() ) {
                        if ( !reconnectNetworkBotClient( result, session, options, deadline, droppedOnDecision ) ) {
                            std::cerr << "Network bot client failed to submit orders for turn " << nextTurn << '.' << std::endl;
                            success = false;
                            break;
                        }
                        continue;
                    }
                    break;
                }

                ++processedTurns;
                orderSubmittedForCurrentTurn = true;
            }

            if ( hasExpired( deadline ) ) {
                std::cerr << "Network bot client timed out waiting for the game to finish." << std::endl;
                success = false;
                break;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
        }

        result.days = World::Get().CountDay();
        result.finalStateHash = Game::HashAuthoritativeWorldState();
        result.hashMatches = session.stateHashMatchCount();
        result.hashMismatches = session.stateHashMismatchCount();
        result.resyncsCompleted = session.stateResyncCompletedCount();

        std::cout << "Network bot client '" << playerName << "': day " << result.days << ", orders " << result.ordersSubmitted << ", prompts "
                  << result.promptResponses << ", hash matches " << result.hashMatches << ", mismatches " << result.hashMismatches << ", resyncs "
                  << result.resyncsCompleted << ", reconnects " << result.reconnects << ", state hash " << result.finalStateHash << '\n';

        client.shutdown();

        if ( result.hashMismatches > 0 ) {
            success = false;
        }
        return success && processedTurns > 0 && result.finalStateHash != 0;
    }
}

namespace Game
{
    bool RunNetworkBotPlaytest( const NetworkBotOptions & options, NetworkBotResult & result )
    {
        result = NetworkBotResult{};

        if ( options.mapOrAddress.empty() || options.maxDays == 0 || options.timeoutSeconds == 0 ) {
            std::cerr << "Invalid network bot options." << std::endl;
            return false;
        }

        Settings & conf = Settings::Get();
        const bool previousHeadless = Game::isHeadlessMode();
        const bool previousAutoResolve = conf.BattleAutoResolve();
        struct NetworkBotModeRestorer
        {
            bool headless;
            bool autoResolve;

            ~NetworkBotModeRestorer()
            {
                Game::setHeadlessMode( headless );
                Settings::Get().setBattleAutoResolve( autoResolve );
            }
        };
        const NetworkBotModeRestorer modeRestorer{ previousHeadless, previousAutoResolve };

        Game::setHeadlessMode( true );
        conf.setBattleAutoResolve( true );

        if ( options.mode == NetworkBotOptions::Mode::Host ) {
            return runNetworkBotHost( options, result );
        }
        return runNetworkBotClient( options, result );
    }
}
