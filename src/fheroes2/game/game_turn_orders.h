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
#include <list>
#include <vector>

#include "color.h"
#include "mp2.h"
#include "route.h"

class Heroes;
class Settings;

// A single human player's planned hero movement for one turn. Storing the path
// here keeps order collection independent from the World state.
struct HeroMoveOrder
{
    int32_t heroId{ -1 };
    int32_t destinationIndex{ -1 };
    std::list<Route::Step> path;
    bool pathShown{ true };
    MP2::MapObjectType destinationObjectType{ MP2::OBJ_NONE };
    PlayerColor destinationObjectOwner{ PlayerColor::NONE };
};

struct TurnOrders
{
    PlayerColor color{ PlayerColor::NONE };
    std::vector<HeroMoveOrder> heroMoves;

    void clear()
    {
        heroMoves.clear();
    }

    bool empty() const
    {
        return heroMoves.empty();
    }

    HeroMoveOrder * findHeroMove( const int32_t heroId );
    const HeroMoveOrder * findHeroMove( const int32_t heroId ) const;
};

struct TurnResolutionResult
{
    std::vector<int32_t> blockedHeroIds;

    bool isPathBlocked( const int32_t heroId ) const;
};

// Computes and stores a planned move for the hero without changing World or
// hero state. Replaces an existing order for the same hero.
bool collectHeroMoveOrder( TurnOrders & orders, const Heroes & hero, const int32_t destinationIndex );

bool removeHeroMoveOrder( TurnOrders & orders, const int32_t heroId );

bool isSimultaneousTurnMode( const Settings & conf );

// Validates a planned hero move against the current World state. Returns the
// usable path prefix (possibly truncated when blocked); sets 'blocked' to true
// when any part of the planned path is no longer valid.
std::list<Route::Step> prepareHeroMovePath( Heroes & hero, const HeroMoveOrder & order, bool & blocked );
