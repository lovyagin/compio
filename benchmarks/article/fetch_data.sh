#!/bin/sh
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$HERE"

DATA_DIR=bin/data
SILESIA_FILES="dickens mozilla mr nci ooffice osdb reymont samba sao webster x-ray xml"
mkdir -p "$DATA_DIR/silesia"

SILESIA_COMPLETE=1
for name in $SILESIA_FILES; do
    if [ ! -f "$DATA_DIR/silesia/$name" ]; then
        SILESIA_COMPLETE=0
    fi
done

if [ "$SILESIA_COMPLETE" -eq 0 ]; then
    if [ ! -f "$DATA_DIR/silesia.zip" ] && ! curl -fsSL --max-time 30 https://sun.aei.polsl.pl/~sdeor/corpus/silesia.zip -o "$DATA_DIR/silesia.zip"; then
        rm -f "$DATA_DIR/silesia.zip"
    fi
    if [ -f "$DATA_DIR/silesia.zip" ]; then
        unzip -q -o "$DATA_DIR/silesia.zip" -d "$DATA_DIR"
        rm -f "$DATA_DIR/silesia.zip"
    fi
fi

for name in $SILESIA_FILES; do
    if [ ! -f "$DATA_DIR/silesia/$name" ]; then
        curl -fsSL "https://raw.githubusercontent.com/MiloszKrajewski/SilesiaCorpus/master/$name.zip" -o "$DATA_DIR/silesia/$name.zip"
        unzip -p "$DATA_DIR/silesia/$name.zip" "$name" > "$DATA_DIR/silesia/$name"
        rm -f "$DATA_DIR/silesia/$name.zip"
    fi
done

if [ ! -f "$DATA_DIR/enwik9" ]; then
    curl -fsSL https://mattmahoney.net/dc/enwik9.zip -o "$DATA_DIR/enwik9.zip"
    unzip -q -o "$DATA_DIR/enwik9.zip" -d "$DATA_DIR"
    rm -f "$DATA_DIR/enwik9.zip"
fi

RANDOM_BYTES=${RANDOM_BYTES:-1073741824}
SEED=${SEED:-0x123456789abcdef0}
RANDOM_PATH="$DATA_DIR/random.bin"
SEED_PATH="$RANDOM_PATH.seed"
WANTED="$SEED $RANDOM_BYTES"
if [ ! -f "$RANDOM_PATH" ] || [ ! -f "$SEED_PATH" ] || [ "$(cat "$SEED_PATH")" != "$WANTED" ]; then
    DIGEST=$(printf '%s' "$SEED" | openssl dgst -sha512 -r | cut -d ' ' -f 1)
    KEY=$(printf '%s' "$DIGEST" | cut -c1-64)
    IV=$(printf '%s' "$DIGEST" | cut -c65-96)
    head -c "$RANDOM_BYTES" /dev/zero |
        openssl enc -aes-256-ctr -K "$KEY" -iv "$IV" > "$RANDOM_PATH"
    printf '%s\n' "$WANTED" > "$SEED_PATH"
fi
