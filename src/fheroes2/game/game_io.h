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

#include <cstdint>
#include <string>
#include <vector>

#include "game_mode.h"

namespace Maps
{
    struct FileInfo;
}

namespace Game
{
    const std::string & GetLastSaveName();
    void SetLastSaveName( const std::string & name );

    uint16_t GetVersionOfCurrentSaveFile();
    void SetVersionOfCurrentSaveFile( const uint16_t version );

    std::string GetSaveDir();
    std::string GetSaveFileBaseName();
    std::string GetSaveFileExtension();
    std::string GetSaveFileExtension( const int gameType );

    bool AutoSave();
    bool QuickSave();

    // Returns the path of the client-side network recovery save. Clients keep
    // this file updated from host-authoritative state so a lost host can be
    // replaced by one of the remaining players.
    std::string GetNetworkRecoverySavePath();
    bool SaveNetworkRecoveryCopy();

    bool Save( const std::string & filePath, const bool autoSave = false );

    // Returns GameMode::CANCEL in case of failure.
    fheroes2::GameMode Load( const std::string & filePath );

    // Loads a network/hotseat/standard save for hosting or joining a
    // multiplayer lobby. The loaded Settings are converted to a network game
    // with TYPE_LOADFILE set so the lobby resumes the saved state instead of
    // starting a new day. Returns GameMode::CANCEL on failure.
    fheroes2::GameMode LoadNetworkSave( const std::string & filePath );

    bool LoadSAV2FileInfo( std::string filePath, Maps::FileInfo & fileInfo );

    bool SaveCompletedCampaignScenario();

    // Serializes the full game world state (World, Settings, GameOver::Result and
    // campaign data when applicable) into an in-memory big-endian byte buffer.
    // The on-disk savegame format is unchanged.
    std::vector<uint8_t> SerializeWorldState();
    // When preserveObjectIdentity is true, existing Hero and Castle objects are
    // updated in place so UI dialogs holding pointers to them remain valid.
    bool DeserializeWorldState( const std::vector<uint8_t> & buffer, bool preserveObjectIdentity = false );
    bool shouldPreserveWorldObjectIdentityOnLoad();
    uint64_t HashWorldState();
    // Hashes authoritative game state while excluding local presentation fields
    // (current selection and per-player focus) that may legitimately differ
    // between host and clients.
    uint64_t HashAuthoritativeWorldState();

    // Headless test entry point used by `--order-tests` and the legacy
    // `--state-hash-selftest` / `--simultaneous-turns-selftest` flags.
    bool RunOrderTests( const std::string & mapPath, const std::string & filter = {} );
    bool RunStateHashSelfTest( const std::string & mapPath );
    bool RunSimultaneousTurnsSelfTest( const std::string & mapPath );
}
