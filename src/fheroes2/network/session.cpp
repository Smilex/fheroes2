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

#include "session.h"

#include <chrono>
#include <cstdint>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "settings.h"

namespace Network
{
    namespace
    {
        std::vector<uint8_t> makeRejectPayload( const std::string & reason )
        {
            RejectMessage reject;
            reject.reason = reason;
            return serializeReject( reject );
        }
    }

    HostSession::HostSession( Transport & transport, std::string mapId, const uint32_t firstPlayerSlot, const uint32_t maxPlayers )
        : _transport( transport )
        , _mapId( std::move( mapId ) )
        , _nextSlot( firstPlayerSlot )
        , _maxPlayers( maxPlayers )
    {}

    HostSession::~HostSession()
    {
        shutdown();
    }

    bool HostSession::start( const Endpoint & endpoint )
    {
        if ( _started ) {
            return false;
        }

        _started = _transport.listen( endpoint );
        return _started;
    }

    void HostSession::shutdown()
    {
        if ( !_peerStates.empty() ) {
            const std::vector<uint8_t> shutdownPayload;
            for ( const auto & [peer, state] : _peerStates ) {
                (void)state;
                sendEnvelope( peer, MessageType::HostShutdown, shutdownPayload, Channel::Control, SendMode::ReliableOrdered );
            }
        }

        _transport.shutdown();
        _peerStates.clear();
        _reservedPeers.clear();
        _started = false;
    }

    bool HostSession::sendEnvelope( const PeerId peer, const MessageType type, const std::vector<uint8_t> & payload, const Channel channel, const SendMode mode )
    {
        ProtocolMessage message;
        message.type = type;
        message.sequence = _nextSequence++;
        message.payload = payload;

        const std::vector<uint8_t> data = serializeProtocolMessage( message );
        if ( data.empty() ) {
            return false;
        }

        return _transport.send( peer, channel, mode, data );
    }

    bool HostSession::send( const PeerId peer, const MessageType type, const std::vector<uint8_t> & payload, const Channel channel, const SendMode mode )
    {
        const auto iter = _peerStates.find( peer );
        if ( iter == _peerStates.end() || !iter->second.joined ) {
            return false;
        }

        return sendEnvelope( peer, type, payload, channel, mode );
    }

    bool HostSession::broadcast( const MessageType type, const std::vector<uint8_t> & payload, const Channel channel, const SendMode mode, const PeerId exceptPeer )
    {
        bool sent = false;
        bool hasJoinedPeer = false;
        for ( const auto & [peer, state] : _peerStates ) {
            if ( !state.joined ) {
                continue;
            }
            hasJoinedPeer = true;
            if ( peer == exceptPeer ) {
                continue;
            }
            if ( !sendEnvelope( peer, type, payload, channel, mode ) ) {
                return false;
            }
            sent = true;
        }

        return sent || !hasJoinedPeer;
    }

    bool HostSession::isJoined( const PeerId peer ) const
    {
        const auto iter = _peerStates.find( peer );
        return iter != _peerStates.end() && iter->second.joined;
    }

    std::vector<PeerId> HostSession::joinedPeers() const
    {
        std::vector<PeerId> result;
        for ( const auto & [peer, state] : _peerStates ) {
            if ( state.joined ) {
                result.push_back( peer );
            }
        }
        return result;
    }

    std::vector<SessionEvent> HostSession::takeEvents()
    {
        std::vector<SessionEvent> events;
        events.swap( _events );
        return events;
    }

    void HostSession::setMaxPlayers( const uint32_t maxPlayers )
    {
        _maxPlayers = maxPlayers;
    }

    void HostSession::setReconnectEnabled( const bool enabled )
    {
        _reconnectEnabled = enabled;
        if ( !enabled ) {
            _reservedPeers.clear();
        }
    }

    void HostSession::setAcceptUnknownReconnectTokens( const bool accept )
    {
        _acceptUnknownReconnectTokens = accept;
    }

    void HostSession::revokeReservedSlot( const uint32_t slot )
    {
        for ( auto iter = _reservedPeers.begin(); iter != _reservedPeers.end(); ) {
            if ( iter->second.slot == slot ) {
                iter = _reservedPeers.erase( iter );
            }
            else {
                ++iter;
            }
        }
    }

    void HostSession::disconnectPeer( const PeerId peer )
    {
        if ( peer == INVALID_PEER_ID || !isJoined( peer ) ) {
            return;
        }

        reserveAndErasePeer( peer );
        _transport.disconnect( peer );

        SessionEvent event;
        event.type = SessionEventType::Disconnected;
        event.peer = peer;
        event.text = "state resync failed";
        _events.push_back( std::move( event ) );
    }

