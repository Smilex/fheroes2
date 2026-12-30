/***************************************************************************
 *   fheroes2: https://github.com/ihhub/fheroes2                           *
 *   Copyright (C) 2019 - 2026                                             *
 *                                                                         *
 *   Free Heroes2 Engine: http://sourceforge.net/projects/fheroes2         *
 *   Copyright (C) 2009 by Andrey Afletdinov <fheroes2@gmail.com>          *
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

#include "game.h" // IWYU pragma: associated

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <ostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ai_planner.h"
#include "army.h"
#include "audio.h"
#include "audio_manager.h"
#include "battle.h"
#include "battle_arena.h"
#include "battle_only.h"
#include "castle.h"
#include "color.h"
#include "cursor.h"
#include "dialog.h"
#include "direction.h"
#include "game_assets.h"
#include "game_auto_playtest.h"
#include "game_delays.h"
#include "game_exit.h"
#include "game_hotkeys.h"
#include "game_interface.h" // IWYU pragma: associated
#include "game_io.h"
#include "game_mode.h"
#include "game_network.h"
#include "game_over.h"
#include "game_session.h"
#include "game_turn_orders.h"
#include "heroes.h"
#include "icn.h"
#include "image.h"
#include "interface_base.h"
#include "interface_buttons.h"
#include "interface_cpanel.h"
#include "interface_gamearea.h"
#include "interface_icons.h"
#include "interface_radar.h"
#include "interface_status.h"
#include "kingdom.h"
#include "localevent.h"
#include "logging.h"
#include "m82.h"
#include "maps.h"
#include "maps_fileinfo.h"
#include "maps_tiles.h"
#include "maps_tiles_helper.h"
#include "math_base.h"
#include "monster.h"
#include "mp2.h"
#include "mus.h"
#include "players.h"
#include "resource.h"
#include "save_format_version.h"
#include "screen.h"
#include "serialize.h"
#include "settings.h"
#include "skill.h"
#include "spell.h"
#include "tools.h"
#include "translations.h"
#include "ui_button.h"
#include "ui_dialog.h"
#include "ui_language.h"
#include "ui_text.h"
#include "ui_tool.h"
#include "ui_window.h"
#include "week.h"
#include "world.h"

namespace
{
    bool handleMainLoopEvents( LocalEvent & le, const bool sleepAfterEventProcessing = true, const bool allowExit = false )
    {
        Game::setNetworkUiEventPumpingPaused( true );
        struct PumpPauseRestorer
        {
            ~PumpPauseRestorer()
            {
                Game::setNetworkUiEventPumpingPaused( false );
            }
        };
        const PumpPauseRestorer restorer;
        return le.HandleEvents( sleepAfterEventProcessing, allowExit );
    }

    void redrawAdventureMapAfterBattle()
    {
        Interface::AdventureMap & interface = Interface::AdventureMap::Get();
        interface.redraw( Interface::REDRAW_GAMEAREA | Interface::REDRAW_RADAR | Interface::REDRAW_ICONS | Interface::REDRAW_BUTTONS
                          | Interface::REDRAW_STATUS | Interface::REDRAW_BORDER );
        fheroes2::Display::instance().render();
    }

    bool processClientInteractiveBattle( Network::ClientGameSession & session, bool & battleFinished )
    {
        battleFinished = false;

        const Network::ClientInteractiveBattleStatus status = session.processLocalInteractiveBattle();
        if ( status == Network::ClientInteractiveBattleStatus::Finished ) {
            battleFinished = true;
            redrawAdventureMapAfterBattle();
            return false;
        }

        return status == Network::ClientInteractiveBattleStatus::Active || session.isInteractiveBattleActive();
    }

    void processClientBattleResults( Network::ClientGameSession & session )
    {
        // Raw battle events are consumed by other subsystems; keep this queue
        // bounded while collecting order-window updates.
        (void)session.takeBattleEvents();

        if ( session.isInteractiveBattleActive() || session.isWatchingAllyBattle() || session.isResyncing() || Game::isHeadlessMode() ) {
            return;
        }

        const std::vector<Network::LocalBattleResult> results = session.takeLocalBattleResults();
        if ( results.empty() ) {
            return;
        }

        for ( const Network::LocalBattleResult & battle : results ) {
            if ( battle.trace.setup.tileIndex < 0 ) {
                continue;
            }
            Battle::ShowBattleSummary( battle.trace, battle.result, false );
            redrawAdventureMapAfterBattle();
        }
    }

    void captureClientDialogDecisions( std::vector<DecisionOrder> & decisions, const std::function<void()> & showDialog )
    {
        TurnResolutionResult result;
        {
            const ResolutionDecisionScope scope( result );
            showDialog();
        }
        decisions = std::move( result.decisions );
    }

    bool processClientInteractiveDecision( Network::ClientGameSession & session )
    {
        Network::PendingResolutionDecision request;
        if ( !session.takePendingResolutionDecision( request ) ) {
            return false;
        }

        const ResolutionPrompt & prompt = request.prompt;
        std::vector<DecisionOrder> decisions;

        const PlayerColor previousColor = Settings::Get().CurrentColor();
        if ( !request.worldState.empty() && !session.applyResolutionPromptWorldState( request.worldState ) ) {
            return session.submitResolutionDecision( request.requestId, decisions );
        }
        if ( session.localColor() != PlayerColor::NONE ) {
            Settings::Get().SetCurrentColor( session.localColor() );
        }

        if ( !Game::tryResolveNetworkDecisionPrompt( prompt, decisions ) ) {
            switch ( prompt.type ) {
            case ResolutionPromptType::TextButtons: {
            const int result = fheroes2::showStandardTextMessage( prompt.header, prompt.body, prompt.buttons );
            DecisionOrder decision;
            decision.type = DecisionType::ButtonChoice;
            decision.value = result;
            decisions.push_back( decision );
            break;
        }
        case ResolutionPromptType::SelectCount:
            captureClientDialogDecisions( decisions, [&prompt]() {
                int32_t selectedValue = prompt.selectedValue;
                Dialog::SelectCount( prompt.header, prompt.minValue, prompt.maxValue, selectedValue, prompt.step );
            } );
            break;
        case ResolutionPromptType::SelectGoldOrExp:
            captureClientDialogDecisions( decisions, [&prompt]() {
                Dialog::SelectGoldOrExp( prompt.header, prompt.body, static_cast<uint32_t>( std::max<int32_t>( prompt.gold, 0 ) ),
                                         static_cast<uint32_t>( std::max<int32_t>( prompt.experience, 0 ) ),
                                         static_cast<uint32_t>( std::max<int32_t>( prompt.totalGold, 0 ) ), prompt.neededExperience );
            } );
            break;
        case ResolutionPromptType::ArenaSkill:
            captureClientDialogDecisions( decisions, []() {
                Dialog::SelectSkillFromArena();
            } );
            break;
        case ResolutionPromptType::LevelUpSkill: {
            Heroes * hero = world.GetHeroes( prompt.heroId );
            if ( hero != nullptr ) {
                captureClientDialogDecisions( decisions, [&prompt, hero]() {
                    Dialog::LevelUpSelectSkill( prompt.header, prompt.primarySkill, Skill::Secondary( prompt.secondarySkill1, prompt.secondaryLevel1 ),
                                                Skill::Secondary( prompt.secondarySkill2, prompt.secondaryLevel2 ), *hero );
                } );
            }
            else {
                DecisionOrder decision;
                decision.type = DecisionType::IntegerChoice;
                decision.value = ( prompt.secondarySkill1 != Skill::Secondary::UNKNOWN ) ? prompt.secondarySkill1 : prompt.secondarySkill2;
                decision.accepted = true;
                decisions.push_back( decision );
            }
            break;
        }
        case ResolutionPromptType::RecruitMonster:
            captureClientDialogDecisions( decisions, [&prompt]() {
                Dialog::RecruitMonster( Monster( prompt.monsterId ), prompt.available, prompt.allowDowngradedMonster, 0 );
            } );
            break;
        case ResolutionPromptType::Marketplace:
            captureClientDialogDecisions( decisions, [&prompt, &session]() {
                Kingdom & kingdom = world.GetKingdom( session.localColor() );
                Dialog::Marketplace( kingdom, prompt.fromTradingPost );
            } );
            break;
        case ResolutionPromptType::Meeting: {
            Heroes * first = world.GetHeroes( prompt.heroId );
            Heroes * second = world.GetHeroes( prompt.secondHeroId );
            if ( first != nullptr && second != nullptr && first != second ) {
                captureClientDialogDecisions( decisions, [first, second]() {
                    first->MeetingDialog( *second );
                } );
            }
            break;
        }
        case ResolutionPromptType::TextInput: {
            std::string answer;
            const bool accepted = Dialog::inputString( fheroes2::Text{ prompt.header, fheroes2::FontType::normalYellow() },
                                                       fheroes2::Text{ prompt.body, fheroes2::FontType::normalWhite() }, answer, prompt.maxLength,
                                                       prompt.multiLine, {} );
            DecisionOrder decision;
            decision.type = DecisionType::TextInput;
            decision.accepted = accepted;
            decision.payload.assign( answer.begin(), answer.end() );
            decisions.push_back( std::move( decision ) );
            break;
        }
        case ResolutionPromptType::ObeliskPuzzle:
            if ( session.localColor() != PlayerColor::NONE ) {
                world.GetKingdom( session.localColor() ).PuzzleMaps().ShowMapsDialog();
            }
            break;
        case ResolutionPromptType::ThievesGuild:
            Dialog::ThievesGuild( true );
            break;
            default:
                break;
            }
        }

        if ( session.localColor() != PlayerColor::NONE ) {
            Settings::Get().SetCurrentColor( previousColor );
        }

        return session.submitResolutionDecision( request.requestId, decisions );
    }

    void drawNetworkWaitingOverlay( const std::string & message )
    {
        if ( message.empty() ) {
            return;
        }

        fheroes2::Display & display = fheroes2::Display::instance();
        fheroes2::Text text( message, fheroes2::FontType::smallWhite() );
        text.fitToOneRow( display.width() - 48 );

        const int32_t width = std::min<int32_t>( display.width() - 32, text.width() + 24 );
        const int32_t height = text.height() + 10;
        const fheroes2::Rect rect{ ( display.width() - width ) / 2, 16, width, height };

        fheroes2::Fill( display, rect.x, rect.y, rect.width, rect.height, fheroes2::GetColorId( 0x20, 0x10, 0x08 ) );
        fheroes2::DrawRect( display, rect, 214 );
        text.draw( rect.x, rect.y + 5, rect.width, display );
    }

    bool saveNetworkRecoveryBeforeHostLoss( Network::ClientGameSession & session )
    {
        if ( session.isSpectator() || !session.hasRecoverableWorldState() ) {
            return false;
        }
        if ( !session.restoreLastAuthoritativeWorldState() ) {
            return false;
        }
        return Game::SaveNetworkRecoveryCopy();
    }

    fheroes2::GameMode handleNetworkHostLoss( Network::ClientGameSession & session, const bool hostClosed )
    {
        const bool recoverySaved = saveNetworkRecoveryBeforeHostLoss( session );
        if ( Game::isHeadlessMode() ) {
            return fheroes2::GameMode::MAIN_MENU;
        }

        if ( recoverySaved ) {
            const std::string message
                = hostClosed ? _( "The host has closed the game. The latest game state was saved as a recovery save. Do you want to host the recovered game?" )
                             : _( "The connection to the host was lost. The latest game state was saved as a recovery save. Do you want to host the recovered game?" );
            if ( fheroes2::showStandardTextMessage( _( "Network Game" ), message, Dialog::YES | Dialog::NO ) == Dialog::YES
                 && Game::configureNetworkRecoveryHost( Game::GetNetworkRecoverySavePath() ) ) {
                return fheroes2::GameMode::NETWORK_MENU;
            }
        }
        else {
            fheroes2::showStandardTextMessage( _( "Network Game" ), hostClosed ? _( "The host has closed the game." ) : _( "The connection to the host was lost." ),
                                               Dialog::OK );
        }

        return fheroes2::GameMode::MAIN_MENU;
    }

    enum class HostDisconnectAction : uint8_t
    {
        Wait,
        ReplaceWithAI,
        EndGame
    };

    HostDisconnectAction showHostDisconnectedPlayersDialog( const Network::HostGameSession & hostSession )
    {
        std::string names;
        for ( const PlayerColor color : hostSession.disconnectedPlayerColors() ) {
            std::string name = hostSession.playerNameForColor( color );
            if ( name.empty() ) {
                name = Color::String( color );
            }
            if ( !names.empty() ) {
                names += ", ";
            }
            names += name;
        }

        std::vector<const char *> texts{ fheroes2::getSupportedText( gettext_noop( "KEEP WAITING" ), fheroes2::FontType::buttonReleasedWhite() ),
                                         fheroes2::getSupportedText( gettext_noop( "REPLACE WITH AI" ), fheroes2::FontType::buttonReleasedWhite() ),
                                         fheroes2::getSupportedText( gettext_noop( "END GAME" ), fheroes2::FontType::buttonReleasedWhite() ) };
        fheroes2::ButtonGroup buttons( texts );

        const int32_t titleHeight = 74;
        fheroes2::StandardWindow background( buttons, true, titleHeight );

        const fheroes2::Rect roi = background.activeArea();
        fheroes2::Display & display = fheroes2::Display::instance();
        const fheroes2::Text title( _( "Disconnected Players" ), fheroes2::FontType::normalYellow() );
        title.draw( roi.x + 12, roi.y + 10, roi.width - 24, display );
        const fheroes2::Text body( names + " " + _( "disconnected." ), fheroes2::FontType::smallWhite() );
        body.draw( roi.x + 12, roi.y + 32, roi.width - 24, display );

        background.renderSymmetricButtons( buttons, titleHeight, true );
        fheroes2::Display::instance().render();

        LocalEvent & le = LocalEvent::Get();
        while ( handleMainLoopEvents( le ) ) {
            buttons.drawOnState( le );
            for ( size_t i = 0; i < buttons.getButtonsCount(); ++i ) {
                if ( le.MouseClickLeft( buttons.button( i ).area() ) ) {
                    if ( i == 0 ) {
                        return HostDisconnectAction::Wait;
                    }
                    if ( i == 1 ) {
                        return HostDisconnectAction::ReplaceWithAI;
                    }
                    return HostDisconnectAction::EndGame;
                }
            }
            if ( HotKeyPressEvent( Game::HotKeyEvent::DEFAULT_CANCEL ) ) {
                return HostDisconnectAction::Wait;
            }
        }

        return HostDisconnectAction::Wait;
    }

    void updateNetworkWaitDisplay( Interface::AdventureMap & interface, const std::string & displayMessage, std::string & lastRenderedMessage )
    {
        bool shouldRender = ( displayMessage != lastRenderedMessage );
        if ( interface.needRedraw() ) {
            shouldRender = true;
        }
        Interface::GameArea & gameArea = interface.getGameArea();
        bool cameraMoved = gameArea.processCameraMovementEvents();
        const fheroes2::Point cameraBeforePanelInput = gameArea.getCurrentCenterInPixels();
        if ( interface.processNetworkWaitInterfaceEvents() != fheroes2::GameMode::CANCEL ) {
            return;
        }
        if ( gameArea.getCurrentCenterInPixels() != cameraBeforePanelInput ) {
            cameraMoved = true;
        }
        const Settings & conf = Settings::Get();
        if ( !gameArea.isDragScroll() && conf.ScrollSpeed() != SCROLL_SPEED_NONE ) {
            if ( fheroes2::Cursor::isFocusActive() ) {
                int scrollDirection = Interface::SCROLL_NONE;
                const fheroes2::Point & mousePos = LocalEvent::Get().getMouseCursorPos();
                if ( Interface::BaseInterface::isScrollLeft( mousePos ) ) {
                    scrollDirection |= Interface::SCROLL_LEFT;
                }
                else if ( Interface::BaseInterface::isScrollRight( mousePos ) ) {
                    scrollDirection |= Interface::SCROLL_RIGHT;
                }
                if ( Interface::BaseInterface::isScrollTop( mousePos ) ) {
                    scrollDirection |= Interface::SCROLL_TOP;
                }
                else if ( Interface::BaseInterface::isScrollBottom( mousePos ) ) {
                    scrollDirection |= Interface::SCROLL_BOTTOM;
                }
                if ( scrollDirection != Interface::SCROLL_NONE ) {
                    gameArea.SetScroll( scrollDirection );
                }
            }

            if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_LEFT ) ) {
                gameArea.SetScroll( Interface::SCROLL_LEFT );
            }
            else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_RIGHT ) ) {
                gameArea.SetScroll( Interface::SCROLL_RIGHT );
            }
            if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_UP ) ) {
                gameArea.SetScroll( Interface::SCROLL_TOP );
            }
            else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_DOWN ) ) {
                gameArea.SetScroll( Interface::SCROLL_BOTTOM );
            }
            if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_UP_LEFT ) ) {
                gameArea.SetScroll( Interface::SCROLL_TOP );
                gameArea.SetScroll( Interface::SCROLL_LEFT );
            }
            else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_UP_RIGHT ) ) {
                gameArea.SetScroll( Interface::SCROLL_TOP );
                gameArea.SetScroll( Interface::SCROLL_RIGHT );
            }
            else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_DOWN_LEFT ) ) {
                gameArea.SetScroll( Interface::SCROLL_BOTTOM );
                gameArea.SetScroll( Interface::SCROLL_LEFT );
            }
            else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_DOWN_RIGHT ) ) {
                gameArea.SetScroll( Interface::SCROLL_BOTTOM );
                gameArea.SetScroll( Interface::SCROLL_RIGHT );
            }

            if ( gameArea.NeedScroll() && Game::validateAnimationDelay( Game::DelayType::SCROLL_DELAY ) ) {
                gameArea.Scroll();
                cameraMoved = true;
            }
        }
        if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_NEXT_HERO ) ) {
            interface.EventNextHero();
            shouldRender = true;
        }
        else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_NEXT_TOWN ) ) {
            interface.EventNextTown();
            shouldRender = true;
        }
        else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_KINGDOM_SUMMARY ) ) {
            interface.EventKingdomInfo();
            shouldRender = true;
        }
        else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_PUZZLE_MAP ) ) {
            interface.EventPuzzleMaps();
            shouldRender = true;
        }
        else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_SYSTEM_OPTIONS ) ) {
            interface.EventSystemDialog();
            shouldRender = true;
        }
        else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_VIEW_WORLD ) ) {
            interface.EventViewWorld();
            shouldRender = true;
        }
        if ( cameraMoved ) {
            interface.markNetworkSleepCameraMoved();
            shouldRender = true;
        }
        if ( Game::validateAnimationDelay( Game::DelayType::MAPS_DELAY ) ) {
            Game::updateAdventureMapAnimationIndex();
            shouldRender = true;
        }

        if ( shouldRender ) {
            interface.redraw( Interface::REDRAW_GAMEAREA | Interface::REDRAW_RADAR | Interface::REDRAW_RADAR_CURSOR | Interface::REDRAW_ICONS | Interface::REDRAW_BUTTONS
                              | Interface::REDRAW_STATUS );
            drawNetworkWaitingOverlay( displayMessage );
            fheroes2::Display::instance().render();
            lastRenderedMessage = displayMessage;
        }
    }

    bool processNetworkWaitTick( Interface::AdventureMap & interface, const std::string & message, std::string & lastRenderedMessage )
    {
        LocalEvent & le = LocalEvent::Get();
        if ( !handleMainLoopEvents( le, true, false ) ) {
            return false;
        }

        std::string displayMessage = message;
        if ( Game::isNetworkHost() ) {
            if ( Network::HostGameSession * hostSession = Game::activeNetworkHostSession() ) {
                if ( !hostSession->disconnectedPlayerColors().empty() ) {
                    displayMessage += " ";
                    displayMessage += _( "Press ESC to manage disconnected players." );
                    if ( !Game::isHeadlessMode() && HotKeyPressEvent( Game::HotKeyEvent::DEFAULT_CANCEL ) ) {
                        const HostDisconnectAction action = showHostDisconnectedPlayersDialog( *hostSession );
                        if ( action == HostDisconnectAction::ReplaceWithAI ) {
                            hostSession->replaceDisconnectedPlayersWithAI();
                        }
                        else if ( action == HostDisconnectAction::EndGame ) {
                            hostSession->requestHostEndGame();
                        }
                    }
                }

                if ( hostSession->canSaveGameState() ) {
                    if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_QUICK_SAVE ) ) {
                        if ( !Game::QuickSave() ) {
                            fheroes2::showStandardTextMessage( "", _( "There was an issue during saving." ), Dialog::OK );
                        }
                    }
                    else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_SAVE_GAME ) ) {
                        interface.EventSaveGame();
                    }
                }
            }
        }

        updateNetworkWaitDisplay( interface, displayMessage, lastRenderedMessage );
        return true;
    }

    enum class NetworkReconnectResult : uint8_t
    {
        Resumed,
        HostLostMenu,
        HostLostRecovery,
        Rejected,
        Quit
    };

    NetworkReconnectResult handleNetworkHostLossResult( Network::ClientGameSession & session, const bool hostClosed )
    {
        return handleNetworkHostLoss( session, hostClosed ) == fheroes2::GameMode::NETWORK_MENU ? NetworkReconnectResult::HostLostRecovery
                                                                                                : NetworkReconnectResult::HostLostMenu;
    }

    NetworkReconnectResult waitForNetworkClientReconnect( Network::ClientGameSession & session )
    {
        if ( session.isHostShutdown() ) {
            return handleNetworkHostLossResult( session, true );
        }
        if ( session.isRejected() ) {
            if ( !Game::isHeadlessMode() ) {
                const std::string reason = session.rejectionReason().empty() ? _( "The host rejected the connection." ) : session.rejectionReason();
                fheroes2::showStandardTextMessage( _( "Connection Rejected" ), reason, Dialog::OK );
            }
            return NetworkReconnectResult::Rejected;
        }

        Interface::AdventureMap & interface = Interface::AdventureMap::Get();
        const auto clockNow = []() { return std::chrono::steady_clock::now(); };
        auto nextAttempt = clockNow();
        std::string lastMessage;
        while ( true ) {
            if ( session.isHostShutdown() ) {
                return handleNetworkHostLossResult( session, true );
            }
            if ( session.isRejected() ) {
                if ( !Game::isHeadlessMode() ) {
                    const std::string reason = session.rejectionReason().empty() ? _( "The host rejected the connection." ) : session.rejectionReason();
                    fheroes2::showStandardTextMessage( _( "Connection Rejected" ), reason, Dialog::OK );
                }
                return NetworkReconnectResult::Rejected;
            }
            if ( session.isJoined() && session.isGameStarted() && session.isWorldSynced() ) {
                return NetworkReconnectResult::Resumed;
            }

            const auto now = clockNow();
            if ( !session.isJoined() && now >= nextAttempt ) {
                session.reconnect();
                nextAttempt = now + std::chrono::seconds( 1 );
            }

            session.process();

            if ( session.isHostShutdown() ) {
                return handleNetworkHostLossResult( session, true );
            }
            if ( session.isRejected() ) {
                if ( !Game::isHeadlessMode() ) {
                    fheroes2::showStandardTextMessage( _( "Connection Rejected" ), session.rejectionReason(), Dialog::OK );
                }
                return NetworkReconnectResult::Rejected;
            }
            if ( session.isJoined() && session.isGameStarted() && session.isWorldSynced() ) {
                return NetworkReconnectResult::Resumed;
            }
            if ( session.isJoined() && !session.isGameStarted() && !session.isSpectator() && !session.isLocalReady() ) {
                // Reconnecting into a recovered host lobby: mark ready so the
                // new host can start once all remaining players arrive.
                session.setLocalReady( true );
            }

            std::string message = _( "Connection lost. Reconnecting..." );
            if ( !session.isJoined() && session.isConnectionFailed() && !session.connectionFailureReason().empty() ) {
                message = std::string( _( "Reconnecting: " ) ) + session.connectionFailureReason();
            }
            if ( session.hasRecoverableWorldState() ) {
                message += " ";
                message += _( "Press ESC to recover." );
            }
            if ( !processNetworkWaitTick( interface, message, lastMessage ) ) {
                if ( Game::processExitEvent() == fheroes2::GameMode::QUIT_GAME ) {
                    return NetworkReconnectResult::Quit;
                }
            }
            else if ( HotKeyPressEvent( Game::HotKeyEvent::DEFAULT_CANCEL ) ) {
                return handleNetworkHostLossResult( session, false );
            }

            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }
    }

    std::string lobbyColorName( const Network::ClientGameSession & session, const PlayerColor color )
    {
        if ( color == PlayerColor::NONE ) {
            return {};
        }

        if ( session.hasLobbyState() ) {
            const Network::LobbyStateMessage & state = session.lobbyState();
            for ( const Network::LobbySlotInfo & slot : state.slots ) {
                if ( slot.color == static_cast<uint8_t>( color ) ) {
                    if ( slot.playerSlot == 0 && !state.hostName.empty() ) {
                        return state.hostName;
                    }
                    if ( !slot.playerName.empty() ) {
                        return slot.playerName;
                    }
                    break;
                }
            }
        }

        return Color::String( color );
    }

    std::string clientWaitingText( const Network::ClientGameSession & session )
    {
        if ( session.hasPendingLocalLiveMove() ) {
            return _( "Waiting to start movement..." );
        }

        const PlayerColor aiColor = session.activeAITurnColor();
        if ( aiColor != PlayerColor::NONE ) {
            return std::string( _( "Waiting for computer: " ) ) + lobbyColorName( session, aiColor ) + "...";
        }

        const Network::TurnStatusMessage & status = session.turnStatus();
        switch ( status.state ) {
        case Network::TurnStatusState::WaitingOrders: {
            std::string names;
            for ( const uint8_t rawColor : status.colors ) {
                const PlayerColor color = static_cast<PlayerColor>( rawColor );
                if ( !session.isSpectator() && color == session.localColor() ) {
                    continue;
                }
                if ( !names.empty() ) {
                    names += ", ";
                }
                names += lobbyColorName( session, color );
            }
            if ( !names.empty() ) {
                return std::string( _( "Waiting for: " ) ) + names;
            }
            break;
        }
        case Network::TurnStatusState::Resolving:
            if ( !status.colors.empty() ) {
                return std::string( _( "Resolving: " ) ) + lobbyColorName( session, static_cast<PlayerColor>( status.colors.front() ) );
            }
            break;
        case Network::TurnStatusState::Battle:
            if ( !status.colors.empty() ) {
                return std::string( _( "Waiting for " ) ) + lobbyColorName( session, static_cast<PlayerColor>( status.colors.front() ) )
                       + _( " to finish battle..." );
            }
            break;
        default:
            break;
        }

        return _( "Waiting for host..." );
    }

    std::string hostWaitingOrdersText( const Network::HostGameSession & session )
    {
        const std::vector<PlayerColor> missing = session.missingOrderColors();
        std::string names;
        for ( const PlayerColor color : missing ) {
            std::string name = session.playerNameForColor( color );
            if ( name.empty() ) {
                name = Color::String( color );
            }
            if ( session.isPlayerReconnecting( color ) ) {
                name += " (" + std::string( _( "reconnecting" ) ) + ")";
            }
            if ( !names.empty() ) {
                names += ", ";
            }
            names += name;
        }

        if ( names.empty() ) {
            return _( "Resolving turn..." );
        }
        return std::string( _( "Waiting for: " ) ) + names;
    }

    bool SortPlayers( const Player * player1, const Player * player2 )
    {
        return ( player1->isControlHuman() && !player2->isControlHuman() )
               || ( ( player1->isControlHuman() == player2->isControlHuman() ) && ( player1->GetColor() < player2->GetColor() ) );
    }

    Castle * findOrderCastle( const int32_t tileIndex )
    {
        if ( !Maps::isValidAbsIndex( tileIndex ) ) {
            return nullptr;
        }

        return world.getCastle( Maps::GetPoint( tileIndex ) );
    }

    template <typename T, typename Reader>
    bool readOrderPayload( const std::vector<uint8_t> & payload, T & target, Reader && reader )
    {
        if ( payload.empty() ) {
            return false;
        }

        ROStreamBuf stream( payload );
        stream.setBigendian( true );

        const uint16_t previousVersion = Game::GetVersionOfCurrentSaveFile();
        Game::SetVersionOfCurrentSaveFile( CURRENT_FORMAT_VERSION );
        reader( stream, target );
        Game::SetVersionOfCurrentSaveFile( previousVersion );

        return !stream.fail();
    }

    fheroes2::GameMode applyManagementOrder( const PlayerOrder & order, const PlayerColor playerColor )
    {
        switch ( order.type ) {
        case OrderType::BuildCastle:
            if ( Castle * castle = findOrderCastle( order.tileIndex ); castle != nullptr ) {
                castle->BuyBuilding( static_cast<uint32_t>( order.objectIndex ) );
            }
            break;

        case OrderType::RecruitCastleMonster:
            if ( Castle * castle = findOrderCastle( order.tileIndex ); castle != nullptr ) {
                castle->RecruitMonster( Troop( Monster( order.objectIndex ), order.count ), false );
            }
            break;

        case OrderType::RecruitCastleHero:
            if ( Castle * castle = findOrderCastle( order.tileIndex ); castle != nullptr ) {
                if ( Heroes * hero = world.GetHeroes( order.targetIndex ); hero != nullptr ) {
                    castle->RecruitHero( hero );
                }
            }
            break;

        case OrderType::BuyCastleBoat:
            if ( Castle * castle = findOrderCastle( order.tileIndex ); castle != nullptr ) {
                castle->BuyBoat();
            }
            break;

        case OrderType::BuySpellBook:
            if ( Castle * castle = findOrderCastle( order.tileIndex ); castle != nullptr ) {
                if ( Heroes * hero = world.GetHeroes( order.heroId ); hero != nullptr ) {
                    hero->BuySpellBook( *castle, false );
                }
            }
            break;

        case OrderType::MarketplaceTrade: {
            Kingdom & kingdom = world.GetKingdom( playerColor );
            applyMarketplaceTrade( kingdom, order.objectIndex, order.secondaryIndex, order.count, order.count2 );
            break;
        }

        case OrderType::DismissHero:
            if ( Heroes * hero = world.GetHeroes( order.heroId ); hero != nullptr && hero->isActive() ) {
                hero->Dismiss( static_cast<int>( order.count ) );
            }
            break;

        case OrderType::SetHeroArmy:
            if ( Heroes * hero = world.GetHeroes( order.heroId ); hero != nullptr ) {
                readOrderPayload( order.payload, hero->GetArmy(), []( ROStreamBuf & stream, Army & army ) { stream >> army; } );
            }
            break;

        case OrderType::SetHeroArtifacts:
            if ( Heroes * hero = world.GetHeroes( order.heroId ); hero != nullptr ) {
                readOrderPayload( order.payload, hero->GetBagArtifacts(), []( ROStreamBuf & stream, BagArtifacts & artifacts ) { stream >> artifacts; } );
            }
            break;

        case OrderType::SetCastleArmy:
            if ( Castle * castle = findOrderCastle( order.tileIndex ); castle != nullptr ) {
                readOrderPayload( order.payload, castle->GetArmy(), []( ROStreamBuf & stream, Army & army ) { stream >> army; } );
            }
            break;

        default:
            break;
        }

        return fheroes2::GameMode::CANCEL;
    }

    fheroes2::GameMode applyHeroActionOrder( Heroes & hero, const PlayerOrder & order )
    {
        assert( order.type != OrderType::MoveHero );

        GameOver::Result & gameResult = GameOver::Result::Get();
        const bool isHeadless = Game::isHeadlessMode();

        switch ( order.type ) {
        case OrderType::DefaultHeroAction:
            if ( Maps::isValidAbsIndex( order.tileIndex ) ) {
                hero.Action( order.tileIndex );

                if ( !isHeadless ) {
                    Interface::AdventureMap & interface = Interface::AdventureMap::Get();
                    interface.ResetFocus( GameFocus::HEROES, true );
                    interface.RedrawFocus();
                }

                if ( hero.isAction() ) {
                    hero.ResetAction();

                    return gameResult.checkGameOver();
                }
            }

            return fheroes2::GameMode::CANCEL;

        case OrderType::DigArtifact:
            hero.ActionDigArtifact();

            return gameResult.checkGameOver();

        case OrderType::CastSpell:
            if ( hero.ActionSpellCast( Spell( order.spellId ), order.targetIndex ) && !isHeadless ) {
                Interface::AdventureMap & interface = Interface::AdventureMap::Get();
                interface.ResetFocus( GameFocus::HEROES, true );
                interface.RedrawFocus();
            }

            return fheroes2::GameMode::CANCEL;

        case OrderType::ToggleSleep:
            hero.Modes( Heroes::SLEEPER ) ? hero.ResetModes( Heroes::SLEEPER ) : hero.SetModes( Heroes::SLEEPER );

            if ( !isHeadless ) {
                Interface::AdventureMap::Get().setRedraw( Interface::REDRAW_HEROES | Interface::REDRAW_BUTTONS );
            }

            return fheroes2::GameMode::CANCEL;

        default:
            break;
        }

        return fheroes2::GameMode::CANCEL;
    }

    // Get colors value of players to use in fog directions update.
    // For human allied AI returns colors of this alliance, for hostile AI - colors of all human players and their allies.
    PlayerColorsSet hotSeatAIFogColors( const Player * player )
    {
        assert( player != nullptr );

        // This function should be called when AI makes a move.
        assert( world.GetKingdom( player->GetColor() ).GetControl() == CONTROL_AI );

        const PlayerColorsSet humanColors = Players::HumanColors();
        // Check if the current AI player is a friend of any of human players to fully show his move and revealed map,
        // otherwise his revealed map will not be shown - instead of it we will show the revealed map by all human players.
        const bool isFriendlyAI = Players::isFriends( player->GetColor(), humanColors );

        if ( isFriendlyAI || player->isAIAutoControlMode() ) {
            // Fully update fog directions for allied AI players in Hot Seat mode as the previous move could be done by opposing player.
            return player->GetFriends();
        }

        // If AI is hostile for all human players then fully update fog directions for all human players to see enemy AI hero move on tiles with
        // discovered fog.

        PlayerColorsSet friendColors = 0;

        for ( const PlayerColor color : PlayerColorsVector( humanColors ) ) {
            const Player * humanPlayer = Players::Get( color );
            if ( humanPlayer ) {
                friendColors |= humanPlayer->GetFriends();
            }
        }

        return friendColors;
    }

    void ShowNewWeekDialog()
    {
        // Restore the original music on exit
        const AudioManager::MusicRestorer musicRestorer;

        const bool isNewMonth = world.BeginMonth();

        AudioManager::PlayMusic( isNewMonth ? MUS::NEW_MONTH : MUS::NEW_WEEK, Music::PlaybackMode::PLAY_ONCE );

        auto [headerText, messageText] = [isNewMonth]() -> std::pair<std::string, std::string> {
            if ( isNewMonth ) {
                return { _( "New Month!" ), _( "Astrologers proclaim the Month of the %{name}." ) };
            }

            return { _( "New Week!" ), _( "Astrologers proclaim the Week of the %{name}." ) };
        }();

        const Week & week = world.GetWeekType();

        StringReplace( messageText, "%{name}", week.GetName() );
        messageText += "\n\n";

        std::unique_ptr<const fheroes2::MonsterDialogElement> monsterDialogElement;

        switch ( week.GetType() ) {
        case WeekName::MONSTERS: {
            const Monster monster( week.GetMonster() );
            assert( monster.isValid() );

            const uint32_t count = isNewMonth ? Castle::GetGrownMonthOf() : Castle::GetGrownWeekOf();
            assert( count > 0 );

            if ( isNewMonth ) {
                messageText += ( count == 100 ) ? _( "After regular growth, the population of %{monster} is doubled!" )
                                                : _n( "After regular growth, the population of %{monster} increases by %{count} percent!",
                                                      "After regular growth, the population of %{monster} increases by %{count} percent!", count );
            }
            else {
                messageText += _( "%{monster} growth +%{count}." );
            }

            StringReplaceWithLowercase( messageText, "%{monster}", monster.GetMultiName() );
            StringReplace( messageText, "%{count}", count );

            monsterDialogElement = std::make_unique<const fheroes2::MonsterDialogElement>( monster );

            break;
        }
        case WeekName::PLAGUE:
            messageText += _( "All populations are halved." );
            break;
        default:
            messageText += _( "All dwellings increase population." );
            break;
        }

        fheroes2::showStandardTextMessage( std::move( headerText ), std::move( messageText ), Dialog::OK,
                                           monsterDialogElement ? std::vector<const fheroes2::DialogElement *>{ monsterDialogElement.get() }
                                                                : std::vector<const fheroes2::DialogElement *>{} );
    }

    void ShowWarningLostTownsDialog()
    {
        const Kingdom & myKingdom = world.GetKingdom( Settings::Get().CurrentColor() );
        const uint32_t lostTownDays = myKingdom.GetLostTownDays();

        if ( lostTownDays == 1 ) {
            Game::DialogPlayers( myKingdom.GetColor(), _( "Beware!" ),
                                 _( "%{color} player, this is your last day to capture a town, or you will be banished from this land." ) );
        }
        else if ( lostTownDays > 0 && lostTownDays <= Game::GetLostTownDays() ) {
            std::string str = _( "%{color} player, you only have %{day} days left to capture a town, or you will be banished from this land." );
            StringReplace( str, "%{day}", lostTownDays );
            Game::DialogPlayers( myKingdom.GetColor(), _( "Beware!" ), str );
        }
    }
}

fheroes2::GameMode Game::StartBattleOnly()
{
    static Battle::Only battleOnlySetup;

    world.generateBattleOnlyMap( battleOnlySetup.terrainType() );

    bool reset = false;
    bool allowBackup = true;

    while ( battleOnlySetup.setup( allowBackup, reset ) ) {
        allowBackup = false;

        if ( reset ) {
            world.generateBattleOnlyMap( battleOnlySetup.terrainType() );
            battleOnlySetup.reset();
            reset = false;
            continue;
        }

        world.setUniformTerrain( battleOnlySetup.terrainType() );
        battleOnlySetup.StartBattle();
        break;
    }

    return fheroes2::GameMode::MAIN_MENU;
}

fheroes2::GameMode Game::StartGame()
{
    const Settings & conf = Settings::Get();

    // setup cursor
    const CursorRestorer cursorRestorer( true, Cursor::POINTER );

    if ( !conf.LoadedGameVersion() )
        GameOver::Result::Get().Reset();

    const fheroes2::GameMode result = Interface::AdventureMap::Get().StartGame();
    Game::clearNetworkSession();
    return result;
}

void Game::DialogPlayers( const PlayerColor color, std::string title, std::string message )
{
    if ( Game::isHeadlessMode() ) {
        return;
    }

    const Player * player = Players::Get( color );
    StringReplace( message, "%{color}", ( player ? player->GetName() : Color::String( color ) ) );

    const fheroes2::Sprite & border = Assets::getImage( ICN::BRCREST, 6 );
    fheroes2::Sprite sign = border;

    switch ( color ) {
    case PlayerColor::BLUE:
        fheroes2::Blit( Assets::getImage( ICN::BRCREST, 0 ), sign, 4, 4 );
        break;
    case PlayerColor::GREEN:
        fheroes2::Blit( Assets::getImage( ICN::BRCREST, 1 ), sign, 4, 4 );
        break;
    case PlayerColor::RED:
        fheroes2::Blit( Assets::getImage( ICN::BRCREST, 2 ), sign, 4, 4 );
        break;
    case PlayerColor::YELLOW:
        fheroes2::Blit( Assets::getImage( ICN::BRCREST, 3 ), sign, 4, 4 );
        break;
    case PlayerColor::ORANGE:
        fheroes2::Blit( Assets::getImage( ICN::BRCREST, 4 ), sign, 4, 4 );
        break;
    case PlayerColor::PURPLE:
        fheroes2::Blit( Assets::getImage( ICN::BRCREST, 5 ), sign, 4, 4 );
        break;
    default:
        // Did you add a new color? Add the logic for it!
        assert( 0 );
        break;
    }

    const fheroes2::CustomImageDialogElement imageUI( std::move( sign ) );
    fheroes2::showStandardTextMessage( std::move( title ), std::move( message ), Dialog::OK, { &imageUI } );
}

void Game::OpenCastleDialog( Castle & castle, bool updateFocus /* = true */, const bool renderBackgroundDialog /* = true */ )
{
    if ( Game::isHeadlessMode() ) {
        return;
    }

    // setup cursor
    const CursorRestorer cursorRestorer( true, Cursor::POINTER );

    // Stop all sounds, but not the music - it will be replaced by the music of the castle
    AudioManager::stopSounds();

    const Settings & conf = Settings::Get();
    Kingdom & myKingdom = world.GetKingdom( conf.CurrentColor() );
    const VecCastles & myCastles = myKingdom.GetCastles();
    VecCastles::const_iterator it = std::find( myCastles.begin(), myCastles.end(), &castle );

    const size_t heroCountBefore = myKingdom.GetHeroes().size();

    assert( it != myCastles.end() );

    bool openConstructionWindow{ false };
    bool openMageGuildWindow{ false };
    Castle::CastleDialogReturnValue result = ( *it )->OpenDialog( openConstructionWindow, openMageGuildWindow, true, renderBackgroundDialog );

    while ( result != Castle::CastleDialogReturnValue::Close ) {
        switch ( result ) {
        case Castle::CastleDialogReturnValue::PreviousCastle:
        case Castle::CastleDialogReturnValue::PreviousConstructionWindow:
        case Castle::CastleDialogReturnValue::PreviousMageGuildWindow:
            if ( it == myCastles.begin() ) {
                it = myCastles.end();
            }
            --it;
            break;
        case Castle::CastleDialogReturnValue::NextCastle:
        case Castle::CastleDialogReturnValue::NextConstructionWindow:
        case Castle::CastleDialogReturnValue::NextMageGuildWindow:
            ++it;
            if ( it == myCastles.end() ) {
                it = myCastles.begin();
            }
            break;
        default:
            break;
        }

        assert( it != myCastles.end() );

        openConstructionWindow
            = ( result == Castle::CastleDialogReturnValue::PreviousConstructionWindow ) || ( result == Castle::CastleDialogReturnValue::NextConstructionWindow );

        openMageGuildWindow
            = ( result == Castle::CastleDialogReturnValue::PreviousMageGuildWindow ) || ( result == Castle::CastleDialogReturnValue::NextMageGuildWindow );

        result = ( *it )->OpenDialog( openConstructionWindow, openMageGuildWindow, false, renderBackgroundDialog );
    }

    // If Castle dialog background was not rendered than we have opened it from other dialog (Kingdom Overview)
    // and there is no need update Adventure map interface at this time.
    if ( renderBackgroundDialog ) {
        Interface::AdventureMap & adventureMapInterface = Interface::AdventureMap::Get();

        if ( heroCountBefore != myKingdom.GetHeroes().size() ) {
            // A hero could be recruited in the castle or a hero could be dismissed by opening hero's dialog
            // and switching to the other hero and dismissing this hero. We need to update the hero list scrollbar.
            // NOTICE: we can update the scrollbar only here - after exiting the castle screen not to interfere with castle screen image.
            adventureMapInterface.GetIconsPanel().resetIcons( ICON_HEROES );
        }

        if ( updateFocus ) {
            assert( it != myCastles.end() );

            // When exiting the castle, we must focus on it or on the hero visiting this castle.
            Heroes * heroInCastle = world.getTile( ( *it )->GetIndex() ).getHero();
            if ( heroInCastle == nullptr ) {
                adventureMapInterface.SetFocus( *it );
            }
            else {
                adventureMapInterface.SetFocus( heroInCastle, false );
            }
        }
        else {
            // If we don't update focus, we still have to restore environment sounds and terrain music theme
            restoreSoundsForCurrentFocus();
        }

        // The castle garrison can change
        adventureMapInterface.RedrawFocus();

        // Fade-in game screen only for 640x480 resolution.
        if ( fheroes2::Display::instance().isDefaultSize() ) {
            setDisplayFadeIn();
        }
    }
    else {
        // If we opened the castle dialog from other dialog, we have to restore environment sounds and terrain music theme instead of the castle's music theme
        restoreSoundsForCurrentFocus();
    }
}

