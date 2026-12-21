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

# Builds a self-contained macOS fheroes2.app bundle and packages it as a
# shareable ZIP archive for another Mac user.
#
# Usage:
#   script/macos/create_share_bundle.sh [options]
#
# Options:
#   --arch <arm64|x86_64|universal>   Target architecture (default: host architecture)
#   --build-dir <dir>                  CMake build directory (default: build/macos-share-<arch>)
#   --output-dir <dir>                 Output directory for the ZIP (default: build/share)
#   --build-type <Release|Debug>       CMake build type (default: Release)
#   --gns-dir <dir>                    GameNetworkingSockets install prefix or CMake config directory
#   --no-networking                    Build without GNS networking support
#   --sign-identity <identity>         codesign identity (default: "-" for ad-hoc signing)
#   --help                             Show this help

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
VERSION="$(head -n 1 "${REPO_ROOT}/version.txt")"

PLATFORM_NAME="$(uname -s 2>/dev/null || true)"
if [[ "${PLATFORM_NAME}" != "Darwin" ]]; then
    echo "This script must be run on a macOS host."
    exit 1
fi

HOST_ARCH="$(uname -m)"
TARGET_ARCH="${HOST_ARCH}"
CMAKE_ARCH=""
BUILD_TYPE="Release"
BUILD_DIR=""
OUTPUT_DIR="${REPO_ROOT}/build/share"
GNS_DIR="${GNS_DIR:-}"
ENABLE_NETWORKING=1
SIGN_IDENTITY="${CODESIGN_IDENTITY:--}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --arch)
            [[ $# -ge 2 ]] || { echo "Missing value for --arch"; exit 1; }
            TARGET_ARCH="$2"
            shift
            ;;
        --arch=*)
            TARGET_ARCH="${1#*=}"
            ;;
        --build-dir)
            [[ $# -ge 2 ]] || { echo "Missing value for --build-dir"; exit 1; }
            BUILD_DIR="$2"
            shift
            ;;
        --build-dir=*)
            BUILD_DIR="${1#*=}"
            ;;
        --output-dir)
            [[ $# -ge 2 ]] || { echo "Missing value for --output-dir"; exit 1; }
            OUTPUT_DIR="$2"
            shift
            ;;
        --output-dir=*)
            OUTPUT_DIR="${1#*=}"
            ;;
        --build-type)
            [[ $# -ge 2 ]] || { echo "Missing value for --build-type"; exit 1; }
            BUILD_TYPE="$2"
            shift
            ;;
        --build-type=*)
            BUILD_TYPE="${1#*=}"
            ;;
        --gns-dir)
            [[ $# -ge 2 ]] || { echo "Missing value for --gns-dir"; exit 1; }
            GNS_DIR="$2"
            shift
            ;;
        --gns-dir=*)
            GNS_DIR="${1#*=}"
            ;;
        --no-networking)
            ENABLE_NETWORKING=0
            ;;
        --sign-identity)
            [[ $# -ge 2 ]] || { echo "Missing value for --sign-identity"; exit 1; }
            SIGN_IDENTITY="$2"
            shift
            ;;
        --sign-identity=*)
            SIGN_IDENTITY="${1#*=}"
            ;;
        --help|-h)
            sed -n '/^# Usage:/,/^$/p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "Unknown option: $1"
            echo "Use --help for usage information."
            exit 1
            ;;
    esac
    shift
done

case "${TARGET_ARCH}" in
    arm64|x86_64)
        CMAKE_ARCH="${TARGET_ARCH}"
        ;;
    universal)
        CMAKE_ARCH="arm64;x86_64"
        ;;
    *)
        echo "Unsupported architecture: ${TARGET_ARCH}. Use arm64, x86_64, or universal."
        exit 1
        ;;
esac

if [[ -z "${BUILD_DIR}" ]]; then
    BUILD_DIR="${REPO_ROOT}/build/macos-share-${TARGET_ARCH}"