    uint64_t HostSession::generateReconnectToken() const
    {
        std::random_device randomDevice;
        const auto seed = static_cast<uint64_t>( std::chrono::steady_clock::now().time_since_epoch().count() );
        for ( int attempt = 0; attempt < 64; ++attempt ) {
            const uint64_t token
                = ( ( static_cast<uint64_t>( randomDevice() ) << 32 ) ^ static_cast<uint64_t>( randomDevice() ) ) ^ ( seed + static_cast<uint64_t>( attempt ) );
            if ( token == 0 || _reservedPeers.find( token ) != _reservedPeers.end() ) {
                continue;
            }
            bool inUse = false;
            for ( const auto & [peer, state] : _peerStates ) {
                (void)peer;
                if ( state.reconnectToken == token ) {
                    inUse = true;
                    break;
                }
            }
            if ( !inUse ) {
                return token;
            }
        }
        return seed != 0 ? seed : 1;
    }

    void HostSession::reserveAndErasePeer( const PeerId peer )
    {
        const auto iter = _peerStates.find( peer );
        if ( iter == _peerStates.end() ) {
            return;
        }
        if ( _reconnectEnabled && iter->second.joined && iter->second.reconnectToken != 0 ) {
            _reservedPeers[iter->second.reconnectToken] = iter->second;
        }
        _peerStates.erase( iter );
    }

    void HostSession::rejectPeer( const PeerId peer, const std::string & reason )
    {
        sendEnvelope( peer, MessageType::Reject, makeRejectPayload( reason ), Channel::Control, SendMode::ReliableOrdered );

        SessionEvent event;
        event.type = SessionEventType::Rejected;
        event.peer = peer;
        event.text = reason;
        _events.push_back( std::move( event ) );

        _peerStates.erase( peer );
        _transport.disconnect( peer );
    }

    void HostSession::handlePeerMessage( const PeerId peer, const Message & transportMessage )
    {
        ProtocolMessage protocolMessage;
        if ( !deserializeProtocolMessage( transportMessage.payload, protocolMessage ) ) {
            const auto stateIter = _peerStates.find( peer );
            if ( stateIter != _peerStates.end() && stateIter->second.joined ) {
                reserveAndErasePeer( peer );
                _transport.disconnect( peer );
                SessionEvent event;
                event.type = SessionEventType::Disconnected;
                event.peer = peer;
                event.text = "malformed message";
                _events.push_back( std::move( event ) );
            }
            else {
                rejectPeer( peer, "malformed message" );
            }
            return;
        }

        const auto stateIter = _peerStates.find( peer );
        if ( stateIter == _peerStates.end() ) {
            rejectPeer( peer, "unknown peer" );
            return;
        }

        if ( !stateIter->second.joined ) {
            if ( protocolMessage.type != MessageType::Hello ) {
                rejectPeer( peer, "expected hello" );
                return;
            }

            HelloMessage hello;
            const bool validHello = deserializeHello( protocolMessage.payload, hello );
            const bool mapMismatch = validHello && !hello.mapId.empty() && hello.mapId != _mapId;
            if ( !validHello || hello.playerName.empty() || mapMismatch ) {
                rejectPeer( peer, ( !validHello || hello.playerName.empty() ) ? "invalid hello" : "map mismatch" );
                return;
            }

            PeerState peerState;
            peerState.joined = true;
            peerState.playerName = hello.playerName;
            peerState.spectator = hello.spectator;
            bool reconnected = false;
            bool freshJoin = ( hello.reconnectToken == 0 );

            if ( hello.reconnectToken != 0 ) {
                const auto reservedIter = _reservedPeers.find( hello.reconnectToken );
                if ( reservedIter != _reservedPeers.end() ) {
                    if ( reservedIter->second.playerName != hello.playerName || reservedIter->second.spectator != hello.spectator ) {
                        rejectPeer( peer, "invalid reconnect token" );
                        return;
                    }
                    peerState = reservedIter->second;
                    peerState.joined = true;
                    peerState.playerName = hello.playerName;
                    _reservedPeers.erase( reservedIter );
                    reconnected = true;
                }
                else {
                    PeerId oldPeer = INVALID_PEER_ID;
                    for ( const auto & [existingPeer, existingState] : _peerStates ) {
                        if ( existingPeer != peer && existingState.joined && existingState.reconnectToken == hello.reconnectToken ) {
                            oldPeer = existingPeer;
                            peerState = existingState;
                            break;
                        }
                    }
                    if ( oldPeer != INVALID_PEER_ID ) {
                        if ( peerState.playerName != hello.playerName || peerState.spectator != hello.spectator ) {
                            rejectPeer( peer, "invalid reconnect token" );
                            return;
                        }
                        _peerStates.erase( oldPeer );
                        SessionEvent disconnectedEvent;
                        disconnectedEvent.type = SessionEventType::Disconnected;
                        disconnectedEvent.peer = oldPeer;
                        disconnectedEvent.text = "replaced by reconnect";
                        _events.push_back( std::move( disconnectedEvent ) );
                        _transport.disconnect( oldPeer );
                        peerState.joined = true;
                        peerState.playerName = hello.playerName;
                        reconnected = true;
                    }
                    else if ( _acceptUnknownReconnectTokens ) {
                        freshJoin = true;
                    }
                    else {
                        rejectPeer( peer, "reconnect token expired" );
                        return;
                    }
                }
            }

            if ( freshJoin ) {
                if ( !hello.spectator && _maxPlayers > 0 && _nextSlot >= _maxPlayers ) {
                    rejectPeer( peer, "lobby is full" );
                    return;
                }
                peerState.playerName = hello.playerName;
                peerState.spectator = hello.spectator;
                peerState.reconnectToken = generateReconnectToken();
                peerState.slot = hello.spectator ? 0 : _nextSlot++;
            }

            _peerStates[peer] = peerState;

            WelcomeMessage welcome;
            welcome.mapId = _mapId;
            welcome.playerSlot = peerState.slot;
            welcome.spectator = hello.spectator;
            welcome.reconnectToken = peerState.reconnectToken;
            if ( !sendEnvelope( peer, MessageType::Welcome, serializeWelcome( welcome ), Channel::Control, SendMode::ReliableOrdered ) ) {
                if ( reconnected && peerState.reconnectToken != 0 ) {
                    _reservedPeers[peerState.reconnectToken] = peerState;
                }
                _peerStates.erase( peer );
                _transport.disconnect( peer );
                return;
            }

            SessionEvent event;
            event.type = SessionEventType::Joined;
            event.peer = peer;
            event.text = hello.playerName;
            event.playerSlot = peerState.slot;
            event.spectator = hello.spectator;
            event.autoResolveBattles = hello.autoResolveBattles;
            event.reconnected = reconnected;
            _events.push_back( std::move( event ) );
            return;
        }

        SessionEvent event;
        event.type = SessionEventType::MessageReceived;
        event.peer = peer;
        event.message = std::move( protocolMessage );
        _events.push_back( std::move( event ) );
    }