void Game::OpenHeroesDialog( Heroes & hero, bool updateFocus, const bool renderBackgroundDialog, const bool disableDismiss /* = false */ )
{
    // setup cursor
    const CursorRestorer cursorRestorer( true, Cursor::POINTER );

    Interface::AdventureMap & adventureMapInterface = Interface::AdventureMap::Get();

    const VecHeroes & myHeroes = hero.GetKingdom().GetHeroes();
    VecHeroes::const_iterator it = std::find( myHeroes.begin(), myHeroes.end(), &hero );

    const bool isDefaultScreenSize = fheroes2::Display::instance().isDefaultSize();
    bool needFade = true;
    int result = Dialog::ZERO;

    while ( it != myHeroes.end() && result != Dialog::CANCEL ) {
        result = ( *it )->OpenDialog( false, needFade, disableDismiss, false, renderBackgroundDialog, false,
                                      fheroes2::getLanguageFromAbbreviation( Settings::Get().getGameLanguage() ) );

        if ( needFade ) {
            needFade = false;
        }

        switch ( result ) {
        case Dialog::PREV:
            if ( it == myHeroes.begin() ) {
                it = myHeroes.end();
            }
            --it;
            break;

        case Dialog::NEXT:
            ++it;
            if ( it == myHeroes.end() ) {
                it = myHeroes.begin();
            }
            break;

        case Dialog::DISMISS:
            AudioManager::PlaySound( M82::KILLFADE );

            ( *it )->ShowPath( false );

            // Check if this dialog is not opened from the other dialog and we will be exiting to the Adventure map.
            if ( renderBackgroundDialog ) {
                // Redraw Adventure map with hidden hero path.
                adventureMapInterface.redraw( Interface::REDRAW_GAMEAREA );

                // Fade-in game screen only for 640x480 resolution.
                if ( isDefaultScreenSize ) {
                    fheroes2::fadeInDisplay();
                }

                ( *it )->FadeOut();
                updateFocus = true;
            }

            ( *it )->Dismiss( 0 );
            it = myHeroes.end();

            result = Dialog::CANCEL;
            break;

        case Dialog::CANCEL:
            needFade = true;
            break;

        default:
            break;
        }
    }

    // If Hero dialog background was not rendered than we have opened it from other dialog (Kingdom Overview or Castle dialog)
    // and there is no need update Adventure map interface at this time.
    if ( renderBackgroundDialog ) {
        if ( updateFocus ) {
            if ( it != myHeroes.end() ) {
                adventureMapInterface.SetFocus( *it, false );
            }
            else {
                adventureMapInterface.ResetFocus( GameFocus::HEROES, false );
            }
        }
        // The hero's army can change
        adventureMapInterface.RedrawFocus();

        // Fade-in game screen only for 640x480 resolution.
        if ( needFade && renderBackgroundDialog && isDefaultScreenSize ) {
            setDisplayFadeIn();
        }
    }
}

