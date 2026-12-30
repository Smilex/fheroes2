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

#include "game_session.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "battle_arena.h"
#include "battle_troop.h"
#include "castle.h"
#include "color.h"
#include "game.h"
#include "game_io.h"
#include "game_messages.h"
#include "heroes.h"
#include "kingdom.h"
#include "localevent.h"
#include "logging.h"
#include "maps.h"
#include "maps_tiles.h"
#include "mp2.h"
#include "players.h"
#include "protocol.h"
#include "settings.h"
#include "world.h"

namespace Network
{
    namespace
    {
        std::vector<PlayerColor> normalizedHumanColors( std::vector<PlayerColor> colors )
        {
            colors.erase( std::remove( colors.begin(), colors.end(), PlayerColor::NONE ), colors.end() );
            std::sort( colors.begin(), colors.end() );
            return colors;
        }

        PlayerColor colorForSlot( const std::vector<PlayerColor> & humanColors, const uint32_t slot )
        {
            if ( slot >= humanColors.size() ) {
                return PlayerColor::NONE;
            }
            return humanColors[slot];
        }

        constexpr uint32_t maxStateResyncAttempts{ 2 };

        bool splitLiveMoveOrders( const TurnOrders & orders, PlayerColor & color, std::vector<PlayerOrder> & prefix, PlayerOrder & moveOrder )
        {
            if ( orders.color == PlayerColor::NONE || orders.orders.empty() ) {
                return false;
            }

            const PlayerOrder & last = orders.orders.back();
            if ( last.type != OrderType::MoveHero ) {
                return false;
            }

            for ( size_t i = 0; i + 1 < orders.orders.size(); ++i ) {
                if ( orders.orders[i].type == OrderType::MoveHero ) {
                    return false;
                }
            }

            color = orders.color;
            prefix.assign( orders.orders.begin(), orders.orders.end() - 1 );
            moveOrder = last;
            return true;
        }

        bool isSafeManagementOrderType( const OrderType type )
        {
            switch ( type ) {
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
            case OrderType::ToggleSleep:
                return true;
            default:
                return false;
            }
        }

        bool areSafeManagementOrders( const std::vector<PlayerOrder> & orders )
        {
            return !orders.empty() && std::all_of( orders.begin(), orders.end(), []( const PlayerOrder & order ) { return isSafeManagementOrderType( order.type ); } );
        }

        std::vector<uint8_t> serializeLiveOrderAck( const uint32_t orderId )
        {
            return { static_cast<uint8_t>( ( orderId >> 24 ) & 0xFF ), static_cast<uint8_t>( ( orderId >> 16 ) & 0xFF ),
                     static_cast<uint8_t>( ( orderId >> 8 ) & 0xFF ), static_cast<uint8_t>( orderId & 0xFF ) };
        }

        bool deserializeLiveOrderAck( const std::vector<uint8_t> & payload, uint32_t & orderId )
        {
            if ( payload.size() != 4 ) {
                return false;
            }
            orderId = ( static_cast<uint32_t>( payload[0] ) << 24 ) | ( static_cast<uint32_t>( payload[1] ) << 16 )
                      | ( static_cast<uint32_t>( payload[2] ) << 8 ) | static_cast<uint32_t>( payload[3] );
            return orderId != 0;
        }

        void applyLobbyConfiguration( const LobbyStateMessage & state )
        {
            std::map<PlayerColor, uint32_t> teams;
            for ( const LobbySlotInfo & slot : state.slots ) {
                const PlayerColor color = static_cast<PlayerColor>( slot.color );
                if ( color == PlayerColor::NONE || color == PlayerColor::UNUSED || slot.team == 0 ) {
                    continue;
                }
                teams[color] = slot.team;
                if ( Players::Get( color ) != nullptr ) {
                    Players::SetPlayerControl( color, slot.human ? CONTROL_HUMAN : CONTROL_AI );
                }
            }

            Players & players = Settings::Get().GetPlayers();
            for ( Player * player : players ) {
                if ( player == nullptr ) {
                    continue;
                }
                const auto iter = teams.find( player->GetColor() );
                if ( iter == teams.end() ) {
                    continue;
                }
                PlayerColorsSet friends = static_cast<PlayerColorsSet>( player->GetColor() );
                for ( const auto & [color, team] : teams ) {
                    if ( team == iter->second ) {
                        friends |= static_cast<PlayerColorsSet>( color );
                    }
                }
                player->SetFriends( friends );
            }
        }

        struct LocalFocusState
        {
            int32_t type{ FOCUS_UNSEL };
            int32_t heroId{ -1 };
            int32_t castleIndex{ -1 };
        };

        LocalFocusState captureLocalFocus( const PlayerColor color )
        {
            LocalFocusState state;
            if ( color == PlayerColor::NONE ) {
                return state;
            }
            Player * player = Players::Get( color );
            if ( player == nullptr ) {
                return state;
            }

            const Focus & focus = player->GetFocus();
            state.type = focus.first;
            if ( state.type == FOCUS_HEROES && focus.second != nullptr ) {
                state.heroId = static_cast<const Heroes *>( focus.second )->GetID();
            }
            else if ( state.type == FOCUS_CASTLE && focus.second != nullptr ) {
                state.castleIndex = static_cast<const Castle *>( focus.second )->GetIndex();
            }
            return state;
        }

        void restoreLocalFocus( const PlayerColor color, const LocalFocusState & state )
        {
            if ( color == PlayerColor::NONE ) {
                return;
            }
            Player * player = Players::Get( color );
            if ( player == nullptr ) {
                return;
            }

            Focus & focus = player->GetFocus();
            focus.Reset();
            if ( state.type == FOCUS_HEROES && state.heroId >= 0 ) {
                Heroes * hero = world.GetHeroes( state.heroId );
                if ( hero != nullptr && hero->GetColor() == color ) {
                    focus.Set( hero );
                }
            }
            else if ( state.type == FOCUS_CASTLE && state.castleIndex >= 0 ) {
                Castle * castle = world.getCastle( Maps::GetPoint( state.castleIndex ) );
                if ( castle != nullptr && castle->GetColor() == color ) {
                    focus.Set( castle );
                }
            }
        }
    }

    HostGameSession::HostGameSession( Transport & transport, std::string mapId, std::vector<PlayerColor> humanColors, std::string hostName )
        : _humanColors( normalizedHumanColors( std::move( humanColors ) ) )
        , _playerName( std::move( hostName ) )
        , _session( transport, std::move( mapId ), 1, _humanColors.empty() ? static_cast<uint32_t>( maxNumOfPlayers ) : static_cast<uint32_t>( _humanColors.size() ) )
    {
        _localColor = _humanColors.empty() ? PlayerColor::NONE : _humanColors.front();

        _heroMoveObserver.onMoveStart = [this]( const PlayerColor color, const PlayerOrder & order ) {
            if ( _session.joinedPeers().empty() ) {
                return;
            }
            broadcastHeroMoveStart( color, order );
        };
        _heroMoveObserver.onMoveEnd = [this]( const PlayerColor /* color */, const PlayerOrder & /* order */ ) {
            if ( _session.joinedPeers().empty() ) {
                return;
            }
            syncWorldState();
        };

        _battleObserver.onSetup = [this]( const uint64_t seed, const Battle::Setup & setup ) { handleBattleSetup( seed, setup ); };
        _battleObserver.onEntry = [this]( const Battle::TraceEntry & entry ) {
            if ( _battleInProgress ) {
                _activeBattleEntries.push_back( entry );
            }
            Battle::TraceEvent event;
            event.type = Battle::TraceEventType::Entry;
            event.battleSeed = _battleSeed;
            event.entry = entry;
            broadcastBattleEvent( event );
        };
        _battleObserver.onResult = [this]( const Battle::Result & result ) {
            _battleInProgress = false;
            _hostWatchingBattle = false;
            _waitingForBattleTurn = false;
            Battle::TraceEvent event;
            event.type = Battle::TraceEventType::Result;
            event.battleSeed = _battleSeed;
            event.result = result;
            broadcastBattleEvent( event );
            if ( !_orderingPhase && _activeResolutionColor != PlayerColor::NONE ) {
                broadcastTurnStatus( TurnStatusState::Resolving, { _activeResolutionColor } );
            }
        };
    }

    HostGameSession::~HostGameSession() = default;

    bool HostGameSession::start( const Endpoint & endpoint )
    {
        return _session.start( endpoint );
    }

    void HostGameSession::shutdown()
    {
        _hostWatchingBattle = false;
        _session.shutdown();
    }

    PlayerColor HostGameSession::localColor() const
    {
        return _localColor;
    }

    std::vector<PlayerColor> HostGameSession::humanColors() const
    {
        return _humanColors;
    }

    bool HostGameSession::configureHumanColors( std::vector<PlayerColor> humanColors )
    {
        humanColors = normalizedHumanColors( std::move( humanColors ) );
        if ( humanColors.empty() ) {
            return false;
        }

        const PlayerColor hostColor = humanColors.front();
        std::map<uint32_t, PlayerColor> slotColors;
        slotColors[0] = hostColor;

        for ( const auto & [peer, info] : _joinedPlayerInfo ) {
            if ( info.spectator ) {
                continue;
            }
            if ( info.slot >= humanColors.size() ) {
                return false;
            }
            slotColors[info.slot] = humanColors[info.slot];
        }

        return configurePlayerAssignments( std::move( humanColors ), hostColor, slotColors );
    }

    bool HostGameSession::configurePlayerAssignments( std::vector<PlayerColor> humanColors, const PlayerColor hostColor,
                                                      const std::map<uint32_t, PlayerColor> & slotColors )
    {
        humanColors = normalizedHumanColors( std::move( humanColors ) );
        if ( humanColors.empty() || hostColor == PlayerColor::NONE
             || std::find( humanColors.begin(), humanColors.end(), hostColor ) == humanColors.end() ) {
            return false;
        }

        std::set<PlayerColor> usedColors;
        usedColors.insert( hostColor );

        for ( const auto & [peer, info] : _joinedPlayerInfo ) {
            if ( info.spectator ) {
                continue;
            }

            const auto iter = slotColors.find( info.slot );
            if ( iter == slotColors.end() || iter->second == PlayerColor::NONE
                 || std::find( humanColors.begin(), humanColors.end(), iter->second ) == humanColors.end() || !usedColors.insert( iter->second ).second ) {
                return false;
            }
        }

        _humanColors = std::move( humanColors );
        _localColor = hostColor;
        _session.setMaxPlayers( static_cast<uint32_t>( _humanColors.size() ) );

        for ( auto & [peer, info] : _joinedPlayerInfo ) {
            if ( info.spectator ) {
                continue;
            }

            info.color = slotColors.at( info.slot );
            _peerColors[peer] = info.color;
        }

        return true;
    }

    void HostGameSession::resetReadyStates()
    {
        for ( auto & [peer, info] : _joinedPlayerInfo ) {
            info.ready = false;
        }
    }

    std::vector<PeerId> HostGameSession::joinedPeers() const
    {
        std::vector<PeerId> peers;
        peers.reserve( _peerColors.size() );
        for ( const auto & entry : _peerColors ) {
            peers.push_back( entry.first );
        }
        return peers;
    }

    std::vector<PeerId> HostGameSession::spectatorPeers() const
    {
        return _spectatorPeers;
    }

    std::vector<JoinedPlayerInfo> HostGameSession::joinedPlayerInfo() const
    {
        std::vector<JoinedPlayerInfo> players;
        players.reserve( _joinedPlayerInfo.size() );
        for ( const auto & entry : _joinedPlayerInfo ) {
            players.push_back( entry.second );
        }
        return players;
    }

    bool HostGameSession::allPlayersJoined() const
    {
        if ( _humanColors.empty() || _localColor == PlayerColor::NONE ) {
            return false;
        }

        std::set<PlayerColor> assignedColors;
        assignedColors.insert( _localColor );

        for ( const auto & [peer, info] : _joinedPlayerInfo ) {
            (void)peer;
            if ( info.spectator ) {
                continue;
            }
            if ( info.color == PlayerColor::NONE || !assignedColors.insert( info.color ).second ) {
                return false;
            }
        }

        for ( const auto & [color, info] : _disconnectedPlayers ) {
            if ( info.spectator || color == PlayerColor::NONE ) {
                continue;
            }
            if ( std::find( _humanColors.begin(), _humanColors.end(), color ) == _humanColors.end() || !assignedColors.insert( color ).second ) {
                return false;
            }
        }

        return assignedColors.size() + _aiReplacedPlayers.size() == _humanColors.size();
    }

    bool HostGameSession::isPlayerReconnecting( const PlayerColor color ) const
    {
        return color != PlayerColor::NONE && _disconnectedPlayers.find( color ) != _disconnectedPlayers.end();
    }

    bool HostGameSession::canSaveGameState() const
    {
        return _activeResolutionColor == PlayerColor::NONE && !_battleInProgress && !_waitingForDecision && !_waitingForBattleTurn;
    }

    bool HostGameSession::consumePlayerDisconnectedFlag()
    {
        const bool disconnected = _playerDisconnectedFlag;
        _playerDisconnectedFlag = false;
        return disconnected;
    }

    std::vector<PlayerColor> HostGameSession::disconnectedPlayerColors() const
    {
        std::vector<PlayerColor> colors;
        colors.reserve( _disconnectedPlayers.size() );
        for ( const auto & [color, info] : _disconnectedPlayers ) {
            (void)info;
            if ( color != PlayerColor::NONE ) {
                colors.push_back( color );
            }
        }
        return colors;
    }

    bool HostGameSession::isPlayerReplacedByAI( const PlayerColor color ) const
    {
        return color != PlayerColor::NONE && _aiReplacedPlayers.find( color ) != _aiReplacedPlayers.end();
    }

    void HostGameSession::applyAIReplacedPlayerControls()
    {
        for ( const PlayerColor color : _aiReplacedPlayers ) {
            if ( Players::Get( color ) != nullptr ) {
                Players::SetPlayerControl( color, CONTROL_AI );
            }
        }
    }

    bool HostGameSession::replaceDisconnectedPlayerWithAI( const PlayerColor color )
    {
        if ( color == PlayerColor::NONE || color == _localColor ) {
            return false;
        }
        const auto iter = _disconnectedPlayers.find( color );
        if ( iter == _disconnectedPlayers.end() ) {
            return false;
        }

        _session.revokeReservedSlot( iter->second.slot );
        _disconnectedPlayers.erase( iter );
        _aiReplacedPlayers.insert( color );
        _remoteOrders.erase( color );
        _readyOrderColors.erase( std::remove( _readyOrderColors.begin(), _readyOrderColors.end(), color ), _readyOrderColors.end() );
        _interactiveBattleManualColors.erase( color );
        _interactiveBattlePeers.erase( color );
        for ( auto moveIter = _pendingLiveMoves.begin(); moveIter != _pendingLiveMoves.end(); ) {
            if ( moveIter->color == color ) {
                moveIter = _pendingLiveMoves.erase( moveIter );
            }
            else {
                ++moveIter;
            }
        }

        if ( Players::Get( color ) != nullptr ) {
            Players::SetPlayerControl( color, CONTROL_AI );
        }

        if ( _orderingPhase ) {
            if ( missingOrderColors().empty() ) {
                broadcastTurnStatus( TurnStatusState::None, {} );
            }
            else {
                _lastWaitingStatus.clear();
                updateOrderWaitingStatus();
            }
        }

        return true;
    }

