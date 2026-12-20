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

#include "port_mapping.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined( _WIN32 )
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
// clang-format off
// Include windows.h first (WIN32_LEAN_AND_MEAN prevents the legacy winsock.h
// include) so SDK types/macros such as ULONG and C_ASSERT are defined before
// ws2tcpip.h and iphlpapi.h/ipifcons.h are parsed.
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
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

#if defined( __linux__ )
#include <fstream>
#include <sstream>
#endif

#include "system.h"

namespace Network
{
    namespace
    {
        using Clock = std::chrono::steady_clock;

#if defined( _WIN32 )
        using SocketHandle = SOCKET;
        using SocketLength = int;
        constexpr SocketHandle invalidSocketHandle = INVALID_SOCKET;
#else
        using SocketHandle = int;
        using SocketLength = socklen_t;
        constexpr SocketHandle invalidSocketHandle = -1;
#endif

        constexpr uint16_t ssdpPort = 1900;
        constexpr const char * ssdpMulticastAddress = "239.255.255.250";
        constexpr uint16_t natPmpDefaultPort = 5351;
        constexpr uint32_t natPmpMappingLifetimeSeconds = 24U * 60U * 60U;
        constexpr size_t maxHttpResponseSize = 512U * 1024U;

#if defined( _WIN32 )
        struct WinsockRuntime
        {
            WinsockRuntime()
            {
                WSADATA data{};
                WSAStartup( MAKEWORD( 2, 2 ), &data );
            }

            ~WinsockRuntime()
            {
                WSACleanup();
            }
        };

        void ensureSocketRuntime()
        {
            static WinsockRuntime runtime;
            (void)runtime;
        }
#else
        void ensureSocketRuntime() {}
#endif

        void closeSocket( SocketHandle & socket )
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

        bool setNonBlocking( const SocketHandle socket )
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

        bool waitSocket( const SocketHandle socket, const bool forWrite, const Clock::time_point deadline )
        {
            while ( Clock::now() < deadline ) {
                const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>( deadline - Clock::now() );
                if ( remaining.count() <= 0 ) {
                    return false;
                }
                timeval timeout{};
                timeout.tv_sec = static_cast<long>( remaining.count() / 1000000 );
                timeout.tv_usec = static_cast<long>( remaining.count() % 1000000 );

                fd_set readSet;
                fd_set writeSet;
                fd_set exceptSet;
                FD_ZERO( &readSet );
                FD_ZERO( &writeSet );
                FD_ZERO( &exceptSet );
                if ( forWrite ) {
                    FD_SET( socket, &writeSet );
                }
                else {
                    FD_SET( socket, &readSet );
                }
                FD_SET( socket, &exceptSet );

                const int result = select( static_cast<int>( socket ) + 1, forWrite ? nullptr : &readSet, forWrite ? &writeSet : nullptr, &exceptSet, &timeout );
                if ( result > 0 ) {
                    return true;
                }
                if ( result == 0 ) {
                    return false;
                }
                if ( socketInterrupted() ) {
                    continue;
                }
                return false;
            }
            return false;
        }

        std::string trim( const std::string_view input )
        {
            size_t start = 0;
            while ( start < input.size() && ( input[start] == ' ' || input[start] == '\t' || input[start] == '\r' || input[start] == '\n' ) ) {
                ++start;
            }
            size_t end = input.size();
            while ( end > start && ( input[end - 1] == ' ' || input[end - 1] == '\t' || input[end - 1] == '\r' || input[end - 1] == '\n' ) ) {
                --end;
            }
            return std::string( input.substr( start, end - start ) );
        }

        std::string toLower( std::string value )
        {
            for ( char & character : value ) {
                if ( character >= 'A' && character <= 'Z' ) {
                    character = static_cast<char>( character - 'A' + 'a' );
                }
            }
            return value;
        }

        bool startsWithIgnoreCase( const std::string_view value, const std::string_view prefix )
        {
            if ( value.size() < prefix.size() ) {
                return false;
            }
            for ( size_t i = 0; i < prefix.size(); ++i ) {
                char left = value[i];
                char right = prefix[i];
                if ( left >= 'A' && left <= 'Z' ) {
                    left = static_cast<char>( left - 'A' + 'a' );
                }
                if ( right >= 'A' && right <= 'Z' ) {
                    right = static_cast<char>( right - 'A' + 'a' );
                }
                if ( left != right ) {
                    return false;
                }
            }
            return true;
        }

        void appendU16( std::vector<uint8_t> & buffer, const uint16_t value )
        {
            buffer.push_back( static_cast<uint8_t>( ( value >> 8 ) & 0xFF ) );
            buffer.push_back( static_cast<uint8_t>( value & 0xFF ) );
        }

        void appendU32( std::vector<uint8_t> & buffer, const uint32_t value )
        {
            buffer.push_back( static_cast<uint8_t>( ( value >> 24 ) & 0xFF ) );
            buffer.push_back( static_cast<uint8_t>( ( value >> 16 ) & 0xFF ) );
            buffer.push_back( static_cast<uint8_t>( ( value >> 8 ) & 0xFF ) );
            buffer.push_back( static_cast<uint8_t>( value & 0xFF ) );
        }

        uint16_t readU16( const uint8_t * data )
        {
            return static_cast<uint16_t>( ( static_cast<uint16_t>( data[0] ) << 8 ) | static_cast<uint16_t>( data[1] ) );
        }

        uint32_t readU32( const uint8_t * data )
        {
            return ( static_cast<uint32_t>( data[0] ) << 24 ) | ( static_cast<uint32_t>( data[1] ) << 16 ) | ( static_cast<uint32_t>( data[2] ) << 8 )
                   | static_cast<uint32_t>( data[3] );
        }

        struct ParsedHttpUrl
        {
            std::string host;
            uint16_t port{ 80 };
            std::string path{ "/" };
        };

