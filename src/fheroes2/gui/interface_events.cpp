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

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <functional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "artifact.h"
#include "artifact_ultimate.h"
#include "audio.h"
#include "audio_manager.h"
#include "castle.h"
#include "dialog.h"
#include "dialog_selectitems.h"
#include "dialog_system_options.h"
#include "direction.h"
#include "game.h"
#include "game_delays.h"
#include "game_interface.h" // IWYU pragma: associated
#include "game_io.h"
#include "game_mode.h"
#include "game_network.h"
#include "game_over.h"
#include "game_turn_orders.h"
#include "heroes.h"
#include "image.h"
#include "interface_base.h"
#include "interface_buttons.h"
#include "interface_gamearea.h"
#include "interface_icons.h"
#include "interface_radar.h"
#include "interface_status.h"
#include "kingdom.h"
#include "logging.h"
#include "m82.h"
#include "maps.h"
#include "maps_tiles.h"
#include "mp2.h"
#include "mus.h"
#include "players.h"
#include "puzzle.h"
#include "route.h"
#include "screen.h"
#include "settings.h"
#include "spell.h"
#include "spell_book.h"
#include "system.h"
#include "tools.h"
#include "translations.h"
#include "ui_dialog.h"
#include "ui_tool.h"
#include "view_world.h"
#include "world.h"

void Interface::AdventureMap::ShowPathOrStartMoveHero( Heroes * hero, const int32_t destinationIdx )
{
    if ( hero == nullptr || !Maps::isValidAbsIndex( destinationIdx ) ) {
        return;
    }

    assert( !hero->Modes( Heroes::ENABLEMOVE ) );

    if ( _activeOrders != nullptr ) {
        const PlayerOrder * existing = _activeOrders->findHeroMove( hero->GetID() );
        if ( existing != nullptr && existing->tileIndex == destinationIdx ) {
            if ( _ordersAreDeferred ) {
                submitActiveNetworkLiveMove( *hero );
            }
            else if ( !existing->path.empty() && hero->MayStillMove( false, true ) ) {
                _resolveOrdersRequested = true;
            }

            return;
        }

        if ( collectHeroMoveOrder( *_activeOrders, *hero, destinationIdx ) ) {
            if ( const PlayerOrder * order = _activeOrders->findHeroMove( hero->GetID() ); order != nullptr ) {
                storePlannedHeroPath( hero->GetColor(), *order );
            }

            DEBUG_LOG( DBG_GAME, DBG_TRACE,
                       hero->GetName() << ", distance: " << world.getDistance( *hero, destinationIdx ) << ", orders: " << _activeOrders->orders.size() )
        }
        else {
            removePlannedHeroPath( hero->GetID() );
        }

        _gameArea.SetRedraw();
        _buttonsPanel.setRedraw();

        return;
    }

    const Route::Path & path = hero->GetPath();

    // Calculate and show the hero's path
    if ( path.GetDestinationIndex() != destinationIdx ) {
        hero->calculatePath( destinationIdx );

        DEBUG_LOG( DBG_GAME, DBG_TRACE, hero->GetName() << ", distance: " << world.getDistance( *hero, destinationIdx ) << ", route: " << path.String() )

        _gameArea.SetRedraw();
        _buttonsPanel.setRedraw();
    }
    // Start the hero's movement
    else if ( path.isValidForMovement() && hero->MayStillMove( false, true ) ) {
        _startHeroMove( *hero );
    }
}

void Interface::AdventureMap::MoveHeroFromArrowKeys( Heroes & hero, const int direction )
{
    const int32_t heroIndex = hero.GetIndex();

    if ( !Maps::isValidDirection( heroIndex, direction ) ) {
        return;
    }

    const int32_t dstIndex = Maps::GetDirectionIndex( heroIndex, direction );
    const Maps::Tile & tile = world.getTile( dstIndex );

    if ( !tile.isPassableFrom( Direction::CENTER, hero.isShipMaster(), false, hero.GetColor() ) ) {
        return;
    }

    ShowPathOrStartMoveHero( &hero, dstIndex );
}