    size_t HostGameSession::replaceDisconnectedPlayersWithAI()
    {
        const std::vector<PlayerColor> colors = disconnectedPlayerColors();
        size_t replaced = 0;
        for ( const PlayerColor color : colors ) {
            if ( replaceDisconnectedPlayerWithAI( color ) ) {
                ++replaced;
            }
        }
        return replaced;
    }

    void HostGameSession::requestHostEndGame()
    {
        _hostEndGameRequested = true;
    }

    bool HostGameSession::consumeHostEndGameRequest()
    {
        const bool requested = _hostEndGameRequested;
        _hostEndGameRequested = false;
        return requested;
    }

    void HostGameSession::setAcceptUnknownReconnectTokens( const bool accept )
    {
        _session.setAcceptUnknownReconnectTokens( accept );
    }

    PeerId HostGameSession::peerForColor( const PlayerColor color ) const
    {
        if ( color == PlayerColor::NONE || color == _localColor ) {
            return INVALID_PEER_ID;
        }
        for ( const auto & [peer, info] : _joinedPlayerInfo ) {
            if ( !info.spectator && info.color == color ) {
                return peer;
            }
        }
        return INVALID_PEER_ID;
    }

    bool HostGameSession::allClientsReady() const
    {
        for ( const auto & [peer, info] : _joinedPlayerInfo ) {
            if ( !info.spectator && !info.ready ) {
                return false;
            }
        }
        return true;
    }

    bool HostGameSession::broadcastWorldStatePayload( const std::vector<uint8_t> & state, const uint64_t stateHash )
    {
        if ( state.empty() ) {
            return false;
        }

        ++_worldStateRevision;
        WorldStateMessage message;
        message.revision = _worldStateRevision;
        message.stateHash = stateHash;
        message.fullResync = false;
        message.worldState = state;

        const std::vector<uint8_t> payload = serializeWorldStateMessage( message );
        if ( payload.empty() || !_session.broadcast( MessageType::WorldState, payload, Channel::Control, SendMode::ReliableOrdered ) ) {
            return false;
        }

        _lastWorldStateHash = stateHash;
        _lastWorldStatePayload = state;
        for ( const PeerId peer : _session.joinedPeers() ) {
            _peerStateExpectations[peer] = StateHashExpectation{ _worldStateRevision, stateHash };
            _peerVerifiedStates.erase( peer );
        }
        return true;
    }

    bool HostGameSession::broadcastWorldState()
    {
        const std::vector<uint8_t> state = Game::SerializeWorldState();
        if ( state.empty() ) {
            return false;
        }
        return broadcastWorldStatePayload( state, Game::HashAuthoritativeWorldState() );
    }

    bool HostGameSession::sendWorldStateToPeer( const PeerId peer, const std::vector<uint8_t> & state, const uint64_t revision, const uint64_t stateHash,
                                                const bool fullResync )
    {
        if ( peer == INVALID_PEER_ID || state.empty() ) {
            return false;
        }

        WorldStateMessage message;
        message.revision = revision;
        message.stateHash = stateHash;
        message.fullResync = fullResync;
        message.worldState = state;

        const std::vector<uint8_t> payload = serializeWorldStateMessage( message );
        if ( payload.empty() || !_session.send( peer, MessageType::WorldState, payload, Channel::Control, SendMode::ReliableOrdered ) ) {
            return false;
        }

        _peerStateExpectations[peer] = StateHashExpectation{ revision, stateHash };
        _peerVerifiedStates.erase( peer );
        return true;
    }

    uint32_t HostGameSession::stateHashMatches() const
    {
        return _stateHashMatches;
    }

    uint32_t HostGameSession::stateHashMismatches() const
    {
        return _stateHashMismatches;
    }

    uint32_t HostGameSession::stateResyncsStarted() const
    {
        return _stateResyncsStarted;
    }

    uint32_t HostGameSession::stateResyncFailures() const
    {
        return _stateResyncFailures;
    }

    uint64_t HostGameSession::lastWorldStateRevision() const
    {
        return _worldStateRevision;
    }

    const std::string & HostGameSession::lastStateMismatch() const
    {
        return _lastStateMismatch;
    }

    bool HostGameSession::allPeersHashVerified() const
    {
        for ( const PeerId peer : _session.joinedPeers() ) {
            const auto expectationIter = _peerStateExpectations.find( peer );
            if ( expectationIter == _peerStateExpectations.end() ) {
                return false;
            }
            const auto verifiedIter = _peerVerifiedStates.find( peer );
            if ( verifiedIter == _peerVerifiedStates.end() || verifiedIter->second.revision != expectationIter->second.revision
                 || verifiedIter->second.stateHash != expectationIter->second.stateHash ) {
                return false;
            }
        }
        return true;
    }

    bool HostGameSession::broadcastLiveMoveStart( const PlayerColor color, const PlayerOrder & order )
    {
        TurnOrders orders;
        orders.color = color;
        orders.orders.push_back( order );
        const std::vector<uint8_t> payload = serializeTurnOrdersPayload( orders );
        if ( payload.empty() ) {
            return false;
        }
        // Keep movement events on the same ordered channel as WorldState so
        // clients always receive the move before the matching post-move snapshot.
        return _session.broadcast( MessageType::LiveMoveStart, payload, Channel::Control, SendMode::ReliableOrdered );
    }

    bool HostGameSession::syncWorldState()
    {
        return broadcastWorldState();
    }

    bool HostGameSession::syncWorldStateIfChanged()
    {
        const std::vector<uint8_t> state = Game::SerializeWorldState();
        if ( state.empty() ) {
            return false;
        }
        const uint64_t stateHash = Game::HashAuthoritativeWorldState();
        if ( stateHash == _lastWorldStateHash ) {
            return true;
        }
        return broadcastWorldStatePayload( state, stateHash );
    }

    bool HostGameSession::broadcastLobbyState( const LobbyStateMessage & state )
    {
        const std::vector<uint8_t> payload = serializeLobbyState( state );
        if ( payload.empty() ) {
            return false;
        }
        return _session.broadcast( MessageType::LobbyState, payload, Channel::Control, SendMode::ReliableOrdered );
    }

    bool HostGameSession::broadcastAITurnStart( const PlayerColor color )
    {
        if ( Color::Count( static_cast<PlayerColorsSet>( color ) ) != 1 ) {
            return false;
        }
        return _session.broadcast( MessageType::AITurnStart, { static_cast<uint8_t>( color ) }, Channel::Control, SendMode::ReliableOrdered );
    }

    bool HostGameSession::broadcastAITurnEnd()
    {
        return _session.broadcast( MessageType::AITurnEnd, {}, Channel::Control, SendMode::ReliableOrdered );
    }

    bool HostGameSession::broadcastHeroMoveStart( const PlayerColor color, const PlayerOrder & order )
    {
        if ( _joinedPlayerInfo.empty() || color == PlayerColor::NONE || order.type != OrderType::MoveHero || order.path.empty() ) {
            return false;
        }

        PlayerColorsSet observerColors = 0;
        for ( const PlayerColor humanColor : _humanColors ) {
            observerColors |= Players::GetPlayerFriends( humanColor );
        }
        if ( observerColors == 0 ) {
            return false;
        }

        const Route::Step & step = order.path.front();
        if ( !Maps::isTileVisibleForColors( step.GetFrom(), observerColors ) && !Maps::isTileVisibleForColors( step.GetIndex(), observerColors ) ) {
            return false;
        }

        TurnOrders orders;
        orders.color = color;
        orders.orders.push_back( order );
        const std::vector<uint8_t> payload = serializeTurnOrdersPayload( orders );
        if ( payload.empty() ) {
            return false;
        }
        // Use the same channel as WorldState to preserve event/snapshot ordering.
        return _session.broadcast( MessageType::LiveMoveStart, payload, Channel::Control, SendMode::ReliableOrdered );
    }

    bool HostGameSession::requestOrders()
    {
        process();
        // Keep TurnStart on the same reliable ordered channel as WorldState so
        // clients always apply the new-day snapshot before beginning the turn.
        return _session.broadcast( MessageType::TurnStart, {}, Channel::Control, SendMode::ReliableOrdered );
    }

    bool HostGameSession::broadcastLobbyStart()
    {
        _gameStarted = true;
        _session.setReconnectEnabled( true );
        return _session.broadcast( MessageType::LobbyStart, {}, Channel::Control, SendMode::ReliableOrdered );
    }

    bool HostGameSession::sendTurnStatusToPeer( const PeerId peer, const TurnStatusState state, const std::vector<PlayerColor> & colors )
    {
        if ( peer == INVALID_PEER_ID ) {
            return false;
        }
        TurnStatusMessage message;
        message.state = state;
        message.colors.reserve( colors.size() );
        for ( const PlayerColor color : colors ) {
            if ( color != PlayerColor::NONE ) {
                message.colors.push_back( static_cast<uint8_t>( color ) );
            }
        }

        const std::vector<uint8_t> payload = serializeTurnStatus( message );
        if ( payload.empty() ) {
            return false;
        }
        return _session.send( peer, MessageType::TurnStatus, payload, Channel::Control, SendMode::ReliableOrdered );
    }

    void HostGameSession::sendReconnectResume( const PeerId peer, const PlayerColor color )
    {
        if ( peer == INVALID_PEER_ID || !_gameStarted ) {
            return;
        }

        _session.send( peer, MessageType::LobbyStart, {}, Channel::Control, SendMode::ReliableOrdered );
        const bool orderRequested = _orderingPhase && color != PlayerColor::NONE && color != _localColor && _remoteOrders.find( color ) == _remoteOrders.end();
        _session.send( peer, MessageType::GameResume, { static_cast<uint8_t>( orderRequested ? 1 : 0 ) }, Channel::Control, SendMode::ReliableOrdered );

        std::vector<uint8_t> state = _lastWorldStatePayload;
        if ( state.empty() ) {
            state = !_turnStartState.empty() ? _turnStartState : Game::SerializeWorldState();
        }
        if ( !state.empty() ) {
            const uint64_t stateHash = ( state == _lastWorldStatePayload ) ? _lastWorldStateHash : Game::HashAuthoritativeWorldState();
            sendWorldStateToPeer( peer, state, _worldStateRevision, stateHash, true );
        }

        if ( _orderingPhase ) {
            const std::vector<PlayerColor> missing = missingOrderColors();
            if ( !missing.empty() ) {
                sendTurnStatusToPeer( peer, TurnStatusState::WaitingOrders, missing );
            }
        }
        else if ( _battleInProgress && _activeResolutionColor != PlayerColor::NONE ) {
            sendTurnStatusToPeer( peer, TurnStatusState::Battle, { _activeResolutionColor } );
        }
        else if ( _activeResolutionColor != PlayerColor::NONE ) {
            sendTurnStatusToPeer( peer, TurnStatusState::Resolving, { _activeResolutionColor } );
        }

        if ( _battleInProgress && color == PlayerColor::NONE ) {
            BattleViewMessage view;
            view.attackerColor = static_cast<uint8_t>( _activeBattleSetup.attackerColor );
            view.defenderColor = static_cast<uint8_t>( _activeBattleSetup.defenderColor );
            view.interactive = ( _activeInteractiveBattleId != 0 );
            const std::vector<uint8_t> viewPayload = serializeBattleView( view );
            if ( !viewPayload.empty() ) {
                _session.send( peer, MessageType::BattleView, viewPayload, Channel::Spectator, SendMode::ReliableOrdered );
            }

            Battle::TraceEvent setupEvent;
            setupEvent.type = Battle::TraceEventType::Setup;
            setupEvent.battleSeed = _battleSeed;
            setupEvent.setup = _activeBattleSetup;
            const std::vector<uint8_t> setupPayload = serializeBattleEventPayload( setupEvent );
            if ( !setupPayload.empty() ) {
                _session.send( peer, MessageType::BattleEvent, setupPayload, Channel::Spectator, SendMode::ReliableOrdered );
            }
            for ( const Battle::TraceEntry & entry : _activeBattleEntries ) {
                Battle::TraceEvent event;
                event.type = Battle::TraceEventType::Entry;
                event.battleSeed = _battleSeed;
                event.entry = entry;
                const std::vector<uint8_t> payload = serializeBattleEventPayload( event );
                if ( !payload.empty() ) {
                    _session.send( peer, MessageType::BattleEvent, payload, Channel::Spectator, SendMode::ReliableOrdered );
                }
            }
        }
        else if ( _battleInProgress && _activeInteractiveBattleId != 0 && color != PlayerColor::NONE
                  && _interactiveBattleManualColors.find( color ) != _interactiveBattleManualColors.end() ) {
            const std::vector<uint8_t> startPayload = serializeInteractiveBattleStart( _activeInteractiveBattleId, _battleSeed, _activeBattleSetup );
            if ( !startPayload.empty() ) {
                _session.send( peer, MessageType::BattleInteractiveStart, startPayload, Channel::Spectator, SendMode::ReliableOrdered );
            }
            for ( const Battle::TraceEntry & entry : _activeBattleEntries ) {
                Battle::TraceEvent event;
                event.type = Battle::TraceEventType::Entry;
                event.battleSeed = _battleSeed;
                event.entry = entry;
                const std::vector<uint8_t> payload = serializeBattleEventPayload( event );
                if ( !payload.empty() ) {
                    _session.send( peer, MessageType::BattleEvent, payload, Channel::Spectator, SendMode::ReliableOrdered );
                }
            }
        }
    }

    bool HostGameSession::broadcastTurnStatus( const TurnStatusState state, const std::vector<PlayerColor> & colors )
    {
        TurnStatusMessage message;
        message.state = state;
        message.colors.reserve( colors.size() );
        for ( const PlayerColor color : colors ) {
            if ( color != PlayerColor::NONE ) {
                message.colors.push_back( static_cast<uint8_t>( color ) );
            }
        }

        const std::vector<uint8_t> payload = serializeTurnStatus( message );
        if ( payload.empty() ) {
            return false;
        }
        return _session.broadcast( MessageType::TurnStatus, payload, Channel::Control, SendMode::ReliableOrdered );
    }

    void HostGameSession::updateOrderWaitingStatus()
    {
        if ( !_orderingPhase || _humanColors.empty() ) {
            return;
        }

        const std::vector<PlayerColor> missing = missingOrderColors();
        if ( missing.empty() ) {
            return;
        }

        std::string signature;
        for ( const PlayerColor color : missing ) {
            signature += std::to_string( static_cast<int>( color ) );
            signature += ';';
        }
        if ( signature == _lastWaitingStatus ) {
            return;
        }

        if ( broadcastTurnStatus( TurnStatusState::WaitingOrders, missing ) ) {
            _lastWaitingStatus = std::move( signature );
        }
    }

    std::string HostGameSession::playerNameForColor( const PlayerColor color ) const
    {
        if ( color == PlayerColor::NONE ) {
            return {};
        }
        if ( color == _localColor ) {
            return _playerName.empty() ? std::string( "Host" ) : _playerName;
        }
        for ( const auto & [peer, info] : _joinedPlayerInfo ) {
            (void)peer;
            if ( !info.spectator && info.color == color ) {
                return info.name;
            }
        }
        const auto disconnectedIter = _disconnectedPlayers.find( color );
        if ( disconnectedIter != _disconnectedPlayers.end() ) {
            return disconnectedIter->second.name;
        }
        return {};
    }

    void HostGameSession::setWaitUiCallback( WaitUiCallback callback )
    {
        _waitUiCallback = std::move( callback );
    }

    void HostGameSession::setHostUiEnabled( const bool enabled )
    {
        _hostUiEnabled = enabled;
    }

    bool HostGameSession::isHostWatchingBattle() const
    {
        return _hostWatchingBattle && _battleInProgress;
    }

