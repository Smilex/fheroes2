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
#include <string>

namespace Game
{
    struct NetworkBotOptions
    {
        enum class Mode : uint8_t
        {
            Host,
            Join
        };

        Mode mode{ Mode::Host };
        // Map path in host mode; host address in join mode.
        std::string mapOrAddress;
        uint16_t port{ 24567 };
        uint32_t maxDays{ 7 };
        uint64_t seed{ 0x5F3759DFULL };
        uint8_t playerCount{ 2 };
        std::string playerName;
        uint32_t timeoutSeconds{ 60 };
        // Fault injection for join clients: drop before submitting orders for
        // this 1-based turn, and/or before answering the first resolution
        // prompt. The client then reconnects using its reserved slot/token.
        uint32_t dropOnTurn{ 0 };
        bool dropOnDecision{ false };
        // Join-mode clients can submit hero movement orders one at a time as
        // host-authoritative live moves, with a delay between them, matching
        // interactive player behavior for host UI and animation testing.
        bool liveMoves{ false };
        uint32_t liveMoveDelayMs{ 250 };
    };

    struct NetworkBotResult
    {
        uint32_t days{ 0 };
        uint64_t finalStateHash{ 0 };
        uint32_t ordersSubmitted{ 0 };
        uint32_t promptResponses{ 0 };
        uint32_t resolvedBattles{ 0 };
        uint32_t hashMatches{ 0 };
        uint32_t hashMismatches{ 0 };
        uint32_t resyncsStarted{ 0 };
        uint32_t resyncsCompleted{ 0 };
        uint32_t resyncFailures{ 0 };
        uint32_t reconnects{ 0 };
        bool gameEnded{ false };
    };

    // Runs one headless bot player over GameNetworkingSockets. Host mode plays
    // the local color, waits for remote bot clients, resolves turns and drives
    // AI colors. Join mode joins a host, submits local bot orders through the
    // normal client session, answers forwarded prompts and reports state hashes.
    bool RunNetworkBotPlaytest( const NetworkBotOptions & options, NetworkBotResult & result );
}