void Interface::AdventureMap::_startHeroMove( Heroes & hero )
{
    SetFocus( &hero, true );
    RedrawFocus();

    hero.SetMove( true );

    // We pass this delay to start hero moving immediately and set all the variables needed to handle game events correctly
    // and to stop handling mouse click events until hero stops. Otherwise there could be a rare case
    // when double click is faster than this delay and the second click will also be handled which should not happen.
    Game::passAnimationDelay( Game::DelayType::CURRENT_HERO_DELAY );
}

void Interface::AdventureMap::clearPlannedHeroPaths()
{
    _plannedHeroPaths.clear();
}

void Interface::AdventureMap::storePlannedHeroPath( const PlayerColor color, const PlayerOrder & order )
{
    if ( isSimultaneousTurnMode( Settings::Get() ) || color == PlayerColor::NONE || order.type != OrderType::MoveHero || order.path.empty() ) {
        return;
    }

    _plannedHeroPaths[order.heroId] = PlannedHeroPath{ color, order };
}

void Interface::AdventureMap::removePlannedHeroPath( const int32_t heroId )
{
    _plannedHeroPaths.erase( heroId );
}

void Interface::AdventureMap::syncPlannedHeroPaths( const TurnOrders & orders )
{
    if ( isSimultaneousTurnMode( Settings::Get() ) || orders.color == PlayerColor::NONE ) {
        return;
    }

    for ( auto iter = _plannedHeroPaths.begin(); iter != _plannedHeroPaths.end(); ) {
        if ( iter->second.color == orders.color ) {
            iter = _plannedHeroPaths.erase( iter );
        }
        else {
            ++iter;
        }
    }

    for ( const PlayerOrder & order : orders.orders ) {
        if ( order.type == OrderType::MoveHero && !order.path.empty() ) {
            _plannedHeroPaths[order.heroId] = PlannedHeroPath{ orders.color, order };
        }
    }
}

void Interface::AdventureMap::restorePlannedHeroPathDisplay( const TurnOrders & orders )
{
    for ( const PlayerOrder & order : orders.orders ) {
        if ( order.type != OrderType::MoveHero || order.path.empty() || !order.pathShown ) {
            continue;
        }

        Heroes * hero = world.GetHeroes( order.heroId );
        if ( hero == nullptr || !hero->isActive() || hero->GetColor() != orders.color ) {
            continue;
        }

        hero->GetPath().Reset();
        hero->GetPath().setPath( order.path );
        hero->ShowPath( true );
    }
}

void Interface::AdventureMap::seedPlannedHeroPaths( TurnOrders & orders )
{
    if ( isSimultaneousTurnMode( Settings::Get() ) || orders.color == PlayerColor::NONE ) {
        return;
    }

    for ( auto iter = _plannedHeroPaths.begin(); iter != _plannedHeroPaths.end(); ) {
        const PlannedHeroPath & planned = iter->second;
        Heroes * hero = world.GetHeroes( planned.order.heroId );
        if ( planned.color != orders.color || hero == nullptr || !hero->isActive() || hero->GetColor() != orders.color ) {
            iter = _plannedHeroPaths.erase( iter );
            continue;
        }

        if ( orders.findHeroMove( planned.order.heroId ) == nullptr ) {
            orders.orders.push_back( planned.order );
        }
        ++iter;
    }
}

const PlayerOrder * Interface::AdventureMap::findPlannedPlayerOrder( const Heroes & hero ) const
{
    const auto iter = _plannedHeroPaths.find( hero.GetID() );
    if ( iter == _plannedHeroPaths.end() || iter->second.color != hero.GetColor() || iter->second.order.type != OrderType::MoveHero ) {
        return nullptr;
    }
    return &iter->second.order;
}

void Interface::AdventureMap::removePlanForHero( const int32_t heroId )
{
    removePlannedHeroPath( heroId );
}