    bool HostGameSession::isHostWaitingForDecision() const
    {
        return _waitingForDecision;
    }

    bool HostGameSession::isHostWaitingForBattleTurn() const
    {
        return _waitingForBattleTurn;
    }

    std::optional<std::vector<DecisionOrder>> HostGameSession::requestRemoteResolutionPrompt( const PlayerColor color, const ResolutionPrompt & prompt )
    {
        ResolutionDecisionRequest request;
        request.requestId = ++_nextDecisionRequestId;
        request.prompt = prompt;
        // Send the intermediate host state with the request so the owning
        // client's custom dialog sees the same funds, heroes and choices
        // without applying a full snapshot before the dialog opens.
        request.worldState = Game::SerializeWorldState();
        if ( request.worldState.empty() ) {
            return std::nullopt;
        }
        const std::vector<uint8_t> payload = serializeResolutionDecisionRequest( request );
        if ( payload.empty() ) {
            return std::nullopt;
        }

        _pendingDecisionRequestId = request.requestId;
        _pendingDecisionPeer = INVALID_PEER_ID;
        _pendingDecisionDecisions.clear();
        _pendingDecisionResponseValid = false;
        _pendingDecisionReady = false;
        _waitingForDecision = true;

        const std::string ownerName = playerNameForColor( color );
        const auto startTime = std::chrono::steady_clock::now();
        while ( !_pendingDecisionReady ) {
            if ( isPlayerReplacedByAI( color ) || _hostEndGameRequested ) {
                break;
            }
            _session.process();
            const std::vector<SessionEvent> events = _session.takeEvents();
            for ( const SessionEvent & sessionEvent : events ) {
                handleSessionEvent( sessionEvent );
            }

            const PeerId ownerPeer = peerForColor( color );
            if ( ownerPeer != INVALID_PEER_ID && ownerPeer != _pendingDecisionPeer ) {
                if ( _session.send( ownerPeer, MessageType::DecisionRequest, payload, Channel::Control, SendMode::ReliableOrdered ) ) {
                    _pendingDecisionPeer = ownerPeer;
                }
            }

            if ( _waitUiCallback ) {
                if ( !_waitUiCallback( ownerName ) ) {
                    break;
                }
            }
            else if ( !Game::isHeadlessMode() && !LocalEvent::Get().HandleEvents( false, false ) ) {
                break;
            }

            if ( std::chrono::steady_clock::now() - startTime > std::chrono::minutes( 30 ) ) {
                break;
            }

            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }

        _waitingForDecision = false;
        _pendingDecisionPeer = INVALID_PEER_ID;
        if ( !_pendingDecisionResponseValid ) {
            return std::nullopt;
        }
        return std::move( _pendingDecisionDecisions );
    }

    bool HostGameSession::broadcastBattleEvent( const Battle::TraceEvent & event, const PeerId exceptPeer )
    {
        const std::vector<uint8_t> payload = serializeBattleEventPayload( event );
        if ( payload.empty() ) {
            return false;
        }
        return _session.broadcast( MessageType::BattleEvent, payload, Channel::Spectator, SendMode::ReliableOrdered, exceptPeer );
    }

    bool HostGameSession::broadcastBattleView( const uint8_t attackerColor, const uint8_t defenderColor, const bool interactive )
    {
        BattleViewMessage message;
        message.attackerColor = attackerColor;
        message.defenderColor = defenderColor;
        message.interactive = interactive;
        const std::vector<uint8_t> payload = serializeBattleView( message );
        if ( payload.empty() ) {
            return false;
        }
        return _session.broadcast( MessageType::BattleView, payload, Channel::Spectator, SendMode::ReliableOrdered );
    }

    void HostGameSession::process()
    {
        _session.process();
        const std::vector<SessionEvent> events = _session.takeEvents();
        for ( const SessionEvent & event : events ) {
            handleSessionEvent( event );
        }
        updateOrderWaitingStatus();
    }

    void HostGameSession::handleSessionEvent( const SessionEvent & event )
    {
        switch ( event.type ) {
        case SessionEventType::Joined: {
            JoinedPlayerInfo info;
            info.peer = event.peer;
            info.name = event.text;
            info.slot = event.playerSlot;
            info.spectator = event.spectator;
            info.ready = false;
            info.autoResolveBattles = event.autoResolveBattles;

            if ( event.spectator ) {
                if ( std::find( _spectatorPeers.begin(), _spectatorPeers.end(), event.peer ) == _spectatorPeers.end() ) {
                    _spectatorPeers.push_back( event.peer );
                }
                _joinedPlayerInfo[event.peer] = info;
                if ( event.reconnected ) {
                    sendReconnectResume( event.peer, PlayerColor::NONE );
                }
                break;
            }

            info.color = colorForSlot( _humanColors, event.playerSlot );
            if ( info.color == PlayerColor::NONE ) {
                _joinedPlayerInfo[event.peer] = std::move( info );
                break;
            }

            const auto disconnectedIter = _disconnectedPlayers.find( info.color );
            const bool reconnected = event.reconnected || disconnectedIter != _disconnectedPlayers.end();
            if ( !reconnected ) {
                _peerColors[event.peer] = info.color;
                _joinedPlayerInfo[event.peer] = std::move( info );
                break;
            }

            if ( disconnectedIter != _disconnectedPlayers.end() ) {
                info = disconnectedIter->second;
                _disconnectedPlayers.erase( disconnectedIter );
            }
            for ( auto iter = _joinedPlayerInfo.begin(); iter != _joinedPlayerInfo.end(); ) {
                if ( iter->first != event.peer && !iter->second.spectator && iter->second.color == info.color ) {
                    _peerColors.erase( iter->first );
                    iter = _joinedPlayerInfo.erase( iter );
                }
                else {
                    ++iter;
                }
            }
            info.peer = event.peer;
            info.name = event.text;
            info.slot = event.playerSlot;
            info.spectator = false;
            info.color = colorForSlot( _humanColors, event.playerSlot );
            info.autoResolveBattles = event.autoResolveBattles;
            _peerColors[event.peer] = info.color;
            _joinedPlayerInfo[event.peer] = info;
            if ( _interactiveBattlePeers.find( info.color ) != _interactiveBattlePeers.end() ) {
                _interactiveBattlePeers[info.color] = event.peer;
            }
            sendReconnectResume( event.peer, info.color );
            break;
        }
        case SessionEventType::Disconnected: {
            const auto infoIter = _joinedPlayerInfo.find( event.peer );
            PlayerColor disconnectedColor = PlayerColor::NONE;
            bool reservedReconnect = false;
            if ( infoIter != _joinedPlayerInfo.end() ) {
                if ( !infoIter->second.spectator ) {
                    disconnectedColor = infoIter->second.color;
                }
                if ( !infoIter->second.spectator && _gameStarted && disconnectedColor != PlayerColor::NONE ) {
                    JoinedPlayerInfo reserved = infoIter->second;
                    reserved.peer = INVALID_PEER_ID;
                    _disconnectedPlayers[disconnectedColor] = std::move( reserved );
                    reservedReconnect = true;
                    _playerDisconnectedFlag = true;
                }
            }

            if ( event.peer == _pendingBattleTurnPeer ) {
                _pendingBattleTurnPeer = INVALID_PEER_ID;
                if ( !reservedReconnect ) {
                    _pendingBattleTurnValid = false;
                    _pendingBattleTurnReady = true;
                }
            }
            for ( auto iter = _interactiveBattlePeers.begin(); iter != _interactiveBattlePeers.end(); ) {
                if ( iter->second == event.peer ) {
                    if ( reservedReconnect ) {
                        iter->second = INVALID_PEER_ID;
                        ++iter;
                    }
                    else {
                        iter = _interactiveBattlePeers.erase( iter );
                    }
                }
                else {
                    ++iter;
                }
            }
            if ( event.peer == _pendingDecisionPeer ) {
                _pendingDecisionPeer = INVALID_PEER_ID;
                if ( !reservedReconnect ) {
                    _pendingDecisionResponseValid = false;
                    _pendingDecisionReady = true;
                }
            }
            _spectatorPeers.erase( std::remove( _spectatorPeers.begin(), _spectatorPeers.end(), event.peer ), _spectatorPeers.end() );
            if ( infoIter != _joinedPlayerInfo.end() ) {
                _joinedPlayerInfo.erase( infoIter );
            }
            const auto iter = _peerColors.find( event.peer );
            if ( iter != _peerColors.end() ) {
                if ( !reservedReconnect ) {
                    _remoteOrders.erase( iter->second );
                }
                _peerColors.erase( iter );
            }
            _peerStateExpectations.erase( event.peer );
            _peerVerifiedStates.erase( event.peer );
            _peerResyncAttempts.erase( event.peer );
            break;
        }
        case SessionEventType::ConnectionFailed:
            break;
        case SessionEventType::MessageReceived: {
            if ( event.message.type == MessageType::LobbyReady ) {
                const auto infoIter = _joinedPlayerInfo.find( event.peer );
                if ( infoIter != _joinedPlayerInfo.end() && !infoIter->second.spectator && event.message.payload.size() == 1
                     && event.message.payload.front() <= 1 ) {
                    infoIter->second.ready = ( event.message.payload.front() != 0 );
                }
                break;
            }
            if ( event.message.type == MessageType::DecisionResponse ) {
                uint32_t requestId = 0;
                std::vector<DecisionOrder> decisions;
                if ( event.peer == _pendingDecisionPeer && deserializeResolutionDecisionResponse( event.message.payload, requestId, decisions )
                     && requestId == _pendingDecisionRequestId ) {
                    _pendingDecisionDecisions = std::move( decisions );
                    _pendingDecisionResponseValid = true;
                    _pendingDecisionReady = true;
                }
                break;
            }
            if ( event.message.type == MessageType::BattleSettings ) {
                const auto infoIter = _joinedPlayerInfo.find( event.peer );
                if ( infoIter != _joinedPlayerInfo.end() && !infoIter->second.spectator && event.message.payload.size() == 1
                     && event.message.payload.front() <= 1 ) {
                    infoIter->second.autoResolveBattles = ( event.message.payload.front() != 0 );
                }
                break;
            }
            if ( event.message.type == MessageType::BattleTurnResponse ) {
                if ( event.peer == _pendingBattleTurnPeer ) {
                    BattleTurnResponse response;
                    if ( deserializeBattleTurnResponse( event.message.payload, response ) && response.battleId == _pendingBattleTurnBattleId ) {
                        _pendingBattleTurnResponse = std::move( response.batch );
                        _pendingBattleTurnValid = true;
                        _pendingBattleTurnReady = true;
                    }
                }
                break;
            }
            if ( event.message.type == MessageType::LobbyStart ) {
                break;
            }
            if ( event.message.type == MessageType::StateHashReport ) {
                StateHashReport report;
                const auto expectationIter = _peerStateExpectations.find( event.peer );
                if ( expectationIter == _peerStateExpectations.end() || !deserializeStateHashReport( event.message.payload, report ) ) {
                    break;
                }
                if ( report.revision != expectationIter->second.revision ) {
                    break;
                }
                if ( report.stateHash == expectationIter->second.stateHash ) {
                    ++_stateHashMatches;
                    _peerVerifiedStates[event.peer] = expectationIter->second;
                    _peerResyncAttempts.erase( event.peer );
                    break;
                }

                ++_stateHashMismatches;
                _peerVerifiedStates.erase( event.peer );
                _lastStateMismatch = "peer " + std::to_string( event.peer ) + " revision " + std::to_string( report.revision ) + " day "
                                     + std::to_string( report.day ) + " expected " + std::to_string( expectationIter->second.stateHash ) + " actual "
                                     + std::to_string( report.stateHash );
                ERROR_LOG( "Network state hash mismatch: " << _lastStateMismatch )

                const uint32_t attempts = ++_peerResyncAttempts[event.peer];
                if ( attempts > maxStateResyncAttempts ) {
                    ++_stateResyncFailures;
                    _peerStateExpectations.erase( event.peer );
                    _peerVerifiedStates.erase( event.peer );
                    _peerResyncAttempts.erase( event.peer );
                    _session.disconnectPeer( event.peer );
                    break;
                }

                if ( event.peer == _pendingDecisionPeer ) {
                    _pendingDecisionPeer = INVALID_PEER_ID;
                }
                if ( event.peer == _pendingBattleTurnPeer ) {
                    _pendingBattleTurnPeer = INVALID_PEER_ID;
                    _pendingBattleTurnValid = false;
                    _pendingBattleTurnReady = false;
                }

                std::vector<uint8_t> resyncState = _lastWorldStatePayload;
                uint64_t resyncRevision = _worldStateRevision;
                uint64_t resyncHash = _lastWorldStateHash;
                if ( resyncState.empty() ) {
                    resyncState = Game::SerializeWorldState();
                    resyncRevision = ++_worldStateRevision;
                    resyncHash = Game::HashAuthoritativeWorldState();
                }
                if ( resyncState.empty() || !sendWorldStateToPeer( event.peer, resyncState, resyncRevision, resyncHash, true ) ) {
                    ++_stateResyncFailures;
                    _session.disconnectPeer( event.peer );
                    break;
                }
                ++_stateResyncsStarted;
                break;
            }

            const auto colorIter = _peerColors.find( event.peer );
            if ( colorIter == _peerColors.end() ) {
                break;
            }
            if ( event.message.type == MessageType::TurnOrders ) {
                TurnOrders orders;
                if ( deserializeTurnOrdersPayload( event.message.payload, orders ) && orders.color == colorIter->second ) {
                    const PlayerColor color = colorIter->second;
                    const auto appliedIter = _appliedLiveOrderIds.find( color );
                    if ( appliedIter != _appliedLiveOrderIds.end() ) {
                        const std::set<uint32_t> & appliedIds = appliedIter->second;
                        orders.orders.erase( std::remove_if( orders.orders.begin(), orders.orders.end(),
                                                            [&appliedIds]( const PlayerOrder & order ) {
                                                                return order.clientOrderId != 0
                                                                       && appliedIds.find( order.clientOrderId ) != appliedIds.end();
                                                            } ),
                                             orders.orders.end() );
                    }
                    _remoteOrders[color] = std::move( orders );
                    markOrderBatchReady( color );
                }
            }
            else if ( event.message.type == MessageType::LiveMove ) {
                if ( _activeResolutionColor != PlayerColor::NONE || _battleInProgress ) {
                    // Do not queue overworld live moves during a battle or
                    // during authoritative resolution. Players choose again
                    // after the battle finishes.
                    break;
                }

                TurnOrders orders;
                PlayerColor moveColor = PlayerColor::NONE;
                std::vector<PlayerOrder> prefix;
                PlayerOrder moveOrder;
                if ( deserializeTurnOrdersPayload( event.message.payload, orders ) && splitLiveMoveOrders( orders, moveColor, prefix, moveOrder )
                     && moveColor == colorIter->second ) {
                    PendingLiveMove pending;
                    pending.color = moveColor;
                    pending.prefixOrders = std::move( prefix );
                    pending.order = std::move( moveOrder );
                    _pendingLiveMoves.push_back( std::move( pending ) );
                }
            }
            else if ( event.message.type == MessageType::LiveOrders ) {
                if ( _activeResolutionColor != PlayerColor::NONE || _battleInProgress ) {
                    break;
                }

                TurnOrders orders;
                if ( deserializeTurnOrdersPayload( event.message.payload, orders ) && orders.color == colorIter->second
                     && areSafeManagementOrders( orders.orders ) ) {
                    PendingLiveMove pending;
                    pending.color = orders.color;
                    pending.prefixOrders = std::move( orders.orders );
                    pending.hasMove = false;
                    _pendingLiveMoves.push_back( std::move( pending ) );
                }
            }
            break;
        }
        default:
            break;
        }
    }

