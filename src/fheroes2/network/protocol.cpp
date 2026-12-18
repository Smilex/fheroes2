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

#include "protocol.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Network
{
    namespace
    {
        constexpr size_t protocolHeaderSize = 4 + 2 + 1 + 4 + 4;

        void writeU16( std::vector<uint8_t> & out, const uint16_t value )
        {
            out.push_back( static_cast<uint8_t>( ( value >> 8 ) & 0xFF ) );
            out.push_back( static_cast<uint8_t>( value & 0xFF ) );
        }

        void writeU32( std::vector<uint8_t> & out, const uint32_t value )
        {
            out.push_back( static_cast<uint8_t>( ( value >> 24 ) & 0xFF ) );
            out.push_back( static_cast<uint8_t>( ( value >> 16 ) & 0xFF ) );
            out.push_back( static_cast<uint8_t>( ( value >> 8 ) & 0xFF ) );
            out.push_back( static_cast<uint8_t>( value & 0xFF ) );
        }

        bool readU16( const std::vector<uint8_t> & data, const size_t offset, uint16_t & value )
        {
            if ( offset + 2 > data.size() ) {
                return false;
            }
            value = static_cast<uint16_t>( ( static_cast<uint16_t>( data[offset] ) << 8 ) | static_cast<uint16_t>( data[offset + 1] ) );
            return true;
        }

        bool readU32( const std::vector<uint8_t> & data, const size_t offset, uint32_t & value )
        {
            if ( offset + 4 > data.size() ) {
                return false;
            }
            value = ( static_cast<uint32_t>( data[offset] ) << 24 ) | ( static_cast<uint32_t>( data[offset + 1] ) << 16 )
                    | ( static_cast<uint32_t>( data[offset + 2] ) << 8 ) | static_cast<uint32_t>( data[offset + 3] );
            return true;
        }

        bool writeString( std::vector<uint8_t> & out, const std::string & value )
        {
            if ( value.size() > maxProtocolStringSize ) {
                return false;
            }

            writeU16( out, static_cast<uint16_t>( value.size() ) );
            out.insert( out.end(), value.begin(), value.end() );
            return true;
        }

        bool readString( const std::vector<uint8_t> & data, size_t & offset, std::string & value )
        {
            uint16_t length = 0;
            if ( !readU16( data, offset, length ) || length > maxProtocolStringSize || offset + 2 + length > data.size() ) {
                return false;
            }

            offset += 2;
            value.assign( data.begin() + static_cast<std::ptrdiff_t>( offset ), data.begin() + static_cast<std::ptrdiff_t>( offset + length ) );
            offset += length;
            return true;
        }

        bool isValidMessageType( const uint8_t type )
        {
            return type <= static_cast<uint8_t>( MessageType::LiveMoveStart );
        }
    }

    std::vector<uint8_t> serializeProtocolMessage( const ProtocolMessage & message )
    {
        if ( !isValidMessageType( static_cast<uint8_t>( message.type ) ) || message.payload.size() > maxProtocolPayloadSize ) {
            return {};
        }

        std::vector<uint8_t> out;
        out.reserve( protocolHeaderSize + message.payload.size() );
        writeU32( out, protocolMagic );
        writeU16( out, protocolVersion );
        out.push_back( static_cast<uint8_t>( message.type ) );
        writeU32( out, message.sequence );
        writeU32( out, static_cast<uint32_t>( message.payload.size() ) );
        out.insert( out.end(), message.payload.begin(), message.payload.end() );
        return out;
    }

    bool deserializeProtocolMessage( const std::vector<uint8_t> & data, ProtocolMessage & message )
    {
        if ( data.size() < protocolHeaderSize ) {
            return false;
        }

        uint32_t magic = 0;
        uint16_t version = 0;
        uint32_t sequence = 0;
        uint32_t payloadSize = 0;

        if ( !readU32( data, 0, magic ) || magic != protocolMagic ) {
            return false;
        }
        if ( !readU16( data, 4, version ) || version != protocolVersion ) {
            return false;
        }

        const uint8_t type = data[6];
        if ( !isValidMessageType( type ) ) {
            return false;
        }

        if ( !readU32( data, 7, sequence ) || !readU32( data, 11, payloadSize ) ) {
            return false;
        }

        if ( payloadSize > maxProtocolPayloadSize || data.size() != protocolHeaderSize + payloadSize ) {
            return false;
        }

        ProtocolMessage decoded;
        decoded.type = static_cast<MessageType>( type );
        decoded.sequence = sequence;
        decoded.payload.assign( data.begin() + static_cast<std::ptrdiff_t>( protocolHeaderSize ), data.end() );
        message = std::move( decoded );
        return true;
    }

    std::vector<uint8_t> serializeHello( const HelloMessage & message )
    {
        std::vector<uint8_t> out;
        if ( !writeString( out, message.mapId ) || !writeString( out, message.playerName ) ) {
            return {};
        }
        out.push_back( message.spectator ? 1 : 0 );
        return out;
    }

    bool deserializeHello( const std::vector<uint8_t> & data, HelloMessage & message )
    {
        size_t offset = 0;
        HelloMessage decoded;
        if ( !readString( data, offset, decoded.mapId ) || !readString( data, offset, decoded.playerName ) || offset >= data.size() || data[offset] > 1 ) {
            return false;
        }
        decoded.spectator = ( data[offset] != 0 );
        ++offset;
        if ( offset != data.size() ) {
            return false;
        }
        message = std::move( decoded );
        return true;
    }

    std::vector<uint8_t> serializeWelcome( const WelcomeMessage & message )
    {
        std::vector<uint8_t> out;
        if ( !writeString( out, message.mapId ) ) {
            return {};
        }
        writeU32( out, message.playerSlot );
        out.push_back( message.spectator ? 1 : 0 );
        return out;
    }

    bool deserializeWelcome( const std::vector<uint8_t> & data, WelcomeMessage & message )
    {
        size_t offset = 0;
        WelcomeMessage decoded;
        if ( !readString( data, offset, decoded.mapId ) || !readU32( data, offset, decoded.playerSlot ) ) {
            return false;
        }
        offset += 4;
        if ( offset >= data.size() || data[offset] > 1 ) {
            return false;
        }
        decoded.spectator = ( data[offset] != 0 );
        ++offset;
        if ( offset != data.size() ) {
            return false;
        }
        message = std::move( decoded );
        return true;
    }

    std::vector<uint8_t> serializeReject( const RejectMessage & message )
    {
        std::vector<uint8_t> out;
        if ( !writeString( out, message.reason ) ) {
            return {};
        }
        return out;
    }

    bool deserializeReject( const std::vector<uint8_t> & data, RejectMessage & message )
    {
        size_t offset = 0;
        RejectMessage decoded;
        if ( !readString( data, offset, decoded.reason ) || offset != data.size() ) {
            return false;
        }
        message = std::move( decoded );
        return true;
    }
}
