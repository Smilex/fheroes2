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

std::vector<uint8_t> Battle::serializeBattleTrace( const Trace & trace )
{
    RWStreamBuf buffer;
    buffer.setBigendian( true );

    buffer << battleTraceFormatVersion;
    writeUint64( buffer, trace.battleSeed );
    buffer << trace.setup.tileIndex << trace.setup.attackerCommander << trace.setup.defenderCommander << trace.setup.attackerArmy << trace.setup.defenderArmy
           << trace.setup.attackerHero << trace.setup.defenderHero << trace.setup.castle;

    buffer.put32( static_cast<uint32_t>( trace.entries.size() ) );

    for ( const TraceEntry & entry : trace.entries ) {
        buffer << static_cast<int32_t>( entry.command.GetType() ) << static_cast<const std::vector<int> &>( entry.command ) << entry.turnNumber
               << entry.currentUnitUid << entry.lastActiveUnitArmyColor;
        writeUint64( buffer, entry.randomState );
        writeUint64( buffer, entry.randomStream );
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

    uint8_t attackerCommander = 0;
    uint8_t defenderCommander = 0;
    decoded.battleSeed = readUint64( stream );
    stream >> decoded.setup.tileIndex >> attackerCommander >> defenderCommander >> decoded.setup.attackerArmy >> decoded.setup.defenderArmy >> decoded.setup.attackerHero
        >> decoded.setup.defenderHero >> decoded.setup.castle;

    if ( stream.fail() || attackerCommander > static_cast<uint8_t>( CommanderKind::Captain )
         || defenderCommander > static_cast<uint8_t>( CommanderKind::Captain ) ) {
        return false;
    }

    decoded.setup.attackerCommander = static_cast<CommanderKind>( attackerCommander );
    decoded.setup.defenderCommander = static_cast<CommanderKind>( defenderCommander );

    if ( decoded.setup.tileIndex < 0 ) {
        return false;
    }

    const uint32_t entryCount = stream.get32();
    if ( stream.fail() || entryCount > 1000000U ) {
        return false;
    }

    decoded.entries.reserve( entryCount );

    for ( uint32_t i = 0; i < entryCount; ++i ) {
        int32_t commandTypeValue = 0;
        std::vector<int> params;
        uint32_t turnNumber = 0;
        uint32_t currentUnitUid = 0;
        PlayerColor lastActiveColor = PlayerColor::NONE;
        uint64_t randomState = 0;
        uint64_t randomStream = 0;

        stream >> commandTypeValue >> params >> turnNumber >> currentUnitUid >> lastActiveColor;
        randomState = readUint64( stream );
        randomStream = readUint64( stream );
        if ( stream.fail() || !isValidCommandType( commandTypeValue ) || params.size() > 256 ) {
            return false;
        }

        const CommandType commandType = static_cast<CommandType>( commandTypeValue );
        if ( !isValidCommandShape( commandType, params ) ) {
            return false;
        }

        decoded.entries.emplace_back( Command( commandType, std::move( params ) ), turnNumber, currentUnitUid, lastActiveColor, randomState, randomStream );
    }

    if ( stream.fail() || !stream.getRaw( 0 ).empty() ) {
        return false;
    }

    trace = std::move( decoded );
    return true;
}
