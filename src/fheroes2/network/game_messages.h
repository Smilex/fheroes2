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
#include <string>
#include <vector>

#include "battle_command.h"
#include "game_turn_orders.h"

namespace Network
{
    // Game-level payload codecs used with ProtocolMessage::TurnOrders,
    // ResolutionResult and BattleEvent.
    std::vector<uint8_t> serializeTurnOrdersPayload( const TurnOrders & orders );
    bool deserializeTurnOrdersPayload( const std::vector<uint8_t> & payload, TurnOrders & orders );

    std::vector<uint8_t> serializeResolutionResultPayload( const TurnResolutionResult & result );
    bool deserializeResolutionResultPayload( const std::vector<uint8_t> & payload, TurnResolutionResult & result );

    std::vector<uint8_t> serializeBattleEventPayload( const Battle::TraceEvent & event );
    bool deserializeBattleEventPayload( const std::vector<uint8_t> & payload, Battle::TraceEvent & event );

    struct WorldStateMessage
    {
        uint64_t revision{ 0 };
        uint64_t stateHash{ 0 };
        bool fullResync{ false };
        std::vector<uint8_t> worldState;
    };

    std::vector<uint8_t> serializeWorldStateMessage( const WorldStateMessage & message );
    bool deserializeWorldStateMessage( const std::vector<uint8_t> & payload, WorldStateMessage & message );

    struct StateHashReport
    {
        uint64_t revision{ 0 };
        uint64_t stateHash{ 0 };
        uint32_t day{ 0 };
    };

    std::vector<uint8_t> serializeStateHashReport( const StateHashReport & report );
    bool deserializeStateHashReport( const std::vector<uint8_t> & payload, StateHashReport & report );

    std::vector<uint8_t> serializeInteractiveBattleStart( uint32_t battleId, uint64_t battleSeed, const Battle::Setup & setup );
    bool deserializeInteractiveBattleStart( const std::vector<uint8_t> & payload, uint32_t & battleId, uint64_t & battleSeed, Battle::Setup & setup );
    std::vector<uint8_t> serializeInteractiveBattleResult( uint32_t battleId, const std::vector<Battle::CommandBatch> & batches );
    bool deserializeInteractiveBattleResult( const std::vector<uint8_t> & payload, uint32_t & battleId, std::vector<Battle::CommandBatch> & batches );
    std::vector<uint8_t> serializeRelayedBattleEvent( uint32_t battleId, const Battle::TraceEvent & event );
    bool deserializeRelayedBattleEvent( const std::vector<uint8_t> & payload, uint32_t & battleId, Battle::TraceEvent & event );

    struct BattleTurnRequest
    {
        uint32_t battleId{ 0 };
        uint32_t turnNumber{ 0 };
        uint32_t unitUid{ 0 };
        PlayerColor lastActiveUnitArmyColor{ PlayerColor::NONE };
    };

    std::vector<uint8_t> serializeBattleTurnRequest( const BattleTurnRequest & request );
    bool deserializeBattleTurnRequest( const std::vector<uint8_t> & payload, BattleTurnRequest & request );

    struct BattleTurnResponse
    {
        uint32_t battleId{ 0 };
        Battle::CommandBatch batch;
    };

    std::vector<uint8_t> serializeBattleTurnResponse( const BattleTurnResponse & response );
    bool deserializeBattleTurnResponse( const std::vector<uint8_t> & payload, BattleTurnResponse & response );

    struct ResolutionDecisionRequest
    {
        uint32_t requestId{ 0 };
        ResolutionPrompt prompt;
        // Intermediate host world snapshot used by the remote client to show
        // custom dialogs with the same state as the authoritative resolution.
        std::vector<uint8_t> worldState;
    };

    std::vector<uint8_t> serializeResolutionDecisionRequest( const ResolutionDecisionRequest & request );
    bool deserializeResolutionDecisionRequest( const std::vector<uint8_t> & payload, ResolutionDecisionRequest & request );
    std::vector<uint8_t> serializeResolutionDecisionResponse( uint32_t requestId, const std::vector<DecisionOrder> & decisions );
    bool deserializeResolutionDecisionResponse( const std::vector<uint8_t> & payload, uint32_t & requestId, std::vector<DecisionOrder> & decisions );

    constexpr uint8_t gameResolutionResultFormatVersion = 1;
    constexpr uint8_t gameInteractiveBattleFormatVersion = 2;
    constexpr uint8_t gameResolutionDecisionFormatVersion = 3;
    constexpr uint8_t gameWorldStateFormatVersion = 1;
    constexpr uint8_t gameStateHashReportFormatVersion = 1;
    constexpr uint32_t maxGameMessageCollectionSize = 100000U;
    constexpr uint32_t maxGameMessagePayloadSize = 16U * 1024U * 1024U;
}
