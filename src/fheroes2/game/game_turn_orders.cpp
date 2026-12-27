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
#include <iterator>
#include <utility>

#include "army.h"
#include "army_troop.h"
#include "artifact.h"
#include "castle.h"
#include "dialog.h"
#include "direction.h"
#include "game.h"
#include "game_io.h"
#include "game_network.h"
#include "game_over.h"
#include "heroes.h"
#include "kingdom.h"
#include "maps.h"
#include "maps_tiles.h"
#include "save_format_version.h"
#include "serialize.h"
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

namespace
{
    TurnResolutionResult * activeResolutionResult = nullptr;
    const std::vector<DecisionOrder> * providedResolutionDecisions = nullptr;
    size_t providedDecisionIndex = 0;
    const PlayerOrder * activeResolutionOrder = nullptr;
    PlayerColor activeResolutionOrderColor = PlayerColor::NONE;
    const Battle::TraceObserver * activeBattleObserver = nullptr;
    const HeroMoveObserver * activeHeroMoveObserverPtr = nullptr;
    const Battle::CommandProvider * activeBattleCommandProviderPtr = nullptr;
    const ResolutionPromptRequester * activePromptRequester = nullptr;

    bool isButtonChoice( const int buttons )
    {
        return ( buttons & ( Dialog::YES | Dialog::NO | Dialog::CANCEL ) ) != 0;
    }

    int defaultHeadlessButtonAnswer( const int buttons )
    {
        if ( buttons & Dialog::CANCEL ) {
            return Dialog::CANCEL;
        }
        if ( buttons & Dialog::NO ) {
            return Dialog::NO;
        }
        if ( buttons & Dialog::OK ) {
            return Dialog::OK;
        }
        return buttons & Dialog::BUTTONS;
    }

    void moveMeetingArtifacts( BagArtifacts & bagFrom, BagArtifacts & bagTo )
    {
        size_t toIdx = 0;

        for ( size_t fromIdx = 0; fromIdx < bagFrom.size(); ++fromIdx ) {
            if ( bagFrom[fromIdx].isValid() && bagFrom[fromIdx].GetID() != Artifact::MAGIC_BOOK ) {
                while ( toIdx < bagTo.size() ) {
                    if ( !bagTo[toIdx].isValid() ) {
                        break;
                    }

                    ++toIdx;
                }

                if ( toIdx == bagTo.size() ) {
                    break;
                }

                std::swap( bagFrom[fromIdx], bagTo[toIdx] );
            }
        }
    }

    void swapMeetingArtifacts( BagArtifacts & firstBag, BagArtifacts & secondBag )
    {
        const auto moveRemainingArtifact = []( BagArtifacts & from, BagArtifacts & to, const BagArtifacts::reverse_iterator & fromIter ) {
            if ( fromIter == from.rend() ) {
                return;
            }

            // If there is any artifact left that has not yet been moved, it is assumed that it goes first in the list of artifacts (in place of the missing Magic Book)
            assert( fromIter == std::prev( from.rend() ) );

            if ( !fromIter->isValid() ) {
                return;
            }

            assert( *fromIter != Artifact::MAGIC_BOOK );

            // Just try to put this artifact to the first empty slot (if any)
            if ( !to.PushArtifact( *fromIter ) ) {
                return;
            }

            fromIter->Reset();
        };

        for ( auto firstBagIter = firstBag.rbegin(), secondBagIter = secondBag.rbegin(); firstBagIter != firstBag.rend() && secondBagIter != secondBag.rend();
              ++firstBagIter, ++secondBagIter ) {
            // It is assumed that the only non-transferable artifact is a Magic Book, and that it always comes first in the list of artifacts
            if ( *firstBagIter == Artifact::MAGIC_BOOK ) {
                assert( firstBagIter == std::prev( firstBag.rend() ) );

                ++firstBagIter;
            }
            if ( *secondBagIter == Artifact::MAGIC_BOOK ) {
                assert( secondBagIter == std::prev( secondBag.rend() ) );

                ++secondBagIter;
            }

            if ( firstBagIter == firstBag.rend() ) {
                moveRemainingArtifact( secondBag, firstBag, secondBagIter );

                break;
            }
            if ( secondBagIter == secondBag.rend() ) {
                moveRemainingArtifact( firstBag, secondBag, firstBagIter );

                break;
            }

            std::swap( *firstBagIter, *secondBagIter );
        }
    }

