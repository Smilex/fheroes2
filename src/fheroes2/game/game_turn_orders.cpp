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

#include "game_turn_orders.h"

#include <algorithm>
#include <utility>

#include "heroes.h"
#include "maps.h"
#include "world.h"

HeroMoveOrder * TurnOrders::findHeroMove( const int32_t heroId )
{
    auto iter = std::find_if( heroMoves.begin(), heroMoves.end(), [heroId]( const HeroMoveOrder & order ) { return order.heroId == heroId; } );

    return ( iter == heroMoves.end() ? nullptr : &( *iter ) );
}

const HeroMoveOrder * TurnOrders::findHeroMove( const int32_t heroId ) const
{
    auto iter = std::find_if( heroMoves.begin(), heroMoves.end(), [heroId]( const HeroMoveOrder & order ) { return order.heroId == heroId; } );

    return ( iter == heroMoves.end() ? nullptr : &( *iter ) );
}

bool TurnResolutionResult::isPathBlocked( const int32_t heroId ) const
{
    return std::find( blockedHeroIds.begin(), blockedHeroIds.end(), heroId ) != blockedHeroIds.end();
}

bool collectHeroMoveOrder( TurnOrders & orders, const Heroes & hero, const int32_t destinationIndex )
{
    if ( !Maps::isValidAbsIndex( destinationIndex ) ) {
        return false;
    }

    if ( hero.GetColor() != orders.color || !hero.isActive() || !hero.MayStillMove( true, false ) ) {
        return false;
    }

    std::list<Route::Step> path = world.getPath( hero, destinationIndex );
    if ( path.empty() ) {
        removeHeroMoveOrder( orders, hero.GetID() );
        return false;
    }

    // Validate the path shape using the same Route::Path rules as local input.
    Route::Path preview( hero );
    preview.setPath( path );
    if ( !preview.isValidForMovement() ) {
        removeHeroMoveOrder( orders, hero.GetID() );
        return false;
    }

    if ( HeroMoveOrder * order = orders.findHeroMove( hero.GetID() ); order != nullptr ) {
        order->destinationIndex = destinationIndex;
        order->path = std::move( path );
        order->pathShown = true;
        return true;
    }

    HeroMoveOrder order;
    order.heroId = hero.GetID();
    order.destinationIndex = destinationIndex;
    order.path = std::move( path );
    orders.heroMoves.push_back( std::move( order ) );

    return true;
}

bool removeHeroMoveOrder( TurnOrders & orders, const int32_t heroId )
{
    const auto iter = std::find_if( orders.heroMoves.begin(), orders.heroMoves.end(), [heroId]( const HeroMoveOrder & order ) { return order.heroId == heroId; } );
    if ( iter == orders.heroMoves.end() ) {
        return false;
    }

    orders.heroMoves.erase( iter );
    return true;
}
