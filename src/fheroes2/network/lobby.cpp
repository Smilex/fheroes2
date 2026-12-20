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
#include <cstdint>
#include <utility>
#include <vector>

#include "maps_fileinfo.h"
#include "players.h"
#include "protocol.h"
#include "settings.h"

namespace Network
{
    namespace
    {
        std::vector<PlayerColor> normalizedColors( std::vector<PlayerColor> colors )
        {
            colors.erase( std::remove( colors.begin(), colors.end(), PlayerColor::NONE ), colors.end() );
            std::sort( colors.begin(), colors.end() );
            return colors;
        }
    }

    HostLobby::HostLobby( std::unique_ptr<Transport> transport, std::string mapId, std::string playerName, std::vector<PlayerColor> humanColors,
                          const bool preserveSavedConfiguration )
        : _mapId( std::move( mapId ) )
        , _playerName( std::move( playerName ) )
        , _humanColors( normalizedColors( std::move( humanColors ) ) )
        , _transport( std::move( transport ) )
        , _session( *_transport, _mapId, _humanColors, _playerName )
    {
        if ( _mapId.empty() || _humanColors.empty() ) {
            // A host may open the lobby before selecting a map so clients can
            // connect first.
            return;
        }

        Players & players = Settings::Get().GetPlayers();
        if ( preserveSavedConfiguration ) {
            // A host restored from a save should accept clients that are still
            // reconnecting with tokens from the previous host session.
            _session.setAcceptUnknownReconnectTokens( true );
            // Rebuild team assignments from the saved player friendships so
            // alliances survive saving and loading into the lobby.
            std::map<PlayerColorsSet, uint32_t> friendMaskToTeam;
            uint32_t nextTeam = 1;
            for ( const Player * player : players ) {
                if ( player == nullptr ) {
                    continue;
                }
                PlayerColorsSet mask = player->GetFriends();
                if ( mask == 0 ) {
                    mask = static_cast<PlayerColorsSet>( player->GetColor() );
                }
                const auto [iter, inserted] = friendMaskToTeam.emplace( mask, nextTeam );
                if ( inserted ) {
                    ++nextTeam;
                }
                _teams[player->GetColor()] = iter->second;
            }
        }
        else {
            uint32_t nextTeam = 1;
            for ( const Player * player : players ) {
                if ( player != nullptr ) {
                    _teams[player->GetColor()] = nextTeam++;
                }
            }
        }
        applyAlliances();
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
        refreshLobbyState();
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
        hostPlayer.color = _session.localColor();
        hostPlayer.local = true;
        result.push_back( std::move( hostPlayer ) );

        for ( const JoinedPlayerInfo & info : _session.joinedPlayerInfo() ) {
            LobbyPlayer player;
            player.name = info.name;
            player.slot = info.slot;
            player.color = info.color;
            if ( _transport ) {
                player.connectionPath = _transport->connectionDiagnostics( info.peer ).path;
            }
            player.spectator = info.spectator;
            result.push_back( std::move( player ) );
        }

        return result;
    }

    std::vector<LobbySlot> HostLobby::slots() const
    {
        std::vector<LobbySlot> result;
        if ( _mapId.empty() ) {
            return result;
        }

        const Settings & conf = Settings::Get();
        const Maps::FileInfo & mapInfo = conf.getCurrentMapInfo();
        const std::vector<JoinedPlayerInfo> joined = _session.joinedPlayerInfo();

        for ( const Player * player : conf.GetPlayers() ) {
            if ( player == nullptr ) {
                continue;
            }

            LobbySlot slot;
            slot.color = player->GetColor();
            slot.human = player->isControlHuman();
            slot.humanAllowed = ( mapInfo.colorsAvailableForHumans & slot.color ) != 0;
            slot.aiAllowed = ( mapInfo.AllowCompHumanColors() & slot.color ) != 0;
            slot.team = teamOf( slot.color );
            slot.local = ( slot.color == _session.localColor() );
            if ( slot.local ) {
                slot.occupied = true;
                slot.ready = true;
                slot.playerSlot = 0;
                slot.playerName = _playerName;
            }
            else {
                for ( const JoinedPlayerInfo & info : joined ) {
                    if ( !info.spectator && info.color == slot.color ) {
                        slot.occupied = true;
                        slot.ready = info.ready;
                        slot.playerSlot = static_cast<int32_t>( info.slot );
                        slot.playerName = info.name;
                        if ( _transport ) {
                            slot.connectionPath = _transport->connectionDiagnostics( info.peer ).path;
                        }
                        break;
                    }
                }
            }

            result.push_back( std::move( slot ) );
        }

        return result;
    }

