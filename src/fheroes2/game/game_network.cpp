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

#include "game_network.h"

#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "color.h"
#include "cursor.h"
#include "dialog.h"
#include "game.h" // IWYU pragma: associated
#include "game_hotkeys.h"
#include "game_mainmenu_ui.h"
#include "game_mode.h"
#include "gns_transport.h"
#include "image.h"
#include "lobby.h"
#include "localevent.h"
#include "maps_fileinfo.h"
#include "math_base.h"
#include "players.h"
#include "screen.h"
#include "settings.h"
#include "system.h"
#include "translations.h"
#include "ui_button.h"
#include "ui_dialog.h"
#include "ui_text.h"
#include "ui_tool.h"
#include "ui_window.h"

namespace
{
    struct NetworkSessionHolder
    {
        std::unique_ptr<Network::HostLobby> hostLobby;
        std::unique_ptr<Network::ClientLobby> clientLobby;
    };

    NetworkSessionHolder & networkSessionHolder()
    {
        static NetworkSessionHolder holder;
        return holder;
    }

    bool askText( const char * prompt, std::string & value, const size_t limit )
    {
        return Dialog::inputString( fheroes2::Text{}, fheroes2::Text{ prompt, fheroes2::FontType::normalWhite() }, value, limit, false, {} );
    }

    int chooseNetworkRole()
    {
        std::vector<const char *> texts{ fheroes2::getSupportedText( gettext_noop( "HOST GAME" ), fheroes2::FontType::buttonReleasedWhite() ),
                                         fheroes2::getSupportedText( gettext_noop( "JOIN GAME" ), fheroes2::FontType::buttonReleasedWhite() ),
                                         fheroes2::getSupportedText( gettext_noop( "CANCEL" ), fheroes2::FontType::buttonReleasedWhite() ) };
        fheroes2::ButtonGroup buttons( texts );

        const int32_t titleHeight = 44;
        fheroes2::StandardWindow background( buttons, true, titleHeight );

        const fheroes2::Rect roi = background.activeArea();
        const fheroes2::Text title( _( "Network Game" ), fheroes2::FontType::normalYellow() );
        title.draw( roi.x, roi.y + 10, roi.width, fheroes2::Display::instance() );

        background.renderSymmetricButtons( buttons, titleHeight, true );
        fheroes2::validateFadeInAndRender();

        LocalEvent & le = LocalEvent::Get();
        while ( le.HandleEvents() ) {
            buttons.drawOnState( le );

            for ( size_t i = 0; i < buttons.getButtonsCount(); ++i ) {
                if ( le.MouseClickLeft( buttons.button( i ).area() ) ) {
                    return static_cast<int>( i );
                }
            }

            if ( HotKeyPressEvent( Game::HotKeyEvent::DEFAULT_CANCEL ) ) {
                return 2;
            }
        }

        return 2;
    }

    fheroes2::GameMode runHostLobbyUi( Network::HostLobby & lobby, const uint16_t port )
    {
        fheroes2::Display & display = fheroes2::Display::instance();
        fheroes2::StandardWindow background( 420, 320, true, display );
        const fheroes2::Rect roi = background.activeArea();

        fheroes2::Button buttonStart;
        fheroes2::Button buttonCancel;
        background.renderOkayCancelButtons( buttonStart, buttonCancel );
        buttonStart.disable();

        size_t lastPlayerCount = 0;
        bool redraw = true;

        LocalEvent & le = LocalEvent::Get();
        while ( le.HandleEvents() ) {
            lobby.process();

            const std::vector<Network::LobbyPlayer> players = lobby.players();
            const bool ready = lobby.allPlayersJoined();
            if ( ready != buttonStart.isEnabled() ) {
                if ( ready ) {
                    buttonStart.enable();
                }
                else {
                    buttonStart.disable();
                }
                redraw = true;
            }
            if ( players.size() != lastPlayerCount ) {
                lastPlayerCount = players.size();
                redraw = true;
            }

            if ( redraw ) {
                background.render();

                const fheroes2::Text title( _( "Hosting Network Game" ), fheroes2::FontType::normalYellow() );
                title.draw( roi.x + 16, roi.y + 16, roi.width - 32, display );

                const fheroes2::Text mapText( std::string( _( "Map: " ) ) + lobby.mapId(), fheroes2::FontType::normalWhite() );
                mapText.draw( roi.x + 16, roi.y + 46, roi.width - 32, display );

                const fheroes2::Text portText( std::string( _( "Port: " ) ) + std::to_string( port ), fheroes2::FontType::normalWhite() );
                portText.draw( roi.x + 16, roi.y + 68, roi.width - 32, display );

                const fheroes2::Text rosterTitle( _( "Players:" ), fheroes2::FontType::normalYellow() );
                rosterTitle.draw( roi.x + 16, roi.y + 98, roi.width - 32, display );

                int32_t y = roi.y + 124;
                for ( const Network::LobbyPlayer & player : players ) {
                    std::string role;
                    if ( player.spectator ) {
                        role = _( "Spectator" );
                    }
                    else {
                        role = Color::String( player.color );
                    }
                    if ( player.local ) {
                        role += " (" + std::string( _( "Host" ) ) + ")";
                    }

                    const fheroes2::Text line( player.name + " - " + role, fheroes2::FontType::smallWhite() );
                    line.draw( roi.x + 16, y, roi.width - 32, display );
                    y += line.height() + 4;
                }

                const fheroes2::Text status( ready ? _( "All players joined. Press OK to start the game." ) : _( "Waiting for players to join..." ),
                                             fheroes2::FontType::normalWhite() );
                status.draw( roi.x + 16, roi.y + 236, roi.width - 32, display );

                buttonStart.draw();
                buttonCancel.draw();
                display.render();
                redraw = false;
            }

            if ( buttonStart.isEnabled() && le.MouseClickLeft( buttonStart.area() ) ) {
                if ( lobby.startGame() ) {
                    return fheroes2::GameMode::START_GAME;
                }
            }

            if ( le.MouseClickLeft( buttonCancel.area() ) || HotKeyPressEvent( Game::HotKeyEvent::DEFAULT_CANCEL ) ) {
                lobby.shutdown();
                return fheroes2::GameMode::MAIN_MENU;
            }
        }

        lobby.shutdown();
        return fheroes2::GameMode::QUIT_GAME;
    }

