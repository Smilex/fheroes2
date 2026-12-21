#!/usr/bin/env bash

###########################################################################
#   fheroes2: https://github.com/ihhub/fheroes2                           #
#   Copyright (C) 2026                                                    #
#                                                                         #
#   This program is free software; you can redistribute it and/or modify  #
#   it under the terms of the GNU General Public License as published by  #
#   the Free Software Foundation; either version 2 of the License, or     #
#   (at your option) any later version.                                   #
#                                                                         #
#   This program is distributed in the hope that it will be useful,       #
#   but WITHOUT ANY WARRANTY; without even the implied warranty of        #
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         #
#   GNU General Public License for more details.                          #
#                                                                         #
#   You should have received a copy of the GNU General Public License     #
#   along with this program; if not, write to the                         #
#   Free Software Foundation, Inc.,                                       #
#   59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.             #
###########################################################################

# Builds and installs GameNetworkingSockets with ICE support for local/CI use.
# Usage: script/network/install_gns.sh <install-prefix> [source-dir]

set -e -o pipefail

if [[ $# -lt 1 || $# -gt 2 ]]; then
    echo "Usage: $0 <install-prefix> [source-dir]" >&2
    exit 2
fi

INSTALL_PREFIX="$1"
SOURCE_DIR="${2:-}"
GNS_COMMIT="27706bd740db333167f4c6b7f7bf7723479f8aaa"
GNS_REPOSITORY="https://github.com/ValveSoftware/GameNetworkingSockets.git"

if [[ -z "${SOURCE_DIR}" ]]; then
    SOURCE_DIR="${INSTALL_PREFIX}-src"
    if [[ ! -d "${SOURCE_DIR}/.git" ]]; then
        mkdir -p "${SOURCE_DIR}"
        git -C "${SOURCE_DIR}" init -q
        git -C "${SOURCE_DIR}" remote add origin "${GNS_REPOSITORY}"
    fi
    if ! git -C "${SOURCE_DIR}" cat-file -e "${GNS_COMMIT}^{commit}" 2> /dev/null; then
        git -C "${SOURCE_DIR}" fetch --depth 1 origin "${GNS_COMMIT}"
    fi
    git -C "${SOURCE_DIR}" checkout -q --detach FETCH_HEAD
fi

BUILD_DIR="${INSTALL_PREFIX}-build-ice"
JOBS="$(getconf _NPROCESSORS_ONLN 2> /dev/null || echo 2)"

cmake -S "${SOURCE_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${INSTALL_PREFIX}" \
    -DBUILD_EXAMPLES=OFF \
    -DBUILD_TESTS=OFF \
    -DBUILD_SHARED_LIB=OFF \
    -DBUILD_STATIC_LIB=ON \
    -DENABLE_ICE=ON \
    -DUSE_CRYPTO=OpenSSL

cmake --build "${BUILD_DIR}" -j "${JOBS}"
cmake --install "${BUILD_DIR}"