    void HostLobby::refreshLobbyState()
    {
        LobbyStateMessage state;
        state.hostName = _playerName;
        state.mapId = _mapId;

        for ( const LobbySlot & slot : slots() ) {
            LobbySlotInfo info;
            info.color = static_cast<uint8_t>( slot.color );
            info.human = slot.human;
            info.humanAllowed = slot.humanAllowed;
            info.aiAllowed = slot.aiAllowed;
            info.occupied = slot.occupied;
            info.ready = slot.ready;
            info.playerSlot = slot.playerSlot;
            info.team = slot.team;
            info.playerName = slot.playerName;
            state.slots.push_back( std::move( info ) );
        }

        const std::vector<uint8_t> payload = serializeLobbyState( state );
        if ( payload.empty() ) {
            return;
        }

        std::string signature( payload.begin(), payload.end() );
        for ( const JoinedPlayerInfo & info : _session.joinedPlayerInfo() ) {
            signature += std::to_string( info.slot );
            signature += info.spectator ? 'S' : 'P';
            signature += info.name;
            signature += ';';
        }

        if ( signature == _lastLobbyStateSignature ) {
            return;
        }
        if ( _session.broadcastLobbyState( state ) ) {
            _lastLobbyStateSignature = std::move( signature );
        }
    }

    bool HostLobby::allPlayersJoined() const
    {
        return !_mapId.empty() && !_humanColors.empty() && _session.allPlayersJoined();
    }

    bool HostLobby::allClientsReady() const
    {
        return _session.allClientsReady();
    }

    bool HostLobby::isStarted() const
    {
        return _started;
    }

    TransportServiceStatus HostLobby::serviceStatus() const
    {
        if ( _transport ) {
            return _transport->serviceStatus();
        }
        return {};
    }

    PortMappingResult HostLobby::portMappingResult() const
    {
        if ( _transport ) {
            return _transport->portMappingResult();
        }
        return {};
    }

    int HostLobby::requiredHumanSlots() const
    {
        int required = 1;
        for ( const JoinedPlayerInfo & info : _session.joinedPlayerInfo() ) {
            if ( !info.spectator ) {
                ++required;
            }
        }
        return required;
    }

    bool HostLobby::applyMapConfiguration( std::string mapId, std::vector<PlayerColor> humanColors, const bool preserveSavedConfiguration )
    {
        if ( _started || mapId.empty() ) {
            return false;
        }

        humanColors = normalizedColors( std::move( humanColors ) );
        if ( humanColors.size() < static_cast<size_t>( requiredHumanSlots() ) ) {
            return false;
        }

        if ( !_session.configureHumanColors( humanColors ) ) {
            return false;
        }
        _session.resetReadyStates();

        _mapId = std::move( mapId );
        _humanColors = std::move( humanColors );
        _teams.clear();

        Players & players = Settings::Get().GetPlayers();
        if ( preserveSavedConfiguration ) {
            std::map<PlayerColorsSet, uint32_t> friendMaskToTeam;
            uint32_t nextTeam = 1;
            for ( const Player * player : players ) {
                if ( player == nullptr ) {
                    continue;
                }
                PlayerColorsSet mask = player->GetFriends();
                if ( mask == 0 ) {
                    mask = static_cast<PlayerColorsSet>( player->GetColor() );
                }
                const auto [iter, inserted] = friendMaskToTeam.emplace( mask, nextTeam );
                if ( inserted ) {
                    ++nextTeam;
                }
                _teams[player->GetColor()] = iter->second;
            }
        }
        else {
            uint32_t nextTeam = 1;
            for ( const Player * player : players ) {
                if ( player != nullptr ) {
                    _teams[player->GetColor()] = nextTeam++;
                }
            }
        }

        applyAlliances();
        _lastLobbyStateSignature.clear();
        refreshLobbyState();
        return true;
    }