int Interface::AdventureMap::GetCursorFocusCastle( const Castle & castle, const Maps::Tile & tile )
{
    switch ( tile.getMainObjectType() ) {
    case MP2::OBJ_NON_ACTION_CASTLE:
    case MP2::OBJ_CASTLE: {
        const Castle * otherCastle = world.getCastle( tile.GetCenter() );

        if ( otherCastle ) {
            return otherCastle->GetColor() == castle.GetColor() ? Cursor::CASTLE : Cursor::POINTER;
        }

        break;
    }

    case MP2::OBJ_HERO: {
        const Heroes * hero = tile.getHero();

        if ( hero ) {
            return hero->GetColor() == castle.GetColor() ? Cursor::HEROES : Cursor::POINTER;
        }

        break;
    }

    default:
        break;
    }

    return Cursor::POINTER;
}

int Interface::AdventureMap::GetCursorFocusShipmaster( const Heroes & hero, const Maps::Tile & tile )
{
    const bool isWater = tile.isWater();

    switch ( tile.getMainObjectType() ) {
    case MP2::OBJ_NON_ACTION_CASTLE:
    case MP2::OBJ_CASTLE: {
        const Castle * castle = world.getCastle( tile.GetCenter() );

        if ( castle ) {
            if ( tile.getMainObjectType() == MP2::OBJ_NON_ACTION_CASTLE && isWater && tile.isPassableFrom( Direction::CENTER, true, false, hero.GetColor() ) ) {
                return Cursor::DistanceThemes( Cursor::CURSOR_HERO_BOAT, hero.getNumOfTravelDays( tile.GetIndex() ) );
            }

            return hero.GetColor() == castle->GetColor() ? Cursor::CASTLE : Cursor::POINTER;
        }

        break;
    }

    case MP2::OBJ_HERO: {
        const Heroes * otherHero = tile.getHero();

        if ( otherHero ) {
            if ( !otherHero->isShipMaster() ) {
                return hero.GetColor() == otherHero->GetColor() ? Cursor::HEROES : Cursor::POINTER;
            }

            if ( otherHero->GetCenter() == hero.GetCenter() ) {
                return Cursor::HEROES;
            }

            if ( hero.GetColor() == otherHero->GetColor() ) {
                return Cursor::DistanceThemes( Cursor::CURSOR_HERO_MEET, hero.getNumOfTravelDays( tile.GetIndex() ) );
            }

            if ( hero.isFriends( otherHero->GetColor() ) ) {
                return Cursor::POINTER;
            }

            return Cursor::DistanceThemes( Cursor::CURSOR_HERO_FIGHT, hero.getNumOfTravelDays( tile.GetIndex() ) );
        }

        break;
    }

    // Some map editors allow to place monsters on water tiles
    case MP2::OBJ_MONSTER:
        return isWater ? Cursor::DistanceThemes( Cursor::CURSOR_HERO_FIGHT, hero.getNumOfTravelDays( tile.GetIndex() ) ) : Cursor::POINTER;

    default:
        if ( isWater ) {
            if ( MP2::isWaterActionObject( tile.getMainObjectType() ) ) {
                return Cursor::DistanceThemes( Cursor::CURSOR_HERO_BOAT_ACTION, hero.getNumOfTravelDays( tile.GetIndex() ) );
            }

            if ( tile.isPassableFrom( Direction::CENTER, true, false, hero.GetColor() ) ) {
                return Cursor::DistanceThemes( Cursor::CURSOR_HERO_BOAT, hero.getNumOfTravelDays( tile.GetIndex() ) );
            }
        }
        else {
            return Cursor::DistanceThemes( Cursor::CURSOR_HERO_ANCHOR, hero.getNumOfTravelDays( tile.GetIndex() ) );
        }

        break;
    }

    return Cursor::POINTER;
}

int Interface::AdventureMap::_getCursorNoFocus( const Maps::Tile & tile )
{
    switch ( tile.getMainObjectType() ) {
    case MP2::OBJ_NON_ACTION_CASTLE:
    case MP2::OBJ_CASTLE: {
        const Castle * castle = world.getCastle( tile.GetCenter() );
        if ( castle && castle->GetColor() == Settings::Get().CurrentColor() ) {
            return Cursor::CASTLE;
        }
        break;
    }
    case MP2::OBJ_HERO: {
        const Heroes * hero = tile.getHero();
        if ( hero && hero->GetColor() == Settings::Get().CurrentColor() ) {
            return Cursor::HEROES;
        }
        break;
    }
    default:
        break;
    }

    return Cursor::POINTER;
}

int Interface::AdventureMap::GetCursorFocusHeroes( const Heroes & hero, const Maps::Tile & tile )
{
    if ( hero.Modes( Heroes::ENABLEMOVE ) ) {
        return Cursor::Get().Themes();
    }

    if ( hero.isShipMaster() ) {
        return GetCursorFocusShipmaster( hero, tile );
    }

    switch ( tile.getMainObjectType() ) {
    case MP2::OBJ_NON_ACTION_CASTLE:
    case MP2::OBJ_CASTLE: {
        const Castle * castle = world.getCastle( tile.GetCenter() );

        if ( castle ) {
            if ( tile.getMainObjectType() == MP2::OBJ_NON_ACTION_CASTLE ) {
                if ( tile.GetPassable() == 0 ) {
                    return ( hero.GetColor() == castle->GetColor() ) ? Cursor::CASTLE : Cursor::POINTER;
                }

                return Cursor::DistanceThemes( Maps::isTileUnderProtection( tile.GetIndex() ) ? Cursor::CURSOR_HERO_FIGHT : Cursor::CURSOR_HERO_MOVE,
                                               hero.getNumOfTravelDays( tile.GetIndex() ) );
            }

            if ( hero.GetIndex() == castle->GetIndex() ) {
                return hero.GetColor() == castle->GetColor() ? Cursor::CASTLE : Cursor::POINTER;
            }

            if ( hero.GetColor() == castle->GetColor() ) {
                return Cursor::DistanceThemes( Cursor::CURSOR_HERO_ACTION, hero.getNumOfTravelDays( castle->GetIndex() ) );
            }

            if ( hero.isFriends( castle->GetColor() ) ) {
                return Cursor::POINTER;
            }

            if ( castle->GetActualArmy().isValid() ) {
                return Cursor::DistanceThemes( Cursor::CURSOR_HERO_FIGHT, hero.getNumOfTravelDays( castle->GetIndex() ) );
            }

            return Cursor::DistanceThemes( Cursor::CURSOR_HERO_ACTION, hero.getNumOfTravelDays( castle->GetIndex() ) );
        }

        break;
    }

    case MP2::OBJ_HERO: {
        const Heroes * otherHero = tile.getHero();

        if ( otherHero ) {
            if ( otherHero->GetCenter() == hero.GetCenter() ) {
                return Cursor::HEROES;
            }

            if ( hero.GetColor() == otherHero->GetColor() ) {
                if ( HotKeyHoldEvent( Game::HotKeyEvent::WORLD_QUICK_SELECT_HERO ) ) {
                    return Cursor::HEROES;
                }
                const int cursor = Cursor::DistanceThemes( Cursor::CURSOR_HERO_MEET, hero.getNumOfTravelDays( tile.GetIndex() ) );

                return cursor != Cursor::POINTER ? cursor : Cursor::HEROES;
            }

            if ( hero.isFriends( otherHero->GetColor() ) ) {
                return Cursor::POINTER;
            }

            return Cursor::DistanceThemes( Cursor::CURSOR_HERO_FIGHT, hero.getNumOfTravelDays( tile.GetIndex() ) );
        }
        break;
    }

    case MP2::OBJ_BOAT:
        return Cursor::DistanceThemes( Cursor::CURSOR_HERO_BOAT, hero.getNumOfTravelDays( tile.GetIndex() ) );

    default:
        if ( MP2::isInGameActionObject( tile.getMainObjectType() ) ) {
            const bool isProtected
                = ( Maps::isTileUnderProtection( tile.GetIndex() ) || ( !hero.isFriends( getColorFromTile( tile ) ) && isCaptureObjectProtected( tile ) ) );

            return Cursor::DistanceThemes( isProtected ? Cursor::CURSOR_HERO_FIGHT : Cursor::CURSOR_HERO_ACTION, hero.getNumOfTravelDays( tile.GetIndex() ) );
        }

        if ( tile.isPassableFrom( Direction::CENTER, hero.isShipMaster(), false, hero.GetColor() ) ) {
            return Cursor::DistanceThemes( Maps::isTileUnderProtection( tile.GetIndex() ) ? Cursor::CURSOR_HERO_FIGHT : Cursor::CURSOR_HERO_MOVE,
                                           hero.getNumOfTravelDays( tile.GetIndex() ) );
        }

        break;
    }

    return Cursor::POINTER;
}

