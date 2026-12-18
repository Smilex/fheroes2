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

#include "gns_transport.h"

#ifdef FHEROES2_WITH_GAMENETWORKINGSOCKETS

#include <algorithm>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <steam/isteamnetworkingutils.h>
#include <steam/steamnetworkingsockets.h>

namespace Network
{
    class GnsTransport;

    namespace
    {
        struct GnsState
        {
            std::mutex mutex;
            int users{ 0 };
            bool initialized{ false };
            std::map<HSteamNetConnection, GnsTransport *> connections;
            std::map<HSteamListenSocket, GnsTransport *> listeners;
        };

        GnsState & gnsState()
        {
            static GnsState state;
            return state;
        }

        void gnsStatusChanged( SteamNetConnectionStatusChangedCallback_t * info );

        bool acquireGns()
        {
            GnsState & state = gnsState();
            std::lock_guard<std::mutex> lock( state.mutex );

            if ( !state.initialized ) {
                SteamNetworkingErrMsg error;
                if ( !GameNetworkingSockets_Init( nullptr, error ) ) {
                    return false;
                }

                state.initialized = true;
                if ( SteamNetworkingUtils() != nullptr ) {
                    SteamNetworkingUtils()->SetGlobalConfigValueInt32( k_ESteamNetworkingConfig_IP_AllowWithoutAuth, 1 );
                    SteamNetworkingUtils()->SetGlobalCallback_SteamNetConnectionStatusChanged( gnsStatusChanged );
                }
            }

            ++state.users;
            return true;
        }

        void releaseGns()
        {
            GnsState & state = gnsState();
            std::lock_guard<std::mutex> lock( state.mutex );

            if ( state.users > 0 ) {
                --state.users;
                if ( state.users == 0 && state.initialized ) {
                    GameNetworkingSockets_Kill();
                    state.initialized = false;
                }
            }
        }

        bool parseEndpointAddress( const Endpoint & endpoint, const bool listening, SteamNetworkingIPAddr & address )
        {
            if ( endpoint.port == 0 ) {
                return false;
            }

            address.Clear();
            if ( !endpoint.address.empty() && endpoint.address != "*" && endpoint.address != "localhost" ) {
                if ( !address.ParseString( endpoint.address.c_str() ) ) {
                    return false;
                }
            }
            else if ( !listening && ( endpoint.address.empty() || endpoint.address == "*" ) ) {
                return false;
            }
            else if ( endpoint.address == "localhost" ) {
                address.SetIPv4( 0x7F000001U, endpoint.port );
                return true;
            }

            address.m_port = endpoint.port;
            return true;
        }
    }

    class GnsTransport final : public Transport
    {
    public:
        GnsTransport() = default;

        ~GnsTransport() override
        {
            shutdown();
        }

        bool listen( const Endpoint & endpoint ) override
        {
            if ( _listenSocket != k_HSteamListenSocket_Invalid || !ensureInitialized() ) {
                return false;
            }

            SteamNetworkingIPAddr address;
            if ( !parseEndpointAddress( endpoint, true, address ) ) {
                return false;
            }

            if ( !ensurePollGroup() ) {
                return false;
            }

            const HSteamListenSocket listenSocket = _interface->CreateListenSocketIP( address, 0, nullptr );
            if ( listenSocket == k_HSteamListenSocket_Invalid ) {
                return false;
            }

            _listenSocket = listenSocket;
            {
                GnsState & state = gnsState();
                std::lock_guard<std::mutex> lock( state.mutex );
                state.listeners[_listenSocket] = this;
            }
            return true;
        }

        bool connect( const Endpoint & endpoint ) override
        {
            if ( !ensureInitialized() ) {
                return false;
            }

            SteamNetworkingIPAddr address;
            if ( !parseEndpointAddress( endpoint, false, address ) ) {
                return false;
            }

            if ( !ensurePollGroup() ) {
                return false;
            }

            const HSteamNetConnection connection = _interface->ConnectByIPAddress( address, 0, nullptr );
            if ( connection == k_HSteamNetConnection_Invalid ) {
                return false;
            }

            {
                GnsState & state = gnsState();
                std::lock_guard<std::mutex> lock( state.mutex );
                state.connections[connection] = this;
            }
            return true;
        }