        bool parseHttpUrl( const std::string & url, ParsedHttpUrl & parsed )
        {
            if ( !startsWithIgnoreCase( url, "http://" ) ) {
                return false;
            }
            const size_t authorityStart = 7;
            const size_t pathStart = url.find_first_of( "/?", authorityStart );
            const std::string authority = url.substr( authorityStart, pathStart == std::string::npos ? std::string::npos : pathStart - authorityStart );
            if ( authority.empty() ) {
                return false;
            }

            parsed = {};
            if ( authority.front() == '[' ) {
                const size_t closing = authority.find( ']' );
                if ( closing == std::string::npos || closing <= 1 ) {
                    return false;
                }
                parsed.host = authority.substr( 1, closing - 1 );
                if ( closing + 1 < authority.size() ) {
                    if ( authority[closing + 1] != ':' ) {
                        return false;
                    }
                    char * end = nullptr;
                    const long value = std::strtol( authority.c_str() + closing + 2, &end, 10 );
                    if ( end == authority.c_str() + closing + 2 || *end != '\0' || value <= 0 || value > 65535 ) {
                        return false;
                    }
                    parsed.port = static_cast<uint16_t>( value );
                }
            }
            else {
                const size_t colon = authority.find( ':' );
                if ( colon != std::string::npos ) {
                    if ( authority.find( ':', colon + 1 ) != std::string::npos ) {
                        return false;
                    }
                    parsed.host = authority.substr( 0, colon );
                    char * end = nullptr;
                    const long value = std::strtol( authority.c_str() + colon + 1, &end, 10 );
                    if ( end == authority.c_str() + colon + 1 || *end != '\0' || value <= 0 || value > 65535 ) {
                        return false;
                    }
                    parsed.port = static_cast<uint16_t>( value );
                }
                else {
                    parsed.host = authority;
                }
            }
            if ( parsed.host.empty() ) {
                return false;
            }
            if ( pathStart != std::string::npos ) {
                parsed.path = url.substr( pathStart );
                if ( parsed.path.empty() || parsed.path.front() != '/' ) {
                    parsed.path = "/" + parsed.path;
                }
            }
            return true;
        }

        bool resolveIPv4( const std::string & host, const uint16_t port, sockaddr_in & address )
        {
            const std::string portText = std::to_string( port );
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo * result = nullptr;
            if ( getaddrinfo( host.c_str(), portText.c_str(), &hints, &result ) != 0 || result == nullptr ) {
                return false;
            }
            bool resolved = false;
            for ( const addrinfo * current = result; current != nullptr; current = current->ai_next ) {
                if ( current->ai_family == AF_INET && current->ai_addr != nullptr && current->ai_addrlen >= sizeof( sockaddr_in ) ) {
                    std::memcpy( &address, current->ai_addr, sizeof( sockaddr_in ) );
                    resolved = true;
                    break;
                }
            }
            freeaddrinfo( result );
            return resolved;
        }

        std::string ipv4ToString( const sockaddr_in & address )
        {
            char buffer[INET_ADDRSTRLEN] = {};
            if ( inet_ntop( AF_INET, &address.sin_addr, buffer, sizeof( buffer ) ) == nullptr ) {
                return {};
            }
            return buffer;
        }

        std::string localIPv4ForRemote( const sockaddr_in & remote )
        {
            ensureSocketRuntime();
            SocketHandle socket = ::socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
            if ( socket == invalidSocketHandle ) {
                return {};
            }
            if ( ::connect( socket, reinterpret_cast<const sockaddr *>( &remote ), sizeof( remote ) ) != 0 ) {
                closeSocket( socket );
                return {};
            }
            sockaddr_in local{};
            SocketLength localLength = sizeof( local );
            std::string result;
            if ( getsockname( socket, reinterpret_cast<sockaddr *>( &local ), &localLength ) == 0 && local.sin_family == AF_INET ) {
                result = ipv4ToString( local );
            }
            closeSocket( socket );
            return result;
        }

        std::string defaultLocalIPv4( const sockaddr_in & remote )
        {
            const std::string local = localIPv4ForRemote( remote );
            if ( !local.empty() && local != "0.0.0.0" && local != "127.0.0.1" ) {
                return local;
            }
            const std::vector<std::string> addresses = System::GetLocalIPv4Addresses();
            if ( !addresses.empty() ) {
                return addresses.front();
            }
            return local;
        }

        bool connectTcp( const sockaddr_in & address, const Clock::time_point deadline, SocketHandle & socket )
        {
            socket = ::socket( AF_INET, SOCK_STREAM, IPPROTO_TCP );
            if ( socket == invalidSocketHandle ) {
                return false;
            }
#if defined( SO_NOSIGPIPE )
            int noSigPipe = 1;
            setsockopt( socket, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof( noSigPipe ) );
#endif
            if ( !setNonBlocking( socket ) ) {
                closeSocket( socket );
                return false;
            }
            const int result = ::connect( socket, reinterpret_cast<const sockaddr *>( &address ), sizeof( address ) );
            if ( result == 0 ) {
                return true;
            }
            if ( !socketWouldBlock() ) {
                closeSocket( socket );
                return false;
            }
            if ( !waitSocket( socket, true, deadline ) ) {
                closeSocket( socket );
                return false;
            }
            int error = 0;
            SocketLength errorLength = sizeof( error );
            if ( getsockopt( socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>( &error ), &errorLength ) != 0 || error != 0 ) {
                closeSocket( socket );
                return false;
            }
            return true;
        }

        bool sendAll( const SocketHandle socket, const std::string & data, const Clock::time_point deadline )
        {
            size_t sentTotal = 0;
            while ( sentTotal < data.size() ) {
#if defined( MSG_NOSIGNAL )
                const int flags = MSG_NOSIGNAL;
#else
                const int flags = 0;
#endif
                const int sent = static_cast<int>( ::send( socket, data.data() + sentTotal, static_cast<int>( data.size() - sentTotal ), flags ) );
                if ( sent > 0 ) {
                    sentTotal += static_cast<size_t>( sent );
                    continue;
                }
                if ( sent < 0 && socketInterrupted() ) {
                    continue;
                }
                if ( sent < 0 && socketWouldBlock() ) {
                    if ( !waitSocket( socket, true, deadline ) ) {
                        return false;
                    }
                    continue;
                }
                return false;
            }
            return true;
        }

