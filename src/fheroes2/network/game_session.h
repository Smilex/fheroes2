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
#include <set>
#include <optional>
#include <string>
#include <vector>

#include "battle.h"
#include "color.h"
#include "game_messages.h"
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
        bool ready{ false };
        bool autoResolveBattles{ true };
    };

    struct PendingInteractiveBattle
    {
        uint32_t battleId{ 0 };
        uint64_t battleSeed{ 0 };
        Battle::Setup setup;
        PlayerColor ownerColor{ PlayerColor::NONE };
    };

    struct PendingInteractiveBattleTurn
    {
        uint32_t battleId{ 0 };
        uint32_t turnNumber{ 0 };
        uint32_t unitUid{ 0 };
        PlayerColor lastActiveUnitArmyColor{ PlayerColor::NONE };
    };

    enum class ClientInteractiveBattleStatus : uint8_t
    {
        Inactive,
        Active,
        Finished
    };

    struct PendingResolutionDecision
    {
        uint32_t requestId{ 0 };
        ResolutionPrompt prompt;
        std::vector<uint8_t> worldState;
    };

    struct LocalBattleResult
    {
        Battle::Trace trace;
        Battle::Result result;
    };

    // Host-authoritative gameplay coordinator built on HostSession and the
    // existing turn-order / world-state / battle-trace serialization.
    // The host is assumed to control the first human color; joined clients are
    // assigned subsequent human colors by their session player slots.
    class HostGameSession final
    {
    public:
        HostGameSession( Transport & transport, std::string mapId, std::vector<PlayerColor> humanColors, std::string hostName = {} );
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
        // Updates the complete host-authoritative slot assignment while
        // preserving already connected peers (identified by fixed session slot).
        bool configurePlayerAssignments( std::vector<PlayerColor> humanColors, PlayerColor hostColor, const std::map<uint32_t, PlayerColor> & slotColors );
        void resetReadyStates();
        std::vector<PeerId> joinedPeers() const;
        std::vector<PeerId> spectatorPeers() const;
        std::vector<JoinedPlayerInfo> joinedPlayerInfo() const;
        bool allPlayersJoined() const;
        bool allClientsReady() const;
        bool isPlayerReconnecting( PlayerColor color ) const;
        std::vector<PlayerColor> disconnectedPlayerColors() const;
        // Replaces a disconnected player with AI, discards their reconnect
        // token, and stops waiting for their orders/decisions/battle turns.
        bool replaceDisconnectedPlayerWithAI( PlayerColor color );
        size_t replaceDisconnectedPlayersWithAI();
        bool isPlayerReplacedByAI( PlayerColor color ) const;
        void requestHostEndGame();
        bool consumeHostEndGameRequest();
        bool canSaveGameState() const;
        bool consumePlayerDisconnectedFlag();
        // Allows clients with reconnect tokens from an earlier host session
        // (for example a host recovered from a save) to join as fresh players.
        void setAcceptUnknownReconnectTokens( bool accept );

        bool syncWorldState();
        bool syncWorldStateIfChanged();
        uint32_t stateHashMatches() const;
        uint32_t stateHashMismatches() const;
        uint32_t stateResyncsStarted() const;
        uint32_t stateResyncFailures() const;
        uint64_t lastWorldStateRevision() const;
        const std::string & lastStateMismatch() const;
        bool allPeersHashVerified() const;
        bool broadcastLobbyState( const LobbyStateMessage & state );
        bool broadcastAITurnStart( PlayerColor color );
        bool broadcastAITurnEnd();
        // Broadcasts a hero movement start event for a visible AI step.
        bool broadcastHeroMoveStart( PlayerColor color, const PlayerOrder & order );
        bool requestOrders();
        bool broadcastLobbyStart();
        bool broadcastTurnStatus( TurnStatusState state, const std::vector<PlayerColor> & colors = {} );
        void updateOrderWaitingStatus();
        std::string playerNameForColor( PlayerColor color ) const;
        using WaitUiCallback = std::function<bool( const std::string & playerName )>;
        void setWaitUiCallback( WaitUiCallback callback );
        void setHostUiEnabled( bool enabled );
        // Bots use interactive/manual battles only when both sides are human
        // controlled players (for example a player hero attacking another
        // player's hero or castle). Battles against AI players or neutral
        // monsters remain auto-resolved.
        void setManualPvpBattlesOnly( bool enable );
        bool isHostWatchingBattle() const;
        bool isHostWaitingForDecision() const;
        bool isHostWaitingForBattleTurn() const;
        void beginTurn();
        bool submitLocalOrders( const TurnOrders & orders );
        bool allOrdersReady() const;
        std::vector<PlayerColor> missingOrderColors() const;
        bool isOrderingPhase() const;

        bool resolveTurn( std::vector<TurnResolutionResult> & results, bool interactive = false, bool broadcastFinalState = true );
        // Resolves any submitted player order batches immediately in arrival
        // order instead of waiting for every player to end their turn. When
        // safeOnly is true, only non-interactive management/toggle batches are
        // applied; hero actions and battles remain queued for the final pass.
        bool resolveReadyOrders( std::vector<TurnResolutionResult> & results, bool interactive = false, bool broadcastProgress = true,
                                 bool safeOnly = false, bool * resolvedAny = nullptr );
        bool lastResolutionEndedGame() const;

        // Applies a host-authoritative cheat immediately and keeps it applied
        // across the pre-turn snapshot restore done for turn resolution.
        bool applyCheat( Game::NetworkCheat cheat );

        // Queues a move action to be resolved on the authoritative world in
        // order, one at a time. Host-local moves and remote LiveMove requests
        // share the same queue so players wait for each other's movement.
        // The request may include preceding non-move orders which have already
        // been applied as local preview mutations (for example a recruited
        // hero) and must be applied on the authoritative world before the move.
        using LiveMoveAnimator = std::function<void( PlayerColor, const PlayerOrder & )>;
        bool submitLocalLiveMove( const TurnOrders & orders );
        bool submitLocalLiveMove( const PlayerOrder & order );
        bool submitLocalLiveOrders( const TurnOrders & orders );
        bool processPendingLiveMove( const LiveMoveAnimator & animator = LiveMoveAnimator(), bool modalSafeOnly = false );

        const Battle::TraceObserver & battleObserver() const;

    private:
        PeerId peerForColor( PlayerColor color ) const;
        bool sendTurnStatusToPeer( PeerId peer, TurnStatusState state, const std::vector<PlayerColor> & colors = {} );
        void sendReconnectResume( PeerId peer, PlayerColor color );
        bool broadcastWorldState();
        bool broadcastWorldStatePayload( const std::vector<uint8_t> & state, uint64_t stateHash );
        bool sendWorldStateToPeer( PeerId peer, const std::vector<uint8_t> & state, uint64_t revision, uint64_t stateHash, bool fullResync );
        bool broadcastLiveMoveStart( PlayerColor color, const PlayerOrder & order );
        bool broadcastBattleEvent( const Battle::TraceEvent & event, PeerId exceptPeer = INVALID_PEER_ID );
        bool broadcastBattleView( uint8_t attackerColor, uint8_t defenderColor, bool interactive );
        void handleSessionEvent( const SessionEvent & event );
        enum class OrderBatchResult : uint8_t
        {
            Failed,
            Completed,
            EndedGame
        };
        OrderBatchResult resolvePlayerOrders( PlayerColor color, const TurnOrders & orders, TurnResolutionResult & result, bool interactive );
        bool isOrderBatchSafeForBackground( const TurnOrders & orders ) const;
        void markOrderBatchReady( PlayerColor color );
        bool isManualBattleColor( PlayerColor color ) const;
        void handleBattleSetup( uint64_t battleSeed, const Battle::Setup & setup );
        bool consumeRemoteBattleActions( const Battle::Arena & arena, const Battle::Unit & unit, Battle::Actions & actions );
        bool requestRemoteBattleTurn( PlayerColor color, const Battle::Arena & arena, const Battle::Unit & unit, Battle::Actions & actions );
        std::optional<std::vector<DecisionOrder>> requestRemoteResolutionPrompt( PlayerColor color, const ResolutionPrompt & prompt );
        void applyAIReplacedPlayerControls();
        bool isPendingLiveMoveSafeForModalUi() const;

        std::vector<PlayerColor> _humanColors;
        std::string _playerName;
        HostSession _session;
        PlayerColor _localColor{ PlayerColor::NONE };
        std::map<PeerId, PlayerColor> _peerColors;
        std::map<PeerId, JoinedPlayerInfo> _joinedPlayerInfo;
        std::vector<PeerId> _spectatorPeers;
        std::map<PlayerColor, TurnOrders> _remoteOrders;
        TurnOrders _localOrders;
        bool _hasLocalOrders{ false };
        std::deque<PlayerColor> _readyOrderColors;
        std::set<PlayerColor> _resolvedOrderColors;
        std::map<PlayerColor, std::set<uint32_t>> _appliedLiveOrderIds;
        std::vector<uint8_t> _turnStartState;
        std::vector<uint8_t> _lastWorldStatePayload;
        uint64_t _lastWorldStateHash{ 0 };
        uint64_t _worldStateRevision{ 0 };
        struct StateHashExpectation
        {
            uint64_t revision{ 0 };
            uint64_t stateHash{ 0 };
        };
        std::map<PeerId, StateHashExpectation> _peerStateExpectations;
        std::map<PeerId, StateHashExpectation> _peerVerifiedStates;
        std::map<PeerId, uint32_t> _peerResyncAttempts;
        uint32_t _stateHashMatches{ 0 };
        uint32_t _stateHashMismatches{ 0 };
        uint32_t _stateResyncsStarted{ 0 };
        uint32_t _stateResyncFailures{ 0 };
        std::string _lastStateMismatch;
        uint64_t _battleSeed{ 0 };
        std::vector<Game::NetworkCheat> _activeCheats;
        struct PendingLiveMove
        {
            PlayerColor color{ PlayerColor::NONE };
            std::vector<PlayerOrder> prefixOrders;
            PlayerOrder order;
            bool hasMove{ true };
        };
        std::deque<PendingLiveMove> _pendingLiveMoves;
        Battle::TraceObserver _battleObserver;
        HeroMoveObserver _heroMoveObserver;
        PlayerColor _activeResolutionColor{ PlayerColor::NONE };
        bool _localManualBattle{ false };
        bool _allowHostBattleInterfaceOverride{ false };
        uint32_t _nextInteractiveBattleId{ 0 };
        uint32_t _activeInteractiveBattleId{ 0 };
        std::set<PlayerColor> _interactiveBattleHumanColors;
        std::set<PlayerColor> _interactiveBattleManualColors;
        std::map<PlayerColor, PeerId> _interactiveBattlePeers;
        PeerId _pendingBattleTurnPeer{ INVALID_PEER_ID };
        uint32_t _pendingBattleTurnBattleId{ 0 };
        uint32_t _pendingBattleTurnNumber{ 0 };
        uint32_t _pendingBattleTurnUnitUid{ 0 };
        Battle::CommandBatch _pendingBattleTurnResponse;
        bool _pendingBattleTurnReady{ false };
        bool _pendingBattleTurnValid{ false };
        bool _battleInProgress{ false };
        bool _gameStarted{ false };
        bool _orderingPhase{ false };
        bool _playerDisconnectedFlag{ false };
        bool _lastResolutionEndedGame{ false };
        std::map<PlayerColor, JoinedPlayerInfo> _disconnectedPlayers;
        std::set<PlayerColor> _aiReplacedPlayers;
        bool _hostEndGameRequested{ false };
        Battle::Setup _activeBattleSetup;
        std::vector<Battle::TraceEntry> _activeBattleEntries;
        bool _hostUiEnabled{ false };
        bool _manualPvpOnly{ false };
        bool _waitingForDecision{ false };
        bool _waitingForBattleTurn{ false };
        uint32_t _nextDecisionRequestId{ 0 };
        uint32_t _pendingDecisionRequestId{ 0 };
        PeerId _pendingDecisionPeer{ INVALID_PEER_ID };
        std::vector<DecisionOrder> _pendingDecisionDecisions;
        bool _pendingDecisionReady{ false };
        bool _pendingDecisionResponseValid{ false };
        bool _hostWatchingBattle{ false };
        std::string _lastWaitingStatus;
        WaitUiCallback _waitUiCallback;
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
        bool reconnect();
        void dropConnectionForReconnect();
        void shutdown();
        void process();

        bool isJoined() const;
        bool isRejected() const;
        bool isHostShutdown() const;
        bool isConnectionFailed() const;
        const std::string & rejectionReason() const;
        const std::string & connectionFailureReason() const;
        ConnectionDiagnostics connectionDiagnostics() const;
        TransportServiceStatus serviceStatus() const;
        const Endpoint & lastEndpoint() const;
        const std::string & playerName() const;
        bool isSpectator() const;
        const std::string & mapId() const;
        bool hasLobbyState() const;
        const LobbyStateMessage & lobbyState() const;
        PlayerColor activeAITurnColor() const;
        bool isWorldSynced() const;
        bool isGameStarted() const;
        bool isLocalReady() const;
        const TurnStatusMessage & turnStatus() const;
        int32_t lastChangedAIHeroId() const;
        bool isPlayerSleeping() const;
        bool hasCameraMovedAfterSleep() const;
        bool shouldFollowCamera( PlayerColor viewerColor, PlayerColor moveColor ) const;
        void setPlayerSleeping( bool sleeping );
        void markCameraMovedAfterSleep();
        bool setLocalReady( bool ready );
        bool submitBattleSettings();
        uint32_t worldStateUpdates() const;
        uint32_t turnStarts() const;
        PlayerColor localColor() const;
        uint32_t playerSlot() const;

        bool hasResumedOrderRequest() const;
        void clearResumedOrderRequest();
        void promoteResumedOrderRequest();

        bool isResyncing() const;
        uint32_t stateHashMatchCount() const;
        uint32_t stateHashMismatchCount() const;
        uint32_t stateResyncCompletedCount() const;
        uint64_t lastStateHash() const;
        uint64_t lastStateRevision() const;

        bool submitOrders( const TurnOrders & orders );
        bool submitLiveMove( const TurnOrders & orders );
        bool submitLiveMove( const PlayerOrder & order );
        bool submitLiveOrders( const TurnOrders & orders );
        bool hasPendingLocalLiveMove() const;
        uint32_t liveMoveAcks() const;
        bool takePendingLiveMove( TurnOrders & orders );
        bool takePendingInteractiveBattle( PendingInteractiveBattle & request );
        bool takePendingInteractiveBattleTurn( PendingInteractiveBattleTurn & request );
        bool isInteractiveBattleActive() const;
        ClientInteractiveBattleStatus processLocalInteractiveBattle();
        bool submitBattleTurnResponse( uint32_t battleId, const Battle::CommandBatch & batch );
        bool takePendingResolutionDecision( PendingResolutionDecision & request );
        bool applyResolutionPromptWorldState( const std::vector<uint8_t> & payload );
        bool submitResolutionDecision( uint32_t requestId, const std::vector<DecisionOrder> & decisions );
        bool submitResolutionDecision( uint32_t requestId, int32_t result );
        bool submitInteractiveBattleResult( uint32_t battleId, const std::vector<Battle::CommandBatch> & batches );
        bool submitInteractiveBattleEvent( uint32_t battleId, const Battle::TraceEvent & event );
        bool isWatchingAllyBattle() const;
        bool closeFinishedAllyBattle();
        bool applyNextDeferredWorldState();
        void applyDeferredWorldStates();
        const std::vector<uint8_t> & lastAppliedWorldState() const;
        bool hasRecoverableWorldState() const;
        bool restoreLastAuthoritativeWorldState();

        std::vector<TurnResolutionResult> takeResolutionResults();
        std::vector<Battle::TraceEvent> takeBattleEvents();
        // Completed battles involving the local player that were resolved
        // authoritatively without interactive participation (auto-resolve).
        std::vector<LocalBattleResult> takeLocalBattleResults();

        const BattleSpectatorStream * spectatorStream() const;

    private:
        void handleSessionEvent( const SessionEvent & event );
        bool applyWorldStatePayload( const std::vector<uint8_t> & payload, bool reportHash, uint64_t revision, uint64_t expectedHash, bool fullResync,
                                     bool preserveOrderPreview = false );
        void applyWorldStateMessage( const WorldStateMessage & message );
        void sendStateHashReport();
        void loadPersistedReconnectSession( const Endpoint & endpoint );
        void persistReconnectSession();
        void clearPersistedReconnectSession();

        ClientSession _session;
        std::vector<PlayerColor> _humanColors;
        PlayerColor _localColor{ PlayerColor::NONE };
        uint32_t _playerSlot{ 0 };
        bool _hasLobbyState{ false };
        LobbyStateMessage _lobbyState;
        PlayerColor _activeAITurnColor{ PlayerColor::NONE };
        bool _spectator{ false };
        bool _joined{ false };
        bool _hostShutdown{ false };
        bool _connectionFailed{ false };
        std::string _connectionFailureReason;
        bool _playerSleeping{ false };
        bool _cameraMovedAfterSleep{ false };
        bool _worldSynced{ false };
        bool _gameStarted{ false };
        bool _localReady{ false };
        bool _resumedOrderRequest{ false };
        TurnStatusMessage _turnStatus;
        int32_t _lastChangedAIHeroId{ -1 };
        uint32_t _worldStateUpdates{ 0 };
        uint32_t _liveMoveAcks{ 0 };
        uint32_t _submittedLocalLiveMoves{ 0 };
        uint32_t _startedLocalLiveMoves{ 0 };
        uint32_t _completedLocalLiveMoves{ 0 };
        uint32_t _turnStarts{ 0 };
        std::vector<TurnResolutionResult> _resolutionResults;
        std::vector<Battle::TraceEvent> _battleEvents;
        std::vector<LocalBattleResult> _localBattleResults;
        Battle::Trace _currentBattleTrace;
        bool _hasCurrentBattleTrace{ false };
        bool _currentBattleInteractiveParticipant{ false };
        std::deque<TurnOrders> _pendingLiveMoves;
        std::deque<PendingInteractiveBattle> _pendingInteractiveBattles;
        std::deque<PendingInteractiveBattleTurn> _pendingInteractiveBattleTurns;
        std::deque<Battle::TraceEvent> _interactiveBattleEvents;
        std::unique_ptr<Battle::InteractiveSession> _interactiveBattleSession;
        bool _interactiveBattleIncoming{ false };
        uint32_t _interactiveBattleId{ 0 };
        std::deque<PendingResolutionDecision> _pendingDecisionRequests;
        std::deque<WorldStateMessage> _deferredWorldStates;
        WorldStateMessage _latestWorldStateMessage;
        std::vector<uint8_t> _lastAppliedWorldState;
        bool _hasLatestWorldState{ false };
        bool _resyncing{ false };
        uint32_t _stateHashMatches{ 0 };
        uint32_t _stateHashMismatches{ 0 };
        uint32_t _stateResyncsCompleted{ 0 };
        uint64_t _lastStateHash{ 0 };
        uint64_t _lastStateRevision{ 0 };
        std::unique_ptr<BattleSpectatorStream> _spectatorStream;
        std::unique_ptr<BattleSpectatorStream> _allyBattleStream;
    };
}