    void HostSession::process()
    {
        _transport.poll();

        const std::vector<Event> transportEvents = _transport.takeEvents();
        for ( const Event & event : transportEvents ) {
            switch ( event.type ) {
            case Event::Type::Connected: {
                _peerStates.emplace( event.peer, PeerState{} );
                SessionEvent sessionEvent;
                sessionEvent.type = SessionEventType::Connected;
                sessionEvent.peer = event.peer;
                _events.push_back( std::move( sessionEvent ) );
                break;
            }
            case Event::Type::Disconnected: {
                reserveAndErasePeer( event.peer );
                SessionEvent sessionEvent;
                sessionEvent.type = SessionEventType::Disconnected;
                sessionEvent.peer = event.peer;
                sessionEvent.reason = event.reason;
                sessionEvent.text = event.text;
                _events.push_back( std::move( sessionEvent ) );
                break;
            }
            case Event::Type::ConnectionFailed: {
                SessionEvent sessionEvent;
                sessionEvent.type = SessionEventType::ConnectionFailed;
                sessionEvent.peer = event.peer;
                sessionEvent.reason = event.reason;
                sessionEvent.text = event.text;
                _events.push_back( std::move( sessionEvent ) );
                break;
            }
            case Event::Type::MessageReceived:
                handlePeerMessage( event.peer, event.message );
                break;
            default:
                break;
            }
        }
    }

    ClientSession::ClientSession( Transport & transport, std::string mapId, std::string playerName, const bool spectator )
        : _transport( transport )
        , _mapId( std::move( mapId ) )
        , _playerName( std::move( playerName ) )
        , _spectator( spectator )
    {}

    ClientSession::~ClientSession() = default;

    bool ClientSession::connect( const Endpoint & endpoint )
    {
        if ( _connecting || _joined || _rejected ) {
            return false;
        }

        _lastEndpoint = endpoint;
        _connecting = _transport.connect( endpoint );
        return _connecting;
    }

