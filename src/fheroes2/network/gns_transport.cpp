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

#include "port_mapping.h"

#ifdef FHEROES2_WITH_GAMENETWORKINGSOCKETS

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined( _WIN32 )
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
// clang-format off
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
// clang-format on
#else
#include <cerrno>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <steam/isteamnetworkingutils.h>
#include <steam/steamnetworkingcustomsignaling.h>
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
#if defined( _WIN32 )
            bool winsockInitialized{ false };
#endif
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
#if defined( _WIN32 )
                WSADATA winsockData{};
                if ( WSAStartup( MAKEWORD( 2, 2 ), &winsockData ) != 0 ) {
                    return false;
                }
                state.winsockInitialized = true;
#endif
                // P2P rendezvous requires a non-localhost identity. Generate a
                // per-process random identity so peers do not all look like the
                // default localhost identity.
                std::random_device randomDevice;
                const uint64_t randomValue = ( static_cast<uint64_t>( randomDevice() ) << 32 ) ^ static_cast<uint64_t>( randomDevice() );
                char identityText[SteamNetworkingIdentity::k_cchMaxGenericString] = {};
                std::snprintf( identityText, sizeof( identityText ), "fh2-%016llx", static_cast<unsigned long long>( randomValue ) );
                SteamNetworkingIdentity identity;
                identity.Clear();
                identity.SetGenericString( identityText );

                SteamNetworkingErrMsg error;
                if ( !GameNetworkingSockets_Init( &identity, error ) ) {
#if defined( _WIN32 )
                    WSACleanup();
                    state.winsockInitialized = false;
#endif
                    return false;
                }

                state.initialized = true;
                if ( SteamNetworkingUtils() != nullptr ) {
                    // Open-source GameNetworkingSockets builds have no certificate
                    // authority. Value 2 disables authentication completely; value 1
                    // still attempts authentication and fails with "Need a cert authority".
                    SteamNetworkingUtils()->SetGlobalConfigValueInt32( k_ESteamNetworkingConfig_IP_AllowWithoutAuth, 2 );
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
#if defined( _WIN32 )
                    if ( state.winsockInitialized ) {
                        WSACleanup();
                        state.winsockInitialized = false;
                    }
#endif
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

    namespace
    {
#if defined( _WIN32 )
        using SocketHandle = SOCKET;
        using SocketLength = int;
        constexpr SocketHandle invalidSocketHandle = INVALID_SOCKET;
#else
        using SocketHandle = int;
        using SocketLength = socklen_t;
        constexpr SocketHandle invalidSocketHandle = -1;
#endif
        constexpr const char * relayDefaultUdpPort = "3478";
        constexpr size_t maxSignalingLineSize = 256U * 1024U;
        constexpr size_t maxSignalingReceiveBuffer = maxSignalingLineSize + 1024U;
        constexpr size_t maxPendingSignalingLines = 512;

        void closeSocketHandle( SocketHandle & socket )
        {
            if ( socket == invalidSocketHandle ) {
                return;
            }
#if defined( _WIN32 )
            closesocket( socket );
#else
            close( socket );
#endif
            socket = invalidSocketHandle;
        }

        bool setSocketNonBlocking( const SocketHandle socket )
        {
#if defined( _WIN32 )
            u_long mode = 1;
            return ioctlsocket( socket, FIONBIO, &mode ) == 0;
#else
            const int flags = fcntl( socket, F_GETFL, 0 );
            return flags >= 0 && fcntl( socket, F_SETFL, flags | O_NONBLOCK ) == 0;
#endif
        }

        bool socketWouldBlock()
        {
#if defined( _WIN32 )
            const int error = WSAGetLastError();
            return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS || error == WSAEALREADY;
#else
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS || errno == EALREADY;
#endif
        }

        bool socketInterrupted()
        {
#if defined( _WIN32 )
            return WSAGetLastError() == WSAEINTR;
#else
            return errno == EINTR;
#endif
        }

        bool socketWritable( const SocketHandle socket )
        {
            fd_set writeSet;
            fd_set exceptSet;
            FD_ZERO( &writeSet );
            FD_ZERO( &exceptSet );
            FD_SET( socket, &writeSet );
            FD_SET( socket, &exceptSet );
            timeval timeout{};
            const int result = select( static_cast<int>( socket ) + 1, nullptr, &writeSet, &exceptSet, &timeout );
            return result > 0 && ( FD_ISSET( socket, &writeSet ) != 0 || FD_ISSET( socket, &exceptSet ) != 0 );
        }

        std::string encodeHex( const void * data, const size_t size )
        {
            static const char digits[] = "0123456789abcdef";
            const uint8_t * bytes = static_cast<const uint8_t *>( data );
            std::string result;
            result.resize( size * 2 );
            for ( size_t i = 0; i < size; ++i ) {
                result[i * 2] = digits[bytes[i] >> 4];
                result[i * 2 + 1] = digits[bytes[i] & 0x0F];
            }
            return result;
        }

        int hexDigitValue( const char value )
        {
            if ( value >= '0' && value <= '9' ) {
                return value - '0';
            }
            if ( value >= 'a' && value <= 'f' ) {
                return value - 'a' + 10;
            }
            if ( value >= 'A' && value <= 'F' ) {
                return value - 'A' + 10;
            }
            return -1;
        }

        bool decodeHex( const std::string & text, std::vector<uint8_t> & output )
        {
            if ( text.empty() || text.size() % 2 != 0 || text.size() > maxSignalingLineSize ) {
                return false;
            }
            output.clear();
            output.reserve( text.size() / 2 );
            for ( size_t i = 0; i < text.size(); i += 2 ) {
                const int high = hexDigitValue( text[i] );
                const int low = hexDigitValue( text[i + 1] );
                if ( high < 0 || low < 0 ) {
                    output.clear();
                    return false;
                }
                output.push_back( static_cast<uint8_t>( ( high << 4 ) | low ) );
            }
            return true;
        }

        bool isValidSignalingName( const std::string & value )
        {
            if ( value.empty() || value.size() > 64 ) {
                return false;
            }
            for ( const char character : value ) {
                const bool valid = ( character >= 'a' && character <= 'z' ) || ( character >= 'A' && character <= 'Z' ) || ( character >= '0' && character <= '9' )
                                   || character == '_' || character == '-' || character == '.';
                if ( !valid ) {
                    return false;
                }
            }
            return true;
        }

        std::string formatHostPortForGns( const std::string & host, const char * port )
        {
            if ( host.find( ':' ) != std::string::npos && ( host.empty() || host.front() != '[' ) ) {
                return "[" + host + "]:" + port;
            }
            return host + ":" + port;
        }

        struct ReceivedRoomSignal
        {
            std::string from;
            std::vector<uint8_t> payload;
        };

        class SignalingCore final
        {
        public:
            SignalingCore( std::string room, char role )
                : _room( std::move( room ) )
                , _role( role )
            {
                if ( _role == 'H' ) {
                    _selfId = "host";
                }
                else {
                    std::random_device randomDevice;
                    const uint64_t value = ( static_cast<uint64_t>( randomDevice() ) << 32 ) ^ static_cast<uint64_t>( randomDevice() );
                    char buffer[32] = {};
                    std::snprintf( buffer, sizeof( buffer ), "c-%016llx", static_cast<unsigned long long>( value ) );
                    _selfId = buffer;
                }
                _serviceStatus.state = TransportServiceState::Connecting;
            }

            ~SignalingCore()
            {
                shutdown();
            }

            bool resolveServer( const std::string & serverAddress, const uint16_t serverPort )
            {
                if ( serverAddress.empty() || serverPort == 0 || !isValidSignalingName( _room ) ) {
                    return false;
                }
                const std::string portText = std::to_string( serverPort );
                addrinfo hints{};
                hints.ai_family = AF_UNSPEC;
                hints.ai_socktype = SOCK_STREAM;
                hints.ai_protocol = IPPROTO_TCP;
                addrinfo * result = nullptr;
                if ( getaddrinfo( serverAddress.c_str(), portText.c_str(), &hints, &result ) != 0 || result == nullptr ) {
                    return false;
                }

                // Prefer IPv4 when both families are available; the default
                // rendezvous server listens on IPv4 and dual-stack issues are
                // common on small VPS instances.
                const addrinfo * selected = nullptr;
                for ( const addrinfo * current = result; current != nullptr; current = current->ai_next ) {
                    if ( current->ai_family == AF_INET ) {
                        selected = current;
                        break;
                    }
                    if ( selected == nullptr ) {
                        selected = current;
                    }
                }
                if ( selected == nullptr || selected->ai_addrlen > sizeof( _serverAddress ) ) {
                    freeaddrinfo( result );
                    return false;
                }
                std::memcpy( &_serverAddress, selected->ai_addr, selected->ai_addrlen );
                _serverAddressLength = static_cast<SocketLength>( selected->ai_addrlen );
                freeaddrinfo( result );
                return true;
            }

            TransportServiceStatus serviceStatus() const
            {
                std::lock_guard<std::mutex> lock( _mutex );
                return _serviceStatus;
            }

            void queueSignal( const std::string & destination, const void * data, const int size )
            {
                if ( size < 0 || ( size > 0 && data == nullptr ) || !isValidSignalingName( destination ) ) {
                    return;
                }
                if ( static_cast<size_t>( size ) > maxSignalingLineSize / 2 ) {
                    return;
                }
                const std::string line = "SIGNAL " + destination + " " + encodeHex( data, static_cast<size_t>( size ) ) + "\n";
                std::lock_guard<std::mutex> lock( _mutex );
                if ( _closed ) {
                    return;
                }
                if ( _pendingLines.size() >= maxPendingSignalingLines ) {
                    _pendingLines.erase( _pendingLines.begin() );
                }
                _pendingLines.push_back( line );
            }

            std::vector<ReceivedRoomSignal> poll()
            {
                std::vector<ReceivedRoomSignal> signals;
                std::lock_guard<std::mutex> lock( _mutex );
                if ( _closed ) {
                    return signals;
                }

                const auto now = std::chrono::steady_clock::now();
                if ( _socket == invalidSocketHandle ) {
                    if ( now < _nextReconnect ) {
                        return signals;
                    }
                    if ( !startConnect( now ) ) {
                        return signals;
                    }
                }

                if ( _connecting ) {
                    if ( now - _connectStart > std::chrono::seconds( 10 ) ) {
                        closeConnection( now, "Connection to rendezvous server timed out." );
                        return signals;
                    }
                    if ( !socketWritable( _socket ) ) {
                        return signals;
                    }
                    int socketError = 0;
                    SocketLength errorLength = sizeof( socketError );
                    if ( getsockopt( _socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>( &socketError ), &errorLength ) != 0 || socketError != 0 ) {
                        closeConnection( now, "Unable to connect to rendezvous server." );
                        return signals;
                    }
                    _connecting = false;
                    _connected = true;
                    _serviceStatus.state = TransportServiceState::Connected;
                    _serviceStatus.message.clear();
                    _sendBuffer += "HELLO " + _room + " " + std::string( 1, _role ) + " " + _selfId + "\n";
                }

                if ( _connected ) {
                    for ( const std::string & line : _pendingLines ) {
                        _sendBuffer += line;
                    }
                    _pendingLines.clear();

                    while ( !_sendBuffer.empty() ) {
#if defined( MSG_NOSIGNAL )
                        const int sendFlags = MSG_NOSIGNAL;
#else
                        const int sendFlags = 0;
#endif
                        const int sent = static_cast<int>( ::send( _socket, _sendBuffer.data(), static_cast<int>( _sendBuffer.size() ), sendFlags ) );
                        if ( sent > 0 ) {
                            _sendBuffer.erase( 0, static_cast<size_t>( sent ) );
                            continue;
                        }
                        if ( sent < 0 && socketInterrupted() ) {
                            continue;
                        }
                        if ( sent < 0 && socketWouldBlock() ) {
                            break;
                        }
                        closeConnection( now, "Connection to rendezvous server failed." );
                        break;
                    }
                }

                if ( _connected ) {
                    char buffer[4096];
                    while ( true ) {
                        const int received = static_cast<int>( ::recv( _socket, buffer, static_cast<int>( sizeof( buffer ) ), 0 ) );
                        if ( received > 0 ) {
                            _recvBuffer.append( buffer, static_cast<size_t>( received ) );
                            if ( _recvBuffer.size() > maxSignalingReceiveBuffer ) {
                                closeConnection( now, "Rendezvous server sent an invalid response." );
                                break;
                            }
                            continue;
                        }
                        if ( received == 0 ) {
                            closeConnection( now, "Rendezvous server closed the connection." );
                            break;
                        }
                        if ( socketInterrupted() ) {
                            continue;
                        }
                        if ( socketWouldBlock() ) {
                            break;
                        }
                        closeConnection( now, "Connection to rendezvous server failed." );
                        break;
                    }
                }

                if ( _connected ) {
                    size_t newlinePos = _recvBuffer.find( '\n' );
                    while ( newlinePos != std::string::npos ) {
                        std::string line = _recvBuffer.substr( 0, newlinePos );
                        _recvBuffer.erase( 0, newlinePos + 1 );
                        if ( !line.empty() && line.back() == '\r' ) {
                            line.pop_back();
                        }
                        const size_t firstSpace = line.find( ' ' );
                        if ( firstSpace != std::string::npos && line.compare( 0, firstSpace, "SIGNAL" ) == 0 ) {
                            const size_t secondSpace = line.find( ' ', firstSpace + 1 );
                            if ( secondSpace != std::string::npos ) {
                                ReceivedRoomSignal signal;
                                signal.from = line.substr( firstSpace + 1, secondSpace - firstSpace - 1 );
                                const std::string payloadText = line.substr( secondSpace + 1 );
                                if ( isValidSignalingName( signal.from ) && decodeHex( payloadText, signal.payload ) ) {
                                    signals.push_back( std::move( signal ) );
                                }
                            }
                        }
                        newlinePos = _recvBuffer.find( '\n' );
                    }
                }

                return signals;
            }

            void shutdown()
            {
                std::lock_guard<std::mutex> lock( _mutex );
                _closed = true;
                closeSocketHandle( _socket );
                _connected = false;
                _connecting = false;
                _pendingLines.clear();
                _sendBuffer.clear();
                _recvBuffer.clear();
            }

        private:
            bool startConnect( const std::chrono::steady_clock::time_point now )
            {
                if ( _serviceStatus.state != TransportServiceState::Failed ) {
                    _serviceStatus.state = TransportServiceState::Connecting;
                    _serviceStatus.message.clear();
                }
                SocketHandle socket = ::socket( _serverAddress.ss_family, SOCK_STREAM, IPPROTO_TCP );
                if ( socket == invalidSocketHandle ) {
                    _serviceStatus.state = TransportServiceState::Failed;
                    _serviceStatus.message = "Unable to create rendezvous connection.";
                    _nextReconnect = now + std::chrono::seconds( 2 );
                    return false;
                }
#if defined( SO_NOSIGPIPE )
                int noSigPipe = 1;
                setsockopt( socket, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof( noSigPipe ) );
#endif
                if ( !setSocketNonBlocking( socket ) ) {
                    closeSocketHandle( socket );
                    _serviceStatus.state = TransportServiceState::Failed;
                    _serviceStatus.message = "Unable to configure rendezvous connection.";
                    _nextReconnect = now + std::chrono::seconds( 2 );
                    return false;
                }

                _socket = socket;
                _connectStart = now;
                _recvBuffer.clear();
                _sendBuffer.clear();
                const int result = ::connect( _socket, reinterpret_cast<const sockaddr *>( &_serverAddress ), _serverAddressLength );
                if ( result == 0 ) {
                    _connecting = false;
                    _connected = true;
                    _serviceStatus.state = TransportServiceState::Connected;
                    _serviceStatus.message.clear();
                    _sendBuffer += "HELLO " + _room + " " + std::string( 1, _role ) + " " + _selfId + "\n";
                    return true;
                }
                if ( socketWouldBlock() ) {
                    _connecting = true;
                    _connected = false;
                    return true;
                }
                closeSocketHandle( _socket );
                _connecting = false;
                _connected = false;
                _serviceStatus.state = TransportServiceState::Failed;
                _serviceStatus.message = "Unable to connect to rendezvous server.";
                _nextReconnect = now + std::chrono::seconds( 2 );
                return false;
            }

            void closeConnection( const std::chrono::steady_clock::time_point now, const char * message )
            {
                closeSocketHandle( _socket );
                _connected = false;
                _connecting = false;
                _sendBuffer.clear();
                _recvBuffer.clear();
                _serviceStatus.state = TransportServiceState::Failed;
                _serviceStatus.message = message != nullptr ? message : "Rendezvous server connection failed.";
                _nextReconnect = now + std::chrono::seconds( 2 );
            }

            mutable std::mutex _mutex;
            std::string _room;
            char _role{ 'C' };
            std::string _selfId;
            sockaddr_storage _serverAddress{};
            SocketLength _serverAddressLength{ 0 };
            SocketHandle _socket{ invalidSocketHandle };
            bool _connecting{ false };
            bool _connected{ false };
            bool _closed{ false };
            std::chrono::steady_clock::time_point _connectStart{};
            std::chrono::steady_clock::time_point _nextReconnect{};
            std::string _sendBuffer;
            std::string _recvBuffer;
            std::vector<std::string> _pendingLines;
            TransportServiceStatus _serviceStatus;
        };

        class RoomConnectionSignaling final : public ISteamNetworkingConnectionSignaling
        {
        public:
            RoomConnectionSignaling( std::shared_ptr<SignalingCore> signaling, std::string destination )
                : _signaling( std::move( signaling ) )
                , _destination( std::move( destination ) )
            {}

            bool SendSignal( HSteamNetConnection /* connection */, const SteamNetConnectionInfo_t & /* info */, const void * msg, const int size ) override
            {
                if ( _signaling ) {
                    _signaling->queueSignal( _destination, msg, size );
                }
                return true;
            }

            void Release() override
            {
                delete this;
            }

        private:
            std::shared_ptr<SignalingCore> _signaling;
            std::string _destination;
        };

        class RoomSignalContext final : public ISteamNetworkingSignalingRecvContext
        {
        public:
            RoomSignalContext( std::shared_ptr<SignalingCore> signaling, std::string sourceId )
                : _signaling( std::move( signaling ) )
                , _sourceId( std::move( sourceId ) )
            {}

            ISteamNetworkingConnectionSignaling * OnConnectRequest( HSteamNetConnection /* connection */, const SteamNetworkingIdentity & /* identity */,
                                                                    int /* localVirtualPort */ ) override
            {
                return new RoomConnectionSignaling( _signaling, _sourceId );
            }

            void SendRejectionSignal( const SteamNetworkingIdentity & /* identity */, const void * msg, const int size ) override
            {
                if ( _signaling ) {
                    _signaling->queueSignal( _sourceId, msg, size );
                }
            }

        private:
            std::shared_ptr<SignalingCore> _signaling;
            std::string _sourceId;
        };

        bool configureP2PTraversal( const Endpoint & endpoint )
        {
            ISteamNetworkingUtils * utils = SteamNetworkingUtils();
            if ( utils == nullptr ) {
                return false;
            }

            const std::string defaultUdpServer = formatHostPortForGns( endpoint.address, relayDefaultUdpPort );
            const std::string stunServers = endpoint.stunServers.empty() ? defaultUdpServer : endpoint.stunServers;
            const std::string turnServers = endpoint.turnServers.empty() ? defaultUdpServer : endpoint.turnServers;

            utils->SetGlobalConfigValueString( k_ESteamNetworkingConfig_P2P_STUN_ServerList, stunServers.c_str() );
            utils->SetGlobalConfigValueString( k_ESteamNetworkingConfig_P2P_TURN_ServerList, turnServers.c_str() );
            utils->SetGlobalConfigValueString( k_ESteamNetworkingConfig_P2P_TURN_UserList, endpoint.turnUser.c_str() );
            utils->SetGlobalConfigValueString( k_ESteamNetworkingConfig_P2P_TURN_PassList, endpoint.turnPassword.c_str() );
            const int32_t iceTransports
                = endpoint.relayOnly ? k_nSteamNetworkingConfig_P2P_Transport_ICE_Enable_Relay : k_nSteamNetworkingConfig_P2P_Transport_ICE_Enable_All;
            utils->SetGlobalConfigValueInt32( k_ESteamNetworkingConfig_P2P_Transport_ICE_Enable, iceTransports );
            return true;
        }

        std::string describeGnsConnectionFailure( const SteamNetConnectionInfo_t & info )
        {
            switch ( info.m_eEndReason ) {
            case k_ESteamNetConnectionEnd_Local_OfflineMode:
                return "Network is offline.";
            case k_ESteamNetConnectionEnd_Local_P2P_ICE_NoPublicAddresses:
            case k_ESteamNetConnectionEnd_Remote_P2P_ICE_NoPublicAddresses:
                return "NAT traversal failed: public address could not be determined.";
            case k_ESteamNetConnectionEnd_Remote_Timeout:
            case k_ESteamNetConnectionEnd_Misc_Timeout:
                return "Connection timed out.";
            case k_ESteamNetConnectionEnd_Remote_BadCrypt:
            case k_ESteamNetConnectionEnd_Remote_BadCert:
                return "Connection encryption handshake failed.";
            case k_ESteamNetConnectionEnd_Remote_BadProtocolVersion:
                return "Network protocol version mismatch.";
            case k_ESteamNetConnectionEnd_Misc_P2P_Rendezvous:
                return "P2P rendezvous failed.";
            case k_ESteamNetConnectionEnd_Misc_P2P_NAT_Firewall:
                return "NAT traversal failed: firewall or router blocked the connection.";
            case k_ESteamNetConnectionEnd_App_Generic:
            case k_ESteamNetConnectionEnd_AppException_Generic:
                return "Connection closed by peer.";
            default:
                if ( info.m_szEndDebug[0] != '\0' ) {
                    return info.m_szEndDebug;
                }
                if ( info.m_eState == k_ESteamNetworkingConnectionState_ClosedByPeer ) {
                    return "Connection closed by host.";
                }
                return "Connection failed.";
            }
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

            if ( !endpoint.room.empty() ) {
                if ( !ensurePollGroup() || !configureP2PTraversal( endpoint ) ) {
                    return false;
                }

                auto signaling = std::make_shared<SignalingCore>( endpoint.room, 'H' );
                if ( !signaling->resolveServer( endpoint.address, endpoint.port ) ) {
                    return false;
                }

                const HSteamListenSocket listenSocket = _interface->CreateListenSocketP2P( 1, 0, nullptr );
                if ( listenSocket == k_HSteamListenSocket_Invalid ) {
                    return false;
                }

                _listenSocket = listenSocket;
                _signaling = std::move( signaling );
                {
                    GnsState & state = gnsState();
                    std::lock_guard<std::mutex> lock( state.mutex );
                    state.listeners[_listenSocket] = this;
                }
                return true;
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

            if ( endpoint.enablePortMapping && ( endpoint.address.empty() || endpoint.address == "*" || endpoint.address == "0.0.0.0" ) ) {
                _portMapper.mapUdpPort( endpoint.port );
            }
            return true;
        }

        bool connect( const Endpoint & endpoint ) override
        {
            if ( !ensureInitialized() ) {
                return false;
            }

            if ( !endpoint.room.empty() ) {
                if ( !ensurePollGroup() || !configureP2PTraversal( endpoint ) ) {
                    return false;
                }

                auto signaling = std::make_shared<SignalingCore>( endpoint.room, 'C' );
                if ( !signaling->resolveServer( endpoint.address, endpoint.port ) ) {
                    return false;
                }

                RoomConnectionSignaling * connectionSignaling = new RoomConnectionSignaling( signaling, "host" );
                const HSteamNetConnection connection = _interface->ConnectP2PCustomSignaling( connectionSignaling, nullptr, 1, 0, nullptr );
                if ( connection == k_HSteamNetConnection_Invalid ) {
                    return false;
                }

                _signaling = std::move( signaling );
                {
                    GnsState & state = gnsState();
                    std::lock_guard<std::mutex> lock( state.mutex );
                    state.connections[connection] = this;
                }
                {
                    std::lock_guard<std::mutex> lock( _mutex );
                    _pendingConnections.insert( static_cast<PeerId>( connection ) );
                }
                return true;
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
            {
                std::lock_guard<std::mutex> lock( _mutex );
                _pendingConnections.insert( static_cast<PeerId>( connection ) );
            }
            return true;
        }

        void shutdown() override
        {
            _portMapper.unmap();

            if ( _interface == nullptr ) {
                if ( _signaling ) {
                    _signaling->shutdown();
                    _signaling.reset();
                }
                return;
            }

            std::vector<HSteamNetConnection> connections;
            {
                std::lock_guard<std::mutex> lock( _mutex );
                connections.assign( _connectedPeers.begin(), _connectedPeers.end() );
                _connectedPeers.clear();
                _pendingConnections.clear();
                _deferredPeerEvents.clear();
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
            const auto startTime = std::chrono::steady_clock::now();
            const auto deadline = startTime + std::chrono::milliseconds( 2000 );
            const auto minimumLingerDeadline = startTime + std::chrono::milliseconds( 50 );
            while ( !connections.empty() && std::chrono::steady_clock::now() < deadline ) {
                if ( _signaling ) {
                    dispatchSignalingSignals();
                }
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
                if ( !hasPendingData && std::chrono::steady_clock::now() >= minimumLingerDeadline ) {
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

            closePendingConnections();

            if ( _signaling ) {
                _signaling->shutdown();
                _signaling.reset();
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

            if ( _signaling ) {
                dispatchSignalingSignals();
            }
            // Accepting an incoming connection can enqueue its Connected
            // callback for the next pump. Process callbacks again before
            // draining messages so a peer is never seen sending application
            // data before its Connected event.
            _interface->RunCallbacks();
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
                const auto queueMessageEvent = [this]( const PeerId peer, Event event ) {
                    if ( _connectedPeers.find( peer ) == _connectedPeers.end() ) {
                        _deferredPeerEvents[peer].push_back( std::move( event ) );
                    }
                    else {
                        _events.push_back( std::move( event ) );
                    }
                };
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
                                                queueMessageEvent( peer, std::move( event ) );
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
                            queueMessageEvent( peer, std::move( event ) );
                        }
                    }

                    message->Release();
                }
            }

            closePendingConnections();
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
                _pendingConnections.erase( peer );
                _deferredPeerEvents.erase( peer );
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

        ConnectionDiagnostics connectionDiagnostics( const PeerId peer ) const override
        {
            ConnectionDiagnostics diagnostics;
            if ( _interface == nullptr || peer == INVALID_PEER_ID ) {
                return diagnostics;
            }

            SteamNetConnectionInfo_t info{};
            if ( !_interface->GetConnectionInfo( static_cast<HSteamNetConnection>( peer ), &info ) ) {
                return diagnostics;
            }
            if ( ( info.m_nFlags & k_nSteamNetworkConnectionInfoFlags_Relayed ) != 0 ) {
                diagnostics.path = ConnectionPath::Relayed;
                return diagnostics;
            }
            if ( info.m_eState == k_ESteamNetworkingConnectionState_Connected ) {
                diagnostics.path = ConnectionPath::Direct;
                if ( info.m_addrRemote.m_port != 0 ) {
                    char addressBuffer[SteamNetworkingIPAddr::k_cchMaxString] = {};
                    info.m_addrRemote.ToString( addressBuffer, sizeof( addressBuffer ), true );
                    diagnostics.remoteAddress = addressBuffer;
                }
            }
            return diagnostics;
        }

        TransportServiceStatus serviceStatus() const override
        {
            if ( _signaling ) {
                return _signaling->serviceStatus();
            }
            return {};
        }

        PortMappingResult portMappingResult() const override
        {
            return _portMapper.result();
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
                _pendingConnections.erase( peer );
                if ( _connectedPeers.insert( peer ).second ) {
                    Event event;
                    event.type = Event::Type::Connected;
                    event.peer = peer;
                    _events.push_back( std::move( event ) );
                    const auto deferredIter = _deferredPeerEvents.find( peer );
                    if ( deferredIter != _deferredPeerEvents.end() ) {
                        for ( Event & deferredEvent : deferredIter->second ) {
                            _events.push_back( std::move( deferredEvent ) );
                        }
                        _deferredPeerEvents.erase( deferredIter );
                    }
                }
                break;
            }
            case k_ESteamNetworkingConnectionState_ClosedByPeer:
            case k_ESteamNetworkingConnectionState_ProblemDetectedLocally: {
                std::string failureText = describeGnsConnectionFailure( info.m_info );
                if ( _signaling ) {
                    const TransportServiceStatus service = _signaling->serviceStatus();
                    if ( service.state == TransportServiceState::Failed && !service.message.empty() ) {
                        failureText = service.message;
                    }
                }
                bool wasConnected = false;
                bool wasPending = false;
                {
                    std::lock_guard<std::mutex> lock( _mutex );
                    wasConnected = _connectedPeers.erase( peer ) > 0;
                    wasPending = _pendingConnections.erase( peer ) > 0;
                    _deferredPeerEvents.erase( peer );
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
                        event.text = failureText;
                        _events.push_back( std::move( event ) );
                    }
                    else if ( wasPending ) {
                        Event event;
                        event.type = Event::Type::ConnectionFailed;
                        event.peer = peer;
                        event.reason = info.m_info.m_eEndReason;
                        event.text = std::move( failureText );
                        _events.push_back( std::move( event ) );
                    }
                }

                {
                    GnsState & state = gnsState();
                    std::lock_guard<std::mutex> lock( state.mutex );
                    state.connections.erase( connection );
                }

                {
                    std::lock_guard<std::mutex> lock( _mutex );
                    _pendingCloseConnections.insert( connection );
                }
                break;
            }
            default:
                break;
            }
        }

    private:
        void closePendingConnections()
        {
            if ( _interface == nullptr ) {
                return;
            }

            std::vector<HSteamNetConnection> connections;
            {
                std::lock_guard<std::mutex> lock( _mutex );
                connections.assign( _pendingCloseConnections.begin(), _pendingCloseConnections.end() );
                _pendingCloseConnections.clear();
            }
            for ( const HSteamNetConnection connection : connections ) {
                _interface->CloseConnection( connection, 0, nullptr, false );
            }
        }

        void dispatchSignalingSignals()
        {
            if ( !_signaling || _interface == nullptr ) {
                return;
            }

            const std::vector<ReceivedRoomSignal> signals = _signaling->poll();
            for ( const ReceivedRoomSignal & signal : signals ) {
                if ( signal.payload.empty() ) {
                    continue;
                }
                RoomSignalContext context( _signaling, signal.from );
                _interface->ReceivedP2PCustomSignal( signal.payload.data(), static_cast<int>( signal.payload.size() ), &context );
            }
        }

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
        std::shared_ptr<SignalingCore> _signaling;
        PortMapper _portMapper;
        HSteamListenSocket _listenSocket{ k_HSteamListenSocket_Invalid };
        HSteamNetPollGroup _pollGroup{ k_HSteamNetPollGroup_Invalid };
        bool _gnsAcquired{ false };
        mutable std::mutex _mutex;
        std::set<PeerId> _connectedPeers;
        std::set<PeerId> _pendingConnections;
        std::set<HSteamNetConnection> _pendingCloseConnections;
        std::map<PeerId, std::vector<Event>> _deferredPeerEvents;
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
