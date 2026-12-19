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
            stream << static_cast<uint8_t>( decision.type ) << decision.value << decision.objectIndex << decision.secondaryIndex << decision.count
                   << decision.count2 << static_cast<uint8_t>( decision.accepted ? 1U : 0U );
            writeBytes( stream, decision.payload );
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
            uint8_t decisionType = 0;
            uint8_t accepted = 0;
            DecisionOrder decision;
            stream >> decisionType >> decision.value >> decision.objectIndex >> decision.secondaryIndex >> decision.count >> decision.count2 >> accepted;
            if ( stream.fail() || decisionType > static_cast<uint8_t>( DecisionType::MeetingAction ) || accepted > 1 ) {
                return false;
            }
            decision.type = static_cast<DecisionType>( decisionType );
            decision.accepted = ( accepted != 0 );
            if ( !readBytes( stream, decision.payload ) ) {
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
    std::vector<uint8_t> serializeResolutionDecisionRequest( const ResolutionDecisionRequest & request )
    {
        if ( request.header.size() + request.body.size() > maxGameMessagePayloadSize ) {
            return {};
        }
        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameResolutionDecisionFormatVersion << request.requestId << request.buttons;
        writeString( stream, request.header );
        writeString( stream, request.body );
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
        stream >> decoded.requestId >> decoded.buttons;
        if ( stream.fail() || !readString( stream, decoded.header ) || !readString( stream, decoded.body ) || stream.fail() ) {
            return false;
        }
        request = std::move( decoded );
        return true;
    }

    std::vector<uint8_t> serializeResolutionDecisionResponse( const uint32_t requestId, const int32_t result )
    {
        RWStreamBuf stream;
        stream.setBigendian( true );
        stream << gameResolutionDecisionFormatVersion << requestId << result;
        if ( stream.fail() ) {
            return {};
        }
        return stream.getRaw( 0 );
    }

    bool deserializeResolutionDecisionResponse( const std::vector<uint8_t> & payload, uint32_t & requestId, int32_t & result )
    {
        if ( payload.empty() || payload.size() > maxGameMessagePayloadSize ) {
            return false;
        }
        ROStreamBuf stream( payload );
        stream.setBigendian( true );
        uint8_t version = 0;
        stream >> version;
        if ( stream.fail() || version != gameResolutionDecisionFormatVersion ) {
            return false;
        }
        stream >> requestId >> result;
        if ( stream.fail() ) {
            return false;
        }
        return true;
    }

}
