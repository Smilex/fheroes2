/***************************************************************************
 *   fheroes2: https://github.com/ihhub/fheroes2                           *
 *   Copyright (C) 2019 - 2026                                             *
 *                                                                         *
 *   Free Heroes2 Engine: http://sourceforge.net/projects/fheroes2         *
 *   Copyright (C) 2012 by Andrey Afletdinov <fheroes2@gmail.com>          *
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

#include "battle_command.h"

#include "battle.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "rand.h"
#include "serialize.h"

int Battle::Command::GetNextValue()
{
    int val = 0;

    *this >> val;

    return val;
}

uint64_t Battle::Command::updatePCG32Stream( uint64_t stream ) const
{
    switch ( _type ) {
    case CommandType::ATTACK:
        assert( size() == 5 );

        Rand::combineSeedWithValueHash( stream, _type );
        // Use only cell index to move and attacker & defender UIDs, because cell index to attack and attack direction may differ depending on whether the AI or the human
        // player gives the command
        Rand::combineSeedWithValueHash( stream, at( 2 ) );
        Rand::combineSeedWithValueHash( stream, at( 3 ) );
        Rand::combineSeedWithValueHash( stream, at( 4 ) );
        break;

    case CommandType::MOVE:
    case CommandType::SPELLCAST:
    case CommandType::MORALE:
    case CommandType::CATAPULT:
    case CommandType::TOWER:
    case CommandType::RETREAT:
    case CommandType::SURRENDER:
    case CommandType::SKIP:
        Rand::combineSeedWithValueHash( stream, _type );
        std::for_each( begin(), end(), [&stream]( const int param ) { Rand::combineSeedWithValueHash( stream, param ); } );
        break;

    // These commands should never affect the stream
    case CommandType::TOGGLE_AUTO_COMBAT:
    case CommandType::QUICK_COMBAT:
        break;

    default:
        assert( 0 );
        break;
    }

    return stream;
}

Battle::Command & Battle::Command::operator<<( const int val )
{
    push_back( val );

    return *this;
}

Battle::Command & Battle::Command::operator>>( int & val )
{
    if ( !empty() ) {
        val = back();
        pop_back();
    }

    return *this;
}


namespace
{
    void writeUint64( OStreamBase & stream, const uint64_t value )
    {
        stream << static_cast<uint32_t>( value >> 32 ) << static_cast<uint32_t>( value & 0xFFFFFFFFULL );
    }

    uint64_t readUint64( IStreamBase & stream )
    {
        uint32_t high = 0;
        uint32_t low = 0;
        stream >> high >> low;
        return ( static_cast<uint64_t>( high ) << 32 ) | low;
    }

    bool isValidCommandType( const int32_t type )
    {
        return type >= static_cast<int32_t>( Battle::CommandType::MOVE ) && type <= static_cast<int32_t>( Battle::CommandType::QUICK_COMBAT );
    }

    bool isValidCommandShape( const Battle::CommandType type, const std::vector<int> & params )
    {
        switch ( type ) {
        case Battle::CommandType::MOVE:
            return params.size() == 2;
        case Battle::CommandType::ATTACK:
            return params.size() == 5;
        case Battle::CommandType::SPELLCAST: {
            if ( params.empty() ) {
                return false;
            }

            const int spellId = params.back();
            if ( spellId == Spell::MIRRORIMAGE || spellId == Spell::TELEPORT ) {
                return params.size() == 3;
            }
            return params.size() == 2;
        }
        case Battle::CommandType::MORALE:
            return params.size() == 2;
        case Battle::CommandType::CATAPULT:
            return params.size() >= 1 && params.size() <= 256;
        case Battle::CommandType::TOWER:
            return params.size() == 2;
        case Battle::CommandType::RETREAT:
        case Battle::CommandType::SURRENDER:
        case Battle::CommandType::QUICK_COMBAT:
            return params.empty();
        case Battle::CommandType::SKIP:
        case Battle::CommandType::TOGGLE_AUTO_COMBAT:
            return params.size() == 1;
        default:
            return false;
        }
    }
}

namespace
{
    void writeSetup( OStreamBase & stream, const Battle::Setup & setup )
    {
        stream << setup.tileIndex << setup.attackerCommander << setup.defenderCommander << setup.attackerColor << setup.defenderColor << setup.attackerArmy
               << setup.defenderArmy << setup.attackerHero << setup.defenderHero << setup.castle;
    }

    bool readSetup( IStreamBase & stream, Battle::Setup & setup )
    {
        uint8_t attackerCommander = 0;
        uint8_t defenderCommander = 0;
        uint8_t attackerColor = 0;
        uint8_t defenderColor = 0;
        stream >> setup.tileIndex >> attackerCommander >> defenderCommander >> attackerColor >> defenderColor >> setup.attackerArmy >> setup.defenderArmy
            >> setup.attackerHero >> setup.defenderHero >> setup.castle;

        if ( stream.fail() || attackerCommander > static_cast<uint8_t>( Battle::CommanderKind::Captain )
             || defenderCommander > static_cast<uint8_t>( Battle::CommanderKind::Captain )
             || attackerColor > static_cast<uint8_t>( PlayerColor::UNUSED ) || defenderColor > static_cast<uint8_t>( PlayerColor::UNUSED )
             || setup.tileIndex < 0 ) {
            return false;
        }

        setup.attackerCommander = static_cast<Battle::CommanderKind>( attackerCommander );
        setup.defenderCommander = static_cast<Battle::CommanderKind>( defenderCommander );
        setup.attackerColor = static_cast<PlayerColor>( attackerColor );
        setup.defenderColor = static_cast<PlayerColor>( defenderColor );
        return true;
    }

    void writeTraceEntry( OStreamBase & stream, const Battle::TraceEntry & entry )
    {
        stream << static_cast<int32_t>( entry.command.GetType() ) << static_cast<const std::vector<int> &>( entry.command ) << entry.turnNumber
               << entry.currentUnitUid << entry.lastActiveUnitArmyColor;
        writeUint64( stream, entry.randomState );
        writeUint64( stream, entry.randomStream );
    }

    bool readTraceEntry( IStreamBase & stream, Battle::TraceEntry & entry )
    {
        int32_t commandTypeValue = 0;
        std::vector<int> params;
        uint32_t turnNumber = 0;
        uint32_t currentUnitUid = 0;
        PlayerColor lastActiveColor = PlayerColor::NONE;

        stream >> commandTypeValue >> params >> turnNumber >> currentUnitUid >> lastActiveColor;
        const uint64_t randomState = readUint64( stream );
        const uint64_t randomStream = readUint64( stream );

        if ( stream.fail() || !isValidCommandType( commandTypeValue ) || params.size() > 256 ) {
            return false;
        }

        const Battle::CommandType commandType = static_cast<Battle::CommandType>( commandTypeValue );
        if ( !isValidCommandShape( commandType, params ) ) {
            return false;
        }

        entry = Battle::TraceEntry( Battle::Command( commandType, std::move( params ) ), turnNumber, currentUnitUid, lastActiveColor, randomState, randomStream );
        return true;
    }
}

std::vector<uint8_t> Battle::serializeBattleTrace( const Trace & trace )
{
    RWStreamBuf buffer;
    buffer.setBigendian( true );

    buffer << battleTraceFormatVersion;
    writeUint64( buffer, trace.battleSeed );
    writeSetup( buffer, trace.setup );

    buffer.put32( static_cast<uint32_t>( trace.entries.size() ) );

    for ( const TraceEntry & entry : trace.entries ) {
        writeTraceEntry( buffer, entry );
    }

    if ( buffer.fail() ) {
        return {};
    }

    return buffer.getRaw( 0 );
}

bool Battle::deserializeBattleTrace( const std::vector<uint8_t> & buffer, Trace & trace )
{
    if ( buffer.empty() ) {
        return false;
    }

    ROStreamBuf stream( buffer );
    stream.setBigendian( true );

    uint8_t version = 0;
    Trace decoded;
    stream >> version;

    if ( stream.fail() || version != battleTraceFormatVersion ) {
        return false;
    }

    decoded.battleSeed = readUint64( stream );

    if ( !readSetup( stream, decoded.setup ) ) {
        return false;
    }

    const uint32_t entryCount = stream.get32();
    if ( stream.fail() || entryCount > 1000000U ) {
        return false;
    }

    decoded.entries.reserve( entryCount );

    for ( uint32_t i = 0; i < entryCount; ++i ) {
        TraceEntry entry;
        if ( !readTraceEntry( stream, entry ) ) {
            return false;
        }
        decoded.entries.push_back( std::move( entry ) );
    }

    if ( stream.fail() || !stream.getRaw( 0 ).empty() ) {
        return false;
    }

    trace = std::move( decoded );
    return true;
}

std::vector<uint8_t> Battle::serializeCommandBatches( const std::vector<CommandBatch> & batches )
{
    if ( batches.size() > 1000000U ) {
        return {};
    }

    RWStreamBuf buffer;
    buffer.setBigendian( true );
    buffer << battleTraceFormatVersion << static_cast<uint32_t>( batches.size() );

    for ( const CommandBatch & batch : batches ) {
        if ( batch.commands.size() > 256U ) {
            return {};
        }

        buffer << batch.turnNumber << batch.unitUid << static_cast<uint32_t>( batch.commands.size() );
        for ( const Command & command : batch.commands ) {
            buffer << static_cast<int32_t>( command.GetType() ) << static_cast<const std::vector<int> &>( command );
        }
    }

    if ( buffer.fail() ) {
        return {};
    }
    return buffer.getRaw( 0 );
}

bool Battle::deserializeCommandBatches( const std::vector<uint8_t> & buffer, std::vector<CommandBatch> & batches )
{
    if ( buffer.empty() ) {
        return false;
    }

    ROStreamBuf stream( buffer );
    stream.setBigendian( true );

    uint8_t version = 0;
    uint32_t count = 0;
    stream >> version >> count;
    if ( stream.fail() || version != battleTraceFormatVersion || count > 1000000U ) {
        return false;
    }

    std::vector<CommandBatch> decoded;
    decoded.reserve( count );

    for ( uint32_t i = 0; i < count; ++i ) {
        CommandBatch batch;
        uint32_t commandCount = 0;
        stream >> batch.turnNumber >> batch.unitUid >> commandCount;
        if ( stream.fail() || commandCount > 256U ) {
            return false;
        }

        batch.commands.reserve( commandCount );
        for ( uint32_t j = 0; j < commandCount; ++j ) {
            int32_t commandTypeValue = 0;
            std::vector<int> params;
            stream >> commandTypeValue >> params;
            if ( stream.fail() || !isValidCommandType( commandTypeValue ) || params.size() > 256U ) {
                return false;
            }
            const Battle::CommandType commandType = static_cast<Battle::CommandType>( commandTypeValue );
            if ( !isValidCommandShape( commandType, params ) ) {
                return false;
            }
            batch.commands.emplace_back( commandType, std::move( params ) );
        }

        decoded.push_back( std::move( batch ) );
    }

    if ( stream.fail() || !stream.getRaw( 0 ).empty() ) {
        return false;
    }

    batches = std::move( decoded );
    return true;
}

std::vector<uint8_t> Battle::serializeTraceEvent( const TraceEvent & event )
{
    RWStreamBuf payload;
    payload.setBigendian( true );
    payload << battleTraceEventFormatVersion << static_cast<uint8_t>( event.type );
    writeUint64( payload, event.battleSeed );

    switch ( event.type ) {
    case TraceEventType::Setup:
        writeSetup( payload, event.setup );
        break;
    case TraceEventType::Entry:
        writeTraceEntry( payload, event.entry );
        break;
    case TraceEventType::Result:
        payload << event.result.attacker << event.result.defender << event.result.attackerExperience << event.result.defenderExperience
                << event.result.numOfDeadUnitsForNecromancy;
        break;
    default:
        return {};
    }

    if ( payload.fail() ) {
        return {};
    }

    const std::vector<uint8_t> payloadBytes = payload.getRaw( 0 );
    if ( payloadBytes.empty() || payloadBytes.size() > battleTraceEventMaxPayloadSize ) {
        return {};
    }

    const uint32_t payloadSize = static_cast<uint32_t>( payloadBytes.size() );
    std::vector<uint8_t> frame;
    frame.reserve( 4 + payloadBytes.size() );
    frame.push_back( static_cast<uint8_t>( ( payloadSize >> 24 ) & 0xFF ) );
    frame.push_back( static_cast<uint8_t>( ( payloadSize >> 16 ) & 0xFF ) );
    frame.push_back( static_cast<uint8_t>( ( payloadSize >> 8 ) & 0xFF ) );
    frame.push_back( static_cast<uint8_t>( payloadSize & 0xFF ) );
    frame.insert( frame.end(), payloadBytes.begin(), payloadBytes.end() );
    return frame;
}

bool Battle::deserializeTraceEvent( const std::vector<uint8_t> & frame, TraceEvent & event )
{
    if ( frame.size() < 4 ) {
        return false;
    }

    const uint32_t payloadSize = ( static_cast<uint32_t>( frame[0] ) << 24 ) | ( static_cast<uint32_t>( frame[1] ) << 16 )
                                 | ( static_cast<uint32_t>( frame[2] ) << 8 ) | static_cast<uint32_t>( frame[3] );
    if ( payloadSize == 0 || payloadSize > battleTraceEventMaxPayloadSize || frame.size() != 4 + payloadSize ) {
        return false;
    }

    const std::vector<uint8_t> payload( frame.begin() + 4, frame.end() );
    ROStreamBuf stream( payload );
    stream.setBigendian( true );

    uint8_t version = 0;
    uint8_t typeValue = 0;
    stream >> version >> typeValue;
    if ( stream.fail() || version != battleTraceEventFormatVersion || typeValue > static_cast<uint8_t>( TraceEventType::Result ) ) {
        return false;
    }

    TraceEvent decoded;
    decoded.type = static_cast<TraceEventType>( typeValue );
    decoded.battleSeed = readUint64( stream );

    switch ( decoded.type ) {
    case TraceEventType::Setup:
        if ( !readSetup( stream, decoded.setup ) ) {
            return false;
        }
        break;
    case TraceEventType::Entry:
        if ( !readTraceEntry( stream, decoded.entry ) ) {
            return false;
        }
        break;
    case TraceEventType::Result:
        stream >> decoded.result.attacker >> decoded.result.defender >> decoded.result.attackerExperience >> decoded.result.defenderExperience
            >> decoded.result.numOfDeadUnitsForNecromancy;
        if ( stream.fail() ) {
            return false;
        }
        break;
    default:
        return false;
    }

    if ( stream.fail() || !stream.getRaw( 0 ).empty() ) {
        return false;
    }

    event = std::move( decoded );
    return true;
}

void Battle::TraceEventDecoder::feed( const uint8_t * data, const size_t size )
{
    if ( _error || data == nullptr || size == 0 ) {
        return;
    }

    _buffer.insert( _buffer.end(), data, data + size );
}

void Battle::TraceEventDecoder::feed( const std::vector<uint8_t> & bytes )
{
    if ( !bytes.empty() ) {
        feed( bytes.data(), bytes.size() );
    }
}

Battle::TraceEventDecodeStatus Battle::TraceEventDecoder::nextEvent( TraceEvent & event )
{
    if ( _error ) {
        return TraceEventDecodeStatus::Invalid;
    }

    if ( _buffer.size() < 4 ) {
        return TraceEventDecodeStatus::NeedMoreData;
    }

    const uint32_t payloadSize = ( static_cast<uint32_t>( _buffer[0] ) << 24 ) | ( static_cast<uint32_t>( _buffer[1] ) << 16 )
                                 | ( static_cast<uint32_t>( _buffer[2] ) << 8 ) | static_cast<uint32_t>( _buffer[3] );
    if ( payloadSize == 0 || payloadSize > battleTraceEventMaxPayloadSize ) {
        _error = true;
        _buffer.clear();
        return TraceEventDecodeStatus::Invalid;
    }

    if ( _buffer.size() < 4 + payloadSize ) {
        return TraceEventDecodeStatus::NeedMoreData;
    }

    const std::vector<uint8_t> frame( _buffer.begin(), _buffer.begin() + static_cast<std::ptrdiff_t>( 4 + payloadSize ) );
    if ( !deserializeTraceEvent( frame, event ) ) {
        _error = true;
        _buffer.clear();
        return TraceEventDecodeStatus::Invalid;
    }

    _buffer.erase( _buffer.begin(), _buffer.begin() + static_cast<std::ptrdiff_t>( 4 + payloadSize ) );
    return TraceEventDecodeStatus::EventReady;
}

void Battle::TraceEventDecoder::reset()
{
    _buffer.clear();
    _error = false;
}