        struct HttpResponse
        {
            int statusCode{ 0 };
            std::string body;
        };

        bool parseHttpResponse( const std::string & data, HttpResponse & response, bool & needMore, bool & chunked, bool & hasContentLength, size_t & contentLength )
        {
            const size_t headerEnd = data.find( "\r\n\r\n" );
            if ( headerEnd == std::string::npos ) {
                needMore = true;
                return false;
            }
            const std::string headers = data.substr( 0, headerEnd );
            const size_t firstLineEnd = headers.find( "\r\n" );
            const std::string statusLine = headers.substr( 0, firstLineEnd );
            if ( statusLine.rfind( "HTTP/", 0 ) != 0 ) {
                return false;
            }
            const size_t firstSpace = statusLine.find( ' ' );
            if ( firstSpace == std::string::npos ) {
                return false;
            }
            char * end = nullptr;
            const long status = std::strtol( statusLine.c_str() + firstSpace + 1, &end, 10 );
            if ( end == statusLine.c_str() + firstSpace + 1 || status < 100 || status > 999 ) {
                return false;
            }
            response.statusCode = static_cast<int>( status );

            chunked = false;
            hasContentLength = false;
            contentLength = 0;
            size_t lineStart = firstLineEnd == std::string::npos ? headers.size() : firstLineEnd + 2;
            while ( lineStart < headers.size() ) {
                const size_t lineEnd = headers.find( "\r\n", lineStart );
                const std::string line = headers.substr( lineStart, lineEnd == std::string::npos ? std::string::npos : lineEnd - lineStart );
                const size_t colon = line.find( ':' );
                if ( colon != std::string::npos ) {
                    const std::string name = toLower( trim( line.substr( 0, colon ) ) );
                    const std::string value = trim( line.substr( colon + 1 ) );
                    if ( name == "content-length" ) {
                        char * lengthEnd = nullptr;
                        const long length = std::strtol( value.c_str(), &lengthEnd, 10 );
                        if ( lengthEnd != value.c_str() && *lengthEnd == '\0' && length >= 0 ) {
                            contentLength = static_cast<size_t>( length );
                            hasContentLength = true;
                        }
                    }
                    else if ( name == "transfer-encoding" && toLower( value ).find( "chunked" ) != std::string::npos ) {
                        chunked = true;
                    }
                }
                if ( lineEnd == std::string::npos ) {
                    break;
                }
                lineStart = lineEnd + 2;
            }

            const size_t bodyStart = headerEnd + 4;
            if ( chunked ) {
                const std::string encoded = data.substr( bodyStart );
                size_t offset = 0;
                std::string decoded;
                while ( true ) {
                    const size_t lineEnd = encoded.find( "\r\n", offset );
                    if ( lineEnd == std::string::npos ) {
                        needMore = true;
                        return false;
                    }
                    const std::string sizeText = encoded.substr( offset, lineEnd - offset );
                    char * chunkEnd = nullptr;
                    const unsigned long chunkSize = std::strtoul( sizeText.c_str(), &chunkEnd, 16 );
                    if ( chunkEnd == sizeText.c_str() ) {
                        return false;
                    }
                    offset = lineEnd + 2;
                    if ( chunkSize == 0 ) {
                        response.body = std::move( decoded );
                        needMore = false;
                        return true;
                    }
                    if ( offset + chunkSize + 2 > encoded.size() ) {
                        needMore = true;
                        return false;
                    }
                    decoded.append( encoded, offset, chunkSize );
                    offset += chunkSize + 2;
                }
            }
            if ( hasContentLength ) {
                if ( data.size() < bodyStart + contentLength ) {
                    needMore = true;
                    return false;
                }
                response.body = data.substr( bodyStart, contentLength );
                needMore = false;
                return true;
            }
            if ( data.size() > bodyStart ) {
                response.body = data.substr( bodyStart );
            }
            needMore = true;
            return false;
        }

