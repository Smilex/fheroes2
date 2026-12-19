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

#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "color.h"
#include "spell.h"

namespace Battle
{
    enum class CommandType : int32_t
    {
        MOVE,
        ATTACK,
        SPELLCAST,
        MORALE,
        CATAPULT,
        TOWER,
        RETREAT,
        SURRENDER,
        SKIP,
        TOGGLE_AUTO_COMBAT,
        QUICK_COMBAT
    };

    class Command final : public std::vector<int>
    {
    public:
        Command() = default;

        static constexpr std::integral_constant<CommandType, CommandType::MOVE> MOVE{};
        static constexpr std::integral_constant<CommandType, CommandType::ATTACK> ATTACK{};
        static constexpr std::integral_constant<CommandType, CommandType::SPELLCAST> SPELLCAST{};
        static constexpr std::integral_constant<CommandType, CommandType::MORALE> MORALE{};
        static constexpr std::integral_constant<CommandType, CommandType::CATAPULT> CATAPULT{};
        static constexpr std::integral_constant<CommandType, CommandType::TOWER> TOWER{};
        static constexpr std::integral_constant<CommandType, CommandType::RETREAT> RETREAT{};
        static constexpr std::integral_constant<CommandType, CommandType::SURRENDER> SURRENDER{};
        static constexpr std::integral_constant<CommandType, CommandType::SKIP> SKIP{};
        static constexpr std::integral_constant<CommandType, CommandType::TOGGLE_AUTO_COMBAT> TOGGLE_AUTO_COMBAT{};
        static constexpr std::integral_constant<CommandType, CommandType::QUICK_COMBAT> QUICK_COMBAT{};

        template <CommandType cmd, typename... Types>
        explicit Command( std::integral_constant<CommandType, cmd> /* tag */, const Types... params )
            : _type( cmd )
        {
            if constexpr ( cmd == CommandType::MOVE ) {
                // UID, cell index
                static_assert( sizeof...( params ) == 2 );
            }
            else if constexpr ( cmd == CommandType::ATTACK ) {
                // Attacker UID, defender UID, cell index to move, cell index to attack, attack direction
                static_assert( sizeof...( params ) == 5 );
            }
            else if constexpr ( cmd == CommandType::SPELLCAST ) {
                static_assert( sizeof...( params ) > 0 );

                const int spellId = std::get<0>( std::make_tuple( params... ) );

                if ( spellId == Spell::MIRRORIMAGE ) {
                    // Spell, UID
                    assert( sizeof...( params ) == 2 );
                }
                else if ( spellId == Spell::TELEPORT ) {
                    // Spell, src index, dst index
                    assert( sizeof...( params ) == 3 );
                }
                else {
                    // Spell, cell index
                    assert( sizeof...( params ) == 2 );
                }
            }
            else if constexpr ( cmd == CommandType::MORALE ) {
                // UID, morale
                static_assert( sizeof...( params ) == 2 );
            }
            else if constexpr ( cmd == CommandType::TOWER ) {
                // Tower type, UID
                static_assert( sizeof...( params ) == 2 );
            }
            else if constexpr ( cmd == CommandType::SKIP ) {
                // UID
                static_assert( sizeof...( params ) == 1 );
            }
            else if constexpr ( cmd == CommandType::TOGGLE_AUTO_COMBAT ) {
                // Color
                static_assert( sizeof...( params ) == 1 );
            }
            else {
                static_assert( sizeof...( params ) == 0 );
            }

            if constexpr ( sizeof...( params ) > 0 ) {
                reserve( sizeof...( params ) );

                // Put the elements of the parameter pack in reverse order using the right-to-left sequencing of the assignment operator
                int dummy = 0;
                (void)( ( *this << params, dummy ) = ... );
            }
        }

        Command( const CommandType type, std::vector<int> params )
            : std::vector<int>( std::move( params ) )
            , _type( type )
        {}

