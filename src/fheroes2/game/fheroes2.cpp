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

#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

// Managing compiler warnings for SDL headers
#if defined( __GNUC__ )
#pragma GCC diagnostic push

#pragma GCC diagnostic ignored "-Wdouble-promotion"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wswitch-default"
#endif

#include <SDL_main.h> // IWYU pragma: keep

// Managing compiler warnings for SDL headers
#if defined( __GNUC__ )
#pragma GCC diagnostic pop
#endif

#if defined( _WIN32 )
#include <cassert>
#endif

#include "component_base.h"
#include "exception.h"
#include "game.h"
#include "game_bot_network.h"
#include "game_bot_playtest.h"
#include "game_init.h"
#include "game_invalid_assets.h"
#include "game_io.h"
#include "game_network.h"
#include "logging.h"

int main( int argc, char ** argv )
{
// SDL2main.lib converts argv to UTF-8, but this application expects ANSI, use the original argv
#if defined( _WIN32 )
    assert( argc == __argc );

    argv = __argv;
#else
    (void)argc;
#endif

    try {
        Game::initLogging();
        Game::initDataDir();
        Game::initConfigDir( argv[0] );

        const std::string firstArg = ( argc > 1 ? argv[1] : std::string() );
        if ( firstArg == "--state-hash-selftest" || firstArg == "--simultaneous-turns-selftest" || firstArg == "--order-tests" ) {
            std::string mapPath = "maps/7_deserts.fh2m";
            std::string filter = ( firstArg == "--state-hash-selftest" ? "state." : ( firstArg == "--simultaneous-turns-selftest" ? "simultaneous." : "" ) );

            for ( int i = 2; i < argc; ++i ) {
                const std::string arg = argv[i];
                if ( arg == "--test-filter" ) {
                    if ( i + 1 >= argc ) {
                        std::cerr << "Missing value for --test-filter" << std::endl;
                        return EXIT_FAILURE;
                    }
                    filter = argv[++i];
                }
                else if ( arg.rfind( "--test-filter=", 0 ) == 0 ) {
                    filter = arg.substr( 14 );
                }
                else if ( !arg.empty() && arg[0] != '-' ) {
                    mapPath = arg;
                }
                else {
                    std::cerr << "Unknown option: " << arg << std::endl;
                    return EXIT_FAILURE;
                }
            }

            Game::setHeadlessMode( true );
            return Game::RunOrderTests( mapPath, filter ) ? EXIT_SUCCESS : EXIT_FAILURE;
        }

        if ( firstArg == "--bot-play" ) {
            Game::BotPlayOptions botOptions;
            botOptions.mapPath = "maps/7_deserts.fh2m";

            for ( int i = 2; i < argc; ++i ) {
                const std::string arg = argv[i];
                const auto parseValue = [&]( const std::string & option, std::string & value ) -> bool {
                    if ( arg == option ) {
                        if ( i + 1 >= argc ) {
                            std::cerr << "Missing value for " << option << std::endl;
                            return false;
                        }
                        value = argv[++i];
                        return true;
                    }
                    if ( arg.rfind( option + "=", 0 ) == 0 ) {
                        value = arg.substr( option.size() + 1 );
                        return true;
                    }
                    return false;
                };

                std::string value;
                if ( parseValue( "--bot-days", value ) ) {
                    char * end = nullptr;
                    const unsigned long days = std::strtoul( value.c_str(), &end, 10 );
                    if ( end == value.c_str() || *end != '\0' || days == 0 ) {
                        std::cerr << "Invalid --bot-days value: " << value << std::endl;
                        return EXIT_FAILURE;
                    }
                    botOptions.maxDays = static_cast<uint32_t>( days );
                }
                else if ( parseValue( "--bot-seed", value ) ) {
                    char * end = nullptr;
                    const unsigned long long seed = std::strtoull( value.c_str(), &end, 10 );
                    if ( end == value.c_str() || *end != '\0' ) {
                        std::cerr << "Invalid --bot-seed value: " << value << std::endl;
                        return EXIT_FAILURE;
                    }
                    botOptions.seed = static_cast<uint64_t>( seed );
                }
                else if ( parseValue( "--bot-players", value ) ) {
                    char * end = nullptr;
                    const unsigned long count = std::strtoul( value.c_str(), &end, 10 );
                    if ( end == value.c_str() || *end != '\0' || count > 6 ) {
                        std::cerr << "Invalid --bot-players value: " << value << std::endl;
                        return EXIT_FAILURE;
                    }
                    botOptions.playerCount = static_cast<uint8_t>( count );
                }
                else if ( !arg.empty() && arg[0] != '-' ) {
                    botOptions.mapPath = arg;
                }
                else {
                    std::cerr << "Unknown option: " << arg << std::endl;
                    return EXIT_FAILURE;
                }
            }

            Game::setHeadlessMode( true );
            Game::BotPlayResult botResult;
            return Game::RunBotPlaytest( botOptions, botResult ) ? EXIT_SUCCESS : EXIT_FAILURE;
        }

        if ( firstArg == "--bot-host" || firstArg == "--bot-join" ) {
            Game::NetworkBotOptions botOptions;
            botOptions.mode = ( firstArg == "--bot-host" ) ? Game::NetworkBotOptions::Mode::Host : Game::NetworkBotOptions::Mode::Join;

            if ( argc < 3 || argv[2][0] == '-' ) {
                std::cerr << "Missing " << ( firstArg == "--bot-host" ? "map path" : "host address" ) << " for " << firstArg << std::endl;
                return EXIT_FAILURE;
            }
            botOptions.mapOrAddress = argv[2];

            for ( int i = 3; i < argc; ++i ) {
                const std::string arg = argv[i];
                const auto parseValue = [&]( const std::string & option, std::string & value ) -> bool {
                    if ( arg == option ) {
                        if ( i + 1 >= argc ) {
                            std::cerr << "Missing value for " << option << std::endl;
                            return false;
                        }
                        value = argv[++i];
                        return true;
                    }
                    if ( arg.rfind( option + "=", 0 ) == 0 ) {
                        value = arg.substr( option.size() + 1 );
                        return true;
                    }
                    return false;
                };

                std::string value;
                if ( parseValue( "--bot-days", value ) ) {
                    char * end = nullptr;
                    const unsigned long days = std::strtoul( value.c_str(), &end, 10 );
                    if ( end == value.c_str() || *end != '\0' || days == 0 ) {
                        std::cerr << "Invalid --bot-days value: " << value << std::endl;
                        return EXIT_FAILURE;
                    }
                    botOptions.maxDays = static_cast<uint32_t>( days );
                }
                else if ( parseValue( "--bot-seed", value ) ) {
                    char * end = nullptr;
                    const unsigned long long seed = std::strtoull( value.c_str(), &end, 10 );
                    if ( end == value.c_str() || *end != '\0' ) {
                        std::cerr << "Invalid --bot-seed value: " << value << std::endl;
                        return EXIT_FAILURE;
                    }
                    botOptions.seed = static_cast<uint64_t>( seed );
                }
                else if ( parseValue( "--bot-players", value ) ) {
                    char * end = nullptr;
                    const unsigned long count = std::strtoul( value.c_str(), &end, 10 );
                    if ( end == value.c_str() || *end != '\0' || count > 6 ) {
                        std::cerr << "Invalid --bot-players value: " << value << std::endl;
                        return EXIT_FAILURE;
                    }
                    botOptions.playerCount = static_cast<uint8_t>( count );
                }
                else if ( parseValue( "--bot-port", value ) ) {
                    char * end = nullptr;
                    const unsigned long port = std::strtoul( value.c_str(), &end, 10 );
                    if ( end == value.c_str() || *end != '\0' || port == 0 || port > 65535 ) {
                        std::cerr << "Invalid --bot-port value: " << value << std::endl;
                        return EXIT_FAILURE;
                    }
                    botOptions.port = static_cast<uint16_t>( port );
                }
                else if ( parseValue( "--bot-timeout", value ) ) {
                    char * end = nullptr;
                    const unsigned long timeout = std::strtoul( value.c_str(), &end, 10 );
                    if ( end == value.c_str() || *end != '\0' || timeout == 0 ) {
                        std::cerr << "Invalid --bot-timeout value: " << value << std::endl;
                        return EXIT_FAILURE;
                    }
                    botOptions.timeoutSeconds = static_cast<uint32_t>( timeout );
                }
                else if ( parseValue( "--bot-drop-turn", value ) ) {
                    char * end = nullptr;
                    const unsigned long turn = std::strtoul( value.c_str(), &end, 10 );
                    if ( end == value.c_str() || *end != '\0' || turn == 0 ) {
                        std::cerr << "Invalid --bot-drop-turn value: " << value << std::endl;
                        return EXIT_FAILURE;
                    }
                    botOptions.dropOnTurn = static_cast<uint32_t>( turn );
                }
                else if ( arg == "--bot-drop-decision" ) {
                    botOptions.dropOnDecision = true;
                }
                else if ( arg == "--bot-live-moves" ) {
                    botOptions.liveMoves = true;
                }
                else if ( parseValue( "--bot-live-delay-ms", value ) ) {
                    char * end = nullptr;
                    const unsigned long delay = std::strtoul( value.c_str(), &end, 10 );
                    if ( end == value.c_str() || *end != '\0' || delay > 60000 ) {
                        std::cerr << "Invalid --bot-live-delay-ms value: " << value << std::endl;
                        return EXIT_FAILURE;
                    }
                    botOptions.liveMoveDelayMs = static_cast<uint32_t>( delay );
                }
                else if ( parseValue( "--bot-name", value ) ) {
                    if ( value.empty() ) {
                        std::cerr << "Invalid empty --bot-name value." << std::endl;
                        return EXIT_FAILURE;
                    }
                    botOptions.playerName = std::move( value );
                }
                else {
                    std::cerr << "Unknown option: " << arg << std::endl;
                    return EXIT_FAILURE;
                }
            }

            Game::setHeadlessMode( true );
            Game::NetworkBotResult botResult;
            return Game::RunNetworkBotPlaytest( botOptions, botResult ) ? EXIT_SUCCESS : EXIT_FAILURE;
        }

        Game::NetworkLaunchOptions networkOptions;
        if ( !Game::parseNetworkCommandLineOptions( argc, argv, networkOptions ) ) {
            return EXIT_FAILURE;
        }
        Game::setNetworkLaunchOptions( std::move( networkOptions ) );

        auto hardwareComponent = Game::createHardwareComponent();

        auto coreComponent = Game::createCoreComponent();
        auto displayComponent = Game::createDisplayComponent();
        auto dataComponent = Game::createDataComponent();
        auto audioComponent = Game::createAudioComponent( dataComponent.get() );

        Game::initPalette();
        Game::initTranslations();
        Game::initEventHandler();
        Game::initAnimation();
        Game::initHotKeys();

        try {
            Game::runMainGameLoop();
        }
        catch ( const fheroes2::InvalidDataResources & ex ) {
            ERROR_LOG( ex.what() )
            showMissingAssetsImage();
            return EXIT_FAILURE;
        }
        catch ( const fheroes2::CorruptedExecutable & ex ) {
            ERROR_LOG( ex.what() )
            return EXIT_FAILURE;
        }
        catch ( const fheroes2::UserRequestedApplicationClosure & ) {
            // Yes, this an evil way of doing things but our application design doesn't allow to simply propagate application closure event.
            return EXIT_SUCCESS;
        }
    }
    catch ( const std::exception & ex ) {
        ERROR_LOG( "Exception '" << ex.what() << "' occurred during application runtime." )
        return EXIT_FAILURE;
    }
    catch ( ... ) {
        ERROR_LOG( "An unknown exception occurred during application runtime." )
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