bool Interface::AdventureMap::submitActiveNetworkLiveMove( Heroes & hero )
{
    if ( _activeOrders == nullptr || !Settings::Get().IsGameType( Game::TYPE_NETWORK ) || !hero.MayStillMove( true, true ) ) {
        return false;
    }

    const PlayerOrder * existing = _activeOrders->findHeroMove( hero.GetID() );
    if ( existing == nullptr || existing->path.empty() ) {
        return false;
    }

    const PlayerOrder orderCopy = *existing;
    TurnOrders liveOrders;
    liveOrders.color = _activeOrders->color;
    for ( const PlayerOrder & queued : _activeOrders->orders ) {
        if ( queued.type != OrderType::MoveHero && queued.clientOrderId == 0 ) {
            liveOrders.orders.push_back( queued );
        }
    }
    liveOrders.orders.push_back( orderCopy );

    if ( !Game::requestNetworkLiveMove( liveOrders ) ) {
        return false;
    }

    if ( !Game::isNetworkClient() ) {
        _activeOrders->orders.erase( std::remove_if( _activeOrders->orders.begin(), _activeOrders->orders.end(),
                                                     [&orderCopy]( const PlayerOrder & queued ) {
                                                         return ( queued.type != OrderType::MoveHero && queued.clientOrderId == 0 )
                                                                || ( queued.heroId == orderCopy.heroId && queued.type == OrderType::MoveHero
                                                                     && queued.tileIndex == orderCopy.tileIndex );
                                                     } ),
                                      _activeOrders->orders.end() );
        removePlannedHeroPath( orderCopy.heroId );
    }
    _gameArea.SetRedraw();
    _buttonsPanel.setRedraw();
    return true;
}

void Interface::AdventureMap::EventSwitchFocusedHero( const int32_t tileIndex )
{
    Heroes * selectedHero = world.getTile( tileIndex ).getHero();
    if ( selectedHero == nullptr || selectedHero == GetFocusHeroes() || selectedHero->GetColor() != Settings::Get().GetPlayers().getCurrentColor() ) {
        return;
    }
    SetFocus( selectedHero, false );
    RedrawFocus();
}

void Interface::AdventureMap::EventNextHero()
{
    const Kingdom & myKingdom = world.GetKingdom( Settings::Get().CurrentColor() );
    const VecHeroes & myHeroes = myKingdom.GetHeroes();

    if ( myHeroes.empty() ) {
        return;
    }

    if ( GetFocusHeroes() ) {
        VecHeroes::const_iterator it = std::find( myHeroes.begin(), myHeroes.end(), GetFocusHeroes() );
        VecHeroes::const_iterator currentHero = it;

        do {
            ++it;

            if ( it == myHeroes.end() ) {
                it = myHeroes.begin();
            }

            if ( ( *it )->MayStillMove( true, false ) ) {
                SetFocus( *it, false );
                break;
            }
        } while ( it != currentHero );
    }
    else {
        for ( Heroes * hero : myHeroes ) {
            if ( hero->MayStillMove( true, false ) ) {
                SetFocus( hero, false );
                break;
            }
        }
    }

    RedrawFocus();
}

fheroes2::GameMode Interface::AdventureMap::EventHeroMovement()
{
    if ( Heroes * hero = GetFocusHeroes(); hero ) {
        if ( _activeOrders != nullptr ) {
            const PlayerOrder * order = _activeOrders->findHeroMove( hero->GetID() );
            if ( order != nullptr && !order->path.empty() ) {
                if ( _ordersAreDeferred ) {
                    if ( !submitActiveNetworkLiveMove( *hero ) ) {
                        // The order remains queued for end-of-turn resolution.
                        setRedraw( REDRAW_GAMEAREA | REDRAW_BUTTONS );
                    }
                }
                else if ( hero->MayStillMove( false, true ) ) {
                    _resolveOrdersRequested = true;
                }

                return fheroes2::GameMode::CANCEL;
            }

            if ( hero->GetPath().isValidForMovement() ) {
                PlayerOrder recoveredOrder;
                recoveredOrder.type = OrderType::MoveHero;
                recoveredOrder.heroId = hero->GetID();
                recoveredOrder.tileIndex = hero->GetPath().GetDestinationIndex();
                recoveredOrder.path.assign( hero->GetPath().begin(), hero->GetPath().end() );
                recoveredOrder.pathShown = true;
                recoveredOrder.destinationObjectType = world.getTile( recoveredOrder.tileIndex ).getMainObjectType();
                recoveredOrder.destinationObjectOwner = world.ColorCapturedObject( recoveredOrder.tileIndex );

                _activeOrders->orders.push_back( recoveredOrder );
                storePlannedHeroPath( hero->GetColor(), recoveredOrder );

                if ( _ordersAreDeferred ) {
                    if ( !submitActiveNetworkLiveMove( *hero ) ) {
                        setRedraw( REDRAW_GAMEAREA | REDRAW_BUTTONS );
                    }
                }
                else if ( hero->MayStillMove( false, true ) ) {
                    _resolveOrdersRequested = true;
                }

                return fheroes2::GameMode::CANCEL;
            }

            if ( MP2::isRevisitAllowedForObject( hero->getObjectTypeUnderHero(), hero->isShipMaster() ) ) {
                return EventDefaultAction();
            }

            return fheroes2::GameMode::CANCEL;
        }

        if ( hero->GetPath().isValidForMovement() && hero->MayStillMove( false, true ) ) {
            _startHeroMove( *hero );
        }
        else if ( MP2::isRevisitAllowedForObject( hero->getObjectTypeUnderHero(), hero->isShipMaster() ) ) {
            return EventDefaultAction();
        }
        else if ( hero->GetPath().isValidForMovement() ) {
            fheroes2::showStandardTextMessage( _( "Hero Movement Points" ),
                                               _( "The hero's army cannot move anymore today. The movement points will be refilled tomorrow after you end your turn." ),
                                               Dialog::OK );
        }
    }

    return fheroes2::GameMode::CANCEL;
}

