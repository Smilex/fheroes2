/***************************************************************************
 *   fheroes2: https://github.com/ihhub/fheroes2                           *
 *   Copyright (C) 2019 - 2026                                             *
 *                                                                         *
 *   Free Heroes2 Engine: http://sourceforge.net/projects/fheroes2         *
 *   Copyright (C) 2010 by Andrey Afletdinov <fheroes2@gmail.com>          *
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

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <ostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ai_planner.h"
#include "army.h"
#include "army_troop.h"
#include "artifact.h"
#include "battle.h" // IWYU pragma: associated
#include "battle_arena.h"
#include "battle_army.h"
#include "battle_interface.h"
#include "campaign_savedata.h"
#include "captain.h"
#include "castle.h"
#include "dialog.h"
#include "game.h"
#include "game_network.h"
#include "game_session.h"
#include "heroes.h"
#include "heroes_base.h"
#include "kingdom.h"
#include "logging.h"
#include "monster.h"
#include "players.h"
#include "rand.h"
#include "save_format_version.h"
#include "serialize.h"
#include "resource.h"
#include "settings.h"
#include "skill.h"
#include "spell.h"
#include "spell_storage.h"
#include "tools.h"
#include "translations.h"
#include "ui_dialog.h"
#include "world.h"

namespace
{
    bool isArtifactSuitableForTransfer( const Artifact & art )
    {
        return art.isValid() && art.GetID() != Artifact::MAGIC_BOOK;
    }

    std::vector<Artifact *> planArtifactTransfer( const BagArtifacts & winnerBag, BagArtifacts & loserBag )
    {
        size_t availableArtifactSlots = std::count_if( winnerBag.begin(), winnerBag.end(), []( const Artifact & art ) { return !art.isValid(); } );

        std::vector<Artifact *> artifacts;
        artifacts.reserve( availableArtifactSlots );

        std::vector<Artifact *> ultimateArtifacts;
        ultimateArtifacts.reserve( availableArtifactSlots );

        for ( Artifact & art : loserBag ) {
            if ( availableArtifactSlots == 0 ) {
                break;
            }

            if ( !isArtifactSuitableForTransfer( art ) ) {
                continue;
            }

            if ( art.isUltimate() ) {
                ultimateArtifacts.push_back( &art );
            }
            else {
                artifacts.push_back( &art );
            }

            --availableArtifactSlots;
        }

        // Put all the ultimate artifacts at the end.
        artifacts.insert( artifacts.end(), ultimateArtifacts.begin(), ultimateArtifacts.end() );

        return artifacts;
    }

    std::vector<Artifact> getArtifactsToTransfer( const BagArtifacts & winnerBag, BagArtifacts & loserBag )
    {
        std::vector<Artifact> artifacts;
        artifacts.reserve( BagArtifacts::maxCapacity );

        for ( const Artifact * art : planArtifactTransfer( winnerBag, loserBag ) ) {
            assert( art != nullptr && isArtifactSuitableForTransfer( *art ) );

            artifacts.push_back( *art );
        }

        return artifacts;
    }

    void transferArtifacts( BagArtifacts & winnerBag, BagArtifacts & loserBag )
    {
        for ( Artifact * art : planArtifactTransfer( winnerBag, loserBag ) ) {
            assert( art != nullptr && isArtifactSuitableForTransfer( *art ) );

            // Ultimate artifacts never go to the winner.
            if ( !art->isUltimate() ) {
                if ( !winnerBag.PushArtifact( *art ) ) {
                    assert( 0 );
                }
            }

            *art = Artifact::UNKNOWN;
        }
    }

    uint32_t computeBattleSeed( const int32_t mapIndex, const uint32_t mapSeed, const Army & attackingArmy, const Army & defendingArmy )
    {
        uint32_t seed = static_cast<uint32_t>( mapIndex ) + mapSeed;

        for ( size_t i = 0; i < attackingArmy.Size(); ++i ) {
            const Troop * troop = attackingArmy.GetTroop( i );
            if ( troop->isValid() ) {
                Rand::combineSeedWithValueHash( seed, troop->GetID() );
                Rand::combineSeedWithValueHash( seed, troop->GetCount() );
            }
            else {
                Rand::combineSeedWithValueHash( seed, 0 );
            }
        }

        for ( size_t i = 0; i < defendingArmy.Size(); ++i ) {
            const Troop * troop = defendingArmy.GetTroop( i );
            if ( troop->isValid() ) {
                Rand::combineSeedWithValueHash( seed, troop->GetID() );
                Rand::combineSeedWithValueHash( seed, troop->GetCount() );
            }
            else {
                Rand::combineSeedWithValueHash( seed, 0 );
            }
        }

        return seed;
    }

    uint32_t getBattleResult( const uint32_t army )
    {
        if ( army & Battle::RESULT_SURRENDER ) {
            return Battle::RESULT_SURRENDER;
        }
        if ( army & Battle::RESULT_RETREAT ) {
            return Battle::RESULT_RETREAT;
        }
        if ( army & Battle::RESULT_LOSS ) {
            return Battle::RESULT_LOSS;
        }
        if ( army & Battle::RESULT_WINS ) {
            return Battle::RESULT_WINS;
        }

        return 0;
    }

    void eagleEyeSkillAction( HeroBase & hero, const SpellStorage & spells, bool local, Rand::PCG32 & randomGenerator )
    {
        if ( spells.empty() || !hero.HaveSpellBook() )
            return;

        SpellStorage new_spells;
        new_spells.reserve( 10 );

        const Skill::Secondary eagleeye( Skill::Secondary::EAGLE_EYE, hero.GetLevelSkill( Skill::Secondary::EAGLE_EYE ) );

        // filter spells
        for ( const Spell & sp : spells ) {
            if ( hero.HaveSpell( sp ) ) {
                continue;
            }

            switch ( eagleeye.Level() ) {
            case Skill::Level::BASIC:
                // 20%
                if ( 3 > sp.Level() && eagleeye.GetValue() >= Rand::GetWithGen( 1, 100, randomGenerator ) )
                    new_spells.push_back( sp );
                break;
            case Skill::Level::ADVANCED:
                // 30%
                if ( 4 > sp.Level() && eagleeye.GetValue() >= Rand::GetWithGen( 1, 100, randomGenerator ) )
                    new_spells.push_back( sp );
                break;
            case Skill::Level::EXPERT:
                // 40%
                if ( 5 > sp.Level() && eagleeye.GetValue() >= Rand::GetWithGen( 1, 100, randomGenerator ) )
                    new_spells.push_back( sp );
                break;
            default:
                break;
            }
        }

        // add new spell
        if ( local ) {
            for ( const Spell & sp : new_spells ) {
                std::string msg = _( "Through eagle-eyed observation, %{name} is able to learn the magic spell %{spell}." );
                StringReplace( msg, "%{name}", hero.GetName() );
                StringReplace( msg, "%{spell}", sp.GetName() );
                Game::PlayPickupSound();

                const fheroes2::SpellDialogElement spellUI( sp, &hero );
                fheroes2::showStandardTextMessage( {}, std::move( msg ), Dialog::OK, { &spellUI } );
            }
        }

        hero.AppendSpellsToBook( new_spells, true );
    }

    void necromancySkillAction( HeroBase & hero, const uint32_t enemyTroopsKilled, const bool isControlHuman )
    {
        Army & army = hero.GetArmy();

        if ( 0 == enemyTroopsKilled || ( army.isFullHouse() && !army.HasMonster( Monster::SKELETON ) ) )
            return;

        const uint32_t necromancyPercent = GetNecromancyPercent( hero );

        const uint32_t raiseCount = std::max<uint32_t>( ( enemyTroopsKilled * necromancyPercent ) / 100, 1U );
        army.JoinTroop( Monster::SKELETON, raiseCount, false );

        if ( isControlHuman ) {
            Battle::Arena::DialogBattleNecromancy( raiseCount );
        }

        DEBUG_LOG( DBG_BATTLE, DBG_TRACE, "raise: " << raiseCount << " skeletons" )
    }

    Kingdom * getKingdomOfCommander( const HeroBase * commander )
    {
        if ( commander == nullptr ) {
            return nullptr;
        }

        if ( commander->isHeroes() ) {
            const Heroes * hero = dynamic_cast<const Heroes *>( commander );
            assert( hero != nullptr );

            return &hero->GetKingdom();
        }

        if ( commander->isCaptain() ) {
            const Captain * captain = dynamic_cast<const Captain *>( commander );
            assert( captain != nullptr );

            return &world.GetKingdom( captain->GetColor() );
        }

        assert( 0 );
        return nullptr;
    }

    template <typename T>
    std::vector<uint8_t> serializeBattleObject( const T & object )
    {
        RWStreamBuf buffer;
        buffer.setBigendian( true );

        const uint16_t previousVersion = Game::GetVersionOfCurrentSaveFile();
        Game::SetVersionOfCurrentSaveFile( CURRENT_FORMAT_VERSION );
        buffer << object;
        Game::SetVersionOfCurrentSaveFile( previousVersion );

        if ( buffer.fail() ) {
            return {};
        }

        return buffer.getRaw( 0 );
    }

    template <typename T>
    bool deserializeBattleObject( const std::vector<uint8_t> & buffer, T & object )
    {
        if ( buffer.empty() ) {
            return false;
        }

        ROStreamBuf stream( buffer );
        stream.setBigendian( true );

        const uint16_t previousVersion = Game::GetVersionOfCurrentSaveFile();
        Game::SetVersionOfCurrentSaveFile( CURRENT_FORMAT_VERSION );
        stream >> object;
        Game::SetVersionOfCurrentSaveFile( previousVersion );

        return !stream.fail() && stream.getRaw( 0 ).empty();
    }

    struct LoadedBattleSetup
    {
        std::unique_ptr<Heroes> attackerHero;
        std::unique_ptr<Heroes> defenderHero;
        std::unique_ptr<Castle> castle;
        std::unique_ptr<Army> attackerArmyStorage;
        std::unique_ptr<Army> defenderArmyStorage;
        Army * attackingArmy{ nullptr };
        Army * defendingArmy{ nullptr };

        bool load( const Battle::Setup & setup )
        {
            if ( setup.tileIndex < 0 ) {
                return false;
            }

            if ( !setup.castle.empty() ) {
                castle = std::make_unique<Castle>();
                if ( !deserializeBattleObject( setup.castle, *castle ) ) {
                    return false;
                }
            }

            const auto resolveArmy = [&]( const Battle::CommanderKind kind, const std::vector<uint8_t> & heroBytes, const std::vector<uint8_t> & armyBytes,
                                          bool useCastleArmy, std::unique_ptr<Heroes> & heroStorage, std::unique_ptr<Army> & armyStorage ) -> Army * {
                if ( kind == Battle::CommanderKind::Hero ) {
                    heroStorage = std::make_unique<Heroes>();
                    if ( !deserializeBattleObject( heroBytes, *heroStorage ) ) {
                        return nullptr;
                    }
                    return &heroStorage->GetArmy();
                }

                if ( kind == Battle::CommanderKind::Captain ) {
                    if ( !useCastleArmy || castle == nullptr ) {
                        return nullptr;
                    }
                    return &castle->GetArmy();
                }

                armyStorage = std::make_unique<Army>();
                if ( !deserializeBattleObject( armyBytes, *armyStorage ) ) {
                    return nullptr;
                }
                return armyStorage.get();
            };

            attackingArmy = resolveArmy( setup.attackerCommander, setup.attackerHero, setup.attackerArmy, false, attackerHero, attackerArmyStorage );
            defendingArmy = resolveArmy( setup.defenderCommander, setup.defenderHero, setup.defenderArmy, true, defenderHero, defenderArmyStorage );
            return attackingArmy != nullptr && defendingArmy != nullptr && attackingArmy->isValid() && defendingArmy->isValid();
        }
    };

    Battle::CommanderKind getCommanderKind( const HeroBase * commander )
    {
        if ( commander == nullptr ) {
            return Battle::CommanderKind::None;
        }
        if ( commander->isHeroes() ) {
            return Battle::CommanderKind::Hero;
        }
        if ( commander->isCaptain() ) {
            return Battle::CommanderKind::Captain;
        }

        return Battle::CommanderKind::None;
    }

    Battle::Setup captureBattleSetup( const Army & attackingArmy, const Army & defendingArmy, const int32_t tileIndex )
    {
        Battle::Setup setup;
        setup.tileIndex = tileIndex;

        const HeroBase * attackingCommander = attackingArmy.GetCommander();
        const HeroBase * defendingCommander = defendingArmy.GetCommander();

        setup.attackerCommander = getCommanderKind( attackingCommander );
        setup.defenderCommander = getCommanderKind( defendingCommander );
        setup.attackerColor = attackingArmy.GetColor();
        setup.defenderColor = defendingArmy.GetColor();
        setup.attackerArmy = serializeBattleObject( attackingArmy );
        setup.defenderArmy = serializeBattleObject( defendingArmy );

        if ( attackingCommander != nullptr && attackingCommander->isHeroes() ) {
            setup.attackerHero = serializeBattleObject( static_cast<const Heroes &>( *attackingCommander ) );
        }
        if ( defendingCommander != nullptr && defendingCommander->isHeroes() ) {
            setup.defenderHero = serializeBattleObject( static_cast<const Heroes &>( *defendingCommander ) );
        }

        const Castle * castle = world.getCastleEntrance( Maps::GetPoint( tileIndex ) );
        if ( castle == nullptr && defendingCommander != nullptr ) {
            castle = defendingCommander->inCastle();
        }
        if ( castle != nullptr ) {
            setup.castle = serializeBattleObject( *castle );
        }

        return setup;
    }

    void restoreFundsOfCommandersKingdom( const HeroBase * commander, const Funds & initialFunds )
    {
        Kingdom * kingdom = getKingdomOfCommander( commander );
        assert( kingdom != nullptr );

        const Funds fundsDiff = kingdom->GetFunds() - initialFunds;
        assert( kingdom->AllowPayment( fundsDiff ) );

        kingdom->OddFundsResource( fundsDiff );

        assert( kingdom->GetFunds() == initialFunds );
    }
}

Battle::Result Battle::Loader( Army & attackingArmy, Army & defendingArmy, const int32_t tileIndex, Trace * trace, const TraceObserver * observer,
                              const CommandProvider * commandProvider )
{
    Result result;

    // Validate the arguments - check if battle should even load
    if ( !attackingArmy.isValid() || !defendingArmy.isValid() ) {
        // Check second army first so attacker would win by default
        if ( !defendingArmy.isValid() ) {
            result.attacker = RESULT_WINS;
            DEBUG_LOG( DBG_BATTLE, DBG_WARN, "Invalid battle detected! Index " << tileIndex << ", Army: " << defendingArmy.String() )
        }
        else {
            result.defender = RESULT_WINS;
            DEBUG_LOG( DBG_BATTLE, DBG_WARN, "Invalid battle detected! Index " << tileIndex << ", Army: " << attackingArmy.String() )
        }
        return result;
    }

    HeroBase * attackingArmyCommander = attackingArmy.GetCommander();
    if ( attackingArmyCommander ) {
        attackingArmyCommander->ActionPreBattle();

        if ( attackingArmy.isControlAI() ) {
            AI::Planner::HeroesPreBattle( *attackingArmyCommander, true );
        }
    }

    const uint32_t attackingArmyCommanderInitialSpellPoints = [attackingArmyCommander]() -> uint32_t {
        if ( attackingArmyCommander == nullptr ) {
            return 0;
        }

        return attackingArmyCommander->GetSpellPoints();
    }();

    const Funds attackingKingdomInitialFunds = [attackingArmyCommander]() -> Funds {
        const Kingdom * kingdom = getKingdomOfCommander( attackingArmyCommander );
        if ( kingdom == nullptr ) {
            return {};
        }

        return kingdom->GetFunds();
    }();

    HeroBase * defendingArmyCommander = defendingArmy.GetCommander();
    if ( defendingArmyCommander ) {
        defendingArmyCommander->ActionPreBattle();

        if ( defendingArmy.isControlAI() ) {
            AI::Planner::HeroesPreBattle( *defendingArmyCommander, false );
        }
    }

    const uint32_t defendingArmyCommanderInitialSpellPoints = [defendingArmyCommander]() -> uint32_t {
        if ( defendingArmyCommander == nullptr ) {
            return 0;
        }

        return defendingArmyCommander->GetSpellPoints();
    }();

    const Funds defendingKingdomInitialFunds = [defendingArmyCommander]() -> Funds {
        const Kingdom * kingdom = getKingdomOfCommander( defendingArmyCommander );
        if ( kingdom == nullptr ) {
            return {};
        }

        return kingdom->GetFunds();
    }();

    const bool isHumanBattle = attackingArmy.isControlHuman() || defendingArmy.isControlHuman();

    const Settings & conf = Settings::Get();

    const bool previousBattleInterfaceOverride = Game::isBattleInterfaceOverride();
    struct BattleInterfaceOverrideRestorer
    {
        bool previous;

        ~BattleInterfaceOverrideRestorer()
        {
            Game::setBattleInterfaceOverride( previous );
        }
    };
    const BattleInterfaceOverrideRestorer battleInterfaceOverrideRestorer{ previousBattleInterfaceOverride };

    const auto evaluateShowBattle = [&attackingArmy, &defendingArmy, &conf, isHumanBattle]() {
        bool show = ( !Game::isHeadlessMode() || Game::isBattleInterfaceOverride() ) && !conf.BattleAutoResolve() && isHumanBattle;

#ifdef WITH_DEBUG
        if ( !show && ( !Game::isHeadlessMode() || Game::isBattleInterfaceOverride() ) ) {
            // The battle is always shown either in battle debugging mode ...
            if ( IS_DEBUG( DBG_BATTLE, DBG_TRACE ) ) {
                show = true;
            }
            // ... or when any of the participating human players are controlled by AI.
            // Never show battle during auto playtest mode.
            else if ( !conf.IsGameType( Game::TYPE_AUTO_PLAYTEST ) ) {
                const Player * attackingPlayer = Players::Get( attackingArmy.GetColor() );
                const Player * defendingPlayer = Players::Get( defendingArmy.GetColor() );

                if ( ( attackingPlayer != nullptr && attackingPlayer->isAIAutoControlMode() )
                     || ( defendingPlayer != nullptr && defendingPlayer->isAIAutoControlMode() ) ) {
                    show = true;
                }
            }
        }
#endif

        return show;
    };

    bool showBattle = false;
    bool forceShowBattleOnRestart = false;

    const uint32_t battleSeed = computeBattleSeed( tileIndex, world.GetMapSeed(), attackingArmy, defendingArmy );

    if ( trace != nullptr ) {
        trace->battleSeed = battleSeed;
    }

    while ( true ) {
        if ( trace != nullptr ) {
            trace->clear();
        }

        if ( trace != nullptr || observer != nullptr ) {
            const Setup setup = captureBattleSetup( attackingArmy, defendingArmy, tileIndex );
            if ( trace != nullptr ) {
                trace->setup = setup;
            }
            if ( observer != nullptr && observer->onSetup ) {
                observer->onSetup( battleSeed, setup );
            }
        }

        showBattle = forceShowBattleOnRestart || evaluateShowBattle();

        Rand::PCG32 randomGenerator( battleSeed );
        Arena arena( attackingArmy, defendingArmy, tileIndex, showBattle, randomGenerator );
        if ( trace != nullptr ) {
            arena.setTrace( trace );
        }
        if ( observer != nullptr ) {
            arena.setTraceObserver( observer );
        }
        if ( commandProvider != nullptr ) {
            arena.setCommandProvider( commandProvider );
        }

        DEBUG_LOG( DBG_BATTLE, DBG_INFO, "attacking army: " << attackingArmy.String() )
        DEBUG_LOG( DBG_BATTLE, DBG_INFO, "defending army: " << defendingArmy.String() )

        while ( arena.BattleValid() ) {
            arena.Turns();
        }
        result = arena.GetResult();

        if ( observer != nullptr && observer->onResult ) {
            observer->onResult( result );
        }

        HeroBase * const winnerHero = ( result.attacker & RESULT_WINS ? attackingArmyCommander : ( result.defender & RESULT_WINS ? defendingArmyCommander : nullptr ) );
        HeroBase * const loserHero = ( result.attacker & RESULT_LOSS ? attackingArmyCommander : ( result.defender & RESULT_LOSS ? defendingArmyCommander : nullptr ) );

        const bool isLoserHeroAbandoned = !( ( result.attacker & RESULT_LOSS ? result.attacker : result.defender ) & ( RESULT_RETREAT | RESULT_SURRENDER ) );
        const bool shouldTransferArtifacts = ( winnerHero != nullptr && loserHero != nullptr && winnerHero->isHeroes() && loserHero->isHeroes() && isLoserHeroAbandoned );

        if ( showBattle ) {
            const bool clearMessageLog = ( result.attacker & ( RESULT_RETREAT | RESULT_SURRENDER ) ) || ( result.defender & ( RESULT_RETREAT | RESULT_SURRENDER ) );
            arena.FadeArena( clearMessageLog );
        }

        const bool isRemoteBattleWatchedByHost = Game::isNetworkHost() && Game::isHeadlessMode()
                                                 && Game::activeNetworkHostSession() != nullptr
                                                 && Game::activeNetworkHostSession()->localColor() != attackingArmy.GetColor()
                                                 && Game::activeNetworkHostSession()->localColor() != defendingArmy.GetColor();
        if ( isHumanBattle && !isRemoteBattleWatchedByHost
             && arena.DialogBattleSummary( result,
                                           shouldTransferArtifacts ? getArtifactsToTransfer( winnerHero->GetBagArtifacts(), loserHero->GetBagArtifacts() )
                                                                   : std::vector<Artifact>{},
                                           !showBattle ) ) {
            // If dialog returns true we will restart battle in manual mode
            showBattle = true;
            forceShowBattleOnRestart = true;

            // Reset the state of army commanders and the state of their kingdoms' finances (one of them could spend gold to surrender, and the other could accept this
            // gold). Please note that heroes can also surrender to castle captains.
            if ( attackingArmyCommander ) {
                attackingArmyCommander->SetSpellPoints( attackingArmyCommanderInitialSpellPoints );

                restoreFundsOfCommandersKingdom( attackingArmyCommander, attackingKingdomInitialFunds );
            }
            if ( defendingArmyCommander ) {
                defendingArmyCommander->SetSpellPoints( defendingArmyCommanderInitialSpellPoints );

                restoreFundsOfCommandersKingdom( defendingArmyCommander, defendingKingdomInitialFunds );
            }

            continue;
        }

        if ( loserHero != nullptr && isLoserHeroAbandoned ) {
            // If the losing hero did not escape or surrender, and the winning army also has a hero, then the winning hero can capture some artifacts
            if ( winnerHero != nullptr && shouldTransferArtifacts ) {
                BagArtifacts & winnerBag = winnerHero->GetBagArtifacts();

                transferArtifacts( winnerBag, loserHero->GetBagArtifacts() );

                const auto assembledArtifacts = winnerBag.assembleArtifactSetIfPossible();

                if ( winnerHero->isControlHuman() ) {
                    std::for_each( assembledArtifacts.begin(), assembledArtifacts.end(), Dialog::ArtifactSetAssembled );
                }
            }

            if ( loserHero->isControlAI() ) {
                const Heroes * loserAdventureHero = dynamic_cast<const Heroes *>( loserHero );
                if ( loserAdventureHero != nullptr && conf.isCampaignGameType() ) {
                    Campaign::CampaignSaveData::Get().setEnemyDefeatedAward( loserAdventureHero->GetID() );
                }
            }
        }

        arena.getAttackingForce().syncOriginalArmy();
        arena.getDefendingForce().syncOriginalArmy();

        if ( attackingArmyCommander ) {
            attackingArmyCommander->ActionAfterBattle();
        }
        if ( defendingArmyCommander ) {
            defendingArmyCommander->ActionAfterBattle();
        }

        if ( winnerHero && loserHero && winnerHero->GetLevelSkill( Skill::Secondary::EAGLE_EYE ) && loserHero->isHeroes() ) {
            eagleEyeSkillAction( *winnerHero, arena.GetUsedSpells(), winnerHero->isControlHuman(), randomGenerator );
        }

        if ( winnerHero && winnerHero->GetLevelSkill( Skill::Secondary::NECROMANCY ) ) {
            necromancySkillAction( *winnerHero, result.numOfDeadUnitsForNecromancy, winnerHero->isControlHuman() );
        }

        break;
    }

    DEBUG_LOG( DBG_BATTLE, DBG_INFO, "attacking army: " << attackingArmy.String() )
    DEBUG_LOG( DBG_BATTLE, DBG_INFO, "defending army: " << defendingArmy.String() )

    attackingArmy.resetInvalidMonsters();
    defendingArmy.resetInvalidMonsters();

    DEBUG_LOG( DBG_BATTLE, DBG_INFO,
               "attacker: " << ( result.attacker & RESULT_WINS ? "wins" : "loss" ) << ", defender: " << ( result.defender & RESULT_WINS ? "wins" : "loss" ) )

    return result;
}

Battle::Result Battle::Replay( Army & attackingArmy, Army & defendingArmy, const int32_t tileIndex, const Trace & trace, const bool showInterface )
{
    Result result;

    if ( !attackingArmy.isValid() || !defendingArmy.isValid() ) {
        return result;
    }

    Rand::PCG32 randomGenerator( trace.battleSeed );
    Arena arena( attackingArmy, defendingArmy, tileIndex, showInterface, randomGenerator );
    arena.setSpectatorMode( showInterface );

    arena.replayTrace( trace );
    result = arena.GetResult();

    arena.getAttackingForce().syncOriginalArmy();
    arena.getDefendingForce().syncOriginalArmy();

    attackingArmy.resetInvalidMonsters();
    defendingArmy.resetInvalidMonsters();

    return result;
}

Battle::Result Battle::Replay( const Trace & trace, const bool showInterface )
{
    Result result;

    LoadedBattleSetup loaded;
    if ( !loaded.load( trace.setup ) ) {
        return result;
    }

    Rand::PCG32 randomGenerator( trace.battleSeed );
    Arena arena( *loaded.attackingArmy, *loaded.defendingArmy, trace.setup.tileIndex, showInterface, randomGenerator, loaded.castle.get() );
    arena.setSpectatorMode( showInterface );

    arena.replayTrace( trace );
    result = arena.GetResult();

    arena.getAttackingForce().syncOriginalArmy();
    arena.getDefendingForce().syncOriginalArmy();

    loaded.attackingArmy->resetInvalidMonsters();
    loaded.defendingArmy->resetInvalidMonsters();

    return result;
}

bool Battle::ShowBattleSummary( const Trace & trace, const Result & result, const bool allowToRestart )
{
    LoadedBattleSetup loaded;
    if ( !loaded.load( trace.setup ) ) {
        return false;
    }

    Rand::PCG32 randomGenerator( trace.battleSeed );
    Arena arena( *loaded.attackingArmy, *loaded.defendingArmy, trace.setup.tileIndex, false, randomGenerator, loaded.castle.get() );
    arena.setSpectatorMode( true );
    arena.replayTrace( trace );

    return arena.DialogBattleSummary( result, {}, allowToRestart );
}

Battle::Result Battle::RunInteractiveSnapshot( const Trace & setupTrace, std::vector<CommandBatch> & batches, const PlayerColor ownerColor,
                                               const TraceObserver * observer )
{
    Result result;

    LoadedBattleSetup loaded;
    if ( !loaded.load( setupTrace.setup ) ) {
        return result;
    }

    const bool showInterface = !Game::isHeadlessMode();
    Rand::PCG32 randomGenerator( setupTrace.battleSeed );
    Arena arena( *loaded.attackingArmy, *loaded.defendingArmy, setupTrace.setup.tileIndex, showInterface, randomGenerator, loaded.castle.get() );
    if ( showInterface ) {
        arena.enableAutoCombatExcept( ownerColor );
    }

    CommandBatchObserver batchObserver = [&batches]( const CommandBatch & batch ) { batches.push_back( batch ); };
    arena.setCommandBatchObserver( &batchObserver );
    if ( observer != nullptr ) {
        arena.setTraceObserver( observer );
    }

    while ( arena.BattleValid() ) {
        arena.Turns();
    }

    result = arena.GetResult();
    if ( observer != nullptr && observer->onResult ) {
        observer->onResult( result );
    }
    if ( showInterface ) {
        arena.FadeArena( false );
        arena.DialogBattleSummary( result, {}, false );
    }

    return result;
}

struct Battle::InteractiveSession::Impl
{
    explicit Impl( const bool showInterface_ )
        : showInterface( showInterface_ )
    {}

    bool showInterface{ false };
    bool started{ false };
    bool finished{ false };
    uint32_t currentUnitUid{ 0 };
    LoadedBattleSetup loaded;
    std::unique_ptr<Rand::PCG32> randomGenerator;
    std::unique_ptr<Arena> arena;
};

Battle::InteractiveSession::InteractiveSession( const bool showInterface )
    : _impl( std::make_unique<Impl>( showInterface ) )
{}

Battle::InteractiveSession::~InteractiveSession() = default;

bool Battle::InteractiveSession::start( const Trace & setupTrace )
{
    if ( _impl->started || !_impl->loaded.load( setupTrace.setup ) ) {
        return false;
    }

    _impl->randomGenerator = std::make_unique<Rand::PCG32>( setupTrace.battleSeed );
    _impl->arena = std::make_unique<Arena>( *_impl->loaded.attackingArmy, *_impl->loaded.defendingArmy, setupTrace.setup.tileIndex, _impl->showInterface,
                                            *_impl->randomGenerator, _impl->loaded.castle.get() );
    _impl->arena->prepareReplay();
    _impl->started = true;
    _impl->finished = false;
    _impl->currentUnitUid = 0;

    for ( const TraceEntry & entry : setupTrace.entries ) {
        if ( !feed( entry ) ) {
            return false;
        }
    }

    return true;
}

bool Battle::InteractiveSession::feed( const TraceEntry & entry )
{
    if ( !_impl->started || _impl->finished || !_impl->arena ) {
        return false;
    }

    _impl->arena->applyTraceEntry( entry );
    _impl->arena->finalizeReplay();

    if ( !_impl->arena->BattleValid() ) {
        _impl->finished = true;
    }

    return true;
}

bool Battle::InteractiveSession::prepareTurn( const uint32_t turnNumber, const uint32_t unitUid, const PlayerColor lastActiveUnitArmyColor )
{
    if ( !_impl->started || !_impl->arena || !_impl->arena->prepareInteractiveTurn( turnNumber, unitUid, lastActiveUnitArmyColor ) ) {
        return false;
    }

    _impl->currentUnitUid = unitUid;
    return true;
}

bool Battle::InteractiveSession::collectTurnActions( Actions & actions )
{
    if ( !_impl->started || !_impl->arena ) {
        return false;
    }

    Battle::Unit * unit = _impl->arena->GetTroopUID( _impl->currentUnitUid );
    if ( unit == nullptr || !unit->isValid() ) {
        return false;
    }

    actions.clear();

    if ( Battle::Interface * interface = _impl->arena->GetInterface(); interface != nullptr ) {
        Actions pendingActions;
        interface->getPendingActions( pendingActions );
        if ( !pendingActions.empty() ) {
            actions = std::move( pendingActions );
            return true;
        }
    }

    if ( ( unit->GetCurrentControl() & CONTROL_AI ) || _impl->arena->isQuickCombatResolved() || _impl->arena->AutoCombatInProgress() ) {
        _impl->arena->planAutomaticTurn( *unit, actions );
    }
    else if ( Battle::Interface * interface = _impl->arena->GetInterface(); interface != nullptr ) {
        interface->HumanTurn( *unit, actions );
    }
    else {
        _impl->arena->planAutomaticTurn( *unit, actions );
    }

    if ( actions.empty() ) {
        actions.emplace_back( Command::SKIP, unit->GetUID() );
    }

    return true;
}

bool Battle::InteractiveSession::isStarted() const
{
    return _impl->started;
}

bool Battle::InteractiveSession::isFinished() const
{
    return _impl->finished;
}

bool Battle::InteractiveSession::isQuickCombatResolved() const
{
    return _impl->arena != nullptr && _impl->arena->isQuickCombatResolved();
}

const Battle::Result & Battle::InteractiveSession::getResult() const
{
    static const Result emptyResult;
    if ( _impl->arena == nullptr ) {
        return emptyResult;
    }
    return _impl->arena->GetResult();
}

void Battle::InteractiveSession::showResult( const Result & result, const bool showSummary ) const
{
    if ( !_impl->arena || !_impl->showInterface ) {
        return;
    }

    _impl->arena->FadeArena( false );
    if ( showSummary ) {
        _impl->arena->DialogBattleSummary( result, {}, false );
    }
}

struct Battle::SpectatorSession::Impl
{
    explicit Impl( const bool showInterface_ )
        : showInterface( showInterface_ )
    {}

    bool showInterface{ false };
    bool started{ false };
    bool finished{ false };
    LoadedBattleSetup loaded;
    std::unique_ptr<Rand::PCG32> randomGenerator;
    std::unique_ptr<Arena> arena;
};

Battle::SpectatorSession::SpectatorSession( const bool showInterface )
    : _impl( std::make_unique<Impl>( showInterface ) )
{}

Battle::SpectatorSession::~SpectatorSession() = default;

bool Battle::SpectatorSession::start( const Trace & trace )
{
    if ( _impl->started || !_impl->loaded.load( trace.setup ) ) {
        return false;
    }

    _impl->randomGenerator = std::make_unique<Rand::PCG32>( trace.battleSeed );
    _impl->arena = std::make_unique<Arena>( *_impl->loaded.attackingArmy, *_impl->loaded.defendingArmy, trace.setup.tileIndex, _impl->showInterface,
                                            *_impl->randomGenerator, _impl->loaded.castle.get() );
    _impl->arena->setSpectatorMode( true );
    _impl->arena->prepareReplay();
    _impl->started = true;
    _impl->finished = false;

    for ( const TraceEntry & entry : trace.entries ) {
        if ( !feed( entry ) ) {
            return false;
        }
    }

    return true;
}

bool Battle::SpectatorSession::feed( const TraceEntry & entry )
{
    if ( !_impl->started || _impl->finished ) {
        return false;
    }

    _impl->arena->applyTraceEntry( entry );
    _impl->arena->finalizeReplay();

    if ( !_impl->arena->BattleValid() ) {
        _impl->finished = true;
    }

    return true;
}

bool Battle::SpectatorSession::feed( const std::vector<TraceEntry> & entries )
{
    if ( !_impl->started || _impl->finished ) {
        return false;
    }

    for ( const TraceEntry & entry : entries ) {
        if ( !feed( entry ) ) {
            return false;
        }
    }

    return true;
}

bool Battle::SpectatorSession::isStarted() const
{
    return _impl->started;
}

bool Battle::SpectatorSession::isFinished() const
{
    return _impl->finished;
}

bool Battle::SpectatorSession::isQuickCombatResolved() const
{
    if ( !_impl->arena ) {
        return false;
    }
    return _impl->arena->isQuickCombatResolved();
}

const Battle::Result & Battle::SpectatorSession::getResult() const
{
    static const Result emptyResult;
    if ( !_impl->arena ) {
        return emptyResult;
    }
    return _impl->arena->GetResult();
}

uint32_t Battle::Result::getAttackerResult() const
{
    return getBattleResult( attacker );
}

uint32_t Battle::Result::getDefenderResult() const
{
    return getBattleResult( defender );
}

bool Battle::Result::isAttackerWin() const
{
    return ( attacker & RESULT_WINS ) != 0;
}

bool Battle::Result::isDefenderWin() const
{
    return ( defender & RESULT_WINS ) != 0;
}
