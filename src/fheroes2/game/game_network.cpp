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

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "color.h"
#include "cursor.h"
#include "dialog.h"
#include "dir.h"
#include "game.h" // IWYU pragma: associated
#include "game_hotkeys.h"
#include "game_io.h"
#include "game_mainmenu_ui.h"
#include "game_mode.h"
#include "game_session.h"
#include "game_turn_orders.h"
#include "gns_transport.h"
#include "heroes.h"
#include "image.h"
#include "lobby.h"
#include "localevent.h"
#include "maps_fileinfo.h"
#include "maps_tiles.h"
#include "maps_tiles_helper.h"
#include "math_base.h"
#include "players.h"
#include "protocol.h"
#include "screen.h"
#include "settings.h"
#include "system.h"
#include "tools.h"
#include "translations.h"
#include "ui_button.h"
#include "ui_dialog.h"
#include "ui_language.h"
#include "ui_text.h"
#include "ui_tool.h"
#include "ui_window.h"
#include "world.h"

namespace
{
    std::chrono::steady_clock::time_point lastNetworkHostAIUpdate{};
    bool networkUiEventPumpingPaused = false;
    bool inNetworkUiEventPump = false;
    Network::HostGameSession * hostSessionTestOverride = nullptr;
    Network::ClientGameSession * clientSessionTestOverride = nullptr;
    Game::NetworkDecisionProvider networkDecisionProvider;

    constexpr uint16_t defaultRendezvousPort = 24568;
    constexpr const char * defaultRendezvousRoom = "24567";

    struct NetworkSessionHolder
    {
        std::unique_ptr<Network::HostLobby> hostLobby;
        std::unique_ptr<Network::ClientLobby> clientLobby;
        Game::NetworkLaunchOptions launchOptions;
    };

    NetworkSessionHolder & networkSessionHolder()
    {
        static NetworkSessionHolder holder;
        return holder;
    }

    void printNetworkCommandLineUsage()
    {
        std::cerr << "Network options:\n"
                  << "  --network-host <map|save>   Host a game with a map or saved game file\n"
                  << "  --network-load <save>       Host a game loaded from a save file\n"
                  << "  --network-join <address>    Join a host or rendezvous server (address[:port])\n"
                  << "  --network-port <port>       Optional direct host port (default 24567)\n"
                  << "  --network-relay <server>    Host/join through a rendezvous server (default port 24568)\n"
                  << "  --network-room <code>       Rendezvous room code (default 24567)\n"
                  << "  --network-stun <servers>    Optional STUN server list for rendezvous P2P\n"
                  << "  --network-turn <server>     Optional TURN relay server for strict NATs\n"
                  << "  --network-turn-user <name>  TURN username\n"
                  << "  --network-turn-password <p> TURN password\n"
                  << "  --network-name <name>       Optional player name\n"
                  << "  --network-players <count>   Host number of human players (2-6)\n"
                  << "  --network-spectator         Join as a spectator (join mode only)\n"
                  << "  --network-auto-start        Start/accept the lobby automatically when ready\n"
                  << "  --network-cheat <name>      Host-side multiplayer cheat (explore-fog)\n";
    }

    bool parsePort( const std::string & text, uint16_t & port )
    {
        if ( text.empty() ) {
            return false;
        }
        char * end = nullptr;
        const long value = std::strtol( text.c_str(), &end, 10 );
        if ( end == text.c_str() || *end != '\0' || value <= 0 || value > 65535 ) {
            return false;
        }
        port = static_cast<uint16_t>( value );
        return true;
    }

    bool isValidNetworkRoom( const std::string & room )
    {
        if ( room.empty() || room.size() > 64 ) {
            return false;
        }
        for ( const char character : room ) {
            const bool valid = ( character >= 'a' && character <= 'z' ) || ( character >= 'A' && character <= 'Z' ) || ( character >= '0' && character <= '9' )
                               || character == '_' || character == '-' || character == '.';
            if ( !valid ) {
                return false;
            }
        }
        return true;
    }

    bool parseRendezvousServer( const std::string & input, std::string & host, uint16_t & port )
    {
        if ( input.empty() ) {
            return false;
        }
        for ( const char character : input ) {
            if ( character == ' ' || character == '\t' || character == '\r' || character == '\n' || character == '/' || character == '\\' ) {
                return false;
            }
        }

        port = defaultRendezvousPort;
        host.clear();
        if ( input.front() == '[' ) {
            const size_t bracketPos = input.find( ']' );
            if ( bracketPos == std::string::npos || bracketPos <= 1 ) {
                return false;
            }
            host = input.substr( 1, bracketPos - 1 );
            if ( bracketPos + 1 < input.size() ) {
                if ( input[bracketPos + 1] != ':' || !parsePort( input.substr( bracketPos + 2 ), port ) ) {
                    return false;
                }
            }
            return !host.empty();
        }

        const size_t firstColon = input.find( ':' );
        const size_t lastColon = input.rfind( ':' );
        if ( firstColon != std::string::npos && firstColon == lastColon ) {
            host = input.substr( 0, firstColon );
            if ( !parsePort( input.substr( firstColon + 1 ), port ) ) {
                return false;
            }
        }
        else {
            host = input;
        }
        return !host.empty();
    }

    std::string fileExtensionLower( const std::string & path )
    {
        const std::string fileName = System::GetFileName( path );
        const size_t dotPos = fileName.rfind( '.' );
        if ( dotPos == std::string::npos ) {
            return {};
        }
        return StringLower( fileName.substr( dotPos + 1 ) );
    }

    bool readMapFileForCli( const std::string & path, Maps::FileInfo & info )
    {
        const std::string extension = fileExtensionLower( path );
        if ( extension == "fh2m" ) {
            return info.readResurrectionMap( path, false, fheroes2::getCurrentLanguage() );
        }
        if ( extension == "mp2" || extension == "mx2" ) {
            return info.readMP2Map( path, false );
        }
        return false;
    }

    bool matchesMapQuery( const std::string & query, const Maps::FileInfo & info )
    {
        const std::string fileName = System::GetFileName( info.filename );
        std::string fileBase = fileName;
        const size_t dotPos = fileBase.rfind( '.' );
        if ( dotPos != std::string::npos ) {
            fileBase.resize( dotPos );
        }

        return StringLower( info.filename ) == query || StringLower( fileName ) == query || StringLower( fileBase ) == query
               || StringLower( info.name ) == query;
    }

    bool findMapForCli( const std::string & query, Maps::FileInfo & foundInfo )
    {
        if ( System::IsFile( query ) && readMapFileForCli( query, foundInfo ) ) {
            return true;
        }

        const std::string requested = StringLower( query );
        const bool isPOLSupported = Settings::Get().isPriceOfLoyaltySupported();

        ListFiles mapFiles = Settings::FindFiles( "maps", ".mp2", false );
        if ( isPOLSupported ) {
            mapFiles.Append( Settings::FindFiles( "maps", ".mx2", false ) );
            mapFiles.Append( Settings::FindFiles( "maps", ".fh2m", false ) );
        }

        for ( const std::string & mapFile : mapFiles ) {
            Maps::FileInfo info;
            if ( !readMapFileForCli( mapFile, info ) ) {
                continue;
            }
            if ( matchesMapQuery( requested, info ) ) {
                foundInfo = std::move( info );
                return true;
            }
        }
        return false;
    }

    bool findSaveForCli( const std::string & query, std::string & foundPath )
    {
        const auto checkFile = [&foundPath]( const std::string & candidate ) {
            if ( System::IsFile( candidate ) ) {
                foundPath = candidate;
                return true;
            }
            return false;
        };

        const std::string extension = fileExtensionLower( query );
        const auto isSaveExtension = []( const std::string & ext ) {
            return ext == "sav" || ext == "savc" || ext == "savh" || ext == "savm";
        };

        if ( extension.empty() ) {
            if ( checkFile( query ) || checkFile( System::concatPath( Game::GetSaveDir(), query ) ) ) {
                return true;
            }

            for ( const char * saveExtension : { ".savm", ".savh", ".sav" } ) {
                const std::string withExtension = query + saveExtension;
                if ( checkFile( withExtension ) || checkFile( System::concatPath( Game::GetSaveDir(), withExtension ) ) ) {
                    return true;
                }
            }
            return false;
        }

        if ( !isSaveExtension( extension ) ) {
            return false;
        }

        return checkFile( query ) || checkFile( System::concatPath( Game::GetSaveDir(), query ) );
    }

    bool ensureNetworkHumanSlotCount( const int minimum )
    {
        Settings & conf = Settings::Get();
        const Maps::FileInfo & mapInfo = conf.getCurrentMapInfo();
        Players & players = conf.GetPlayers();

        int humanCount = Color::Count( players.GetColors( CONTROL_HUMAN, true ) );
        if ( humanCount >= minimum ) {
            return true;
        }

        for ( const PlayerColor color : PlayerColorsVector( mapInfo.AllowCompHumanColors() & mapInfo.kingdomColors ) ) {
            const Player * player = Players::Get( color );
            if ( player == nullptr || player->isControlHuman() ) {
                continue;
            }

            Players::SetPlayerControl( color, CONTROL_HUMAN );
            ++humanCount;
            if ( humanCount >= minimum ) {
                break;
            }
        }

        return humanCount >= minimum;
    }

