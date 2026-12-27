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

#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <optional>
#include <string>
#include <vector>

#include "battle.h"
#include "battle_command.h"
#include "color.h"
#include "game_mode.h"
#include "mp2.h"
#include "route.h"

class Army;
class IStreamBase;
class OStreamBase;
class Castle;
class Heroes;
class Kingdom;
class Settings;
class Troop;

// Every player decision that can change the game world must be represented as
// an explicit order. Orders are collected without mutating the World and are
// applied later in sequence by Game::ResolveTurnOrders().
enum class OrderType : uint8_t
{
    MoveHero,
    DefaultHeroAction,
    DigArtifact,
    CastSpell,
    ToggleSleep,
    BuildCastle,
    RecruitCastleMonster,
    RecruitCastleHero,
    BuyCastleBoat,
    BuySpellBook,
    MarketplaceTrade,
    DismissHero,
    SetHeroArmy,
    SetHeroArtifacts,
    SetCastleArmy
};

struct PlayerOrder
{
    OrderType type{ OrderType::MoveHero };

    int32_t heroId{ -1 };

    // Move destination or action tile index.
    int32_t tileIndex{ -1 };

    // Spell id for CastSpell orders.
    int32_t spellId{ -1 };
    // Optional pre-selected spell target tile index (for targeted adventure spells).
    int32_t targetIndex{ -1 };

    // Planned path for MoveHero orders.
    std::list<Route::Step> path;
    bool pathShown{ true };

    int32_t objectIndex{ -1 };
    int32_t secondaryIndex{ -1 };
    uint32_t count{ 0 };
    uint32_t count2{ 0 };

    // Serialized sub-state (army or artifact bag) for management orders.
    std::vector<uint8_t> payload;

    // Local identifier used only to match a streamed live management order
    // with its host acknowledgement. Zero for non-live orders.
    uint32_t clientOrderId{ 0 };

    // Destination object snapshot used to detect changed/blocked move targets.
    MP2::MapObjectType destinationObjectType{ MP2::OBJ_NONE };
    PlayerColor destinationObjectOwner{ PlayerColor::NONE };
};

struct TurnOrders
{
    PlayerColor color{ PlayerColor::NONE };
    std::vector<PlayerOrder> orders;

    void clear()
    {
        orders.clear();
    }

    bool empty() const
    {
        return orders.empty();
    }

    // Returns the latest planned hero move for the given hero, if any.
    PlayerOrder * findHeroMove( const int32_t heroId );
    const PlayerOrder * findHeroMove( const int32_t heroId ) const;
};

enum class DecisionType : uint8_t
{
    ButtonChoice,
    IntegerChoice,
    MonsterJoin,
    RecruitMonster,
    MarketplaceTrade,
    MeetingAction,
    TextInput
};

enum class MeetingAction : int32_t
{
    MoveArmyToFirst,
    MoveArmyToSecond,
    SwapArmies,
    MoveArtifactsToFirst,
    MoveArtifactsToSecond,
    SwapArtifacts,
    SyncArmies,
    SyncArtifacts
};

struct DecisionOrder
{
    DecisionType type{ DecisionType::ButtonChoice };
    int32_t value{ 0 };
    int32_t objectIndex{ -1 };
    int32_t secondaryIndex{ -1 };
    uint32_t count{ 0 };
    uint32_t count2{ 0 };
    bool accepted{ false };
    std::vector<uint8_t> payload;
};

enum class ResolutionPromptType : uint8_t
{
    TextButtons = 0,
    SelectCount,
    SelectGoldOrExp,
    ArenaSkill,
    LevelUpSkill,
    RecruitMonster,
    Marketplace,
    Meeting,
    TextInput,
    ObeliskPuzzle,
    ThievesGuild
};

// A high-level interactive resolution prompt forwarded to the owning network
// client. Standard button dialogs and custom selection dialogs share the same
// transport so both are executed by the remote player rather than answered by
// a headless default on the host.
struct ResolutionPrompt
{
    ResolutionPromptType type{ ResolutionPromptType::TextButtons };
    int32_t buttons{ 0 };
    std::string header;
    std::string body;