void Interface::AdventureMap::updateCursor( const int32_t tileIndex )
{
    Cursor::Get().SetThemes( GetCursorTileIndex( tileIndex ) );
}

int Interface::AdventureMap::GetCursorTileIndex( int32_t dstIndex )
{
    if ( !Maps::isValidAbsIndex( dstIndex ) ) {
        return Cursor::POINTER;
    }

    const Maps::Tile & tile = world.getTile( dstIndex );

    const PlayerColor playerColor = Settings::Get().CurrentColor();
    const PlayerColorsSet visibilityColors = ( playerColor == PlayerColor::NONE ) ? 0 : Players::GetPlayerFriends( playerColor );
    if ( visibilityColors != 0 && tile.isFog( visibilityColors ) ) {
        return Cursor::POINTER;
    }

    switch ( GetFocusType() ) {
    case GameFocus::HEROES:
        return GetCursorFocusHeroes( *GetFocusHeroes(), tile );

    case GameFocus::CASTLE:
        return GetCursorFocusCastle( *GetFocusCastle(), tile );

    case GameFocus::UNSEL:
        return _getCursorNoFocus( tile );

    default:
        break;
    }

    return Cursor::POINTER;
}

fheroes2::GameMode Interface::AdventureMap::StartGame()
{
    Settings & conf = Settings::Get();

    clearPlannedHeroPaths();

    LocalEvent::Get().setEventPumpCallback( []() { Game::processNetworkEventsDuringModalUi(); } );
    struct EventPumpCallbackRestorer
    {
        ~EventPumpCallbackRestorer()
        {
            LocalEvent::Get().setEventPumpCallback( {} );
        }
    };
    const EventPumpCallbackRestorer eventPumpCallbackRestorer;

    if ( conf.IsGameType( Game::TYPE_NETWORK ) && Game::isNetworkClient() ) {
        return startNetworkClientGame();
    }

    Network::HostGameSession * networkHostSession
        = ( conf.IsGameType( Game::TYPE_NETWORK ) && Game::isNetworkHost() ) ? Game::activeNetworkHostSession() : nullptr;
    const bool isNetworkHost = ( networkHostSession != nullptr );

    std::string lastHostWaitText;
    if ( isNetworkHost ) {
        networkHostSession->setHostUiEnabled( !Game::isHeadlessMode() );
        networkHostSession->setWaitUiCallback( [this, &lastHostWaitText, networkHostSession]( const std::string & playerName ) -> bool {
            if ( Battle::GetArena() != nullptr && Battle::GetArena()->GetInterface() != nullptr ) {
                return handleMainLoopEvents( LocalEvent::Get(), false, false );
            }
            if ( networkHostSession->isHostWatchingBattle() ) {
                return handleMainLoopEvents( LocalEvent::Get(), false, false );
            }
            const std::string message = ( networkHostSession->isHostWaitingForDecision() || networkHostSession->isHostWaitingForBattleTurn() )
                                            ? std::string( _( "Waiting for " ) ) + playerName + "..."
                                            : std::string( _( "Waiting for " ) ) + playerName + _( " to finish battle..." );
            return processNetworkWaitTick( *this, message, lastHostWaitText );
        } );
    }

    const bool isAutoPlaytest{ conf.IsGameType( Game::TYPE_AUTO_PLAYTEST ) };
    const bool isAutoPlaytestAnimationEnabled{ fheroes2::AutoPlaytest::instance().isAnimationEnabled() };
    const bool isSimultaneousGame = ( isSimultaneousTurnMode( conf ) || isNetworkHost ) && !isAutoPlaytest;

    const bool isHotSeatGame = conf.IsGameType( Game::TYPE_HOTSEAT );
    if ( !isHotSeatGame && !isNetworkHost ) {
        // It is not a Hot Seat (multiplayer) game so we set current color to the only human player.
        conf.SetCurrentColor( static_cast<PlayerColor>( Players::HumanColors() ) );
    }

    reset();

    _radar.Build();
    _radar.SetHide( true );
    _iconsPanel.hideIcons( ICON_ANY );
    _statusPanel.Reset();

    // Prepare for render the whole game interface with adventure map filled with fog as it was not uncovered by 'updateMapFogDirections()'.
    redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );

    bool isLoadedFromSave = conf.LoadedGameVersion();
    bool skipTurns = isLoadedFromSave;

    // Set need of fade-in of game screen.
    Game::setDisplayFadeIn();

    GameOver::Result & gameResult = GameOver::Result::Get();
    fheroes2::GameMode res = fheroes2::GameMode::END_TURN;

    std::vector<Player *> sortedPlayers = conf.GetPlayers().getVector();
    std::sort( sortedPlayers.begin(), sortedPlayers.end(), SortPlayers );
    if ( !isLoadedFromSave || world.CountDay() == 1 ) {
        // Clear fog around heroes, castles and mines for all players when starting a new map or if the save was done at the first day.
        for ( Player * player : sortedPlayers ) {
            world.ClearFog( player->GetColor() );

            if ( isAutoPlaytest ) {
                // Every player for auto playtest mode is set as human player controlled by AI.
                player->SetControl( CONTROL_HUMAN );
                player->setAIAutoControlMode( true );
            }
        }
    }

    if ( !isHotSeatGame && !isNetworkHost ) {
        // Fully update fog directions if there will be only one human player.
        Interface::GameArea::updateMapFogDirections();
    }

    if ( isAutoPlaytest && !isAutoPlaytestAnimationEnabled ) {
        // Move the game area to the center of the map and render it once only. We don't need to render the fog again.
        _gameArea.SetCenter( fheroes2::Point{ world.w() / 2, world.h() / 2 } );
        _gameArea.redrawOnlyFog( fheroes2::Display::instance() );
    }

    while ( res == fheroes2::GameMode::END_TURN ) {
        if ( !isLoadedFromSave ) {
            world.NewDay();
        }

        // Check if the game is over at the beginning of a new day
        res = gameResult.checkGameOver();

        if ( res != fheroes2::GameMode::CANCEL ) {
            break;
        }

        if ( isAutoPlaytest ) {
            auto & autoPlaytest = fheroes2::AutoPlaytest::instance();
            if ( static_cast<int32_t>( world.CountDay() ) > autoPlaytest.getMaxDaysInPlaythrough() ) {
                autoPlaytest.markTimeLimit();
                res = fheroes2::GameMode::MAIN_MENU;
                break;
            }

            Game::SetUpdateSoundsOnFocusUpdate( autoPlaytest.areEnvironmentSoundsEnabled() );
        }

        res = fheroes2::GameMode::END_TURN;

        if ( isSimultaneousGame ) {
            // Perform all start-of-day human state updates before either order window so
            // both players collect orders against the same pre-turn World state.
            for ( const Player * player : sortedPlayers ) {
                if ( player == nullptr || player->GetControl() != CONTROL_HUMAN ) {
                    continue;
                }

                Kingdom & kingdom = world.GetKingdom( player->GetColor() );
                if ( !kingdom.isPlay() ) {
                    continue;
                }

                kingdom.ActionBeforeTurn();
                if ( !isLoadedFromSave ) {
                    kingdom.ActionNewDayResourceUpdate( nullptr );
                }
            }

            if ( !isLoadedFromSave && conf.isAutoSaveAtBeginningOfTurnEnabled() ) {
                Game::AutoSave();
            }

            if ( isNetworkHost ) {
                if ( !networkHostSession->syncWorldState() || !networkHostSession->requestOrders() ) {
                    res = fheroes2::GameMode::MAIN_MENU;
                    conf.SetCurrentColor( PlayerColor::NONE );
                    break;
                }

                networkHostSession->beginTurn();

                TurnOrders localOrders;
                localOrders.color = networkHostSession->localColor();
                conf.SetCurrentColor( localOrders.color );

                _radar.SetHide( true );
                _radar.SetRedraw( REDRAW_RADAR_CURSOR );
                _iconsPanel.showIcons( ICON_ANY );
                _iconsPanel.setRedraw();

                _networkHostSleeping = false;
                _networkHostCameraMovedAfterSleep = false;
                res = HumanTurn( isLoadedFromSave, localOrders, true );
                if ( res == fheroes2::GameMode::END_TURN ) {
                    _networkHostSleeping = true;
                }

                if ( res != fheroes2::GameMode::END_TURN ) {
                    conf.SetCurrentColor( PlayerColor::NONE );
                    break;
                }

                syncPlannedHeroPaths( localOrders );
                removeAllHeroMoveOrders( localOrders );

                if ( !networkHostSession->submitLocalOrders( localOrders ) ) {
                    res = fheroes2::GameMode::MAIN_MENU;
                    conf.SetCurrentColor( PlayerColor::NONE );
                    break;
                }

                const Network::HostGameSession::LiveMoveAnimator networkAnimator = [this, networkHostSession]( const PlayerColor color, const PlayerOrder & order ) {
                    animateNetworkLiveMove( color, order, networkHostSession->localColor() );
                };
                std::vector<TurnResolutionResult> networkResults;
                std::string lastHostWaitOrdersText;
                std::string hostAutoSaveNotice;
                std::chrono::steady_clock::time_point hostAutoSaveNoticeUntil{};
                while ( !networkHostSession->allOrdersReady() ) {
                    networkHostSession->process();
                    if ( networkHostSession->consumeHostEndGameRequest() ) {
                        res = fheroes2::GameMode::MAIN_MENU;
                        break;
                    }
                    if ( networkHostSession->consumePlayerDisconnectedFlag() ) {
                        if ( Game::AutoSave() ) {
                            hostAutoSaveNotice = _( "Game auto-saved." );
                            hostAutoSaveNoticeUntil = std::chrono::steady_clock::now() + std::chrono::seconds( 5 );
                        }
                    }
                    bool resolvedReadyOrders = false;
                    const bool liveMoveProcessed = networkHostSession->processPendingLiveMove( networkAnimator );
                    if ( !networkHostSession->resolveReadyOrders( networkResults, false, true, false, &resolvedReadyOrders ) ) {
                        res = fheroes2::GameMode::MAIN_MENU;
                        break;
                    }
                    if ( liveMoveProcessed || resolvedReadyOrders ) {
                        Settings::Get().SetCurrentColor( networkHostSession->localColor() );
                        Interface::GameArea::updateMapFogDirections();
                        reset();
                        ResetFocusKeepingCamera( GameFocus::HEROES, false );
                        _radar.SetHide( false );
                        _statusPanel.Reset();
                        _gameArea.SetUpdateCursor();
                        redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
                        fheroes2::Display::instance().render();
                        lastHostWaitOrdersText.clear();
                    }
                    if ( !networkHostSession->allPlayersJoined() ) {
                        res = fheroes2::GameMode::MAIN_MENU;
                        break;
                    }

                    std::string waitText = hostWaitingOrdersText( *networkHostSession );
                    if ( !hostAutoSaveNotice.empty() ) {
                        if ( std::chrono::steady_clock::now() >= hostAutoSaveNoticeUntil ) {
                            hostAutoSaveNotice.clear();
                        }
                        else {
                            waitText = hostAutoSaveNotice + " " + waitText;
                        }
                    }
                    if ( !processNetworkWaitTick( *this, waitText, lastHostWaitOrdersText ) ) {
                        if ( Game::processExitEvent() == fheroes2::GameMode::QUIT_GAME ) {
                            res = fheroes2::GameMode::QUIT_GAME;
                            break;
                        }
                    }
                    if ( networkHostSession->consumeHostEndGameRequest() ) {
                        res = fheroes2::GameMode::MAIN_MENU;
                        break;
                    }
                }

                // Drain live moves that arrived together with the final orders,
                // then resolve every ready player order batch before the final turn pass.
                if ( res == fheroes2::GameMode::END_TURN ) {
                    while ( networkHostSession->processPendingLiveMove( networkAnimator ) ) {
                        Settings::Get().SetCurrentColor( networkHostSession->localColor() );
                        Interface::GameArea::updateMapFogDirections();
                        reset();
                        ResetFocusKeepingCamera( GameFocus::HEROES, false );
                        _radar.SetHide( false );
                        _statusPanel.Reset();
                        _gameArea.SetUpdateCursor();
                        redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
                        fheroes2::Display::instance().render();
                    }

                    bool resolvedReadyOrders = false;
                    if ( !networkHostSession->resolveReadyOrders( networkResults, false, true, false, &resolvedReadyOrders ) ) {
                        res = fheroes2::GameMode::MAIN_MENU;
                    }
                    else if ( resolvedReadyOrders ) {
                        Settings::Get().SetCurrentColor( networkHostSession->localColor() );
                        Interface::GameArea::updateMapFogDirections();
                        reset();
                        ResetFocusKeepingCamera( GameFocus::HEROES, false );
                        _radar.SetHide( false );
                        _statusPanel.Reset();
                        _gameArea.SetUpdateCursor();
                    }
                }

                if ( res == fheroes2::GameMode::END_TURN ) {
                    redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
                    fheroes2::Display::instance().render();
                }

                if ( res != fheroes2::GameMode::END_TURN ) {
                    conf.SetCurrentColor( PlayerColor::NONE );
                    break;
                }

                if ( !networkHostSession->resolveTurn( networkResults, false, true ) ) {
                    res = fheroes2::GameMode::MAIN_MENU;
                    conf.SetCurrentColor( PlayerColor::NONE );
                    break;
                }
                if ( networkHostSession->consumePlayerDisconnectedFlag() ) {
                    Game::AutoSave();
                }

                sortedPlayers = conf.GetPlayers().getVector();
                std::sort( sortedPlayers.begin(), sortedPlayers.end(), SortPlayers );
                skipTurns = false;
            }
            else {
                std::vector<PlayerColor> simultaneousHumanColors;
                for ( const Player * player : sortedPlayers ) {
                    if ( player != nullptr && player->GetControl() == CONTROL_HUMAN ) {
                        simultaneousHumanColors.push_back( player->GetColor() );
                    }
                }

                SimultaneousTurnSessionCallbacks callbacks;
                callbacks.collectOrders = [&]( const PlayerColor playerColor, TurnOrders & orders, const bool firstLoadedSave ) -> fheroes2::GameMode {
                    AudioManager::ResetAudio();

                    conf.SetCurrentColor( playerColor );

                    _radar.SetHide( true );
                    _radar.SetRedraw( REDRAW_RADAR_CURSOR );

                    if ( isHotSeatGame ) {
                        // Move the area to the center of the map to avoid showing map borders.
                        _gameArea.SetCenter( fheroes2::Point{ world.w() / 2, world.h() / 2 } );

                        if ( conf.getInterfaceType() == InterfaceType::DYNAMIC && _isCurrentInterfaceEvil != conf.isEvilInterfaceEnabled() ) {
                            reset();
                        }

                        _iconsPanel.hideIcons( ICON_ANY );
                        _statusPanel.Reset();

                        // Fully update fog directions in Hot Seat mode to cover the map with fog on player change.
                        Maps::updateFogDirectionsInArea( { 0, 0 }, { world.w(), world.h() }, 0 );

                        redraw( REDRAW_GAMEAREA | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );

                        validateFadeInAndRender();

                        // Reset the music after closing the dialog
                        const AudioManager::MusicRestorer musicRestorer;

                        AudioManager::PlayMusic( MUS::NEW_MONTH, Music::PlaybackMode::PLAY_ONCE );

                        Game::DialogPlayers( playerColor, "", _( "%{color} player's turn." ) );
                    }

                    _iconsPanel.showIcons( ICON_ANY );
                    _iconsPanel.setRedraw();

                    return HumanTurn( firstLoadedSave, orders, true );
                };

                callbacks.beforeResolve = [&]( const PlayerColor playerColor ) { conf.SetCurrentColor( playerColor ); };
                callbacks.afterStateRestore = [&]() {
                    if ( isHotSeatGame ) {
                        _iconsPanel.hideIcons( ICON_ANY );
                        _statusPanel.Reset();
                        reset();
                    }
                };

                const SimultaneousTurnSessionResult sessionResult = RunSimultaneousTurnSession( simultaneousHumanColors, isLoadedFromSave, true, std::move( callbacks ) );
                res = sessionResult.mode;

                if ( res == fheroes2::GameMode::END_TURN ) {
                    sortedPlayers = conf.GetPlayers().getVector();
                    std::sort( sortedPlayers.begin(), sortedPlayers.end(), SortPlayers );
                }
                else {
                    conf.SetCurrentColor( PlayerColor::NONE );
                    break;
                }

                // Both human players' turns were handled above; continue with AI players only.
                skipTurns = false;
            }
        }

        for ( const Player * player : sortedPlayers ) {
            assert( player != nullptr );

            if ( isSimultaneousGame && player->GetControl() == CONTROL_HUMAN ) {
                continue;
            }

            if ( skipTurns ) {
                // Game saves can only be performed during a human player's turn (including when it is under temporary AI control
                // in the case of a debug build), and human players always go first in the turn queue. If we skipped all the human
                // players and still haven't found the current player, then something is clearly wrong here.
                if ( player->GetControl() == CONTROL_AI ) {
                    break;
                }

                if ( !player->isColor( conf.CurrentColor() ) ) {
                    continue;
                }
            }

            // Player with a color equal to conf.CurrentColor() has been found, there is no need for further skips
            skipTurns = false;

            const PlayerColor playerColor = player->GetColor();
            Kingdom & kingdom = world.GetKingdom( playerColor );

            if ( kingdom.isPlay() ) {
                DEBUG_LOG( DBG_GAME, DBG_INFO, world.DateString() << ", color: " << Color::String( playerColor ) << ", resource: " << kingdom.GetFunds().String() )

                _radar.SetHide( true );
                _radar.SetRedraw( REDRAW_RADAR_CURSOR );

                TurnOrders humanOrders;
                humanOrders.color = playerColor;
                bool isFirstHumanCall = true;

                switch ( kingdom.GetControl() ) {
                case CONTROL_HUMAN:
                    // Reset environment sounds and music theme at the beginning of the human turn
                    AudioManager::ResetAudio();

                    conf.SetCurrentColor( playerColor );

                    if ( isHotSeatGame ) {
                        // Move the area to the center of the map to avoid showing map borders.
                        _gameArea.SetCenter( fheroes2::Point{ world.w() / 2, world.h() / 2 } );

                        if ( conf.getInterfaceType() == InterfaceType::DYNAMIC && _isCurrentInterfaceEvil != conf.isEvilInterfaceEnabled() ) {
                            reset();
                        }

                        _iconsPanel.hideIcons( ICON_ANY );
                        _statusPanel.Reset();

                        // Fully update fog directions in Hot Seat mode to cover the map with fog on player change.
                        // TODO: Cover the Adventure map area with fog sprites without rendering the "Game Area" for player change.
                        Maps::updateFogDirectionsInArea( { 0, 0 }, { world.w(), world.h() }, 0 );

                        redraw( REDRAW_GAMEAREA | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );

                        validateFadeInAndRender();

                        // Reset the music after closing the dialog
                        const AudioManager::MusicRestorer musicRestorer;

                        AudioManager::PlayMusic( MUS::NEW_MONTH, Music::PlaybackMode::PLAY_ONCE );

                        Game::DialogPlayers( playerColor, "", _( "%{color} player's turn." ) );
                    }

                    kingdom.ActionBeforeTurn();

                    _iconsPanel.showIcons( ICON_ANY );
                    _iconsPanel.setRedraw();

                    isFirstHumanCall = true;
                    while ( true ) {
                        res = HumanTurn( isFirstHumanCall ? isLoadedFromSave : true, humanOrders );

                        if ( res == fheroes2::GameMode::CANCEL && _resolveOrdersRequested ) {
                            _resolveOrdersRequested = false;

                            TurnOrders immediateOrders;
                            immediateOrders.color = playerColor;

                            if ( const Heroes * focusedHero = GetFocusHeroes(); focusedHero != nullptr ) {
                                const int32_t focusedHeroId = focusedHero->GetID();
                                auto orderIter = std::find_if( humanOrders.orders.begin(), humanOrders.orders.end(),
                                                               [focusedHeroId]( const PlayerOrder & order ) { return order.heroId == focusedHeroId; } );
                                if ( orderIter != humanOrders.orders.end() ) {
                                    if ( orderIter->type == OrderType::MoveHero ) {
                                        removePlannedHeroPath( focusedHeroId );
                                    }
                                    immediateOrders.orders.push_back( std::move( *orderIter ) );
                                    humanOrders.orders.erase( orderIter );
                                }
                            }

                            if ( immediateOrders.empty() ) {
                                immediateOrders = std::move( humanOrders );
                                humanOrders.clear();
                            }

                            if ( !immediateOrders.empty() ) {
                                TurnResolutionResult resolutionResult;
                                const fheroes2::GameMode resolutionMode = Game::ResolveTurnOrders( immediateOrders, resolutionResult, true );
                                if ( resolutionMode != fheroes2::GameMode::CANCEL ) {
                                    res = resolutionMode;
                                    break;
                                }
                            }

                            isFirstHumanCall = false;
                            continue;
                        }

                        break;
                    }

                    if ( res == fheroes2::GameMode::END_TURN ) {
                        syncPlannedHeroPaths( humanOrders );
                        removeAllHeroMoveOrders( humanOrders );

                        if ( !humanOrders.empty() ) {
                            TurnResolutionResult resolutionResult;
                            res = Game::ResolveTurnOrders( humanOrders, resolutionResult, true );
                            if ( res == fheroes2::GameMode::CANCEL ) {
                                res = fheroes2::GameMode::END_TURN;
                            }
                        }
                    }

                    // Skip resetting Audio after winning scenario because MUS::VICTORY should continue playing.
                    if ( res == fheroes2::GameMode::HIGHSCORES_STANDARD ) {
                        break;
                    }

                    // Reset environment sounds and music theme at the end of the human turn.
                    AudioManager::ResetAudio();

                    break;
                case CONTROL_AI:
                    // TODO: remove this temporary assertion
                    assert( res == fheroes2::GameMode::END_TURN );

                    Cursor::Get().SetThemes( Cursor::WAIT );

                    conf.SetCurrentColor( playerColor );

                    _statusPanel.Reset();

                    if ( player->isAIAutoControlMode() && ( !isAutoPlaytest || isAutoPlaytestAnimationEnabled ) ) {
                        // If player gave control to AI we show the radar image and update it fully at the start of player's turn.
                        _radar.SetHide( false );
                        _radar.SetRedraw( REDRAW_RADAR );

                        // We also update the state of castles and heroes to have better visibility of the kingdom state.
                        _iconsPanel.resetIcons( ICON_ANY );
                        _iconsPanel.showIcons( ICON_ANY );
                        _iconsPanel.setRedraw();
                    }
                    else {
                        _statusPanel.SetState( StatusType::STATUS_AITURN );
                    }

                    redraw( 0 );
                    validateFadeInAndRender();

                    // In Hot Seat mode there could be different alliances so we have to update fog directions for some cases.
                    if ( isHotSeatGame || ( isAutoPlaytest && isAutoPlaytestAnimationEnabled ) ) {
                        Maps::updateFogDirectionsInArea( { 0, 0 }, { world.w(), world.h() }, hotSeatAIFogColors( player ) );
                    }

                    if ( !isLoadedFromSave ) {
                        kingdom.ActionNewDayResourceUpdate( nullptr );
                    }

                    kingdom.ActionBeforeTurn();

#if defined( WITH_DEBUG )
                    if ( !isAutoPlaytest && !isLoadedFromSave && player->isAIAutoControlMode() && conf.isAutoSaveAtBeginningOfTurnEnabled() ) {
                        // This is a human player which gave control to AI so we need to do autosave here.
                        Game::AutoSave();
                    }
#endif

                    if ( isNetworkHost ) {
                        networkHostSession->broadcastAITurnStart( playerColor );
                        networkHostSession->syncWorldStateIfChanged();
                        const BattleTraceObserverScope observerScope( &networkHostSession->battleObserver() );
                        res = AI::Planner::Get().KingdomTurn( kingdom );
                        networkHostSession->syncWorldStateIfChanged();
                        networkHostSession->broadcastAITurnEnd();
                    }
                    else {
                        res = AI::Planner::Get().KingdomTurn( kingdom );
                    }
                    // This function must return only game state related values.
                    assert( res != fheroes2::GameMode::CANCEL );

#if defined( WITH_DEBUG )
                    if ( !isAutoPlaytest && !isLoadedFromSave && player->isAIAutoControlMode() && !conf.isAutoSaveAtBeginningOfTurnEnabled() ) {
                        // This is a human player which gave control to AI so we need to do autosave here.
                        Game::AutoSave();
                    }
#endif
                    if ( isAutoPlaytest && kingdom.GetControl() != CONTROL_AI ) {
                        res = fheroes2::GameMode::MAIN_MENU;
                        break;
                    }

                    break;
                default:
                    // So far no other player type is supported so this should not happen.
                    assert( 0 );
                    break;
                }

                if ( res != fheroes2::GameMode::END_TURN ) {
                    break;
                }

                // Check if the game is over after each player's turn
                res = gameResult.checkGameOver();

                if ( res != fheroes2::GameMode::CANCEL ) {
                    break;
                }

                res = fheroes2::GameMode::END_TURN;
            }

            // Reset this after potential HumanTurn() call, but regardless of whether current kingdom
            // is vanquished - next alive kingdom should start a new day from scratch
            isLoadedFromSave = false;
        }

        // We went through all the players, but the current player from the save file is still not found,
        // something is clearly wrong here
        if ( skipTurns ) {
            DEBUG_LOG( DBG_GAME, DBG_WARN,
                       "the current player from the save file was not found"
                           << ", player color: " << Color::String( conf.CurrentColor() ) )

            res = fheroes2::GameMode::MAIN_MENU;
        }

        // Don't carry the current player color to the next turn.
        conf.SetCurrentColor( PlayerColor::NONE );
    }

    // If we are here, the res value should never be fheroes2::GameMode::END_TURN
    assert( res != fheroes2::GameMode::END_TURN );

    Game::setDisplayFadeIn();

    // Do not use fade-out effect when exiting to Highscores screen as in this case name input dialog will be rendered next
    // or when running in auto playtest mode.
    if ( res != fheroes2::GameMode::HIGHSCORES_STANDARD && !isAutoPlaytest ) {
        fheroes2::fadeOutDisplay();
    }

    return res;
}

    fheroes2::GameMode Interface::AdventureMap::processNetworkWaitInterfaceEvents()
    {
        LocalEvent & le = LocalEvent::Get();
        const Settings & conf = Settings::Get();
        const bool isHiddenInterface = conf.isHideInterfaceEnabled();

        if ( _statusPanel.isMouseCaptured() ) {
            _statusPanel.QueueEventProcessing();
            return fheroes2::GameMode::CANCEL;
        }
        if ( _buttonsPanel.isMouseCaptured() ) {
            return _buttonsPanel.queueEventProcessing( false );
        }
        if ( _iconsPanel.isMouseCaptured() ) {
            _iconsPanel.queueEventProcessing();
            return fheroes2::GameMode::CANCEL;
        }
        if ( _radar.isMouseCaptured() ) {
            _radar.QueueEventProcessing();
            return fheroes2::GameMode::CANCEL;
        }
        if ( _gameArea.isDragScroll() ) {
            return fheroes2::GameMode::CANCEL;
        }

        if ( ( !isHiddenInterface || conf.ShowStatus() ) && le.isMouseCursorPosInArea( _statusPanel.GetRect() ) ) {
            _statusPanel.QueueEventProcessing();
        }
        else if ( ( !isHiddenInterface || conf.ShowButtons() ) && le.isMouseCursorPosInArea( _buttonsPanel.GetRect() ) ) {
            return _buttonsPanel.queueEventProcessing( false );
        }
        else if ( ( !isHiddenInterface || conf.ShowIcons() ) && le.isMouseCursorPosInArea( _iconsPanel.GetRect() ) ) {
            _iconsPanel.queueEventProcessing();
        }
        else if ( ( !isHiddenInterface || conf.ShowRadar() ) && le.isMouseCursorPosInArea( _radar.GetRect() ) ) {
            _radar.QueueEventProcessing();
        }
        else if ( isHiddenInterface && conf.ShowControlPanel() && le.isMouseCursorPosInArea( _controlPanel.GetArea() ) ) {
            // Keep the control panel clickable for options while sleeping.
            return fheroes2::GameMode::CANCEL;
        }

        return fheroes2::GameMode::CANCEL;
    }