void Interface::AdventureMap::EventResetHeroPath()
{
    Heroes * hero = GetFocusHeroes();
    if ( hero == nullptr ) {
        return;
    }

    removePlannedHeroPath( hero->GetID() );
    if ( _activeOrders != nullptr ) {
        removeHeroMoveOrder( *_activeOrders, hero->GetID() );
        hero->GetPath().Reset();
    }
    else {
        hero->GetPath().Reset();
    }

    setRedraw( REDRAW_GAMEAREA | REDRAW_BUTTONS );
}

void Interface::AdventureMap::EventKingdomInfo() const
{
    Kingdom & myKingdom = world.GetKingdom( Settings::Get().CurrentColor() );
    myKingdom.openOverviewDialog();

    _iconsPanel.setRedraw();
}

void Interface::AdventureMap::EventCastSpell()
{
    Heroes * hero = GetFocusHeroes();
    if ( hero == nullptr ) {
        return;
    }

    // Center on the hero before opening the spell book
    _gameArea.SetCenter( hero->GetCenter() );
    redraw( REDRAW_GAMEAREA | REDRAW_RADAR_CURSOR );

    const Spell spell = hero->OpenSpellBook( SpellBook::Filter::ADVN, true, false, {} );
    if ( !spell.isValid() ) {
        return;
    }

    if ( _activeOrders == nullptr ) {
        hero->ActionSpellCast( spell );

        ResetFocus( GameFocus::HEROES, true );
        RedrawFocus();

        return;
    }

    // Collect all target choices during order collection without mutating World.
    int32_t targetIndex = -1;
    if ( spell == Spell::DIMENSIONDOOR ) {
        targetIndex = GetDimensionDoorDestination( hero->GetIndex(), Spell::CalculateDimensionDoorDistance(), hero->isShipMaster() );
        if ( !Maps::isValidAbsIndex( targetIndex ) ) {
            return;
        }
    }
    else if ( spell == Spell::TOWNPORTAL ) {
        targetIndex = Dialog::selectKingdomCastle( hero->GetKingdom(), true, _( "Town Portal" ), _( "Select town to port to." ) );
        if ( targetIndex < 0 ) {
            return;
        }
    }

    if ( collectHeroActionOrder( *_activeOrders, *hero, OrderType::CastSpell, -1, spell.GetID(), targetIndex ) ) {
        _gameArea.SetRedraw();
        _buttonsPanel.setRedraw();

        if ( !_ordersAreDeferred ) {
            _resolveOrdersRequested = true;
        }
    }
}