    fheroes2::GameMode runClientLobbyUi( Network::ClientLobby & lobby )
    {
        fheroes2::Display & display = fheroes2::Display::instance();
        fheroes2::StandardWindow background( 420, 300, true, display );
        const fheroes2::Rect roi = background.activeArea();

        fheroes2::Button buttonOk;
        fheroes2::Button buttonCancel;
        background.renderOkayCancelButtons( buttonOk, buttonCancel );
        buttonOk.disable();

        bool redraw = true;
        bool lastJoined = lobby.isJoined();
        LocalEvent & le = LocalEvent::Get();
        while ( le.HandleEvents() ) {
            lobby.process();

            if ( lobby.isRejected() ) {
                const std::string reason = lobby.rejectionReason();
                lobby.shutdown();
                fheroes2::showStandardTextMessage( _( "Connection Rejected" ), reason, Dialog::OK );
                return fheroes2::GameMode::MAIN_MENU;
            }

            const bool joined = lobby.isJoined();
            if ( joined != lastJoined ) {
                lastJoined = joined;
                redraw = true;
            }

            const bool ready = lobby.isReadyToStart();
            if ( ready != buttonOk.isEnabled() ) {
                if ( ready ) {
                    buttonOk.enable();
                }
                else {
                    buttonOk.disable();
                }
                redraw = true;
            }

            if ( redraw ) {
                background.render();

                const fheroes2::Text title( lobby.isSpectator() ? _( "Joining as Spectator" ) : _( "Joining Network Game" ), fheroes2::FontType::normalYellow() );
                title.draw( roi.x + 16, roi.y + 16, roi.width - 32, display );

                const std::string mapLine = lobby.mapId().empty() ? _( "Map: waiting for host..." ) : std::string( _( "Map: " ) ) + lobby.mapId();
                const fheroes2::Text mapText( mapLine, fheroes2::FontType::normalWhite() );
                mapText.draw( roi.x + 16, roi.y + 46, roi.width - 32, display );

                const fheroes2::Text nameText( std::string( _( "Player: " ) ) + lobby.playerName(), fheroes2::FontType::normalWhite() );
                nameText.draw( roi.x + 16, roi.y + 68, roi.width - 32, display );

                std::string statusText;
                if ( !lobby.isJoined() ) {
                    statusText = _( "Connecting to host..." );
                }
                else if ( lobby.isSpectator() ) {
                    statusText = lobby.isWorldSynced() ? _( "World synchronized. Press OK to spectate." ) : _( "Waiting for world state from host..." );
                }
                else {
                    statusText = lobby.isWorldSynced() ? ( std::string( _( "Assigned color: " ) ) + Color::String( lobby.localColor() ) + ". Press OK to start." )
                                                       : _( "Waiting for world state from host..." );
                }

                const fheroes2::Text status( statusText, fheroes2::FontType::normalWhite() );
                status.draw( roi.x + 16, roi.y + 104, roi.width - 32, display );

                buttonOk.draw();
                buttonCancel.draw();
                display.render();
                redraw = false;
            }

            if ( buttonOk.isEnabled() && le.MouseClickLeft( buttonOk.area() ) ) {
                return fheroes2::GameMode::START_GAME;
            }

            if ( le.MouseClickLeft( buttonCancel.area() ) || HotKeyPressEvent( Game::HotKeyEvent::DEFAULT_CANCEL ) ) {
                lobby.shutdown();
                return fheroes2::GameMode::MAIN_MENU;
            }
        }

        lobby.shutdown();
        return fheroes2::GameMode::QUIT_GAME;
    }
}

