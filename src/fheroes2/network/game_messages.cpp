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

#include "game_messages.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "serialize.h"

namespace Network
{
    namespace
    {
        bool readCollectionSize( IStreamBase & stream, uint32_t & size )
        {
            size = stream.get32();
            return !stream.fail() && size <= maxGameMessageCollectionSize;
        }

        bool readBytes( IStreamBase & stream, std::vector<uint8_t> & bytes )
        {
            const uint32_t size = stream.get32();
            if ( stream.fail() || size > maxGameMessagePayloadSize ) {
                return false;
            }

            bytes.resize( size );
            for ( uint32_t i = 0; i < size; ++i ) {
                stream >> bytes[i];
            }
            return !stream.fail();
        }

        void writeBytes( OStreamBase & stream, const std::vector<uint8_t> & bytes )
        {
            stream.put32( static_cast<uint32_t>( bytes.size() ) );
            for ( const uint8_t byte : bytes ) {
                stream << byte;
            }
        }

        void writeU64( OStreamBase & stream, const uint64_t value )
        {
            stream.put32( static_cast<uint32_t>( value >> 32 ) );
            stream.put32( static_cast<uint32_t>( value & 0xFFFFFFFFULL ) );
        }

        bool readU64( IStreamBase & stream, uint64_t & value )
        {
            const uint32_t high = stream.get32();
            const uint32_t low = stream.get32();
            if ( stream.fail() ) {
                return false;
            }
            value = ( static_cast<uint64_t>( high ) << 32 ) | static_cast<uint64_t>( low );
            return true;
        }

        bool readString( IStreamBase & stream, std::string & value )
        {
            const uint32_t size = stream.get32();
            if ( stream.fail() || size > maxGameMessagePayloadSize ) {
                return false;
            }
            value.resize( size );
            for ( uint32_t i = 0; i < size; ++i ) {
                stream >> value[i];
            }
            return !stream.fail();
        }

        void writeString( OStreamBase & stream, const std::string & value )
        {
            stream.put32( static_cast<uint32_t>( value.size() ) );
            for ( const char character : value ) {
                stream << character;
            }
        }

        void writeDecisionOrder( OStreamBase & stream, const DecisionOrder & decision )
        {
            stream << static_cast<uint8_t>( decision.type ) << decision.value << decision.objectIndex << decision.secondaryIndex << decision.count
                   << decision.count2 << static_cast<uint8_t>( decision.accepted ? 1U : 0U );
            writeBytes( stream, decision.payload );
        }

        bool readDecisionOrder( IStreamBase & stream, DecisionOrder & decision )
        {
            uint8_t decisionType = 0;
            uint8_t accepted = 0;
            DecisionOrder decoded;
            stream >> decisionType >> decoded.value >> decoded.objectIndex >> decoded.secondaryIndex >> decoded.count >> decoded.count2 >> accepted;
            if ( stream.fail() || decisionType > static_cast<uint8_t>( DecisionType::TextInput ) || accepted > 1 ) {
                return false;
            }
            decoded.type = static_cast<DecisionType>( decisionType );
            decoded.accepted = ( accepted != 0 );
            if ( !readBytes( stream, decoded.payload ) ) {
                return false;
            }
            decision = std::move( decoded );
            return true;
        }

        void writeResolutionPrompt( OStreamBase & stream, const ResolutionPrompt & prompt )
        {
            stream << static_cast<uint8_t>( prompt.type ) << prompt.buttons;
            writeString( stream, prompt.header );
            writeString( stream, prompt.body );
            stream << prompt.minValue << prompt.maxValue << prompt.step << prompt.selectedValue << prompt.gold << prompt.experience << prompt.totalGold
                   << prompt.neededExperience << prompt.heroId << prompt.secondHeroId << prompt.primarySkill << prompt.secondarySkill1 << prompt.secondarySkill2
                   << prompt.secondaryLevel1 << prompt.secondaryLevel2 << prompt.monsterId << prompt.available << prompt.maxLength
                   << static_cast<uint8_t>( prompt.allowDowngradedMonster ? 1U : 0U )
                   << static_cast<uint8_t>( prompt.fromTradingPost ? 1U : 0U )
                   << static_cast<uint8_t>( prompt.multiLine ? 1U : 0U );
        }