        bool httpRequest( const std::string & method, const std::string & url, const std::vector<std::pair<std::string, std::string>> & extraHeaders,
                          const std::string & body, const Clock::time_point deadline, HttpResponse & response )
        {
            ParsedHttpUrl parsedUrl;
            if ( !parseHttpUrl( url, parsedUrl ) ) {
                return false;
            }
            sockaddr_in address{};
            if ( !resolveIPv4( parsedUrl.host, parsedUrl.port, address ) ) {
                return false;
            }
            SocketHandle socket = invalidSocketHandle;
            if ( !connectTcp( address, deadline, socket ) ) {
                return false;
            }

            std::string request = method + " " + parsedUrl.path + " HTTP/1.1\r\n";
            request += "Host: " + parsedUrl.host;
            if ( parsedUrl.port != 80 ) {
                request += ":" + std::to_string( parsedUrl.port );
            }
            request += "\r\nConnection: close\r\n";
            for ( const auto & [name, value] : extraHeaders ) {
                request += name + ": " + value + "\r\n";
            }
            if ( !body.empty() ) {
                request += "Content-Length: " + std::to_string( body.size() ) + "\r\n";
            }
            request += "\r\n";
            request += body;

            bool success = sendAll( socket, request, deadline );
            std::string received;
            bool parsedResponse = false;
            bool needMore = false;
            bool chunked = false;
            bool hasContentLength = false;
            size_t contentLength = 0;
            while ( success ) {
                if ( !received.empty() && !parsedResponse ) {
                    parsedResponse = parseHttpResponse( received, response, needMore, chunked, hasContentLength, contentLength );
                    if ( parsedResponse ) {
                        break;
                    }
                    if ( !needMore ) {
                        success = false;
                        break;
                    }
                }
                if ( Clock::now() >= deadline ) {
                    success = false;
                    break;
                }
                if ( !waitSocket( socket, false, deadline ) ) {
                    // If the response was already received without Content-Length,
                    // the connection closing is also handled below.
                    break;
                }
                char buffer[4096];
                const int bytes = static_cast<int>( ::recv( socket, buffer, static_cast<int>( sizeof( buffer ) ), 0 ) );
                if ( bytes > 0 ) {
                    received.append( buffer, static_cast<size_t>( bytes ) );
                    if ( received.size() > maxHttpResponseSize ) {
                        success = false;
                        break;
                    }
                    continue;
                }
                if ( bytes == 0 ) {
                    break;
                }
                if ( socketInterrupted() ) {
                    continue;
                }
                if ( socketWouldBlock() ) {
                    continue;
                }
                success = false;
                break;
            }
            closeSocket( socket );
            if ( !success ) {
                return false;
            }
            if ( !parsedResponse ) {
                parsedResponse = parseHttpResponse( received, response, needMore, chunked, hasContentLength, contentLength );
            }
            if ( !parsedResponse ) {
                if ( !needMore ) {
                    return false;
                }
                const size_t headerEnd = received.find( "\r\n\r\n" );
                if ( headerEnd == std::string::npos ) {
                    return false;
                }
                response.statusCode = 0;
                // The response ended without a complete body; only keep the
                // body when the headers were parseable.
                const std::string headers = received.substr( 0, headerEnd );
                const size_t firstLineEnd = headers.find( "\r\n" );
                const std::string statusLine = headers.substr( 0, firstLineEnd );
                const size_t firstSpace = statusLine.find( ' ' );
                if ( firstSpace == std::string::npos ) {
                    return false;
                }
                response.statusCode = static_cast<int>( std::strtol( statusLine.c_str() + firstSpace + 1, nullptr, 10 ) );
                response.body = received.substr( headerEnd + 4 );
            }
            return response.statusCode > 0;
        }

        std::string findHeaderValue( const std::string & response, const std::string & headerName )
        {
            const std::string lowerName = toLower( headerName );
            size_t offset = 0;
            while ( offset < response.size() ) {
                const size_t lineEnd = response.find( "\r\n", offset );
                if ( lineEnd == std::string::npos ) {
                    break;
                }
                const std::string line = response.substr( offset, lineEnd - offset );
                const size_t colon = line.find( ':' );
                if ( colon != std::string::npos && toLower( trim( line.substr( 0, colon ) ) ) == lowerName ) {
                    return trim( line.substr( colon + 1 ) );
                }
                if ( line.empty() ) {
                    break;
                }
                offset = lineEnd + 2;
            }
            return {};
        }

        std::string discoverUpnpLocation()
        {
            ensureSocketRuntime();
            const SocketHandle socket = ::socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
            if ( socket == invalidSocketHandle ) {
                return {};
            }
            if ( !setNonBlocking( socket ) ) {
                SocketHandle closeable = socket;
                closeSocket( closeable );
                return {};
            }

            sockaddr_in destination{};
            destination.sin_family = AF_INET;
            destination.sin_port = htons( ssdpPort );
            inet_pton( AF_INET, ssdpMulticastAddress, &destination.sin_addr );

            const std::string requestV1 = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\n"
                                          "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n\r\n";
            const std::string requestV2 = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\n"
                                          "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:2\r\n\r\n";
            const int sentV1 = static_cast<int>( ::sendto( socket, requestV1.data(), static_cast<int>( requestV1.size() ), 0,
                                                           reinterpret_cast<const sockaddr *>( &destination ), sizeof( destination ) ) );
            const int sentV2 = static_cast<int>( ::sendto( socket, requestV2.data(), static_cast<int>( requestV2.size() ), 0,
                                                           reinterpret_cast<const sockaddr *>( &destination ), sizeof( destination ) ) );
            if ( sentV1 <= 0 && sentV2 <= 0 ) {
                SocketHandle closeable = socket;
                closeSocket( closeable );
                return {};
            }

            const auto deadline = Clock::now() + std::chrono::milliseconds( 900 );
            std::string location;
            while ( Clock::now() < deadline ) {
                if ( !waitSocket( socket, false, deadline ) ) {
                    break;
                }
                char buffer[4096];
                sockaddr_in source{};
                SocketLength sourceLength = sizeof( source );
                const int bytes
                    = static_cast<int>( ::recvfrom( socket, buffer, static_cast<int>( sizeof( buffer ) ), 0, reinterpret_cast<sockaddr *>( &source ), &sourceLength ) );
                if ( bytes <= 0 ) {
                    if ( socketInterrupted() || socketWouldBlock() ) {
                        continue;
                    }
                    break;
                }
                const std::string response( buffer, static_cast<size_t>( bytes ) );
                location = findHeaderValue( response, "location" );
                if ( !location.empty() ) {
                    break;
                }
            }
            SocketHandle closeable = socket;
            closeSocket( closeable );
            return location;
        }

        bool findTagContent( const std::string & xml, const std::string & tag, const size_t searchStart, std::string & value, size_t & tagStart, size_t & tagEnd )
        {
            const std::string openTag = "<" + tag + ">";
            const std::string closeTag = "</" + tag + ">";
            const size_t openPos = xml.find( openTag, searchStart );
            if ( openPos == std::string::npos ) {
                return false;
            }
            const size_t contentStart = openPos + openTag.size();
            const size_t closePos = xml.find( closeTag, contentStart );
            if ( closePos == std::string::npos ) {
                return false;
            }
            tagStart = openPos;
            tagEnd = closePos + closeTag.size();
            value = trim( std::string_view( xml ).substr( contentStart, closePos - contentStart ) );
            return true;
        }

