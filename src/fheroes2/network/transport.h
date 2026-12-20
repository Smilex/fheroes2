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
#include <string>
#include <utility>
#include <vector>

#include "port_mapping.h"

namespace Network
{
    using PeerId = uint32_t;

    constexpr PeerId INVALID_PEER_ID = 0;

    enum class SendMode : uint8_t
    {
        ReliableOrdered,
        ReliableUnordered,
        Unreliable
    };

    enum class Channel : uint8_t
    {
        Control,
        Orders,
        Battle,
        Spectator
    };

    struct Endpoint
    {
        Endpoint() = default;

        Endpoint( std::string address_, const uint16_t port_ )
            : address( std::move( address_ ) )
            , port( port_ )
        {}

        std::string address;
        uint16_t port{ 0 };
        // Non-empty room enables rendezvous/ICE P2P mode. address/port then
        // identify the rendezvous signaling server rather than the host.
        std::string room;
        std::string stunServers;
        std::string turnServers;
        std::string turnUser;
        std::string turnPassword;
        bool enablePortMapping{ false };
        // Diagnostic/test override that restricts ICE to TURN relay candidates.
        bool relayOnly{ false };
    };

    struct Message
    {
        PeerId sender{ INVALID_PEER_ID };
        Channel channel{ Channel::Control };
        SendMode mode{ SendMode::ReliableOrdered };
        std::vector<uint8_t> payload;
    };

    enum class ConnectionPath : uint8_t
    {
        Unknown,
        Direct,
        Relayed
    };

    struct ConnectionDiagnostics
    {
        ConnectionPath path{ ConnectionPath::Unknown };
        std::string remoteAddress;
    };

    enum class TransportServiceState : uint8_t
    {
        Unavailable,
        Connecting,
        Connected,
        Failed
    };

    struct TransportServiceStatus
    {
        TransportServiceState state{ TransportServiceState::Unavailable };
        std::string message;
    };

    struct Event
    {
        enum class Type : uint8_t
        {
            Connected,
            Disconnected,
            ConnectionFailed,
            MessageReceived
        };

        Type type{ Type::Connected };
        PeerId peer{ INVALID_PEER_ID };
        Message message;
        int reason{ 0 };
        std::string text;
    };

    // Transport abstraction intentionally provides message delivery only. Game
    // protocol framing, validation and authority live above this interface so
    // transports (in-memory loopback or GameNetworkingSockets) stay replaceable.
    class Transport
    {
    public:
        virtual ~Transport() = default;

        virtual bool listen( const Endpoint & endpoint ) = 0;
        virtual bool connect( const Endpoint & endpoint ) = 0;

        virtual void shutdown() = 0;
        virtual void poll() = 0;

        virtual bool send( PeerId peer, Channel channel, SendMode mode, const std::vector<uint8_t> & payload ) = 0;
        virtual bool broadcast( Channel channel, SendMode mode, const std::vector<uint8_t> & payload, PeerId exceptPeer = INVALID_PEER_ID ) = 0;

        virtual void disconnect( PeerId peer ) = 0;
        virtual std::vector<Event> takeEvents() = 0;
        virtual std::vector<PeerId> peers() const = 0;

        // Optional diagnostics used by lobby UI. Transports that do not
        // distinguish direct and relayed paths can keep the defaults.
        virtual ConnectionDiagnostics connectionDiagnostics( const PeerId /* peer */ ) const
        {
            return {};
        }

        // Reports the state of an auxiliary service (for example the
        // GameNetworkingSockets rendezvous signaling connection).
        virtual TransportServiceStatus serviceStatus() const
        {
            return {};
        }

        // Returns the result of an automatic router port mapping attempt for a
        // listening host transport.
        virtual PortMappingResult portMappingResult() const
        {
            return {};
        }
    };
}
