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
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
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
                    // World-state snapshots are sent as several transport fragments
                    // of a single logical payload; allow the pending send/receive
                    // queues to hold a full snapshot without artificial backpressure.
                    const int32_t transferBufferSize = 64 * 1024 * 1024;
                    SteamNetworkingUtils()->SetGlobalConfigValueInt32( k_ESteamNetworkingConfig_SendBufferSize, transferBufferSize );
                    SteamNetworkingUtils()->SetGlobalConfigValueInt32( k_ESteamNetworkingConfig_RecvBufferSize, transferBufferSize );
                    // Raise the default 256 KiB/s pacing clamp so full world
                    // snapshots and live movement updates are not artificially slow.
                    const int32_t sendRate = 16 * 1024 * 1024;
                    SteamNetworkingUtils()->SetGlobalConfigValueInt32( k_ESteamNetworkingConfig_SendRateMin, sendRate );
                    SteamNetworkingUtils()->SetGlobalConfigValueInt32( k_ESteamNetworkingConfig_SendRateMax, sendRate );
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

        // GameNetworkingSockets limits a single reliable message to 512 KiB.
        // Larger protocol payloads (for example full world-state snapshots) are
        // split into transport-internal fragments and reassembled transparently
        // so the Transport abstraction keeps one send() == one receive event.
        constexpr size_t gnsSingleHeaderSize = 2;
        constexpr size_t gnsFragmentHeaderSize = 14; // channel/mode + message id + total size + offset
        constexpr size_t gnsMaxWireMessageSize = static_cast<size_t>( k_cbMaxSteamNetworkingSocketsMessageSizeSend ) - 1024;
        constexpr size_t gnsMaxSinglePayloadSize = gnsMaxWireMessageSize - gnsSingleHeaderSize;
        constexpr size_t gnsMaxFragmentChunkSize = gnsMaxWireMessageSize - gnsFragmentHeaderSize;
        constexpr uint8_t gnsFragmentFlag = 0x80;
        constexpr size_t gnsMaxReassembledPayloadSize = 64U * 1024U * 1024U;

        void appendU32( std::vector<uint8_t> & out, const uint32_t value )
        {
            out.push_back( static_cast<uint8_t>( ( value >> 24 ) & 0xFF ) );
            out.push_back( static_cast<uint8_t>( ( value >> 16 ) & 0xFF ) );
            out.push_back( static_cast<uint8_t>( ( value >> 8 ) & 0xFF ) );
            out.push_back( static_cast<uint8_t>( value & 0xFF ) );
        }

        uint32_t readU32( const uint8_t * data )
        {
            return ( static_cast<uint32_t>( data[0] ) << 24 ) | ( static_cast<uint32_t>( data[1] ) << 16 ) | ( static_cast<uint32_t>( data[2] ) << 8 )
                   | static_cast<uint32_t>( data[3] );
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
                _fragments.clear();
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

            std::sort( connections.begin(), connections.end() );
            connections.erase( std::unique( connections.begin(), connections.end() ), connections.end() );
            for ( const HSteamNetConnection connection : connections ) {
                // Force already queued reliable messages (such as the host
                // shutdown notification) onto the wire before starting the
                // lingering close handshake.
                _interface->FlushMessagesOnConnection( connection );
                _interface->CloseConnection( connection, 0, "shutdown", true );
            }

            // CloseConnection with linger only transitions to FinWait once
            // queued reliable data has been flushed. Keep running GNS callbacks
            // and allow the final messages to be acknowledged before tearing
            // down the poll group and releasing the library.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds( 2000 );
            while ( !connections.empty() && std::chrono::steady_clock::now() < deadline ) {
                _interface->RunCallbacks();

                bool hasPendingData = false;
                for ( const HSteamNetConnection connection : connections ) {
                    SteamNetConnectionRealTimeStatus_t status{};
                    const EResult result = _interface->GetConnectionRealTimeStatus( connection, &status, 0, nullptr );
                    if ( result == k_EResultOK && ( status.m_cbPendingReliable > 0 || status.m_cbSentUnackedReliable > 0 ) ) {
                        hasPendingData = true;
                        break;
                    }
                }
                if ( !hasPendingData ) {
                    break;
                }

                std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
            }

            if ( _listenSocket != k_HSteamListenSocket_Invalid ) {
                _interface->CloseListenSocket( _listenSocket );
                _listenSocket = k_HSteamListenSocket_Invalid;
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
                        const PeerId peer = static_cast<PeerId>( message->m_conn );
                        const uint8_t channelByte = data[0];
                        const uint8_t modeByte = data[1];

                        if ( ( modeByte & gnsFragmentFlag ) != 0 ) {
                            if ( message->m_cbSize >= static_cast<int>( gnsFragmentHeaderSize ) ) {
                                const SendMode mode = static_cast<SendMode>( modeByte & static_cast<uint8_t>( ~gnsFragmentFlag ) );
                                const uint32_t messageId = readU32( data + 2 );
                                const uint32_t totalSize = readU32( data + 6 );
                                const uint32_t offset = readU32( data + 10 );
                                const size_t chunkSize = static_cast<size_t>( message->m_cbSize ) - gnsFragmentHeaderSize;

                                const bool validHeader = messageId != 0 && totalSize > 0 && totalSize <= gnsMaxReassembledPayloadSize
                                                         && offset <= totalSize && chunkSize <= static_cast<size_t>( totalSize - offset );
                                if ( validHeader ) {
                                    auto key = std::make_pair( peer, messageId );
                                    auto assemblyIter = _fragments.find( key );
                                    if ( assemblyIter == _fragments.end() ) {
                                        FragmentAssembly assembly;
                                        assembly.channel = static_cast<Channel>( channelByte );
                                        assembly.mode = mode;
                                        assembly.totalSize = totalSize;
                                        assemblyIter = _fragments.emplace( key, std::move( assembly ) ).first;
                                    }

                                    FragmentAssembly & assembly = assemblyIter->second;
                                    if ( assembly.totalSize == totalSize && static_cast<uint8_t>( assembly.channel ) == channelByte
                                         && assembly.mode == mode ) {
                                        const auto chunkInsert = assembly.chunks.emplace( offset, std::vector<uint8_t>(
                                                                                                   data + gnsFragmentHeaderSize, data + message->m_cbSize ) );
                                        if ( chunkInsert.second ) {
                                            assembly.receivedBytes += chunkSize;
                                        }

                                        if ( assembly.receivedBytes == assembly.totalSize ) {
                                            std::vector<uint8_t> payload;
                                            payload.reserve( assembly.totalSize );
                                            bool contiguous = true;
                                            uint32_t expectedOffset = 0;
                                            for ( const auto & chunk : assembly.chunks ) {
                                                if ( chunk.first != expectedOffset ) {
                                                    contiguous = false;
                                                    break;
                                                }
                                                payload.insert( payload.end(), chunk.second.begin(), chunk.second.end() );
                                                expectedOffset += static_cast<uint32_t>( chunk.second.size() );
                                            }

                                            if ( contiguous && payload.size() == assembly.totalSize ) {
                                                Event event;
                                                event.type = Event::Type::MessageReceived;
                                                event.peer = peer;
                                                event.message.sender = peer;
                                                event.message.channel = assembly.channel;
                                                event.message.mode = assembly.mode;
                                                event.message.payload = std::move( payload );
                                                _events.push_back( std::move( event ) );
                                            }

                                            _fragments.erase( assemblyIter );
                                        }
                                    }
                                }
                            }
                        }
                        else {
                            Event event;
                            event.type = Event::Type::MessageReceived;
                            event.peer = peer;
                            event.message.sender = peer;
                            event.message.channel = static_cast<Channel>( channelByte );
                            event.message.mode = static_cast<SendMode>( modeByte );
                            event.message.payload.assign( data + gnsSingleHeaderSize, data + message->m_cbSize );
                            _events.push_back( std::move( event ) );
                        }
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

            const int flags = ( mode == SendMode::Unreliable ) ? k_nSteamNetworkingSend_UnreliableNoNagle : k_nSteamNetworkingSend_ReliableNoNagle;
            const auto sendWire = [&]( const std::vector<uint8_t> & data ) -> bool {
                return _interface->SendMessageToConnection( connection, data.data(), static_cast<uint32_t>( data.size() ), flags, nullptr ) == k_EResultOK;
            };

            if ( payload.size() <= gnsMaxSinglePayloadSize ) {
                std::vector<uint8_t> data;
                data.reserve( payload.size() + gnsSingleHeaderSize );
                data.push_back( static_cast<uint8_t>( channel ) );
                data.push_back( static_cast<uint8_t>( mode ) );
                data.insert( data.end(), payload.begin(), payload.end() );
                return sendWire( data );
            }

            if ( mode == SendMode::Unreliable || payload.size() > gnsMaxReassembledPayloadSize ) {
                return false;
            }

            uint32_t messageId = 0;
            {
                std::lock_guard<std::mutex> lock( _mutex );
                messageId = _nextFragmentId++;
                if ( _nextFragmentId == 0 ) {
                    _nextFragmentId = 1;
                }
            }
            if ( messageId == 0 ) {
                return false;
            }

            const uint32_t totalSize = static_cast<uint32_t>( payload.size() );
            for ( size_t offset = 0; offset < payload.size(); offset += gnsMaxFragmentChunkSize ) {
                const size_t chunkSize = std::min( gnsMaxFragmentChunkSize, payload.size() - offset );

                std::vector<uint8_t> data;
                data.reserve( gnsFragmentHeaderSize + chunkSize );
                data.push_back( static_cast<uint8_t>( channel ) );
                data.push_back( static_cast<uint8_t>( mode ) | gnsFragmentFlag );
                appendU32( data, messageId );
                appendU32( data, totalSize );
                appendU32( data, static_cast<uint32_t>( offset ) );
                data.insert( data.end(), payload.begin() + static_cast<std::ptrdiff_t>( offset ),
                             payload.begin() + static_cast<std::ptrdiff_t>( offset + chunkSize ) );

                if ( !sendWire( data ) ) {
                    return false;
                }
            }

            return true;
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
                for ( auto iter = _fragments.begin(); iter != _fragments.end(); ) {
                    if ( iter->first.first == peer ) {
                        iter = _fragments.erase( iter );
                    }
                    else {
                        ++iter;
                    }
                }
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
                    for ( auto iter = _fragments.begin(); iter != _fragments.end(); ) {
                        if ( iter->first.first == peer ) {
                            iter = _fragments.erase( iter );
                        }
                        else {
                            ++iter;
                        }
                    }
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

        struct FragmentAssembly
        {
            Channel channel{ Channel::Control };
            SendMode mode{ SendMode::ReliableOrdered };
            uint32_t totalSize{ 0 };
            size_t receivedBytes{ 0 };
            std::map<uint32_t, std::vector<uint8_t>> chunks;
        };

        ISteamNetworkingSockets * _interface{ nullptr };
        HSteamListenSocket _listenSocket{ k_HSteamListenSocket_Invalid };
        HSteamNetPollGroup _pollGroup{ k_HSteamNetPollGroup_Invalid };
        bool _gnsAcquired{ false };
        mutable std::mutex _mutex;
        std::set<PeerId> _connectedPeers;
        std::map<std::pair<PeerId, uint32_t>, FragmentAssembly> _fragments;
        uint32_t _nextFragmentId{ 1 };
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
