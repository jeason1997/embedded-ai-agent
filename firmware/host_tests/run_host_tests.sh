#!/usr/bin/env bash
# Offline checks for portable C only. Ubuntu/WSL prerequisites:
#   sudo apt-get install gcc pkg-config libopus-dev libcjson-dev
# ESP-IDF 5.3's bundled cJSON can replace libcjson-dev when IDF_PATH is set.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(dirname "$HERE")"
OUT="$(mktemp -d "${TMPDIR:-/tmp}/agent-tests.XXXXXXXX")"
trap 'rm -f -- "$OUT"/test_*; rmdir -- "$OUT"' EXIT
CORE="$ROOT/core"
DOUBAO="$ROOT/main/providers/doubao"
COMPAT="$ROOT/main/providers/compatible"
FLAGS=(-std=c11 -O2 -Wall -Wextra -Werror -I "$CORE")
if [[ "${SANITIZE:-0}" == 1 ]]; then
    FLAGS+=(-g -fsanitize=address,undefined -fno-omit-frame-pointer)
fi

run_test() {
    local name=$1
    shift
    "${CC:-gcc}" "${FLAGS[@]}" "$@" -lm -o "$OUT/$name"
    "$OUT/$name"
}

run_test test_core "$HERE/test_core.c" "$CORE/agent.c" "$CORE/sentences.c"
run_test test_stream_reply -pthread "$HERE/test_stream_reply.c" "$CORE/agent.c" "$CORE/sentences.c"
run_test test_history "$HERE/test_history.c" "$CORE/history.c" "$CORE/agent.c" "$CORE/sentences.c"
run_test test_voicegenie_wire -I "$DOUBAO" \
    "$HERE/test_voicegenie_wire.c" "$DOUBAO/voicegenie_wire.c"
read -ra OPUS <<< "$(pkg-config --cflags --libs opus)"
run_test test_ogg_opus_decode -I "$DOUBAO" \
    "$HERE/test_ogg_opus_decode.c" "$DOUBAO/ogg_opus_decoder.c" "${OPUS[@]}"

JSON_DIR="${IDF_PATH:-$HOME/esp/esp-idf}/components/json/cJSON"
if [[ -f "$JSON_DIR/cJSON.c" ]]; then
    JSON=(-I "$JSON_DIR" "$JSON_DIR/cJSON.c")
else
    read -ra JSON <<< "$(pkg-config --cflags --libs libcjson)"
fi
run_test test_compatible_wire -I "$COMPAT" \
    "$COMPAT/tests/test_compatible_wire.c" "$COMPAT/compatible_wire.c" "${JSON[@]}"
run_test test_tool_wire -I "$ROOT/main/platform" "$HERE/test_tool_wire.c" "${JSON[@]}"
run_test test_history_wire -I "$ROOT/main/frontends" -I "$ROOT/main/platform" \
    "$HERE/test_history_wire.c" "$ROOT/main/frontends/history_wire.c" \
    "$CORE/history.c" "$CORE/agent.c" "$CORE/sentences.c" "${JSON[@]}"

echo "host tests passed"
