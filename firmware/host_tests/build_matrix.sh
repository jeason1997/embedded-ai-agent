#!/usr/bin/env bash
# Cross-compile only, without reading a developer's credentials or flashing.
# Run inside an exported ESP-IDF environment.
set -euo pipefail
cd "$(dirname "$0")/.."
out="${1:-$PWD/build/check}"
mkdir -p "$out"
out="$(cd "$out" && pwd)"
config="$out/example"
mkdir -p "$config"
if [[ -e "$config/device_config.h" ]] && ! cmp -s main/device_config.example.h "$config/device_config.h"; then
    echo "Refusing to overwrite a different configuration in $config. Choose a new build directory." >&2
    exit 1
fi
cp main/device_config.example.h "$config/device_config.h"

check_build() {
    local chip=$1 chat=$2 speech=$3 web=$4 audio=$5
    local name="$chip-$chat-$speech-$web-$audio"
    local dir="$out/$name"
    echo "Building $name"
    if ! idf.py -B "$dir" -D IDF_TARGET="$chip" -D AGENT_CONFIG_DIR="$config" \
            -D AGENT_CHAT="$chat" -D AGENT_SPEECH="$speech" \
            -D AGENT_WEB="$web" -D AGENT_I2S="$audio" build > "$out/$name.log" 2>&1; then
        tail -n 40 "$out/$name.log"
        return 1
    fi
    local bin="$dir/embedded_ai_agent.bin"
    test -s "$bin"
    grep -Fq "CONFIG_IDF_TARGET=\"$chip\"" "$dir/sdkconfig"
    if [[ $speech == none || ($speech == auto && $chat != doubao) ]]; then
        if grep -aEq 'voicegenie|frontier-audio-web-ws|www\.doubao\.com' "$bin" && [[ $chat != doubao ]]; then
            echo "Unexpected Doubao adapter in $name" >&2
            return 1
        fi
        if grep -Fq '/opus_decoder.c"' "$dir/compile_commands.json"; then
            echo "Unexpected Opus build in $name" >&2
            return 1
        fi
    fi
    if [[ $web == OFF ]] && grep -aq 'name="device-ws"' "$bin"; then
        echo "Unexpected embedded UI in $name" >&2
        return 1
    fi
    echo "$name OK ($(wc -c < "$bin") bytes)"
}

check_build esp32c3 doubao auto ON off
check_build esp32c3 deepseek doubao ON on
check_build esp32s3 qwen doubao OFF on
check_build esp32s3 deepseek auto ON off
check_build esp32s3 qwen none ON auto
