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

#include "loopback_transport.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace Network
{
    namespace
    {
        struct LoopbackConnection
        {
            uint64_t id{ 0 };
            LoopbackTransport * first{ nullptr };
            LoopbackTransport * second{ nullptr };
            PeerId firstPeerId{ INVALID_PEER_ID };
            PeerId secondPeerId{ INVALID_PEER_ID };
        };
    }

    struct LoopbackNetwork::Impl
    {
        std::map<uint16_t, LoopbackTransport *> listeners;
        std::map<uint64_t, std::unique_ptr<LoopbackConnection>> connections;
        uint64_t nextConnectionId{ 1 };
    };

    class LoopbackTransport final : public Transport
    {
    public:
        explicit LoopbackTransport( LoopbackNetwork & network )
        {
            _impl = network._impl.get();
        }

        ~LoopbackTransport() override
        {
            terminateConnections();
        }

        bool listen( const Endpoint & endpoint ) override
        {
            if ( _listening || endpoint.port == 0 ) {
                return false;
            }

            if ( _impl->listeners.find( endpoint.port ) != _impl->listeners.end() ) {
                return false;
            }

            _impl->listeners[endpoint.port] = this;
            _listening = true;
            _listenPort = endpoint.port;
            return true;
        }

        bool connect( const Endpoint & endpoint ) override
        {
            if ( endpoint.port == 0 ) {
                return false;
            }

            const auto listenerIter = _impl->listeners.find( endpoint.port );
            if ( listenerIter == _impl->listeners.end() || listenerIter->second == this ) {
                return false;
            }

            LoopbackTransport * host = listenerIter->second;
            auto connection = std::make_unique<LoopbackConnection>();
            connection->id = _impl->nextConnectionId++;
            connection->first = host;
            connection->second = this;
            connection->firstPeerId = host->allocatePeerId();
            connection->secondPeerId = allocatePeerId();

            LoopbackConnection * connectionPtr = connection.get();
            _impl->connections.emplace( connection->id, std::move( connection ) );

            host->_peers.emplace( connectionPtr->firstPeerId, connectionPtr->id );
            _peers.emplace( connectionPtr->secondPeerId, connectionPtr->id );

            host->_events.push_back( Event{ Event::Type::Connected, connectionPtr->firstPeerId, Message{}, 0, {} } );
            _events.push_back( Event{ Event::Type::Connected, connectionPtr->secondPeerId, Message{}, 0, {} } );
            return true;
        }

        void shutdown() override
        {
            if ( _listening ) {
                const auto iter = _impl->listeners.find( _listenPort );
                if ( iter != _impl->listeners.end() && iter->second == this ) {
                    _impl->listeners.erase( iter );
                }
                _listening = false;
                _listenPort = 0;
            }

            terminateConnections();
        }

        void poll() override
        {
            // Loopback delivery is synchronous and already queued in _events.
        }

        bool send( const PeerId peer, const Channel channel, const SendMode mode, const std::vector<uint8_t> & payload ) override
        {
            const auto peerIter = _peers.find( peer );
            if ( peerIter == _peers.end() ) {
                return false;
            }

            const auto connectionIter = _impl->connections.find( peerIter->second );
            if ( connectionIter == _impl->connections.end() ) {
                return false;
            }

            const LoopbackConnection & connection = *connectionIter->second;
            LoopbackTransport * recipient = nullptr;
            PeerId recipientPeerId = INVALID_PEER_ID;

            if ( connection.first == this ) {
                recipient = connection.second;
                recipientPeerId = connection.secondPeerId;
            }
            else if ( connection.second == this ) {
                recipient = connection.first;
                recipientPeerId = connection.firstPeerId;
            }
            else {
                return false;
            }

            Event event;
            event.type = Event::Type::MessageReceived;
            event.peer = recipientPeerId;
            event.message.sender = recipientPeerId;
            event.message.channel = channel;
            event.message.mode = mode;
            event.message.payload = payload;
            recipient->_events.push_back( std::move( event ) );
            return true;
        }

        bool broadcast( const Channel channel, const SendMode mode, const std::vector<uint8_t> & payload, const PeerId exceptPeer ) override
        {
            std::vector<PeerId> targets;
            targets.reserve( _peers.size() );
            for ( const auto & [peerId, connectionId] : _peers ) {
                if ( peerId != exceptPeer ) {
                    targets.push_back( peerId );
                }
            }

            for ( const PeerId peerId : targets ) {
                if ( !send( peerId, channel, mode, payload ) ) {
                    return false;
                }
            }

            return true;
        }

        void disconnect( const PeerId peer ) override
        {
            const auto peerIter = _peers.find( peer );
            if ( peerIter == _peers.end() ) {
                return;
            }

            const auto connectionIter = _impl->connections.find( peerIter->second );
            if ( connectionIter == _impl->connections.end() ) {
                _peers.erase( peerIter );
                return;
            }

            const LoopbackConnection & connection = *connectionIter->second;
            LoopbackTransport * other = ( connection.first == this ) ? connection.second : connection.first;
            const PeerId ownPeerId = ( connection.first == this ) ? connection.firstPeerId : connection.secondPeerId;
            const PeerId otherPeerId = ( connection.first == this ) ? connection.secondPeerId : connection.firstPeerId;

            if ( other != nullptr ) {
                other->_peers.erase( otherPeerId );
                other->_events.push_back( Event{ Event::Type::Disconnected, otherPeerId, Message{}, 0, {} } );
            }

            _peers.erase( ownPeerId );
            _impl->connections.erase( connectionIter );
        }

        std::vector<Event> takeEvents() override
        {
            std::vector<Event> events;
            events.swap( _events );
            return events;
        }

        std::vector<PeerId> peers() const override
        {
            std::vector<PeerId> result;
            result.reserve( _peers.size() );
            for ( const auto & entry : _peers ) {
                result.push_back( entry.first );
            }
            return result;
        }

        ConnectionDiagnostics connectionDiagnostics( const PeerId peer ) const override
        {
            ConnectionDiagnostics diagnostics;
            if ( _peers.find( peer ) != _peers.end() ) {
                diagnostics.path = ConnectionPath::Direct;
                diagnostics.remoteAddress = "Loopback";
            }
            return diagnostics;
        }

    private:
        friend void LoopbackNetwork::simulateNetworkDrop();

        PeerId allocatePeerId()
        {
            const PeerId peerId = _nextPeerId;
            ++_nextPeerId;
            if ( _nextPeerId == INVALID_PEER_ID ) {
                _nextPeerId = 1;
            }
            return peerId;
        }

        void terminateConnections()
        {
            if ( _listening ) {
                const auto listenerIter = _impl->listeners.find( _listenPort );
                if ( listenerIter != _impl->listeners.end() && listenerIter->second == this ) {
                    _impl->listeners.erase( listenerIter );
                }
                _listening = false;
                _listenPort = 0;
            }

            while ( !_peers.empty() ) {
                const auto peerIter = _peers.begin();
                const uint64_t connectionId = peerIter->second;
                const auto connectionIter = _impl->connections.find( connectionId );
                if ( connectionIter == _impl->connections.end() ) {
                    _peers.erase( peerIter );
                    continue;
                }

                const LoopbackConnection & connection = *connectionIter->second;
                LoopbackTransport * other = ( connection.first == this ) ? connection.second : connection.first;
                const PeerId ownPeerId = ( connection.first == this ) ? connection.firstPeerId : connection.secondPeerId;
                const PeerId otherPeerId = ( connection.first == this ) ? connection.secondPeerId : connection.firstPeerId;

                if ( other != nullptr && other != this ) {
                    other->_peers.erase( otherPeerId );
                    other->_events.push_back( Event{ Event::Type::Disconnected, otherPeerId, Message{}, 0, {} } );
                }

                _peers.erase( ownPeerId );
                _impl->connections.erase( connectionIter );
            }
        }

        LoopbackNetwork::Impl * _impl{ nullptr };
        std::map<PeerId, uint64_t> _peers;
        std::vector<Event> _events;
        PeerId _nextPeerId{ 1 };
        bool _listening{ false };
        uint16_t _listenPort{ 0 };
    };

    LoopbackNetwork::LoopbackNetwork()
        : _impl( std::make_unique<Impl>() )
    {}

    LoopbackNetwork::~LoopbackNetwork() = default;

    std::unique_ptr<Transport> LoopbackNetwork::createTransport()
    {
        return std::make_unique<LoopbackTransport>( *this );
    }

    void LoopbackNetwork::simulateNetworkDrop()
    {
        for ( auto & [id, connection] : _impl->connections ) {
            (void)id;
            if ( connection->first != nullptr ) {
                connection->first->_peers.erase( connection->firstPeerId );
                connection->first->_events.push_back( Event{ Event::Type::Disconnected, connection->firstPeerId, Message{}, 0, "network drop" } );
            }
            if ( connection->second != nullptr ) {
                connection->second->_peers.erase( connection->secondPeerId );
                connection->second->_events.push_back( Event{ Event::Type::Disconnected, connection->secondPeerId, Message{}, 0, "network drop" } );
            }
        }
        _impl->connections.clear();
    }
}
