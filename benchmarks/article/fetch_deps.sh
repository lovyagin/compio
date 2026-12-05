#!/bin/sh
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
DEPS="$HERE/.deps"
ARCHIVES="$DEPS/archives"

mkdir -p "$ARCHIVES"

ZSTD_TAG=$(curl -fsSL https://api.github.com/repos/meta/zstd/releases/latest | python3 -c 'import json,sys; print(json.load(sys.stdin)["tag_name"])')
ZLIB_REF=$(curl -fsSL https://api.github.com/repos/madler/zlib/commits/develop | python3 -c 'import json,sys; print(json.load(sys.stdin)["sha"])')

if [ ! -f "$DEPS/zstd/version.txt" ] || [ "$(cat "$DEPS/zstd/version.txt")" != "$ZSTD_TAG" ]; then
    curl -fsSL "https://github.com/meta/zstd/archive/refs/tags/$ZSTD_TAG.tar.gz" -o "$ARCHIVES/zstd-$ZSTD_TAG.tar.gz"
    rm -rf "$DEPS/zstd" "$DEPS/zstd.tmp"
    mkdir -p "$DEPS/zstd.tmp"
    tar -xzf "$ARCHIVES/zstd-$ZSTD_TAG.tar.gz" -C "$DEPS/zstd.tmp" --strip-components=1
    printf '%s\n' "$ZSTD_TAG" > "$DEPS/zstd.tmp/version.txt"
    mv "$DEPS/zstd.tmp" "$DEPS/zstd"
fi

if [ ! -f "$DEPS/zlib/version.txt" ] || [ "$(cat "$DEPS/zlib/version.txt")" != "$ZLIB_REF" ]; then
    curl -fsSL "https://github.com/madler/zlib/archive/$ZLIB_REF.tar.gz" -o "$ARCHIVES/zlib-$ZLIB_REF.tar.gz"
    rm -rf "$DEPS/zlib" "$DEPS/zlib.tmp"
    mkdir -p "$DEPS/zlib.tmp"
    tar -xzf "$ARCHIVES/zlib-$ZLIB_REF.tar.gz" -C "$DEPS/zlib.tmp" --strip-components=1
    printf '%s\n' "$ZLIB_REF" > "$DEPS/zlib.tmp/version.txt"
    mv "$DEPS/zlib.tmp" "$DEPS/zlib"
fi

if [ ! -f "$DEPS/zran/version.txt" ] || [ "$(cat "$DEPS/zran/version.txt")" != "$ZLIB_REF" ]; then
    mkdir -p "$DEPS/zran"
    curl -fsSL "https://raw.githubusercontent.com/madler/zlib/$ZLIB_REF/examples/zran.c" -o "$DEPS/zran/zran.c"
    curl -fsSL "https://raw.githubusercontent.com/madler/zlib/$ZLIB_REF/examples/zran.h" -o "$DEPS/zran/zran.h"
    printf '%s\n' "$ZLIB_REF" > "$DEPS/zran/version.txt"
fi

printf 'zstd %s\nzlib %s\n' "$ZSTD_TAG" "$ZLIB_REF"