        CommandType GetType() const
        {
            return _type;
        }

        int GetNextValue();

        // Updates the specified PCG32 stream using the contents of this command. Returns the updated stream (or the original stream if
        // this command should not affect the stream).
        uint64_t updatePCG32Stream( uint64_t stream ) const;

        Command & operator<<( const int val );

    private:
        Command & operator>>( int & val );

        CommandType _type{ CommandType::SKIP };
    };

    enum class CommanderKind : uint8_t
    {
        None,
        Hero,
        Captain
    };

    struct Setup
    {
        int32_t tileIndex{ -1 };
        CommanderKind attackerCommander{ CommanderKind::None };
        CommanderKind defenderCommander{ CommanderKind::None };
        PlayerColor attackerColor{ PlayerColor::NONE };
        PlayerColor defenderColor{ PlayerColor::NONE };

        std::vector<uint8_t> attackerArmy;
        std::vector<uint8_t> defenderArmy;
        std::vector<uint8_t> attackerHero;
        std::vector<uint8_t> defenderHero;
        std::vector<uint8_t> castle;
    };

    struct TraceEntry
    {
        TraceEntry() = default;

        Command command;

        uint32_t turnNumber{ 0 };
        uint32_t currentUnitUid{ 0 };
        PlayerColor lastActiveUnitArmyColor{ PlayerColor::NONE };
        uint64_t randomState{ 0 };
        uint64_t randomStream{ 0 };

        TraceEntry( const Command & command_, const uint32_t turnNumber_, const uint32_t currentUnitUid_, const PlayerColor lastActiveUnitArmyColor_,
                    const uint64_t randomState_, const uint64_t randomStream_ )
            : command( command_ )
            , turnNumber( turnNumber_ )
            , currentUnitUid( currentUnitUid_ )
            , lastActiveUnitArmyColor( lastActiveUnitArmyColor_ )
            , randomState( randomState_ )
            , randomStream( randomStream_ )
        {}
    };

    struct Trace
    {
        uint64_t battleSeed{ 0 };
        Setup setup;
        std::vector<TraceEntry> entries;

        void clear()
        {
            entries.clear();
        }
    };

    struct CommandBatch
    {
        uint32_t turnNumber{ 0 };
        uint32_t unitUid{ 0 };
        std::vector<Command> commands;
    };

    // One decision batch is recorded for each unit turn before commands are
    // applied. It can be replayed on the authoritative arena by a host.
    using CommandBatchObserver = std::function<void( const CommandBatch & batch )>;

    struct Result;

    struct TraceObserver
    {
        // Called once per battle attempt before any command entries are
        // emitted. Spectators can start a session from this snapshot.
        std::function<void( uint64_t battleSeed, const Setup & setup )> onSetup;
        // Called for each applied command entry as soon as it is recorded.
        std::function<void( const TraceEntry & entry )> onEntry;
        // Called when the battle attempt has produced its final result.
        std::function<void( const Result & result )> onResult;
    };

    constexpr uint8_t battleTraceFormatVersion = 2;

    std::vector<uint8_t> serializeBattleTrace( const Trace & trace );
    bool deserializeBattleTrace( const std::vector<uint8_t> & buffer, Trace & trace );
    std::vector<uint8_t> serializeCommandBatches( const std::vector<CommandBatch> & batches );
    bool deserializeCommandBatches( const std::vector<uint8_t> & buffer, std::vector<CommandBatch> & batches );
}

namespace std
{
    template <>
    struct hash<Battle::CommandType>
    {
        std::size_t operator()( const Battle::CommandType key ) const noexcept
        {
            using BattleCommandTypeUnderlyingType = std::underlying_type_t<Battle::CommandType>;

            const std::hash<BattleCommandTypeUnderlyingType> hasher;

            return hasher( static_cast<BattleCommandTypeUnderlyingType>( key ) );
        }
    };
}