bool Interface::AdventureMap::animateNetworkLiveMove( const PlayerColor color, const PlayerOrder & order, const PlayerColor viewerColor, const bool interruptible )
{
    if ( color == PlayerColor::NONE || order.type != OrderType::MoveHero ) {
        return false;
    }

    Heroes * hero = world.GetHeroes( order.heroId );
    if ( hero == nullptr || hero->GetColor() != color || !hero->isActive() ) {
        return false;
    }

    const PlayerColorsSet viewerColors = ( viewerColor == PlayerColor::NONE ) ? 0 : Players::GetPlayerFriends( viewerColor );
    if ( !isHeroMoveVisibleForColors( *hero, order, viewerColors ) ) {
        return false;
    }

    const Player * orderingPlayer = Players::Get( color );
    const bool aiControlled = orderingPlayer != nullptr && orderingPlayer->isControlAI();

    Network::ClientGameSession * clientSession = Game::activeNetworkClientSession();
    const bool ownMove = ( color == viewerColor );
    bool followCamera = ownMove;
    if ( !ownMove ) {
        if ( clientSession != nullptr ) {
            followCamera = clientSession->shouldFollowCamera( viewerColor, color );
        }
        else if ( Game::isNetworkHost() ) {
            followCamera = _networkHostSleeping && !_networkHostCameraMovedAfterSleep;
        }
        else {
            followCamera = false;
        }

        if ( followCamera && viewerColors != 0 ) {
            const Maps::Tile & heroTile = world.getTile( hero->GetIndex() );
            if ( heroTile.isFog( viewerColors )
                 || ( Maps::isValidAbsIndex( order.tileIndex ) && world.getTile( order.tileIndex ).isFog( viewerColors ) ) ) {
                followCamera = false;
            }
        }
    }

    Settings & conf = Settings::Get();
    const PlayerColor previousColor = conf.CurrentColor();
    const bool previousHeadless = Game::isHeadlessMode();
    const bool previousAutoResolve = conf.BattleAutoResolve();
    const bool previousPreviewMode = Game::isNetworkPreviewMode();
    const fheroes2::Point cameraBefore = _gameArea.getCurrentCenterInPixels();

    // The local host resolves its own live moves authoritatively. Keep its UI
    // interactive even when battles are auto-resolved, otherwise dialogs from
    // map objects (for example Hut of the Magi) are silently auto-answered.
    const bool localHostMove = Game::isNetworkHost() && color == viewerColor;
    Game::setNetworkPreviewMode( !Game::isNetworkHost() );

    if ( !aiControlled ) {
        conf.SetCurrentColor( color );
    }
    if ( !localHostMove ) {
        Game::setHeadlessMode( true );
        // Clients only replay a preview here and never resolve the real battle.
        // The host, however, must keep the configured battle mode for the
        // resolving player so manual remote battles still open the watcher UI.
        if ( !Game::isNetworkHost() ) {
            conf.setBattleAutoResolve( true );
        }
    }
    if ( aiControlled && followCamera ) {
        // Follow the visible AI hero during its movement animation while
        // keeping the local player's focus and UI context unchanged.
        _gameArea.SetCenter( hero->GetCenter() );
    }

    TurnOrders orders;
    orders.color = color;
    orders.orders.push_back( order );
    TurnResolutionResult result;

    TurnOrders * const previousActiveOrders = activeOrderCollection();
    setActiveOrderCollection( nullptr );
    struct ActiveOrdersRestorer
    {
        TurnOrders * previous;

        ~ActiveOrdersRestorer()
        {
            setActiveOrderCollection( previous );
        }
    };
    const ActiveOrdersRestorer activeOrdersRestorer{ previousActiveOrders };

    // Use the normal interactive resolution path so movement uses the
    // adventure map animation loop; headless mode only suppresses dialogs.
    if ( interruptible ) {
        Game::setNetworkLiveMovePreviewInterruptible( true );
    }
    const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, true, nullptr, followCamera );
    if ( interruptible ) {
        Game::setNetworkLiveMovePreviewInterruptible( false );
    }

    (void)cameraBefore;
    const bool previewBattleTriggered = Game::isNetworkPreviewBattle();
    if ( previewBattleTriggered ) {
        if ( Heroes * previewHero = world.GetHeroes( order.heroId ); previewHero != nullptr ) {
            previewHero->SetMove( false );
            previewHero->GetPath().Reset();
        }
    }

    conf.setBattleAutoResolve( previousAutoResolve );
    Game::setHeadlessMode( previousHeadless );
    Game::setNetworkPreviewMode( previousPreviewMode );
    conf.SetCurrentColor( previousColor );

    return mode == fheroes2::GameMode::CANCEL && !result.isPathBlocked( order.heroId );
}

void Interface::AdventureMap::markNetworkSleepCameraMoved()
{
    if ( Network::ClientGameSession * session = Game::activeNetworkClientSession() ) {
        session->markCameraMovedAfterSleep();
    }
    if ( Game::isNetworkHost() && _networkHostSleeping ) {
        _networkHostCameraMovedAfterSleep = true;
    }
}