    bool ClientSession::reconnect()
    {
        if ( _lastEndpoint.port == 0 || _connecting || _joined || _rejected ) {
            return false;
        }

        _rejectionReason.clear();
        _connecting = _transport.connect( _lastEndpoint );
        return _connecting;
    }

    void ClientSession::dropConnection()
    {
        if ( _hostPeer == INVALID_PEER_ID ) {
            return;
        }

        const PeerId peer = _hostPeer;
        _transport.disconnect( peer );
        _hostPeer = INVALID_PEER_ID;
        _connecting = false;
        _joined = false;

        SessionEvent event;
        event.type = SessionEventType::Disconnected;
        event.peer = peer;
        event.text = "simulated connection drop";
        _events.push_back( std::move( event ) );
    }

    void ClientSession::shutdown()
    {
        _transport.shutdown();
        _hostPeer = INVALID_PEER_ID;
        _rejectionReason.clear();
        _reconnectToken = 0;
        _lastEndpoint = Endpoint();
        _joined = false;
        _rejected = false;
        _connecting = false;
    }

    bool ClientSession::sendEnvelope( const PeerId peer, const MessageType type, const std::vector<uint8_t> & payload, const Channel channel, const SendMode mode )
    {
        ProtocolMessage message;
        message.type = type;
        message.sequence = _nextSequence++;
        message.payload = payload;

        const std::vector<uint8_t> data = serializeProtocolMessage( message );
        if ( data.empty() ) {
            return false;
        }

        return _transport.send( peer, channel, mode, data );
    }

    bool ClientSession::send( const MessageType type, const std::vector<uint8_t> & payload, const Channel channel, const SendMode mode )
    {
        if ( !_joined || _hostPeer == INVALID_PEER_ID ) {
            return false;
        }

        return sendEnvelope( _hostPeer, type, payload, channel, mode );
    }

    bool ClientSession::isJoined() const
    {
        return _joined;
    }

    bool ClientSession::isRejected() const
    {
        return _rejected;
    }

    const std::string & ClientSession::rejectionReason() const
    {
        return _rejectionReason;
    }

    bool ClientSession::isSpectator() const
    {
        return _spectator;
    }

    const std::string & ClientSession::mapId() const
    {
        return _mapId;
    }

    PeerId ClientSession::hostPeer() const
    {
        return _hostPeer;
    }

    uint32_t ClientSession::playerSlot() const
    {
        return _playerSlot;
    }

    const Endpoint & ClientSession::lastEndpoint() const
    {
        return _lastEndpoint;
    }

    const std::string & ClientSession::playerName() const
    {
        return _playerName;
    }

    uint64_t ClientSession::reconnectToken() const
    {
        return _reconnectToken;
    }

    void ClientSession::setReconnectToken( const uint64_t token )
    {
        _reconnectToken = token;
    }

    ConnectionDiagnostics ClientSession::hostConnectionDiagnostics() const
    {
        if ( _hostPeer == INVALID_PEER_ID ) {
            return {};
        }
        return _transport.connectionDiagnostics( _hostPeer );
    }

    TransportServiceStatus ClientSession::serviceStatus() const
    {
        return _transport.serviceStatus();
    }

    std::vector<SessionEvent> ClientSession::takeEvents()
    {
        std::vector<SessionEvent> events;
        events.swap( _events );
        return events;
    }

    void ClientSession::failHandshake( const std::string & reason )
    {
        _rejectionReason = reason;

        SessionEvent event;
        event.type = SessionEventType::Rejected;
        event.peer = _hostPeer;
        event.text = reason;
        _events.push_back( std::move( event ) );
        _rejected = true;
        _connecting = false;
        _joined = false;

        if ( _hostPeer != INVALID_PEER_ID ) {
            _transport.disconnect( _hostPeer );
        }
    }