    bool HostLobby::setHumanSlot( const PlayerColor color, const bool human )
    {
        if ( _started || _mapId.empty() || color == PlayerColor::NONE ) {
            return false;
        }

        Player * player = Players::Get( color );
        if ( player == nullptr ) {
            return false;
        }
        if ( player->isControlHuman() == human ) {
            return true;
        }

        const Maps::FileInfo & mapInfo = Settings::Get().getCurrentMapInfo();
        if ( human ) {
            if ( ( mapInfo.colorsAvailableForHumans & color ) == 0 ) {
                return false;
            }
        }
        else {
            if ( color == _session.localColor() || ( mapInfo.HumanOnlyColors() & color ) != 0 ) {
                return false;
            }
            if ( ( mapInfo.AllowCompHumanColors() & color ) == 0 ) {
                return false;
            }

            // An occupied remote player slot cannot be turned into an AI slot.
            for ( const JoinedPlayerInfo & info : _session.joinedPlayerInfo() ) {
                if ( !info.spectator && info.color == color ) {
                    return false;
                }
            }
        }

        const int previousControl = player->GetControl();
        Players::SetPlayerControl( color, human ? CONTROL_HUMAN : CONTROL_AI );
        const std::vector<PlayerColor> newHumanColors
            = normalizedColors( PlayerColorsVector( Settings::Get().GetPlayers().GetColors( CONTROL_HUMAN, true ) ) );

        std::map<uint32_t, PlayerColor> slotColors;
        slotColors[0] = _session.localColor();
        for ( const JoinedPlayerInfo & info : _session.joinedPlayerInfo() ) {
            if ( !info.spectator ) {
                slotColors[info.slot] = info.color;
            }
        }

        if ( newHumanColors.size() < static_cast<size_t>( requiredHumanSlots() )
             || !_session.configurePlayerAssignments( newHumanColors, _session.localColor(), slotColors ) ) {
            Players::SetPlayerControl( color, previousControl );
            return false;
        }

        _humanColors = newHumanColors;
        _session.resetReadyStates();
        applyAlliances();
        _lastLobbyStateSignature.clear();
        refreshLobbyState();
        return true;
    }