    int32_t minValue{ 0 };
    int32_t maxValue{ 0 };
    int32_t step{ 1 };
    int32_t selectedValue{ 0 };

    int32_t gold{ 0 };
    int32_t experience{ 0 };
    int32_t totalGold{ 0 };
    int32_t neededExperience{ 0 };

    int32_t heroId{ -1 };
    int32_t secondHeroId{ -1 };
    int32_t primarySkill{ 0 };
    int32_t secondarySkill1{ 0 };
    int32_t secondarySkill2{ 0 };
    int32_t secondaryLevel1{ 0 };
    int32_t secondaryLevel2{ 0 };

    int32_t monsterId{ 0 };
    uint32_t available{ 0 };
    uint32_t maxLength{ 0 };
    bool allowDowngradedMonster{ false };
    bool fromTradingPost{ false };
    bool multiLine{ false };
};

struct ResolvedBattle
{
    PlayerColor playerColor{ PlayerColor::NONE };
    OrderType initiatingOrderType{ OrderType::MoveHero };
    int32_t initiatingHeroId{ -1 };

    Battle::Trace trace;
    Battle::Result result;
};

struct TurnResolutionResult
{
    std::vector<int32_t> blockedHeroIds;
    std::vector<DecisionOrder> decisions;
    std::vector<ResolvedBattle> battles;

    bool isPathBlocked( const int32_t heroId ) const;
};

// Forwards live battle setup/entry events to a registered local observer
// (for example a spectator broadcaster) during turn resolution.
class BattleTraceObserverScope final
{
public:
    explicit BattleTraceObserverScope( const Battle::TraceObserver * observer );
    ~BattleTraceObserverScope();

    BattleTraceObserverScope( const BattleTraceObserverScope & ) = delete;
    BattleTraceObserverScope & operator=( const BattleTraceObserverScope & ) = delete;

private:
    const Battle::TraceObserver * _previousObserver{ nullptr };
};

const Battle::TraceObserver * activeBattleTraceObserver();

// Observes movement of non-interactive (authoritative) hero orders so a
// network host can stream queued turn movement animations to waiting clients.
struct HeroMoveObserver
{
    std::function<void( PlayerColor, const PlayerOrder & )> onMoveStart;
    std::function<void( PlayerColor, const PlayerOrder & )> onMoveEnd;
};

class HeroMoveObserverScope final
{
public:
    explicit HeroMoveObserverScope( const HeroMoveObserver * observer );
    ~HeroMoveObserverScope();

    HeroMoveObserverScope( const HeroMoveObserverScope & ) = delete;
    HeroMoveObserverScope & operator=( const HeroMoveObserverScope & ) = delete;

private:
    const HeroMoveObserver * _previousObserver{ nullptr };
};

const HeroMoveObserver * activeHeroMoveObserver();

// Supplies explicit battle command orders during turn resolution.
class BattleCommandProviderScope final
{
public:
    explicit BattleCommandProviderScope( const Battle::CommandProvider * provider );
    ~BattleCommandProviderScope();

    BattleCommandProviderScope( const BattleCommandProviderScope & ) = delete;
    BattleCommandProviderScope & operator=( const BattleCommandProviderScope & ) = delete;

private:
    const Battle::CommandProvider * _previousProvider{ nullptr };
};

const Battle::CommandProvider * activeBattleCommandProvider();

class ResolutionOrderScope final
{
public:
    explicit ResolutionOrderScope( const PlayerOrder & order, PlayerColor color );
    ~ResolutionOrderScope();

    ResolutionOrderScope( const ResolutionOrderScope & ) = delete;
    ResolutionOrderScope & operator=( const ResolutionOrderScope & ) = delete;

private:
    const PlayerOrder * _previousOrder{ nullptr };
    PlayerColor _previousColor{ PlayerColor::NONE };
};

// Records a completed battle into the active resolution result. No-op outside
// a resolution scope.
void recordResolvedBattle( const Battle::Trace & trace, const Battle::Result & result );