    std::vector<uint8_t> serializeMeetingArmies( const Heroes & first, const Heroes & second )
    {
        RWStreamBuf buffer;
        buffer.setBigendian( true );
        buffer << first.GetArmy() << second.GetArmy();

        if ( buffer.fail() ) {
            return {};
        }

        return buffer.getRaw( 0 );
    }

    std::vector<uint8_t> serializeMeetingArtifacts( const Heroes & first, const Heroes & second )
    {
        RWStreamBuf buffer;
        buffer.setBigendian( true );
        buffer << first.GetBagArtifacts() << second.GetBagArtifacts();

        if ( buffer.fail() ) {
            return {};
        }

        return buffer.getRaw( 0 );
    }

    bool validateMeetingArmiesPayload( const std::vector<uint8_t> & payload, Heroes & first, Heroes & second )
    {
        if ( payload.empty() ) {
            return false;
        }

        ROStreamBuf stream( payload );
        stream.setBigendian( true );

        const uint16_t previousVersion = Game::GetVersionOfCurrentSaveFile();
        Game::SetVersionOfCurrentSaveFile( CURRENT_FORMAT_VERSION );

        Army firstArmy( &first );
        Army secondArmy( &second );
        stream >> firstArmy >> secondArmy;

        Game::SetVersionOfCurrentSaveFile( previousVersion );

        return !stream.fail() && stream.getRaw( 0 ).empty();
    }

    bool applyMeetingArmiesPayload( const std::vector<uint8_t> & payload, Heroes & first, Heroes & second )
    {
        if ( !validateMeetingArmiesPayload( payload, first, second ) ) {
            return false;
        }

        ROStreamBuf stream( payload );
        stream.setBigendian( true );

        const uint16_t previousVersion = Game::GetVersionOfCurrentSaveFile();
        Game::SetVersionOfCurrentSaveFile( CURRENT_FORMAT_VERSION );

        stream >> first.GetArmy() >> second.GetArmy();

        Game::SetVersionOfCurrentSaveFile( previousVersion );

        return !stream.fail();
    }

    bool applyMeetingArtifactsPayload( const std::vector<uint8_t> & payload, Heroes & first, Heroes & second )
    {
        if ( payload.empty() ) {
            return false;
        }

        ROStreamBuf stream( payload );
        stream.setBigendian( true );

        BagArtifacts firstBag;
        BagArtifacts secondBag;

        const auto readBag = [&stream]( BagArtifacts & bag ) {
            uint32_t count = 0;
            stream >> count;
            if ( stream.fail() || count != BagArtifacts::maxCapacity ) {
                return false;
            }

            for ( uint32_t i = 0; i < count; ++i ) {
                stream >> bag[i];
                if ( stream.fail() ) {
                    return false;
                }
            }

            return true;
        };

        if ( !readBag( firstBag ) || !readBag( secondBag ) || !stream.getRaw( 0 ).empty() ) {
            return false;
        }

        first.GetBagArtifacts() = std::move( firstBag );
        second.GetBagArtifacts() = std::move( secondBag );
        return true;
    }
}

ResolutionDecisionScope::ResolutionDecisionScope( TurnResolutionResult & result, const std::vector<DecisionOrder> * providedDecisions )
{
    activeResolutionResult = &result;
    providedResolutionDecisions = providedDecisions;
    providedDecisionIndex = 0;
}

ResolutionDecisionScope::~ResolutionDecisionScope()
{
    activeResolutionResult = nullptr;
    providedResolutionDecisions = nullptr;
    providedDecisionIndex = 0;
}

BattleTraceObserverScope::BattleTraceObserverScope( const Battle::TraceObserver * observer )
    : _previousObserver( activeBattleObserver )
{
    activeBattleObserver = observer;
}

BattleTraceObserverScope::~BattleTraceObserverScope()
{
    activeBattleObserver = _previousObserver;
}

const Battle::TraceObserver * activeBattleTraceObserver()
{
    return activeBattleObserver;
}

HeroMoveObserverScope::HeroMoveObserverScope( const HeroMoveObserver * observer )
    : _previousObserver( activeHeroMoveObserverPtr )
{
    activeHeroMoveObserverPtr = observer;
}