    void HostGameSession::setManualPvpBattlesOnly( const bool enable )
    {
        _manualPvpOnly = enable;
    }

    bool HostGameSession::isManualBattleColor( const PlayerColor color ) const
    {
        if ( color == PlayerColor::NONE || isPlayerReplacedByAI( color ) ) {
            return false;
        }
        if ( color == _localColor ) {
            return _localManualBattle;
        }
        for ( const auto & [peer, info] : _joinedPlayerInfo ) {
            (void)peer;
            if ( !info.spectator && info.color == color ) {
                return !info.autoResolveBattles;
            }
        }
        const auto disconnectedIter = _disconnectedPlayers.find( color );
        if ( disconnectedIter != _disconnectedPlayers.end() ) {
            return !disconnectedIter->second.autoResolveBattles;
        }
        return false;
    }

    void HostGameSession::handleBattleSetup( const uint64_t battleSeed, const Battle::Setup & setup )
    {
        _battleSeed = battleSeed;
        _activeBattleSetup = setup;
        _activeBattleEntries.clear();
        _battleInProgress = true;
        _waitingForBattleTurn = false;

        // A battle opens an overworld movement barrier. Players decide their
        // next moves after the battle instead of having queued live moves
        // executed automatically once the battle ends.
        _pendingLiveMoves.clear();

        _activeInteractiveBattleId = 0;
        _interactiveBattleHumanColors.clear();
        _interactiveBattleManualColors.clear();
        _interactiveBattlePeers.clear();
        _hostWatchingBattle = false;

        const auto isHumanPlayerColor = [this]( const PlayerColor color ) {
            if ( color == PlayerColor::NONE || color == PlayerColor::UNUSED || isPlayerReplacedByAI( color ) ) {
                return false;
            }
            const Player * player = Players::Get( color );
            return player != nullptr && player->isControlHuman();
        };

        const bool pvpBattle = isHumanPlayerColor( setup.attackerColor ) && isHumanPlayerColor( setup.defenderColor );
        const bool interactiveBattle
            = _activeResolutionColor != PlayerColor::NONE
              && ( _manualPvpOnly ? ( pvpBattle && ( setup.attackerColor == _activeResolutionColor || setup.defenderColor == _activeResolutionColor ) )
                                  : isManualBattleColor( _activeResolutionColor ) );
        if ( interactiveBattle ) {
            for ( const PlayerColor color : { setup.attackerColor, setup.defenderColor } ) {
                if ( !isHumanPlayerColor( color ) ) {
                    continue;
                }
                _interactiveBattleHumanColors.insert( color );
                if ( _manualPvpOnly || isManualBattleColor( color ) ) {
                    _interactiveBattleManualColors.insert( color );
                }
            }
        }

        const bool localManualParticipant
            = interactiveBattle && _localColor != PlayerColor::NONE && _interactiveBattleManualColors.find( _localColor ) != _interactiveBattleManualColors.end();
        if ( localManualParticipant && _allowHostBattleInterfaceOverride ) {
            Game::setBattleInterfaceOverride( true );
        }

        // Hosts allied to a battle participant watch the authoritative Arena
        // itself through the normal battle interface. Creating a separate
        // spectator Arena here would collide with the global Arena singleton
        // that Battle::Loader is about to construct.
        if ( interactiveBattle && _hostUiEnabled && _allowHostBattleInterfaceOverride && _localColor != PlayerColor::NONE
             && _interactiveBattleHumanColors.find( _localColor ) == _interactiveBattleHumanColors.end()
             && ( Players::isFriends( _localColor, static_cast<PlayerColorsSet>( setup.attackerColor ) )
                  || Players::isFriends( _localColor, static_cast<PlayerColorsSet>( setup.defenderColor ) ) ) ) {
            _hostWatchingBattle = true;
            Game::setBattleInterfaceOverride( true );
        }

        broadcastBattleView( static_cast<uint8_t>( setup.attackerColor ), static_cast<uint8_t>( setup.defenderColor ), interactiveBattle );

        Battle::TraceEvent event;
        event.type = Battle::TraceEventType::Setup;
        event.battleSeed = battleSeed;
        event.setup = setup;

        if ( interactiveBattle ) {
            _activeInteractiveBattleId = ++_nextInteractiveBattleId;

            for ( const PlayerColor color : _interactiveBattleManualColors ) {
                if ( color == _localColor ) {
                    continue;
                }

                const PeerId ownerPeer = peerForColor( color );
                _interactiveBattlePeers[color] = ownerPeer;
                if ( ownerPeer == INVALID_PEER_ID ) {
                    continue;
                }

                const std::vector<uint8_t> payload = serializeInteractiveBattleStart( _activeInteractiveBattleId, battleSeed, setup );
                if ( payload.empty() || !_session.send( ownerPeer, MessageType::BattleInteractiveStart, payload, Channel::Spectator, SendMode::ReliableOrdered ) ) {
                    continue;
                }
            }

            if ( _activeResolutionColor != PlayerColor::NONE ) {
                broadcastTurnStatus( TurnStatusState::Battle, { _activeResolutionColor } );
            }
        }

        broadcastBattleEvent( event );
    }

    bool HostGameSession::consumeRemoteBattleActions( const Battle::Arena & arena, const Battle::Unit & unit, Battle::Actions & actions )
    {
        if ( !_battleInProgress || _activeInteractiveBattleId == 0 ) {
            return false;
        }

        const PlayerColor color = unit.GetCurrentOrArmyColor();
        if ( color == PlayerColor::NONE || color == PlayerColor::UNUSED || color == _localColor ) {
            return false;
        }

        if ( !( unit.GetCurrentControl() & CONTROL_HUMAN ) ) {
            return false;
        }

        if ( _interactiveBattleManualColors.find( color ) != _interactiveBattleManualColors.end() ) {
            if ( arena.isQuickCombatResolved() ) {
                return false;
            }
            if ( requestRemoteBattleTurn( color, arena, unit, actions ) ) {
                return true;
            }
        }

        if ( _interactiveBattleHumanColors.find( color ) != _interactiveBattleHumanColors.end() ) {
            if ( arena.isQuickCombatResolved() ) {
                return false;
            }
            arena.planAutomaticTurn( unit, actions );
            return true;
        }

        return false;
    }

    bool HostGameSession::requestRemoteBattleTurn( const PlayerColor color, const Battle::Arena & arena, const Battle::Unit & unit, Battle::Actions & actions )
    {
        BattleTurnRequest request;
        request.battleId = _activeInteractiveBattleId;
        request.turnNumber = arena.GetTurnNumber();
        request.unitUid = unit.GetUID();
        request.lastActiveUnitArmyColor = arena.getLastActiveUnitArmyColor();
        const std::vector<uint8_t> payload = serializeBattleTurnRequest( request );
        if ( payload.empty() ) {
            return false;
        }

        _pendingBattleTurnPeer = INVALID_PEER_ID;
        _pendingBattleTurnBattleId = request.battleId;
        _pendingBattleTurnNumber = request.turnNumber;
        _pendingBattleTurnUnitUid = request.unitUid;
        _pendingBattleTurnResponse = Battle::CommandBatch{};
        _pendingBattleTurnReady = false;
        _pendingBattleTurnValid = false;
        _waitingForBattleTurn = true;

        const std::string ownerName = playerNameForColor( color );
        const auto startTime = std::chrono::steady_clock::now();
        while ( !_pendingBattleTurnReady ) {
            if ( isPlayerReplacedByAI( color ) || _hostEndGameRequested ) {
                break;
            }
            _session.process();
            const std::vector<SessionEvent> events = _session.takeEvents();
            for ( const SessionEvent & sessionEvent : events ) {
                handleSessionEvent( sessionEvent );
            }

            const PeerId ownerPeer = peerForColor( color );
            if ( ownerPeer != INVALID_PEER_ID && ownerPeer != _pendingBattleTurnPeer ) {
                if ( _session.send( ownerPeer, MessageType::BattleTurnRequest, payload, Channel::Spectator, SendMode::ReliableOrdered ) ) {
                    _pendingBattleTurnPeer = ownerPeer;
                }
            }

            if ( _waitUiCallback ) {
                if ( !_waitUiCallback( ownerName ) ) {
                    break;
                }
            }
            else if ( !Game::isHeadlessMode() && !LocalEvent::Get().HandleEvents( false, false ) ) {
                break;
            }

            if ( std::chrono::steady_clock::now() - startTime > std::chrono::minutes( 30 ) ) {
                break;
            }

            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }

        _waitingForBattleTurn = false;
        _pendingBattleTurnPeer = INVALID_PEER_ID;

        if ( !_pendingBattleTurnValid || _pendingBattleTurnResponse.turnNumber != request.turnNumber || _pendingBattleTurnResponse.unitUid != request.unitUid ) {
            return false;
        }

        for ( const Battle::Command & command : _pendingBattleTurnResponse.commands ) {
            actions.push_back( command );
        }
        return true;
    }

    void HostGameSession::beginTurn()
    {
        _gameStarted = true;
        _session.setReconnectEnabled( true );
        _turnStartState = Game::SerializeWorldState();
        _localOrders.clear();
        _hasLocalOrders = false;
        _remoteOrders.clear();
        _readyOrderColors.clear();
        _resolvedOrderColors.clear();
        _appliedLiveOrderIds.clear();
        _orderingPhase = true;
        _lastWaitingStatus.clear();
    }

    void HostGameSession::markOrderBatchReady( const PlayerColor color )
    {
        if ( color == PlayerColor::NONE || _resolvedOrderColors.find( color ) != _resolvedOrderColors.end() ) {
            return;
        }
        if ( std::find( _readyOrderColors.begin(), _readyOrderColors.end(), color ) == _readyOrderColors.end() ) {
            _readyOrderColors.push_back( color );
        }
    }

    bool HostGameSession::submitLocalOrders( const TurnOrders & orders )
    {
        if ( _localColor == PlayerColor::NONE || orders.color != _localColor ) {
            return false;
        }
        _localOrders = orders;
        _hasLocalOrders = true;
        markOrderBatchReady( _localColor );
        updateOrderWaitingStatus();
        return true;
    }