// Resolution-time decisions are represented as explicit orders. Interactive
// resolution records the chosen values into TurnResolutionResult::decisions;
// headless/provided decisions consume the supplied queue instead of showing UI.
class ResolutionDecisionScope final
{
public:
    explicit ResolutionDecisionScope( TurnResolutionResult & result, const std::vector<DecisionOrder> * providedDecisions = nullptr );
    ~ResolutionDecisionScope();

    ResolutionDecisionScope( const ResolutionDecisionScope & ) = delete;
    ResolutionDecisionScope & operator=( const ResolutionDecisionScope & ) = delete;
};

// Returns an answer immediately when resolution is running headless or with
// provided decisions; returns nullopt when interactive UI should be shown.
std::optional<int> tryResolveDialogButtons( const int buttons, const std::string & header = {}, const std::string & body = {} );

// Allows a network host to forward resolution dialogs to the owning client.
// The returned decision list contains the choices recorded by the remote
// client, or nullopt if forwarding failed.
using ResolutionPromptRequester = std::function<std::optional<std::vector<DecisionOrder>>( const ResolutionPrompt & prompt )>;

class ResolutionPromptRequesterScope final
{
public:
    explicit ResolutionPromptRequesterScope( const ResolutionPromptRequester * requester );
    ~ResolutionPromptRequesterScope();

    ResolutionPromptRequesterScope( const ResolutionPromptRequesterScope & ) = delete;
    ResolutionPromptRequesterScope & operator=( const ResolutionPromptRequesterScope & ) = delete;

private:
    const ResolutionPromptRequester * _previousRequester{ nullptr };
};

std::optional<std::vector<DecisionOrder>> tryRequestResolutionPrompt( const ResolutionPrompt & prompt );

// Records an interactive dialog choice into the active resolution result.
void recordDialogButtonDecision( const int buttons, const int result );

bool consumeResolutionDecision( const DecisionType type, DecisionOrder & decision );
bool isResolutionDecisionRecordingActive();
bool consumeResolutionDecisionSequence( const DecisionType type, std::vector<DecisionOrder> & decisions );
void recordResolutionDecision( const DecisionOrder & decision );
bool isResolutionDecisionAutomationActive();

DecisionOrder makeMeetingActionDecision( const MeetingAction action, const uint32_t keepMonsterId = 0 );
DecisionOrder makeMeetingStateDecision( const Heroes & first, const Heroes & second, const bool artifacts );
bool applyMeetingAction( Heroes & first, Heroes & second, const DecisionOrder & decision );
bool executeMeetingAction( Heroes & first, Heroes & second, const DecisionOrder & decision );

// Computes and stores a planned move for the hero without changing World or
// hero state. Replaces an existing move order for the same hero.
bool collectHeroMoveOrder( TurnOrders & orders, const Heroes & hero, const int32_t destinationIndex );

// Queues a non-movement hero action. Collecting the action never mutates World.
bool collectHeroActionOrder( TurnOrders & orders, const Heroes & hero, const OrderType type, const int32_t tileIndex = -1, const int32_t spellId = -1,
                             const int32_t targetIndex = -1 );

bool removeHeroMoveOrder( TurnOrders & orders, const int32_t heroId );
void removeAllHeroMoveOrders( TurnOrders & orders );

// Returns true if the planned move order path starts at the hero's current
// position and forms a continuous route to its stored destination.
bool isHeroMoveOrderPathValid( const Heroes & hero, const PlayerOrder & order );

// Recomputes or removes active hero move orders whose stored path no longer
// starts at the hero's current position (for example after an authoritative
// live move or another world-state update). Non-movement orders are untouched.
void refreshHeroMoveOrders( TurnOrders & orders );

bool isSimultaneousTurnMode( const Settings & conf );

struct SimultaneousTurnSessionCallbacks
{
    // Collects one human player's orders. Returning anything other than
    // GameMode::END_TURN stops the session.
    std::function<fheroes2::GameMode( PlayerColor, TurnOrders &, bool isFirstLoadedSave )> collectOrders;
    // Optional hook immediately before a player's orders are resolved.
    std::function<void( PlayerColor )> beforeResolve;
    // Optional UI reset hook invoked after restoring the pre-turn snapshot.
    std::function<void()> afterStateRestore;
};