fheroes2::GameMode Interface::AdventureMap::startNetworkClientGame()
{
    Settings & conf = Settings::Get();
    Network::ClientGameSession * session = Game::activeNetworkClientSession();
    if ( session == nullptr ) {
        return fheroes2::GameMode::MAIN_MENU;
    }

    const bool isSpectator = session->isSpectator();
    session->setPlayerSleeping( true );

    reset();

    if ( isSpectator ) {
        conf.SetCurrentColor( PlayerColor::NONE );
    }
    else if ( session->localColor() != PlayerColor::NONE ) {
        conf.SetCurrentColor( session->localColor() );
        Interface::GameArea::updateMapFogDirections();
        ResetFocus( GameFocus::FIRSTHERO, false );
    }

    _radar.Build();
    _radar.SetHide( true );
    _iconsPanel.hideIcons( ICON_ANY );
    _statusPanel.Reset();

    redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
    Game::setDisplayFadeIn();
    validateFadeInAndRender();

    uint32_t processedTurnStarts = 0;
    std::string lastClientWaitText;
    while ( true ) {
        while ( session->turnStarts() <= processedTurnStarts && !session->hasResumedOrderRequest() ) {
            const uint32_t updatesBefore = session->worldStateUpdates();
            const PlayerColor aiTurnBefore = session->activeAITurnColor();
            session->process();
            if ( !session->isJoined() ) {
                const NetworkReconnectResult reconnectResult = waitForNetworkClientReconnect( *session );
                if ( reconnectResult == NetworkReconnectResult::Quit ) {
                    return fheroes2::GameMode::QUIT_GAME;
                }
                if ( reconnectResult == NetworkReconnectResult::HostLostRecovery ) {
                    return fheroes2::GameMode::NETWORK_MENU;
                }
                if ( reconnectResult != NetworkReconnectResult::Resumed ) {
                    return fheroes2::GameMode::MAIN_MENU;
                }
                lastClientWaitText.clear();
            }
            const bool allyBattleClosed = session->closeFinishedAllyBattle();
            if ( session->isWatchingAllyBattle() ) {
                LocalEvent & le = LocalEvent::Get();
                if ( !handleMainLoopEvents( le ) ) {
                    if ( Game::processExitEvent() == fheroes2::GameMode::QUIT_GAME ) {
                        return fheroes2::GameMode::QUIT_GAME;
                    }
                }
                continue;
            }
            bool animatedUpdate = false;
            TurnOrders liveMove;
            const PlayerColor viewerColor = isSpectator ? PlayerColor::NONE : session->localColor();
            while ( session->takePendingLiveMove( liveMove ) ) {
                if ( liveMove.color == viewerColor && !liveMove.orders.empty() ) {
                    removePlanForHero( liveMove.orders.front().heroId );
                }
                if ( animateNetworkLiveMove( liveMove.color, liveMove.orders.front(), viewerColor ) ) {
                    animatedUpdate = true;
                }
                session->applyNextDeferredWorldState();
            }
            session->applyDeferredWorldStates();
            bool clientBattleFinished = false;
            const bool clientBattleActive = processClientInteractiveBattle( *session, clientBattleFinished );
            if ( clientBattleActive ) {
                LocalEvent & le = LocalEvent::Get();
                if ( !handleMainLoopEvents( le ) ) {
                    if ( Game::processExitEvent() == fheroes2::GameMode::QUIT_GAME ) {
                        return fheroes2::GameMode::QUIT_GAME;
                    }
                }
                continue;
            }
            if ( clientBattleFinished ) {
                lastClientWaitText.clear();
            }
            processClientInteractiveDecision( *session );
            processClientBattleResults( *session );
            if ( allyBattleClosed || animatedUpdate || session->worldStateUpdates() != updatesBefore || session->activeAITurnColor() != aiTurnBefore ) {
                Settings::Get().SetCurrentColor( isSpectator ? PlayerColor::NONE : session->localColor() );
                if ( !isSpectator ) {
                    Interface::GameArea::updateMapFogDirections();
                }
                reset();
                ResetFocusKeepingCamera( isSpectator ? GameFocus::UNSEL : GameFocus::HEROES, false );

                const int32_t aiHeroId = session->lastChangedAIHeroId();
                if ( aiHeroId >= 0 && session->isPlayerSleeping() && !session->hasCameraMovedAfterSleep() ) {
                    const Heroes * aiHero = world.GetHeroes( aiHeroId );
                    if ( aiHero != nullptr && aiHero->isActive() ) {
                        const PlayerColorsSet viewerColors = isSpectator ? 0 : Players::GetPlayerFriends( session->localColor() );
                        if ( isSpectator || ( viewerColors != 0 && !world.getTile( aiHero->GetIndex() ).isFog( viewerColors ) ) ) {
                            _gameArea.SetCenter( aiHero->GetCenter() );
                        }
                    }
                }

                _radar.SetHide( false );
                _statusPanel.Reset();
                _gameArea.SetUpdateCursor();
                redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
                validateFadeInAndRender();
                lastClientWaitText.clear();
            }

            const std::string waitText = clientWaitingText( *session );
            if ( !processNetworkWaitTick( *this, waitText, lastClientWaitText ) ) {
                if ( Game::processExitEvent() == fheroes2::GameMode::QUIT_GAME ) {
                    return fheroes2::GameMode::QUIT_GAME;
                }
            }
        }
        if ( session->hasResumedOrderRequest() ) {
            if ( session->turnStarts() <= processedTurnStarts ) {
                session->promoteResumedOrderRequest();
            }
            else {
                session->clearResumedOrderRequest();
            }
        }
        ++processedTurnStarts;
        session->setPlayerSleeping( isSpectator );

        reset();
        _radar.Build();
        _radar.SetHide( true );
        _iconsPanel.hideIcons( ICON_ANY );
        _statusPanel.Reset();
        conf.SetCurrentColor( session->isSpectator() ? PlayerColor::NONE : session->localColor() );
        if ( !isSpectator ) {
            // Fog directions are derived render state and are not part of the
            // serialized world snapshot; rebuild them for the local player's
            // point of view after every host update.
            Interface::GameArea::updateMapFogDirections();
        }
        redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
        Game::setDisplayFadeIn();
        validateFadeInAndRender();

        if ( isSpectator ) {
            continue;
        }

        const std::vector<uint8_t> snapshot = Game::SerializeWorldState();
        if ( snapshot.empty() ) {
            return fheroes2::GameMode::MAIN_MENU;
        }

        conf.SetCurrentColor( session->localColor() );

        _radar.SetHide( false );
        _radar.SetRedraw( REDRAW_RADAR | REDRAW_RADAR_CURSOR );
        _iconsPanel.showIcons( ICON_ANY );
        _iconsPanel.setRedraw();
        _statusPanel.Reset();

        if ( conf.getInterfaceType() == InterfaceType::DYNAMIC && _isCurrentInterfaceEvil != conf.isEvilInterfaceEnabled() ) {
            reset();
        }

        redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
        validateFadeInAndRender();

        Game::SaveNetworkRecoveryCopy();

        TurnOrders orders;
        orders.color = session->localColor();
        session->setPlayerSleeping( false );
        const fheroes2::GameMode collectMode = HumanTurn( false, orders, true );
        if ( collectMode != fheroes2::GameMode::END_TURN ) {
            return collectMode;
        }
        session->setPlayerSleeping( true );

        // Restore the latest authority-backed state (including any host updates
        // received while collecting orders) instead of the turn-start snapshot.
        if ( !session->restoreLastAuthoritativeWorldState() && !Game::DeserializeWorldState( snapshot ) ) {
            return fheroes2::GameMode::MAIN_MENU;
        }

        syncPlannedHeroPaths( orders );
        removeAllHeroMoveOrders( orders );

        if ( !session->submitOrders( orders ) ) {
            if ( session->isHostShutdown() || !session->isJoined() ) {
                if ( handleNetworkHostLoss( *session, session->isHostShutdown() ) == fheroes2::GameMode::NETWORK_MENU ) {
                    return fheroes2::GameMode::NETWORK_MENU;
                }
            }
            return fheroes2::GameMode::MAIN_MENU;
        }
    }
}

