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

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "color.h"
#include "game_turn_orders.h"

class Heroes;
struct PlayerOrder;
struct TurnOrders;

namespace Maps
{
    struct FileInfo;
}

namespace Network
{
    class ClientGameSession;
    class HostGameSession;
}

namespace Game
{
    enum class NetworkCheat : uint8_t
    {
        ExploreAllFog
    };

    // Resolves a host CLI map query (path, file name, base name or map name)
    // without filtering by the requested human player count. The caller
    // validates the map's human slot constraints afterwards.
    bool resolveNetworkMapForCli( const std::string & query, Maps::FileInfo & foundInfo );

    bool parseNetworkCheat( const std::string & name, NetworkCheat & cheat );
    bool applyNetworkCheat( NetworkCheat cheat, const std::vector<PlayerColor> & humanColors );
    // Opens the host-only multiplayer cheat menu. Returns true when a cheat was applied
    // and synchronized to clients.
    bool showNetworkCheatMenu();

    // Requests immediate host-authoritative movement; queues behind any move
    // already pending on the host. The order list may include preceding
    // non-move orders that have already been applied to the local preview.
    bool requestNetworkLiveMove( const TurnOrders & orders );
    bool requestNetworkLiveMove( const PlayerOrder & order );
    // Requests immediate host-authoritative application of a single management
    // order (castle construction, recruitment, hero/town army state and similar)
    // during order collection so other players see the updated world at once.
    bool requestNetworkLiveOrder( PlayerColor color, const PlayerOrder & order );

    // Keeps network sessions pumping while a modal game dialog owns the event
    // loop. The main adventure loops pause this callback because they already
    // process network events themselves.
    void setNetworkUiEventPumpingPaused( bool paused );
    void processNetworkEventsDuringModalUi( bool allowHeadless = false );
    void processClientNetworkModalUiActions();

    // Optional headless/test provider for forwarded resolution prompts. When
    // set, the client modal pump resolves prompts without opening UI dialogs.
    using NetworkDecisionProvider = std::function<std::vector<DecisionOrder>( const ResolutionPrompt & prompt )>;
    void setNetworkDecisionProvider( NetworkDecisionProvider provider );
    bool tryResolveNetworkDecisionPrompt( const ResolutionPrompt & prompt, std::vector<DecisionOrder> & decisions );

    // Called by AI action/movement code on the host to stream authoritative
    // intermediate world updates to network clients and spectators.
    void notifyNetworkHostAIUpdate();
    // Called after a single AI hero tile step. Broadcasts a move-start event
    // (for visible steps) followed by the matching authoritative snapshot so
    // clients can animate the movement instead of teleporting between snapshots.
    void notifyNetworkHostAIMovement( const Heroes & hero, const PlayerOrder & order );

    struct NetworkLaunchOptions
    {
        enum class Mode : uint8_t
        {
            None,
            Host,
            Join
        };

        Mode mode{ Mode::None };
        std::string mapQuery;
        bool loadSaveRequested{ false };
        std::string address;
        uint16_t port{ 24567 };
        std::string relayServer;
        std::string room;
        std::string stunServers;
        std::string turnServer;
        std::string turnUser;
        std::string turnPassword;
        std::string playerName;
        uint8_t humanPlayerCount{ 2 };
        bool spectator{ false };
        bool autoStart{ false };
        std::vector<NetworkCheat> cheats;
    };

    // Parses optional command-line shortcuts that enter host/join flow directly
    // without navigating menus or map/address dialogs.
    bool parseNetworkCommandLineOptions( int argc, char ** argv, NetworkLaunchOptions & options );
    void setNetworkLaunchOptions( NetworkLaunchOptions options );
    bool hasNetworkLaunchOptions();

    bool isNetworkHost();
    bool isNetworkClient();
    // Returns false when the current client is connected to a network game
    // and therefore must not save the host-authoritative state locally.
    bool canSaveNetworkGame();
    Network::HostGameSession * activeNetworkHostSession();
    Network::ClientGameSession * activeNetworkClientSession();

    // Test-only session override for headless loopback tests that do not run
    // through the interactive network menu/lobby holder.
    void setActiveNetworkSessionsForTests( Network::HostGameSession * host, Network::ClientGameSession * client );
    // Schedules a recovered host lobby using the given network recovery save
    // and the endpoint settings of the lost client session. The next
    // GameMode::NETWORK_MENU transition opens the host lobby directly.
    bool configureNetworkRecoveryHost( const std::string & savePath );
    bool hasStoredNetworkReconnectSession();
    bool configureNetworkRejoinFromSession();
    void clearStoredNetworkReconnectSession();
    void clearNetworkSession();
}