HeroMoveObserverScope::~HeroMoveObserverScope()
{
    activeHeroMoveObserverPtr = _previousObserver;
}

const HeroMoveObserver * activeHeroMoveObserver()
{
    return activeHeroMoveObserverPtr;
}

BattleCommandProviderScope::BattleCommandProviderScope( const Battle::CommandProvider * provider )
    : _previousProvider( activeBattleCommandProviderPtr )
{
    activeBattleCommandProviderPtr = provider;
}

BattleCommandProviderScope::~BattleCommandProviderScope()
{
    activeBattleCommandProviderPtr = _previousProvider;
}

const Battle::CommandProvider * activeBattleCommandProvider()
{
    return activeBattleCommandProviderPtr;
}

ResolutionPromptRequesterScope::ResolutionPromptRequesterScope( const ResolutionPromptRequester * requester )
    : _previousRequester( activePromptRequester )
{
    activePromptRequester = requester;
}

ResolutionPromptRequesterScope::~ResolutionPromptRequesterScope()
{
    activePromptRequester = _previousRequester;
}

std::optional<std::vector<DecisionOrder>> tryRequestResolutionPrompt( const ResolutionPrompt & prompt )
{
    if ( activePromptRequester == nullptr || !( *activePromptRequester ) ) {
        return std::nullopt;
    }

    return ( *activePromptRequester )( prompt );
}

ResolutionOrderScope::ResolutionOrderScope( const PlayerOrder & order, const PlayerColor color )
    : _previousOrder( activeResolutionOrder )
    , _previousColor( activeResolutionOrderColor )
{
    activeResolutionOrder = &order;
    activeResolutionOrderColor = color;
}

ResolutionOrderScope::~ResolutionOrderScope()
{
    activeResolutionOrder = _previousOrder;
    activeResolutionOrderColor = _previousColor;
}

std::optional<int> tryResolveDialogButtons( const int buttons, const std::string & header, const std::string & body )
{
    if ( buttons == 0 ) {
        if ( Game::isHeadlessMode() ) {
            return 0;
        }
        return std::nullopt;
    }

    if ( activePromptRequester != nullptr && *activePromptRequester ) {
        ResolutionPrompt prompt;
        prompt.type = ResolutionPromptType::TextButtons;
        prompt.buttons = buttons;
        prompt.header = header;
        prompt.body = body;
        const std::optional<std::vector<DecisionOrder>> forwarded = ( *activePromptRequester )( prompt );
        if ( forwarded.has_value() && forwarded->size() == 1 && forwarded->front().type == DecisionType::ButtonChoice
             && ( forwarded->front().value & buttons ) != 0 ) {
            recordDialogButtonDecision( buttons, forwarded->front().value );
            return forwarded->front().value;
        }
    }

    if ( !isButtonChoice( buttons ) ) {
        if ( !Game::isHeadlessMode() ) {
            return std::nullopt;
        }

        return defaultHeadlessButtonAnswer( buttons );
    }

    if ( providedResolutionDecisions != nullptr && providedDecisionIndex < providedResolutionDecisions->size() ) {
        const DecisionOrder & decision = ( *providedResolutionDecisions )[providedDecisionIndex];
        if ( decision.type == DecisionType::ButtonChoice && ( decision.value & buttons ) != 0 ) {
            ++providedDecisionIndex;
            if ( activeResolutionResult != nullptr ) {
                activeResolutionResult->decisions.push_back( decision );
            }
            return decision.value;
        }
    }

    if ( Game::isHeadlessMode() ) {
        return defaultHeadlessButtonAnswer( buttons );
    }

    return std::nullopt;
}

void recordDialogButtonDecision( const int buttons, const int result )
{
    if ( activeResolutionResult == nullptr || !isButtonChoice( buttons ) ) {
        return;
    }

    DecisionOrder decision;
    decision.type = DecisionType::ButtonChoice;
    decision.value = result;
    activeResolutionResult->decisions.push_back( decision );
}

bool consumeResolutionDecision( const DecisionType type, DecisionOrder & decision )
{
    if ( providedResolutionDecisions != nullptr && providedDecisionIndex < providedResolutionDecisions->size() ) {
        const DecisionOrder & provided = ( *providedResolutionDecisions )[providedDecisionIndex];
        if ( provided.type == type ) {
            ++providedDecisionIndex;
            decision = provided;
            if ( activeResolutionResult != nullptr ) {
                activeResolutionResult->decisions.push_back( provided );
            }
            return true;
        }
    }

    return false;
}

