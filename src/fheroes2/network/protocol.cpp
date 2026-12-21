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

#include "color.h"
#include "zzlib.h"

namespace Network
{
    namespace
    {
        constexpr size_t protocolHeaderSize = 4 + 2 + 1 + 1 + 4 + 4 + 4;
        constexpr size_t protocolCompressionThreshold = 4U * 1024U;
        constexpr int protocolCompressionLevel = 1;
        constexpr uint8_t protocolFlagCompressed = 0x01;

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

        void writeU64( std::vector<uint8_t> & out, const uint64_t value )
        {
            writeU32( out, static_cast<uint32_t>( value >> 32 ) );
            writeU32( out, static_cast<uint32_t>( value & 0xFFFFFFFFULL ) );
        }

        bool readU64( const std::vector<uint8_t> & data, const size_t offset, uint64_t & value )
        {
            uint32_t high = 0;
            uint32_t low = 0;
            if ( !readU32( data, offset, high ) || !readU32( data, offset + 4, low ) ) {
                return false;
            }
            value = ( static_cast<uint64_t>( high ) << 32 ) | static_cast<uint64_t>( low );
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
            return type <= static_cast<uint8_t>( MessageType::StateHashReport );
        }

        bool isValidLobbyColor( const uint8_t color )
        {
            return color == static_cast<uint8_t>( PlayerColor::BLUE ) || color == static_cast<uint8_t>( PlayerColor::GREEN )
                   || color == static_cast<uint8_t>( PlayerColor::RED ) || color == static_cast<uint8_t>( PlayerColor::YELLOW )
                   || color == static_cast<uint8_t>( PlayerColor::ORANGE ) || color == static_cast<uint8_t>( PlayerColor::PURPLE );
        }
    }

    std::vector<uint8_t> serializeProtocolMessage( const ProtocolMessage & message )
    {
        if ( !isValidMessageType( static_cast<uint8_t>( message.type ) ) || message.payload.size() > maxProtocolPayloadSize ) {
            return {};
        }

        bool compressed = false;
        std::vector<uint8_t> compressedPayload;
        if ( message.payload.size() >= protocolCompressionThreshold ) {
            compressedPayload = Compression::zipDataWithLevel( message.payload.data(), message.payload.size(), protocolCompressionLevel );
            if ( !compressedPayload.empty() && compressedPayload.size() < message.payload.size() ) {
                compressed = true;
            }
        }

        const std::vector<uint8_t> & payload = compressed ? compressedPayload : message.payload;
        if ( payload.size() > maxProtocolPayloadSize ) {
            return {};
        }

        std::vector<uint8_t> out;
        out.reserve( protocolHeaderSize + payload.size() );
        writeU32( out, protocolMagic );
        writeU16( out, protocolVersion );
        out.push_back( static_cast<uint8_t>( message.type ) );
        out.push_back( compressed ? protocolFlagCompressed : static_cast<uint8_t>( 0 ) );
        writeU32( out, message.sequence );
        writeU32( out, static_cast<uint32_t>( payload.size() ) );
        writeU32( out, compressed ? static_cast<uint32_t>( message.payload.size() ) : static_cast<uint32_t>( 0 ) );
        out.insert( out.end(), payload.begin(), payload.end() );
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
        uint32_t uncompressedSize = 0;

        if ( !readU32( data, 0, magic ) || magic != protocolMagic ) {
            return false;
        }
        if ( !readU16( data, 4, version ) || version != protocolVersion ) {
            return false;
        }

        const uint8_t type = data[6];
        const uint8_t flags = data[7];
        if ( !isValidMessageType( type ) || ( flags & static_cast<uint8_t>( ~protocolFlagCompressed ) ) != 0 ) {
            return false;
        }

        if ( !readU32( data, 8, sequence ) || !readU32( data, 12, payloadSize ) || !readU32( data, 16, uncompressedSize ) ) {
            return false;
        }

        if ( payloadSize > maxProtocolPayloadSize || data.size() != protocolHeaderSize + payloadSize ) {
            return false;
        }

        const bool compressed = ( flags & protocolFlagCompressed ) != 0;
        if ( !compressed && uncompressedSize != 0 ) {
            return false;
        }
        if ( compressed && ( uncompressedSize == 0 || uncompressedSize > maxProtocolPayloadSize ) ) {
            return false;
        }

        ProtocolMessage decoded;
        decoded.type = static_cast<MessageType>( type );
        decoded.sequence = sequence;
        if ( compressed ) {
            std::vector<uint8_t> compressedPayload( data.begin() + static_cast<std::ptrdiff_t>( protocolHeaderSize ), data.end() );
            decoded.payload.resize( uncompressedSize );
            if ( !Compression::unzipData( compressedPayload.data(), compressedPayload.size(), decoded.payload.data(), decoded.payload.size() ) ) {
                return false;
            }
        }
        else {
            decoded.payload.assign( data.begin() + static_cast<std::ptrdiff_t>( protocolHeaderSize ), data.end() );
        }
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
        out.push_back( message.autoResolveBattles ? 1 : 0 );
        writeU64( out, message.reconnectToken );
        return out;
    }