    bool HostGameSession::isOrderBatchSafeForBackground( const TurnOrders & orders ) const
    {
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
            case OrderType::ToggleSleep:
                break;
            default:
                return false;
            }
        }
        return true;
    }

    std::vector<PlayerColor> HostGameSession::missingOrderColors() const
    {
        std::vector<PlayerColor> missing;
        for ( const PlayerColor color : _humanColors ) {
            if ( isPlayerReplacedByAI( color ) ) {
                continue;
            }
            if ( color == _localColor ) {
                if ( !_hasLocalOrders ) {
                    missing.push_back( color );
                }
            }
            else if ( _remoteOrders.find( color ) == _remoteOrders.end() ) {
                missing.push_back( color );
            }
        }
        return missing;
    }

    bool HostGameSession::allOrdersReady() const
    {
        return !_humanColors.empty() && missingOrderColors().empty();
    }

    bool HostGameSession::isOrderingPhase() const
    {
        return _orderingPhase;
    }

    bool HostGameSession::applyCheat( const Game::NetworkCheat cheat )
    {
        if ( !Game::applyNetworkCheat( cheat, _humanColors ) ) {
            return false;
        }

        if ( std::find( _activeCheats.begin(), _activeCheats.end(), cheat ) == _activeCheats.end() ) {
            _activeCheats.push_back( cheat );
        }
        return true;
    }

    bool HostGameSession::submitLocalLiveMove( const TurnOrders & orders )
    {
        PlayerColor color = PlayerColor::NONE;
        std::vector<PlayerOrder> prefix;
        PlayerOrder moveOrder;
        if ( !splitLiveMoveOrders( orders, color, prefix, moveOrder ) || color != _localColor ) {
            return false;
        }

        PendingLiveMove pending;
        pending.color = color;
        pending.prefixOrders = std::move( prefix );
        pending.order = std::move( moveOrder );
        _pendingLiveMoves.push_back( std::move( pending ) );
        return true;
    }

    bool HostGameSession::submitLocalLiveMove( const PlayerOrder & order )
    {
        if ( _localColor == PlayerColor::NONE || order.type != OrderType::MoveHero ) {
            return false;
        }

        TurnOrders orders;
        orders.color = _localColor;
        orders.orders.push_back( order );
        return submitLocalLiveMove( orders );
    }

    bool HostGameSession::submitLocalLiveOrders( const TurnOrders & orders )
    {
        if ( _localColor == PlayerColor::NONE || orders.color != _localColor || !areSafeManagementOrders( orders.orders ) ) {
            return false;
        }

        PendingLiveMove pending;
        pending.color = _localColor;
        pending.prefixOrders = orders.orders;
        pending.hasMove = false;
        _pendingLiveMoves.push_back( std::move( pending ) );
        return true;
    }

    bool HostGameSession::isPendingLiveMoveSafeForModalUi() const
    {
        if ( _pendingLiveMoves.empty() ) {
            return false;
        }

        const PendingLiveMove & action = _pendingLiveMoves.front();
        if ( !action.hasMove ) {
            return areSafeManagementOrders( action.prefixOrders );
        }

        if ( action.order.type != OrderType::MoveHero || action.order.path.empty() ) {
            return false;
        }

        if ( !action.prefixOrders.empty() && !areSafeManagementOrders( action.prefixOrders ) ) {
            return false;
        }

        for ( const Route::Step & step : action.order.path ) {
            const int32_t tileIndex = step.GetIndex();
            if ( !Maps::isValidAbsIndex( tileIndex ) ) {
                return false;
            }

            const Maps::Tile & tile = world.getTile( tileIndex );
            if ( tile.getMainObjectType() != MP2::OBJ_NONE || !Maps::getMonstersProtectingTile( tileIndex, false ).empty() ) {
                return false;
            }
        }

        return true;
    }

    bool HostGameSession::processPendingLiveMove( const LiveMoveAnimator & animator, const bool modalSafeOnly )
    {
        if ( _pendingLiveMoves.empty() ) {
            return false;
        }

        if ( modalSafeOnly && !isPendingLiveMoveSafeForModalUi() ) {
            return false;
        }

        const PendingLiveMove action = std::move( _pendingLiveMoves.front() );
        _pendingLiveMoves.pop_front();

        TurnOrders * const localPreviewOrders = activeOrderCollection();
        const bool hasLocalPreviewOrders = localPreviewOrders != nullptr && localPreviewOrders->color == _localColor;
        if ( hasLocalPreviewOrders ) {
            setActiveOrderCollection( nullptr );
        }
        struct ActiveOrdersRestorer
        {
            TurnOrders * previous;
            bool active;

            ~ActiveOrdersRestorer()
            {
                if ( active ) {
                    setActiveOrderCollection( previous );
                }
            }
        };
        const ActiveOrdersRestorer activeOrdersRestorer{ localPreviewOrders, hasLocalPreviewOrders };

        const bool previousHeadless = Game::isHeadlessMode();
        const bool previousAutoResolve = Settings::Get().BattleAutoResolve();
        const PlayerColor previousColor = Settings::Get().CurrentColor();
        const bool previousBattleInterfaceOverride = Game::isBattleInterfaceOverride();
        const bool previousLocalManualBattle = _localManualBattle;
        const bool previousAllowHostBattleInterfaceOverride = _allowHostBattleInterfaceOverride;
        struct LiveResolutionModeGuard
        {
            HostGameSession & session;
            bool headless;
            bool autoResolve;
            PlayerColor color;
            bool battleInterfaceOverride;
            bool localManualBattle;
            bool allowHostBattleInterfaceOverride;

            ~LiveResolutionModeGuard()
            {
                Game::setHeadlessMode( headless );
                Settings::Get().setBattleAutoResolve( autoResolve );
                Settings::Get().SetCurrentColor( color );
                Game::setBattleInterfaceOverride( battleInterfaceOverride );
                session._localManualBattle = localManualBattle;
                session._allowHostBattleInterfaceOverride = allowHostBattleInterfaceOverride;
            }
        };

        const LiveResolutionModeGuard resolutionModeGuard{ *this, previousHeadless, previousAutoResolve, previousColor, previousBattleInterfaceOverride,
                                                           previousLocalManualBattle, previousAllowHostBattleInterfaceOverride };
        _localManualBattle = !previousAutoResolve;
        _allowHostBattleInterfaceOverride = !previousHeadless;
        Settings::Get().SetCurrentColor( action.color );

        const bool manualBattle = isManualBattleColor( action.color );
        const bool localPlayer = ( action.color == _localColor );
        Game::setHeadlessMode( localPlayer ? previousHeadless : true );
        Settings::Get().setBattleAutoResolve( !manualBattle );

        _activeResolutionColor = action.color;
        struct ActiveResolutionColorGuard
        {
            HostGameSession & session;

            ~ActiveResolutionColorGuard()
            {
                session._activeResolutionColor = PlayerColor::NONE;
            }
        };
        const ActiveResolutionColorGuard activeResolutionGuard{ *this };

        Battle::CommandProvider remoteBattleProvider = [this]( const Battle::Arena & arena, const Battle::Unit & unit, Battle::Actions & actions ) {
            return consumeRemoteBattleActions( arena, unit, actions );
        };
        const BattleCommandProviderScope remoteBattleProviderScope( &remoteBattleProvider );

        ResolutionPromptRequester remotePromptRequester;
        std::unique_ptr<ResolutionPromptRequesterScope> remotePromptScope;
        if ( action.color != _localColor ) {
            remotePromptRequester
                = [this, color = action.color]( const ResolutionPrompt & prompt ) -> std::optional<std::vector<DecisionOrder>> {
                return requestRemoteResolutionPrompt( color, prompt );
            };
            remotePromptScope = std::make_unique<ResolutionPromptRequesterScope>( &remotePromptRequester );
        }
        const BattleTraceObserverScope liveBattleObserverScope( &_battleObserver );

        if ( !_turnStartState.empty() && !Game::DeserializeWorldState( _turnStartState, true ) ) {
            return false;
        }
        applyAIReplacedPlayerControls();

        for ( const Game::NetworkCheat cheat : _activeCheats ) {
            if ( !Game::applyNetworkCheat( cheat, _humanColors ) ) {
                return false;
            }
        }

        if ( !action.hasMove ) {
            TurnOrders batch;
            batch.color = action.color;
            batch.orders = action.prefixOrders;
            TurnResolutionResult batchResult;
            if ( Game::ResolveTurnOrders( batch, batchResult, false ) != fheroes2::GameMode::CANCEL ) {
                return false;
            }
            for ( const PlayerOrder & order : batch.orders ) {
                if ( order.clientOrderId != 0 ) {
                    _appliedLiveOrderIds[action.color].insert( order.clientOrderId );
                    if ( action.color != _localColor ) {
                        const PeerId ownerPeer = peerForColor( action.color );
                        if ( ownerPeer != INVALID_PEER_ID ) {
                            _session.send( ownerPeer, MessageType::LiveOrdersAck, serializeLiveOrderAck( order.clientOrderId ), Channel::Control,
                                           SendMode::ReliableOrdered );
                        }
                    }
                }
            }
            _turnStartState = Game::SerializeWorldState();
        }
        else {
            if ( !action.prefixOrders.empty() ) {
                TurnOrders prefix;
                prefix.color = action.color;
                prefix.orders = action.prefixOrders;

                TurnResolutionResult prefixResult;
                const fheroes2::GameMode prefixMode = Game::ResolveTurnOrders( prefix, prefixResult, false );
                if ( prefixMode != fheroes2::GameMode::CANCEL ) {
                    return false;
                }

                _turnStartState = Game::SerializeWorldState();
            }

            Heroes * hero = world.GetHeroes( action.order.heroId );
            bool validMove = action.order.type == OrderType::MoveHero && hero != nullptr && hero->GetColor() == action.color && hero->isActive();
            if ( validMove ) {
                bool pathBlocked = false;
                const std::list<Route::Step> pathToUse = prepareHeroMovePath( *hero, action.order, pathBlocked );
                validMove = !pathBlocked && !pathToUse.empty() && hero->MayStillMove( false, true );
            }

            if ( validMove ) {
                if ( animator && !broadcastLiveMoveStart( action.color, action.order ) ) {
                    return false;
                }

                const PlayerColorsSet localVisibilityColors = ( _localColor == PlayerColor::NONE ) ? 0 : Players::GetPlayerFriends( _localColor );
                const bool animateLocally = animator != nullptr && isHeroMoveVisibleForColors( *hero, action.order, localVisibilityColors );
                if ( animateLocally ) {
                    const bool previousInputLocked = Game::isNetworkLiveMoveInputLocked();
                    Game::setNetworkLiveMoveInputLocked( previousInputLocked || action.color != _localColor );
                    struct InputLockRestorer
                    {
                        bool previous;

                        ~InputLockRestorer()
                        {
                            Game::setNetworkLiveMoveInputLocked( previous );
                        }
                    };
                    const InputLockRestorer inputLockRestorer{ previousInputLocked };
                    animator( action.color, action.order );
                    if ( Game::consumeNetworkLiveMovePreviewInterrupted() ) {
                        Heroes * movedHero = world.GetHeroes( action.order.heroId );
                        if ( movedHero != nullptr && movedHero->isActive() ) {
                            movedHero->SetMove( false );
                            movedHero->SetOffset( {} );

                            std::list<Route::Step> remainingPath;
                            bool foundCurrentStep = false;
                            for ( const Route::Step & step : action.order.path ) {
                                if ( !foundCurrentStep ) {
                                    if ( step.GetFrom() != movedHero->GetIndex() ) {
                                        continue;
                                    }
                                    foundCurrentStep = true;
                                }
                                remainingPath.push_back( step );
                            }

                            if ( !remainingPath.empty() ) {
                                PlayerOrder remainingOrder = action.order;
                                remainingOrder.path = std::move( remainingPath );
                                remainingOrder.tileIndex = remainingOrder.path.back().GetIndex();
                                remainingOrder.destinationObjectType = world.getTile( remainingOrder.tileIndex ).getMainObjectType();
                                remainingOrder.destinationObjectOwner = world.ColorCapturedObject( remainingOrder.tileIndex );

                                TurnOrders remainingOrders;
                                remainingOrders.color = action.color;
                                remainingOrders.orders.push_back( std::move( remainingOrder ) );
                                TurnResolutionResult remainingResult;
                                if ( Game::ResolveTurnOrders( remainingOrders, remainingResult, false ) != fheroes2::GameMode::CANCEL ) {
                                    return false;
                                }
                            }
                        }
                    }
                    _turnStartState = Game::SerializeWorldState();
                }
                else {
                    TurnOrders orders;
                    orders.color = action.color;
                    orders.orders.push_back( action.order );
                    TurnResolutionResult result;
                    const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, false );
                    if ( mode == fheroes2::GameMode::CANCEL && !result.isPathBlocked( action.order.heroId ) ) {
                        _turnStartState = Game::SerializeWorldState();
                    }
                }
            }
        }

        const bool broadcasted = broadcastWorldState();
        if ( action.hasMove && action.color != _localColor ) {
            const PeerId ownerPeer = peerForColor( action.color );
            if ( ownerPeer != INVALID_PEER_ID ) {
                _session.send( ownerPeer, MessageType::LiveMoveAck, {}, Channel::Control, SendMode::ReliableOrdered );
            }
        }
        if ( broadcasted && _orderingPhase ) {
            if ( missingOrderColors().empty() ) {
                broadcastTurnStatus( TurnStatusState::None, {} );
            }
            else {
                _lastWaitingStatus.clear();
                updateOrderWaitingStatus();
            }
        }

        // The world is now on the clean authoritative base state. Restore the
        // host's local order-collection preview on top of it so purchases and
        // army transfers made in town or hero dialogs do not revert.
        if ( hasLocalPreviewOrders ) {
            Game::ReapplyCollectedOrderPreview( *localPreviewOrders );
        }
        return broadcasted;
    }

    HostGameSession::OrderBatchResult HostGameSession::resolvePlayerOrders( const PlayerColor color, const TurnOrders & orders, TurnResolutionResult & result,
                                                                          const bool interactive )
    {
        if ( orders.color != color ) {
            return OrderBatchResult::Failed;
        }

        broadcastTurnStatus( TurnStatusState::Resolving, { color } );

        const bool previousHeadless = Game::isHeadlessMode();
        const bool previousAutoResolve = Settings::Get().BattleAutoResolve();
        const PlayerColor previousColor = Settings::Get().CurrentColor();
        const bool previousBattleInterfaceOverride = Game::isBattleInterfaceOverride();
        const bool previousLocalManualBattle = _localManualBattle;
        const bool previousAllowHostBattleInterfaceOverride = _allowHostBattleInterfaceOverride;
        const bool localManualBattle = !previousAutoResolve;
        _localManualBattle = localManualBattle;
        _allowHostBattleInterfaceOverride = !previousHeadless;
        struct ResolutionModeGuard
        {
            HostGameSession & session;
            bool headless;
            bool autoResolve;
            PlayerColor color;
            bool battleInterfaceOverride;
            bool localManualBattle;
            bool allowHostBattleInterfaceOverride;

            ~ResolutionModeGuard()
            {
                Game::setHeadlessMode( headless );
                Settings::Get().setBattleAutoResolve( autoResolve );
                Settings::Get().SetCurrentColor( color );
                Game::setBattleInterfaceOverride( battleInterfaceOverride );
                session._localManualBattle = localManualBattle;
                session._allowHostBattleInterfaceOverride = allowHostBattleInterfaceOverride;
            }
        };

        const ResolutionModeGuard resolutionModeGuard{ *this, previousHeadless, previousAutoResolve, previousColor, previousBattleInterfaceOverride,
                                                       previousLocalManualBattle, previousAllowHostBattleInterfaceOverride };

        const bool manualBattle = isManualBattleColor( color );
        const bool localPlayer = ( color == _localColor );
        Settings::Get().SetCurrentColor( color );
        Game::setHeadlessMode( localPlayer ? previousHeadless : true );
        Settings::Get().setBattleAutoResolve( manualBattle ? false : true );

        _activeResolutionColor = color;
        struct ActiveResolutionColorGuard
        {
            HostGameSession & session;

            ~ActiveResolutionColorGuard()
            {
                session._activeResolutionColor = PlayerColor::NONE;
            }
        };
        const ActiveResolutionColorGuard activeResolutionGuard{ *this };

        Battle::CommandProvider remoteBattleProvider = [this]( const Battle::Arena & arena, const Battle::Unit & unit, Battle::Actions & actions ) {
            return consumeRemoteBattleActions( arena, unit, actions );
        };
        const BattleCommandProviderScope remoteBattleProviderScope( &remoteBattleProvider );

        ResolutionPromptRequester remotePromptRequester;
        std::unique_ptr<ResolutionPromptRequesterScope> remotePromptScope;
        if ( color != _localColor ) {
            remotePromptRequester = [this, color]( const ResolutionPrompt & prompt ) -> std::optional<std::vector<DecisionOrder>> {
                return requestRemoteResolutionPrompt( color, prompt );
            };
            remotePromptScope = std::make_unique<ResolutionPromptRequesterScope>( &remotePromptRequester );
        }

        const BattleTraceObserverScope observerScope( &_battleObserver );
        const HeroMoveObserverScope heroMoveObserverScope( &_heroMoveObserver );
        const fheroes2::GameMode mode = Game::ResolveTurnOrders( orders, result, interactive );
        const bool endedGame = ( mode != fheroes2::GameMode::CANCEL && mode != fheroes2::GameMode::QUIT_GAME );
        if ( mode != fheroes2::GameMode::CANCEL && !endedGame ) {
            return OrderBatchResult::Failed;
        }

        const std::vector<uint8_t> payload = serializeResolutionResultPayload( result );
        if ( payload.empty() || !_session.broadcast( MessageType::ResolutionResult, payload, Channel::Orders, SendMode::ReliableOrdered ) ) {
            return OrderBatchResult::Failed;
        }

        return endedGame ? OrderBatchResult::EndedGame : OrderBatchResult::Completed;
    }

    bool HostGameSession::resolveReadyOrders( std::vector<TurnResolutionResult> & results, const bool interactive, const bool broadcastProgress, const bool safeOnly,
                                              bool * resolvedAny )
    {
        if ( resolvedAny != nullptr ) {
            *resolvedAny = false;
        }

        if ( !_orderingPhase || _readyOrderColors.empty() ) {
            return true;
        }
        if ( !_pendingLiveMoves.empty() ) {
            return true;
        }

        TurnOrders * const localPreviewOrders = activeOrderCollection();
        const bool hasLocalPreviewOrders = localPreviewOrders != nullptr && localPreviewOrders->color == _localColor;
        if ( hasLocalPreviewOrders ) {
            setActiveOrderCollection( nullptr );
        }

        bool previewNeedsReapply = false;
        struct LocalPreviewRestorer
        {
            TurnOrders * orders;
            bool & needsReapply;

            ~LocalPreviewRestorer()
            {
                if ( orders != nullptr ) {
                    setActiveOrderCollection( orders );
                    if ( needsReapply ) {
                        Game::ReapplyCollectedOrderPreview( *orders );
                    }
                }
            }
        };
        const LocalPreviewRestorer previewRestorer{ hasLocalPreviewOrders ? localPreviewOrders : nullptr, previewNeedsReapply };

        bool anyResolved = false;
        while ( !_readyOrderColors.empty() ) {
            const PlayerColor color = _readyOrderColors.front();
            if ( _resolvedOrderColors.find( color ) != _resolvedOrderColors.end() ) {
                _readyOrderColors.pop_front();
                continue;
            }

            const TurnOrders * orders = nullptr;
            if ( color == _localColor ) {
                if ( !_hasLocalOrders ) {
                    break;
                }
                orders = &_localOrders;
            }
            else {
                const auto iter = _remoteOrders.find( color );
                if ( iter == _remoteOrders.end() ) {
                    break;
                }
                orders = &iter->second;
            }

            if ( orders->color != color ) {
                return false;
            }
            if ( safeOnly && !isOrderBatchSafeForBackground( *orders ) ) {
                break;
            }

            if ( !_turnStartState.empty() && !Game::DeserializeWorldState( _turnStartState, true ) ) {
                return false;
            }
            if ( hasLocalPreviewOrders ) {
                previewNeedsReapply = true;
            }
            applyAIReplacedPlayerControls();

            for ( const Game::NetworkCheat cheat : _activeCheats ) {
                if ( !Game::applyNetworkCheat( cheat, _humanColors ) ) {
                    return false;
                }
            }

            TurnResolutionResult result;
            const OrderBatchResult batchResult = resolvePlayerOrders( color, *orders, result, interactive );
            if ( batchResult == OrderBatchResult::Failed ) {
                return false;
            }

            _resolvedOrderColors.insert( color );
            _readyOrderColors.pop_front();
            results.push_back( std::move( result ) );
            anyResolved = true;
            if ( resolvedAny != nullptr ) {
                *resolvedAny = true;
            }

            if ( batchResult == OrderBatchResult::EndedGame ) {
                _lastResolutionEndedGame = true;
                _orderingPhase = false;
                if ( broadcastProgress && !broadcastWorldState() ) {
                    return false;
                }
                return false;
            }

            const std::vector<uint8_t> state = Game::SerializeWorldState();
            if ( state.empty() ) {
                return false;
            }
            _turnStartState = state;

            if ( broadcastProgress ) {
                const uint64_t stateHash = Game::HashAuthoritativeWorldState();
                if ( stateHash != _lastWorldStateHash && !broadcastWorldStatePayload( state, stateHash ) ) {
                    return false;
                }
            }
        }

        if ( anyResolved && _orderingPhase ) {
            if ( missingOrderColors().empty() ) {
                broadcastTurnStatus( TurnStatusState::None, {} );
            }
            else {
                _lastWaitingStatus.clear();
                updateOrderWaitingStatus();
            }
        }

        return true;
    }

    bool HostGameSession::resolveTurn( std::vector<TurnResolutionResult> & results, const bool interactive, const bool broadcastFinalState )
    {
        _gameStarted = true;
        _session.setReconnectEnabled( true );
        if ( _hostEndGameRequested || !allOrdersReady() ) {
            return false;
        }

        if ( !_turnStartState.empty() && !Game::DeserializeWorldState( _turnStartState, true ) ) {
            return false;
        }
        applyAIReplacedPlayerControls();

        // Re-apply host cheats that were activated after beginTurn() took the
        // pre-turn snapshot, so resolution and the broadcast snapshot preserve them.
        for ( const Game::NetworkCheat cheat : _activeCheats ) {
            if ( !Game::applyNetworkCheat( cheat, _humanColors ) ) {
                return false;
            }
        }

        results.clear();
        results.reserve( _humanColors.size() );
        _lastResolutionEndedGame = false;
        _orderingPhase = false;

        for ( const PlayerColor color : _humanColors ) {
            if ( isPlayerReplacedByAI( color ) || _resolvedOrderColors.find( color ) != _resolvedOrderColors.end() ) {
                continue;
            }
            if ( _hostEndGameRequested ) {
                return false;
            }

            const TurnOrders * orders = nullptr;
            if ( color == _localColor ) {
                orders = &_localOrders;
            }
            else {
                const auto iter = _remoteOrders.find( color );
                if ( iter == _remoteOrders.end() ) {
                    return false;
                }
                orders = &iter->second;
            }

            if ( orders->color != color ) {
                return false;
            }

            TurnResolutionResult result;
            const OrderBatchResult batchResult = resolvePlayerOrders( color, *orders, result, interactive );
            if ( batchResult == OrderBatchResult::Failed ) {
                return false;
            }

            _resolvedOrderColors.insert( color );
            results.push_back( std::move( result ) );

            if ( batchResult == OrderBatchResult::EndedGame ) {
                _lastResolutionEndedGame = true;
                if ( broadcastFinalState && !broadcastWorldState() ) {
                    return false;
                }
                return false;
            }
        }

        if ( _hostEndGameRequested ) {
            return false;
        }

        if ( broadcastFinalState && !broadcastWorldState() ) {
            return false;
        }
        return true;
    }

    bool HostGameSession::lastResolutionEndedGame() const
    {
        return _lastResolutionEndedGame;
    }

    const Battle::TraceObserver & HostGameSession::battleObserver() const
    {
        return _battleObserver;
    }

    ClientGameSession::ClientGameSession( Transport & transport, std::string mapId, std::string playerName, std::vector<PlayerColor> humanColors,
                                          const bool enableSpectatorPlayback, const bool showSpectatorInterface, const bool spectator )
        : _session( transport, std::move( mapId ), std::move( playerName ), spectator )
        , _humanColors( normalizedHumanColors( std::move( humanColors ) ) )
        , _spectator( spectator )
    {
        if ( enableSpectatorPlayback ) {
            _spectatorStream = std::make_unique<BattleSpectatorStream>( showSpectatorInterface );
        }
    }

    ClientGameSession::~ClientGameSession()
    {
        clearPersistedReconnectSession();
    }

    void ClientGameSession::loadPersistedReconnectSession( const Endpoint & endpoint )
    {
        if ( Game::isHeadlessMode() ) {
            return;
        }

        const Settings & conf = Settings::Get();
        if ( conf.getNetworkReconnectToken() != 0 && conf.getNetworkReconnectAddress() == endpoint.address && conf.getNetworkReconnectPort() == endpoint.port
             && conf.getNetworkReconnectRoom() == endpoint.room && conf.getNetworkReconnectPlayerName() == _session.playerName()
             && conf.isNetworkReconnectSpectator() == _spectator ) {
            _session.setReconnectToken( conf.getNetworkReconnectToken() );
        }
    }

    void ClientGameSession::persistReconnectSession()
    {
        if ( Game::isHeadlessMode() ) {
            return;
        }

        const uint64_t token = _session.reconnectToken();
        if ( token == 0 ) {
            return;
        }

        const Endpoint & endpoint = _session.lastEndpoint();
        Settings & conf = Settings::Get();
        if ( conf.getNetworkReconnectToken() == token && conf.getNetworkReconnectAddress() == endpoint.address && conf.getNetworkReconnectPort() == endpoint.port
             && conf.getNetworkReconnectRoom() == endpoint.room && conf.getNetworkReconnectPlayerName() == _session.playerName()
             && conf.isNetworkReconnectSpectator() == _spectator && conf.getNetworkReconnectStunServers() == endpoint.stunServers
             && conf.getNetworkReconnectTurnServer() == endpoint.turnServers && conf.getNetworkReconnectTurnUser() == endpoint.turnUser
             && conf.getNetworkReconnectTurnPassword() == endpoint.turnPassword ) {
            return;
        }

        conf.setNetworkReconnectToken( token );
        conf.setNetworkReconnectAddress( endpoint.address );
        conf.setNetworkReconnectPort( endpoint.port );
        conf.setNetworkReconnectRoom( endpoint.room );
        conf.setNetworkReconnectPlayerName( _session.playerName() );
        conf.setNetworkReconnectStunServers( endpoint.stunServers );
        conf.setNetworkReconnectTurnServer( endpoint.turnServers );
        conf.setNetworkReconnectTurnUser( endpoint.turnUser );
        conf.setNetworkReconnectTurnPassword( endpoint.turnPassword );
        conf.setNetworkReconnectSpectator( _spectator );
        conf.Save( Settings::configFileName );
    }

    void ClientGameSession::clearPersistedReconnectSession()
    {
        if ( Game::isHeadlessMode() ) {
            return;
        }

        Settings & conf = Settings::Get();
        if ( conf.getNetworkReconnectToken() == 0 && conf.getNetworkReconnectAddress().empty() && conf.getNetworkReconnectPort() == 0
             && conf.getNetworkReconnectRoom().empty() && conf.getNetworkReconnectPlayerName().empty() && conf.getNetworkReconnectStunServers().empty()
             && conf.getNetworkReconnectTurnServer().empty() && conf.getNetworkReconnectTurnUser().empty() && conf.getNetworkReconnectTurnPassword().empty()
             && !conf.isNetworkReconnectSpectator() ) {
            return;
        }

        conf.clearNetworkReconnectSession();
        conf.Save( Settings::configFileName );
    }

    bool ClientGameSession::connect( const Endpoint & endpoint )
    {
        _connectionFailed = false;
        _connectionFailureReason.clear();
        _resumedOrderRequest = false;
        loadPersistedReconnectSession( endpoint );
        return _session.connect( endpoint );
    }

    bool ClientGameSession::reconnect()
    {
        const bool reconnecting = _session.reconnect();
        if ( reconnecting ) {
            _connectionFailed = false;
            _connectionFailureReason.clear();
        }
        return reconnecting;
    }

    void ClientGameSession::dropConnectionForReconnect()
    {
        _session.dropConnection();
    }

    void ClientGameSession::shutdown()
    {
        clearPersistedReconnectSession();
        _session.shutdown();
        _joined = false;
        _hostShutdown = false;
        _connectionFailed = false;
        _connectionFailureReason.clear();
        _resumedOrderRequest = false;
        _playerSleeping = false;
        _cameraMovedAfterSleep = false;
        _worldSynced = false;
        _gameStarted = false;
        _localReady = false;
        _turnStatus = TurnStatusMessage{};
        _lastChangedAIHeroId = -1;
        _lastAppliedWorldState.clear();
        _pendingLiveMoves.clear();
        _deferredWorldStates.clear();
        _latestWorldStateMessage = WorldStateMessage{};
        _hasLatestWorldState = false;
        _resyncing = false;
        _lastStateHash = 0;
        _lastStateRevision = 0;
        _liveMoveAcks = 0;
        _submittedLocalLiveMoves = 0;
        _startedLocalLiveMoves = 0;
        _completedLocalLiveMoves = 0;
        _allyBattleStream.reset();
        _interactiveBattleSession.reset();
        _pendingInteractiveBattles.clear();
        _pendingInteractiveBattleTurns.clear();
        _interactiveBattleEvents.clear();
        _interactiveBattleIncoming = false;
        _interactiveBattleId = 0;
        _localBattleResults.clear();
        _currentBattleTrace = Battle::Trace{};
        _hasCurrentBattleTrace = false;
        _currentBattleInteractiveParticipant = false;
    }

    bool ClientGameSession::isJoined() const
    {
        return _joined;
    }

    bool ClientGameSession::isRejected() const
    {
        return _session.isRejected();
    }

    bool ClientGameSession::isHostShutdown() const
    {
        return _hostShutdown;
    }

    bool ClientGameSession::isConnectionFailed() const
    {
        return _connectionFailed;
    }

    const std::string & ClientGameSession::rejectionReason() const
    {
        return _session.rejectionReason();
    }

    const std::string & ClientGameSession::connectionFailureReason() const
    {
        return _connectionFailureReason;
    }

    ConnectionDiagnostics ClientGameSession::connectionDiagnostics() const
    {
        return _session.hostConnectionDiagnostics();
    }

    TransportServiceStatus ClientGameSession::serviceStatus() const
    {
        return _session.serviceStatus();
    }

    const Endpoint & ClientGameSession::lastEndpoint() const
    {
        return _session.lastEndpoint();
    }

    const std::string & ClientGameSession::playerName() const
    {
        return _session.playerName();
    }

    bool ClientGameSession::isSpectator() const
    {
        return _spectator;
    }

    const std::string & ClientGameSession::mapId() const
    {
        if ( _hasLobbyState && !_lobbyState.mapId.empty() ) {
            return _lobbyState.mapId;
        }
        return _session.mapId();
    }

    bool ClientGameSession::hasLobbyState() const
    {
        return _hasLobbyState;
    }

    const LobbyStateMessage & ClientGameSession::lobbyState() const
    {
        return _lobbyState;
    }

    PlayerColor ClientGameSession::activeAITurnColor() const
    {
        return _activeAITurnColor;
    }

    bool ClientGameSession::isWorldSynced() const
    {
        return _worldSynced;
    }

    bool ClientGameSession::isGameStarted() const
    {
        return _gameStarted;
    }

    bool ClientGameSession::isLocalReady() const
    {
        return _localReady;
    }

    const TurnStatusMessage & ClientGameSession::turnStatus() const
    {
        return _turnStatus;
    }

    int32_t ClientGameSession::lastChangedAIHeroId() const
    {
        return _lastChangedAIHeroId;
    }

    bool ClientGameSession::isPlayerSleeping() const
    {
        return _playerSleeping;
    }

    bool ClientGameSession::hasCameraMovedAfterSleep() const
    {
        return _cameraMovedAfterSleep;
    }

    bool ClientGameSession::shouldFollowCamera( const PlayerColor viewerColor, const PlayerColor moveColor ) const
    {
        if ( viewerColor != PlayerColor::NONE && moveColor == viewerColor ) {
            return true;
        }
        return _playerSleeping && !_cameraMovedAfterSleep;
    }

    void ClientGameSession::setPlayerSleeping( const bool sleeping )
    {
        _playerSleeping = sleeping;
    }

    void ClientGameSession::markCameraMovedAfterSleep()
    {
        if ( _playerSleeping ) {
            _cameraMovedAfterSleep = true;
        }
    }

    bool ClientGameSession::setLocalReady( const bool ready )
    {
        if ( !_joined || _spectator ) {
            return false;
        }

        const std::vector<uint8_t> payload{ static_cast<uint8_t>( ready ? 1 : 0 ) };
        if ( !_session.send( MessageType::LobbyReady, payload, Channel::Control, SendMode::ReliableOrdered ) ) {
            return false;
        }

        _localReady = ready;
        return true;
    }

    uint32_t ClientGameSession::worldStateUpdates() const
    {
        return _worldStateUpdates;
    }

    bool ClientGameSession::isResyncing() const
    {
        return _resyncing;
    }

    uint32_t ClientGameSession::stateHashMatchCount() const
    {
        return _stateHashMatches;
    }

    uint32_t ClientGameSession::stateHashMismatchCount() const
    {
        return _stateHashMismatches;
    }

    uint32_t ClientGameSession::stateResyncCompletedCount() const
    {
        return _stateResyncsCompleted;
    }

    uint64_t ClientGameSession::lastStateHash() const
    {
        return _lastStateHash;
    }

    uint64_t ClientGameSession::lastStateRevision() const
    {
        return _lastStateRevision;
    }

    uint32_t ClientGameSession::turnStarts() const
    {
        return _turnStarts;
    }

    PlayerColor ClientGameSession::localColor() const
    {
        return _localColor;
    }

    uint32_t ClientGameSession::playerSlot() const
    {
        return _playerSlot;
    }

    bool ClientGameSession::submitBattleSettings()
    {
        if ( !_joined || _spectator || _localColor == PlayerColor::NONE || _resyncing ) {
            return false;
        }

        const std::vector<uint8_t> settingsPayload{ static_cast<uint8_t>( Settings::Get().BattleAutoResolve() ? 1 : 0 ) };
        return _session.send( MessageType::BattleSettings, settingsPayload, Channel::Orders, SendMode::ReliableOrdered );
    }

    bool ClientGameSession::hasResumedOrderRequest() const
    {
        return _resumedOrderRequest;
    }

    void ClientGameSession::clearResumedOrderRequest()
    {
        _resumedOrderRequest = false;
    }

    void ClientGameSession::promoteResumedOrderRequest()
    {
        if ( _resumedOrderRequest ) {
            _resumedOrderRequest = false;
            ++_turnStarts;
        }
    }

    bool ClientGameSession::submitOrders( const TurnOrders & orders )
    {
        if ( !_joined || _spectator || _localColor == PlayerColor::NONE || _resyncing || orders.color != _localColor ) {
            return false;
        }

        const std::vector<uint8_t> payload = serializeTurnOrdersPayload( orders );
        if ( payload.empty() ) {
            return false;
        }

        if ( !submitBattleSettings() ) {
            return false;
        }
        _resumedOrderRequest = false;
        return _session.send( MessageType::TurnOrders, payload, Channel::Orders, SendMode::ReliableOrdered );
    }

    bool ClientGameSession::submitLiveMove( const TurnOrders & orders )
    {
        PlayerColor color = PlayerColor::NONE;
        std::vector<PlayerOrder> prefix;
        PlayerOrder moveOrder;
        if ( !_joined || _spectator || _localColor == PlayerColor::NONE || _resyncing || !splitLiveMoveOrders( orders, color, prefix, moveOrder )
             || color != _localColor ) {
            return false;
        }

        const std::vector<uint8_t> payload = serializeTurnOrdersPayload( orders );
        if ( payload.empty() ) {
            return false;
        }

        if ( !submitBattleSettings() ) {
            return false;
        }
        if ( !_session.send( MessageType::LiveMove, payload, Channel::Orders, SendMode::ReliableOrdered ) ) {
            return false;
        }
        ++_submittedLocalLiveMoves;
        return true;
    }

    bool ClientGameSession::submitLiveMove( const PlayerOrder & order )
    {
        if ( !_joined || _spectator || _localColor == PlayerColor::NONE || _resyncing || order.type != OrderType::MoveHero ) {
            return false;
        }

        TurnOrders orders;
        orders.color = _localColor;
        orders.orders.push_back( order );
        return submitLiveMove( orders );
    }

    bool ClientGameSession::submitLiveOrders( const TurnOrders & orders )
    {
        if ( !_joined || _spectator || _localColor == PlayerColor::NONE || _resyncing || orders.color != _localColor
             || !areSafeManagementOrders( orders.orders ) ) {
            return false;
        }

        const std::vector<uint8_t> payload = serializeTurnOrdersPayload( orders );
        if ( payload.empty() ) {
            return false;
        }

        if ( !submitBattleSettings() ) {
            return false;
        }
        return _session.send( MessageType::LiveOrders, payload, Channel::Orders, SendMode::ReliableOrdered );
    }

    bool ClientGameSession::hasPendingLocalLiveMove() const
    {
        return _submittedLocalLiveMoves > std::max( _startedLocalLiveMoves, _completedLocalLiveMoves );
    }

    uint32_t ClientGameSession::liveMoveAcks() const
    {
        return _liveMoveAcks;
    }

    bool ClientGameSession::takePendingLiveMove( TurnOrders & orders )
    {
        if ( _pendingLiveMoves.empty() ) {
            return false;
        }
        orders = std::move( _pendingLiveMoves.front() );
        _pendingLiveMoves.pop_front();
        return true;
    }

    bool ClientGameSession::takePendingInteractiveBattle( PendingInteractiveBattle & request )
    {
        if ( _pendingInteractiveBattles.empty() ) {
            return false;
        }
        request = std::move( _pendingInteractiveBattles.front() );
        _pendingInteractiveBattles.pop_front();
        return true;
    }

    bool ClientGameSession::takePendingInteractiveBattleTurn( PendingInteractiveBattleTurn & request )
    {
        if ( _pendingInteractiveBattleTurns.empty() ) {
            return false;
        }
        request = std::move( _pendingInteractiveBattleTurns.front() );
        _pendingInteractiveBattleTurns.pop_front();
        return true;
    }

    bool ClientGameSession::isInteractiveBattleActive() const
    {
        return _interactiveBattleSession != nullptr || !_pendingInteractiveBattles.empty() || _interactiveBattleIncoming;
    }

    ClientInteractiveBattleStatus ClientGameSession::processLocalInteractiveBattle()
    {
        if ( _interactiveBattleSession == nullptr ) {
            if ( _pendingInteractiveBattles.empty() ) {
                return _interactiveBattleIncoming ? ClientInteractiveBattleStatus::Active : ClientInteractiveBattleStatus::Inactive;
            }

            PendingInteractiveBattle request = std::move( _pendingInteractiveBattles.front() );
            _pendingInteractiveBattles.pop_front();

            Battle::Trace setupTrace;
            setupTrace.battleSeed = request.battleSeed;
            setupTrace.setup = request.setup;

            _interactiveBattleSession = std::make_unique<Battle::InteractiveSession>( !Game::isHeadlessMode() );
            _interactiveBattleId = request.battleId;
            if ( !_interactiveBattleSession->start( setupTrace ) ) {
                _interactiveBattleSession.reset();
                _interactiveBattleIncoming = false;
                _interactiveBattleId = 0;
                _interactiveBattleEvents.clear();
                _pendingInteractiveBattleTurns.clear();
                return ClientInteractiveBattleStatus::Inactive;
            }
        }

        while ( !_interactiveBattleEvents.empty() ) {
            Battle::TraceEvent event = std::move( _interactiveBattleEvents.front() );
            _interactiveBattleEvents.pop_front();

            if ( event.type == Battle::TraceEventType::Setup ) {
                continue;
            }
            if ( event.type == Battle::TraceEventType::Entry ) {
                if ( _interactiveBattleSession ) {
                    _interactiveBattleSession->feed( event.entry );
                }
                continue;
            }
            if ( event.type == Battle::TraceEventType::Result ) {
                if ( _interactiveBattleSession ) {
                    _interactiveBattleSession->showResult( event.result, true );
                    _interactiveBattleSession.reset();
                }
                _interactiveBattleId = 0;
                _interactiveBattleIncoming = false;
                _interactiveBattleEvents.clear();
                _pendingInteractiveBattleTurns.clear();
                return ClientInteractiveBattleStatus::Finished;
            }
        }

        if ( _interactiveBattleSession && !_pendingInteractiveBattleTurns.empty() ) {
            PendingInteractiveBattleTurn turn = std::move( _pendingInteractiveBattleTurns.front() );
            _pendingInteractiveBattleTurns.pop_front();
            if ( turn.battleId == _interactiveBattleId
                 && _interactiveBattleSession->prepareTurn( turn.turnNumber, turn.unitUid, turn.lastActiveUnitArmyColor ) ) {
                Battle::Actions actions;
                if ( _interactiveBattleSession->collectTurnActions( actions ) ) {
                    Battle::CommandBatch batch;
                    batch.turnNumber = turn.turnNumber;
                    batch.unitUid = turn.unitUid;
                    batch.commands.assign( actions.begin(), actions.end() );
                    submitBattleTurnResponse( turn.battleId, batch );
                }
            }
        }

        return _interactiveBattleSession ? ClientInteractiveBattleStatus::Active : ClientInteractiveBattleStatus::Inactive;
    }

    bool ClientGameSession::submitBattleTurnResponse( const uint32_t battleId, const Battle::CommandBatch & batch )
    {
        if ( !_joined || _spectator || _resyncing ) {
            return false;
        }
        BattleTurnResponse response;
        response.battleId = battleId;
        response.batch = batch;
        const std::vector<uint8_t> payload = serializeBattleTurnResponse( response );
        if ( payload.empty() ) {
            return false;
        }
        return _session.send( MessageType::BattleTurnResponse, payload, Channel::Battle, SendMode::ReliableOrdered );
    }

    bool ClientGameSession::takePendingResolutionDecision( PendingResolutionDecision & request )
    {
        if ( _pendingDecisionRequests.empty() ) {
            return false;
        }
        request = std::move( _pendingDecisionRequests.front() );
        _pendingDecisionRequests.pop_front();
        return true;
    }

    bool ClientGameSession::applyResolutionPromptWorldState( const std::vector<uint8_t> & payload )
    {
        if ( payload.empty() ) {
            return false;
        }
        const TurnOrders * const localOrders = activeOrderCollection();
        const bool preserveOrderPreview = ( localOrders != nullptr && localOrders->color == _localColor );
        return applyWorldStatePayload( payload, false, 0, 0, false, preserveOrderPreview );
    }

    bool ClientGameSession::submitResolutionDecision( const uint32_t requestId, const std::vector<DecisionOrder> & decisions )
    {
        if ( !_joined || _spectator || _resyncing ) {
            return false;
        }
        const std::vector<uint8_t> payload = serializeResolutionDecisionResponse( requestId, decisions );
        if ( payload.empty() ) {
            return false;
        }
        return _session.send( MessageType::DecisionResponse, payload, Channel::Control, SendMode::ReliableOrdered );
    }

    bool ClientGameSession::submitResolutionDecision( const uint32_t requestId, const int32_t result )
    {
        DecisionOrder decision;
        decision.type = DecisionType::ButtonChoice;
        decision.value = result;
        return submitResolutionDecision( requestId, std::vector<DecisionOrder>{ decision } );
    }

    bool ClientGameSession::submitInteractiveBattleResult( const uint32_t battleId, const std::vector<Battle::CommandBatch> & batches )
    {
        if ( !_joined || _spectator || _resyncing ) {
            return false;
        }
        const std::vector<uint8_t> payload = serializeInteractiveBattleResult( battleId, batches );
        if ( payload.empty() ) {
            return false;
        }
        return _session.send( MessageType::BattleInteractiveResult, payload, Channel::Battle, SendMode::ReliableOrdered );
    }

    bool ClientGameSession::submitInteractiveBattleEvent( const uint32_t battleId, const Battle::TraceEvent & event )
    {
        if ( !_joined || _spectator || _resyncing ) {
            return false;
        }
        const std::vector<uint8_t> payload = serializeRelayedBattleEvent( battleId, event );
        if ( payload.empty() ) {
            return false;
        }
        return _session.send( MessageType::BattleRelayedEvent, payload, Channel::Battle, SendMode::ReliableOrdered );
    }

    bool ClientGameSession::isWatchingAllyBattle() const
    {
        return _allyBattleStream != nullptr && _allyBattleStream->isActive() && !_allyBattleStream->hasResult();
    }

    bool ClientGameSession::closeFinishedAllyBattle()
    {
        if ( _allyBattleStream == nullptr || !_allyBattleStream->isActive() || !_allyBattleStream->hasResult() ) {
            return false;
        }
        _allyBattleStream.reset();
        return true;
    }

    bool ClientGameSession::applyWorldStatePayload( const std::vector<uint8_t> & payload, const bool reportHash, const uint64_t revision,
                                                    const uint64_t expectedHash, const bool fullResync, const bool preserveOrderPreview )
    {
        _lastChangedAIHeroId = -1;

        const LocalFocusState localFocus = _spectator ? LocalFocusState{} : captureLocalFocus( _localColor );

        std::map<int32_t, int32_t> aiHeroPositions;
        if ( _activeAITurnColor != PlayerColor::NONE ) {
            for ( const Heroes * hero : world.GetKingdom( _activeAITurnColor ).GetHeroes() ) {
                if ( hero != nullptr && hero->isActive() ) {
                    aiHeroPositions[hero->GetID()] = hero->GetIndex();
                }
            }
        }

        if ( !Game::DeserializeWorldState( payload, true ) ) {
            if ( reportHash ) {
                ++_stateHashMismatches;
                _resyncing = true;
                _lastStateRevision = revision;
                _lastStateHash = Game::HashAuthoritativeWorldState();
                sendStateHashReport();
            }
            return false;
        }

        for ( const auto & [heroId, previousIndex] : aiHeroPositions ) {
            const Heroes * hero = world.GetHeroes( heroId );
            if ( hero != nullptr && hero->isActive() && hero->GetIndex() != previousIndex ) {
                _lastChangedAIHeroId = heroId;
                break;
            }
        }

        if ( !_spectator && _joined && _localColor == PlayerColor::NONE ) {
            const std::vector<PlayerColor> hostHumanColors = PlayerColorsVector( Settings::Get().GetPlayers().GetColors( CONTROL_HUMAN ) );
            _localColor = colorForSlot( hostHumanColors, _playerSlot );
        }

        if ( !_spectator && _localColor != PlayerColor::NONE ) {
            Settings::Get().SetCurrentColor( _localColor );
            restoreLocalFocus( _localColor, localFocus );
        }

        _lastAppliedWorldState = payload;
        _worldSynced = true;
        ++_worldStateUpdates;

        if ( reportHash ) {
            _lastStateRevision = revision;
            _lastStateHash = Game::HashAuthoritativeWorldState();
            if ( _lastStateHash == expectedHash ) {
                ++_stateHashMatches;
                if ( _resyncing ) {
                    ++_stateResyncsCompleted;
                }
                _resyncing = false;
                (void)fullResync;
            }
            else {
                ++_stateHashMismatches;
                _resyncing = true;
            }
            sendStateHashReport();
        }

        if ( preserveOrderPreview ) {
            TurnOrders * const localOrders = activeOrderCollection();
            if ( localOrders != nullptr && localOrders->color == _localColor ) {
                Game::ReapplyCollectedOrderPreview( *localOrders );
            }
        }
        return true;
    }

    void ClientGameSession::applyWorldStateMessage( const WorldStateMessage & message )
    {
        if ( message.fullResync ) {
            _pendingLiveMoves.clear();
            _deferredWorldStates.clear();
        }
        const TurnOrders * const localOrders = activeOrderCollection();
        const bool preserveOrderPreview = ( localOrders != nullptr && localOrders->color == _localColor );
        applyWorldStatePayload( message.worldState, true, message.revision, message.stateHash, message.fullResync, preserveOrderPreview );
    }

    void ClientGameSession::sendStateHashReport()
    {
        if ( !_joined ) {
            return;
        }

        StateHashReport report;
        report.revision = _lastStateRevision;
        report.stateHash = _lastStateHash;
        report.day = world.CountDay();
        const std::vector<uint8_t> payload = serializeStateHashReport( report );
        if ( !payload.empty() ) {
            _session.send( MessageType::StateHashReport, payload, Channel::Control, SendMode::ReliableOrdered );
        }
    }

    const std::vector<uint8_t> & ClientGameSession::lastAppliedWorldState() const
    {
        return _lastAppliedWorldState;
    }

    bool ClientGameSession::hasRecoverableWorldState() const
    {
        return !_lastAppliedWorldState.empty();
    }

    bool ClientGameSession::restoreLastAuthoritativeWorldState()
    {
        if ( _lastAppliedWorldState.empty() ) {
            return false;
        }

        const LocalFocusState localFocus = _spectator ? LocalFocusState{} : captureLocalFocus( _localColor );
        if ( !Game::DeserializeWorldState( _lastAppliedWorldState, true ) ) {
            return false;
        }

        if ( !_spectator && _localColor != PlayerColor::NONE ) {
            Settings::Get().SetCurrentColor( _localColor );
            restoreLocalFocus( _localColor, localFocus );
        }
        return true;
    }

    bool ClientGameSession::applyNextDeferredWorldState()
    {
        if ( _deferredWorldStates.empty() ) {
            return false;
        }

        WorldStateMessage message = std::move( _deferredWorldStates.front() );
        _deferredWorldStates.pop_front();
        applyWorldStateMessage( message );
        return true;
    }

    void ClientGameSession::applyDeferredWorldStates()
    {
        if ( !_pendingLiveMoves.empty() ) {
            return;
        }

        while ( applyNextDeferredWorldState() ) {
        }
    }

    std::vector<TurnResolutionResult> ClientGameSession::takeResolutionResults()
    {
        std::vector<TurnResolutionResult> results;
        results.swap( _resolutionResults );
        return results;
    }

    std::vector<Battle::TraceEvent> ClientGameSession::takeBattleEvents()
    {
        std::vector<Battle::TraceEvent> events;
        events.swap( _battleEvents );
        return events;
    }

    std::vector<LocalBattleResult> ClientGameSession::takeLocalBattleResults()
    {
        std::vector<LocalBattleResult> results;
        results.swap( _localBattleResults );
        return results;
    }

    const BattleSpectatorStream * ClientGameSession::spectatorStream() const
    {
        return _spectatorStream.get();
    }

    void ClientGameSession::process()
    {
        _session.process();
        const std::vector<SessionEvent> events = _session.takeEvents();
        _hasLatestWorldState = false;
        _latestWorldStateMessage = WorldStateMessage{};
        for ( const SessionEvent & event : events ) {
            handleSessionEvent( event );
        }
        if ( _session.isRejected() ) {
            clearPersistedReconnectSession();
        }
        if ( _hasLatestWorldState ) {
            if ( !_latestWorldStateMessage.fullResync && !_pendingLiveMoves.empty() ) {
                _deferredWorldStates.push_back( std::move( _latestWorldStateMessage ) );
            }
            else {
                applyWorldStateMessage( _latestWorldStateMessage );
            }
            _hasLatestWorldState = false;
            _latestWorldStateMessage = WorldStateMessage{};
        }
    }

    void ClientGameSession::handleSessionEvent( const SessionEvent & event )
    {
        switch ( event.type ) {
        case SessionEventType::Joined: {
            _playerSlot = event.playerSlot;
            _spectator = event.spectator;
            _hostShutdown = false;
            _connectionFailed = false;
            _connectionFailureReason.clear();
            _resumedOrderRequest = false;
            _playerSleeping = false;
            _cameraMovedAfterSleep = false;
            _worldSynced = false;
            _turnStatus = TurnStatusMessage{};
            _activeAITurnColor = PlayerColor::NONE;
            _lastChangedAIHeroId = -1;
            _lastAppliedWorldState.clear();
            _pendingLiveMoves.clear();
            _deferredWorldStates.clear();
            _latestWorldStateMessage = WorldStateMessage{};
            _hasLatestWorldState = false;
            _resyncing = false;
            _lastStateHash = 0;
            _lastStateRevision = 0;
            _liveMoveAcks = 0;
            _submittedLocalLiveMoves = 0;
            _startedLocalLiveMoves = 0;
            _completedLocalLiveMoves = 0;
            _pendingDecisionRequests.clear();
            _allyBattleStream.reset();
            _currentBattleTrace = Battle::Trace{};
            _hasCurrentBattleTrace = false;
            _currentBattleInteractiveParticipant = false;
            if ( _spectatorStream ) {
                _spectatorStream->reset();
            }
            if ( _spectator ) {
                _localColor = PlayerColor::NONE;
                _joined = true;
            }
            else if ( _humanColors.empty() ) {
                // Join-without-map-selection flow: the authoritative human color
                // list arrives with the host's first world-state snapshot.
                _localColor = PlayerColor::NONE;
                _joined = true;
            }
            else {
                _localColor = colorForSlot( _humanColors, _playerSlot );
                _joined = ( _localColor != PlayerColor::NONE );
            }
            break;
        }
        case SessionEventType::Disconnected:
            _joined = false;
            _playerSleeping = false;
            _cameraMovedAfterSleep = false;
            _resumedOrderRequest = false;
            _worldSynced = false;
            _gameStarted = false;
            _localReady = false;
            _turnStatus = TurnStatusMessage{};
            _activeAITurnColor = PlayerColor::NONE;
            _lastChangedAIHeroId = -1;
            _pendingLiveMoves.clear();
            _deferredWorldStates.clear();
            _latestWorldStateMessage = WorldStateMessage{};
            _hasLatestWorldState = false;
            _resyncing = false;
            _lastStateHash = 0;
            _lastStateRevision = 0;
            _pendingDecisionRequests.clear();
            _allyBattleStream.reset();
            if ( _spectatorStream ) {
                _spectatorStream->reset();
            }
            _interactiveBattleSession.reset();
            _pendingInteractiveBattles.clear();
            _pendingInteractiveBattleTurns.clear();
            _interactiveBattleEvents.clear();
            _interactiveBattleIncoming = false;
            _interactiveBattleId = 0;
            _localBattleResults.clear();
            _currentBattleTrace = Battle::Trace{};
            _hasCurrentBattleTrace = false;
            _currentBattleInteractiveParticipant = false;
            if ( !_hostShutdown ) {
                _connectionFailed = true;
                _connectionFailureReason = event.text.empty() ? "Connection to host lost." : event.text;
            }
            break;
        case SessionEventType::ConnectionFailed:
            _joined = false;
            _hostShutdown = false;
            _connectionFailed = true;
            _connectionFailureReason = event.text.empty() ? "Connection failed." : event.text;
            _playerSleeping = false;
            _cameraMovedAfterSleep = false;
            _resumedOrderRequest = false;
            _worldSynced = false;
            _gameStarted = false;
            _localReady = false;
            _turnStatus = TurnStatusMessage{};
            _activeAITurnColor = PlayerColor::NONE;
            _lastChangedAIHeroId = -1;
            _pendingLiveMoves.clear();
            _deferredWorldStates.clear();
            _latestWorldStateMessage = WorldStateMessage{};
            _hasLatestWorldState = false;
            _resyncing = false;
            _lastStateHash = 0;
            _lastStateRevision = 0;
            _pendingDecisionRequests.clear();
            _allyBattleStream.reset();
            if ( _spectatorStream ) {
                _spectatorStream->reset();
            }
            _interactiveBattleSession.reset();
            _pendingInteractiveBattles.clear();
            _pendingInteractiveBattleTurns.clear();
            _interactiveBattleEvents.clear();
            _interactiveBattleIncoming = false;
            _interactiveBattleId = 0;
            _localBattleResults.clear();
            _currentBattleTrace = Battle::Trace{};
            _hasCurrentBattleTrace = false;
            _currentBattleInteractiveParticipant = false;
            break;
        case SessionEventType::HostShutdown:
            clearPersistedReconnectSession();
            _joined = false;
            _hostShutdown = true;
            _connectionFailed = false;
            _connectionFailureReason.clear();
            _resumedOrderRequest = false;
            _playerSleeping = false;
            _cameraMovedAfterSleep = false;
            _worldSynced = false;
            _gameStarted = false;
            _localReady = false;
            _turnStatus = TurnStatusMessage{};
            _lastChangedAIHeroId = -1;
            _pendingLiveMoves.clear();
            _deferredWorldStates.clear();
            _latestWorldStateMessage = WorldStateMessage{};
            _hasLatestWorldState = false;
            _resyncing = false;
            _allyBattleStream.reset();
            if ( _spectatorStream ) {
                _spectatorStream->reset();
            }
            _interactiveBattleSession.reset();
            _pendingInteractiveBattles.clear();
            _pendingInteractiveBattleTurns.clear();
            _interactiveBattleEvents.clear();
            _interactiveBattleIncoming = false;
            _interactiveBattleId = 0;
            _localBattleResults.clear();
            _currentBattleTrace = Battle::Trace{};
            _hasCurrentBattleTrace = false;
            _currentBattleInteractiveParticipant = false;
            break;
        case SessionEventType::MessageReceived: {
            if ( event.message.type == MessageType::WorldState ) {
                WorldStateMessage stateMessage;
                if ( deserializeWorldStateMessage( event.message.payload, stateMessage ) ) {
                    if ( !stateMessage.fullResync && !_pendingLiveMoves.empty() ) {
                        _deferredWorldStates.push_back( std::move( stateMessage ) );
                    }
                    else {
                        _latestWorldStateMessage = std::move( stateMessage );
                        _hasLatestWorldState = true;
                    }
                }
            }
            else if ( event.message.type == MessageType::LiveMoveStart ) {
                TurnOrders orders;
                if ( deserializeTurnOrdersPayload( event.message.payload, orders ) && orders.orders.size() == 1
                     && orders.orders.front().type == OrderType::MoveHero ) {
                    if ( orders.color == _localColor ) {
                        ++_startedLocalLiveMoves;
                    }
                    _pendingLiveMoves.push_back( std::move( orders ) );
                }
            }
            else if ( event.message.type == MessageType::LiveMoveAck ) {
                ++_liveMoveAcks;
                ++_completedLocalLiveMoves;
            }
            else if ( event.message.type == MessageType::LiveOrdersAck ) {
                uint32_t orderId = 0;
                if ( deserializeLiveOrderAck( event.message.payload, orderId ) ) {
                    TurnOrders * const collected = activeOrderCollection();
                    if ( collected != nullptr ) {
                        collected->orders.erase( std::remove_if( collected->orders.begin(), collected->orders.end(),
                                                                 [orderId]( const PlayerOrder & order ) { return order.clientOrderId == orderId; } ),
                                                 collected->orders.end() );
                    }
                }
            }
            else if ( event.message.type == MessageType::LobbyState ) {
                LobbyStateMessage state;
                if ( deserializeLobbyState( event.message.payload, state ) ) {
                    _lobbyState = std::move( state );
                    _hasLobbyState = true;
                    applyLobbyConfiguration( _lobbyState );
                    if ( !_spectator && _joined ) {
                        PlayerColor assignedColor = PlayerColor::NONE;
                        bool assignedReady = false;
                        for ( const LobbySlotInfo & slot : _lobbyState.slots ) {
                            if ( slot.playerSlot == static_cast<int32_t>( _playerSlot ) && slot.color != 0 ) {
                                assignedColor = static_cast<PlayerColor>( slot.color );
                                assignedReady = slot.ready;
                                break;
                            }
                        }
                        _localColor = assignedColor;
                        _localReady = assignedReady;
                    }
                }
            }
            else if ( event.message.type == MessageType::LobbyStart ) {
                _gameStarted = true;
                _resumedOrderRequest = false;
                persistReconnectSession();
                submitBattleSettings();
            }
            else if ( event.message.type == MessageType::GameResume ) {
                if ( event.message.payload.size() == 1 && event.message.payload.front() <= 1 ) {
                    _gameStarted = true;
                    _resumedOrderRequest = ( event.message.payload.front() != 0 );
                    persistReconnectSession();
                }
            }
            else if ( event.message.type == MessageType::DecisionRequest ) {
                ResolutionDecisionRequest decoded;
                if ( deserializeResolutionDecisionRequest( event.message.payload, decoded ) ) {
                    PendingResolutionDecision request;
                    request.requestId = decoded.requestId;
                    request.prompt = std::move( decoded.prompt );
                    request.worldState = std::move( decoded.worldState );
                    _pendingDecisionRequests.push_back( std::move( request ) );
                }
            }
            else if ( event.message.type == MessageType::BattleInteractiveStart ) {
                PendingInteractiveBattle request;
                if ( deserializeInteractiveBattleStart( event.message.payload, request.battleId, request.battleSeed, request.setup ) ) {
                    request.ownerColor = _localColor;
                    _currentBattleInteractiveParticipant = true;
                    _interactiveBattleSession.reset();
                    _pendingInteractiveBattles.clear();
                    _pendingInteractiveBattleTurns.clear();
                    _interactiveBattleEvents.clear();
                    _interactiveBattleIncoming = true;
                    _interactiveBattleId = request.battleId;
                    _pendingInteractiveBattles.push_back( std::move( request ) );
                }
            }
            else if ( event.message.type == MessageType::BattleTurnRequest ) {
                BattleTurnRequest decoded;
                if ( deserializeBattleTurnRequest( event.message.payload, decoded ) ) {
                    PendingInteractiveBattleTurn turn;
                    turn.battleId = decoded.battleId;
                    turn.turnNumber = decoded.turnNumber;
                    turn.unitUid = decoded.unitUid;
                    turn.lastActiveUnitArmyColor = decoded.lastActiveUnitArmyColor;
                    _pendingInteractiveBattleTurns.push_back( std::move( turn ) );
                }
            }
            else if ( event.message.type == MessageType::TurnStatus ) {
                TurnStatusMessage status;
                if ( deserializeTurnStatus( event.message.payload, status ) ) {
                    _turnStatus = std::move( status );
                }
            }
            else if ( event.message.type == MessageType::AITurnStart ) {
                if ( event.message.payload.size() == 1 && Color::Count( static_cast<PlayerColorsSet>( event.message.payload.front() ) ) == 1 ) {
                    _activeAITurnColor = static_cast<PlayerColor>( event.message.payload.front() );
                    _lastChangedAIHeroId = -1;
                }
            }
            else if ( event.message.type == MessageType::AITurnEnd ) {
                _activeAITurnColor = PlayerColor::NONE;
                _lastChangedAIHeroId = -1;
                _turnStatus = TurnStatusMessage{};
            }
            else if ( event.message.type == MessageType::TurnStart ) {
                _activeAITurnColor = PlayerColor::NONE;
                _lastChangedAIHeroId = -1;
                _playerSleeping = false;
                _cameraMovedAfterSleep = false;
                _resumedOrderRequest = false;
                ++_turnStarts;
                submitBattleSettings();
            }
            else if ( event.message.type == MessageType::ResolutionResult ) {
                TurnResolutionResult result;
                if ( deserializeResolutionResultPayload( event.message.payload, result ) ) {
                    _resolutionResults.push_back( std::move( result ) );
                }
            }
            else if ( event.message.type == MessageType::BattleView ) {
                BattleViewMessage view;
                if ( deserializeBattleView( event.message.payload, view ) ) {
                    _allyBattleStream.reset();
                    _currentBattleTrace = Battle::Trace{};
                    _hasCurrentBattleTrace = false;
                    _currentBattleInteractiveParticipant = false;
                    if ( view.interactive ) {
                        bool watch = false;
                        if ( _spectator ) {
                            watch = true;
                        }
                        else if ( _joined && _localColor != PlayerColor::NONE ) {
                            const PlayerColor attackerColor = static_cast<PlayerColor>( view.attackerColor );
                            const PlayerColor defenderColor = static_cast<PlayerColor>( view.defenderColor );
                            if ( _localColor != attackerColor && _localColor != defenderColor ) {
                                const PlayerColorsSet friends = Players::GetPlayerFriends( _localColor );
                                watch = ( friends & static_cast<PlayerColorsSet>( view.attackerColor ) ) != 0
                                        || ( friends & static_cast<PlayerColorsSet>( view.defenderColor ) ) != 0;
                            }
                        }
                        if ( watch && ( !_spectator || _spectatorStream != nullptr ) ) {
                            _allyBattleStream = std::make_unique<BattleSpectatorStream>( !Game::isHeadlessMode() );
                        }
                    }
                }
            }
            else if ( event.message.type == MessageType::BattleEvent ) {
                Battle::TraceEvent battleEvent;
                if ( deserializeBattleEventPayload( event.message.payload, battleEvent ) ) {
                    if ( battleEvent.type == Battle::TraceEventType::Setup ) {
                        _currentBattleTrace = Battle::Trace{};
                        _currentBattleTrace.battleSeed = battleEvent.battleSeed;
                        _currentBattleTrace.setup = battleEvent.setup;
                        _hasCurrentBattleTrace = true;
                    }
                    else if ( battleEvent.type == Battle::TraceEventType::Entry && _hasCurrentBattleTrace ) {
                        _currentBattleTrace.entries.push_back( battleEvent.entry );
                    }
                    else if ( battleEvent.type == Battle::TraceEventType::Result && _hasCurrentBattleTrace ) {
                        const bool localParticipant
                            = !_spectator && _localColor != PlayerColor::NONE
                              && ( _currentBattleTrace.setup.attackerColor == _localColor || _currentBattleTrace.setup.defenderColor == _localColor );
                        if ( localParticipant && !_currentBattleInteractiveParticipant ) {
                            LocalBattleResult localResult;
                            localResult.trace = std::move( _currentBattleTrace );
                            localResult.result = battleEvent.result;
                            _localBattleResults.push_back( std::move( localResult ) );
                        }
                        _currentBattleTrace = Battle::Trace{};
                        _hasCurrentBattleTrace = false;
                    }

                    if ( _spectatorStream ) {
                        _spectatorStream->feed( battleEvent );
                    }
                    if ( _allyBattleStream ) {
                        _allyBattleStream->feed( battleEvent );
                    }
                    if ( _interactiveBattleIncoming ) {
                        _interactiveBattleEvents.push_back( battleEvent );
                    }
                    _battleEvents.push_back( std::move( battleEvent ) );
                }
            }
            break;
        }
        default:
            break;
        }
    }
}
