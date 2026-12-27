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

namespace Network
{
    constexpr uint32_t protocolMagic = 0x46484E57U; // "FHNW"
    constexpr uint16_t protocolVersion = 21;
    constexpr uint32_t maxProtocolPayloadSize = 16U * 1024U * 1024U;
    constexpr size_t maxProtocolStringSize = 256;

    enum class MessageType : uint8_t
    {
        Hello,
        Welcome,
        Reject,
        TurnOrders,
        ResolutionResult,
        BattleEvent,
        SpectatorSubscribe,
        Ping,
        Pong,
        WorldState,
        TurnStart,
        LiveMove,
        LiveMoveStart,
        LobbyState,
        AITurnStart,
        AITurnEnd,
        LobbyReady,
        LobbyStart,
        BattleInteractiveStart,
        BattleInteractiveResult,
        BattleSettings,
        TurnStatus,
        BattleView,
        BattleRelayedEvent,
        HostShutdown,
        DecisionRequest,
        DecisionResponse,
        BattleTurnRequest,
        BattleTurnResponse,
        GameResume,
        StateHashReport,
        LiveMoveAck,
        LiveOrders,
        LiveOrdersAck
    };

    constexpr uint32_t maxLobbySlots = 6;

    struct ProtocolMessage
    {
        MessageType type{ MessageType::Ping };
        uint32_t sequence{ 0 };
        std::vector<uint8_t> payload;
    };

    struct HelloMessage
    {
        std::string mapId;
        std::string playerName;
        bool spectator{ false };
        bool autoResolveBattles{ true };
        uint64_t reconnectToken{ 0 };
    };

    struct WelcomeMessage
    {
        std::string mapId;
        uint32_t playerSlot{ 0 };
        bool spectator{ false };
        uint64_t reconnectToken{ 0 };
    };

    struct RejectMessage
    {
        std::string reason;
    };

    struct LobbySlotInfo
    {
        uint8_t color{ 0 };
        bool human{ false };
        bool humanAllowed{ false };
        bool aiAllowed{ false };
        bool occupied{ false };
        bool ready{ false };
        int32_t playerSlot{ -1 };
        uint32_t team{ 1 };
        std::string playerName;
    };

    struct LobbyStateMessage
    {
        std::string hostName;
        std::string mapId;
        std::vector<LobbySlotInfo> slots;
    };

    enum class TurnStatusState : uint8_t
    {
        None,
        WaitingOrders,
        Resolving,
        Battle
    };

    struct TurnStatusMessage
    {
        TurnStatusState state{ TurnStatusState::None };
        std::vector<uint8_t> colors;
    };

    struct BattleViewMessage
    {
        uint8_t attackerColor{ 0 };
        uint8_t defenderColor{ 0 };
        bool interactive{ false };
    };


    std::vector<uint8_t> serializeProtocolMessage( const ProtocolMessage & message );
    bool deserializeProtocolMessage( const std::vector<uint8_t> & data, ProtocolMessage & message );

    std::vector<uint8_t> serializeHello( const HelloMessage & message );
    bool deserializeHello( const std::vector<uint8_t> & data, HelloMessage & message );

    std::vector<uint8_t> serializeWelcome( const WelcomeMessage & message );
    bool deserializeWelcome( const std::vector<uint8_t> & data, WelcomeMessage & message );

    std::vector<uint8_t> serializeReject( const RejectMessage & message );
    bool deserializeReject( const std::vector<uint8_t> & data, RejectMessage & message );

    std::vector<uint8_t> serializeLobbyState( const LobbyStateMessage & message );
    bool deserializeLobbyState( const std::vector<uint8_t> & data, LobbyStateMessage & message );
    std::vector<uint8_t> serializeTurnStatus( const TurnStatusMessage & message );
    bool deserializeTurnStatus( const std::vector<uint8_t> & data, TurnStatusMessage & message );
    std::vector<uint8_t> serializeBattleView( const BattleViewMessage & message );
    bool deserializeBattleView( const std::vector<uint8_t> & data, BattleViewMessage & message );
}
