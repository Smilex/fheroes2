/***************************************************************************
 *   fheroes2: https://github.com/ihhub/fheroes2                           *
 *   Copyright (C) 2019 - 2026                                             *
 *                                                                         *
 *   Free Heroes2 Engine: http://sourceforge.net/projects/fheroes2         *
 *   Copyright (C) 2009 by Andrey Afletdinov <fheroes2@gmail.com>          *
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
#include <string>

#include "color.h"
#include "game_mode.h"

class Players;
struct DecisionOrder;
struct TurnOrders;
struct TurnResolutionResult;
class Army;
class Heroes;
class Castle;

namespace Maps
{
    struct FileInfo;
}

namespace Battle
{
    struct Result;
}

namespace Game
{
    enum
    {
        TYPE_MENU = 0,
        TYPE_STANDARD = 0x01,
        TYPE_CAMPAIGN = 0x02,
        TYPE_HOTSEAT = 0x04,
        TYPE_NETWORK = 0x08,
        TYPE_BATTLEONLY = 0x10,
        // This is mode used for automatic map playtesting.
        TYPE_AUTO_PLAYTEST = 0x20,
        // Two-human hot-seat games where both players submit orders blindly for the same turn.
        TYPE_SIMULTANEOUS = 0x40,

        // TYPE_LOADFILE used in the Settings::LoadedGameVersion, if you change that value,
        // change in that function as well.
        TYPE_LOADFILE = 0x80,
        TYPE_MULTI = TYPE_HOTSEAT | TYPE_NETWORK
    };

    void runMainGameLoop();

    // When enabled, UI-only effects (focus widgets, radar redraws, dialogs, sounds)
    // are skipped so headless test harnesses can exercise gameplay code paths.
    bool isHeadlessMode();
    void setHeadlessMode( const bool enable );

    // During authoritative network resolution the host is normally headless,
    // but a local human battle participant still needs the battle UI and
    // summary dialogs. This narrow override is active only for that battle.
    bool isBattleInterfaceOverride();
    void setBattleInterfaceOverride( const bool enable );

    // When enabled, local live-move preview animation must not resolve
    // battles or mutate the world. Used by network clients before the host
    // sends the authoritative post-battle state.
    bool isNetworkPreviewMode();
    void setNetworkPreviewMode( const bool enable );
    bool isNetworkPreviewBattle();

    // When enabled, hero movement playback ignores local input that would stop
    // the hero early. Used while the host plays a remote player's live move.
    bool isNetworkLiveMoveInputLocked();
    void setNetworkLiveMoveInputLocked( const bool enable );
    bool shouldStopHeroMovementOnInput();

    // When enabled, a remote live-move preview animation yields as soon as the
    // local player provides input so the authoritative state update can be
    // applied without a visible stall.
    bool isNetworkLiveMovePreviewInterruptible();
    void setNetworkLiveMovePreviewInterruptible( const bool enable );
    void markNetworkLiveMovePreviewInterrupted();
    bool consumeNetworkLiveMovePreviewInterrupted();

    // Single entry point for applying one player's collected turn orders.
    // In interactive mode it animates movement; in headless mode it executes the
    // same gameplay movement/action calls without display/UI interaction.
    fheroes2::GameMode ResolveTurnOrders( const TurnOrders & orders, TurnResolutionResult & result, const bool interactive = true,
                                          const std::vector<DecisionOrder> * providedDecisions = nullptr, const bool allowCameraMovement = true );

    // Re-applies only the management-order mutations from a player's current
    // local order-collection preview without recording new orders. Used after an
    // authoritative world-state refresh during order collection.
    void ReapplyCollectedOrderPreview( const TurnOrders & orders );

    // Battle entry point used during turn resolution. Records the battle setup,
    // command trace and outcome into the active TurnResolutionResult before
    // returning the normal Battle::Result.
    Battle::Result BattleLoader( Army & attackingArmy, Army & defendingArmy, const int32_t tileIndex );

    fheroes2::GameMode MainMenu( const bool isFirstGameRun );
    fheroes2::GameMode NewGame( const bool isProbablyDemoVersion );
    fheroes2::GameMode LoadGame();
    fheroes2::GameMode Credits();
    fheroes2::GameMode NewStandard();
    fheroes2::GameMode NewHotSeat( const size_t playerCountOptionIndex );
    fheroes2::GameMode NetworkMenu();
    fheroes2::GameMode NewSuccessionWarsCampaign();
    fheroes2::GameMode NewPriceOfLoyaltyCampaign();
    fheroes2::GameMode NewBattleOnly();
    fheroes2::GameMode LoadStandard();
    fheroes2::GameMode LoadCampaign();
    fheroes2::GameMode LoadHotseat();
    fheroes2::GameMode SelectCampaignScenario( const fheroes2::GameMode prevMode, const bool allowToRestart );
    fheroes2::GameMode SelectScenario( const uint8_t humanPlayerCount );
    // Network host scenario selection: allows every map that supports at
    // least two human players; the host configures the human/AI slots in the lobby.
    fheroes2::GameMode SelectNetworkScenario( uint8_t minimumHumanPlayers = 2 );
    // Loads a map for network hosting. humanPlayerCount == 0 selects a default
    // of max(2, forced human-only player count). Returns MAIN_MENU if the map
    // cannot support the requested number of human players.
    fheroes2::GameMode LoadNetworkScenario( const Maps::FileInfo & mapInfo, uint8_t humanPlayerCount = 0 );
    fheroes2::GameMode StartGame();
    fheroes2::GameMode StartBattleOnly();
    fheroes2::GameMode DisplayLoadGameDialog();
    fheroes2::GameMode CompleteCampaignScenario( const bool isLoadingSaveFile );
    fheroes2::GameMode DisplayHighScores( bool isCampaign );

    bool isSuccessionWarsCampaignPresent();
    bool isPriceOfLoyaltyCampaignPresent();

    // Starts playback of ambient sounds produced by surrounding objects located in an area close to the current game focus.
    void EnvironmentSoundMixer();
    void restoreSoundsForCurrentFocus();

    bool UpdateSoundsOnFocusUpdate();
    void SetUpdateSoundsOnFocusUpdate( const bool update );

    bool isFadeInNeeded();
    // Set display fade-in state to true.
    void setDisplayFadeIn();
    // If display fade-in state is set reset it to false and return true. Otherwise return false.
    bool validateDisplayFadeIn();

    PlayerColorsSet GetKingdomColors();
    PlayerColorsSet GetActualKingdomColors();
    void DialogPlayers( const PlayerColor color, std::string title, std::string message );

    uint32_t getAdventureMapAnimationIndex();
    void updateAdventureMapAnimationIndex();

    uint32_t GetRating();
    uint32_t getGameOverScoreFactor();
    uint32_t GetLostTownDays();
    uint32_t GetWhirlpoolPercent();

    void PlayPickupSound();

    void OpenHeroesDialog( Heroes & hero, bool updateFocus, const bool renderBackgroundDialog, const bool disableDismiss = false );
    void OpenCastleDialog( Castle & castle, bool updateFocus = true, const bool renderBackgroundDialog = true );

    void LoadPlayers( const std::string & mapFileName, Players & players );
    void SavePlayers( const std::string & mapFileName, const Players & players );

    // Returns true if the currently active game is a campaign, otherwise returns false
    bool isCampaign();

    // Returns the difficulty level of the currently active game, depending on its type (see the implementation for details)
    int getDifficulty();
    void saveDifficulty( const int difficulty );

    int32_t GetStep4Player( const int32_t currentId, const int32_t width, const int32_t totalCount );

    // Returns the string representation of the monster count. If a detailed view is requested, the exact number is returned
    // (unless the abbreviated number is requested), otherwise, a qualitative estimate is returned (Few, Several, etc).
    std::string formatMonsterCount( const uint32_t count, const bool isDetailedView, const bool abbreviateNumber = false );
}