        std::string xmlEscape( const std::string & value )
        {
            std::string result;
            result.reserve( value.size() );
            for ( const char character : value ) {
                switch ( character ) {
                case '&':
                    result += "&amp;";
                    break;
                case '<':
                    result += "&lt;";
                    break;
                case '>':
                    result += "&gt;";
                    break;
                case '"':
                    result += "&quot;";
                    break;
                case '\'':
                    result += "&apos;";
                    break;
                default:
                    result.push_back( character );
                    break;
                }
            }
            return result;
        }

        bool isUpnpWanService( const std::string & serviceType, const bool preferIp )
        {
            const std::string ipPrefix = "urn:schemas-upnp-org:service:WANIPConnection:";
            const std::string pppPrefix = "urn:schemas-upnp-org:service:WANPPPConnection:";
            if ( preferIp ) {
                return serviceType.rfind( ipPrefix, 0 ) == 0;
            }
            return serviceType.rfind( pppPrefix, 0 ) == 0;
        }

        bool runUpnpSoapAction( const std::string & controlUrl, const std::string & serviceType, const std::string & action, const std::string & actionBody,
                                const Clock::time_point deadline, std::string & responseBody )
        {
            const std::string envelope
                = "<?xml version=\"1.0\"?>\r\n"
                  "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                  "<s:Body><u:"
                  + action + " xmlns:u=\"" + xmlEscape( serviceType ) + "\">" + actionBody + "</u:" + action + "></s:Body></s:Envelope>";
            const std::vector<std::pair<std::string, std::string>> headers{ { "Content-Type", "text/xml; charset=\"utf-8\"" },
                                                                            { "SOAPAction", "\"" + serviceType + "#" + action + "\"" } };
            HttpResponse response;
            if ( !httpRequest( "POST", controlUrl, headers, envelope, deadline, response ) ) {
                return false;
            }
            responseBody = response.body;
            return response.statusCode == 200;
        }

        std::string extractXmlTagValue( const std::string & xml, const std::string & tag )
        {
            std::string value;
            size_t start = 0;
            size_t end = 0;
            if ( findTagContent( xml, tag, 0, value, start, end ) ) {
                return value;
            }
            return {};
        }

        bool tryUpnpPortMapping( const std::string & locationUrl, const uint16_t internalPort, PortMappingResult & result, std::string & controlUrl,
                                 std::string & serviceType )
        {
            if ( locationUrl.empty() ) {
                result.error = "UPnP device not found.";
                return false;
            }
            const auto fetchDeadline = Clock::now() + std::chrono::milliseconds( 1500 );
            HttpResponse descriptionResponse;
            if ( !httpRequest( "GET", locationUrl, {}, {}, fetchDeadline, descriptionResponse ) || descriptionResponse.statusCode != 200 ) {
                result.error = "Unable to read UPnP router description.";
                return false;
            }
            if ( !PortMapping::parseUpnpIgdDescription( descriptionResponse.body, locationUrl, controlUrl, serviceType ) ) {
                result.error = "Router does not expose a UPnP WAN connection service.";
                return false;
            }

            ParsedHttpUrl controlParsed;
            sockaddr_in controlAddress{};
            if ( !parseHttpUrl( controlUrl, controlParsed ) || !resolveIPv4( controlParsed.host, controlParsed.port, controlAddress ) ) {
                result.error = "Invalid UPnP control address.";
                return false;
            }
            const std::string internalClient = defaultLocalIPv4( controlAddress );
            if ( internalClient.empty() || internalClient == "127.0.0.1" ) {
                result.error = "Unable to determine local network address.";
                return false;
            }

            const std::string actionBody = "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string( internalPort ) + "</NewExternalPort>"
                                           + "<NewProtocol>UDP</NewProtocol><NewInternalPort>" + std::to_string( internalPort ) + "</NewInternalPort>"
                                           + "<NewInternalClient>" + xmlEscape( internalClient ) + "</NewInternalClient><NewEnabled>1</NewEnabled>"
                                           + "<NewPortMappingDescription>fheroes2</NewPortMappingDescription><NewLeaseDuration>0</NewLeaseDuration>";
            const auto actionDeadline = Clock::now() + std::chrono::milliseconds( 1500 );
            std::string responseBody;
            if ( !runUpnpSoapAction( controlUrl, serviceType, "AddPortMapping", actionBody, actionDeadline, responseBody ) ) {
                const std::string errorDescription = extractXmlTagValue( responseBody, "errorDescription" );
                result.error = errorDescription.empty() ? "UPnP port mapping request failed." : errorDescription;
                return false;
            }

            result.mapped = true;
            result.method = PortMappingMethod::UPnP;
            result.internalPort = internalPort;
            result.externalPort = internalPort;
            result.gateway = controlParsed.host;
            result.error.clear();

            const auto externalIpDeadline = Clock::now() + std::chrono::milliseconds( 800 );
            std::string externalIpBody;
            if ( runUpnpSoapAction( controlUrl, serviceType, "GetExternalIPAddress", {}, externalIpDeadline, externalIpBody ) ) {
                const std::string externalIp = trim( extractXmlTagValue( externalIpBody, "NewExternalIPAddress" ) );
                if ( !externalIp.empty() && externalIp != "0.0.0.0" ) {
                    result.externalAddress = externalIp;
                }
            }
            return true;
        }

        bool deleteUpnpPortMapping( const std::string & controlUrl, const std::string & serviceType, const uint16_t internalPort )
        {
            const std::string actionBody
                = "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string( internalPort ) + "</NewExternalPort>" + "<NewProtocol>UDP</NewProtocol>";
            const auto deadline = Clock::now() + std::chrono::milliseconds( 800 );
            std::string responseBody;
            return runUpnpSoapAction( controlUrl, serviceType, "DeletePortMapping", actionBody, deadline, responseBody );
        }