bool consumeResolutionDecisionSequence( const DecisionType type, std::vector<DecisionOrder> & decisions )
{
    decisions.clear();

    if ( providedResolutionDecisions == nullptr ) {
        return false;
    }

    while ( providedDecisionIndex < providedResolutionDecisions->size() ) {
        const DecisionOrder & provided = ( *providedResolutionDecisions )[providedDecisionIndex];
        if ( provided.type != type ) {
            break;
        }

        ++providedDecisionIndex;
        decisions.push_back( provided );
        if ( activeResolutionResult != nullptr ) {
            activeResolutionResult->decisions.push_back( provided );
        }
    }

    return !decisions.empty();
}

void recordResolutionDecision( const DecisionOrder & decision )
{
    if ( activeResolutionResult != nullptr ) {
        activeResolutionResult->decisions.push_back( decision );
    }
}

bool isResolutionDecisionRecordingActive()
{
    return activeResolutionResult != nullptr;
}

void recordResolvedBattle( const Battle::Trace & trace, const Battle::Result & result )
{
    if ( activeResolutionResult == nullptr || trace.setup.tileIndex < 0 ) {
        return;
    }

    ResolvedBattle battle;
    battle.playerColor = activeResolutionOrderColor;
    if ( activeResolutionOrder != nullptr ) {
        battle.initiatingOrderType = activeResolutionOrder->type;
        battle.initiatingHeroId = activeResolutionOrder->heroId;
    }
    battle.trace = trace;
    battle.result = result;
    activeResolutionResult->battles.push_back( std::move( battle ) );
}

bool isResolutionDecisionAutomationActive()
{
    return Game::isHeadlessMode() || ( providedResolutionDecisions != nullptr && providedDecisionIndex < providedResolutionDecisions->size() );
}

DecisionOrder makeMeetingActionDecision( const MeetingAction action, const uint32_t keepMonsterId )
{
    DecisionOrder decision;
    decision.type = DecisionType::MeetingAction;
    decision.value = static_cast<int32_t>( action );
    decision.count = keepMonsterId;
    return decision;
}

DecisionOrder makeMeetingStateDecision( const Heroes & first, const Heroes & second, const bool artifacts )
{
    DecisionOrder decision;
    decision.type = DecisionType::MeetingAction;
    decision.value = static_cast<int32_t>( artifacts ? MeetingAction::SyncArtifacts : MeetingAction::SyncArmies );
    decision.payload = artifacts ? serializeMeetingArtifacts( first, second ) : serializeMeetingArmies( first, second );
    return decision;
}

bool applyMeetingAction( Heroes & first, Heroes & second, const DecisionOrder & decision )
{
    if ( decision.type != DecisionType::MeetingAction || &first == &second ) {
        return false;
    }

    const MeetingAction action = static_cast<MeetingAction>( decision.value );

    switch ( action ) {
    case MeetingAction::MoveArmyToFirst:
        if ( !first.GetArmy().isValid() || !second.GetArmy().isValid() ) {
            return false;
        }
        first.GetArmy().MoveTroops( second.GetArmy(), static_cast<int>( decision.count ) );
        return true;
    case MeetingAction::MoveArmyToSecond:
        if ( !first.GetArmy().isValid() || !second.GetArmy().isValid() ) {
            return false;
        }
        second.GetArmy().MoveTroops( first.GetArmy(), static_cast<int>( decision.count ) );
        return true;
    case MeetingAction::SwapArmies:
        if ( !first.GetArmy().isValid() || !second.GetArmy().isValid() ) {
            return false;
        }
        first.GetArmy().SwapTroops( second.GetArmy() );
        return true;
    case MeetingAction::MoveArtifactsToFirst:
        moveMeetingArtifacts( second.GetBagArtifacts(), first.GetBagArtifacts() );
        return true;
    case MeetingAction::MoveArtifactsToSecond:
        moveMeetingArtifacts( first.GetBagArtifacts(), second.GetBagArtifacts() );
        return true;
    case MeetingAction::SwapArtifacts:
        swapMeetingArtifacts( first.GetBagArtifacts(), second.GetBagArtifacts() );
        return true;
    case MeetingAction::SyncArmies:
        return applyMeetingArmiesPayload( decision.payload, first, second );
    case MeetingAction::SyncArtifacts:
        return applyMeetingArtifactsPayload( decision.payload, first, second );
    default:
        break;
    }

    return false;
}