fheroes2::GameMode Interface::AdventureMap::EventEndTurn() const
{
#ifndef NDEBUG
    const Heroes * focusedHero = GetFocusHeroes();
#endif
    assert( focusedHero == nullptr || !focusedHero->Modes( Heroes::ENABLEMOVE ) );

    const Kingdom & myKingdom = world.GetKingdom( Settings::Get().CurrentColor() );

    // In simultaneous / network order collection all movement is explicitly
    // deferred to resolution. Do not ask whether remaining movement points
    // should be spent; pressing End Turn should submit the queued orders
    // immediately without requiring the player to sleep heroes first.
    if ( _ordersAreDeferred || !myKingdom.HeroesMayStillMove()
         || Dialog::YES
                == fheroes2::showStandardTextMessage( _( "End Turn" ), _( "One or more heroes may still move, are you sure you want to end your turn?" ),
                                                      Dialog::YES | Dialog::NO ) ) {
        return fheroes2::GameMode::END_TURN;
    }

    return fheroes2::GameMode::CANCEL;
}

fheroes2::GameMode Interface::AdventureMap::EventAdventureDialog()
{
    switch ( Dialog::AdventureOptions( GameFocus::HEROES == GetFocusType() ) ) {
    case Dialog::WORLD:
        EventViewWorld();
        break;

    case Dialog::PUZZLE:
        EventPuzzleMaps();
        break;

    case Dialog::INFO:
        return EventScenarioInformation();

    case Dialog::DIG:
        return EventDigArtifact();

    default:
        break;
    }

    return fheroes2::GameMode::CANCEL;
}

void Interface::AdventureMap::EventViewWorld()
{
    ViewWorld::ViewWorldWindow( Settings::Get().CurrentColor(), ViewWorldMode::OnlyVisible, *this );
}

fheroes2::GameMode Interface::AdventureMap::EventFileDialog() const
{
    return Dialog::FileOptions();
}

void Interface::AdventureMap::EventSystemDialog() const
{
    fheroes2::showSystemOptionsDialog();
}

void Interface::AdventureMap::EventNextTown()
{
    Kingdom & myKingdom = world.GetKingdom( Settings::Get().CurrentColor() );
    VecCastles & myCastles = myKingdom.GetCastles();

    if ( !myCastles.empty() ) {
        if ( GetFocusCastle() ) {
            VecCastles::const_iterator it = std::find( myCastles.begin(), myCastles.end(), GetFocusCastle() );
            ++it;
            if ( it == myCastles.end() )
                it = myCastles.begin();
            SetFocus( *it );
        }
        else
            ResetFocus( GameFocus::CASTLE, false );

        RedrawFocus();
    }
}

fheroes2::GameMode Interface::AdventureMap::EventNewGame() const
{
    return Dialog::YES == fheroes2::showStandardTextMessage( "", _( "Are you sure you want to restart? (Your current game will be lost.)" ), Dialog::YES | Dialog::NO )
               ? fheroes2::GameMode::NEW_GAME
               : fheroes2::GameMode::CANCEL;
}

fheroes2::GameMode Interface::AdventureMap::EventSaveGame() const
{
    if ( !Game::canSaveNetworkGame() ) {
        fheroes2::showStandardTextMessage( _( "Save Game" ), _( "Only the host can save a network game." ), Dialog::OK );
        return fheroes2::GameMode::CANCEL;
    }

    while ( true ) {
        const std::string filename = Dialog::SelectFileSave();
        if ( filename.empty() ) {
            return fheroes2::GameMode::CANCEL;
        }

        if ( System::IsFile( filename )
             && Dialog::NO == fheroes2::showStandardTextMessage( "", _( "Are you sure you want to overwrite the save with this name?" ), Dialog::YES | Dialog::NO ) ) {
            continue;
        }

        if ( Game::Save( filename ) ) {
            fheroes2::showStandardTextMessage( "", _( "Game saved successfully." ), Dialog::OK );
        }
        else {
            fheroes2::showStandardTextMessage( "", _( "There was an issue during saving." ), Dialog::OK );
        }
        return fheroes2::GameMode::CANCEL;
    }
}

fheroes2::GameMode Interface::AdventureMap::EventLoadGame() const
{
    return Dialog::YES
                   == fheroes2::showStandardTextMessage( "", _( "Are you sure you want to load a new game? (Your current game will be lost.)" ),
                                                         Dialog::YES | Dialog::NO )
               ? fheroes2::GameMode::LOAD_GAME
               : fheroes2::GameMode::CANCEL;
}

void Interface::AdventureMap::EventPuzzleMaps() const
{
    world.GetKingdom( Settings::Get().CurrentColor() ).PuzzleMaps().ShowMapsDialog();
}