        std::string discoverDefaultGatewayIPv4()
        {
#if defined( _WIN32 )
            IN_ADDR destination{};
            if ( InetPtonA( AF_INET, "8.8.8.8", &destination ) != 1 ) {
                return {};
            }
            MIB_IPFORWARDROW route{};
            if ( GetBestRoute( destination.S_un.S_addr, 0, &route ) != NO_ERROR ) {
                return {};
            }
            const uint32_t nextHop = route.dwForwardNextHop;
            if ( nextHop == 0 ) {
                return {};
            }
            in_addr address{};
            address.s_addr = nextHop;
            char buffer[INET_ADDRSTRLEN] = {};
            if ( inet_ntop( AF_INET, &address, buffer, sizeof( buffer ) ) == nullptr ) {
                return {};
            }
            return buffer;
#elif defined( __linux__ )
            std::ifstream routeFile( "/proc/net/route" );
            if ( !routeFile ) {
                return {};
            }
            std::string line;
            std::getline( routeFile, line );
            while ( std::getline( routeFile, line ) ) {
                std::istringstream stream( line );
                std::string interfaceName;
                std::string destination;
                std::string gateway;
                if ( !( stream >> interfaceName >> destination >> gateway ) || destination != "00000000" || gateway == "00000000" ) {
                    continue;
                }
                const unsigned long value = std::strtoul( gateway.c_str(), nullptr, 16 );
                if ( value == 0 ) {
                    continue;
                }
                const std::string address = std::to_string( value & 0xFFUL ) + "." + std::to_string( ( value >> 8 ) & 0xFFUL ) + "."
                                            + std::to_string( ( value >> 16 ) & 0xFFUL ) + "." + std::to_string( ( value >> 24 ) & 0xFFUL );
                sockaddr_in parsed{};
                if ( inet_pton( AF_INET, address.c_str(), &parsed.sin_addr ) == 1 ) {
                    return address;
                }
            }
            return {};
#elif defined( __APPLE__ ) || defined( __FreeBSD__ ) || defined( __OpenBSD__ ) || defined( __NetBSD__ )
            FILE * pipe = popen( "LC_ALL=C /sbin/route -n get default 2>/dev/null", "r" );
            if ( pipe == nullptr ) {
                return {};
            }
            char buffer[512];
            std::string gateway;
            while ( fgets( buffer, static_cast<int>( sizeof( buffer ) ), pipe ) != nullptr ) {
                const std::string line = trim( buffer );
                if ( line.rfind( "gateway:", 0 ) == 0 ) {
                    gateway = trim( line.substr( 8 ) );
                    break;
                }
            }
            pclose( pipe );
            sockaddr_in parsed{};
            if ( gateway.empty() || inet_pton( AF_INET, gateway.c_str(), &parsed.sin_addr ) != 1 ) {
                return {};
            }
            return gateway;
#else
            return {};
#endif
        }

        bool exchangeNatPmp( const SocketHandle socket, const std::vector<uint8_t> & request, const Clock::time_point deadline, const uint8_t expectedOpcode,
                             uint16_t & resultCode, std::vector<uint8_t> & response )
        {
            bool sent = false;
            auto nextSend = Clock::now();
            while ( Clock::now() < deadline ) {
                if ( !sent || Clock::now() >= nextSend ) {
                    const int size = static_cast<int>( ::send( socket, reinterpret_cast<const char *>( request.data() ), static_cast<int>( request.size() ), 0 ) );
                    if ( size < 0 && !socketWouldBlock() && !socketInterrupted() ) {
                        return false;
                    }
                    sent = true;
                    nextSend = Clock::now() + std::chrono::milliseconds( 250 );
                }
                const auto waitDeadline = std::min( deadline, nextSend );
                if ( !waitSocket( socket, false, waitDeadline ) ) {
                    if ( Clock::now() >= deadline ) {
                        break;
                    }
                    continue;
                }
                uint8_t buffer[64];
                const int bytes = static_cast<int>( ::recv( socket, reinterpret_cast<char *>( buffer ), static_cast<int>( sizeof( buffer ) ), 0 ) );
                if ( bytes <= 0 ) {
                    if ( socketInterrupted() || socketWouldBlock() ) {
                        continue;
                    }
                    return false;
                }
                if ( bytes < 2 || buffer[0] != 0 || buffer[1] != expectedOpcode ) {
                    continue;
                }
                response.assign( buffer, buffer + bytes );
                if ( bytes >= 4 ) {
                    resultCode = readU16( buffer + 2 );
                }
                return true;
            }
            return false;
        }

