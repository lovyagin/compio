#!/bin/sh
# Fetches the sources of the two libraries compare_libs compares against, into
# benchmarks/baselines (not tracked). Re-run cmake afterwards. Needs the xxhash development
# package, which Seekable Zstd uses for checksums.
set -eu

ZLIB_TAG=v1.3.2
ZSTD_TAG=v1.5.7

dir="$(cd "$(dirname "$0")/.." && pwd)/baselines"
mkdir -p "$dir"
cd "$dir"

zlib="https://raw.githubusercontent.com/madler/zlib/$ZLIB_TAG/examples"
zstd="https://raw.githubusercontent.com/facebook/zstd/$ZSTD_TAG"

curl -sSfL -O "$zlib/zran.c" -O "$zlib/zran.h"
curl -sSfL -O "$zstd/contrib/seekable_format/zstd_seekable.h" \
     -O "$zstd/contrib/seekable_format/zstdseek_compress.c" \
     -O "$zstd/contrib/seekable_format/zstdseek_decompress.c" \
     -O "$zstd/lib/common/mem.h" -O "$zstd/lib/common/compiler.h" \
     -O "$zstd/lib/common/portability_macros.h" \
     -O "$zstd/lib/common/debug.h" -O "$zstd/lib/common/zstd_deps.h"
echo "fetched into $dir"
