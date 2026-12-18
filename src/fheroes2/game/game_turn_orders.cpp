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
#include <cassert>
#include <utility>

#include "direction.h"
#include "game.h"
#include "heroes.h"
#include "maps.h"
#include "maps_tiles.h"
#include "settings.h"
#include "world.h"

PlayerOrder * TurnOrders::findHeroMove( const int32_t heroId )
{
    for ( auto iter = orders.rbegin(); iter != orders.rend(); ++iter ) {
        if ( iter->type == OrderType::MoveHero && iter->heroId == heroId ) {
            return &( *iter );
        }
    }

    return nullptr;
}

const PlayerOrder * TurnOrders::findHeroMove( const int32_t heroId ) const
{
    for ( auto iter = orders.crbegin(); iter != orders.crend(); ++iter ) {
        if ( iter->type == OrderType::MoveHero && iter->heroId == heroId ) {
            return &( *iter );
        }
    }

    return nullptr;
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

    if ( hero.GetColor() != orders.color || !hero.isActive() || !hero.MayStillMove( true, true ) ) {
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

    const MP2::MapObjectType destinationObjectType = world.getTile( destinationIndex ).getMainObjectType();
    const PlayerColor destinationObjectOwner = world.ColorCapturedObject( destinationIndex );

    if ( PlayerOrder * order = orders.findHeroMove( hero.GetID() ); order != nullptr ) {
        order->tileIndex = destinationIndex;
        order->path = std::move( path );
        order->pathShown = true;
        order->destinationObjectType = destinationObjectType;
        order->destinationObjectOwner = destinationObjectOwner;
        return true;
    }

    PlayerOrder order;
    order.type = OrderType::MoveHero;
    order.heroId = hero.GetID();
    order.tileIndex = destinationIndex;
    order.path = std::move( path );
    order.destinationObjectType = destinationObjectType;
    order.destinationObjectOwner = destinationObjectOwner;
    orders.orders.push_back( std::move( order ) );

    return true;
}

bool collectHeroActionOrder( TurnOrders & orders, const Heroes & hero, const OrderType type, const int32_t tileIndex, const int32_t spellId,
                             const int32_t targetIndex )
{
    if ( type == OrderType::MoveHero ) {
        return false;
    }

    if ( hero.GetColor() != orders.color || !hero.isActive() ) {
        return false;
    }

    PlayerOrder order;
    order.type = type;
    order.heroId = hero.GetID();
    order.tileIndex = ( tileIndex >= 0 ? tileIndex : hero.GetIndex() );
    order.spellId = spellId;
    order.targetIndex = targetIndex;
    orders.orders.push_back( order );

    return true;
}

bool removeHeroMoveOrder( TurnOrders & orders, const int32_t heroId )
{
    for ( auto iter = orders.orders.rbegin(); iter != orders.orders.rend(); ++iter ) {
        if ( iter->type == OrderType::MoveHero && iter->heroId == heroId ) {
            orders.orders.erase( std::next( iter ).base() );
            return true;
        }
    }

    return false;
}

bool isSimultaneousTurnMode( const Settings & conf )
{
    return conf.IsGameType( Game::TYPE_SIMULTANEOUS ) && conf.IsGameType( Game::TYPE_HOTSEAT );
}

std::list<Route::Step> prepareHeroMovePath( Heroes & hero, const PlayerOrder & order, bool & blocked )
{
    assert( order.type == OrderType::MoveHero );

    blocked = false;

    std::list<Route::Step> pathToUse;
    if ( order.path.empty() ) {
        blocked = true;
        return pathToUse;
    }

    const bool destinationChanged = ( world.getTile( order.tileIndex ).getMainObjectType() != order.destinationObjectType )
                                    || ( world.ColorCapturedObject( order.tileIndex ) != order.destinationObjectOwner );

    int32_t currentIndex = hero.GetIndex();
    const bool fromWater = hero.isShipMaster();

    for ( const Route::Step & step : order.path ) {
        const int32_t nextIndex = step.GetIndex();
        bool stepBlocked = false;

        if ( !Maps::isValidAbsIndex( nextIndex ) || step.GetFrom() != currentIndex ) {
            stepBlocked = true;
        }
        else {
            const int direction = Maps::GetDirection( currentIndex, nextIndex );
            if ( direction == Direction::UNKNOWN || direction == Direction::CENTER ) {
                stepBlocked = true;
            }
            else {
                const Maps::Tile & fromTile = world.getTile( currentIndex );
                const Maps::Tile & toTile = world.getTile( nextIndex );

                if ( !fromTile.isPassableTo( direction ) ) {
                    stepBlocked = true;
                }
                else if ( !toTile.isPassableFrom( Direction::Reflect( direction ), fromWater, true, hero.GetColor() ) ) {
                    stepBlocked = true;
                }
                else if ( toTile.getHero() != nullptr && toTile.getHero() != &hero ) {
                    // A tile occupied by another hero (for example, by player 0's resolved move) blocks the path.
                    stepBlocked = true;
                }
                else if ( nextIndex == order.tileIndex && destinationChanged ) {
                    // The target object/ownership changed (for example, a monster died or a mine was taken).
                    stepBlocked = true;
                }
            }
        }

        if ( stepBlocked ) {
            blocked = true;
            break;
        }

        pathToUse.push_back( step );
        currentIndex = nextIndex;
    }

    if ( !blocked && destinationChanged ) {
        blocked = true;
    }

    return pathToUse;
}