        bool tryNatPmpMapping( const std::string & gateway, const uint16_t gatewayPort, const uint16_t internalPort, PortMappingResult & result )
        {
            if ( gateway.empty() ) {
                result.error = "No default gateway found for NAT-PMP.";
                return false;
            }
            sockaddr_in gatewayAddress{};
            gatewayAddress.sin_family = AF_INET;
            gatewayAddress.sin_port = htons( gatewayPort );
            if ( inet_pton( AF_INET, gateway.c_str(), &gatewayAddress.sin_addr ) != 1 ) {
                result.error = "Invalid NAT-PMP gateway address.";
                return false;
            }

            ensureSocketRuntime();
            SocketHandle socket = ::socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
            if ( socket == invalidSocketHandle ) {
                result.error = "Unable to create NAT-PMP socket.";
                return false;
            }
            if ( !setNonBlocking( socket ) || ::connect( socket, reinterpret_cast<const sockaddr *>( &gatewayAddress ), sizeof( gatewayAddress ) ) != 0 ) {
                closeSocket( socket );
                result.error = "Unable to contact NAT-PMP gateway.";
                return false;
            }

            std::string externalAddress;
            {
                const std::vector<uint8_t> request = PortMapping::buildNatPmpExternalAddressRequest();
                const auto deadline = Clock::now() + std::chrono::milliseconds( 700 );
                uint16_t resultCode = 0;
                std::vector<uint8_t> response;
                if ( !exchangeNatPmp( socket, request, deadline, 0x80, resultCode, response ) ) {
                    closeSocket( socket );
                    result.error = "NAT-PMP router did not respond.";
                    return false;
                }
                if ( resultCode != 0 ) {
                    closeSocket( socket );
                    result.error = "NAT-PMP router rejected the public address request (" + std::to_string( resultCode ) + ").";
                    return false;
                }
                PortMapping::parseNatPmpExternalAddressResponse( response, externalAddress );
            }

            uint16_t mappedExternalPort = 0;
            {
                const std::vector<uint8_t> request = PortMapping::buildNatPmpPortMapRequest( true, internalPort, internalPort, natPmpMappingLifetimeSeconds );
                const auto deadline = Clock::now() + std::chrono::milliseconds( 700 );
                uint16_t resultCode = 0;
                std::vector<uint8_t> response;
                if ( !exchangeNatPmp( socket, request, deadline, 0x81, resultCode, response ) ) {
                    closeSocket( socket );
                    result.error = "NAT-PMP router did not respond.";
                    return false;
                }
                PortMapping::NatPmpMapResponse mapResponse;
                if ( !PortMapping::parseNatPmpPortMapResponse( response, mapResponse ) ) {
                    closeSocket( socket );
                    result.error = "Invalid NAT-PMP port mapping response.";
                    return false;
                }
                if ( mapResponse.resultCode != 0 ) {
                    closeSocket( socket );
                    result.error = "NAT-PMP router rejected the port mapping (" + std::to_string( mapResponse.resultCode ) + ").";
                    return false;
                }
                if ( mapResponse.externalPort == 0 ) {
                    closeSocket( socket );
                    result.error = "NAT-PMP router returned an invalid external port.";
                    return false;
                }
                mappedExternalPort = mapResponse.externalPort;
            }

            closeSocket( socket );
            result.mapped = true;
            result.method = PortMappingMethod::NATPMP;
            result.internalPort = internalPort;
            result.externalPort = mappedExternalPort;
            result.gateway = gateway;
            result.externalAddress = externalAddress;
            result.error.clear();
            return true;
        }

        void deleteNatPmpMapping( const std::string & gateway, const uint16_t gatewayPort, const uint16_t internalPort )
        {
            sockaddr_in gatewayAddress{};
            gatewayAddress.sin_family = AF_INET;
            gatewayAddress.sin_port = htons( gatewayPort );
            if ( gateway.empty() || inet_pton( AF_INET, gateway.c_str(), &gatewayAddress.sin_addr ) != 1 ) {
                return;
            }
            ensureSocketRuntime();
            SocketHandle socket = ::socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
            if ( socket == invalidSocketHandle ) {
                return;
            }
            if ( !setNonBlocking( socket ) || ::connect( socket, reinterpret_cast<const sockaddr *>( &gatewayAddress ), sizeof( gatewayAddress ) ) != 0 ) {
                closeSocket( socket );
                return;
            }
            const std::vector<uint8_t> request = PortMapping::buildNatPmpDeleteRequest( true, internalPort );
            const auto deadline = Clock::now() + std::chrono::milliseconds( 400 );
            uint16_t resultCode = 0;
            std::vector<uint8_t> response;
            exchangeNatPmp( socket, request, deadline, 0x81, resultCode, response );
            closeSocket( socket );
        }
    }

    namespace PortMapping
    {
        std::string resolveUpnpUrl( const std::string & locationUrl, const std::string & relativeUrl )
        {
            if ( relativeUrl.empty() ) {
                return {};
            }
            if ( startsWithIgnoreCase( relativeUrl, "http://" ) ) {
                return relativeUrl;
            }
            ParsedHttpUrl parsed;
            if ( !parseHttpUrl( locationUrl, parsed ) ) {
                return {};
            }
            std::string authority = parsed.host;
            if ( parsed.host.find( ':' ) != std::string::npos ) {
                authority = "[" + parsed.host + "]";
            }
            if ( parsed.port != 80 ) {
                authority += ":" + std::to_string( parsed.port );
            }
            const std::string base = "http://" + authority;
            if ( relativeUrl.front() == '/' ) {
                return base + relativeUrl;
            }
            const size_t queryPos = parsed.path.find_first_of( "?#" );
            const std::string pathOnly = queryPos == std::string::npos ? parsed.path : parsed.path.substr( 0, queryPos );
            const size_t slashPos = pathOnly.rfind( '/' );
            const std::string directory = slashPos == std::string::npos ? std::string( "/" ) : pathOnly.substr( 0, slashPos + 1 );
            return base + directory + relativeUrl;
        }

        bool parseUpnpIgdDescription( const std::string & xml, const std::string & locationUrl, std::string & controlUrl, std::string & serviceType )
        {
            controlUrl.clear();
            serviceType.clear();
            std::string baseUrl = locationUrl;
            std::string urlBase;
            size_t ignoredStart = 0;
            size_t ignoredEnd = 0;
            if ( findTagContent( xml, "URLBase", 0, urlBase, ignoredStart, ignoredEnd ) && !urlBase.empty() ) {
                baseUrl = resolveUpnpUrl( locationUrl, urlBase + "/" );
                if ( startsWithIgnoreCase( urlBase, "http://" ) ) {
                    baseUrl = urlBase;
                }
            }

            std::string fallbackControl;
            std::string fallbackService;
            size_t searchPos = 0;
            while ( true ) {
                std::string currentService;
                size_t serviceTagStart = 0;
                size_t serviceTagEnd = 0;
                if ( !findTagContent( xml, "serviceType", searchPos, currentService, serviceTagStart, serviceTagEnd ) ) {
                    break;
                }
                searchPos = serviceTagEnd;

                if ( !isUpnpWanService( currentService, true ) && !isUpnpWanService( currentService, false ) ) {
                    continue;
                }

                size_t blockStart = xml.rfind( "<service>", serviceTagStart );
                if ( blockStart == std::string::npos ) {
                    blockStart = serviceTagStart;
                }
                const size_t blockEnd = xml.find( "</service>", serviceTagEnd );
                if ( blockEnd == std::string::npos || blockStart > serviceTagStart ) {
                    continue;
                }
                std::string currentControl;
                size_t controlTagStart = 0;
                size_t controlTagEnd = 0;
                if ( !findTagContent( xml, "controlURL", blockStart, currentControl, controlTagStart, controlTagEnd ) || controlTagStart >= blockEnd
                     || currentControl.empty() ) {
                    continue;
                }
                const std::string resolvedControl = resolveUpnpUrl( baseUrl, currentControl );
                if ( resolvedControl.empty() ) {
                    continue;
                }
                if ( isUpnpWanService( currentService, true ) ) {
                    controlUrl = resolvedControl;
                    serviceType = currentService;
                    return true;
                }
                if ( fallbackControl.empty() ) {
                    fallbackControl = resolvedControl;
                    fallbackService = currentService;
                }
            }

            if ( !fallbackControl.empty() ) {
                controlUrl = std::move( fallbackControl );
                serviceType = std::move( fallbackService );
                return true;
            }
            return false;
        }