    bool HostLobby::assignPlayerToColor( const uint32_t playerSlot, const PlayerColor targetColor )
    {
        if ( _started || _mapId.empty() || targetColor == PlayerColor::NONE ) {
            return false;
        }

        Settings & conf = Settings::Get();
        const Maps::FileInfo & mapInfo = conf.getCurrentMapInfo();
        Player * targetPlayer = Players::Get( targetColor );
        if ( targetPlayer == nullptr ) {
            return false;
        }

        std::map<uint32_t, PlayerColor> slotColors;
        slotColors[0] = _session.localColor();

        std::vector<uint32_t> connectedSlots{ 0 };
        for ( const JoinedPlayerInfo & info : _session.joinedPlayerInfo() ) {
            if ( !info.spectator ) {
                slotColors[info.slot] = info.color;
                connectedSlots.push_back( info.slot );
            }
        }

        const auto playerIter = slotColors.find( playerSlot );
        if ( playerIter == slotColors.end() ) {
            return false;
        }

        const PlayerColor oldColor = playerIter->second;
        if ( oldColor == targetColor ) {
            return true;
        }

        const bool targetWasHuman = targetPlayer->isControlHuman();
        if ( !targetWasHuman && ( mapInfo.colorsAvailableForHumans & targetColor ) == 0 ) {
            return false;
        }

        uint32_t targetOccupantSlot = UINT32_MAX;
        for ( const auto & [slot, assignedColor] : slotColors ) {
            if ( assignedColor == targetColor ) {
                targetOccupantSlot = slot;
                break;
            }
        }

        Player * oldPlayer = Players::Get( oldColor );
        const int previousTargetControl = targetPlayer->GetControl();
        const int previousOldControl = ( oldPlayer != nullptr ) ? oldPlayer->GetControl() : CONTROL_NONE;

        if ( targetOccupantSlot != UINT32_MAX ) {
            // Swap the two connected players between their color slots.
            slotColors[targetOccupantSlot] = oldColor;
            slotColors[playerSlot] = targetColor;
        }
        else {
            slotColors[playerSlot] = targetColor;

            if ( !targetWasHuman ) {
                Players::SetPlayerControl( targetColor, CONTROL_HUMAN );
            }

            // The old color is now unoccupied. Return it to AI control when the
            // map allows it so the number of human seats does not grow when a
            // player is moved into a previously AI-controlled slot.
            if ( oldPlayer != nullptr && oldColor != targetColor && ( mapInfo.HumanOnlyColors() & oldColor ) == 0
                 && ( mapInfo.AllowCompHumanColors() & oldColor ) != 0 ) {
                Players::SetPlayerControl( oldColor, CONTROL_AI );
            }
        }

        const std::vector<PlayerColor> newHumanColors
            = normalizedColors( PlayerColorsVector( conf.GetPlayers().GetColors( CONTROL_HUMAN, true ) ) );
        const PlayerColor hostColor = slotColors.at( 0 );

        if ( newHumanColors.size() < static_cast<size_t>( requiredHumanSlots() )
             || !_session.configurePlayerAssignments( newHumanColors, hostColor, slotColors ) ) {
            Players::SetPlayerControl( targetColor, previousTargetControl );
            if ( oldPlayer != nullptr ) {
                Players::SetPlayerControl( oldColor, previousOldControl );
            }
            return false;
        }

        _humanColors = newHumanColors;
        _session.resetReadyStates();
        applyAlliances();
        _lastLobbyStateSignature.clear();
        refreshLobbyState();
        return true;
    }

    bool HostLobby::cycleSlotPlayer( const PlayerColor color )
    {
        if ( _started || _mapId.empty() ) {
            return false;
        }

        const Player * player = Players::Get( color );
        if ( player == nullptr || !player->isControlHuman() ) {
            return false;
        }

        std::vector<uint32_t> connectedSlots{ 0 };
        for ( const JoinedPlayerInfo & info : _session.joinedPlayerInfo() ) {
            if ( !info.spectator ) {
                connectedSlots.push_back( info.slot );
            }
        }
        std::sort( connectedSlots.begin(), connectedSlots.end() );
        if ( connectedSlots.size() <= 1 ) {
            return false;
        }

        uint32_t occupantSlot = UINT32_MAX;
        if ( _session.localColor() == color ) {
            occupantSlot = 0;
        }
        else {
            for ( const JoinedPlayerInfo & info : _session.joinedPlayerInfo() ) {
                if ( !info.spectator && info.color == color ) {
                    occupantSlot = info.slot;
                    break;
                }
            }
        }

        uint32_t nextSlot = connectedSlots.front();
        if ( occupantSlot != UINT32_MAX ) {
            const auto iter = std::find( connectedSlots.begin(), connectedSlots.end(), occupantSlot );
            if ( iter != connectedSlots.end() ) {
                const size_t index = static_cast<size_t>( std::distance( connectedSlots.begin(), iter ) );
                nextSlot = connectedSlots[( index + 1 ) % connectedSlots.size()];
            }
        }

        if ( nextSlot == occupantSlot ) {
            return false;
        }

        return assignPlayerToColor( nextSlot, color );
    }