fi
if [[ "${BUILD_DIR}" != /* ]]; then
    BUILD_DIR="${REPO_ROOT}/${BUILD_DIR}"
fi
if [[ "${OUTPUT_DIR}" != /* ]]; then
    OUTPUT_DIR="${REPO_ROOT}/${OUTPUT_DIR}"
fi

for tool in cmake codesign dylibbundler ditto; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "Required tool '${tool}' was not found."
        if [[ "${tool}" == "dylibbundler" ]]; then
            echo "Install it with: brew install dylibbundler"
        fi
        exit 1
    fi
done

if [[ "${BUILD_TYPE}" != "Release" && "${BUILD_TYPE}" != "Debug" ]]; then
    echo "Unsupported build type: ${BUILD_TYPE}. Use Release or Debug."
    exit 1
fi

CMAKE_ARGS=(
    -S "${REPO_ROOT}"
    -B "${BUILD_DIR}"
    "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}"
    "-DCMAKE_OSX_ARCHITECTURES=${CMAKE_ARCH}"
    "-DMACOS_APP_BUNDLE=ON"
    "-DENABLE_IMAGE=ON"
)

PREFIX_PATHS=()
if [[ -n "${CMAKE_PREFIX_PATH:-}" ]]; then
    PREFIX_PATHS+=("${CMAKE_PREFIX_PATH}")
fi

if [[ "${ENABLE_NETWORKING}" -eq 1 ]]; then
    CMAKE_ARGS+=("-DENABLE_NETWORKING=ON")

    GNS_CONFIG_DIR="${GameNetworkingSockets_DIR:-}"
    if [[ -z "${GNS_CONFIG_DIR}" && -n "${GNS_DIR}" ]]; then
        if [[ -f "${GNS_DIR}/GameNetworkingSocketsConfig.cmake" ]]; then
            GNS_CONFIG_DIR="${GNS_DIR}"
        elif [[ -d "${GNS_DIR}/lib/cmake/GameNetworkingSockets" ]]; then
            GNS_CONFIG_DIR="${GNS_DIR}/lib/cmake/GameNetworkingSockets"
        elif [[ -d "${GNS_DIR}/lib64/cmake/GameNetworkingSockets" ]]; then
            GNS_CONFIG_DIR="${GNS_DIR}/lib64/cmake/GameNetworkingSockets"
        elif [[ -d "${GNS_DIR}/share/cmake/GameNetworkingSockets" ]]; then
            GNS_CONFIG_DIR="${GNS_DIR}/share/cmake/GameNetworkingSockets"
        fi
        PREFIX_PATHS+=("${GNS_DIR}")
    fi
    if [[ -n "${GNS_CONFIG_DIR}" ]]; then
        CMAKE_ARGS+=("-DGameNetworkingSockets_DIR=${GNS_CONFIG_DIR}")
    fi

    if command -v brew >/dev/null 2>&1; then
        BREW_PREFIX="$(brew --prefix 2>/dev/null || true)"
        if [[ -n "${BREW_PREFIX}" ]]; then
            PREFIX_PATHS+=("${BREW_PREFIX}")
        fi
        for formula in openssl@3 protobuf sdl2 sdl2_mixer sdl2_image; do
            formula_prefix="$(brew --prefix "${formula}" 2>/dev/null || true)"
            if [[ -n "${formula_prefix}" ]]; then
                PREFIX_PATHS+=("${formula_prefix}")
            fi
        done
    fi

    if [[ -z "${GNS_CONFIG_DIR}" && -z "${GameNetworkingSockets_DIR:-}" && -n "${GNS_DIR}" ]]; then
        echo "Warning: GameNetworkingSockets CMake package was not found under ${GNS_DIR}."
    fi
else
    CMAKE_ARGS+=("-DENABLE_NETWORKING=OFF")
fi

if [[ ${#PREFIX_PATHS[@]} -gt 0 ]]; then
    JOINED_PREFIXES=""
    for prefix in "${PREFIX_PATHS[@]}"; do
        if [[ -z "${prefix}" ]]; then
            continue
        fi
        if [[ -z "${JOINED_PREFIXES}" ]]; then
            JOINED_PREFIXES="${prefix}"
        else
            JOINED_PREFIXES="${JOINED_PREFIXES};${prefix}"
        fi
    done
    if [[ -n "${JOINED_PREFIXES}" ]]; then
        CMAKE_ARGS+=("-DCMAKE_PREFIX_PATH=${JOINED_PREFIXES}")
    fi
fi

echo "=== Configuring fheroes2 macOS share bundle ==="
cmake "${CMAKE_ARGS[@]}"

echo "=== Building fheroes2 app bundle ==="
# Rebuild the bundle from a fresh app directory so dylibbundler never runs on
# an already-rewritten executable.
rm -rf "${BUILD_DIR}/fheroes2.app" "${BUILD_DIR}/${BUILD_TYPE}/fheroes2.app"
cmake --build "${BUILD_DIR}" --config "${BUILD_TYPE}" --parallel "$(sysctl -n hw.logicalcpu 2>/dev/null || echo 4)"

APP_PATH=""
for candidate in "${BUILD_DIR}/fheroes2.app" "${BUILD_DIR}/${BUILD_TYPE}/fheroes2.app"; do
    if [[ -d "${candidate}" ]]; then
        APP_PATH="${candidate}"
        break
    fi
done
if [[ -z "${APP_PATH}" ]]; then
    APP_PATH="$(find "${BUILD_DIR}" -type d -name 'fheroes2.app' -print -quit 2>/dev/null || true)"
fi
if [[ -z "${APP_PATH}" || ! -d "${APP_PATH}" ]]; then
    echo "Unable to find the built fheroes2.app bundle in ${BUILD_DIR}"
    exit 1
fi

if [[ ! -d "${APP_PATH}/Contents/libs" ]] || [[ -z "$(ls -A "${APP_PATH}/Contents/libs" 2>/dev/null)" ]]; then
    echo "dylibbundler did not populate ${APP_PATH}/Contents/libs."
    exit 1
fi

# Homebrew's SDL2 may be sdl2-compat, which dlopen()s SDL3 at runtime. Since
# dlopen dependencies are invisible to dylibbundler, bundle SDL3 explicitly.
SDL2_BUNDLED="${APP_PATH}/Contents/libs/libSDL2-2.0.0.dylib"
if [[ -f "${SDL2_BUNDLED}" ]] && [[ "$(strings "${SDL2_BUNDLED}" 2>/dev/null)" == *"Failed loading SDL3 library"* ]]; then
    SDL3_LIB=""
    if command -v brew >/dev/null 2>&1; then
        for candidate in \
            "$(brew --prefix sdl3 2>/dev/null || true)/lib/libSDL3.dylib" \
            "$(brew --prefix sdl3 2>/dev/null || true)/lib/libSDL3.0.dylib" \
            "$(brew --prefix 2>/dev/null || true)/lib/libSDL3.dylib"; do
            if [[ -n "${candidate}" && -f "${candidate}" ]]; then
                SDL3_LIB="${candidate}"
                break
            fi
        done
    fi
    if [[ -z "${SDL3_LIB}" ]]; then
        for candidate in /opt/homebrew/lib/libSDL3.dylib /usr/local/lib/libSDL3.dylib; do
            if [[ -f "${candidate}" ]]; then
                SDL3_LIB="${candidate}"
                break
            fi
        done
    fi
    if [[ -z "${SDL3_LIB}" ]]; then
        echo "The bundled SDL2 uses sdl2-compat, but SDL3 was not found to bundle."
        echo "Install SDL3 with: brew install sdl3"
        exit 1
    fi

    echo "=== Bundling SDL3 runtime for sdl2-compat ==="
    cp -L "${SDL3_LIB}" "${APP_PATH}/Contents/libs/libSDL3.dylib"
    chmod u+w "${APP_PATH}/Contents/libs/libSDL3.dylib"
    install_name_tool -id "@executable_path/../libs/libSDL3.dylib" "${APP_PATH}/Contents/libs/libSDL3.dylib"
fi

echo "=== Signing app bundle (${SIGN_IDENTITY}) ==="
if [[ -d "${APP_PATH}/Contents/libs" ]]; then
    find "${APP_PATH}/Contents/libs" -type f -name '*.dylib' -exec codesign --force --sign "${SIGN_IDENTITY}" {} \;
fi
codesign --force --deep --sign "${SIGN_IDENTITY}" "${APP_PATH}"
codesign --verify --deep --strict "${APP_PATH}"

if command -v otool >/dev/null 2>&1; then
    if otool -L "${APP_PATH}/Contents/MacOS/fheroes2" | grep -q '/opt/homebrew\|/usr/local/opt'; then
        echo "Warning: the main executable still references libraries outside the app bundle."
    fi
fi

echo "=== Preparing shareable package ==="
ARCH_TAG="${TARGET_ARCH}"
SHARE_NAME="fheroes2-macos-${ARCH_TAG}-${VERSION}"
STAGING_DIR="${OUTPUT_DIR}/${SHARE_NAME}"
ZIP_PATH="${OUTPUT_DIR}/${SHARE_NAME}.zip"

rm -rf "${STAGING_DIR}"
rm -f "${ZIP_PATH}"
mkdir -p "${STAGING_DIR}"

ditto "${APP_PATH}" "${STAGING_DIR}/fheroes2.app"

cp "${REPO_ROOT}/script/demo/download_demo_version_for_app_bundle.sh" "${STAGING_DIR}/install-demo-data.command"
cp "${REPO_ROOT}/script/demo/download_demo_version.sh" "${STAGING_DIR}/download_demo_version.sh"
chmod +x "${STAGING_DIR}/install-demo-data.command" "${STAGING_DIR}/download_demo_version.sh"

NETWORK_NOTE="Includes networking support."
if [[ "${ENABLE_NETWORKING}" -ne 1 ]]; then
    NETWORK_NOTE="Built without networking support."
fi

cat > "${STAGING_DIR}/README.txt" <<EOF
fheroes2 ${VERSION} for macOS (${TARGET_ARCH})
================================================================

${NETWORK_NOTE}

1. Launching
------------
Drag fheroes2.app into Applications and open it.

This build is signed with "${SIGN_IDENTITY}". If macOS blocks the first launch
because the app was downloaded from the Internet, right-click fheroes2.app and
choose Open. Alternatively run:

    xattr -dr com.apple.quarantine /Applications/fheroes2.app

2. Game data
------------
fheroes2 requires the original game assets (ANIM, DATA, MAPS, MUSIC).

If you own Heroes of Might and Magic II, copy those folders into:

    ~/Library/Application Support/fheroes2/

Alternatively, double-click install-demo-data.command to download and install
the free demo assets into the same directory. The download command requires an
Internet connection and both scripts from this folder.

3. Multiplayer
--------------
Open Network Game from the main menu and host or join using a direct address or
a rendezvous server. The included maps are stored inside fheroes2.app.
EOF

ditto -c -k --norsrc --keepParent "${STAGING_DIR}" "${ZIP_PATH}"
rm -rf "${STAGING_DIR}"

echo
echo "Share bundle created: ${ZIP_PATH}"
if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "${ZIP_PATH}"
fi
