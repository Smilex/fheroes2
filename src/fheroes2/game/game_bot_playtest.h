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
#include <set>
#include <string>
#include <vector>

#include "battle.h"
#include "color.h"
#include "game_turn_orders.h"

namespace Game
{
    namespace Bot
    {
        // Collects legal player orders for one kingdom using only the same order
        // collection helpers as the adventure map input code. Does not mutate
        // the world or the given orders' unrelated state.
        void collectOrders( PlayerColor color, TurnOrders & orders, uint64_t seed, uint32_t day );
        // Collects only management orders (buildings, recruits, hero hiring) or
        // only hero movement orders. Used by adaptive network bot loops that
        // re-plan a hero's remaining movement after each live action.
        void collectManagementOrders( PlayerColor color, TurnOrders & orders );
        void collectHeroMoveOrders( PlayerColor color, TurnOrders & orders, uint64_t seed, uint32_t day,
                                    const std::set<int32_t> * excludedDestinations = nullptr );

        // Produces a deterministic answer for any resolution prompt forwarded to
        // a player, matching the decision format expected by the dialog code.
        std::vector<DecisionOrder> makeDecision( const ResolutionPrompt & prompt, uint64_t seed );

        // Supplies a battle command plan for a human-controlled unit through the
        // normal Battle::CommandProvider path.
        bool planBattleTurn( const Battle::Arena & arena, const Battle::Unit & unit, Battle::Actions & actions );
    }

    struct BotPlayOptions
    {
        std::string mapPath;
        uint32_t maxDays{ 7 };
        uint64_t seed{ 0x5F3759DFULL };
        // Zero selects every playable color on the map.
        uint8_t playerCount{ 0 };
    };

    struct BotPlayResult
    {
        uint32_t days{ 0 };
        uint64_t finalStateHash{ 0 };
        uint32_t ordersSubmitted{ 0 };
        uint32_t promptResponses{ 0 };
        uint32_t resolvedBattles{ 0 };
        uint32_t stalledDays{ 0 };
        bool gameEnded{ false };
    };

    // Runs a deterministic, headless game where every human color is played by
    // the bot through the normal order collection, decision prompt and battle
    // command paths. Returns false if the map cannot be loaded or configured.
    bool RunBotPlaytest( const BotPlayOptions & options, BotPlayResult & result );
}