        std::vector<uint8_t> buildNatPmpExternalAddressRequest()
        {
            return { 0, 0 };
        }

        std::vector<uint8_t> buildNatPmpPortMapRequest( const bool udp, const uint16_t internalPort, const uint16_t suggestedExternalPort,
                                                        const uint32_t lifetimeSeconds )
        {
            std::vector<uint8_t> request;
            request.reserve( 12 );
            request.push_back( 0 );
            request.push_back( udp ? 1 : 2 );
            appendU16( request, 0 );
            appendU16( request, internalPort );
            appendU16( request, suggestedExternalPort );
            appendU32( request, lifetimeSeconds );
            return request;
        }

        std::vector<uint8_t> buildNatPmpDeleteRequest( const bool udp, const uint16_t internalPort )
        {
            return buildNatPmpPortMapRequest( udp, internalPort, 0, 0 );
        }

        bool parseNatPmpExternalAddressResponse( const std::vector<uint8_t> & response, std::string & address )
        {
            if ( response.size() < 12 || response[0] != 0 || response[1] != 128 ) {
                return false;
            }
            const uint16_t resultCode = readU16( response.data() + 2 );
            if ( resultCode != 0 ) {
                return false;
            }
            char buffer[INET_ADDRSTRLEN] = {};
            sockaddr_in parsed{};
            std::memcpy( &parsed.sin_addr, response.data() + 8, 4 );
            if ( inet_ntop( AF_INET, &parsed.sin_addr, buffer, sizeof( buffer ) ) == nullptr ) {
                return false;
            }
            if ( std::strcmp( buffer, "0.0.0.0" ) == 0 ) {
                return false;
            }
            address = buffer;
            return true;
        }

        bool parseNatPmpPortMapResponse( const std::vector<uint8_t> & response, NatPmpMapResponse & result )
        {
            result = {};
            if ( response.size() < 16 || response[0] != 0 ) {
                return false;
            }
            if ( response[1] != 129 && response[1] != 130 ) {
                return false;
            }
            result.resultCode = readU16( response.data() + 2 );
            result.internalPort = readU16( response.data() + 8 );
            result.externalPort = readU16( response.data() + 10 );
            result.lifetimeSeconds = readU32( response.data() + 12 );
            return true;
        }
    }

    PortMapper::~PortMapper()
    {
        unmap();
    }

    bool PortMapper::mapUdpPort( const uint16_t internalPort, const PortMappingOptions & options )
    {
        unmap();
        _result = {};
        _result.internalPort = internalPort;
        if ( internalPort == 0 ) {
            _result.error = "Invalid port.";
            return false;
        }

        std::string upnpError;
        const std::string locationUrl = options.upnpDescriptionUrl.empty() ? discoverUpnpLocation() : options.upnpDescriptionUrl;
        std::string controlUrl;
        std::string serviceType;
        if ( tryUpnpPortMapping( locationUrl, internalPort, _result, controlUrl, serviceType ) ) {
            _upnpMapped = true;
            _upnpControlUrl = std::move( controlUrl );
            _upnpServiceType = std::move( serviceType );
            return true;
        }
        upnpError = _result.error.empty() ? "UPnP port mapping unavailable." : _result.error;

        const std::string gateway = options.natPmpGateway.empty() ? discoverDefaultGatewayIPv4() : options.natPmpGateway;
        const uint16_t gatewayPort = options.natPmpGateway.empty() ? natPmpDefaultPort : options.natPmpPort;
        PortMappingResult natPmpResult;
        if ( tryNatPmpMapping( gateway, gatewayPort, internalPort, natPmpResult ) ) {
            _result = std::move( natPmpResult );
            _natPmpMapped = true;
            _natPmpGateway = _result.gateway;
            _natPmpPort = gatewayPort;
            _natPmpExternalPort = _result.externalPort;
            return true;
        }
        _result = {};
        _result.internalPort = internalPort;
        const std::string natPmpError = natPmpResult.error.empty() ? "NAT-PMP unavailable." : natPmpResult.error;
        _result.error = "UPnP: " + upnpError + " NAT-PMP: " + natPmpError;
        return false;
    }

    void PortMapper::unmap()
    {
        if ( _upnpMapped ) {
            deleteUpnpPortMapping( _upnpControlUrl, _upnpServiceType, _result.internalPort );
            _upnpMapped = false;
            _upnpControlUrl.clear();
            _upnpServiceType.clear();
        }
        if ( _natPmpMapped ) {
            deleteNatPmpMapping( _natPmpGateway, _natPmpPort, _result.internalPort );
            _natPmpMapped = false;
            _natPmpGateway.clear();
            _natPmpPort = 0;
            _natPmpExternalPort = 0;
        }
        _result = {};
    }
}