        bool readResolutionPrompt( IStreamBase & stream, ResolutionPrompt & prompt )
        {
            uint8_t promptType = 0;
            uint8_t allowDowngraded = 0;
            uint8_t fromTradingPost = 0;
            uint8_t multiLine = 0;
            ResolutionPrompt decoded;
            stream >> promptType;
            if ( stream.fail() || promptType > static_cast<uint8_t>( ResolutionPromptType::ThievesGuild ) ) {
                return false;
            }
            decoded.type = static_cast<ResolutionPromptType>( promptType );
            stream >> decoded.buttons;
            if ( stream.fail() || !readString( stream, decoded.header ) || !readString( stream, decoded.body ) || stream.fail() ) {
                return false;
            }
            stream >> decoded.minValue >> decoded.maxValue >> decoded.step >> decoded.selectedValue >> decoded.gold >> decoded.experience
                >> decoded.totalGold >> decoded.neededExperience >> decoded.heroId >> decoded.secondHeroId >> decoded.primarySkill >> decoded.secondarySkill1
                >> decoded.secondarySkill2 >> decoded.secondaryLevel1 >> decoded.secondaryLevel2 >> decoded.monsterId >> decoded.available
                >> decoded.maxLength >> allowDowngraded >> fromTradingPost >> multiLine;
            if ( stream.fail() || allowDowngraded > 1 || fromTradingPost > 1 || multiLine > 1 ) {
                return false;
            }
            decoded.allowDowngradedMonster = ( allowDowngraded != 0 );
            decoded.fromTradingPost = ( fromTradingPost != 0 );
            decoded.multiLine = ( multiLine != 0 );
            prompt = std::move( decoded );
            return true;
        }
    }

    std::vector<uint8_t> serializeTurnOrdersPayload( const TurnOrders & orders )
    {
        return serializeTurnOrders( orders );
    }

    bool deserializeTurnOrdersPayload( const std::vector<uint8_t> & payload, TurnOrders & orders )
    {
        return deserializeTurnOrders( payload, orders );
    }

    std::vector<uint8_t> serializeResolutionResultPayload( const TurnResolutionResult & result )
    {
        if ( result.blockedHeroIds.size() > maxGameMessageCollectionSize || result.decisions.size() > maxGameMessageCollectionSize
             || result.battles.size() > maxGameMessageCollectionSize ) {
            return {};
        }

        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameResolutionResultFormatVersion;

        stream.put32( static_cast<uint32_t>( result.blockedHeroIds.size() ) );
        for ( const int32_t heroId : result.blockedHeroIds ) {
            stream << heroId;
        }

        stream.put32( static_cast<uint32_t>( result.decisions.size() ) );
        for ( const DecisionOrder & decision : result.decisions ) {
            writeDecisionOrder( stream, decision );
        }

        stream.put32( static_cast<uint32_t>( result.battles.size() ) );
        for ( const ResolvedBattle & battle : result.battles ) {
            const std::vector<uint8_t> traceBytes = Battle::serializeBattleTrace( battle.trace );
            if ( traceBytes.empty() ) {
                return {};
            }

            stream << battle.playerColor << static_cast<uint8_t>( battle.initiatingOrderType ) << battle.initiatingHeroId;
            writeBytes( stream, traceBytes );
            stream << battle.result.attacker << battle.result.defender << battle.result.attackerExperience << battle.result.defenderExperience
                   << battle.result.numOfDeadUnitsForNecromancy;
        }

        if ( stream.fail() ) {
            return {};
        }
        return stream.getRaw( 0 );
    }

