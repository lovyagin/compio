#!/bin/sh
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)
VCPKG_ROOT=${VCPKG_ROOT:-"$ROOT/vcpkg"}
VCPKG_TRIPLET=${VCPKG_TRIPLET:-x64-linux}
JOBS=${JOBS:-2}

cd "$HERE"

BUILD_DIR="$HERE/build"
if [ -f "$BUILD_DIR/CMakeCache.txt" ]; then
    cached_home=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$BUILD_DIR/CMakeCache.txt" | head -n 1)
    if [ -n "$cached_home" ] && [ "$cached_home" != "$HERE" ]; then
        rm -rf "$BUILD_DIR"
    fi
fi

./fetch_deps.sh

if [ ! -f "$VCPKG_ROOT/bootstrap-vcpkg.sh" ] && [ "$VCPKG_ROOT" = "$ROOT/vcpkg" ]; then
    if command -v git >/dev/null 2>&1 && git -C "$ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
        if ! git -C "$ROOT" submodule update --init --recursive vcpkg; then
            printf '%s\n' "error: failed to initialize the vcpkg submodule" \
                "set VCPKG_ROOT to an existing vcpkg checkout" >&2
            exit 1
        fi
    fi
fi

if [ ! -x "$VCPKG_ROOT/vcpkg" ]; then
    if [ ! -f "$VCPKG_ROOT/bootstrap-vcpkg.sh" ]; then
        printf '%s\n' "error: vcpkg is not initialized at $VCPKG_ROOT" \
            "run 'git submodule update --init --recursive' or set VCPKG_ROOT" >&2
        exit 1
    fi
    "$VCPKG_ROOT/bootstrap-vcpkg.sh"
fi

"$VCPKG_ROOT/vcpkg" install --classic \
    "lz4:$VCPKG_TRIPLET" \
    "brotli:$VCPKG_TRIPLET" \
    --x-install-root="$HERE/.deps/vcpkg_installed"

cmake -S "$HERE" -B "$HERE/build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
    -DVCPKG_INSTALLED_DIR="$HERE/.deps/vcpkg_installed" \
    -DVCPKG_MANIFEST_MODE=OFF \
    -DVCPKG_TARGET_TRIPLET="$VCPKG_TRIPLET"

cmake --build "$HERE/build" -j "$JOBS"

ROOT_BUILD_DIR="$ROOT/build"
if [ -f "$ROOT_BUILD_DIR/CMakeCache.txt" ]; then
    cached_home=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$ROOT_BUILD_DIR/CMakeCache.txt" | head -n 1)
    if [ -n "$cached_home" ] && [ "$cached_home" != "$ROOT" ]; then
        rm -f "$ROOT_BUILD_DIR/CMakeCache.txt"
        rm -rf "$ROOT_BUILD_DIR/CMakeFiles"
    fi
fi

cmake -S "$ROOT" -B "$ROOT_BUILD_DIR" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
    -DVCPKG_TARGET_TRIPLET="$VCPKG_TRIPLET"

cmake --build "$ROOT_BUILD_DIR" --target compio -j "$JOBS"
