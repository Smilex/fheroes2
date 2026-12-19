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

#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <map>
#include <string>
#include <vector>

#include "battle.h"
#include "color.h"
#include "game_network.h"
#include "game_turn_orders.h"
#include "session.h"
#include "spectator_stream.h"
#include "transport.h"

namespace Network
{
    struct JoinedPlayerInfo
    {
        PeerId peer{ INVALID_PEER_ID };
        std::string name;
        uint32_t slot{ 0 };
        PlayerColor color{ PlayerColor::NONE };
        bool spectator{ false };
    };

    // Host-authoritative gameplay coordinator built on HostSession and the
    // existing turn-order / world-state / battle-trace serialization.
    // The host is assumed to control the first human color; joined clients are
    // assigned subsequent human colors by their session player slots.
    class HostGameSession final
    {
    public:
        HostGameSession( Transport & transport, std::string mapId, std::vector<PlayerColor> humanColors );
        ~HostGameSession();

        HostGameSession( const HostGameSession & ) = delete;
        HostGameSession & operator=( const HostGameSession & ) = delete;

        bool start( const Endpoint & endpoint );
        void shutdown();
        void process();

        PlayerColor localColor() const;
        std::vector<PlayerColor> humanColors() const;
        // Updates the host-authoritative human color/slot assignment before
        // remote players join. Returns false if a remote player is already
        // assigned or the new assignment is empty.
        bool configureHumanColors( std::vector<PlayerColor> humanColors );
        std::vector<PeerId> joinedPeers() const;
        std::vector<PeerId> spectatorPeers() const;
        std::vector<JoinedPlayerInfo> joinedPlayerInfo() const;
        bool allPlayersJoined() const;

        bool syncWorldState();
        bool syncWorldStateIfChanged();
        bool broadcastLobbyState( const LobbyStateMessage & state );
        bool broadcastAITurnStart( PlayerColor color );
        bool broadcastAITurnEnd();
        bool requestOrders();
        void beginTurn();
        bool submitLocalOrders( const TurnOrders & orders );
        bool allOrdersReady() const;
        std::vector<PlayerColor> missingOrderColors() const;

        bool resolveTurn( std::vector<TurnResolutionResult> & results, bool interactive = false, bool broadcastFinalState = true );

        // Applies a host-authoritative cheat immediately and keeps it applied
        // across the pre-turn snapshot restore done for turn resolution.
        bool applyCheat( Game::NetworkCheat cheat );

        // Queues a move action to be resolved on the authoritative world in
        // order, one at a time. Host-local moves and remote LiveMove requests
        // share the same queue so players wait for each other's movement.
        using LiveMoveAnimator = std::function<void( PlayerColor, const PlayerOrder & )>;
        bool submitLocalLiveMove( const PlayerOrder & order );
        bool processPendingLiveMove( const LiveMoveAnimator & animator = LiveMoveAnimator() );

        const Battle::TraceObserver & battleObserver() const;

    private:
        bool broadcastWorldState();
        bool broadcastLiveMoveStart( PlayerColor color, const PlayerOrder & order );
        bool broadcastBattleEvent( const Battle::TraceEvent & event );
        void handleSessionEvent( const SessionEvent & event );

        std::vector<PlayerColor> _humanColors;
        HostSession _session;
        PlayerColor _localColor{ PlayerColor::NONE };
        std::map<PeerId, PlayerColor> _peerColors;
        std::map<PeerId, JoinedPlayerInfo> _joinedPlayerInfo;
        std::vector<PeerId> _spectatorPeers;
        std::map<PlayerColor, TurnOrders> _remoteOrders;
        TurnOrders _localOrders;
        bool _hasLocalOrders{ false };
        std::vector<uint8_t> _turnStartState;
        uint64_t _lastWorldStateHash{ 0 };
        uint64_t _battleSeed{ 0 };
        std::vector<Game::NetworkCheat> _activeCheats;
        struct PendingLiveMove
        {
            PlayerColor color{ PlayerColor::NONE };
            PlayerOrder order;
        };
        std::deque<PendingLiveMove> _pendingLiveMoves;
        Battle::TraceObserver _battleObserver;
    };

    // Client-side gameplay coordinator: joins a host session, receives world
    // state snapshots, resolution results and live battle trace events, and
    // sends the local player's TurnOrders.
    class ClientGameSession final
    {
    public:
        ClientGameSession( Transport & transport, std::string mapId, std::string playerName, std::vector<PlayerColor> humanColors,
                           bool enableSpectatorPlayback = false, bool showSpectatorInterface = false, bool spectator = false );
        ~ClientGameSession();

        ClientGameSession( const ClientGameSession & ) = delete;
        ClientGameSession & operator=( const ClientGameSession & ) = delete;

        bool connect( const Endpoint & endpoint );
        void shutdown();
        void process();

        bool isJoined() const;
        bool isRejected() const;
        const std::string & rejectionReason() const;
        bool isSpectator() const;
        const std::string & mapId() const;
        bool hasLobbyState() const;
        const LobbyStateMessage & lobbyState() const;
        PlayerColor activeAITurnColor() const;
        bool isWorldSynced() const;
        uint32_t worldStateUpdates() const;
        uint32_t turnStarts() const;
        PlayerColor localColor() const;
        uint32_t playerSlot() const;

        bool submitOrders( const TurnOrders & orders );
        bool submitLiveMove( const PlayerOrder & order );
        bool takePendingLiveMove( TurnOrders & orders );
        bool applyNextDeferredWorldState();
        void applyDeferredWorldStates();

        std::vector<TurnResolutionResult> takeResolutionResults();
        std::vector<Battle::TraceEvent> takeBattleEvents();

        const BattleSpectatorStream * spectatorStream() const;

    private:
        void handleSessionEvent( const SessionEvent & event );
        bool applyWorldStatePayload( const std::vector<uint8_t> & payload );

        ClientSession _session;
        std::vector<PlayerColor> _humanColors;
        PlayerColor _localColor{ PlayerColor::NONE };
        uint32_t _playerSlot{ 0 };
        bool _hasLobbyState{ false };
        LobbyStateMessage _lobbyState;
        PlayerColor _activeAITurnColor{ PlayerColor::NONE };
        bool _spectator{ false };
        bool _joined{ false };
        bool _worldSynced{ false };
        uint32_t _worldStateUpdates{ 0 };
        uint32_t _turnStarts{ 0 };
        std::vector<TurnResolutionResult> _resolutionResults;
        std::vector<Battle::TraceEvent> _battleEvents;
        std::deque<TurnOrders> _pendingLiveMoves;
        std::deque<std::vector<uint8_t>> _deferredWorldStates;
        std::vector<uint8_t> _latestWorldStatePayload;
        bool _hasLatestWorldState{ false };
        std::unique_ptr<BattleSpectatorStream> _spectatorStream;
    };
}