fheroes2::GameMode Interface::AdventureMap::HumanTurn( const bool isLoadedFromSave, TurnOrders & orders, const bool isOrderCollectionOnly )
{
    if ( !isSimultaneousTurnMode( Settings::Get() ) ) {
        seedPlannedHeroPaths( orders );
        refreshHeroMoveOrders( orders );
        syncPlannedHeroPaths( orders );
        restorePlannedHeroPathDisplay( orders );
    }

    _activeOrders = &orders;
    _ordersAreDeferred = isOrderCollectionOnly;
    _resolveOrdersRequested = false;
    setActiveOrderCollection( isOrderCollectionOnly ? &orders : nullptr );

    if ( Network::ClientGameSession * clientSession = Game::activeNetworkClientSession() ) {
        clientSession->setPlayerSleeping( false );
    }

    if ( isLoadedFromSave ) {
        updateFocus();
    }
    else if ( Settings::Get().IsGameType( Game::TYPE_NETWORK ) && GetFocusType() != GameFocus::UNSEL ) {
        // Keep the selected hero/castle and camera position across network turns.
        const fheroes2::Point center = _gameArea.getCurrentCenterInPixels();
        updateFocus();
        _gameArea.SetCenterInPixels( center );
    }
    else {
        ResetFocus( GameFocus::FIRSTHERO, false );
    }

    _radar.SetHide( false );
    _statusPanel.Reset();
    _gameArea.SetUpdateCursor();

    const Settings & conf = Settings::Get();
    if ( conf.IsGameType( Game::TYPE_HOTSEAT ) ) {
        // TODO: Cache fog directions for all Human players in array to not perform full update at every turn start.

        // Fully update fog directions at the start of player's move in Hot Seat mode as the previous move could be done by opposing player.
        Interface::GameArea::updateMapFogDirections();
    }

    redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );

    validateFadeInAndRender();

    Kingdom & myKingdom = world.GetKingdom( conf.CurrentColor() );

    if ( !isLoadedFromSave && !isOrderCollectionOnly ) {
        if ( 1 < world.CountWeek() && world.BeginWeek() ) {
            ShowNewWeekDialog();
        }

        myKingdom.ActionNewDayResourceUpdate( []( const EventDate & event, const Funds & funds ) {
            const auto & language = Settings::Get().getCurrentMapInfo().getSupportedLanguage();

            if ( funds.GetValidItemsCount() ) {
                fheroes2::showResourceMessage( fheroes2::Text( event.title, fheroes2::FontType::normalYellow(), language ),
                                               fheroes2::Text( event.message, fheroes2::FontType::normalWhite(), language ), Dialog::OK, funds );
            }
            else if ( !event.message.empty() ) {
                const fheroes2::Text header( event.title, fheroes2::FontType::normalYellow(), language );
                const fheroes2::Text body( event.message, fheroes2::FontType::normalWhite(), language );
                fheroes2::showMessage( header, body, Dialog::OK );
            }
        } );

        // The amount of the kingdom resources has changed, the status panel needs to be updated
        redraw( REDRAW_STATUS );
        fheroes2::Display::instance().render();

        if ( conf.isAutoSaveAtBeginningOfTurnEnabled() ) {
            Game::AutoSave();
        }
    }

    GameOver::Result & gameResult = GameOver::Result::Get();

    // Check if the game is over at the beginning of each human-controlled player's turn
    fheroes2::GameMode res = gameResult.checkGameOver();

    const VecCastles & myCastles = myKingdom.GetCastles();
    if ( res == fheroes2::GameMode::CANCEL && myCastles.empty() ) {
        ShowWarningLostTownsDialog();
    }

    int fastScrollRepeatCount = 0;
    const int fastScrollStartThreshold = 2;

    bool isHeroMoving = false;
    bool stopHero = false;

    int heroAnimationFrameCount = 0;
    fheroes2::Point heroAnimationOffset;
    int heroAnimationSpriteId = 0;

    const std::vector<Game::DelayType> delayTypes = { Game::DelayType::CURRENT_HERO_DELAY, Game::DelayType::MAPS_DELAY };

    std::string lastNetworkWaitOverlay;
    std::string lastMovementWaitOverlay;

    LocalEvent & le = LocalEvent::Get();
    Cursor & cursor = Cursor::Get();

    // Resets the cursor to a regular pointer and instructs the game area to update the cursor at the first opportunity
    const auto resetCursor = [this, &cursor]() {
        cursor.SetThemes( Cursor::POINTER );

        _gameArea.SetUpdateCursor();
    };

    // Resets the cursor to a regular pointer and instructs the game area to update the cursor at the first opportunity,
    // but only if the game area does not need to be scrolled
    const auto resetCursorIfNoNeedToScroll = [this, &resetCursor]() {
        if ( _gameArea.NeedScroll() ) {
            return;
        }

        resetCursor();
    };

    while ( res == fheroes2::GameMode::CANCEL ) {
        if ( !handleMainLoopEvents( le, Game::isDelayNeeded( delayTypes ), true ) ) {
            if ( Game::processExitEvent() == fheroes2::GameMode::QUIT_GAME ) {
                res = fheroes2::GameMode::QUIT_GAME;

                break;
            }

            continue;
        }

#if defined( WITH_DEBUG )
        {
            const Player * player = Players::Get( myKingdom.GetColor() );
            assert( player != nullptr );

            // Control has just been transferred to AI, end the turn immediately
            if ( player->isAIAutoControlMode() ) {
                _activeOrders = nullptr;
                _ordersAreDeferred = false;
                setActiveOrderCollection( nullptr );
                return fheroes2::GameMode::END_TURN;
            }
        }
#endif

        if ( Settings::Get().IsGameType( Game::TYPE_NETWORK ) ) {
            if ( Game::isNetworkClient() ) {
                Network::ClientGameSession * networkSession = Game::activeNetworkClientSession();
                if ( networkSession == nullptr ) {
                    _activeOrders = nullptr;
                    _ordersAreDeferred = false;
                    setActiveOrderCollection( nullptr );
                    return fheroes2::GameMode::MAIN_MENU;
                }

                const auto reconnectInHumanTurn = [&]() -> fheroes2::GameMode {
                    const NetworkReconnectResult reconnectResult = waitForNetworkClientReconnect( *networkSession );
                    if ( reconnectResult == NetworkReconnectResult::Quit ) {
                        return fheroes2::GameMode::QUIT_GAME;
                    }
                    if ( reconnectResult == NetworkReconnectResult::HostLostRecovery ) {
                        return fheroes2::GameMode::NETWORK_MENU;
                    }
                    if ( reconnectResult != NetworkReconnectResult::Resumed ) {
                        return fheroes2::GameMode::MAIN_MENU;
                    }
                    if ( !networkSession->restoreLastAuthoritativeWorldState() ) {
                        return fheroes2::GameMode::MAIN_MENU;
                    }
                    orders.color = networkSession->localColor();
                    orders.orders.clear();
                    Settings::Get().SetCurrentColor( networkSession->localColor() );
                    Interface::GameArea::updateMapFogDirections();
                    reset();
                    _activeOrders = &orders;
                    _ordersAreDeferred = isOrderCollectionOnly;
                    setActiveOrderCollection( isOrderCollectionOnly ? &orders : nullptr );
                    ResetFocusKeepingCamera( GameFocus::HEROES, false );
                    _radar.SetHide( false );
                    _statusPanel.Reset();
                    _gameArea.SetUpdateCursor();
                    redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
                    validateFadeInAndRender();
                    lastNetworkWaitOverlay.clear();
                    networkSession->clearResumedOrderRequest();
                    return fheroes2::GameMode::CANCEL;
                };

                if ( !networkSession->isJoined() ) {
                    const fheroes2::GameMode reconnectMode = reconnectInHumanTurn();
                    if ( reconnectMode != fheroes2::GameMode::CANCEL ) {
                        res = reconnectMode;
                        break;
                    }
                }

                const uint32_t updatesBefore = networkSession->worldStateUpdates();
                networkSession->process();
                if ( !networkSession->isJoined() ) {
                    const fheroes2::GameMode reconnectMode = reconnectInHumanTurn();
                    if ( reconnectMode != fheroes2::GameMode::CANCEL ) {
                        res = reconnectMode;
                        break;
                    }
                }
                bool animateUpdate = false;
                TurnOrders liveMove;
                const PlayerColor viewerColor = networkSession->localColor();
                while ( networkSession->takePendingLiveMove( liveMove ) ) {
                    if ( liveMove.color == viewerColor ) {
                        if ( !liveMove.orders.empty() ) {
                            const int32_t startedHeroId = liveMove.orders.front().heroId;
                            orders.orders.erase( std::remove_if( orders.orders.begin(), orders.orders.end(),
                                                                 [startedHeroId]( const PlayerOrder & order ) {
                                                                     return order.type == OrderType::MoveHero && order.heroId == startedHeroId;
                                                                 } ),
                                                 orders.orders.end() );
                            removePlanForHero( startedHeroId );
                        }
                        if ( animateNetworkLiveMove( liveMove.color, liveMove.orders.front(), viewerColor ) ) {
                            animateUpdate = true;
                        }
                    }
                    else {
                        // Play the remote ally's movement while remaining
                        // interruptible: any local input ends the preview
                        // immediately and the authoritative snapshot below is
                        // applied so local order collection never stalls.
                        if ( animateNetworkLiveMove( liveMove.color, liveMove.orders.front(), viewerColor, true ) ) {
                            animateUpdate = true;
                        }
                        (void)Game::consumeNetworkLiveMovePreviewInterrupted();
                    }
                    networkSession->applyNextDeferredWorldState();
                }
                networkSession->applyDeferredWorldStates();
                bool clientBattleFinished = false;
                const bool clientBattleActive = processClientInteractiveBattle( *networkSession, clientBattleFinished );
                if ( clientBattleActive ) {
                    if ( !handleMainLoopEvents( le ) ) {
                        if ( Game::processExitEvent() == fheroes2::GameMode::QUIT_GAME ) {
                            return fheroes2::GameMode::QUIT_GAME;
                        }
                    }
                    continue;
                }
                processClientInteractiveDecision( *networkSession );
                const bool allyBattleClosed = networkSession->closeFinishedAllyBattle();
                if ( networkSession->isWatchingAllyBattle() ) {
                    continue;
                }
                processClientBattleResults( *networkSession );
                if ( networkSession->turnStatus().state == Network::TurnStatusState::Battle ) {
                    updateNetworkWaitDisplay( *this, clientWaitingText( *networkSession ), lastNetworkWaitOverlay );
                    continue;
                }
                if ( !lastNetworkWaitOverlay.empty() ) {
                    lastNetworkWaitOverlay.clear();
                }
                if ( allyBattleClosed || animateUpdate || networkSession->worldStateUpdates() != updatesBefore ) {
                    // The host applied an authoritative update (a cheat or live
                    // movement) while this client was collecting orders. Rebuild
                    // the local view state and re-anchor planned paths to the
                    // heroes' authoritative positions.
                    refreshHeroMoveOrders( orders );
                    syncPlannedHeroPaths( orders );
                    restorePlannedHeroPathDisplay( orders );
                    Settings::Get().SetCurrentColor( networkSession->localColor() );
                    Interface::GameArea::updateMapFogDirections();
                    reset();
                    _activeOrders = &orders;
                    _ordersAreDeferred = isOrderCollectionOnly;
                    setActiveOrderCollection( isOrderCollectionOnly ? &orders : nullptr );
                    ResetFocusKeepingCamera( GameFocus::HEROES, false );
                    _radar.SetHide( false );
                    _statusPanel.Reset();
                    _gameArea.SetUpdateCursor();
                    redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
                    validateFadeInAndRender();
                }
                if ( networkSession->hasPendingLocalLiveMove() ) {
                    updateNetworkWaitDisplay( *this, _( "Waiting to start movement..." ), lastMovementWaitOverlay );
                }
                else if ( !lastMovementWaitOverlay.empty() ) {
                    lastMovementWaitOverlay.clear();
                    redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
                    validateFadeInAndRender();
                }
            }
            else if ( Game::isNetworkHost() ) {
                Network::HostGameSession * networkSession = Game::activeNetworkHostSession();
                if ( networkSession == nullptr ) {
                    _activeOrders = nullptr;
                    _ordersAreDeferred = false;
                    setActiveOrderCollection( nullptr );
                    return fheroes2::GameMode::MAIN_MENU;
                }

                networkSession->process();
                if ( networkSession->consumePlayerDisconnectedFlag() ) {
                    Game::AutoSave();
                }
                const Network::HostGameSession::LiveMoveAnimator animator = [this, networkSession]( const PlayerColor color, const PlayerOrder & order ) {
                    if ( color == networkSession->localColor() ) {
                        animateNetworkLiveMove( color, order, networkSession->localColor() );
                        return;
                    }

                    // Remote ally movement stays animated but yields immediately
                    // to local host input; HostGameSession completes any remaining
                    // path headlessly before broadcasting the authoritative state.
                    animateNetworkLiveMove( color, order, networkSession->localColor(), true );
                };
                bool resolvedReadyOrders = false;
                const bool liveMoveProcessed = networkSession->processPendingLiveMove( animator );
                std::vector<TurnResolutionResult> resolvedResults;
                if ( !networkSession->resolveReadyOrders( resolvedResults, false, true, true, &resolvedReadyOrders ) ) {
                    _activeOrders = nullptr;
                    _ordersAreDeferred = false;
                    setActiveOrderCollection( nullptr );
                    return fheroes2::GameMode::MAIN_MENU;
                }
                if ( liveMoveProcessed || resolvedReadyOrders ) {
                    refreshHeroMoveOrders( orders );
                    syncPlannedHeroPaths( orders );
                    restorePlannedHeroPathDisplay( orders );
                    Settings::Get().SetCurrentColor( networkSession->localColor() );
                    Interface::GameArea::updateMapFogDirections();
                    reset();
                    _activeOrders = &orders;
                    _ordersAreDeferred = isOrderCollectionOnly;
                    setActiveOrderCollection( isOrderCollectionOnly ? &orders : nullptr );
                    ResetFocusKeepingCamera( GameFocus::HEROES, false );
                    _radar.SetHide( false );
                    _statusPanel.Reset();
                    _gameArea.SetUpdateCursor();
                    redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
                    validateFadeInAndRender();
                }
            }
        }

        // Pending timer events
        _statusPanel.TimerEventProcessing();

        if ( isHeroMoving ) {
            // Hero is moving, set the appropriate cursor
            cursor.SetThemes( Cursor::WAIT );

            // If the hero is currently moving, pressing any key or mouse button should stop him. No other actions are possible at this time.
            if ( le.isAnyKeyPressed() || le.MouseClickLeft() || le.isMouseRightButtonPressed() ) {
                stopHero = true;
            }
        }
        else {
            // Hotkeys
            if ( le.isAnyKeyPressed() ) {
                // Adventure map control
                if ( HotKeyPressEvent( Game::HotKeyEvent::GLOBAL_APP_QUIT ) || HotKeyPressEvent( Game::HotKeyEvent::DEFAULT_CANCEL ) ) {
                    res = Game::processExitEvent();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_END_TURN ) ) {
                    res = EventEndTurn();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_NEXT_HERO ) ) {
                    EventNextHero();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_NEXT_TOWN ) ) {
                    EventNextTown();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::MAIN_MENU_NEW_GAME ) ) {
                    res = EventNewGame();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_SAVE_GAME ) ) {
                    EventSaveGame();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_QUICK_SAVE ) ) {
                    if ( !Game::canSaveNetworkGame() ) {
                        fheroes2::showStandardTextMessage( _( "Save Game" ), _( "Only the host can save a network game." ), Dialog::OK );
                    }
                    else if ( !Game::QuickSave() ) {
                        fheroes2::showStandardTextMessage( "", _( "There was an issue during saving." ), Dialog::OK );
                    }
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::MAIN_MENU_LOAD_GAME ) ) {
                    res = EventLoadGame();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_FILE_OPTIONS ) ) {
                    res = EventFileDialog();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_ADVENTURE_OPTIONS ) ) {
                    res = EventAdventureDialog();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_SYSTEM_OPTIONS ) ) {
                    EventSystemDialog();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_PUZZLE_MAP ) ) {
                    EventPuzzleMaps();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_SCENARIO_INFORMATION ) ) {
                    res = EventScenarioInformation();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_CAST_SPELL ) ) {
                    EventCastSpell();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_KINGDOM_SUMMARY ) ) {
                    EventKingdomInfo();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_VIEW_WORLD ) ) {
                    EventViewWorld();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_NETWORK_CHEATS ) ) {
                    if ( Game::showNetworkCheatMenu() ) {
                        Interface::GameArea::updateMapFogDirections();
                        redraw( REDRAW_GAMEAREA | REDRAW_RADAR | REDRAW_ICONS | REDRAW_BUTTONS | REDRAW_STATUS | REDRAW_BORDER );
                        validateFadeInAndRender();
                    }
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_TOGGLE_CONTROL_PANEL ) ) {
                    EventSwitchShowControlPanel();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_TOGGLE_RADAR ) ) {
                    EventSwitchShowRadar();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_TOGGLE_BUTTONS ) ) {
                    EventSwitchShowButtons();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_TOGGLE_STATUS ) ) {
                    EventSwitchShowStatus();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_TOGGLE_ICONS ) ) {
                    EventSwitchShowIcons();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_START_HERO_MOVEMENT ) ) {
                    res = EventHeroMovement();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_DIG_ARTIFACT ) ) {
                    res = EventDigArtifact();
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_SLEEP_HERO ) ) {
                    EventSwitchHeroSleeping();
                }
                // Hero movement control
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_LEFT ) ) {
                    EventKeyArrowPress( Direction::LEFT );
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_RIGHT ) ) {
                    EventKeyArrowPress( Direction::RIGHT );
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_UP ) ) {
                    EventKeyArrowPress( Direction::TOP );
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_DOWN ) ) {
                    EventKeyArrowPress( Direction::BOTTOM );
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_UP_LEFT ) ) {
                    EventKeyArrowPress( Direction::TOP_LEFT );
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_UP_RIGHT ) ) {
                    EventKeyArrowPress( Direction::TOP_RIGHT );
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_DOWN_LEFT ) ) {
                    EventKeyArrowPress( Direction::BOTTOM_LEFT );
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_DOWN_RIGHT ) ) {
                    EventKeyArrowPress( Direction::BOTTOM_RIGHT );
                }
                // Adventure map scrolling control
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_SCROLL_LEFT ) ) {
                    if ( !_gameArea.isDragScroll() && conf.ScrollSpeed() != SCROLL_SPEED_NONE ) {
                        _gameArea.SetScroll( SCROLL_LEFT );
                    }
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_SCROLL_RIGHT ) ) {
                    if ( !_gameArea.isDragScroll() && conf.ScrollSpeed() != SCROLL_SPEED_NONE ) {
                        _gameArea.SetScroll( SCROLL_RIGHT );
                    }
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_SCROLL_UP ) ) {
                    if ( !_gameArea.isDragScroll() && conf.ScrollSpeed() != SCROLL_SPEED_NONE ) {
                        _gameArea.SetScroll( SCROLL_TOP );
                    }
                }
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_SCROLL_DOWN ) ) {
                    if ( !_gameArea.isDragScroll() && conf.ScrollSpeed() != SCROLL_SPEED_NONE ) {
                        _gameArea.SetScroll( SCROLL_BOTTOM );
                    }
                }
                // Default action
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_DEFAULT_ACTION ) ) {
                    res = EventDefaultAction();
                }
                // Open the focused object (hero or castle)
                else if ( HotKeyPressEvent( Game::HotKeyEvent::WORLD_OPEN_FOCUS ) ) {
                    EventOpenFocus();
                }
                else if ( HotKeyHoldEvent( Game::HotKeyEvent::WORLD_QUICK_SELECT_HERO ) ) {
                    const int32_t index = _gameArea.GetValidTileIdFromPoint( le.getMouseCursorPos() );

                    // This tells us that this is a hero owned by the current player and that they can meet, so we switch to the helmet cursor.
                    if ( cursor.Themes() == Cursor::CURSOR_HERO_MEET ) {
                        cursor.SetThemes( GetCursorTileIndex( index ) );
                    }

                    if ( le.MouseClickLeft() ) {
                        EventSwitchFocusedHero( index );
                    }
                }
            }

            if ( res != fheroes2::GameMode::CANCEL ) {
                break;
            }

            const bool isHiddenInterface = conf.isHideInterfaceEnabled();

            // When processing events in the "no interface" mode, care should be taken about the order in which events are handled by different
            // UI elements, since they may overlap. The order of their rendering on the screen is as follows: the status panel is the topmost,
            // followed by the buttons panel, followed by the icons panel, followed by the radar, followed by the control panel, and under all
            // of them there is a game area. It is necessary to process events in exactly the same order in which all these UI elements overlap.
            //
            // When the mouse is captured by any UI element, events should not be handled by other UI elements.
            //
            // Mouse is captured by the status panel
            if ( _statusPanel.isMouseCaptured() ) {
                resetCursor();

                _statusPanel.QueueEventProcessing();
            }
            // Mouse is captured by the buttons panel
            else if ( _buttonsPanel.isMouseCaptured() ) {
                resetCursor();

                res = _buttonsPanel.queueEventProcessing();
            }
            // Mouse is captured by the icons panel
            else if ( _iconsPanel.isMouseCaptured() ) {
                resetCursor();

                _iconsPanel.queueEventProcessing();
            }
            // Mouse is captured by radar
            else if ( _radar.isMouseCaptured() ) {
                resetCursor();

                _radar.QueueEventProcessing();
            }
            // Mouse is captured by the game area for scrolling by dragging
            else if ( _gameArea.isDragScroll() ) {
                _gameArea.QueueEventProcessing();
            }
            else {
                if ( fheroes2::Cursor::isFocusActive() && conf.ScrollSpeed() != SCROLL_SPEED_NONE ) {
                    int scrollDirection = SCROLL_NONE;

                    if ( isScrollLeft( le.getMouseCursorPos() ) ) {
                        scrollDirection |= SCROLL_LEFT;
                    }
                    else if ( isScrollRight( le.getMouseCursorPos() ) ) {
                        scrollDirection |= SCROLL_RIGHT;
                    }
                    if ( isScrollTop( le.getMouseCursorPos() ) ) {
                        scrollDirection |= SCROLL_TOP;
                    }
                    else if ( isScrollBottom( le.getMouseCursorPos() ) ) {
                        scrollDirection |= SCROLL_BOTTOM;
                    }

                    if ( scrollDirection != SCROLL_NONE && _gameArea.isFastScrollEnabled() ) {
                        if ( Game::validateAnimationDelay( Game::DelayType::SCROLL_START_DELAY ) && fastScrollRepeatCount < fastScrollStartThreshold ) {
                            ++fastScrollRepeatCount;
                        }

                        if ( fastScrollRepeatCount >= fastScrollStartThreshold ) {
                            _gameArea.SetScroll( scrollDirection );
                        }
                    }
                    else {
                        fastScrollRepeatCount = 0;
                    }
                }
                else {
                    fastScrollRepeatCount = 0;
                }

                // Re-enable fast scrolling if the cursor movement indicates the need
                if ( !_gameArea.isFastScrollEnabled() && _gameArea.mouseIndicatesFastScroll( le.getMouseCursorPos() ) ) {
                    _gameArea.setFastScrollStatus( true );
                }

                // Cursor is over the status panel
                if ( ( !isHiddenInterface || conf.ShowStatus() ) && le.isMouseCursorPosInArea( _statusPanel.GetRect() ) ) {
                    resetCursorIfNoNeedToScroll();

                    _statusPanel.QueueEventProcessing();
                }
                // Cursor is over the buttons panel
                else if ( ( !isHiddenInterface || conf.ShowButtons() ) && le.isMouseCursorPosInArea( _buttonsPanel.GetRect() ) ) {
                    resetCursorIfNoNeedToScroll();

                    res = _buttonsPanel.queueEventProcessing();
                }
                // Cursor is over the icons panel
                else if ( ( !isHiddenInterface || conf.ShowIcons() ) && le.isMouseCursorPosInArea( _iconsPanel.GetRect() ) ) {
                    resetCursorIfNoNeedToScroll();

                    _iconsPanel.queueEventProcessing();
                }
                // Cursor is over the radar
                else if ( ( !isHiddenInterface || conf.ShowRadar() ) && le.isMouseCursorPosInArea( _radar.GetRect() ) ) {
                    resetCursorIfNoNeedToScroll();

                    _radar.QueueEventProcessing();
                }
                // Cursor is over the control panel
                else if ( isHiddenInterface && conf.ShowControlPanel() && le.isMouseCursorPosInArea( _controlPanel.GetArea() ) ) {
                    resetCursorIfNoNeedToScroll();

                    res = _controlPanel.QueueEventProcessing();
                }
                else if ( !_gameArea.NeedScroll() ) {
                    // Cursor is over the game area
                    if ( le.isMouseCursorPosInArea( _gameArea.GetROI() ) ) {
                        _gameArea.QueueEventProcessing();
                    }
                    // Cursor is somewhere else
                    else {
                        resetCursor();
                    }
                }
            }

            if ( res != fheroes2::GameMode::CANCEL ) {
                break;
            }

            if ( _resolveOrdersRequested ) {
                res = fheroes2::GameMode::CANCEL;
                break;
            }
        }

        // Animation of the hero's movement
        if ( Game::validateAnimationDelay( Game::DelayType::CURRENT_HERO_DELAY ) ) {
            Heroes * hero = GetFocusHeroes();

            if ( hero ) {
                bool resetHeroSprite = false;
                if ( heroAnimationFrameCount > 0 ) {
                    const int32_t heroMovementSkipValue = Game::HumanHeroAnimSpeedMultiplier();

                    _gameArea.ShiftCenter( { heroAnimationOffset.x * heroMovementSkipValue, heroAnimationOffset.y * heroMovementSkipValue } );
                    _gameArea.SetRedraw();

                    if ( heroAnimationOffset != fheroes2::Point() ) {
                        Game::EnvironmentSoundMixer();
                    }

                    heroAnimationFrameCount -= heroMovementSkipValue;
                    if ( ( heroAnimationFrameCount & 0x3 ) == 0 ) { // % 4
                        hero->SetSpriteIndex( heroAnimationSpriteId );

                        if ( heroAnimationFrameCount == 0 ) {
                            resetHeroSprite = true;
                        }
                        else {
                            ++heroAnimationSpriteId;
                        }
                    }
                    const int offsetStep = ( ( 4 - ( heroAnimationFrameCount & 0x3 ) ) & 0x3 ); // % 4
                    hero->SetOffset( { heroAnimationOffset.x * offsetStep, heroAnimationOffset.y * offsetStep } );
                }

                if ( heroAnimationFrameCount == 0 ) {
                    if ( resetHeroSprite ) {
                        hero->SetSpriteIndex( heroAnimationSpriteId - 1 );
                    }

                    if ( hero->isMoveEnabled() ) {
                        if ( hero->Move( 10 == conf.HeroesMoveSpeed() ) ) {
                            // Do not generate a frame as we are going to do it later.
                            Interface::AdventureMap::RedrawLocker redrawLocker( Interface::AdventureMap::Get() );

                            _gameArea.SetCenter( hero->GetCenter() );

                            if ( stopHero ) {
                                hero->SetMove( false );

                                stopHero = false;
                            }
                        }
                        else {
                            // Don't waste resources if there is no movement
                            if ( const fheroes2::Point movement( hero->MovementDirection() ); movement != fheroes2::Point() ) {
                                // Do not generate a frame as we are going to do it later.
                                Interface::AdventureMap::RedrawLocker redrawLocker( Interface::AdventureMap::Get() );

                                const int32_t heroMovementSkipValue = Game::HumanHeroAnimSpeedMultiplier();

                                heroAnimationOffset = movement;
                                _gameArea.ShiftCenter( movement );

                                heroAnimationFrameCount = 32 - heroMovementSkipValue;
                                heroAnimationSpriteId = hero->GetSpriteIndex();
                                if ( heroMovementSkipValue < 4 ) {
                                    hero->SetSpriteIndex( heroAnimationSpriteId - 1 );
                                    hero->SetOffset( { heroAnimationOffset.x * heroMovementSkipValue, heroAnimationOffset.y * heroMovementSkipValue } );
                                }
                                else {
                                    ++heroAnimationSpriteId;
                                }
                            }

                            _gameArea.SetRedraw();
                        }

                        // Update the hero's move status.
                        isHeroMoving = hero->isMoveEnabled();

                        if ( hero->isAction() ) {
                            // The action can not be performed while moving, only after the move is ended.
                            assert( !isHeroMoving );

                            // Check if the game is over after the hero's action.
                            res = gameResult.checkGameOver();

                            hero->ResetAction();
                        }

                        if ( !isHeroMoving ) {
                            // Reset the 'ENABLEMOVE' state on this loop to properly update the cursor in this frame and not in the next.
                            hero->SetMove( false );

                            // During the action and/or movement the adventure map and/or cursor position may have changed, so we should update the cursor image.
                            if ( Game::isFadeInNeeded() ) {
                                // Do not change cursor right now because fade-in is scheduled.
                                _gameArea.SetUpdateCursor();
                            }
                            else {
                                if ( le.isMouseCursorPosInArea( _gameArea.GetROI() ) ) {
                                    // We do not use '_gameArea.SetUpdateCursor()' here because we need to update the cursor before rendering the current frame
                                    // and '_gameArea.QueueEventProcessing()' was called earlier in this loop and will only be able to update the cursor in the
                                    // next loop for the next frame.
                                    cursor.SetThemes( GetCursorTileIndex( _gameArea.GetValidTileIdFromPoint( le.getMouseCursorPos() ) ) );
                                }
                                else {
                                    // When the cursor is not over the game area we use the Pointer cursor.
                                    resetCursor();
                                }
                            }
                        }
                    }
                    else {
                        hero->SetMove( false );

                        isHeroMoving = false;
                        stopHero = false;

                        _gameArea.SetUpdateCursor();
                    }
                }
            }
            else {
                isHeroMoving = false;
                stopHero = false;
            }
        }

        // Scrolling the game area
        if ( !isHeroMoving ) {
            if ( _gameArea.NeedScroll() && Game::validateAnimationDelay( Game::DelayType::SCROLL_DELAY ) ) {
                assert( !_gameArea.isDragScroll() );

                if ( isScrollLeft( le.getMouseCursorPos() ) || isScrollRight( le.getMouseCursorPos() ) || isScrollTop( le.getMouseCursorPos() )
                     || isScrollBottom( le.getMouseCursorPos() ) ) {
                    cursor.SetThemes( _gameArea.GetScrollCursor() );
                }

                _gameArea.Scroll();

                setRedraw( REDRAW_GAMEAREA | REDRAW_RADAR_CURSOR );
            }
            else if ( _gameArea.needDragScrollRedraw() || _gameArea.updateInertia() ) {
                setRedraw( REDRAW_GAMEAREA | REDRAW_RADAR_CURSOR );
            }
        }

        // Check that the kingdom is not vanquished yet (has at least one hero or castle).
        if ( res == fheroes2::GameMode::CANCEL && !myKingdom.isPlay() ) {
            res = fheroes2::GameMode::END_TURN;
        }

        // Render map only if the turn is not over.
        if ( res != fheroes2::GameMode::CANCEL ) {
            break;
        }

        // Map objects animation
        if ( Game::validateAnimationDelay( Game::DelayType::MAPS_DELAY ) ) {
            Game::updateAdventureMapAnimationIndex();

            _gameArea.SetRedraw();
        }

        if ( needRedraw() ) {
            redraw( 0 );

            // If this assertion blows up it means that we are holding a RedrawLocker lock for rendering which should not happen.
            assert( getRedrawMask() == 0 );

            validateFadeInAndRender();
        }
    }

    if ( res == fheroes2::GameMode::END_TURN ) {
        if ( GetFocusHeroes() ) {
            GetFocusHeroes()->ShowPath( false );

            setRedraw( REDRAW_GAMEAREA );
        }

        if ( !isOrderCollectionOnly && myKingdom.isPlay() ) {
            // These warnings should be shown at the end of the turn
            if ( myCastles.empty() ) {
                const uint32_t lostTownDays = myKingdom.GetLostTownDays();

                if ( lostTownDays > Game::GetLostTownDays() ) {
                    Game::DialogPlayers(
                        conf.CurrentColor(), _( "Beware!" ),
                        _( "%{color} player, you have lost your last town. If you do not conquer another town in the next week, you will be eliminated." ) );
                }
                else if ( lostTownDays == 1 ) {
                    Game::DialogPlayers( conf.CurrentColor(), _( "Defeat!" ), _( "%{color} player, your heroes abandon you, and you are banished from this land." ) );
                }
            }

            if ( !conf.isAutoSaveAtBeginningOfTurnEnabled() ) {
                Game::AutoSave();
            }
        }
    }

    _activeOrders = nullptr;
    _ordersAreDeferred = false;
    setActiveOrderCollection( nullptr );

    return res;
}