        void shutdown() override
        {
            if ( _interface == nullptr ) {
                return;
            }

            std::vector<HSteamNetConnection> connections;
            {
                std::lock_guard<std::mutex> lock( _mutex );
                connections.assign( _connectedPeers.begin(), _connectedPeers.end() );
                _connectedPeers.clear();
            }

            {
                GnsState & state = gnsState();
                std::lock_guard<std::mutex> lock( state.mutex );
                if ( _listenSocket != k_HSteamListenSocket_Invalid ) {
                    state.listeners.erase( _listenSocket );
                }
                for ( const auto & entry : state.connections ) {
                    if ( entry.second == this ) {
                        connections.push_back( entry.first );
                    }
                }
                for ( const HSteamNetConnection connection : connections ) {
                    state.connections.erase( connection );
                }
            }

            if ( _listenSocket != k_HSteamListenSocket_Invalid ) {
                _interface->CloseListenSocket( _listenSocket );
                _listenSocket = k_HSteamListenSocket_Invalid;
            }

            std::sort( connections.begin(), connections.end() );
            connections.erase( std::unique( connections.begin(), connections.end() ), connections.end() );
            for ( const HSteamNetConnection connection : connections ) {
                _interface->CloseConnection( connection, 0, "shutdown", false );
            }

            if ( _pollGroup != k_HSteamNetPollGroup_Invalid ) {
                _interface->DestroyPollGroup( _pollGroup );
                _pollGroup = k_HSteamNetPollGroup_Invalid;
            }

            _interface = nullptr;
            if ( _gnsAcquired ) {
                releaseGns();
                _gnsAcquired = false;
            }
        }

        void poll() override
        {
            if ( _interface == nullptr ) {
                return;
            }

            _interface->RunCallbacks();

            if ( _pollGroup == k_HSteamNetPollGroup_Invalid ) {
                return;
            }

            while ( true ) {
                SteamNetworkingMessage_t * messages[16] = {};
                const int count = _interface->ReceiveMessagesOnPollGroup( _pollGroup, messages, 16 );
                if ( count <= 0 ) {
                    break;
                }

                std::lock_guard<std::mutex> lock( _mutex );
                for ( int i = 0; i < count; ++i ) {
                    SteamNetworkingMessage_t * message = messages[i];
                    if ( message == nullptr ) {
                        continue;
                    }

                    if ( message->m_cbSize >= 2 ) {
                        const uint8_t * data = static_cast<const uint8_t *>( message->m_pData );
                        Event event;
                        event.type = Event::Type::MessageReceived;
                        event.peer = static_cast<PeerId>( message->m_conn );
                        event.message.sender = event.peer;
                        event.message.channel = static_cast<Channel>( data[0] );
                        event.message.mode = static_cast<SendMode>( data[1] );
                        event.message.payload.assign( data + 2, data + message->m_cbSize );
                        _events.push_back( std::move( event ) );
                    }

                    message->Release();
                }
            }
        }

        bool send( const PeerId peer, const Channel channel, const SendMode mode, const std::vector<uint8_t> & payload ) override
        {
            if ( _interface == nullptr ) {
                return false;
            }

            const HSteamNetConnection connection = static_cast<HSteamNetConnection>( peer );
            {
                std::lock_guard<std::mutex> lock( _mutex );
                if ( _connectedPeers.find( peer ) == _connectedPeers.end() ) {
                    return false;
                }
            }

            std::vector<uint8_t> data;
            data.reserve( payload.size() + 2 );
            data.push_back( static_cast<uint8_t>( channel ) );
            data.push_back( static_cast<uint8_t>( mode ) );
            data.insert( data.end(), payload.begin(), payload.end() );

            const int flags = ( mode == SendMode::Unreliable ) ? k_nSteamNetworkingSend_UnreliableNoNagle : k_nSteamNetworkingSend_ReliableNoNagle;
            return _interface->SendMessageToConnection( connection, data.data(), static_cast<uint32_t>( data.size() ), flags, nullptr ) == k_EResultOK;
        }

        bool broadcast( const Channel channel, const SendMode mode, const std::vector<uint8_t> & payload, const PeerId exceptPeer ) override
        {
            std::vector<PeerId> peers;
            {
                std::lock_guard<std::mutex> lock( _mutex );
                peers.assign( _connectedPeers.begin(), _connectedPeers.end() );
            }

            for ( const PeerId peer : peers ) {
                if ( peer == exceptPeer ) {
                    continue;
                }
                if ( !send( peer, channel, mode, payload ) ) {
                    return false;
                }
            }

            return true;
        }

        void disconnect( const PeerId peer ) override
        {
            if ( _interface == nullptr ) {
                return;
            }

            {
                std::lock_guard<std::mutex> lock( _mutex );
                _connectedPeers.erase( peer );
            }

            {
                GnsState & state = gnsState();
                std::lock_guard<std::mutex> lock( state.mutex );
                state.connections.erase( static_cast<HSteamNetConnection>( peer ) );
            }

            _interface->CloseConnection( static_cast<HSteamNetConnection>( peer ), 0, "disconnect", true );
        }

        std::vector<Event> takeEvents() override
        {
            std::lock_guard<std::mutex> lock( _mutex );
            std::vector<Event> events;
            events.swap( _events );
            return events;
        }

        std::vector<PeerId> peers() const override
        {
            std::lock_guard<std::mutex> lock( _mutex );
            return std::vector<PeerId>( _connectedPeers.begin(), _connectedPeers.end() );
        }

