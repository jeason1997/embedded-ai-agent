#!/usr/bin/env bash
# Host-side checks for the portable voice modules (no ESP-IDF needed).
# Requires gcc, libopus headers and libm. On Ubuntu/WSL:
#   sudo apt-get install gcc libopus-dev
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(dirname "$HERE")"
OUT="${TMPDIR:-/tmp}/doubao_voice_host_tests"
mkdir -p "$OUT"

OPUS_CFLAGS=""
if [ -f /usr/include/opus/opus.h ]; then
    OPUS_CFLAGS="-I/usr/include/opus"
fi

gcc -std=c11 -O2 -Wall -Wextra -Werror -I "$ROOT/main" \
    "$HERE/test_voicegenie_wire.c" "$ROOT/main/voicegenie_wire.c" \
    -o "$OUT/test_voicegenie_wire"
"$OUT/test_voicegenie_wire"

gcc -std=c11 -O2 -Wall -Wextra -Werror -I "$ROOT/main" $OPUS_CFLAGS \
    "$HERE/test_ogg_opus_decode.c" "$ROOT/main/ogg_opus_decoder.c" \
    -lopus -lm -o "$OUT/test_ogg_opus_decode"
"$OUT/test_ogg_opus_decode"

echo "host tests passed"
