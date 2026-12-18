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

#include "lobby.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace Network
{
    HostLobby::HostLobby( std::unique_ptr<Transport> transport, std::string mapId, std::string playerName, std::vector<PlayerColor> humanColors )
        : _mapId( std::move( mapId ) )
        , _playerName( std::move( playerName ) )
        , _humanColors( std::move( humanColors ) )
        , _transport( std::move( transport ) )
        , _session( *_transport, _mapId, _humanColors )
    {
        _humanColors.erase( std::remove( _humanColors.begin(), _humanColors.end(), PlayerColor::NONE ), _humanColors.end() );
    }

    HostLobby::~HostLobby() = default;

    bool HostLobby::start( const Endpoint & endpoint )
    {
        return _transport != nullptr && _session.start( endpoint );
    }

    void HostLobby::shutdown()
    {
        _session.shutdown();
    }

    void HostLobby::process()
    {
        _session.process();
    }

    const std::string & HostLobby::mapId() const
    {
        return _mapId;
    }

    const std::string & HostLobby::playerName() const
    {
        return _playerName;
    }

    std::vector<LobbyPlayer> HostLobby::players() const
    {
        std::vector<LobbyPlayer> result;

        LobbyPlayer hostPlayer;
        hostPlayer.name = _playerName;
        hostPlayer.slot = 0;
        hostPlayer.color = _humanColors.empty() ? PlayerColor::NONE : _humanColors.front();
        hostPlayer.local = true;
        result.push_back( std::move( hostPlayer ) );

        for ( const JoinedPlayerInfo & info : _session.joinedPlayerInfo() ) {
            LobbyPlayer player;
            player.name = info.name;
            player.slot = info.slot;
            player.color = info.color;
            player.spectator = info.spectator;
            result.push_back( std::move( player ) );
        }

        return result;
    }

    bool HostLobby::allPlayersJoined() const
    {
        return _session.allPlayersJoined();
    }

    bool HostLobby::isStarted() const
    {
        return _started;
    }

    bool HostLobby::startGame()
    {
        if ( _started || !_session.allPlayersJoined() ) {
            return false;
        }
        if ( !_session.syncWorldState() ) {
            return false;
        }
        _started = true;
        return true;
    }

    HostGameSession & HostLobby::gameSession()
    {
        return _session;
    }

    ClientLobby::ClientLobby( std::unique_ptr<Transport> transport, std::string mapId, std::string playerName, std::vector<PlayerColor> humanColors,
                              const bool spectator, const bool enableSpectatorPlayback, const bool showSpectatorInterface )
        : _playerName( std::move( playerName ) )
        , _transport( std::move( transport ) )
        , _session( *_transport, std::move( mapId ), _playerName, std::move( humanColors ), enableSpectatorPlayback, showSpectatorInterface, spectator )
    {}

    ClientLobby::~ClientLobby() = default;

    bool ClientLobby::connect( const Endpoint & endpoint )
    {
        return _transport != nullptr && _session.connect( endpoint );
    }

    void ClientLobby::shutdown()
    {
        _session.shutdown();
    }

    void ClientLobby::process()
    {
        _session.process();
    }

    const std::string & ClientLobby::mapId() const
    {
        return _session.mapId();
    }

    const std::string & ClientLobby::playerName() const
    {
        return _playerName;
    }

    bool ClientLobby::isJoined() const
    {
        return _session.isJoined();
    }

    bool ClientLobby::isRejected() const
    {
        return _session.isRejected();
    }

    const std::string & ClientLobby::rejectionReason() const
    {
        return _session.rejectionReason();
    }

    bool ClientLobby::isSpectator() const
    {
        return _session.isSpectator();
    }

    bool ClientLobby::isWorldSynced() const
    {
        return _session.isWorldSynced();
    }

    uint32_t ClientLobby::playerSlot() const
    {
        return _session.playerSlot();
    }

    PlayerColor ClientLobby::localColor() const
    {
        return _session.localColor();
    }

    bool ClientLobby::isReadyToStart() const
    {
        if ( !_session.isJoined() || !_session.isWorldSynced() ) {
            return false;
        }
        return _session.isSpectator() || _session.localColor() != PlayerColor::NONE;
    }

    ClientGameSession & ClientLobby::gameSession()
    {
        return _session;
    }
}