fheroes2::GameMode Interface::AdventureMap::EventScenarioInformation()
{
    if ( Settings::Get().isCampaignGameType() ) {
        fheroes2::Display & display = fheroes2::Display::instance();
        fheroes2::ImageRestorer saver( display, 0, 0, display.width(), display.height() );

        // We are opening campaign scenario info. It is a full screen image change. So do fade-out and set the fade-in.
        fheroes2::fadeOutDisplay();
        Game::setDisplayFadeIn();

        AudioManager::ResetAudio();

        const fheroes2::GameMode returnMode = Game::SelectCampaignScenario( fheroes2::GameMode::CANCEL, true );
        if ( returnMode == fheroes2::GameMode::CANCEL ) {
            // We are going back to the Adventure map with fade-in.
            Game::setDisplayFadeIn();

            saver.restore();

            Game::restoreSoundsForCurrentFocus();
        }
        else {
            saver.reset();
        }

        return returnMode;
    }

    Dialog::GameInfo();
    return fheroes2::GameMode::CANCEL;
}

void Interface::AdventureMap::EventSwitchHeroSleeping()
{
    Heroes * hero = GetFocusHeroes();

    if ( hero == nullptr ) {
        return;
    }

    if ( _activeOrders != nullptr ) {
        if ( collectHeroActionOrder( *_activeOrders, *hero, OrderType::ToggleSleep ) ) {
            setRedraw( REDRAW_HEROES );
            _buttonsPanel.setRedraw();

            if ( !_ordersAreDeferred ) {
                _resolveOrdersRequested = true;
            }
        }

        return;
    }

    hero->Modes( Heroes::SLEEPER ) ? hero->ResetModes( Heroes::SLEEPER ) : hero->SetModes( Heroes::SLEEPER );

    setRedraw( REDRAW_HEROES );
    _buttonsPanel.setRedraw();
}

fheroes2::GameMode Interface::AdventureMap::EventDigArtifact()
{
    Heroes * hero = GetFocusHeroes();
    if ( hero == nullptr ) {
        // TODO: verify how this method can be called if a hero is not selected.
        return fheroes2::GameMode::CANCEL;
    }

    std::string errorMessage;
    if ( !hero->CanDigArtifact( errorMessage ) ) {
        if ( !Game::isHeadlessMode() ) {
            fheroes2::showStandardTextMessage( "", std::move( errorMessage ), Dialog::OK );
        }

        return fheroes2::GameMode::CANCEL;
    }

    if ( _activeOrders == nullptr ) {
        hero->ActionDigArtifact();

        return GameOver::Result::Get().checkGameOver();
    }

    if ( collectHeroActionOrder( *_activeOrders, *hero, OrderType::DigArtifact, hero->GetIndex() ) ) {
        _gameArea.SetRedraw();
        _buttonsPanel.setRedraw();

        if ( !_ordersAreDeferred ) {
            _resolveOrdersRequested = true;
        }
    }

    return fheroes2::GameMode::CANCEL;
}

fheroes2::GameMode Interface::AdventureMap::EventDefaultAction()
{
    if ( Heroes * hero = GetFocusHeroes(); hero ) {
        if ( !MP2::isRevisitAllowedForObject( hero->getObjectTypeUnderHero(), hero->isShipMaster() ) ) {
            return fheroes2::GameMode::CANCEL;
        }

        if ( _activeOrders == nullptr ) {
            hero->Action( hero->GetIndex() );

            // The action object can alter the status of the hero (e.g. Stables or Well) or
            // move it to another location (e.g. Stone Liths or Whirlpool)
            ResetFocus( GameFocus::HEROES, true );
            RedrawFocus();

            // If the hero has performed an action, we have to check the completion condition
            // of the scenario
            if ( hero->isAction() ) {
                hero->ResetAction();

                return GameOver::Result::Get().checkGameOver();
            }

            return fheroes2::GameMode::CANCEL;
        }

        if ( collectHeroActionOrder( *_activeOrders, *hero, OrderType::DefaultHeroAction, hero->GetIndex() ) ) {
            _gameArea.SetRedraw();
            _buttonsPanel.setRedraw();

            if ( !_ordersAreDeferred ) {
                _resolveOrdersRequested = true;
            }
        }

        return fheroes2::GameMode::CANCEL;
    }

    if ( Castle * castle = GetFocusCastle(); castle ) {
        Game::OpenCastleDialog( *castle );
    }

    return fheroes2::GameMode::CANCEL;
}