fheroes2::GameMode Game::NetworkMenu()
{
    clearNetworkSession();

    std::unique_ptr<Network::Transport> transport = Network::createGameNetworkingSocketsTransport();
    if ( !transport ) {
        fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Network support is not available in this build." ), Dialog::OK );
        return fheroes2::GameMode::MAIN_MENU;
    }

    const int role = chooseNetworkRole();
    if ( role == 2 ) {
        return fheroes2::GameMode::MAIN_MENU;
    }
    const bool isHost = ( role == 0 );

    Settings & conf = Settings::Get();
    conf.SetGameType( Game::TYPE_NETWORK );

    std::string mapId;
    std::vector<PlayerColor> humanColors;
    if ( isHost ) {
        const fheroes2::GameMode mapResult = Game::SelectScenario( 2 );
        if ( mapResult != fheroes2::GameMode::START_GAME ) {
            return mapResult;
        }

        Players & players = conf.GetPlayers();
        int humanCount = 0;
        for ( Player * player : players ) {
            if ( player == nullptr ) {
                continue;
            }
            if ( humanCount < 2 && ( player->GetControl() & CONTROL_HUMAN ) ) {
                player->SetControl( CONTROL_HUMAN );
                ++humanCount;
            }
            else {
                player->SetControl( CONTROL_AI );
            }
        }
        if ( humanCount < 2 ) {
            fheroes2::showStandardTextMessage( _( "Network Game" ), _( "This map does not support two human players." ), Dialog::OK );
            return fheroes2::GameMode::MAIN_MENU;
        }
        players.SetStartGame();
        humanColors = PlayerColorsVector( players.GetColors( CONTROL_HUMAN ) );
        if ( humanColors.size() != 2 ) {
            return fheroes2::GameMode::MAIN_MENU;
        }

        mapId = System::GetFileName( conf.getCurrentMapInfo().filename );
    }

    std::string playerName = isHost ? "Host" : "Player";
    if ( !askText( _( "Enter your name:" ), playerName, 16 ) || playerName.empty() ) {
        return fheroes2::GameMode::MAIN_MENU;
    }

    std::string portText = "24567";
    if ( !askText( isHost ? _( "Enter listen port:" ) : _( "Enter host port:" ), portText, 5 ) ) {
        return fheroes2::GameMode::MAIN_MENU;
    }
    const int portValue = std::atoi( portText.c_str() );
    if ( portValue <= 0 || portValue > 65535 ) {
        fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Invalid port number." ), Dialog::OK );
        return fheroes2::GameMode::MAIN_MENU;
    }
    const uint16_t port = static_cast<uint16_t>( portValue );

    if ( isHost ) {
        auto lobby = std::make_unique<Network::HostLobby>( std::move( transport ), mapId, playerName, humanColors );
        if ( !lobby->start( Network::Endpoint{ "", port } ) ) {
            fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Unable to listen for connections." ), Dialog::OK );
            return fheroes2::GameMode::MAIN_MENU;
        }

        const fheroes2::GameMode result = runHostLobbyUi( *lobby, port );
        if ( result == fheroes2::GameMode::START_GAME ) {
            networkSessionHolder().hostLobby = std::move( lobby );
        }
        return result;
    }

    std::string address = "127.0.0.1";
    if ( !askText( _( "Enter host address:" ), address, 64 ) || address.empty() ) {
        return fheroes2::GameMode::MAIN_MENU;
    }

    const int spectatorAnswer = fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Join as a spectator (watch without playing)?" ), Dialog::YES | Dialog::NO );
    const bool isSpectator = ( spectatorAnswer == Dialog::YES );

    // Joining clients do not choose a map locally: the host's map ID and the
    // authoritative human-color assignment arrive during handshake and world
    // synchronization.
    auto lobby = std::make_unique<Network::ClientLobby>( std::move( transport ), std::string(), playerName, std::vector<PlayerColor>(), isSpectator, isSpectator,
                                                         false );
    if ( !lobby->connect( Network::Endpoint{ address, port } ) ) {
        fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Unable to connect to host." ), Dialog::OK );
        return fheroes2::GameMode::MAIN_MENU;
    }

    const fheroes2::GameMode result = runClientLobbyUi( *lobby );
    if ( result == fheroes2::GameMode::START_GAME ) {
        networkSessionHolder().clientLobby = std::move( lobby );
    }
    return result;
}

bool Game::isNetworkHost()
{
    return networkSessionHolder().hostLobby != nullptr;
}

bool Game::isNetworkClient()
{
    return networkSessionHolder().clientLobby != nullptr;
}

Network::HostGameSession * Game::activeNetworkHostSession()
{
    return networkSessionHolder().hostLobby ? &networkSessionHolder().hostLobby->gameSession() : nullptr;
}

Network::ClientGameSession * Game::activeNetworkClientSession()
{
    return networkSessionHolder().clientLobby ? &networkSessionHolder().clientLobby->gameSession() : nullptr;
}

void Game::clearNetworkSession()
{
    networkSessionHolder().hostLobby.reset();
    networkSessionHolder().clientLobby.reset();
}