        void onConnectionStatusChanged( const SteamNetConnectionStatusChangedCallback_t & info )
        {
            const HSteamNetConnection connection = info.m_hConn;
            const PeerId peer = static_cast<PeerId>( connection );

            switch ( info.m_info.m_eState ) {
            case k_ESteamNetworkingConnectionState_Connecting:
                if ( info.m_info.m_hListenSocket != k_HSteamListenSocket_Invalid ) {
                    if ( _interface->AcceptConnection( connection ) != k_EResultOK ) {
                        _interface->CloseConnection( connection, 0, nullptr, false );
                        return;
                    }
                    if ( _pollGroup != k_HSteamNetPollGroup_Invalid ) {
                        _interface->SetConnectionPollGroup( connection, _pollGroup );
                    }
                    GnsState & state = gnsState();
                    std::lock_guard<std::mutex> lock( state.mutex );
                    state.connections[connection] = this;
                }
                break;
            case k_ESteamNetworkingConnectionState_Connected: {
                if ( _pollGroup != k_HSteamNetPollGroup_Invalid ) {
                    _interface->SetConnectionPollGroup( connection, _pollGroup );
                }
                {
                    GnsState & state = gnsState();
                    std::lock_guard<std::mutex> lock( state.mutex );
                    state.connections[connection] = this;
                }
                std::lock_guard<std::mutex> lock( _mutex );
                if ( _connectedPeers.insert( peer ).second ) {
                    Event event;
                    event.type = Event::Type::Connected;
                    event.peer = peer;
                    _events.push_back( std::move( event ) );
                }
                break;
            }
            case k_ESteamNetworkingConnectionState_ClosedByPeer:
            case k_ESteamNetworkingConnectionState_ProblemDetectedLocally: {
                bool wasConnected = false;
                {
                    std::lock_guard<std::mutex> lock( _mutex );
                    wasConnected = _connectedPeers.erase( peer ) > 0;
                    if ( wasConnected ) {
                        Event event;
                        event.type = Event::Type::Disconnected;
                        event.peer = peer;
                        event.reason = info.m_info.m_eEndReason;
                        _events.push_back( std::move( event ) );
                    }
                }

                {
                    GnsState & state = gnsState();
                    std::lock_guard<std::mutex> lock( state.mutex );
                    state.connections.erase( connection );
                }

                _interface->CloseConnection( connection, 0, nullptr, false );
                break;
            }
            default:
                break;
            }
        }

    private:
        bool ensureInitialized()
        {
            if ( _interface != nullptr ) {
                return true;
            }

            if ( !_gnsAcquired ) {
                _gnsAcquired = acquireGns();
                if ( !_gnsAcquired ) {
                    return false;
                }
            }

            _interface = SteamNetworkingSockets();
            return _interface != nullptr;
        }

        bool ensurePollGroup()
        {
            if ( _pollGroup != k_HSteamNetPollGroup_Invalid ) {
                return true;
            }
            if ( _interface == nullptr ) {
                return false;
            }
            _pollGroup = _interface->CreatePollGroup();
            return _pollGroup != k_HSteamNetPollGroup_Invalid;
        }

        ISteamNetworkingSockets * _interface{ nullptr };
        HSteamListenSocket _listenSocket{ k_HSteamListenSocket_Invalid };
        HSteamNetPollGroup _pollGroup{ k_HSteamNetPollGroup_Invalid };
        bool _gnsAcquired{ false };
        mutable std::mutex _mutex;
        std::set<PeerId> _connectedPeers;
        std::vector<Event> _events;
    };

    namespace
    {
        void gnsStatusChanged( SteamNetConnectionStatusChangedCallback_t * info )
        {
            if ( info == nullptr ) {
                return;
            }

            GnsTransport * owner = nullptr;
            {
                GnsState & state = gnsState();
                std::lock_guard<std::mutex> lock( state.mutex );

                const auto connectionIter = state.connections.find( info->m_hConn );
                if ( connectionIter != state.connections.end() ) {
                    owner = connectionIter->second;
                }
                else if ( info->m_info.m_hListenSocket != k_HSteamListenSocket_Invalid ) {
                    const auto listenerIter = state.listeners.find( info->m_info.m_hListenSocket );
                    if ( listenerIter != state.listeners.end() ) {
                        owner = listenerIter->second;
                    }
                }
            }

            if ( owner != nullptr ) {
                owner->onConnectionStatusChanged( *info );
            }
        }
    }

    std::unique_ptr<Transport> createGameNetworkingSocketsTransport()
    {
        return std::make_unique<GnsTransport>();
    }
}

#else

namespace Network
{
    std::unique_ptr<Transport> createGameNetworkingSocketsTransport()
    {
        return nullptr;
    }
}

#endif