struct SimultaneousTurnSessionResult
{
    fheroes2::GameMode mode{ fheroes2::GameMode::END_TURN };
    std::vector<PlayerColor> collectedColors;
    std::vector<TurnResolutionResult> resolutionResults;
};

// Owns the simultaneous turn window snapshot/restore/resolution lifecycle.
// Gameplay callbacks do not need the UI, so tests can drive this exact path
// headlessly.
SimultaneousTurnSessionResult RunSimultaneousTurnSession( const std::vector<PlayerColor> & humanColors, const bool isLoadedFromSave, const bool interactiveResolution,
                                                          SimultaneousTurnSessionCallbacks callbacks );

// Validates a planned hero move against the current World state. Returns the
// usable path prefix (possibly truncated when blocked); sets 'blocked' to true
// when any part of the planned path is no longer valid.
std::list<Route::Step> prepareHeroMovePath( Heroes & hero, const PlayerOrder & order, bool & blocked );

// Returns true if the moving hero (or the next tile of the planned path) is
// visible for any of the given observer colors. Used to avoid playing movement
// animation for moves hidden in fog.
bool isHeroMoveVisibleForColors( const Heroes & hero, const PlayerOrder & order, PlayerColorsSet colors );

// Active deferred-order collection context. While non-null, UI management
// methods record orders in addition to applying temporary preview changes.
void setActiveOrderCollection( TurnOrders * orders );
TurnOrders * activeOrderCollection();

void recordCastleBuildOrder( const Castle & castle, const uint32_t buildingType );
void recordCastleRecruitMonsterOrder( const Castle & castle, const Troop & troop );
void recordCastleRecruitHeroOrder( const Castle & castle, const Heroes & hero );
void recordCastleBuyBoatOrder( const Castle & castle );
void recordHeroBuySpellBookOrder( const Heroes & hero, const Castle & castle );
void recordMarketplaceTradeOrder( const Kingdom & kingdom, const int resourceFrom, const int resourceTo, const uint32_t countSell, const uint32_t countBuy );
void recordHeroDismissOrder( const Heroes & hero, const int reason );
void recordCastleArmyStateOrder( const Castle & castle );
void recordHeroArmyStateOrder( const Heroes & hero );
void recordHeroArtifactsStateOrder( const Heroes & hero );
void recordCastleArmyBarChange( const Castle & castle, const Heroes * guestHero );

// Applies a validated resource trade to a kingdom. Returns false without
// changing funds when the payment is not affordable.
bool applyMarketplaceTrade( Kingdom & kingdom, const int resourceFrom, const int resourceTo, const uint32_t countSell, const uint32_t countBuy );

// Applies a marketplace trade initiated from a dialog and records the resulting
// order/decision. Returns false when the payment is not affordable.
bool executeMarketplaceTrade( Kingdom & kingdom, const int resourceFrom, const int resourceTo, const uint32_t countSell, const uint32_t countBuy );

// These helpers are the non-UI side of army bar / formation mutations. UI
// dialogs call them so the same mutation path can be exercised by tests.
void setHeroArmySpreadFormation( Heroes & hero, const bool spread );
void setCastleArmySpreadFormation( Castle & castle, const bool spread );
void swapCastleAndHeroArmies( Castle & castle, Heroes & hero );

// Wire/job representation of collected orders. Format is versioned and
// independent from the on-disk savegame format.
constexpr uint8_t turnOrdersFormatVersion = 2;

OStreamBase & operator<<( OStreamBase & stream, const PlayerOrder & order );
IStreamBase & operator>>( IStreamBase & stream, PlayerOrder & order );
OStreamBase & operator<<( OStreamBase & stream, const TurnOrders & orders );
IStreamBase & operator>>( IStreamBase & stream, TurnOrders & orders );

std::vector<uint8_t> serializeTurnOrders( const TurnOrders & orders );
bool deserializeTurnOrders( const std::vector<uint8_t> & buffer, TurnOrders & orders );