void Interface::AdventureMap::EventOpenFocus() const
{
    if ( Heroes * hero = GetFocusHeroes(); hero ) {
        Game::OpenHeroesDialog( *hero, true, true );
    }
    else if ( Castle * castle = GetFocusCastle(); castle ) {
        Game::OpenCastleDialog( *castle );
    }
}

void Interface::AdventureMap::EventSwitchShowRadar() const
{
    Settings & conf = Settings::Get();

    if ( conf.isHideInterfaceEnabled() ) {
        if ( conf.ShowRadar() ) {
            conf.SetShowRadar( false );
            _gameArea.SetRedraw();
        }
        else {
            conf.SetShowRadar( true );
            _radar.SetRedraw( REDRAW_RADAR );
        }
    }
}

void Interface::AdventureMap::EventSwitchShowButtons() const
{
    Settings & conf = Settings::Get();

    if ( conf.isHideInterfaceEnabled() ) {
        if ( conf.ShowButtons() ) {
            conf.SetShowButtons( false );
            _gameArea.SetRedraw();
        }
        else {
            conf.SetShowButtons( true );
            _buttonsPanel.setRedraw();
        }
    }
}

void Interface::AdventureMap::EventSwitchShowStatus() const
{
    Settings & conf = Settings::Get();

    if ( conf.isHideInterfaceEnabled() ) {
        if ( conf.ShowStatus() ) {
            conf.SetShowStatus( false );
            _gameArea.SetRedraw();
        }
        else {
            conf.SetShowStatus( true );
            _statusPanel.setRedraw();
        }
    }
}

void Interface::AdventureMap::EventSwitchShowIcons() const
{
    Settings & conf = Settings::Get();

    if ( conf.isHideInterfaceEnabled() ) {
        if ( conf.ShowIcons() ) {
            conf.SetShowIcons( false );
            _gameArea.SetRedraw();
        }
        else {
            conf.SetShowIcons( true );
            _iconsPanel.setRedraw();
        }
    }
}

void Interface::AdventureMap::EventSwitchShowControlPanel() const
{
    Settings & conf = Settings::Get();

    if ( conf.isHideInterfaceEnabled() ) {
        conf.SetShowControlPanel( !conf.ShowControlPanel() );
        _gameArea.SetRedraw();
    }
}

void Interface::AdventureMap::EventKeyArrowPress( const int dir )
{
    if ( Heroes * hero = GetFocusHeroes(); hero ) {
        MoveHeroFromArrowKeys( *hero, dir );

        return;
    }

    if ( _gameArea.isDragScroll() ) {
        return;
    }

    if ( Settings::Get().ScrollSpeed() == SCROLL_SPEED_NONE ) {
        // Scrolling is disabled.
        return;
    }

    switch ( dir ) {
    case Direction::TOP_LEFT:
        _gameArea.SetScroll( SCROLL_TOP );
        _gameArea.SetScroll( SCROLL_LEFT );
        break;
    case Direction::TOP:
        _gameArea.SetScroll( SCROLL_TOP );
        break;
    case Direction::TOP_RIGHT:
        _gameArea.SetScroll( SCROLL_TOP );
        _gameArea.SetScroll( SCROLL_RIGHT );
        break;
    case Direction::RIGHT:
        _gameArea.SetScroll( SCROLL_RIGHT );
        break;
    case Direction::BOTTOM_RIGHT:
        _gameArea.SetScroll( SCROLL_BOTTOM );
        _gameArea.SetScroll( SCROLL_RIGHT );
        break;
    case Direction::BOTTOM:
        _gameArea.SetScroll( SCROLL_BOTTOM );
        break;
    case Direction::BOTTOM_LEFT:
        _gameArea.SetScroll( SCROLL_BOTTOM );
        _gameArea.SetScroll( SCROLL_LEFT );
        break;
    case Direction::LEFT:
        _gameArea.SetScroll( SCROLL_LEFT );
        break;
    default:
        break;
    }
}
