/***************************************************************************
 *   fheroes2: https://github.com/ihhub/fheroes2                           *
 *   Copyright (C) 2019 - 2026                                             *
 *                                                                         *
 *   Free Heroes2 Engine: http://sourceforge.net/projects/fheroes2         *
 *   Copyright (C) 2010 by Andrey Afletdinov <fheroes2@gmail.com>          *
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

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "battle_command.h"

class Army;

namespace Battle
{
    class Arena;
    class Actions;
    class Unit;

    using CommandProvider = std::function<bool( const Arena & arena, const Unit & unit, Actions & actions )>;

    enum
    {
        RESULT_LOSS = 0x01,
        RESULT_RETREAT = 0x02,
        RESULT_SURRENDER = 0x04,
        RESULT_WINS = 0x80
    };

    struct Result
    {
        uint32_t attacker{ 0 };
        uint32_t defender{ 0 };
        uint32_t attackerExperience{ 0 };
        uint32_t defenderExperience{ 0 };
        uint32_t numOfDeadUnitsForNecromancy{ 0 };

        bool isAttackerWin() const;
        bool isDefenderWin() const;

        uint32_t getAttackerResult() const;
        uint32_t getDefenderResult() const;

        uint32_t getAttackerExperience() const
        {
            return attackerExperience;
        }

        uint32_t getDefenderExperience() const
        {
            return defenderExperience;
        }
    };

    enum class TraceEventType : uint8_t
    {
        Setup,
        Entry,
        Result
    };

    struct TraceEvent
    {
        TraceEventType type{ TraceEventType::Setup };
        uint64_t battleSeed{ 0 };
        Setup setup;
        TraceEntry entry;
        Result result;
    };

    constexpr uint8_t battleTraceEventFormatVersion = 2;
    constexpr uint32_t battleTraceEventMaxPayloadSize = 16U * 1024U * 1024U;

    std::vector<uint8_t> serializeTraceEvent( const TraceEvent & event );
    bool deserializeTraceEvent( const std::vector<uint8_t> & frame, TraceEvent & event );

    enum class TraceEventDecodeStatus : uint8_t
    {
        EventReady,
        NeedMoreData,
        Invalid
    };

    class TraceEventDecoder final
    {
    public:
        void feed( const uint8_t * data, const size_t size );
        void feed( const std::vector<uint8_t> & bytes );
        TraceEventDecodeStatus nextEvent( TraceEvent & event );
        bool hasError() const
        {
            return _error;
        }
        void reset();

    private:
        std::vector<uint8_t> _buffer;
        bool _error{ false };
    };

    Result Loader( Army & attackingArmy, Army & defendingArmy, const int32_t tileIndex, Trace * trace = nullptr, const TraceObserver * observer = nullptr,
                   const CommandProvider * commandProvider = nullptr );
    // Replays a recorded trace. When 'showInterface' is true, Arena renders the
    // battle with the normal battle UI in spectator mode: no HumanTurn or local
    // command input is processed, and UI-only commands are skipped.
    Result Replay( Army & attackingArmy, Army & defendingArmy, const int32_t tileIndex, const Trace & trace, const bool showInterface = false );
    Result Replay( const Trace & trace, const bool showInterface = false );
    // Replays a recorded trace and shows the battle summary dialog. Used by
    // network clients to present the outcome of an auto-resolved battle that
    // was executed on the authoritative host. Returns true only if the caller
    // requested a manual restart via the dialog.
    bool ShowBattleSummary( const Trace & trace, const Result & result, const bool allowToRestart = false );
    // Runs a battle interactively from a setup snapshot. Used by a network
    // client to play its own manual battle while recording command batches for
    // deterministic replay on the authoritative host.
    Result RunInteractiveSnapshot( const Trace & setupTrace, std::vector<CommandBatch> & batches, PlayerColor ownerColor,
                                   const TraceObserver * observer = nullptr );

    // Incremental battle playback session for live spectators. Start with a
    // setup snapshot (and optional past entries for late join), then feed each
    // newly emitted TraceEntry as it arrives.
    class SpectatorSession
    {
    public:
        explicit SpectatorSession( const bool showInterface = false );
        ~SpectatorSession();

        SpectatorSession( const SpectatorSession & ) = delete;
        SpectatorSession & operator=( const SpectatorSession & ) = delete;

        bool start( const Trace & trace );
        bool feed( const TraceEntry & entry );
        bool feed( const std::vector<TraceEntry> & entries );

        bool isStarted() const;
        bool isFinished() const;
        bool isQuickCombatResolved() const;
        const Result & getResult() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> _impl;
    };

    // Client-side battle session used by network participants. The session
    // mirrors authoritative battle trace entries and, whenever the host asks
    // for this client's unit turn, collects commands from the local battle UI
    // (or the AI when auto combat is active for this player). Commands are sent
    // back to the host rather than applied locally; the resulting trace entries
    // return through the normal event stream.
    class InteractiveSession
    {
    public:
        explicit InteractiveSession( bool showInterface = false );
        ~InteractiveSession();

        InteractiveSession( const InteractiveSession & ) = delete;
        InteractiveSession & operator=( const InteractiveSession & ) = delete;

        bool start( const Trace & setupTrace );
        bool feed( const TraceEntry & entry );
        bool prepareTurn( uint32_t turnNumber, uint32_t unitUid, PlayerColor lastActiveUnitArmyColor );
        bool collectTurnActions( Actions & actions );

        bool isStarted() const;
        bool isFinished() const;
        bool isQuickCombatResolved() const;
        const Result & getResult() const;
        void showResult( const Result & result, bool showSummary ) const;

    private:
        struct Impl;
        std::unique_ptr<Impl> _impl;
    };

    struct TargetInfo
    {
        Unit * defender = nullptr;
        uint32_t damage = 0;
        uint32_t killed = 0;
        bool resist = false;

        TargetInfo() = default;

        explicit TargetInfo( Unit * def )
            : defender( def )
        {}

        static bool isFinishAnimFrame( const TargetInfo & info );
    };

    struct TargetsInfo : public std::vector<TargetInfo>
    {};

    enum MonsterState : uint32_t
    {
        TR_RETALIATED = 0x00000001,
        TR_MOVED = 0x00000002,
        TR_SKIP = 0x00000004,

        TELEPORT_ABILITY = 0x00000008,

        LUCK_GOOD = 0x00000100,
        LUCK_BAD = 0x00000200,
        MORALE_GOOD = 0x00000400,
        MORALE_BAD = 0x00000800,

        CAP_TOWER = 0x00001000,
        CAP_SUMMONELEM = 0x00002000,
        CAP_MIRROROWNER = 0x00004000,
        CAP_MIRRORIMAGE = 0x00008000,

        // UNUSED = 0x00010000,

        SP_BLOODLUST = 0x00020000,
        SP_BLESS = 0x00040000,
        SP_HASTE = 0x00080000,
        SP_SHIELD = 0x00100000,
        SP_STONESKIN = 0x00200000,
        SP_DRAGONSLAYER = 0x00400000,
        SP_STEELSKIN = 0x00800000,

        SP_ANTIMAGIC = 0x01000000,

        SP_CURSE = 0x02000000,
        SP_SLOW = 0x04000000,
        SP_BERSERKER = 0x08000000,
        SP_HYPNOTIZE = 0x10000000,
        SP_BLIND = 0x20000000,
        SP_PARALYZE = 0x40000000,
        SP_STONE = 0x80000000,

        IS_GOOD_MAGIC = SP_BLOODLUST | SP_BLESS | SP_HASTE | SP_SHIELD | SP_STONESKIN | SP_DRAGONSLAYER | SP_STEELSKIN,
        IS_BAD_MAGIC = SP_CURSE | SP_SLOW | SP_BERSERKER | SP_HYPNOTIZE | SP_BLIND | SP_PARALYZE | SP_STONE,
        IS_MAGIC = IS_GOOD_MAGIC | IS_BAD_MAGIC | SP_ANTIMAGIC,

        IS_PARALYZE_MAGIC = SP_PARALYZE | SP_STONE,
        IS_MIND_MAGIC = SP_BERSERKER | SP_HYPNOTIZE | SP_BLIND | SP_PARALYZE,
    };

    enum class CastleDefenseStructure : int
    {
        NONE = 0,
        WALL1 = 1,
        WALL2 = 2,
        WALL3 = 3,
        WALL4 = 4,
        TOWER1 = 5,
        TOWER2 = 6,
        BRIDGE = 7,
        CENTRAL_TOWER = 8,
        TOP_BRIDGE_TOWER = 9,
        BOTTOM_BRIDGE_TOWER = 10
    };
}