    bool HostLobby::setTeam( const PlayerColor color, const uint32_t team )
    {
        if ( _started || _mapId.empty() ) {
            return false;
        }

        const Players & players = Settings::Get().GetPlayers();
        if ( Players::Get( color ) == nullptr ) {
            return false;
        }

        const uint32_t playerCount = static_cast<uint32_t>( players.size() );
        if ( playerCount == 0 || team < 1 || team > playerCount ) {
            return false;
        }

        const auto oldIter = _teams.find( color );
        const uint32_t oldTeam = ( oldIter != _teams.end() ) ? oldIter->second : 0;
        _teams[color] = team;

        if ( playerCount > 1 ) {
            bool allSameTeam = true;
            for ( const Player * player : players ) {
                if ( player != nullptr && teamOf( player->GetColor() ) != team ) {
                    allSameTeam = false;
                    break;
                }
            }
            if ( allSameTeam ) {
                _teams[color] = oldTeam;
                return false;
            }
        }

        applyAlliances();
        refreshLobbyState();
        return true;
    }

    uint32_t HostLobby::teamOf( const PlayerColor color ) const
    {
        const auto iter = _teams.find( color );
        if ( iter != _teams.end() ) {
            return iter->second;
        }
        return 1;
    }

    void HostLobby::applyAlliances()
    {
        Players & players = Settings::Get().GetPlayers();
        for ( Player * player : players ) {
            if ( player == nullptr ) {
                continue;
            }
            const uint32_t team = teamOf( player->GetColor() );
            PlayerColorsSet friends = static_cast<PlayerColorsSet>( player->GetColor() );
            for ( const Player * other : players ) {
                if ( other != nullptr && teamOf( other->GetColor() ) == team ) {
                    friends |= other->GetColor();
                }
            }
            player->SetFriends( friends );
        }
    }

    bool HostLobby::startGame()
    {
        if ( _started || _mapId.empty() || !_session.allPlayersJoined() || !_session.allClientsReady() ) {
            return false;
        }
        applyAlliances();
        refreshLobbyState();
        if ( !_session.syncWorldState() || !_session.broadcastLobbyStart() ) {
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

    bool ClientLobby::reconnect()
    {
        return _transport != nullptr && _session.reconnect();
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

    bool ClientLobby::isHostShutdown() const
    {
        return _session.isHostShutdown();
    }

    bool ClientLobby::isConnectionFailed() const
    {
        return _session.isConnectionFailed();
    }

    const std::string & ClientLobby::rejectionReason() const
    {
        return _session.rejectionReason();
    }

    const std::string & ClientLobby::connectionFailureReason() const
    {
        return _session.connectionFailureReason();
    }

    ConnectionDiagnostics ClientLobby::connectionDiagnostics() const
    {
        return _session.connectionDiagnostics();
    }

    TransportServiceStatus ClientLobby::serviceStatus() const
    {
        return _session.serviceStatus();
    }

    bool ClientLobby::isSpectator() const
    {
        return _session.isSpectator();
    }

    bool ClientLobby::isWorldSynced() const
    {
        return _session.isWorldSynced();
    }

    bool ClientLobby::hasLobbyState() const
    {
        return _session.hasLobbyState();
    }

    const LobbyStateMessage & ClientLobby::lobbyState() const
    {
        return _session.lobbyState();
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

    bool ClientLobby::isGameStarted() const
    {
        return _session.isGameStarted();
    }

    bool ClientLobby::isLocalReady() const
    {
        return _session.isLocalReady();
    }

    bool ClientLobby::canSignalReady() const
    {
        if ( !_session.isJoined() || _session.isSpectator() ) {
            return false;
        }
        return !mapId().empty() && _session.localColor() != PlayerColor::NONE;
    }

    bool ClientLobby::setLocalReady( const bool ready )
    {
        return _session.setLocalReady( ready );
    }

    ClientGameSession & ClientLobby::gameSession()
    {
        return _session;
    }
}