    bool deserializeResolutionResultPayload( const std::vector<uint8_t> & payload, TurnResolutionResult & result )
    {
        if ( payload.empty() ) {
            return false;
        }

        ROStreamBuf stream( payload );
        stream.setBigendian( true );

        uint8_t version = 0;
        stream >> version;
        if ( stream.fail() || version != gameResolutionResultFormatVersion ) {
            return false;
        }

        TurnResolutionResult decoded;

        uint32_t count = 0;
        if ( !readCollectionSize( stream, count ) ) {
            return false;
        }
        decoded.blockedHeroIds.reserve( count );
        for ( uint32_t i = 0; i < count; ++i ) {
            int32_t heroId = 0;
            stream >> heroId;
            if ( stream.fail() ) {
                return false;
            }
            decoded.blockedHeroIds.push_back( heroId );
        }

        if ( !readCollectionSize( stream, count ) ) {
            return false;
        }
        decoded.decisions.reserve( count );
        for ( uint32_t i = 0; i < count; ++i ) {
            DecisionOrder decision;
            if ( !readDecisionOrder( stream, decision ) ) {
                return false;
            }
            decoded.decisions.push_back( std::move( decision ) );
        }

        if ( !readCollectionSize( stream, count ) ) {
            return false;
        }
        decoded.battles.reserve( count );
        for ( uint32_t i = 0; i < count; ++i ) {
            uint8_t initiatingOrderType = 0;
            ResolvedBattle battle;
            stream >> battle.playerColor >> initiatingOrderType >> battle.initiatingHeroId;
            if ( stream.fail() || initiatingOrderType > static_cast<uint8_t>( OrderType::SetCastleArmy ) ) {
                return false;
            }
            battle.initiatingOrderType = static_cast<OrderType>( initiatingOrderType );

            std::vector<uint8_t> traceBytes;
            if ( !readBytes( stream, traceBytes ) || !Battle::deserializeBattleTrace( traceBytes, battle.trace ) ) {
                return false;
            }

            stream >> battle.result.attacker >> battle.result.defender >> battle.result.attackerExperience >> battle.result.defenderExperience
                >> battle.result.numOfDeadUnitsForNecromancy;
            if ( stream.fail() ) {
                return false;
            }

            decoded.battles.push_back( std::move( battle ) );
        }

        if ( stream.fail() || !stream.getRaw( 0 ).empty() ) {
            return false;
        }

        result = std::move( decoded );
        return true;
    }

    std::vector<uint8_t> serializeBattleEventPayload( const Battle::TraceEvent & event )
    {
        return Battle::serializeTraceEvent( event );
    }

    bool deserializeBattleEventPayload( const std::vector<uint8_t> & payload, Battle::TraceEvent & event )
    {
        return Battle::deserializeTraceEvent( payload, event );
    }

    std::vector<uint8_t> serializeWorldStateMessage( const WorldStateMessage & message )
    {
        if ( message.worldState.empty() || message.worldState.size() > maxGameMessagePayloadSize ) {
            return {};
        }

        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameWorldStateFormatVersion;
        writeU64( stream, message.revision );
        writeU64( stream, message.stateHash );
        stream << static_cast<uint8_t>( message.fullResync ? 1U : 0U );
        writeBytes( stream, message.worldState );
        if ( stream.fail() ) {
            return {};
        }
        return stream.getRaw( 0 );
    }

    bool deserializeWorldStateMessage( const std::vector<uint8_t> & payload, WorldStateMessage & message )
    {
        if ( payload.empty() ) {
            return false;
        }

        ROStreamBuf stream( payload );
        stream.setBigendian( true );

        uint8_t version = 0;
        uint8_t fullResync = 0;
        WorldStateMessage decoded;
        stream >> version;
        if ( stream.fail() || version != gameWorldStateFormatVersion || !readU64( stream, decoded.revision ) || !readU64( stream, decoded.stateHash )
             || stream.fail() ) {
            return false;
        }
        stream >> fullResync;
        if ( stream.fail() || fullResync > 1 || !readBytes( stream, decoded.worldState ) || decoded.worldState.empty() || stream.fail()
             || !stream.getRaw( 0 ).empty() ) {
            return false;
        }
        decoded.fullResync = ( fullResync != 0 );
        message = std::move( decoded );
        return true;
    }

    std::vector<uint8_t> serializeStateHashReport( const StateHashReport & report )
    {
        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameStateHashReportFormatVersion;
        writeU64( stream, report.revision );
        writeU64( stream, report.stateHash );
        stream << report.day;
        if ( stream.fail() ) {
            return {};
        }
        return stream.getRaw( 0 );
    }

