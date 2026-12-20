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
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "color.h"
#include "game_session.h"
#include "transport.h"

namespace Network
{
    struct LobbyPlayer
    {
        std::string name;
        uint32_t slot{ 0 };
        PlayerColor color{ PlayerColor::NONE };
        ConnectionPath connectionPath{ ConnectionPath::Unknown };
        bool spectator{ false };
        bool local{ false };
    };

    // One configurable map player slot in the host lobby.
    struct LobbySlot
    {
        PlayerColor color{ PlayerColor::NONE };
        bool human{ false };
        bool humanAllowed{ false };
        bool aiAllowed{ false };
        bool local{ false };
        bool occupied{ false };
        bool ready{ false };
        int32_t playerSlot{ -1 };
        std::string playerName;
        uint32_t team{ 1 };
        ConnectionPath connectionPath{ ConnectionPath::Unknown };
    };

    // Host-side pre-game lobby: owns the transport and host-authoritative game
    // session while players join, assigning colors to player slots and gating
    // game start on all human players being present and the world state being
    // broadcast.
    class HostLobby final
    {
    public:
        HostLobby( std::unique_ptr<Transport> transport, std::string mapId, std::string playerName, std::vector<PlayerColor> humanColors,
                   bool preserveSavedConfiguration = false );
        ~HostLobby();

        HostLobby( const HostLobby & ) = delete;
        HostLobby & operator=( const HostLobby & ) = delete;

        bool start( const Endpoint & endpoint );
        void shutdown();
        void process();

        const std::string & mapId() const;
        const std::string & playerName() const;
        // Joined host/client/spectator roster (as before).
        std::vector<LobbyPlayer> players() const;
        // All map player slots, including AI and not-yet-joined human slots.
        // Empty until a map is selected.
        std::vector<LobbySlot> slots() const;
        // Number of human seats required by currently connected players
        // (host plus connected non-spectator clients).
        int requiredHumanSlots() const;
        bool allPlayersJoined() const;
        bool allClientsReady() const;
        bool isStarted() const;
        TransportServiceStatus serviceStatus() const;
        PortMappingResult portMappingResult() const;

        // Applies a newly loaded map/save while preserving the transport and
        // connected clients. Existing clients keep their slot numbers and are
        // assigned human colors in slot order.
        bool applyMapConfiguration( std::string mapId, std::vector<PlayerColor> humanColors, bool preserveSavedConfiguration );
        bool setHumanSlot( PlayerColor color, bool human );
        // Assigns the connected player with the given fixed session slot to a
        // map color slot. If the target slot is occupied, the two players swap.
        bool assignPlayerToColor( uint32_t playerSlot, PlayerColor targetColor );
        // Cycles the connected player assigned to a human slot (swapping with
        // the player currently occupying the target color).
        bool cycleSlotPlayer( PlayerColor color );
        // Assigns a team number (1..player count). Players on the same team are allies.
        bool setTeam( PlayerColor color, uint32_t team );
        uint32_t teamOf( PlayerColor color ) const;

        // Broadcasts the initial world state and marks the lobby as started.
        // Returns false if players are still missing or the lobby already started.
        bool startGame();

        HostGameSession & gameSession();

    private:
        void applyAlliances();
        void refreshLobbyState();

        std::string _mapId;
        std::string _playerName;
        std::vector<PlayerColor> _humanColors;
        std::map<PlayerColor, uint32_t> _teams;
        std::string _lastLobbyStateSignature;
        bool _started{ false };
        std::unique_ptr<Transport> _transport;
        HostGameSession _session;
    };

    // Client-side pre-game lobby: owns the transport and client game session
    // for joining a host, tracking rejection/assignment state and world-state
    // synchronization before entering the game.
    class ClientLobby final
    {
    public:
        ClientLobby( std::unique_ptr<Transport> transport, std::string mapId, std::string playerName, std::vector<PlayerColor> humanColors,
                     bool spectator = false, bool enableSpectatorPlayback = false, bool showSpectatorInterface = false );
        ~ClientLobby();

        ClientLobby( const ClientLobby & ) = delete;
        ClientLobby & operator=( const ClientLobby & ) = delete;

        bool connect( const Endpoint & endpoint );
        bool reconnect();
        void shutdown();
        void process();

        const std::string & mapId() const;
        const std::string & playerName() const;
        bool isJoined() const;
        bool isRejected() const;
        bool isHostShutdown() const;
        bool isConnectionFailed() const;
        const std::string & rejectionReason() const;
        const std::string & connectionFailureReason() const;
        ConnectionDiagnostics connectionDiagnostics() const;
        TransportServiceStatus serviceStatus() const;
        bool isSpectator() const;
        bool isWorldSynced() const;
        bool hasLobbyState() const;
        const LobbyStateMessage & lobbyState() const;
        uint32_t playerSlot() const;
        PlayerColor localColor() const;
        bool isReadyToStart() const;
        bool isGameStarted() const;
        bool isLocalReady() const;
        bool canSignalReady() const;
        bool setLocalReady( bool ready );

        ClientGameSession & gameSession();

    private:
        std::string _playerName;
        std::unique_ptr<Transport> _transport;
        ClientGameSession _session;
    };
}
