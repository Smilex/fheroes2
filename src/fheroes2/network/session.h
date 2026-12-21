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
#include <string>
#include <vector>

#include "protocol.h"
#include "transport.h"

namespace Network
{
    enum class SessionEventType : uint8_t
    {
        Connected,
        Joined,
        Rejected,
        MessageReceived,
        Disconnected,
        ConnectionFailed,
        HostShutdown
    };

    struct SessionEvent
    {
        SessionEventType type{ SessionEventType::Connected };
        PeerId peer{ INVALID_PEER_ID };
        ProtocolMessage message;
        std::string text;
        uint32_t playerSlot{ 0 };
        bool spectator{ false };
        bool autoResolveBattles{ true };
        bool reconnected{ false };
        int reason{ 0 };
    };

    // Host-authoritative session handshake and message envelope layer.
    class HostSession final
    {
    public:
        HostSession( Transport & transport, std::string mapId, uint32_t firstPlayerSlot = 0, uint32_t maxPlayers = 0 );
        ~HostSession();

        HostSession( const HostSession & ) = delete;
        HostSession & operator=( const HostSession & ) = delete;

        bool start( const Endpoint & endpoint );
        void shutdown();
        void process();

        bool send( PeerId peer, MessageType type, const std::vector<uint8_t> & payload, Channel channel = Channel::Control,
                   SendMode mode = SendMode::ReliableOrdered );
        bool broadcast( MessageType type, const std::vector<uint8_t> & payload, Channel channel = Channel::Control,
                        SendMode mode = SendMode::ReliableOrdered, PeerId exceptPeer = INVALID_PEER_ID );

        bool isJoined( PeerId peer ) const;
        std::vector<PeerId> joinedPeers() const;
        std::vector<SessionEvent> takeEvents();

        // Sets the maximum number of total player slots (including the host slot).
        // A value of 0 means no explicit limit. Non-spectator joins are rejected
        // once all slots are assigned.
        void setMaxPlayers( uint32_t maxPlayers );
        // When enabled, disconnected player slots are reserved and can be
        // reclaimed by reconnecting with their reconnect token.
        void setReconnectEnabled( bool enabled );
        // When enabled, a client presenting an unknown reconnect token (for
        // example after the host restarts from a recovery save) is accepted as
        // a fresh join with a new token instead of being rejected.
        void setAcceptUnknownReconnectTokens( bool accept );
        // Permanently discards any reserved reconnect token for the given slot
        // so a disconnected player cannot reclaim it later.
        void revokeReservedSlot( uint32_t slot );
        // Disconnects a joined peer and queues the matching Disconnected event.
        void disconnectPeer( PeerId peer );

    private:
        struct PeerState
        {
            bool joined{ false };
            bool spectator{ false };
            std::string playerName;
            uint32_t slot{ 0 };
            uint64_t reconnectToken{ 0 };
        };

        bool sendEnvelope( PeerId peer, MessageType type, const std::vector<uint8_t> & payload, Channel channel, SendMode mode );
        void rejectPeer( PeerId peer, const std::string & reason );
        void reserveAndErasePeer( PeerId peer );
        uint64_t generateReconnectToken() const;
        void handlePeerMessage( PeerId peer, const Message & message );

        Transport & _transport;
        std::string _mapId;
        std::map<PeerId, PeerState> _peerStates;
        std::map<uint64_t, PeerState> _reservedPeers;
        std::vector<SessionEvent> _events;
        uint32_t _nextSequence{ 1 };
        uint32_t _nextSlot{ 0 };
        uint32_t _maxPlayers{ 0 };
        bool _started{ false };
        bool _reconnectEnabled{ false };
        bool _acceptUnknownReconnectTokens{ false };
    };

    class ClientSession final
    {
    public:
        ClientSession( Transport & transport, std::string mapId, std::string playerName, bool spectator = false );
        ~ClientSession();

        ClientSession( const ClientSession & ) = delete;
        ClientSession & operator=( const ClientSession & ) = delete;

        bool connect( const Endpoint & endpoint );
        bool reconnect();
        void shutdown();
        void process();
        // Simulates losing the connection while preserving the last endpoint and
        // reconnect token so the caller can exercise the reconnect flow.
        void dropConnection();

        bool send( MessageType type, const std::vector<uint8_t> & payload, Channel channel = Channel::Control,
                   SendMode mode = SendMode::ReliableOrdered );

        bool isJoined() const;
        bool isRejected() const;
        const std::string & rejectionReason() const;
        bool isSpectator() const;
        const std::string & mapId() const;
        PeerId hostPeer() const;
        uint32_t playerSlot() const;
        const Endpoint & lastEndpoint() const;
        const std::string & playerName() const;
        uint64_t reconnectToken() const;
        void setReconnectToken( uint64_t token );
        ConnectionDiagnostics hostConnectionDiagnostics() const;
        TransportServiceStatus serviceStatus() const;
        std::vector<SessionEvent> takeEvents();

    private:
        bool sendEnvelope( PeerId peer, MessageType type, const std::vector<uint8_t> & payload, Channel channel, SendMode mode );
        void failHandshake( const std::string & reason );

        Transport & _transport;
        std::string _mapId;
        std::string _playerName;
        std::vector<SessionEvent> _events;
        PeerId _hostPeer{ INVALID_PEER_ID };
        std::string _rejectionReason;
        uint32_t _nextSequence{ 1 };
        uint32_t _playerSlot{ 0 };
        uint64_t _reconnectToken{ 0 };
        Endpoint _lastEndpoint;
        bool _spectator{ false };
        bool _joined{ false };
        bool _rejected{ false };
        bool _connecting{ false };
    };
}
