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
        bool spectator{ false };
        bool local{ false };
    };

    // Host-side pre-game lobby: owns the transport and host-authoritative game
    // session while players join, assigning colors to player slots and gating
    // game start on all human players being present and the world state being
    // broadcast.
    class HostLobby final
    {
    public:
        HostLobby( std::unique_ptr<Transport> transport, std::string mapId, std::string playerName, std::vector<PlayerColor> humanColors );
        ~HostLobby();

        HostLobby( const HostLobby & ) = delete;
        HostLobby & operator=( const HostLobby & ) = delete;

        bool start( const Endpoint & endpoint );
        void shutdown();
        void process();

        const std::string & mapId() const;
        const std::string & playerName() const;
        std::vector<LobbyPlayer> players() const;
        bool allPlayersJoined() const;
        bool isStarted() const;

        // Broadcasts the initial world state and marks the lobby as started.
        // Returns false if players are still missing or the lobby already started.
        bool startGame();

        HostGameSession & gameSession();

    private:
        std::string _mapId;
        std::string _playerName;
        std::vector<PlayerColor> _humanColors;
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
        void shutdown();
        void process();

        const std::string & mapId() const;
        const std::string & playerName() const;
        bool isJoined() const;
        bool isRejected() const;
        const std::string & rejectionReason() const;
        bool isSpectator() const;
        bool isWorldSynced() const;
        uint32_t playerSlot() const;
        PlayerColor localColor() const;
        bool isReadyToStart() const;

        ClientGameSession & gameSession();

    private:
        std::string _mapId;
        std::string _playerName;
        std::unique_ptr<Transport> _transport;
        ClientGameSession _session;
    };
}