bool executeMeetingAction( Heroes & first, Heroes & second, const DecisionOrder & decision )
{
    if ( !applyMeetingAction( first, second, decision ) ) {
        return false;
    }

    recordResolutionDecision( decision );
    return true;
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

    if ( hero.GetColor() != orders.color || !hero.isActive() ) {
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

void removeAllHeroMoveOrders( TurnOrders & orders )
{
    orders.orders.erase( std::remove_if( orders.orders.begin(), orders.orders.end(),
                                         []( const PlayerOrder & order ) { return order.type == OrderType::MoveHero; } ),
                         orders.orders.end() );
}

bool isHeroMoveOrderPathValid( const Heroes & hero, const PlayerOrder & order )
{
    if ( order.type != OrderType::MoveHero || order.path.empty() || !Maps::isValidAbsIndex( order.tileIndex ) ) {
        return false;
    }

    int32_t currentIndex = hero.GetIndex();
    if ( currentIndex < 0 ) {
        return false;
    }

    for ( const Route::Step & step : order.path ) {
        if ( step.GetFrom() != currentIndex || !Maps::isValidAbsIndex( step.GetIndex() ) ) {
            return false;
        }
        currentIndex = step.GetIndex();
    }

    return currentIndex == order.tileIndex;
}

void refreshHeroMoveOrders( TurnOrders & orders )
{
    World & currentWorld = World::Get();

    for ( auto iter = orders.orders.begin(); iter != orders.orders.end(); ) {
        if ( iter->type != OrderType::MoveHero ) {
            ++iter;
            continue;
        }

        Heroes * hero = currentWorld.GetHeroes( iter->heroId );
        if ( hero == nullptr || hero->GetColor() != orders.color || !hero->isActive() ) {
            iter = orders.orders.erase( iter );
            continue;
        }

        if ( isHeroMoveOrderPathValid( *hero, *iter ) ) {
            ++iter;
            continue;
        }

        if ( !Maps::isValidAbsIndex( iter->tileIndex ) || iter->tileIndex == hero->GetIndex() ) {
            iter = orders.orders.erase( iter );
            continue;
        }

        std::list<Route::Step> path = currentWorld.getPath( *hero, iter->tileIndex );
        Route::Path preview( *hero );
        preview.setPath( path );
        if ( path.empty() || !preview.isValidForMovement() ) {
            iter = orders.orders.erase( iter );
            continue;
        }

        iter->path = std::move( path );
        ++iter;
    }
}

namespace
{
    TurnOrders * activeOrders = nullptr;
    uint32_t nextLiveOrderId = 1;

    void appendRecordedOrder( PlayerOrder && order )
    {
        if ( activeOrders == nullptr ) {
            return;
        }

        activeOrders->orders.push_back( std::move( order ) );
        if ( !Settings::Get().IsGameType( Game::TYPE_NETWORK ) || activeOrders->color == PlayerColor::NONE ) {
            return;
        }

        // Management actions are streamed immediately so other players see
        // building, recruitment and army changes without waiting for End Turn.
        // Keep the local preview order until the host acknowledges it (clients)
        // or remove it after queuing the authoritative host action, so unrelated
        // remote updates never forget the player's intended action and the final
        // batch cannot replay it twice.
        PlayerOrder & recorded = activeOrders->orders.back();
        recorded.clientOrderId = nextLiveOrderId++;
        if ( !Game::requestNetworkLiveOrder( activeOrders->color, recorded ) ) {
            recorded.clientOrderId = 0;
            return;
        }
        if ( Game::isNetworkHost() && !Game::isNetworkClient() ) {
            activeOrders->orders.pop_back();
        }
    }

    std::vector<uint8_t> serializePayload( const Army & army )
    {
        RWStreamBuf buffer;
        buffer.setBigendian( true );
        buffer << army;
        if ( buffer.fail() ) {
            return {};
        }
        return buffer.getRaw( 0 );
    }

    std::vector<uint8_t> serializePayload( const BagArtifacts & artifacts )
    {
        RWStreamBuf buffer;
        buffer.setBigendian( true );
        buffer << artifacts;
        if ( buffer.fail() ) {
            return {};
        }
        return buffer.getRaw( 0 );
    }

    void setPayloadOrder( PlayerOrder & order, std::vector<uint8_t> payload )
    {
        if ( payload.empty() ) {
            return;
        }
        order.payload = std::move( payload );
    }


}

void setActiveOrderCollection( TurnOrders * orders )
{
    activeOrders = orders;
}

TurnOrders * activeOrderCollection()
{
    return activeOrders;
}

void recordCastleBuildOrder( const Castle & castle, const uint32_t buildingType )
{
    if ( activeOrders == nullptr ) {
        return;
    }

    PlayerOrder order;
    order.type = OrderType::BuildCastle;
    order.tileIndex = castle.GetIndex();
    order.objectIndex = static_cast<int32_t>( buildingType );
    appendRecordedOrder( std::move( order ) );
}

void recordCastleRecruitMonsterOrder( const Castle & castle, const Troop & troop )
{
    if ( activeOrders == nullptr ) {
        return;
    }

    PlayerOrder order;
    order.type = OrderType::RecruitCastleMonster;
    order.tileIndex = castle.GetIndex();
    order.objectIndex = troop.GetID();
    order.count = troop.GetCount();
    appendRecordedOrder( std::move( order ) );
}

void recordCastleRecruitHeroOrder( const Castle & castle, const Heroes & hero )
{
    if ( activeOrders == nullptr ) {
        return;
    }

    PlayerOrder order;
    order.type = OrderType::RecruitCastleHero;
    order.tileIndex = castle.GetIndex();
    order.targetIndex = hero.GetID();
    appendRecordedOrder( std::move( order ) );
}

void recordCastleBuyBoatOrder( const Castle & castle )
{
    if ( activeOrders == nullptr ) {
        return;
    }

    PlayerOrder order;
    order.type = OrderType::BuyCastleBoat;
    order.tileIndex = castle.GetIndex();
    appendRecordedOrder( std::move( order ) );
}

void recordHeroBuySpellBookOrder( const Heroes & hero, const Castle & castle )
{
    if ( activeOrders == nullptr ) {
        return;
    }

    PlayerOrder order;
    order.type = OrderType::BuySpellBook;
    order.heroId = hero.GetID();
    order.tileIndex = castle.GetIndex();
    appendRecordedOrder( std::move( order ) );
}

void recordMarketplaceTradeOrder( const Kingdom & kingdom, const int resourceFrom, const int resourceTo, const uint32_t countSell, const uint32_t countBuy )
{
    // A forwarded resolution dialog can be shown while the owning client is
    // still collecting turn orders (for example during a live move). In that
    // case the dialog choice belongs to the active resolution result, not to
    // the local order collection list.
    if ( !isResolutionDecisionRecordingActive() && activeOrders != nullptr ) {
        if ( kingdom.GetColor() != activeOrders->color ) {
            return;
        }

        PlayerOrder order;
        order.type = OrderType::MarketplaceTrade;
        order.objectIndex = resourceFrom;
        order.secondaryIndex = resourceTo;
        order.count = countSell;
        order.count2 = countBuy;
        appendRecordedOrder( std::move( order ) );
        return;
    }

    DecisionOrder decision;
    decision.type = DecisionType::MarketplaceTrade;
    decision.objectIndex = resourceFrom;
    decision.secondaryIndex = resourceTo;
    decision.count = countSell;
    decision.count2 = countBuy;
    recordResolutionDecision( decision );
}

void recordHeroDismissOrder( const Heroes & hero, const int reason )
{
    if ( activeOrders == nullptr ) {
        return;
    }

    PlayerOrder order;
    order.type = OrderType::DismissHero;
    order.heroId = hero.GetID();
    order.count = static_cast<uint32_t>( reason );
    appendRecordedOrder( std::move( order ) );
}

void recordCastleArmyStateOrder( const Castle & castle )
{
    if ( activeOrders == nullptr ) {
        return;
    }

    PlayerOrder order;
    order.type = OrderType::SetCastleArmy;
    order.tileIndex = castle.GetIndex();
    setPayloadOrder( order, serializePayload( castle.GetArmy() ) );
    appendRecordedOrder( std::move( order ) );
}

void recordHeroArmyStateOrder( const Heroes & hero )
{
    if ( activeOrders == nullptr ) {
        return;
    }

    PlayerOrder order;
    order.type = OrderType::SetHeroArmy;
    order.heroId = hero.GetID();
    setPayloadOrder( order, serializePayload( hero.GetArmy() ) );
    appendRecordedOrder( std::move( order ) );
}

void recordHeroArtifactsStateOrder( const Heroes & hero )
{
    if ( activeOrders == nullptr ) {
        return;
    }

    PlayerOrder order;
    order.type = OrderType::SetHeroArtifacts;
    order.heroId = hero.GetID();
    setPayloadOrder( order, serializePayload( hero.GetBagArtifacts() ) );
    appendRecordedOrder( std::move( order ) );
}

void recordCastleArmyBarChange( const Castle & castle, const Heroes * guestHero )
{
    recordCastleArmyStateOrder( castle );

    if ( guestHero != nullptr ) {
        recordHeroArmyStateOrder( *guestHero );
    }
}

bool applyMarketplaceTrade( Kingdom & kingdom, const int resourceFrom, const int resourceTo, const uint32_t countSell, const uint32_t countBuy )
{
    const Funds payment( resourceFrom, countSell );
    if ( !kingdom.AllowPayment( payment ) ) {
        return false;
    }

    kingdom.OddFundsResource( payment );
    kingdom.AddFundsResource( Funds( resourceTo, countBuy ) );
    return true;
}

bool executeMarketplaceTrade( Kingdom & kingdom, const int resourceFrom, const int resourceTo, const uint32_t countSell, const uint32_t countBuy )
{
    if ( !applyMarketplaceTrade( kingdom, resourceFrom, resourceTo, countSell, countBuy ) ) {
        return false;
    }

    recordMarketplaceTradeOrder( kingdom, resourceFrom, resourceTo, countSell, countBuy );
    return true;
}

void setHeroArmySpreadFormation( Heroes & hero, const bool spread )
{
    hero.GetArmy().SetSpreadFormation( spread );
    recordHeroArmyStateOrder( hero );
}

void setCastleArmySpreadFormation( Castle & castle, const bool spread )
{
    castle.GetArmy().SetSpreadFormation( spread );
    recordCastleArmyStateOrder( castle );
}

void swapCastleAndHeroArmies( Castle & castle, Heroes & hero )
{
    hero.GetArmy().SwapTroops( castle.GetArmy() );
    recordCastleArmyBarChange( castle, &hero );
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
                else if ( const Heroes * otherHero = toTile.getHero(); otherHero != nullptr && otherHero != &hero ) {
                    // A tile occupied by another hero blocks the path unless it is the
                    // final step used to meet another hero of the same player.
                    if ( otherHero->GetColor() != hero.GetColor() || nextIndex != order.tileIndex ) {
                        stepBlocked = true;
                    }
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

bool isHeroMoveVisibleForColors( const Heroes & hero, const PlayerOrder & order, const PlayerColorsSet colors )
{
    if ( order.type != OrderType::MoveHero || colors == 0 ) {
        return false;
    }

    if ( Maps::isTileVisibleForColors( hero.GetIndex(), colors ) ) {
        return true;
    }

    if ( !order.path.empty() && Maps::isTileVisibleForColors( order.path.front().GetIndex(), colors ) ) {
        return true;
    }

    return false;
}

OStreamBase & operator<<( OStreamBase & stream, const PlayerOrder & order )
{
    stream << static_cast<uint8_t>( order.type ) << order.heroId << order.tileIndex << order.spellId << order.targetIndex << order.objectIndex << order.secondaryIndex
           << order.count << order.count2 << order.path << order.pathShown << order.payload << order.destinationObjectType << order.destinationObjectOwner
           << order.clientOrderId;

    return stream;
}

IStreamBase & operator>>( IStreamBase & stream, PlayerOrder & order )
{
    uint8_t type = 0;
    stream >> type;

    order.type = static_cast<OrderType>( type );
    stream >> order.heroId >> order.tileIndex >> order.spellId >> order.targetIndex >> order.objectIndex >> order.secondaryIndex >> order.count >> order.count2
        >> order.path >> order.pathShown >> order.payload >> order.destinationObjectType >> order.destinationObjectOwner;
    stream >> order.clientOrderId;

    return stream;
}

OStreamBase & operator<<( OStreamBase & stream, const TurnOrders & orders )
{
    stream << orders.color << orders.orders;

    return stream;
}

IStreamBase & operator>>( IStreamBase & stream, TurnOrders & orders )
{
    stream >> orders.color >> orders.orders;

    return stream;
}

std::vector<uint8_t> serializeTurnOrders( const TurnOrders & orders )
{
    RWStreamBuf buffer;
    buffer.setBigendian( true );
    buffer << turnOrdersFormatVersion << orders;

    if ( buffer.fail() ) {
        return {};
    }

    return buffer.getRaw( 0 );
}

bool deserializeTurnOrders( const std::vector<uint8_t> & buffer, TurnOrders & orders )
{
    if ( buffer.empty() ) {
        return false;
    }

    ROStreamBuf stream( buffer );
    stream.setBigendian( true );

    uint8_t version = 0;
    stream >> version;

    if ( stream.fail() || version != turnOrdersFormatVersion ) {
        return false;
    }

    orders.clear();
    stream >> orders;

    if ( stream.fail() ) {
        return false;
    }

    // Reject trailing bytes after a valid order payload.
    return stream.getRaw( 0 ).empty();
}

SimultaneousTurnSessionResult RunSimultaneousTurnSession( const std::vector<PlayerColor> & humanColors, const bool isLoadedFromSave, const bool interactiveResolution,
                                                          SimultaneousTurnSessionCallbacks callbacks )
{
    SimultaneousTurnSessionResult sessionResult;

    if ( humanColors.empty() ) {
        return sessionResult;
    }

    const std::vector<uint8_t> preOrderState = Game::SerializeWorldState();

    struct HumanWindow
    {
        TurnOrders orders;
    };

    std::vector<HumanWindow> windows;

    const auto restorePreOrderState = [&]() -> bool {
        setActiveOrderCollection( nullptr );

        if ( preOrderState.empty() || !Game::DeserializeWorldState( preOrderState ) ) {
            return false;
        }

        if ( callbacks.afterStateRestore ) {
            callbacks.afterStateRestore();
        }

        return true;
    };

    fheroes2::GameMode mode = fheroes2::GameMode::END_TURN;

    for ( const PlayerColor playerColor : humanColors ) {
        if ( !windows.empty() && !restorePreOrderState() ) {
            sessionResult.mode = fheroes2::GameMode::MAIN_MENU;
            return sessionResult;
        }

        if ( !World::Get().GetKingdom( playerColor ).isPlay() ) {
            continue;
        }

        HumanWindow window;
        window.orders.color = playerColor;

        setActiveOrderCollection( &window.orders );
        mode = callbacks.collectOrders( playerColor, window.orders, isLoadedFromSave && windows.empty() );
        setActiveOrderCollection( nullptr );

        if ( mode != fheroes2::GameMode::END_TURN ) {
            break;
        }

        sessionResult.collectedColors.push_back( playerColor );
        windows.push_back( std::move( window ) );
    }

    if ( mode == fheroes2::GameMode::END_TURN ) {
        if ( !restorePreOrderState() ) {
            sessionResult.mode = fheroes2::GameMode::MAIN_MENU;
            return sessionResult;
        }

        for ( HumanWindow & window : windows ) {
            if ( window.orders.empty() ) {
                sessionResult.resolutionResults.emplace_back();
                continue;
            }

            if ( callbacks.beforeResolve ) {
                callbacks.beforeResolve( window.orders.color );
            }

            TurnResolutionResult resolutionResult;
            mode = Game::ResolveTurnOrders( window.orders, resolutionResult, interactiveResolution );
            sessionResult.resolutionResults.push_back( std::move( resolutionResult ) );

            if ( mode == fheroes2::GameMode::CANCEL ) {
                mode = GameOver::Result::Get().checkGameOver();
                if ( mode == fheroes2::GameMode::CANCEL ) {
                    mode = fheroes2::GameMode::END_TURN;
                }
            }

            if ( mode != fheroes2::GameMode::END_TURN ) {
                break;
            }
        }
    }

    sessionResult.mode = mode;
    return sessionResult;
}