    bool deserializeStateHashReport( const std::vector<uint8_t> & payload, StateHashReport & report )
    {
        if ( payload.empty() ) {
            return false;
        }

        ROStreamBuf stream( payload );
        stream.setBigendian( true );

        uint8_t version = 0;
        StateHashReport decoded;
        stream >> version;
        if ( stream.fail() || version != gameStateHashReportFormatVersion || !readU64( stream, decoded.revision ) || !readU64( stream, decoded.stateHash )
             || stream.fail() ) {
            return false;
        }
        stream >> decoded.day;
        if ( stream.fail() || !stream.getRaw( 0 ).empty() ) {
            return false;
        }
        report = decoded;
        return true;
    }

    std::vector<uint8_t> serializeRelayedBattleEvent( const uint32_t battleId, const Battle::TraceEvent & event )
    {
        const std::vector<uint8_t> eventFrame = serializeBattleEventPayload( event );
        if ( eventFrame.empty() || eventFrame.size() > maxGameMessagePayloadSize ) {
            return {};
        }

        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameInteractiveBattleFormatVersion << battleId;
        writeBytes( stream, eventFrame );
        if ( stream.fail() ) {
            return {};
        }
        return stream.getRaw( 0 );
    }

    bool deserializeRelayedBattleEvent( const std::vector<uint8_t> & payload, uint32_t & battleId, Battle::TraceEvent & event )
    {
        if ( payload.empty() ) {
            return false;
        }

        ROStreamBuf stream( payload );
        stream.setBigendian( true );

        uint8_t version = 0;
        uint32_t decodedBattleId = 0;
        std::vector<uint8_t> eventFrame;
        stream >> version >> decodedBattleId;
        if ( stream.fail() || version != gameInteractiveBattleFormatVersion ) {
            return false;
        }
        if ( !readBytes( stream, eventFrame ) || stream.fail() || !stream.getRaw( 0 ).empty() ) {
            return false;
        }

        Battle::TraceEvent decodedEvent;
        if ( !deserializeBattleEventPayload( eventFrame, decodedEvent ) ) {
            return false;
        }

        battleId = decodedBattleId;
        event = std::move( decodedEvent );
        return true;
    }

    std::vector<uint8_t> serializeInteractiveBattleStart( const uint32_t battleId, const uint64_t battleSeed, const Battle::Setup & setup )
    {
        Battle::Trace trace;
        trace.battleSeed = battleSeed;
        trace.setup = setup;
        const std::vector<uint8_t> traceBytes = Battle::serializeBattleTrace( trace );
        if ( traceBytes.empty() || traceBytes.size() > maxGameMessagePayloadSize ) {
            return {};
        }

        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameInteractiveBattleFormatVersion << battleId;
        writeBytes( stream, traceBytes );
        if ( stream.fail() ) {
            return {};
        }
        return stream.getRaw( 0 );
    }

    bool deserializeInteractiveBattleStart( const std::vector<uint8_t> & payload, uint32_t & battleId, uint64_t & battleSeed, Battle::Setup & setup )
    {
        if ( payload.empty() ) {
            return false;
        }

        ROStreamBuf stream( payload );
        stream.setBigendian( true );

        uint8_t version = 0;
        uint32_t decodedBattleId = 0;
        std::vector<uint8_t> traceBytes;
        stream >> version >> decodedBattleId;
        if ( stream.fail() || version != gameInteractiveBattleFormatVersion ) {
            return false;
        }
        if ( !readBytes( stream, traceBytes ) || stream.fail() || !stream.getRaw( 0 ).empty() ) {
            return false;
        }

        Battle::Trace trace;
        if ( !Battle::deserializeBattleTrace( traceBytes, trace ) || !trace.entries.empty() || trace.setup.tileIndex < 0 ) {
            return false;
        }

        battleId = decodedBattleId;
        battleSeed = trace.battleSeed;
        setup = std::move( trace.setup );
        return true;
    }