    std::string localHostIPText()
    {
        const std::vector<std::string> addresses = System::GetLocalIPv4Addresses();
        if ( addresses.empty() ) {
            return _( "Unavailable" );
        }

        std::string result = addresses.front();
        for ( size_t i = 1; i < addresses.size(); ++i ) {
            result += ", ";
            result += addresses[i];
        }
        return result;
    }

    std::string formatNetworkAddress( const std::string & address, const uint16_t port )
    {
        const std::string host = ( address.find( ':' ) != std::string::npos && ( address.empty() || address.front() != '[' ) ) ? "[" + address + "]" : address;
        return host + ":" + std::to_string( port );
    }

    const char * connectionPathLabel( const Network::ConnectionPath path )
    {
        switch ( path ) {
        case Network::ConnectionPath::Direct:
            return _( "Direct" );
        case Network::ConnectionPath::Relayed:
            return _( "Relayed" );
        case Network::ConnectionPath::Unknown:
        default:
            return _( "Unknown" );
        }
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

    fheroes2::GameMode runHostLobbyUi( Network::HostLobby & lobby, const Network::Endpoint & endpoint, const bool autoStart )
    {
        fheroes2::Display & display = fheroes2::Display::instance();
        fheroes2::StandardWindow background( 560, 420, true, display );
        const fheroes2::Rect roi = background.activeArea();

        fheroes2::Button buttonStart;
        fheroes2::Button buttonCancel;
        background.renderOkayCancelButtons( buttonStart, buttonCancel );
        buttonStart.disable();

        const fheroes2::Rect selectMapRect{ roi.x + 330, roi.y + 25, 102, 18 };
        const fheroes2::Rect loadGameRect{ roi.x + 442, roi.y + 25, 102, 18 };

        bool redraw = true;
        std::string lastSignature;
        std::string feedback;
        std::vector<fheroes2::Rect> playerRects;
        std::vector<fheroes2::Rect> typeRects;
        std::vector<fheroes2::Rect> teamRects;
        std::vector<Network::LobbySlot> drawnSlots;

        LocalEvent & le = LocalEvent::Get();
        while ( le.HandleEvents() ) {
            lobby.process();

            const std::vector<Network::LobbySlot> slots = lobby.slots();
            const std::vector<Network::LobbyPlayer> players = lobby.players();
            const Network::TransportServiceStatus serviceStatus = lobby.serviceStatus();
            const Network::PortMappingResult portMapping = lobby.portMappingResult();
            const bool mapSelected = !lobby.mapId().empty();
            const bool ready = mapSelected && lobby.allPlayersJoined() && lobby.allClientsReady();
            if ( ready != buttonStart.isEnabled() ) {
                if ( ready ) {
                    buttonStart.enable();
                }
                else {
                    buttonStart.disable();
                }
                redraw = true;
            }

            std::string signature;
            signature += ready ? '1' : '0';
            signature += lobby.mapId();
            signature += std::to_string( static_cast<int>( serviceStatus.state ) );
            signature += serviceStatus.message;
            signature += portMapping.mapped ? 'M' : 'U';
            signature += std::to_string( static_cast<int>( portMapping.method ) );
            signature += std::to_string( portMapping.externalPort );
            signature += portMapping.externalAddress;
            signature += portMapping.error;
            for ( const Network::LobbySlot & slot : slots ) {
                signature += std::to_string( static_cast<int>( slot.color ) );
                signature += slot.human ? 'H' : 'A';
                signature += slot.occupied ? 'O' : 'F';
                signature += slot.ready ? 'R' : 'N';
                signature += std::to_string( slot.playerSlot );
                signature += slot.playerName;
                signature += std::to_string( slot.team );
                signature += std::to_string( static_cast<int>( slot.connectionPath ) );
                signature += ';';
            }
            for ( const Network::LobbyPlayer & player : players ) {
                signature += player.name;
                signature += std::to_string( player.slot );
                signature += std::to_string( static_cast<int>( player.color ) );
                signature += std::to_string( static_cast<int>( player.connectionPath ) );
                signature += player.spectator ? 'S' : ( player.local ? 'L' : 'P' );
                signature += ';';
            }
            if ( signature != lastSignature ) {
                lastSignature = signature;
                redraw = true;
            }

            if ( autoStart && ready ) {
                if ( lobby.startGame() ) {
                    return fheroes2::GameMode::START_GAME;
                }
            }

            if ( redraw ) {
                background.render();
                playerRects.clear();
                typeRects.clear();
                teamRects.clear();
                drawnSlots = slots;

                const fheroes2::Text title( _( "Hosting Network Game" ), fheroes2::FontType::normalYellow() );
                title.draw( roi.x + 16, roi.y + 8, roi.width - 32, display );

                fheroes2::Text mapText( std::string( _( "Map: " ) ) + ( mapSelected ? lobby.mapId() : std::string( _( "No map selected" ) ) ),
                                        fheroes2::FontType::normalWhite() );
                mapText.fitToOneRow( 300 );
                mapText.draw( roi.x + 16, roi.y + 28, 300, display );

                fheroes2::DrawRect( display, selectMapRect, 214 );
                const fheroes2::Text selectMapText( _( "SELECT MAP" ), fheroes2::FontType::smallWhite() );
                selectMapText.draw( selectMapRect.x, selectMapRect.y + 2, selectMapRect.width, display );

                fheroes2::DrawRect( display, loadGameRect, 214 );
                const fheroes2::Text loadGameText( _( "LOAD GAME" ), fheroes2::FontType::smallWhite() );
                loadGameText.draw( loadGameRect.x, loadGameRect.y + 2, loadGameRect.width, display );

                if ( !endpoint.room.empty() ) {
                    fheroes2::Text serverText( std::string( _( "Server: " ) ) + formatNetworkAddress( endpoint.address, endpoint.port ),
                                               fheroes2::FontType::normalWhite() );
                    serverText.fitToOneRow( roi.width - 32 );
                    serverText.draw( roi.x + 16, roi.y + 48, roi.width - 32, display );

                    fheroes2::Text roomText( std::string( _( "Room: " ) ) + endpoint.room, fheroes2::FontType::normalWhite() );
                    roomText.fitToOneRow( roi.width - 32 );
                    roomText.draw( roi.x + 16, roi.y + 66, roi.width - 32, display );
                }
                else {
                    std::string hostLine = std::string( _( "Host IP: " ) ) + localHostIPText();
                    if ( portMapping.mapped && !portMapping.externalAddress.empty() ) {
                        hostLine += std::string( "  " ) + _( "Public IP: " ) + portMapping.externalAddress;
                    }
                    fheroes2::Text ipText( hostLine, fheroes2::FontType::normalWhite() );
                    ipText.fitToOneRow( roi.width - 32 );
                    ipText.draw( roi.x + 16, roi.y + 48, roi.width - 32, display );

                    const uint16_t advertisedPort = portMapping.mapped && portMapping.externalPort != 0 ? portMapping.externalPort : endpoint.port;
                    std::string portLine = std::string( _( "Port: " ) ) + std::to_string( advertisedPort );
                    if ( portMapping.mapped ) {
                        portLine += portMapping.method == Network::PortMappingMethod::UPnP ? " (UPnP)" : " (NAT-PMP)";
                    }
                    const fheroes2::Text portText( portLine, fheroes2::FontType::normalWhite() );
                    portText.draw( roi.x + 16, roi.y + 66, roi.width - 32, display );
                }

                const fheroes2::Text rosterTitle( _( "Players:" ), fheroes2::FontType::normalYellow() );
                rosterTitle.draw( roi.x + 16, roi.y + 88, roi.width - 32, display );

                int32_t y = roi.y + 108;
                if ( slots.empty() ) {
                    for ( const Network::LobbyPlayer & player : players ) {
                        std::string role;
                        if ( player.spectator ) {
                            role = _( "Spectator" );
                        }
                        else if ( player.local ) {
                            role = _( "Host" );
                        }
                        else {
                            role = _( "Waiting for map" );
                        }
                        if ( !player.local ) {
                            role += " [";
                            role += connectionPathLabel( player.connectionPath );
                            role += "]";
                        }

                        fheroes2::Text line( player.name + " - " + role, fheroes2::FontType::smallWhite() );
                        line.fitToOneRow( roi.width - 32 );
                        line.draw( roi.x + 16, y, roi.width - 32, display );
                        y += 22;
                    }
                }
                else {
                    for ( const Network::LobbySlot & slot : slots ) {
                        std::string occupant;
                        if ( slot.local ) {
                            occupant = slot.playerName + " (" + std::string( _( "Host" ) ) + ")";
                        }
                        else if ( slot.occupied ) {
                            occupant = slot.playerName;
                        }
                        else if ( slot.human ) {
                            occupant = _( "Open" );
                        }
                        else {
                            occupant = _( "Computer" );
                        }
                        if ( slot.occupied ) {
                            occupant += slot.ready ? " [Ready]" : " [Not ready]";
                        }

                        const fheroes2::Rect playerRect{ roi.x + 12, y - 3, 186, 18 };
                        fheroes2::DrawRect( display, playerRect, slot.human ? 214 : 120 );
                        fheroes2::Text line( Color::String( slot.color ) + " - " + occupant, fheroes2::FontType::smallWhite() );
                        line.fitToOneRow( 178 );
                        line.draw( roi.x + 16, y, 178, display );
                        playerRects.push_back( playerRect );

                        const fheroes2::Rect typeRect{ roi.x + 204, y - 3, 100, 18 };
                        fheroes2::DrawRect( display, typeRect, 214 );
                        const fheroes2::Text typeText( slot.human ? _( "Human" ) : _( "AI" ), fheroes2::FontType::smallWhite() );
                        typeText.draw( typeRect.x, typeRect.y + 2, typeRect.width, display );
                        typeRects.push_back( typeRect );

                        const fheroes2::Rect teamRect{ roi.x + 316, y - 3, 100, 18 };
                        fheroes2::DrawRect( display, teamRect, 214 );
                        const fheroes2::Text teamText( std::string( _( "Team " ) ) + std::to_string( slot.team ), fheroes2::FontType::smallWhite() );
                        teamText.draw( teamRect.x, teamRect.y + 2, teamRect.width, display );
                        teamRects.push_back( teamRect );

                        if ( slot.local || slot.occupied ) {
                            const fheroes2::Rect connectionRect{ roi.x + 422, y - 3, 122, 18 };
                            fheroes2::DrawRect( display, connectionRect, slot.local ? 120 : 214 );
                            const fheroes2::Text connectionText( slot.local ? _( "Local" ) : connectionPathLabel( slot.connectionPath ),
                                                                 fheroes2::FontType::smallWhite() );
                            connectionText.draw( connectionRect.x + 4, connectionRect.y + 2, connectionRect.width - 8, display );
                        }

                        y += 22;
                    }
                }

                fheroes2::Text hint( mapSelected ? _( "Click a slot's player to reassign it. Matching teams are allies." )
                                                 : _( "Players may join now. Select a map or load a saved game to begin." ),
                                   fheroes2::FontType::smallYellow() );
                hint.fitToOneRow( roi.width - 32 );
                hint.draw( roi.x + 16, roi.y + 236, roi.width - 32, display );

                std::string statusString;
                if ( !endpoint.room.empty() && serviceStatus.state == Network::TransportServiceState::Failed && !serviceStatus.message.empty() ) {
                    statusString = std::string( _( "Rendezvous server error: " ) ) + serviceStatus.message;
                }
                else if ( !endpoint.room.empty() && serviceStatus.state == Network::TransportServiceState::Connecting ) {
                    statusString = _( "Connecting to rendezvous server..." );
                }
                else if ( mapSelected ) {
                    if ( !lobby.allPlayersJoined() ) {
                        statusString = _( "Waiting for players to join..." );
                    }
                    else if ( ready ) {
                        statusString = _( "All players ready. Press OK to start the game." );
                    }
                    else {
                        statusString = _( "Waiting for players to be ready..." );
                    }
                }
                else {
                    statusString = _( "Select a map or load a saved game." );
                }
                fheroes2::Text status( statusString, fheroes2::FontType::normalWhite() );
                status.fitToOneRow( roi.width - 32 );
                status.draw( roi.x + 16, roi.y + 258, roi.width - 32, display );

                if ( !feedback.empty() ) {
                    fheroes2::Text feedbackText( feedback, fheroes2::FontType::smallYellow() );
                    feedbackText.fitToOneRow( roi.width - 32 );
                    feedbackText.draw( roi.x + 16, roi.y + 280, roi.width - 32, display );
                }
                else if ( endpoint.room.empty() && !portMapping.mapped && !portMapping.error.empty() ) {
                    fheroes2::Text mappingText( std::string( _( "Port mapping: " ) ) + portMapping.error, fheroes2::FontType::smallYellow() );
                    mappingText.fitToOneRow( roi.width - 32 );
                    mappingText.draw( roi.x + 16, roi.y + 280, roi.width - 32, display );
                }

                int spectatorCount = 0;
                for ( const Network::LobbyPlayer & player : players ) {
                    if ( player.spectator ) {
                        ++spectatorCount;
                    }
                }
                const fheroes2::Text spectators( std::string( _( "Spectators: " ) ) + std::to_string( spectatorCount ), fheroes2::FontType::smallWhite() );
                spectators.draw( roi.x + 16, roi.y + 302, roi.width - 32, display );

                buttonStart.draw();
                buttonCancel.draw();
                display.render();
                redraw = false;
            }

            bool handledClick = false;
            if ( le.MouseClickLeft( selectMapRect ) ) {
                handledClick = true;
                feedback.clear();

                const int requiredPlayers = std::clamp( lobby.requiredHumanSlots(), 2, maxNumOfPlayers );
                const std::vector<uint8_t> previousState = Game::SerializeWorldState();
                const fheroes2::GameMode mapResult = Game::SelectNetworkScenario( static_cast<uint8_t>( requiredPlayers ) );
                if ( mapResult == fheroes2::GameMode::QUIT_GAME ) {
                    lobby.shutdown();
                    return fheroes2::GameMode::QUIT_GAME;
                }

                if ( mapResult == fheroes2::GameMode::START_GAME ) {
                    const std::vector<PlayerColor> humanColors
                        = PlayerColorsVector( Settings::Get().GetPlayers().GetColors( CONTROL_HUMAN, true ) );
                    const std::string mapId = System::GetFileName( Settings::Get().getCurrentMapInfo().filename );
                    if ( humanColors.empty() || !lobby.applyMapConfiguration( mapId, humanColors, false ) ) {
                        if ( !previousState.empty() ) {
                            Game::DeserializeWorldState( previousState );
                        }
                        fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Unable to apply the selected map to the lobby." ), Dialog::OK );
                    }
                    else {
                        lastSignature.clear();
                        redraw = true;
                    }
                }
                else if ( !previousState.empty() ) {
                    Game::DeserializeWorldState( previousState );
                }
            }
            else if ( le.MouseClickLeft( loadGameRect ) ) {
                handledClick = true;
                feedback.clear();

                if ( ListFiles::IsEmpty( Game::GetSaveDir(), Game::GetSaveFileExtension( Game::TYPE_NETWORK ) ) ) {
                    fheroes2::showStandardTextMessage( _( "Load Game" ), _( "No save files to load." ), Dialog::OK );
                }
                else {
                    const std::string saveFile = Dialog::SelectFileLoad();
                    if ( !saveFile.empty() ) {
                        const int requiredPlayers = std::clamp( lobby.requiredHumanSlots(), 2, maxNumOfPlayers );
                        const std::vector<uint8_t> previousState = Game::SerializeWorldState();
                        const fheroes2::GameMode loadResult = Game::LoadNetworkSave( saveFile );
                        if ( loadResult != fheroes2::GameMode::START_GAME ) {
                            if ( !previousState.empty() ) {
                                Game::DeserializeWorldState( previousState );
                            }
                        }
                        else if ( !ensureNetworkHumanSlotCount( requiredPlayers ) ) {
                            if ( !previousState.empty() ) {
                                Game::DeserializeWorldState( previousState );
                            }
                            fheroes2::showStandardTextMessage( _( "Network Game" ), _( "The saved game does not support enough connected players." ),
                                                               Dialog::OK );
                        }
                        else {
                            const std::vector<PlayerColor> humanColors
                                = PlayerColorsVector( Settings::Get().GetPlayers().GetColors( CONTROL_HUMAN, true ) );
                            const std::string mapId = System::GetFileName( Settings::Get().getCurrentMapInfo().filename );
                            if ( humanColors.empty() || !lobby.applyMapConfiguration( mapId, humanColors, true ) ) {
                                if ( !previousState.empty() ) {
                                    Game::DeserializeWorldState( previousState );
                                }
                                fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Unable to load the saved game into the lobby." ),
                                                                   Dialog::OK );
                            }
                            else {
                                lastSignature.clear();
                                redraw = true;
                            }
                        }
                    }
                }
            }
            else {
                for ( size_t i = 0; i < drawnSlots.size() && i < typeRects.size() && i < teamRects.size(); ++i ) {
                    if ( i < playerRects.size() && le.MouseClickLeft( playerRects[i] ) ) {
                        const Network::LobbySlot & slot = drawnSlots[i];
                        if ( lobby.cycleSlotPlayer( slot.color ) ) {
                            feedback.clear();
                        }
                        else if ( !slot.human ) {
                            feedback = _( "Change this slot to Human before assigning a player." );
                        }
                        else {
                            feedback = _( "Only one connected player is available." );
                        }
                        handledClick = true;
                        redraw = true;
                        break;
                    }
                    if ( le.MouseClickLeft( typeRects[i] ) ) {
                        const Network::LobbySlot & slot = drawnSlots[i];
                        if ( lobby.setHumanSlot( slot.color, !slot.human ) ) {
                            feedback.clear();
                        }
                        else {
                            feedback = _( "This slot cannot be changed while occupied or constrained by the map." );
                        }
                        handledClick = true;
                        redraw = true;
                        break;
                    }
                    const bool teamLeftClick = le.MouseClickLeft( teamRects[i] );
                    const bool teamRightClick = le.MouseClickRight( teamRects[i] );
                    if ( teamLeftClick || teamRightClick ) {
                        const Network::LobbySlot & slot = drawnSlots[i];
                        const uint32_t maxTeam = static_cast<uint32_t>( std::max<size_t>( 1, drawnSlots.size() ) );
                        const uint32_t nextTeam = teamRightClick ? ( slot.team <= 1 ? maxTeam : slot.team - 1 ) : ( slot.team % maxTeam ) + 1;
                        if ( lobby.setTeam( slot.color, nextTeam ) ) {
                            feedback.clear();
                        }
                        else {
                            feedback = _( "At least two teams are required." );
                        }
                        handledClick = true;
                        redraw = true;
                        break;
                    }
                }
            }

            if ( handledClick ) {
                continue;
            }

            if ( buttonStart.isEnabled() && ( le.MouseClickLeft( buttonStart.area() ) || HotKeyPressEvent( Game::HotKeyEvent::DEFAULT_OKAY ) ) ) {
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

    fheroes2::GameMode runClientLobbyUi( Network::ClientLobby & lobby, const Network::Endpoint & endpoint, const bool autoStart )
    {
        fheroes2::Display & display = fheroes2::Display::instance();
        fheroes2::StandardWindow background( 560, 420, true, display );
        const fheroes2::Rect roi = background.activeArea();

        fheroes2::Button buttonOk;
        fheroes2::Button buttonCancel;
        background.renderOkayCancelButtons( buttonOk, buttonCancel );

        bool redraw = true;
        std::string lastSignature;
        LocalEvent & le = LocalEvent::Get();
        while ( le.HandleEvents() ) {
            lobby.process();

            if ( lobby.isHostShutdown() ) {
                lobby.shutdown();
                if ( !Game::isHeadlessMode() ) {
                    fheroes2::showStandardTextMessage( _( "Network Game" ), _( "The host has closed the game." ), Dialog::OK );
                }
                return fheroes2::GameMode::MAIN_MENU;
            }

            if ( lobby.isRejected() ) {
                const std::string reason = lobby.rejectionReason().empty() ? _( "The host rejected the connection." ) : lobby.rejectionReason();
                lobby.shutdown();
                if ( !Game::isHeadlessMode() ) {
                    fheroes2::showStandardTextMessage( _( "Connection Rejected" ), reason, Dialog::OK );
                }
                return fheroes2::GameMode::MAIN_MENU;
            }

            if ( lobby.isConnectionFailed() ) {
                const std::string reason = lobby.connectionFailureReason();
                lobby.shutdown();
                if ( !Game::isHeadlessMode() ) {
                    fheroes2::showStandardTextMessage( _( "Connection Failed" ), reason.empty() ? _( "Connection failed." ) : reason, Dialog::OK );
                }
                return fheroes2::GameMode::MAIN_MENU;
            }

            if ( autoStart && lobby.canSignalReady() && !lobby.isLocalReady() ) {
                if ( lobby.setLocalReady( true ) ) {
                    redraw = true;
                }
            }

            if ( lobby.isGameStarted() ) {
                return fheroes2::GameMode::START_GAME;
            }

            const Network::TransportServiceStatus serviceStatus = lobby.serviceStatus();
            const Network::ConnectionDiagnostics connectionDiagnostics = lobby.connectionDiagnostics();

            std::string signature;
            signature += lobby.isJoined() ? 'J' : 'N';
            signature += lobby.isWorldSynced() ? 'S' : 'W';
            signature += lobby.isSpectator() ? 'X' : 'P';
            signature += lobby.isLocalReady() ? 'R' : 'N';
            signature += lobby.isGameStarted() ? 'G' : 'W';
            signature += std::to_string( static_cast<int>( lobby.localColor() ) );
            signature += lobby.mapId();
            signature += std::to_string( static_cast<int>( serviceStatus.state ) );
            signature += serviceStatus.message;
            signature += std::to_string( static_cast<int>( connectionDiagnostics.path ) );
            signature += connectionDiagnostics.remoteAddress;
            if ( lobby.hasLobbyState() ) {
                signature += lobby.lobbyState().hostName;
                signature += lobby.lobbyState().mapId;
                for ( const Network::LobbySlotInfo & slot : lobby.lobbyState().slots ) {
                    signature += std::to_string( slot.color );
                    signature += slot.human ? 'H' : 'A';
                    signature += slot.occupied ? 'O' : 'F';
                    signature += slot.ready ? 'R' : 'N';
                    signature += std::to_string( slot.playerSlot );
                    signature += slot.playerName;
                    signature += std::to_string( slot.team );
                    signature += ';';
                }
            }
            if ( signature != lastSignature ) {
                lastSignature = signature;
                redraw = true;
            }

            if ( redraw ) {
                background.render();

                const fheroes2::Text title( lobby.isSpectator() ? _( "Joining as Spectator" ) : _( "Joining Network Game" ),
                                             fheroes2::FontType::normalYellow() );
                title.draw( roi.x + 16, roi.y + 10, roi.width - 32, display );

                const std::string mapId = lobby.mapId();
                const std::string mapLine = mapId.empty() ? _( "Map: waiting for host..." ) : std::string( _( "Map: " ) ) + mapId;
                const fheroes2::Text mapText( mapLine, fheroes2::FontType::normalWhite() );
                mapText.draw( roi.x + 16, roi.y + 28, roi.width - 32, display );

                const fheroes2::Text nameText( std::string( _( "Player: " ) ) + lobby.playerName(), fheroes2::FontType::normalWhite() );
                nameText.draw( roi.x + 16, roi.y + 46, roi.width - 32, display );

                const std::string connectionLine = endpoint.room.empty() ? std::string( _( "Host: " ) ) + formatNetworkAddress( endpoint.address, endpoint.port )
                                                                         : std::string( _( "Server: " ) ) + formatNetworkAddress( endpoint.address, endpoint.port ) + "  "
                                                                               + _( "Room: " ) + endpoint.room;
                fheroes2::Text connectionText( connectionLine, fheroes2::FontType::normalWhite() );
                connectionText.fitToOneRow( roi.width - 32 );
                connectionText.draw( roi.x + 16, roi.y + 64, roi.width - 32, display );

                const fheroes2::Text rosterTitle( _( "Players:" ), fheroes2::FontType::normalYellow() );
                rosterTitle.draw( roi.x + 16, roi.y + 84, roi.width - 32, display );

                int32_t y = roi.y + 104;
                if ( lobby.hasLobbyState() ) {
                    if ( lobby.lobbyState().slots.empty() ) {
                        const fheroes2::Text waiting( _( "Waiting for host to select a map..." ), fheroes2::FontType::smallWhite() );
                        waiting.draw( roi.x + 16, y, roi.width - 32, display );
                    }
                    else {
                        for ( const Network::LobbySlotInfo & slot : lobby.lobbyState().slots ) {
                            std::string occupant;
                            if ( slot.occupied ) {
                                occupant = slot.playerName;
                                if ( slot.playerSlot == 0 ) {
                                    occupant += " (" + std::string( _( "Host" ) ) + ")";
                                }
                                else if ( !lobby.isSpectator() && slot.playerSlot == static_cast<int32_t>( lobby.playerSlot() ) ) {
                                    occupant += " (" + std::string( _( "You" ) ) + ")";
                                }
                            }
                            else if ( slot.human ) {
                                occupant = _( "Open" );
                            }
                            else {
                                occupant = _( "Computer" );
                            }

                            if ( slot.occupied && slot.playerSlot != 0 ) {
                                occupant += slot.ready ? " [Ready]" : " [Not ready]";
                            }
                            fheroes2::Text line( Color::String( static_cast<PlayerColor>( slot.color ) ) + " - " + occupant, fheroes2::FontType::smallWhite() );
                            line.fitToOneRow( 240 );
                            line.draw( roi.x + 16, y, 240, display );

                            const fheroes2::Text typeText( slot.human ? _( "Human" ) : _( "AI" ), fheroes2::FontType::smallWhite() );
                            typeText.draw( roi.x + 280, y, 90, display );

                            const fheroes2::Text teamText( std::string( _( "Team " ) ) + std::to_string( slot.team ), fheroes2::FontType::smallWhite() );
                            teamText.draw( roi.x + 390, y, 100, display );

                            y += 22;
                        }
                    }
                }
                else {
                    const fheroes2::Text waiting( _( "Waiting for host lobby state..." ), fheroes2::FontType::smallWhite() );
                    waiting.draw( roi.x + 16, y, roi.width - 32, display );
                }

                const fheroes2::Text hint( _( "Press READY to signal that you are prepared." ), fheroes2::FontType::smallYellow() );
                hint.draw( roi.x + 16, roi.y + 258, roi.width - 32, display );

                std::string statusText;
                if ( !lobby.isJoined() ) {
                    if ( !endpoint.room.empty() && serviceStatus.state == Network::TransportServiceState::Failed && !serviceStatus.message.empty() ) {
                        statusText = std::string( _( "Rendezvous server error: " ) ) + serviceStatus.message;
                    }
                    else if ( !endpoint.room.empty() && serviceStatus.state == Network::TransportServiceState::Connecting ) {
                        statusText = _( "Connecting to rendezvous server..." );
                    }
                    else {
                        statusText = endpoint.room.empty() ? _( "Connecting to host..." ) : _( "Connecting through rendezvous server..." );
                    }
                }
                else {
                    if ( lobby.isSpectator() ) {
                        statusText = _( "Waiting for host to start..." );
                    }
                    else if ( lobby.mapId().empty() ) {
                        statusText = _( "Waiting for host to select a map..." );
                    }
                    else if ( lobby.localColor() != PlayerColor::NONE ) {
                        statusText
                            = std::string( _( "Assigned color: " ) ) + Color::String( lobby.localColor() ) + ". "
                              + ( lobby.isLocalReady() ? std::string( _( "Ready. Waiting for host to start..." ) ) : std::string( _( "Press READY when prepared." ) ) );
                    }
                    else {
                        statusText = _( "Waiting for host..." );
                    }
                    if ( connectionDiagnostics.path == Network::ConnectionPath::Relayed ) {
                        statusText = std::string( _( "Relayed connection. " ) ) + statusText;
                    }
                    else if ( connectionDiagnostics.path == Network::ConnectionPath::Direct ) {
                        std::string directPrefix = std::string( _( "Direct connection" ) );
                        if ( !connectionDiagnostics.remoteAddress.empty() ) {
                            directPrefix += " (" + connectionDiagnostics.remoteAddress + ")";
                        }
                        directPrefix += ". ";
                        statusText = directPrefix + statusText;
                    }
                }

                fheroes2::Text status( statusText, fheroes2::FontType::normalWhite() );
                status.fitToOneRow( roi.width - 32 );
                status.draw( roi.x + 16, roi.y + 286, roi.width - 32, display );

                if ( lobby.canSignalReady() ) {
                    const fheroes2::Rect readyRect = buttonOk.area();
                    fheroes2::DrawRect( display, readyRect, 214 );
                    const fheroes2::Text readyText( lobby.isLocalReady() ? _( "CANCEL READY" ) : _( "READY" ), fheroes2::FontType::smallWhite() );
                    readyText.draw( readyRect.x, readyRect.y + 2, readyRect.width, display );
                }
                buttonCancel.draw();
                display.render();
                redraw = false;
            }

            if ( lobby.canSignalReady() && ( le.MouseClickLeft( buttonOk.area() ) || HotKeyPressEvent( Game::HotKeyEvent::DEFAULT_OKAY ) ) ) {
                if ( lobby.setLocalReady( !lobby.isLocalReady() ) ) {
                    lastSignature.clear();
                    redraw = true;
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
}

bool Game::resolveNetworkMapForCli( const std::string & query, Maps::FileInfo & foundInfo )
{
    return findMapForCli( query, foundInfo );
}

fheroes2::GameMode Game::NetworkMenu()
{
    clearNetworkSession();

    const NetworkLaunchOptions launch = std::move( networkSessionHolder().launchOptions );
    networkSessionHolder().launchOptions = NetworkLaunchOptions{};
    const bool useCli = ( launch.mode != NetworkLaunchOptions::Mode::None );

    std::unique_ptr<Network::Transport> transport = Network::createGameNetworkingSocketsTransport();
    if ( !transport ) {
        fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Network support is not available in this build." ), Dialog::OK );
        return fheroes2::GameMode::MAIN_MENU;
    }

    int role = 2;
    if ( useCli ) {
        role = ( launch.mode == NetworkLaunchOptions::Mode::Host ) ? 0 : 1;
    }
    else {
        role = chooseNetworkRole();
    }
    if ( role == 2 ) {
        return fheroes2::GameMode::MAIN_MENU;
    }
    const bool isHost = ( role == 0 );

    Settings & conf = Settings::Get();
    conf.SetGameType( Game::TYPE_NETWORK );

    std::string mapId;
    std::vector<PlayerColor> humanColors;
    bool loadedFromSave = false;
    if ( isHost ) {
        if ( useCli ) {
            std::string savePath;
            Maps::FileInfo mapInfo;
            const bool foundMap = !launch.loadSaveRequested && findMapForCli( launch.mapQuery, mapInfo );
            const bool foundSave = !foundMap && findSaveForCli( launch.mapQuery, savePath );
            if ( foundMap ) {
                const int forcedHumans = Color::Count( mapInfo.HumanOnlyColors() & mapInfo.kingdomColors );
                const int availableHumans = Color::Count( mapInfo.colorsAvailableForHumans & mapInfo.kingdomColors );
                const int minHumans = std::max( 2, forcedHumans );
                if ( minHumans > availableHumans ) {
                    fheroes2::showStandardTextMessage( _( "Network Game" ), _( "This map does not support enough human players." ), Dialog::OK );
                    return fheroes2::GameMode::MAIN_MENU;
                }
                if ( launch.humanPlayerCount < minHumans || launch.humanPlayerCount > availableHumans ) {
                    fheroes2::showStandardTextMessage( _( "Network Game" ),
                                                       std::string( _( "This map supports between " ) ) + std::to_string( minHumans ) + " and "
                                                           + std::to_string( availableHumans ) + " human players.",
                                                       Dialog::OK );
                    return fheroes2::GameMode::MAIN_MENU;
                }

                const fheroes2::GameMode loadResult = Game::LoadNetworkScenario( mapInfo, launch.humanPlayerCount );
                if ( loadResult != fheroes2::GameMode::START_GAME ) {
                    return loadResult;
                }
            }
            else if ( foundSave ) {
                const fheroes2::GameMode loadResult = Game::LoadNetworkSave( savePath );
                if ( loadResult != fheroes2::GameMode::START_GAME ) {
                    return loadResult;
                }
                loadedFromSave = true;
            }
            else {
                fheroes2::showStandardTextMessage( _( "Network Game" ), std::string( _( "Map or save file not found: " ) ) + launch.mapQuery, Dialog::OK );
                return fheroes2::GameMode::MAIN_MENU;
            }

            humanColors = PlayerColorsVector( conf.GetPlayers().GetColors( CONTROL_HUMAN, true ) );
            if ( humanColors.empty() ) {
                fheroes2::showStandardTextMessage( _( "Network Game" ), _( "The save file does not contain any human players." ), Dialog::OK );
                return fheroes2::GameMode::MAIN_MENU;
            }
        }
        // In interactive host mode the lobby opens before map selection so
        // clients can connect first; the host chooses a map or save from the
        // lobby UI.

        if ( useCli ) {
            for ( const NetworkCheat cheat : launch.cheats ) {
                if ( !Game::applyNetworkCheat( cheat, humanColors ) ) {
                    fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Unable to apply the requested cheat." ), Dialog::OK );
                    return fheroes2::GameMode::MAIN_MENU;
                }
            }

            mapId = System::GetFileName( conf.getCurrentMapInfo().filename );
        }
    }

    std::string playerName;
    if ( useCli ) {
        playerName = launch.playerName;
    }
    else {
        playerName = conf.getNetworkPlayerName();
        if ( playerName.empty() ) {
            playerName = isHost ? "Host" : "Player";
        }
        if ( !askText( _( "Enter your name:" ), playerName, 16 ) || playerName.empty() ) {
            return fheroes2::GameMode::MAIN_MENU;
        }
        conf.setNetworkPlayerName( playerName );
    }

    uint16_t port = useCli ? launch.port : conf.getNetworkPort();
    std::string relayServer = useCli ? launch.relayServer : conf.getNetworkRelayServer();
    std::string room = useCli ? launch.room : conf.getNetworkRoom();
    std::string stunServers = useCli ? launch.stunServers : conf.getNetworkStunServers();
    std::string turnServer = useCli ? launch.turnServer : conf.getNetworkTurnServer();
    std::string turnUser = useCli ? launch.turnUser : conf.getNetworkTurnUser();
    std::string turnPassword = useCli ? launch.turnPassword : conf.getNetworkTurnPassword();

    bool useRelay = !relayServer.empty();
    if ( !useCli ) {
        const int relayAnswer = fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Use a rendezvous server for NAT traversal?" ), Dialog::YES | Dialog::NO );
        useRelay = ( relayAnswer == Dialog::YES );
        if ( useRelay ) {
            if ( !askText( _( "Enter rendezvous server:" ), relayServer, 128 ) || relayServer.empty() ) {
                return fheroes2::GameMode::MAIN_MENU;
            }
            if ( room.empty() || !isValidNetworkRoom( room ) ) {
                room = defaultRendezvousRoom;
            }
            if ( !askText( _( "Enter room code:" ), room, 64 ) || !isValidNetworkRoom( room ) ) {
                fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Invalid room code." ), Dialog::OK );
                return fheroes2::GameMode::MAIN_MENU;
            }
            conf.setNetworkRelayServer( relayServer );
            conf.setNetworkRoom( room );
            conf.Save( Settings::configFileName );
        }
        else {
            // Keep the saved rendezvous server so switching to a direct
            // connection does not discard the previously entered address.
            relayServer.clear();
            std::string portText = std::to_string( port );
            if ( !askText( isHost ? _( "Enter listen port:" ) : _( "Enter host port:" ), portText, 5 ) ) {
                return fheroes2::GameMode::MAIN_MENU;
            }
            const int portValue = std::atoi( portText.c_str() );
            if ( portValue <= 0 || portValue > 65535 ) {
                fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Invalid port number." ), Dialog::OK );
                return fheroes2::GameMode::MAIN_MENU;
            }
            port = static_cast<uint16_t>( portValue );
            conf.setNetworkPort( port );
            conf.Save( Settings::configFileName );
        }
    }

    const auto makeEndpoint = [&]( const std::string & directAddress, const bool hostRole ) -> Network::Endpoint {
        Network::Endpoint endpoint;
        if ( useRelay ) {
            std::string relayHost;
            uint16_t relayPort = 0;
            if ( !parseRendezvousServer( relayServer, relayHost, relayPort ) ) {
                return endpoint;
            }
            endpoint.address = std::move( relayHost );
            endpoint.port = relayPort;
            endpoint.room = room;
            endpoint.stunServers = stunServers;
            endpoint.turnServers = turnServer;
            endpoint.turnUser = turnUser;
            endpoint.turnPassword = turnPassword;
        }
        else if ( hostRole ) {
            endpoint = Network::Endpoint( std::string(), port );
            endpoint.enablePortMapping = true;
        }
        else {
            endpoint = Network::Endpoint( directAddress, port );
        }
        return endpoint;
    };

    if ( isHost ) {
        const Network::Endpoint endpoint = makeEndpoint( std::string(), true );
        if ( endpoint.port == 0 || ( useRelay && ( endpoint.address.empty() || endpoint.room.empty() ) ) ) {
            fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Invalid rendezvous server address." ), Dialog::OK );
            return fheroes2::GameMode::MAIN_MENU;
        }

        if ( !useCli ) {
            conf.Save( Settings::configFileName );
        }

        auto lobby = std::make_unique<Network::HostLobby>( std::move( transport ), mapId, playerName, humanColors, loadedFromSave );
        if ( !lobby->start( endpoint ) ) {
            fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Unable to listen for connections." ), Dialog::OK );
            return fheroes2::GameMode::MAIN_MENU;
        }

        const fheroes2::GameMode result = runHostLobbyUi( *lobby, endpoint, useCli && launch.autoStart );
        if ( result == fheroes2::GameMode::START_GAME ) {
            networkSessionHolder().hostLobby = std::move( lobby );
        }
        return result;
    }

    std::string address;
    if ( useCli ) {
        address = launch.address;
    }
    else if ( !useRelay ) {
        address = conf.getNetworkHostAddress();
        if ( address.empty() ) {
            address = "127.0.0.1";
        }
        if ( !askText( _( "Enter host address:" ), address, 64 ) || address.empty() ) {
            return fheroes2::GameMode::MAIN_MENU;
        }
        conf.setNetworkHostAddress( address );
    }
    bool isSpectator = useCli && launch.spectator;
    if ( !useCli ) {
        const int spectatorAnswer
            = fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Join as a spectator (watch without playing)?" ), Dialog::YES | Dialog::NO );
        isSpectator = ( spectatorAnswer == Dialog::YES );
        conf.Save( Settings::configFileName );
    }

    const Network::Endpoint endpoint = makeEndpoint( address, false );
    if ( endpoint.port == 0 || ( useRelay && ( endpoint.address.empty() || endpoint.room.empty() ) ) ) {
        fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Invalid rendezvous server address." ), Dialog::OK );
        return fheroes2::GameMode::MAIN_MENU;
    }

    // Joining clients do not choose a map locally: the host's map ID and the
    // authoritative human-color assignment arrive during handshake and world
    // synchronization.
    auto lobby = std::make_unique<Network::ClientLobby>( std::move( transport ), std::string(), playerName, std::vector<PlayerColor>(), isSpectator, isSpectator,
                                                         false );
    if ( !lobby->connect( endpoint ) ) {
        fheroes2::showStandardTextMessage( _( "Network Game" ), _( "Unable to connect to host." ), Dialog::OK );
        return fheroes2::GameMode::MAIN_MENU;
    }

    const fheroes2::GameMode result = runClientLobbyUi( *lobby, endpoint, useCli && launch.autoStart );
    if ( result == fheroes2::GameMode::START_GAME ) {
        networkSessionHolder().clientLobby = std::move( lobby );
    }
    return result;
}

bool Game::hasStoredNetworkReconnectSession()
{
    const Settings & conf = Settings::Get();
    return conf.getNetworkReconnectToken() != 0 && !conf.getNetworkReconnectAddress().empty() && conf.getNetworkReconnectPort() != 0;
}

bool Game::configureNetworkRejoinFromSession()
{
    const Settings & conf = Settings::Get();
    if ( !hasStoredNetworkReconnectSession() ) {
        return false;
    }

    NetworkLaunchOptions options;
    options.mode = NetworkLaunchOptions::Mode::Join;
    options.address = conf.getNetworkReconnectAddress();
    options.port = conf.getNetworkReconnectPort();
    options.playerName = conf.getNetworkReconnectPlayerName().empty() ? std::string( "Player" ) : conf.getNetworkReconnectPlayerName();
    options.spectator = conf.isNetworkReconnectSpectator();
    if ( !conf.getNetworkReconnectRoom().empty() ) {
        options.relayServer = formatNetworkAddress( options.address, options.port );
        options.room = conf.getNetworkReconnectRoom();
        options.stunServers = conf.getNetworkReconnectStunServers();
        options.turnServer = conf.getNetworkReconnectTurnServer();
        options.turnUser = conf.getNetworkReconnectTurnUser();
        options.turnPassword = conf.getNetworkReconnectTurnPassword();
    }
    options.autoStart = false;

    setNetworkLaunchOptions( std::move( options ) );
    return true;
}

void Game::clearStoredNetworkReconnectSession()
{
    Settings & conf = Settings::Get();
    conf.clearNetworkReconnectSession();
    if ( !Game::isHeadlessMode() ) {
        conf.Save( Settings::configFileName );
    }
}

bool Game::configureNetworkRecoveryHost( const std::string & savePath )
{
    if ( savePath.empty() ) {
        return false;
    }

    Network::ClientGameSession * clientSession = activeNetworkClientSession();
    if ( clientSession == nullptr || !clientSession->hasRecoverableWorldState() ) {
        return false;
    }

    Settings & conf = Settings::Get();
    NetworkLaunchOptions options;
    options.mode = NetworkLaunchOptions::Mode::Host;
    options.mapQuery = savePath;
    options.loadSaveRequested = true;
    options.playerName = clientSession->playerName();
    if ( options.playerName.empty() ) {
        options.playerName = conf.getNetworkPlayerName().empty() ? std::string( "Host" ) : conf.getNetworkPlayerName();
    }

    const Network::Endpoint & endpoint = clientSession->lastEndpoint();
    if ( !endpoint.room.empty() ) {
        options.relayServer = formatNetworkAddress( endpoint.address, endpoint.port );
        options.room = endpoint.room;
        options.stunServers = endpoint.stunServers;
        options.turnServer = endpoint.turnServers;
        options.turnUser = endpoint.turnUser;
        options.turnPassword = endpoint.turnPassword;
        options.port = conf.getNetworkPort();
    }
    else {
        options.port = endpoint.port != 0 ? endpoint.port : conf.getNetworkPort();
        if ( options.port == 0 ) {
            options.port = 24567;
        }
    }
    options.autoStart = false;

    setNetworkLaunchOptions( std::move( options ) );
    return true;
}

bool Game::requestNetworkLiveMove( const TurnOrders & orders )
{
    if ( !Settings::Get().IsGameType( Game::TYPE_NETWORK ) ) {
        return false;
    }
    if ( Game::isNetworkHost() ) {
        Network::HostGameSession * session = Game::activeNetworkHostSession();
        return session != nullptr && session->submitLocalLiveMove( orders );
    }
    if ( Game::isNetworkClient() ) {
        Network::ClientGameSession * session = Game::activeNetworkClientSession();
        return session != nullptr && session->turnStatus().state != Network::TurnStatusState::Battle && session->submitLiveMove( orders );
    }
    return false;
}

bool Game::requestNetworkLiveMove( const PlayerOrder & order )
{
    if ( !Settings::Get().IsGameType( Game::TYPE_NETWORK ) || order.type != OrderType::MoveHero ) {
        return false;
    }

    TurnOrders orders;
    orders.color = Settings::Get().CurrentColor();
    orders.orders.push_back( order );
    return requestNetworkLiveMove( orders );
}

bool Game::requestNetworkLiveOrder( const PlayerColor color, const PlayerOrder & order )
{
    if ( !Settings::Get().IsGameType( Game::TYPE_NETWORK ) || color == PlayerColor::NONE || order.type == OrderType::MoveHero ) {
        return false;
    }

    TurnOrders orders;
    orders.color = color;
    orders.orders.push_back( order );
    if ( Game::isNetworkHost() ) {
        Network::HostGameSession * session = Game::activeNetworkHostSession();
        return session != nullptr && session->submitLocalLiveOrders( orders );
    }
    if ( Game::isNetworkClient() ) {
        Network::ClientGameSession * session = Game::activeNetworkClientSession();
        return session != nullptr && session->turnStatus().state != Network::TurnStatusState::Battle && session->submitLiveOrders( orders );
    }
    return false;
}

void Game::setNetworkUiEventPumpingPaused( const bool paused )
{
    networkUiEventPumpingPaused = paused;
}

void Game::setNetworkDecisionProvider( NetworkDecisionProvider provider )
{
    networkDecisionProvider = std::move( provider );
}

bool Game::tryResolveNetworkDecisionPrompt( const ResolutionPrompt & prompt, std::vector<DecisionOrder> & decisions )
{
    if ( !networkDecisionProvider ) {
        return false;
    }
    decisions = networkDecisionProvider( prompt );
    return true;
}

void Game::processNetworkEventsDuringModalUi( const bool allowHeadless )
{
    if ( inNetworkUiEventPump || networkUiEventPumpingPaused || ( Game::isHeadlessMode() && !allowHeadless )
         || !Settings::Get().IsGameType( Game::TYPE_NETWORK ) ) {
        return;
    }
    const TurnOrders * const activeOrders = activeOrderCollection();
    if ( activeOrders == nullptr || activeOrders->color == PlayerColor::NONE ) {
        return;
    }

    inNetworkUiEventPump = true;
    struct PumpGuard
    {
        ~PumpGuard()
        {
            inNetworkUiEventPump = false;
        }
    };
    const PumpGuard pumpGuard;

    if ( Game::isNetworkHost() ) {
        if ( isResolutionDecisionRecordingActive() ) {
            return;
        }
        Network::HostGameSession * session = Game::activeNetworkHostSession();
        if ( session == nullptr || !session->isOrderingPhase() || session->isHostWatchingBattle() || session->isHostWaitingForDecision()
             || session->isHostWaitingForBattleTurn() ) {
            return;
        }

        session->process();
        const Network::HostGameSession::LiveMoveAnimator silentAnimator = []( const PlayerColor color, const PlayerOrder & order ) {
            TurnOrders orders;
            orders.color = color;
            orders.orders.push_back( order );
            TurnResolutionResult result;
            Game::ResolveTurnOrders( orders, result, false );
        };
        session->processPendingLiveMove( silentAnimator, true );
    }
    else if ( Game::isNetworkClient() ) {
        Network::ClientGameSession * session = Game::activeNetworkClientSession();
        if ( session == nullptr || !session->isJoined() ) {
            return;
        }

        // Keep receiving network events while a modal dialog is open even if
        // the host has started a battle; the battle itself remains deferred
        // until the modal closes.
        session->process();
        if ( session->turnStatus().state == Network::TurnStatusState::Battle || session->isInteractiveBattleActive() || session->isWatchingAllyBattle() ) {
            return;
        }
        TurnOrders liveMove;
        while ( session->takePendingLiveMove( liveMove ) ) {
            session->applyNextDeferredWorldState();
        }
        session->applyDeferredWorldStates();
        Game::processClientNetworkModalUiActions();
    }
}

void Game::notifyNetworkHostAIUpdate()
{
    if ( !Game::isNetworkHost() ) {
        return;
    }

    // Throttle intermediate AI updates so streaming does not flood slower
    // remote machines with full world snapshots faster than they can consume
    // them. The host explicitly syncs the final state after each AI turn.
    const auto now = std::chrono::steady_clock::now();
    if ( lastNetworkHostAIUpdate.time_since_epoch().count() != 0 && now - lastNetworkHostAIUpdate < std::chrono::milliseconds( 120 ) ) {
        return;
    }
    lastNetworkHostAIUpdate = now;

    if ( Network::HostGameSession * session = Game::activeNetworkHostSession() ) {
        session->syncWorldStateIfChanged();
    }
}

void Game::notifyNetworkHostAIMovement( const Heroes & hero, const PlayerOrder & order )
{
    if ( !Game::isNetworkHost() ) {
        return;
    }

    Network::HostGameSession * session = Game::activeNetworkHostSession();
    if ( session == nullptr ) {
        return;
    }

    if ( Settings::Get().AIMoveSpeed() == 0 || !session->broadcastHeroMoveStart( hero.GetColor(), order ) ) {
        Game::notifyNetworkHostAIUpdate();
        return;
    }

    // Send the matching authoritative snapshot right after the animation
    // event and reset the AI update throttle so the next step is also streamed.
    lastNetworkHostAIUpdate = std::chrono::steady_clock::now();
    session->syncWorldStateIfChanged();
}

bool Game::parseNetworkCheat( const std::string & name, NetworkCheat & cheat )
{
    const std::string normalized = StringLower( name );
    if ( normalized == "explore-fog" || normalized == "explore-all-fog" || normalized == "explore_fog" || normalized == "explore_all_fog" ) {
        cheat = NetworkCheat::ExploreAllFog;
        return true;
    }
    return false;
}

bool Game::applyNetworkCheat( const NetworkCheat cheat, const std::vector<PlayerColor> & humanColors )
{
    switch ( cheat ) {
    case NetworkCheat::ExploreAllFog: {
        PlayerColorsSet humanColorMask = 0;
        for ( const PlayerColor color : humanColors ) {
            if ( color != PlayerColor::NONE ) {
                humanColorMask |= color;
            }
        }
        if ( humanColorMask == 0 ) {
            return false;
        }

        World & currentWorld = World::Get();
        const int32_t tilesCount = currentWorld.getSize();
        for ( int32_t index = 0; index < tilesCount; ++index ) {
            currentWorld.getTile( index ).ClearFog( humanColorMask );
        }

        Maps::updateFogDirectionsInArea( { 0, 0 }, { currentWorld.w() - 1, currentWorld.h() - 1 }, humanColorMask );
        return true;
    }
    default:
        return false;
    }
}

bool Game::showNetworkCheatMenu()
{
    if ( !Settings::Get().IsGameType( Game::TYPE_NETWORK ) ) {
        fheroes2::showStandardTextMessage( _( "Multiplayer Cheats" ), _( "Multiplayer cheats are only available in network games." ), Dialog::OK );
        return false;
    }
    if ( !Game::isNetworkHost() ) {
        fheroes2::showStandardTextMessage( _( "Multiplayer Cheats" ), _( "Only the host can use multiplayer cheats." ), Dialog::OK );
        return false;
    }

    Network::HostGameSession * session = Game::activeNetworkHostSession();
    if ( session == nullptr ) {
        return false;
    }

    std::vector<const char *> texts{ fheroes2::getSupportedText( gettext_noop( "EXPLORE ALL FOG" ), fheroes2::FontType::buttonReleasedWhite() ),
                                     fheroes2::getSupportedText( gettext_noop( "CANCEL" ), fheroes2::FontType::buttonReleasedWhite() ) };
    fheroes2::ButtonGroup buttons( texts );

    const int32_t titleHeight = 44;
    fheroes2::StandardWindow background( buttons, false, titleHeight );

    const fheroes2::Rect roi = background.activeArea();
    const fheroes2::Text title( _( "Multiplayer Cheats" ), fheroes2::FontType::normalYellow() );
    title.draw( roi.x, roi.y + 10, roi.width, fheroes2::Display::instance() );

    background.renderSymmetricButtons( buttons, titleHeight, false );
    fheroes2::validateFadeInAndRender();

    LocalEvent & le = LocalEvent::Get();
    while ( le.HandleEvents() ) {
        buttons.drawOnState( le );

        if ( le.MouseClickLeft( buttons.button( 0 ).area() ) ) {
            if ( !session->applyCheat( NetworkCheat::ExploreAllFog ) || !session->syncWorldState() ) {
                fheroes2::showStandardTextMessage( _( "Multiplayer Cheats" ), _( "Unable to apply or synchronize the cheat." ), Dialog::OK );
                return false;
            }
            return true;
        }

        if ( le.MouseClickLeft( buttons.button( 1 ).area() ) || HotKeyPressEvent( Game::HotKeyEvent::DEFAULT_CANCEL )
             || HotKeyPressEvent( Game::HotKeyEvent::WORLD_NETWORK_CHEATS ) ) {
            return false;
        }
    }

    return false;
}

bool Game::parseNetworkCommandLineOptions( int argc, char ** argv, NetworkLaunchOptions & options )
{
    NetworkLaunchOptions parsed;
    bool portSpecified = false;
    bool embeddedPortSpecified = false;
    bool relaySpecified = false;
    bool joinAddressSpecified = false;
    uint16_t embeddedPort = 0;

    const auto extractValue = [&]( const int index, const std::string & arg, const char * flag, std::string & value ) -> int {
        const std::string name( flag );
        if ( arg == name ) {
            if ( index + 1 >= argc ) {
                return -1;
            }
            value = argv[index + 1];
            return 1;
        }
        const std::string prefix = name + "=";
        if ( arg.rfind( prefix, 0 ) == 0 ) {
            value = arg.substr( prefix.size() );
            return 1;
        }
        return 0;
    };

    for ( int i = 1; i < argc; ++i ) {
        const std::string arg = argv[i];
        std::string value;

        int result = extractValue( i, arg, "--network-host", value );
        if ( result != 0 ) {
            if ( parsed.mode != NetworkLaunchOptions::Mode::None || result < 0 || value.empty() ) {
                std::cerr << "Invalid or duplicate --network-host value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.mode = NetworkLaunchOptions::Mode::Host;
            parsed.mapQuery = std::move( value );
            if ( arg == "--network-host" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-load", value );
        if ( result != 0 ) {
            if ( parsed.mode != NetworkLaunchOptions::Mode::None || result < 0 || value.empty() ) {
                std::cerr << "Invalid or duplicate --network-load value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.mode = NetworkLaunchOptions::Mode::Host;
            parsed.mapQuery = std::move( value );
            parsed.loadSaveRequested = true;
            if ( arg == "--network-load" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-join", value );
        if ( result != 0 ) {
            if ( parsed.mode != NetworkLaunchOptions::Mode::None || result < 0 || value.empty() ) {
                std::cerr << "Invalid or duplicate --network-join value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.mode = NetworkLaunchOptions::Mode::Join;
            parsed.address = std::move( value );
            joinAddressSpecified = true;
            if ( arg == "--network-join" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-relay", value );
        if ( result != 0 ) {
            if ( relaySpecified || result < 0 || value.empty() ) {
                std::cerr << "Invalid or duplicate --network-relay value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.relayServer = std::move( value );
            relaySpecified = true;
            if ( arg == "--network-relay" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-room", value );
        if ( result != 0 ) {
            if ( result < 0 || value.empty() || !isValidNetworkRoom( value ) ) {
                std::cerr << "Invalid --network-room value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.room = std::move( value );
            if ( arg == "--network-room" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-stun", value );
        if ( result != 0 ) {
            if ( result < 0 || value.empty() ) {
                std::cerr << "Invalid --network-stun value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.stunServers = std::move( value );
            if ( arg == "--network-stun" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-turn", value );
        if ( result != 0 ) {
            if ( result < 0 || value.empty() ) {
                std::cerr << "Invalid --network-turn value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.turnServer = std::move( value );
            if ( arg == "--network-turn" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-turn-user", value );
        if ( result != 0 ) {
            if ( result < 0 || value.empty() ) {
                std::cerr << "Invalid --network-turn-user value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.turnUser = std::move( value );
            if ( arg == "--network-turn-user" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-turn-password", value );
        if ( result != 0 ) {
            if ( result < 0 || value.empty() ) {
                std::cerr << "Invalid --network-turn-password value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.turnPassword = std::move( value );
            if ( arg == "--network-turn-password" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-port", value );
        if ( result != 0 ) {
            if ( result < 0 || !parsePort( value, parsed.port ) ) {
                std::cerr << "Invalid --network-port value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            portSpecified = true;
            if ( arg == "--network-port" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-name", value );
        if ( result != 0 ) {
            if ( result < 0 || value.empty() ) {
                std::cerr << "Invalid --network-name value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.playerName = std::move( value );
            if ( arg == "--network-name" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-players", value );
        if ( result != 0 ) {
            char * end = nullptr;
            const long count = value.empty() ? 0 : std::strtol( value.c_str(), &end, 10 );
            if ( result < 0 || value.empty() || end == value.c_str() || *end != '\0' || count < 2 || count > maxNumOfPlayers ) {
                std::cerr << "Invalid --network-players value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.humanPlayerCount = static_cast<uint8_t>( count );
            if ( arg == "--network-players" ) {
                ++i;
            }
            continue;
        }

        result = extractValue( i, arg, "--network-cheat", value );
        if ( result != 0 ) {
            NetworkCheat cheat = NetworkCheat::ExploreAllFog;
            if ( result < 0 || !parseNetworkCheat( value, cheat ) ) {
                std::cerr << "Invalid --network-cheat value." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.cheats.push_back( cheat );
            if ( arg == "--network-cheat" ) {
                ++i;
            }
            continue;
        }

        if ( arg == "--network-spectator" ) {
            parsed.spectator = true;
            continue;
        }
        if ( arg == "--network-auto-start" ) {
            parsed.autoStart = true;
            continue;
        }
    }

    if ( parsed.mode == NetworkLaunchOptions::Mode::None && relaySpecified ) {
        parsed.mode = NetworkLaunchOptions::Mode::Join;
        parsed.address = parsed.relayServer;
    }

    if ( parsed.mode == NetworkLaunchOptions::Mode::None ) {
        options = std::move( parsed );
        return true;
    }

    if ( parsed.mode == NetworkLaunchOptions::Mode::Host && parsed.spectator ) {
        std::cerr << "--network-spectator is only valid with --network-join." << std::endl;
        printNetworkCommandLineUsage();
        return false;
    }

    if ( !parsed.cheats.empty() && parsed.mode != NetworkLaunchOptions::Mode::Host ) {
        std::cerr << "--network-cheat is only valid with --network-host." << std::endl;
        printNetworkCommandLineUsage();
        return false;
    }

    if ( parsed.humanPlayerCount != 2 && parsed.mode != NetworkLaunchOptions::Mode::Host ) {
        std::cerr << "--network-players is only valid with --network-host." << std::endl;
        printNetworkCommandLineUsage();
        return false;
    }

    const bool customTraversalConfigured = !parsed.stunServers.empty() || !parsed.turnServer.empty() || !parsed.turnUser.empty() || !parsed.turnPassword.empty();

    if ( parsed.mode == NetworkLaunchOptions::Mode::Host ) {
        if ( !relaySpecified ) {
            if ( !parsed.room.empty() || customTraversalConfigured ) {
                std::cerr << "Rendezvous options require --network-relay." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
        }
        else if ( parsed.room.empty() ) {
            parsed.room = defaultRendezvousRoom;
        }
    }
    else if ( parsed.mode == NetworkLaunchOptions::Mode::Join ) {
        if ( relaySpecified ) {
            if ( joinAddressSpecified ) {
                std::cerr << "Use either --network-join or --network-relay for the rendezvous server." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            parsed.address = parsed.relayServer;
            if ( parsed.room.empty() ) {
                parsed.room = defaultRendezvousRoom;
            }
        }
        else if ( !parsed.room.empty() ) {
            parsed.relayServer = parsed.address;
            parsed.address = parsed.relayServer;
        }
        else {
            if ( customTraversalConfigured ) {
                std::cerr << "Rendezvous options require --network-room or --network-relay." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            // Accept address:port shorthand while keeping --network-port authoritative.
            const size_t colonPos = parsed.address.rfind( ':' );
            if ( colonPos != std::string::npos && parsed.address.find( ':' ) == colonPos ) {
                const std::string portPart = parsed.address.substr( colonPos + 1 );
                uint16_t parsedEmbeddedPort = 0;
                if ( parsePort( portPart, parsedEmbeddedPort ) ) {
                    parsed.address.resize( colonPos );
                    embeddedPort = parsedEmbeddedPort;
                    embeddedPortSpecified = true;
                }
            }
            if ( parsed.address.empty() ) {
                std::cerr << "Invalid --network-join address." << std::endl;
                printNetworkCommandLineUsage();
                return false;
            }
            if ( !portSpecified && embeddedPortSpecified ) {
                parsed.port = embeddedPort;
            }
        }
    }

    if ( !parsed.relayServer.empty() ) {
        std::string relayHost;
        uint16_t relayPort = 0;
        if ( !parseRendezvousServer( parsed.relayServer, relayHost, relayPort ) ) {
            std::cerr << "Invalid rendezvous server address." << std::endl;
            printNetworkCommandLineUsage();
            return false;
        }
        if ( parsed.room.empty() ) {
            parsed.room = defaultRendezvousRoom;
        }
        if ( !isValidNetworkRoom( parsed.room ) ) {
            std::cerr << "Invalid rendezvous room code." << std::endl;
            printNetworkCommandLineUsage();
            return false;
        }
    }

    if ( parsed.playerName.empty() ) {
        parsed.playerName = ( parsed.mode == NetworkLaunchOptions::Mode::Host ) ? "Host" : "Player";
    }

    options = std::move( parsed );
    return true;
}

void Game::setNetworkLaunchOptions( NetworkLaunchOptions options )
{
    networkSessionHolder().launchOptions = std::move( options );
}

bool Game::hasNetworkLaunchOptions()
{
    return networkSessionHolder().launchOptions.mode != NetworkLaunchOptions::Mode::None;
}

bool Game::isNetworkHost()
{
    return hostSessionTestOverride != nullptr || networkSessionHolder().hostLobby != nullptr;
}

bool Game::isNetworkClient()
{
    return clientSessionTestOverride != nullptr || networkSessionHolder().clientLobby != nullptr;
}

bool Game::canSaveNetworkGame()
{
    return !( Settings::Get().IsGameType( Game::TYPE_NETWORK ) && Game::isNetworkClient() );
}

Network::HostGameSession * Game::activeNetworkHostSession()
{
    if ( hostSessionTestOverride != nullptr ) {
        return hostSessionTestOverride;
    }
    return networkSessionHolder().hostLobby ? &networkSessionHolder().hostLobby->gameSession() : nullptr;
}

Network::ClientGameSession * Game::activeNetworkClientSession()
{
    if ( clientSessionTestOverride != nullptr ) {
        return clientSessionTestOverride;
    }
    return networkSessionHolder().clientLobby ? &networkSessionHolder().clientLobby->gameSession() : nullptr;
}

void Game::setActiveNetworkSessionsForTests( Network::HostGameSession * host, Network::ClientGameSession * client )
{
    hostSessionTestOverride = host;
    clientSessionTestOverride = client;
}

void Game::clearNetworkSession()
{
    networkSessionHolder().hostLobby.reset();
    networkSessionHolder().clientLobby.reset();
    hostSessionTestOverride = nullptr;
    clientSessionTestOverride = nullptr;
}