    void ClientSession::process()
    {
        _transport.poll();

        const std::vector<Event> transportEvents = _transport.takeEvents();
        for ( const Event & event : transportEvents ) {
            switch ( event.type ) {
            case Event::Type::Connected: {
                if ( _hostPeer != INVALID_PEER_ID ) {
                    break;
                }

                _hostPeer = event.peer;
                _connecting = true;

                SessionEvent connectedEvent;
                connectedEvent.type = SessionEventType::Connected;
                connectedEvent.peer = _hostPeer;
                _events.push_back( std::move( connectedEvent ) );

                HelloMessage hello;
                hello.mapId = _mapId;
                hello.playerName = _playerName;
                hello.spectator = _spectator;
                hello.autoResolveBattles = Settings::Get().BattleAutoResolve();
                hello.reconnectToken = _reconnectToken;
                const std::vector<uint8_t> payload = serializeHello( hello );
                if ( payload.empty() || !sendEnvelope( _hostPeer, MessageType::Hello, payload, Channel::Control, SendMode::ReliableOrdered ) ) {
                    failHandshake( "failed to send hello" );
                }
                break;
            }
            case Event::Type::Disconnected: {
                const PeerId peer = event.peer;
                _hostPeer = INVALID_PEER_ID;
                _connecting = false;
                _joined = false;

                SessionEvent disconnectedEvent;
                disconnectedEvent.type = SessionEventType::Disconnected;
                disconnectedEvent.peer = peer;
                disconnectedEvent.reason = event.reason;
                disconnectedEvent.text = event.text;
                _events.push_back( std::move( disconnectedEvent ) );
                break;
            }
            case Event::Type::ConnectionFailed: {
                if ( _hostPeer == event.peer || _hostPeer == INVALID_PEER_ID ) {
                    _hostPeer = INVALID_PEER_ID;
                }
                _connecting = false;
                _joined = false;

                SessionEvent failedEvent;
                failedEvent.type = SessionEventType::ConnectionFailed;
                failedEvent.peer = event.peer;
                failedEvent.reason = event.reason;
                failedEvent.text = event.text;
                _events.push_back( std::move( failedEvent ) );
                break;
            }
            case Event::Type::MessageReceived: {
                ProtocolMessage protocolMessage;
                if ( !deserializeProtocolMessage( event.message.payload, protocolMessage ) ) {
                    failHandshake( "malformed message" );
                    break;
                }

                if ( protocolMessage.type == MessageType::HostShutdown ) {
                    const PeerId peer = _hostPeer;
                    _hostPeer = INVALID_PEER_ID;
                    _connecting = false;
                    _joined = false;

                    SessionEvent shutdownEvent;
                    shutdownEvent.type = SessionEventType::HostShutdown;
                    shutdownEvent.peer = peer;
                    _events.push_back( std::move( shutdownEvent ) );

                    if ( peer != INVALID_PEER_ID ) {
                        _transport.disconnect( peer );
                    }
                    break;
                }

                if ( !_joined ) {
                    if ( protocolMessage.type == MessageType::Reject ) {
                        RejectMessage reject;
                        if ( deserializeReject( protocolMessage.payload, reject ) ) {
                            if ( reject.reason == "reconnect token expired" && _reconnectToken != 0 ) {
                                _reconnectToken = 0;
                                const PeerId peer = _hostPeer;
                                _hostPeer = INVALID_PEER_ID;
                                _connecting = false;
                                _joined = false;
                                if ( peer != INVALID_PEER_ID ) {
                                    _transport.disconnect( peer );
                                }
                                if ( !_transport.connect( _lastEndpoint ) ) {
                                    failHandshake( reject.reason );
                                }
                                break;
                            }
                            failHandshake( reject.reason );
                        }
                        else {
                            failHandshake( "invalid reject message" );
                        }
                    }
                    else if ( protocolMessage.type == MessageType::Welcome ) {
                        WelcomeMessage welcome;
                        if ( !deserializeWelcome( protocolMessage.payload, welcome ) || welcome.spectator != _spectator
                             || ( !_mapId.empty() && !welcome.mapId.empty() && welcome.mapId != _mapId ) ) {
                            failHandshake( "invalid welcome message" );
                            break;
                        }

                        // A joining client may leave its requested map ID empty and
                        // accept the host's authoritative map ID from Welcome.
                        const bool reconnected = ( _reconnectToken != 0 );
                        _mapId = welcome.mapId;
                        _joined = true;
                        _connecting = false;
                        _playerSlot = welcome.playerSlot;
                        if ( welcome.reconnectToken != 0 ) {
                            _reconnectToken = welcome.reconnectToken;
                        }

                        SessionEvent joinedEvent;
                        joinedEvent.type = SessionEventType::Joined;
                        joinedEvent.peer = _hostPeer;
                        joinedEvent.text = _mapId;
                        joinedEvent.playerSlot = _playerSlot;
                        joinedEvent.spectator = welcome.spectator;
                        joinedEvent.reconnected = reconnected;
                        _events.push_back( std::move( joinedEvent ) );
                    }
                    else {
                        failHandshake( "unexpected handshake message" );
                    }
                    break;
                }

                SessionEvent messageEvent;
                messageEvent.type = SessionEventType::MessageReceived;
                messageEvent.peer = _hostPeer;
                messageEvent.message = std::move( protocolMessage );
                _events.push_back( std::move( messageEvent ) );
                break;
            }
            default:
                break;
            }
        }
    }
}