    bool deserializeHello( const std::vector<uint8_t> & data, HelloMessage & message )
    {
        size_t offset = 0;
        HelloMessage decoded;
        if ( !readString( data, offset, decoded.mapId ) || !readString( data, offset, decoded.playerName ) || offset + 2 > data.size() || data[offset] > 1
             || data[offset + 1] > 1 ) {
            return false;
        }
        decoded.spectator = ( data[offset] != 0 );
        decoded.autoResolveBattles = ( data[offset + 1] != 0 );
        offset += 2;
        if ( !readU64( data, offset, decoded.reconnectToken ) ) {
            return false;
        }
        offset += 8;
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
        writeU64( out, message.reconnectToken );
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
        if ( !readU64( data, offset, decoded.reconnectToken ) ) {
            return false;
        }
        offset += 8;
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

    std::vector<uint8_t> serializeLobbyState( const LobbyStateMessage & message )
    {
        if ( message.slots.size() > maxLobbySlots ) {
            return {};
        }

        std::vector<uint8_t> out;
        if ( !writeString( out, message.hostName ) || !writeString( out, message.mapId ) ) {
            return {};
        }
        writeU32( out, static_cast<uint32_t>( message.slots.size() ) );

        for ( const LobbySlotInfo & slot : message.slots ) {
            if ( !isValidLobbyColor( slot.color ) || slot.team < 1 || slot.team > maxLobbySlots || slot.playerSlot < -1
                 || slot.playerSlot >= static_cast<int32_t>( maxLobbySlots ) ) {
                return {};
            }

            out.push_back( slot.color );
            const uint8_t flags = static_cast<uint8_t>( ( slot.human ? 1 : 0 ) | ( slot.humanAllowed ? 2 : 0 ) | ( slot.aiAllowed ? 4 : 0 )
                                                       | ( slot.occupied ? 8 : 0 ) | ( slot.ready ? 16 : 0 ) );
            out.push_back( flags );
            writeU32( out, static_cast<uint32_t>( slot.playerSlot ) );
            writeU32( out, slot.team );
            if ( !writeString( out, slot.playerName ) ) {
                return {};
            }
        }

        return out;
    }

    bool deserializeLobbyState( const std::vector<uint8_t> & data, LobbyStateMessage & message )
    {
        size_t offset = 0;
        LobbyStateMessage decoded;
        if ( !readString( data, offset, decoded.hostName ) || !readString( data, offset, decoded.mapId ) ) {
            return false;
        }

        uint32_t slotCount = 0;
        if ( !readU32( data, offset, slotCount ) ) {
            return false;
        }
        offset += 4;
        if ( slotCount > maxLobbySlots ) {
            return false;
        }

        decoded.slots.reserve( slotCount );
        std::vector<uint8_t> seenColors;
        seenColors.reserve( slotCount );

        for ( uint32_t i = 0; i < slotCount; ++i ) {
            if ( offset + 2 > data.size() ) {
                return false;
            }

            LobbySlotInfo slot;
            slot.color = data[offset++];
            const uint8_t flags = data[offset++];
            if ( !isValidLobbyColor( slot.color ) || ( flags & 0xE0 ) != 0 ) {
                return false;
            }
            if ( std::find( seenColors.begin(), seenColors.end(), slot.color ) != seenColors.end() ) {
                return false;
            }
            seenColors.push_back( slot.color );

            slot.human = ( flags & 1 ) != 0;
            slot.humanAllowed = ( flags & 2 ) != 0;
            slot.aiAllowed = ( flags & 4 ) != 0;
            slot.occupied = ( flags & 8 ) != 0;
            slot.ready = ( flags & 16 ) != 0;

            uint32_t rawSlot = 0;
            uint32_t team = 0;
            if ( !readU32( data, offset, rawSlot ) || !readU32( data, offset + 4, team ) ) {
                return false;
            }
            offset += 8;
            if ( rawSlot == 0xFFFFFFFFU ) {
                slot.playerSlot = -1;
            }
            else if ( rawSlot < maxLobbySlots ) {
                slot.playerSlot = static_cast<int32_t>( rawSlot );
            }
            else {
                return false;
            }
            if ( team < 1 || team > maxLobbySlots ) {
                return false;
            }
            slot.team = team;

            if ( !readString( data, offset, slot.playerName ) ) {
                return false;
            }
            decoded.slots.push_back( std::move( slot ) );
        }

        if ( offset != data.size() ) {
            return false;
        }

        message = std::move( decoded );
        return true;
    }

    std::vector<uint8_t> serializeTurnStatus( const TurnStatusMessage & message )
    {
        if ( static_cast<uint8_t>( message.state ) > static_cast<uint8_t>( TurnStatusState::Battle )
             || message.colors.size() > maxLobbySlots ) {
            return {};
        }

        std::vector<uint8_t> out;
        out.reserve( 3 + message.colors.size() );
        out.push_back( 1 );
        out.push_back( static_cast<uint8_t>( message.state ) );
        out.push_back( static_cast<uint8_t>( message.colors.size() ) );
        for ( size_t i = 0; i < message.colors.size(); ++i ) {
            const uint8_t color = message.colors[i];
            if ( !isValidLobbyColor( color ) ) {
                return {};
            }
            for ( size_t j = 0; j < i; ++j ) {
                if ( message.colors[j] == color ) {
                    return {};
                }
            }
            out.push_back( color );
        }

        return out;
    }

    bool deserializeTurnStatus( const std::vector<uint8_t> & data, TurnStatusMessage & message )
    {
        if ( data.size() < 3 || data[0] != 1 ) {
            return false;
        }

        const uint8_t state = data[1];
        const uint8_t count = data[2];
        if ( state > static_cast<uint8_t>( TurnStatusState::Battle ) || count > maxLobbySlots || data.size() != static_cast<size_t>( 3 + count ) ) {
            return false;
        }

        TurnStatusMessage decoded;
        decoded.state = static_cast<TurnStatusState>( state );
        decoded.colors.reserve( count );
        for ( uint8_t i = 0; i < count; ++i ) {
            const uint8_t color = data[3 + i];
            if ( !isValidLobbyColor( color ) || std::find( decoded.colors.begin(), decoded.colors.end(), color ) != decoded.colors.end() ) {
                return false;
            }
            decoded.colors.push_back( color );
        }

        message = std::move( decoded );
        return true;
    }

    namespace
    {
        bool isValidBattleColorValue( const uint8_t color )
        {
            return color == static_cast<uint8_t>( PlayerColor::NONE ) || isValidLobbyColor( color )
                   || color == static_cast<uint8_t>( PlayerColor::UNUSED );
        }
    }

    std::vector<uint8_t> serializeBattleView( const BattleViewMessage & message )
    {
        if ( !isValidBattleColorValue( message.attackerColor ) || !isValidBattleColorValue( message.defenderColor ) ) {
            return {};
        }

        return { 1, message.attackerColor, message.defenderColor, static_cast<uint8_t>( message.interactive ? 1 : 0 ) };
    }

    bool deserializeBattleView( const std::vector<uint8_t> & data, BattleViewMessage & message )
    {
        if ( data.size() != 4 || data[0] != 1 || data[3] > 1 || !isValidBattleColorValue( data[1] ) || !isValidBattleColorValue( data[2] ) ) {
            return false;
        }

        BattleViewMessage decoded;
        decoded.attackerColor = data[1];
        decoded.defenderColor = data[2];
        decoded.interactive = ( data[3] != 0 );
        message = decoded;
        return true;
    }
}