const PlayerOrder * Interface::AdventureMap::findActivePlayerOrder( const Heroes & hero ) const
{
    if ( _activeOrders == nullptr ) {
        return nullptr;
    }

    return _activeOrders->findHeroMove( hero.GetID() );
}

fheroes2::GameMode Interface::AdventureMap::ResolveTurnOrders( const TurnOrders & orders, TurnResolutionResult & result,
                                                               const std::vector<DecisionOrder> * providedDecisions, const bool allowCameraMovement )
{
    const ResolutionDecisionScope decisionScope( result, providedDecisions );

    Settings & conf = Settings::Get();
    GameOver::Result & gameResult = GameOver::Result::Get();
    LocalEvent & le = LocalEvent::Get();
    Cursor & cursor = Cursor::Get();

    const auto resetCursor = [this, &cursor]() {
        cursor.SetThemes( Cursor::POINTER );

        _gameArea.SetUpdateCursor();
    };

    for ( const PlayerOrder & order : orders.orders ) {
        const ResolutionOrderScope orderScope( order, orders.color );

        if ( order.type != OrderType::MoveHero && order.type != OrderType::DefaultHeroAction && order.type != OrderType::DigArtifact
             && order.type != OrderType::CastSpell && order.type != OrderType::ToggleSleep ) {
            const fheroes2::GameMode managementResult = applyManagementOrder( order, orders.color );
            if ( managementResult != fheroes2::GameMode::CANCEL ) {
                return managementResult;
            }

            continue;
        }

        Heroes * hero = world.GetHeroes( order.heroId );
        if ( hero == nullptr || hero->GetColor() != orders.color || !hero->isActive() ) {
            continue;
        }

        if ( order.type != OrderType::MoveHero ) {
            const fheroes2::GameMode actionResult = applyHeroActionOrder( *hero, order );
            if ( actionResult != fheroes2::GameMode::CANCEL ) {
                return actionResult;
            }

            if ( needRedraw() ) {
                redraw( 0 );
                validateFadeInAndRender();
            }

            continue;
        }

        bool pathBlocked = false;
        const std::list<Route::Step> pathToUse = prepareHeroMovePath( *hero, order, pathBlocked );

        const auto reportBlockedPath = [hero]() {
            Game::DialogPlayers( hero->GetColor(), _( "Path blocked" ), _( "%{color} player, the hero's path was blocked." ) );
        };

        if ( pathBlocked ) {
            result.blockedHeroIds.push_back( order.heroId );
        }

        if ( pathToUse.empty() ) {
            if ( pathBlocked ) {
                reportBlockedPath();
            }
            continue;
        }

        hero->GetPath().Reset();
        hero->GetPath().setPath( pathToUse );
        hero->ShowPath( true );

        if ( !hero->GetPath().isValidForMovement() ) {
            if ( !pathBlocked ) {
                result.blockedHeroIds.push_back( order.heroId );
            }
            reportBlockedPath();
            continue;
        }

        if ( pathBlocked ) {
            reportBlockedPath();
        }

        const bool isNetworkAIPreview = hero->isControlAI() && Game::isNetworkPreviewMode();
        const bool skipFocusForPreview = !allowCameraMovement || isNetworkAIPreview;
        const Game::DelayType heroDelay = isNetworkAIPreview ? Game::DelayType::CURRENT_AI_DELAY : Game::DelayType::CURRENT_HERO_DELAY;
        const std::vector<Game::DelayType> delayTypes = { heroDelay, Game::DelayType::MAPS_DELAY };
        const auto heroAnimSpeedMultiplier = [isNetworkAIPreview]() {
            return isNetworkAIPreview ? Game::AIHeroAnimSpeedMultiplier() : Game::HumanHeroAnimSpeedMultiplier();
        };
        const bool jumpToNextTile = isNetworkAIPreview ? ( conf.AIMoveSpeed() == 10 ) : ( conf.HeroesMoveSpeed() == 10 );

        if ( !hero->MayStillMove( false, true ) ) {
            // The hero cannot spend any movement points this turn. Keep the
            // route visible as a red next-turn movement plan.
            continue;
        }

        if ( skipFocusForPreview ) {
            if ( allowCameraMovement ) {
                _gameArea.SetCenter( hero->GetCenter() );
            }
            hero->SetMove( true, false );
            Game::passAnimationDelay( heroDelay );
        }
        else {
            _startHeroMove( *hero );
        }

        bool stopHero = false;
        int heroAnimationFrameCount = 0;
        fheroes2::Point heroAnimationOffset;
        int heroAnimationSpriteId = 0;

        while ( hero->isActive() && hero->isMoveEnabled() ) {
            if ( !handleMainLoopEvents( le, Game::isDelayNeeded( delayTypes ), true ) ) {
                if ( Game::processExitEvent() == fheroes2::GameMode::QUIT_GAME ) {
                    hero->SetMove( false );

                    return fheroes2::GameMode::QUIT_GAME;
                }

                continue;
            }

            if ( Game::isNetworkLiveMovePreviewInterruptible() && !stopHero
                 && ( le.isAnyKeyPressed() || le.isMouseLeftButtonReleased() || le.isMouseRightButtonPressed() ) ) {
                Game::markNetworkLiveMovePreviewInterrupted();
                hero->SetMove( false );
                hero->SetOffset( {} );

                return fheroes2::GameMode::CANCEL;
            }

            if ( Game::shouldStopHeroMovementOnInput() && ( le.isAnyKeyPressed() || le.MouseClickLeft() || le.isMouseRightButtonPressed() ) ) {
                stopHero = true;
            }

            if ( Game::validateAnimationDelay( heroDelay ) ) {
                bool resetHeroSprite = false;
                if ( heroAnimationFrameCount > 0 ) {
                    const int32_t heroMovementSkipValue = heroAnimSpeedMultiplier();

                    if ( allowCameraMovement ) {
                        _gameArea.ShiftCenter( { heroAnimationOffset.x * heroMovementSkipValue, heroAnimationOffset.y * heroMovementSkipValue } );
                    }
                    _gameArea.SetRedraw();

                    if ( heroAnimationOffset != fheroes2::Point() ) {
                        Game::EnvironmentSoundMixer();
                    }

                    heroAnimationFrameCount -= heroMovementSkipValue;
                    if ( ( heroAnimationFrameCount & 0x3 ) == 0 ) {
                        hero->SetSpriteIndex( heroAnimationSpriteId );

                        if ( heroAnimationFrameCount == 0 ) {
                            resetHeroSprite = true;
                        }
                        else {
                            ++heroAnimationSpriteId;
                        }
                    }

                    const int offsetStep = ( ( 4 - ( heroAnimationFrameCount & 0x3 ) ) & 0x3 );
                    hero->SetOffset( { heroAnimationOffset.x * offsetStep, heroAnimationOffset.y * offsetStep } );
                }

                if ( heroAnimationFrameCount == 0 ) {
                    if ( resetHeroSprite ) {
                        hero->SetSpriteIndex( heroAnimationSpriteId - 1 );
                    }

                    if ( hero->isMoveEnabled() ) {
                        if ( hero->Move( jumpToNextTile ) ) {
                            const RedrawLocker redrawLocker( *this );

                            if ( allowCameraMovement ) {
                                _gameArea.SetCenter( hero->GetCenter() );
                            }

                            if ( stopHero ) {
                                hero->SetMove( false );
                                stopHero = false;
                            }
                        }
                        else {
                            if ( const fheroes2::Point movement( hero->MovementDirection() ); movement != fheroes2::Point() ) {
                                const RedrawLocker redrawLocker( *this );
                                const int32_t heroMovementSkipValue = heroAnimSpeedMultiplier();

                                heroAnimationOffset = movement;
                                if ( allowCameraMovement ) {
                                    _gameArea.ShiftCenter( movement );
                                }

                                heroAnimationFrameCount = 32 - heroMovementSkipValue;
                                heroAnimationSpriteId = hero->GetSpriteIndex();
                                if ( heroMovementSkipValue < 4 ) {
                                    hero->SetSpriteIndex( heroAnimationSpriteId - 1 );
                                    hero->SetOffset( { heroAnimationOffset.x * heroMovementSkipValue, heroAnimationOffset.y * heroMovementSkipValue } );
                                }
                                else {
                                    ++heroAnimationSpriteId;
                                }
                            }

                            _gameArea.SetRedraw();
                        }

                        if ( hero->isAction() ) {
                            const fheroes2::GameMode gameState = gameResult.checkGameOver();

                            hero->ResetAction();

                            if ( gameState != fheroes2::GameMode::CANCEL ) {
                                hero->SetMove( false );

                                return gameState;
                            }
                        }

                        if ( !hero->isMoveEnabled() ) {
                            hero->SetMove( false );

                            if ( Game::isFadeInNeeded() ) {
                                _gameArea.SetUpdateCursor();
                            }
                            else if ( le.isMouseCursorPosInArea( _gameArea.GetROI() ) ) {
                                cursor.SetThemes( GetCursorTileIndex( _gameArea.GetValidTileIdFromPoint( le.getMouseCursorPos() ) ) );
                            }
                            else {
                                resetCursor();
                            }
                        }
                    }
                    else {
                        hero->SetMove( false );
                        _gameArea.SetUpdateCursor();
                    }
                }
            }

            if ( needRedraw() ) {
                redraw( 0 );
                validateFadeInAndRender();
            }
        }

        hero->SetMove( false );
    }

    return fheroes2::GameMode::CANCEL;
}

void Game::processClientNetworkModalUiActions()
{
    Network::ClientGameSession * session = Game::activeNetworkClientSession();
    if ( session == nullptr || !session->isJoined() ) {
        return;
    }

    if ( session->turnStatus().state == Network::TurnStatusState::Battle || session->isInteractiveBattleActive() || session->isWatchingAllyBattle() ) {
        return;
    }

    processClientInteractiveDecision( *session );
}

void Game::ReapplyCollectedOrderPreview( const TurnOrders & orders )
{
    if ( orders.color == PlayerColor::NONE ) {
        return;
    }

    TurnOrders * previousActiveOrders = activeOrderCollection();
    setActiveOrderCollection( nullptr );
    struct ActiveOrdersRestorer
    {
        TurnOrders * previous;

        ~ActiveOrdersRestorer()
        {
            setActiveOrderCollection( previous );
        }
    };
    const ActiveOrdersRestorer restorer{ previousActiveOrders };

    for ( const PlayerOrder & order : orders.orders ) {
        switch ( order.type ) {
        case OrderType::BuildCastle:
        case OrderType::RecruitCastleMonster:
        case OrderType::RecruitCastleHero:
        case OrderType::BuyCastleBoat:
        case OrderType::BuySpellBook:
        case OrderType::MarketplaceTrade:
        case OrderType::DismissHero:
        case OrderType::SetHeroArmy:
        case OrderType::SetHeroArtifacts:
        case OrderType::SetCastleArmy:
            applyManagementOrder( order, orders.color );
            break;
        default:
            break;
        }
    }
}

fheroes2::GameMode Game::ResolveTurnOrders( const TurnOrders & orders, TurnResolutionResult & result, const bool interactive,
                                            const std::vector<DecisionOrder> * providedDecisions, const bool allowCameraMovement )
{
    if ( interactive ) {
        return Interface::AdventureMap::Get().ResolveTurnOrders( orders, result, providedDecisions, allowCameraMovement );
    }

    const ResolutionDecisionScope decisionScope( result, providedDecisions );

    GameOver::Result & gameResult = GameOver::Result::Get();

    for ( const PlayerOrder & order : orders.orders ) {
        const ResolutionOrderScope orderScope( order, orders.color );

        if ( order.type != OrderType::MoveHero && order.type != OrderType::DefaultHeroAction && order.type != OrderType::DigArtifact
             && order.type != OrderType::CastSpell && order.type != OrderType::ToggleSleep ) {
            const fheroes2::GameMode managementResult = applyManagementOrder( order, orders.color );
            if ( managementResult != fheroes2::GameMode::CANCEL ) {
                return managementResult;
            }

            continue;
        }

        Heroes * hero = world.GetHeroes( order.heroId );
        if ( hero == nullptr || hero->GetColor() != orders.color || !hero->isActive() ) {
            continue;
        }

        if ( order.type != OrderType::MoveHero ) {
            const fheroes2::GameMode actionResult = applyHeroActionOrder( *hero, order );
            if ( actionResult != fheroes2::GameMode::CANCEL ) {
                return actionResult;
            }

            continue;
        }

        bool pathBlocked = false;
        const std::list<Route::Step> pathToUse = prepareHeroMovePath( *hero, order, pathBlocked );

        if ( pathBlocked ) {
            result.blockedHeroIds.push_back( order.heroId );
        }

        if ( pathToUse.empty() ) {
            continue;
        }

        hero->GetPath().Reset();
        hero->GetPath().setPath( pathToUse );
        hero->ShowPath( true );

        if ( !hero->GetPath().isValidForMovement() ) {
            if ( !pathBlocked ) {
                result.blockedHeroIds.push_back( order.heroId );
            }
            continue;
        }

        if ( !hero->MayStillMove( false, true ) ) {
            // Preserve an entirely future movement plan for the next turn.
            continue;
        }

        hero->SetMove( true );

        const HeroMoveObserver * moveObserver = activeHeroMoveObserver();
        PlayerOrder streamedOrder;
        bool moveStreamStarted = false;
        const auto finishMoveStream = [&]() {
            if ( moveStreamStarted && moveObserver != nullptr && moveObserver->onMoveEnd ) {
                moveObserver->onMoveEnd( orders.color, streamedOrder );
            }
            moveStreamStarted = false;
        };
        if ( moveObserver != nullptr && moveObserver->onMoveStart != nullptr && !pathToUse.empty() ) {
            streamedOrder = order;
            streamedOrder.path = pathToUse;
            const int32_t destinationIndex = pathToUse.back().GetIndex();
            streamedOrder.tileIndex = destinationIndex;
            streamedOrder.destinationObjectType = world.getTile( destinationIndex ).getMainObjectType();
            streamedOrder.destinationObjectOwner = world.ColorCapturedObject( destinationIndex );
            streamedOrder.pathShown = false;
            moveObserver->onMoveStart( orders.color, streamedOrder );
            moveStreamStarted = true;
        }

        size_t safetyCounter = 0;
        const size_t maxSteps = world.getSize() * 2 + 100;

        while ( hero->isActive() && hero->isMoveEnabled() ) {
            hero->Move( true );

            if ( ++safetyCounter > maxSteps ) {
                hero->SetMove( false );
                break;
            }

            if ( hero->isAction() ) {
                const fheroes2::GameMode gameState = gameResult.checkGameOver();

                hero->ResetAction();

                if ( gameState != fheroes2::GameMode::CANCEL ) {
                    hero->SetMove( false );
                    finishMoveStream();

                    return gameState;
                }
            }
        }

        hero->SetMove( false );
        finishMoveStream();
    }

    return fheroes2::GameMode::CANCEL;
}

void Interface::AdventureMap::mouseCursorAreaClickLeft( const int32_t tileIndex )
{
    Heroes * focusedHero = GetFocusHeroes();
    assert( focusedHero == nullptr || !focusedHero->Modes( Heroes::ENABLEMOVE ) );

    const Maps::Tile & tile = world.getTile( tileIndex );

    switch ( Cursor::WithoutDistanceThemes( Cursor::Get().Themes() ) ) {
    case Cursor::HEROES: {
        Heroes * otherHero = tile.getHero();
        if ( otherHero == nullptr ) {
            break;
        }

        if ( focusedHero == nullptr || focusedHero != otherHero ) {
            SetFocus( otherHero, false );
            RedrawFocus();
        }
        else {
            Game::OpenHeroesDialog( *otherHero, true, true );
        }

        break;
    }

    case Cursor::CASTLE: {
        const MP2::MapObjectType objectType = tile.getMainObjectType();
        if ( MP2::OBJ_NON_ACTION_CASTLE != objectType && MP2::OBJ_CASTLE != objectType ) {
            break;
        }

        Castle * otherCastle = world.getCastle( tile.GetCenter() );
        if ( otherCastle == nullptr ) {
            break;
        }

        const Castle * focusedCastle = GetFocusCastle();

        if ( focusedCastle == nullptr || focusedCastle != otherCastle ) {
            SetFocus( otherCastle );
            RedrawFocus();
        }
        else {
            Game::OpenCastleDialog( *otherCastle );
        }

        break;
    }
    case Cursor::CURSOR_HERO_FIGHT:
    case Cursor::CURSOR_HERO_MOVE:
    case Cursor::CURSOR_HERO_BOAT:
    case Cursor::CURSOR_HERO_ANCHOR:
    case Cursor::CURSOR_HERO_MEET:
    case Cursor::CURSOR_HERO_ACTION:
    case Cursor::CURSOR_HERO_BOAT_ACTION: {
        if ( focusedHero == nullptr ) {
            break;
        }

        ShowPathOrStartMoveHero( focusedHero, tileIndex );

        break;
    }

    default:
        break;
    }
}

void Interface::AdventureMap::mouseCursorAreaPressRight( const int32_t tileIndex ) const
{
#ifndef NDEBUG
    const Heroes * focusedHero = GetFocusHeroes();
#endif
    assert( focusedHero == nullptr || !focusedHero->Modes( Heroes::ENABLEMOVE ) );

    const Settings & conf = Settings::Get();
    const Maps::Tile & tile = world.getTile( tileIndex );

    DEBUG_LOG( DBG_DEVEL, DBG_INFO, '\n' << tile.String() )

    const PlayerColor playerColor = conf.CurrentColor();
    const PlayerColorsSet visibilityColors = ( playerColor == PlayerColor::NONE ) ? 0 : Players::GetPlayerFriends( playerColor );
    if ( !IS_DEVEL() && visibilityColors != 0 && tile.isFog( visibilityColors ) ) {
        Dialog::QuickInfo( tile );
    }
    else {
        switch ( tile.getMainObjectType() ) {
        case MP2::OBJ_NON_ACTION_CASTLE:
        case MP2::OBJ_CASTLE: {
            const Castle * castle = world.getCastle( tile.GetCenter() );

            if ( castle ) {
                Dialog::QuickInfo( *castle );
            }
            else {
                Dialog::QuickInfo( tile );
            }

            break;
        }

        case MP2::OBJ_HERO: {
            const Heroes * heroes = tile.getHero();

            if ( heroes ) {
                Dialog::QuickInfo( *heroes );
            }

            break;
        }

        default:
            Dialog::QuickInfo( tile );
            break;
        }
    }
}

void Interface::AdventureMap::mouseCursorAreaLongPressLeft( const int32_t tileIndex )
{
    EventSwitchFocusedHero( tileIndex );
}