    std::vector<uint8_t> serializeInteractiveBattleResult( const uint32_t battleId, const std::vector<Battle::CommandBatch> & batches )
    {
        const std::vector<uint8_t> batchBytes = Battle::serializeCommandBatches( batches );
        if ( batchBytes.empty() || batchBytes.size() > maxGameMessagePayloadSize ) {
            return {};
        }

        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameInteractiveBattleFormatVersion << battleId;
        writeBytes( stream, batchBytes );
        if ( stream.fail() ) {
            return {};
        }
        return stream.getRaw( 0 );
    }

    bool deserializeInteractiveBattleResult( const std::vector<uint8_t> & payload, uint32_t & battleId, std::vector<Battle::CommandBatch> & batches )
    {
        if ( payload.empty() ) {
            return false;
        }

        ROStreamBuf stream( payload );
        stream.setBigendian( true );

        uint8_t version = 0;
        uint32_t decodedBattleId = 0;
        std::vector<uint8_t> batchBytes;
        stream >> version >> decodedBattleId;
        if ( stream.fail() || version != gameInteractiveBattleFormatVersion ) {
            return false;
        }
        if ( !readBytes( stream, batchBytes ) || stream.fail() || !stream.getRaw( 0 ).empty() ) {
            return false;
        }

        std::vector<Battle::CommandBatch> decodedBatches;
        if ( !Battle::deserializeCommandBatches( batchBytes, decodedBatches ) ) {
            return false;
        }

        battleId = decodedBattleId;
        batches = std::move( decodedBatches );
        return true;
    }
    std::vector<uint8_t> serializeBattleTurnRequest( const BattleTurnRequest & request )
    {
        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameInteractiveBattleFormatVersion << request.battleId << request.turnNumber << request.unitUid << request.lastActiveUnitArmyColor;
        if ( stream.fail() ) {
            return {};
        }
        const std::vector<uint8_t> raw = stream.getRaw( 0 );
        if ( raw.empty() || raw.size() > maxGameMessagePayloadSize ) {
            return {};
        }
        return raw;
    }

    bool deserializeBattleTurnRequest( const std::vector<uint8_t> & payload, BattleTurnRequest & request )
    {
        if ( payload.empty() || payload.size() > maxGameMessagePayloadSize ) {
            return false;
        }
        ROStreamBuf stream( payload );
        stream.setBigendian( true );
        uint8_t version = 0;
        BattleTurnRequest decoded;
        stream >> version;
        if ( stream.fail() || version != gameInteractiveBattleFormatVersion ) {
            return false;
        }
        stream >> decoded.battleId >> decoded.turnNumber >> decoded.unitUid >> decoded.lastActiveUnitArmyColor;
        if ( stream.fail() || !stream.getRaw( 0 ).empty() ) {
            return false;
        }
        request = decoded;
        return true;
    }

    std::vector<uint8_t> serializeBattleTurnResponse( const BattleTurnResponse & response )
    {
        const std::vector<Battle::CommandBatch> batches{ response.batch };
        const std::vector<uint8_t> batchBytes = Battle::serializeCommandBatches( batches );
        if ( batchBytes.empty() || batchBytes.size() > maxGameMessagePayloadSize ) {
            return {};
        }

        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameInteractiveBattleFormatVersion << response.battleId;
        writeBytes( stream, batchBytes );
        if ( stream.fail() ) {
            return {};
        }
        const std::vector<uint8_t> raw = stream.getRaw( 0 );
        if ( raw.empty() || raw.size() > maxGameMessagePayloadSize ) {
            return {};
        }
        return raw;
    }

    bool deserializeBattleTurnResponse( const std::vector<uint8_t> & payload, BattleTurnResponse & response )
    {
        if ( payload.empty() || payload.size() > maxGameMessagePayloadSize ) {
            return false;
        }
        ROStreamBuf stream( payload );
        stream.setBigendian( true );
        uint8_t version = 0;
        uint32_t battleId = 0;
        std::vector<uint8_t> batchBytes;
        stream >> version >> battleId;
        if ( stream.fail() || version != gameInteractiveBattleFormatVersion || !readBytes( stream, batchBytes ) || stream.fail()
             || !stream.getRaw( 0 ).empty() ) {
            return false;
        }
        std::vector<Battle::CommandBatch> batches;
        if ( !Battle::deserializeCommandBatches( batchBytes, batches ) || batches.size() != 1 ) {
            return false;
        }
        BattleTurnResponse decoded;
        decoded.battleId = battleId;
        decoded.batch = std::move( batches.front() );
        response = std::move( decoded );
        return true;
    }

