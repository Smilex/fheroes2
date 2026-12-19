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
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "color.h"
#include "game.h"
#include "game_io.h"
#include "game_messages.h"
#include "heroes.h"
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

        uint64_t hashStateBytes( const std::vector<uint8_t> & state )
        {
            uint64_t hash = 14695981039346656037ULL;
            for ( const uint8_t byte : state ) {
                hash ^= byte;
                hash *= 1099511628211ULL;
            }
            return hash;
        }
    }

    HostGameSession::HostGameSession( Transport & transport, std::string mapId, std::vector<PlayerColor> humanColors )
        : _humanColors( normalizedHumanColors( std::move( humanColors ) ) )
        , _session( transport, std::move( mapId ), 1, _humanColors.empty() ? static_cast<uint32_t>( maxNumOfPlayers ) : static_cast<uint32_t>( _humanColors.size() ) )
    {
        _localColor = _humanColors.empty() ? PlayerColor::NONE : _humanColors.front();

        _battleObserver.onSetup = [this]( const uint64_t seed, const Battle::Setup & setup ) {
            _battleSeed = seed;
            Battle::TraceEvent event;
            event.type = Battle::TraceEventType::Setup;
            event.battleSeed = seed;
            event.setup = setup;
            broadcastBattleEvent( event );
        };
        _battleObserver.onEntry = [this]( const Battle::TraceEntry & entry ) {
            Battle::TraceEvent event;
            event.type = Battle::TraceEventType::Entry;
            event.battleSeed = _battleSeed;
            event.entry = entry;
            broadcastBattleEvent( event );
        };
        _battleObserver.onResult = [this]( const Battle::Result & result ) {
            Battle::TraceEvent event;
            event.type = Battle::TraceEventType::Result;
            event.battleSeed = _battleSeed;
            event.result = result;
            broadcastBattleEvent( event );
        };
    }

    HostGameSession::~HostGameSession() = default;

    bool HostGameSession::start( const Endpoint & endpoint )
    {
        return _session.start( endpoint );
    }

    void HostGameSession::shutdown()
    {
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

        for ( const auto & [peer, info] : _joinedPlayerInfo ) {
            if ( !info.spectator && info.slot >= humanColors.size() ) {
                return false;
            }
        }

        _humanColors = std::move( humanColors );
        _localColor = _humanColors.front();
        _session.setMaxPlayers( static_cast<uint32_t>( _humanColors.size() ) );

        // Reassign already-connected peer colors according to their fixed
        // player slot numbers. This allows map or slot changes inside the lobby
        // while clients are connected.
        for ( auto & [peer, info] : _joinedPlayerInfo ) {
            if ( info.spectator ) {
                continue;
            }
            info.color = colorForSlot( _humanColors, info.slot );
            if ( info.color != PlayerColor::NONE ) {
                _peerColors[peer] = info.color;
            }
        }
        return true;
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
        if ( _humanColors.empty() ) {
            return false;
        }

        for ( size_t i = 1; i < _humanColors.size(); ++i ) {
            bool found = false;
            for ( const auto & entry : _peerColors ) {
                if ( entry.second == _humanColors[i] ) {
                    found = true;
                    break;
                }
            }
            if ( !found ) {
                return false;
            }
        }
        return true;
    }

    bool HostGameSession::broadcastWorldState()
    {
        const std::vector<uint8_t> state = Game::SerializeWorldState();
        if ( state.empty() ) {
            return false;
        }
        if ( !_session.broadcast( MessageType::WorldState, state, Channel::Control, SendMode::ReliableOrdered ) ) {
            return false;
        }
        _lastWorldStateHash = hashStateBytes( state );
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
        return _session.broadcast( MessageType::LiveMoveStart, payload, Channel::Orders, SendMode::ReliableOrdered );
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
        const uint64_t stateHash = hashStateBytes( state );
        if ( stateHash == _lastWorldStateHash ) {
            return true;
        }
        if ( !_session.broadcast( MessageType::WorldState, state, Channel::Control, SendMode::ReliableOrdered ) ) {
            return false;
        }
        _lastWorldStateHash = stateHash;
        return true;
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

    bool HostGameSession::requestOrders()
    {
        return _session.broadcast( MessageType::TurnStart, {}, Channel::Orders, SendMode::ReliableOrdered );
    }

    bool HostGameSession::broadcastBattleEvent( const Battle::TraceEvent & event )
    {
        const std::vector<uint8_t> payload = serializeBattleEventPayload( event );
        if ( payload.empty() ) {
            return false;
        }
        return _session.broadcast( MessageType::BattleEvent, payload, Channel::Spectator, SendMode::ReliableOrdered );
    }

    void HostGameSession::process()
    {
        _session.process();
        const std::vector<SessionEvent> events = _session.takeEvents();
        for ( const SessionEvent & event : events ) {
            handleSessionEvent( event );
        }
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

            if ( event.spectator ) {
                if ( std::find( _spectatorPeers.begin(), _spectatorPeers.end(), event.peer ) == _spectatorPeers.end() ) {
                    _spectatorPeers.push_back( event.peer );
                }
            }
            else {
                info.color = colorForSlot( _humanColors, event.playerSlot );
                if ( info.color != PlayerColor::NONE ) {
                    _peerColors[event.peer] = info.color;
                }
            }

            _joinedPlayerInfo[event.peer] = std::move( info );
            break;
        }
        case SessionEventType::Disconnected: {
            _spectatorPeers.erase( std::remove( _spectatorPeers.begin(), _spectatorPeers.end(), event.peer ), _spectatorPeers.end() );
            _joinedPlayerInfo.erase( event.peer );
            const auto iter = _peerColors.find( event.peer );
            if ( iter != _peerColors.end() ) {
                _remoteOrders.erase( iter->second );
                _peerColors.erase( iter );
            }
            break;
        }
        case SessionEventType::MessageReceived: {
            const auto colorIter = _peerColors.find( event.peer );
            if ( colorIter == _peerColors.end() ) {
                break;
            }
            if ( event.message.type == MessageType::TurnOrders ) {
                TurnOrders orders;
                if ( deserializeTurnOrdersPayload( event.message.payload, orders ) && orders.color == colorIter->second ) {
                    _remoteOrders[colorIter->second] = std::move( orders );
                }
            }
            else if ( event.message.type == MessageType::LiveMove ) {
                TurnOrders orders;
                if ( deserializeTurnOrdersPayload( event.message.payload, orders ) && orders.color == colorIter->second && orders.orders.size() == 1
                     && orders.orders.front().type == OrderType::MoveHero ) {
                    PendingLiveMove pending;
                    pending.color = orders.color;
                    pending.order = std::move( orders.orders.front() );
                    _pendingLiveMoves.push_back( std::move( pending ) );
                }
            }
            break;
        }
        default:
            break;
        }
    }

    void HostGameSession::beginTurn()
    {
        _turnStartState = Game::SerializeWorldState();
        _localOrders.clear();
        _hasLocalOrders = false;
        _remoteOrders.clear();
    }

    bool HostGameSession::submitLocalOrders( const TurnOrders & orders )
    {
        if ( _localColor == PlayerColor::NONE || orders.color != _localColor ) {
            return false;
        }
        _localOrders = orders;
        _hasLocalOrders = true;
        return true;
    }

    std::vector<PlayerColor> HostGameSession::missingOrderColors() const
    {
        std::vector<PlayerColor> missing;
        for ( const PlayerColor color : _humanColors ) {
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

    bool HostGameSession::submitLocalLiveMove( const PlayerOrder & order )
    {
        if ( _localColor == PlayerColor::NONE || order.type != OrderType::MoveHero ) {
            return false;
        }

        PendingLiveMove pending;
        pending.color = _localColor;
        pending.order = order;
        _pendingLiveMoves.push_back( std::move( pending ) );
        return true;
    }

    bool HostGameSession::processPendingLiveMove( const LiveMoveAnimator & animator )
    {
        if ( _pendingLiveMoves.empty() ) {
            return false;
        }

        const PendingLiveMove action = std::move( _pendingLiveMoves.front() );
        _pendingLiveMoves.pop_front();

        const bool previousHeadless = Game::isHeadlessMode();
        const bool previousAutoResolve = Settings::Get().BattleAutoResolve();
        struct LiveResolutionModeGuard
        {
            bool headless;
            bool autoResolve;

            ~LiveResolutionModeGuard()
            {
                Game::setHeadlessMode( headless );
                Settings::Get().setBattleAutoResolve( autoResolve );
            }
        };

        const LiveResolutionModeGuard resolutionModeGuard{ previousHeadless, previousAutoResolve };
        Game::setHeadlessMode( true );
        Settings::Get().setBattleAutoResolve( true );

        if ( !_turnStartState.empty() && !Game::DeserializeWorldState( _turnStartState ) ) {
            return false;
        }

        for ( const Game::NetworkCheat cheat : _activeCheats ) {
            if ( !Game::applyNetworkCheat( cheat, _humanColors ) ) {
                return false;
            }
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
                animator( action.color, action.order );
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

        return broadcastWorldState();
    }

    bool HostGameSession::resolveTurn( std::vector<TurnResolutionResult> & results, const bool interactive, const bool broadcastFinalState )
    {
        if ( !allOrdersReady() ) {
            return false;
        }

        if ( !_turnStartState.empty() && !Game::DeserializeWorldState( _turnStartState ) ) {
            return false;
        }

        // Re-apply host cheats that were activated after beginTurn() took the
        // pre-turn snapshot, so resolution and the broadcast snapshot preserve them.
        for ( const Game::NetworkCheat cheat : _activeCheats ) {
            if ( !Game::applyNetworkCheat( cheat, _humanColors ) ) {
                return false;
            }
        }

        results.clear();
        results.reserve( _humanColors.size() );

        // Authoritative host resolution must not open local battle or decision
        // interfaces for remote players. Preserve the local UI settings while
        // forcing deterministic headless resolution of every submitted order.
        const bool previousHeadless = Game::isHeadlessMode();
        const bool previousAutoResolve = Settings::Get().BattleAutoResolve();
        struct ResolutionModeGuard
        {
            bool headless;
            bool autoResolve;

            ~ResolutionModeGuard()
            {
                Game::setHeadlessMode( headless );
                Settings::Get().setBattleAutoResolve( autoResolve );
            }
        };

        const ResolutionModeGuard resolutionModeGuard{ previousHeadless, previousAutoResolve };
        Game::setHeadlessMode( true );
        Settings::Get().setBattleAutoResolve( true );

        for ( const PlayerColor color : _humanColors ) {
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
            const BattleTraceObserverScope observerScope( &_battleObserver );
            const fheroes2::GameMode mode = Game::ResolveTurnOrders( *orders, result, interactive );
            if ( mode != fheroes2::GameMode::CANCEL ) {
                return false;
            }

            const std::vector<uint8_t> payload = serializeResolutionResultPayload( result );
            if ( payload.empty() || !_session.broadcast( MessageType::ResolutionResult, payload, Channel::Orders, SendMode::ReliableOrdered ) ) {
                return false;
            }

            results.push_back( std::move( result ) );
        }

        return broadcastFinalState ? broadcastWorldState() : true;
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

    ClientGameSession::~ClientGameSession() = default;

    bool ClientGameSession::connect( const Endpoint & endpoint )
    {
        return _session.connect( endpoint );
    }

    void ClientGameSession::shutdown()
    {
        _session.shutdown();
        _joined = false;
        _worldSynced = false;
    }

    bool ClientGameSession::isJoined() const
    {
        return _joined;
    }

    bool ClientGameSession::isRejected() const
    {
        return _session.isRejected();
    }

    const std::string & ClientGameSession::rejectionReason() const
    {
        return _session.rejectionReason();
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

    uint32_t ClientGameSession::worldStateUpdates() const
    {
        return _worldStateUpdates;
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

    bool ClientGameSession::submitOrders( const TurnOrders & orders )
    {
        if ( !_joined || _spectator || _localColor == PlayerColor::NONE || orders.color != _localColor ) {
            return false;
        }

        const std::vector<uint8_t> payload = serializeTurnOrdersPayload( orders );
        if ( payload.empty() ) {
            return false;
        }
        return _session.send( MessageType::TurnOrders, payload, Channel::Orders, SendMode::ReliableOrdered );
    }

    bool ClientGameSession::submitLiveMove( const PlayerOrder & order )
    {
        if ( !_joined || _spectator || _localColor == PlayerColor::NONE || order.type != OrderType::MoveHero ) {
            return false;
        }

        TurnOrders orders;
        orders.color = _localColor;
        orders.orders.push_back( order );
        const std::vector<uint8_t> payload = serializeTurnOrdersPayload( orders );
        if ( payload.empty() ) {
            return false;
        }
        return _session.send( MessageType::LiveMove, payload, Channel::Orders, SendMode::ReliableOrdered );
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

    bool ClientGameSession::applyWorldStatePayload( const std::vector<uint8_t> & payload )
    {
        if ( !Game::DeserializeWorldState( payload ) ) {
            return false;
        }

        if ( !_spectator && _joined && _localColor == PlayerColor::NONE ) {
            const std::vector<PlayerColor> hostHumanColors = PlayerColorsVector( Settings::Get().GetPlayers().GetColors( CONTROL_HUMAN ) );
            _localColor = colorForSlot( hostHumanColors, _playerSlot );
        }
        _worldSynced = true;
        ++_worldStateUpdates;
        return true;
    }

    bool ClientGameSession::applyNextDeferredWorldState()
    {
        if ( _deferredWorldStates.empty() ) {
            return false;
        }

        std::vector<uint8_t> payload = std::move( _deferredWorldStates.front() );
        _deferredWorldStates.pop_front();
        return applyWorldStatePayload( payload );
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

    const BattleSpectatorStream * ClientGameSession::spectatorStream() const
    {
        return _spectatorStream.get();
    }

    void ClientGameSession::process()
    {
        _session.process();
        const std::vector<SessionEvent> events = _session.takeEvents();
        _hasLatestWorldState = false;
        _latestWorldStatePayload.clear();
        for ( const SessionEvent & event : events ) {
            handleSessionEvent( event );
        }
        if ( _hasLatestWorldState ) {
            if ( !_pendingLiveMoves.empty() ) {
                _deferredWorldStates.push_back( std::move( _latestWorldStatePayload ) );
            }
            else {
                applyWorldStatePayload( _latestWorldStatePayload );
            }
            _hasLatestWorldState = false;
            _latestWorldStatePayload.clear();
        }
    }

    void ClientGameSession::handleSessionEvent( const SessionEvent & event )
    {
        switch ( event.type ) {
        case SessionEventType::Joined: {
            _playerSlot = event.playerSlot;
            _spectator = event.spectator;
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
            _worldSynced = false;
            break;
        case SessionEventType::MessageReceived: {
            if ( event.message.type == MessageType::WorldState ) {
                if ( !_pendingLiveMoves.empty() ) {
                    _deferredWorldStates.push_back( event.message.payload );
                }
                else {
                    _latestWorldStatePayload = event.message.payload;
                    _hasLatestWorldState = true;
                }
            }
            else if ( event.message.type == MessageType::LiveMoveStart ) {
                TurnOrders orders;
                if ( deserializeTurnOrdersPayload( event.message.payload, orders ) && orders.orders.size() == 1
                     && orders.orders.front().type == OrderType::MoveHero ) {
                    _pendingLiveMoves.push_back( std::move( orders ) );
                }
            }
            else if ( event.message.type == MessageType::LobbyState ) {
                LobbyStateMessage state;
                if ( deserializeLobbyState( event.message.payload, state ) ) {
                    _lobbyState = std::move( state );
                    _hasLobbyState = true;
                    if ( !_spectator && _joined ) {
                        PlayerColor assignedColor = PlayerColor::NONE;
                        for ( const LobbySlotInfo & slot : _lobbyState.slots ) {
                            if ( slot.playerSlot == static_cast<int32_t>( _playerSlot ) && slot.color != 0 ) {
                                assignedColor = static_cast<PlayerColor>( slot.color );
                                break;
                            }
                        }
                        _localColor = assignedColor;
                    }
                }
            }
            else if ( event.message.type == MessageType::AITurnStart ) {
                if ( event.message.payload.size() == 1 && Color::Count( static_cast<PlayerColorsSet>( event.message.payload.front() ) ) == 1 ) {
                    _activeAITurnColor = static_cast<PlayerColor>( event.message.payload.front() );
                }
            }
            else if ( event.message.type == MessageType::AITurnEnd ) {
                _activeAITurnColor = PlayerColor::NONE;
            }
            else if ( event.message.type == MessageType::TurnStart ) {
                _activeAITurnColor = PlayerColor::NONE;
                ++_turnStarts;
            }
            else if ( event.message.type == MessageType::ResolutionResult ) {
                TurnResolutionResult result;
                if ( deserializeResolutionResultPayload( event.message.payload, result ) ) {
                    _resolutionResults.push_back( std::move( result ) );
                }
            }
            else if ( event.message.type == MessageType::BattleEvent ) {
                Battle::TraceEvent battleEvent;
                if ( deserializeBattleEventPayload( event.message.payload, battleEvent ) ) {
                    if ( _spectatorStream ) {
                        _spectatorStream->feed( battleEvent );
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
