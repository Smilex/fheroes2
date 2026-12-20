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

#pragma once

#include <cstdint>
#include <memory>

#include "battle.h"

namespace Network
{
    // Consumes decoded Battle::TraceEvent frames from the network layer and
    // drives a Battle::SpectatorSession incrementally. The session is created
    // on the Setup frame and fed Entry frames as they arrive; the Result frame
    // finalizes metadata for UI/summary consumption.
    class BattleSpectatorStream final
    {
    public:
        explicit BattleSpectatorStream( bool showInterface = false );
        ~BattleSpectatorStream();

        BattleSpectatorStream( const BattleSpectatorStream & ) = delete;
        BattleSpectatorStream & operator=( const BattleSpectatorStream & ) = delete;

        bool feed( const Battle::TraceEvent & event );
        void reset();

        bool isActive() const;
        bool isFinished() const;
        bool hasResult() const;
        uint32_t receivedEntryCount() const;
        const Battle::Result & result() const;
        const Battle::Result & simulatedResult() const;

    private:
        bool _showInterface{ false };
        bool _active{ false };
        bool _finished{ false };
        bool _hasResult{ false };
        uint32_t _entryCount{ 0 };
        Battle::Result _result;
        Battle::Trace _initialTrace;
        std::unique_ptr<Battle::SpectatorSession> _session;
    };
}