    std::vector<uint8_t> serializeResolutionDecisionRequest( const ResolutionDecisionRequest & request )
    {
        if ( request.prompt.header.size() > maxGameMessagePayloadSize || request.prompt.body.size() > maxGameMessagePayloadSize
             || request.prompt.header.size() + request.prompt.body.size() > maxGameMessagePayloadSize
             || request.worldState.size() > maxGameMessagePayloadSize ) {
            return {};
        }
        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameResolutionDecisionFormatVersion << request.requestId;
        writeResolutionPrompt( stream, request.prompt );
        writeBytes( stream, request.worldState );
        if ( stream.fail() ) {
            return {};
        }
        const std::vector<uint8_t> raw = stream.getRaw( 0 );
        if ( raw.empty() || raw.size() > maxGameMessagePayloadSize ) {
            return {};
        }
        return raw;
    }

    bool deserializeResolutionDecisionRequest( const std::vector<uint8_t> & payload, ResolutionDecisionRequest & request )
    {
        if ( payload.empty() || payload.size() > maxGameMessagePayloadSize ) {
            return false;
        }
        ROStreamBuf stream( payload );
        stream.setBigendian( true );
        uint8_t version = 0;
        ResolutionDecisionRequest decoded;
        stream >> version;
        if ( stream.fail() || version != gameResolutionDecisionFormatVersion ) {
            return false;
        }
        stream >> decoded.requestId;
        if ( stream.fail() || !readResolutionPrompt( stream, decoded.prompt ) || stream.fail() || !readBytes( stream, decoded.worldState )
             || stream.fail() || !stream.getRaw( 0 ).empty() ) {
            return false;
        }
        request = std::move( decoded );
        return true;
    }

    std::vector<uint8_t> serializeResolutionDecisionResponse( const uint32_t requestId, const std::vector<DecisionOrder> & decisions )
    {
        if ( decisions.size() > maxGameMessageCollectionSize ) {
            return {};
        }
        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameResolutionDecisionFormatVersion << requestId << static_cast<uint32_t>( decisions.size() );
        for ( const DecisionOrder & decision : decisions ) {
            writeDecisionOrder( stream, decision );
        }
        if ( stream.fail() ) {
            return {};
        }
        const std::vector<uint8_t> raw = stream.getRaw( 0 );
        if ( raw.empty() || raw.size() > maxGameMessagePayloadSize ) {
            return {};
        }
        return raw;
    }

    bool deserializeResolutionDecisionResponse( const std::vector<uint8_t> & payload, uint32_t & requestId, std::vector<DecisionOrder> & decisions )
    {
        if ( payload.empty() || payload.size() > maxGameMessagePayloadSize ) {
            return false;
        }
        ROStreamBuf stream( payload );
        stream.setBigendian( true );
        uint8_t version = 0;
        uint32_t decodedRequestId = 0;
        stream >> version >> decodedRequestId;
        if ( stream.fail() || version != gameResolutionDecisionFormatVersion ) {
            return false;
        }
        uint32_t count = 0;
        if ( !readCollectionSize( stream, count ) ) {
            return false;
        }
        std::vector<DecisionOrder> decoded;
        decoded.reserve( count );
        for ( uint32_t i = 0; i < count; ++i ) {
            DecisionOrder decision;
            if ( !readDecisionOrder( stream, decision ) ) {
                return false;
            }
            decoded.push_back( std::move( decision ) );
        }
        if ( stream.fail() || !stream.getRaw( 0 ).empty() ) {
            return false;
        }
        requestId = decodedRequestId;
        decisions = std::move( decoded );
        return true;
    }

}
