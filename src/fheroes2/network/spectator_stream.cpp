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

#include "spectator_stream.h"

namespace Network
{
    BattleSpectatorStream::BattleSpectatorStream( const bool showInterface )
        : _showInterface( showInterface )
    {}

    BattleSpectatorStream::~BattleSpectatorStream() = default;

    void BattleSpectatorStream::reset()
    {
        _session.reset();
        _initialTrace = Battle::Trace{};
        _result = Battle::Result{};
        _active = false;
        _finished = false;
        _hasResult = false;
        _entryCount = 0;
    }

    bool BattleSpectatorStream::feed( const Battle::TraceEvent & event )
    {
        switch ( event.type ) {
        case Battle::TraceEventType::Setup: {
            if ( _active && !_finished ) {
                return false;
            }

            reset();
            _initialTrace.battleSeed = event.battleSeed;
            _initialTrace.setup = event.setup;

            _session = std::make_unique<Battle::SpectatorSession>( _showInterface );
            if ( !_session->start( _initialTrace ) ) {
                _session.reset();
                return false;
            }

            _active = true;
            return true;
        }
        case Battle::TraceEventType::Entry: {
            if ( !_active || _session == nullptr || _finished ) {
                return false;
            }

            _initialTrace.entries.push_back( event.entry );
            if ( !_session->feed( event.entry ) ) {
                return false;
            }
            ++_entryCount;

            if ( _session->isFinished() ) {
                _finished = true;
            }
            return true;
        }
        case Battle::TraceEventType::Result: {
            if ( !_active || _session == nullptr ) {
                return false;
            }

            _result = event.result;
            _hasResult = true;
            _finished = true;
            return true;
        }
        default:
            return false;
        }
    }

    bool BattleSpectatorStream::isActive() const
    {
        return _active;
    }

    bool BattleSpectatorStream::isFinished() const
    {
        return _finished;
    }

    bool BattleSpectatorStream::hasResult() const
    {
        return _hasResult;
    }

    uint32_t BattleSpectatorStream::receivedEntryCount() const
    {
        return _entryCount;
    }

    const Battle::Result & BattleSpectatorStream::result() const
    {
        return _result;
    }

    const Battle::Result & BattleSpectatorStream::simulatedResult() const
    {
        static const Battle::Result emptyResult;
        if ( _session == nullptr ) {
            return emptyResult;
        }
        return _session->getResult();
    }
}
