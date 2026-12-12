#!/usr/bin/env bash
# 电台纯逻辑模块的主机测试（无 IDF 依赖，folo-cgtn 同款用例）。
set -euo pipefail
cd "$(dirname "$0")/.."
out="$(mktemp -d /tmp/stackchan-radio-tests.XXXXXX)"
cc="${CC:-cc}"
run() {
    local name=$1; shift
    "$cc" -std=c11 -Wall -Wextra -Werror -Imain/audio/radio "$@" -o "$out/$name"
    "$out/$name"
    echo "PASS $name"
}
run test_cgtn_hls tests/radio/test_cgtn_hls.c main/audio/radio/cgtn_hls.c
run test_cgtn_ts tests/radio/test_cgtn_ts.c main/audio/radio/cgtn_ts.c
run test_cgtn_adts tests/radio/test_cgtn_adts.c main/audio/radio/cgtn_adts.c
run test_cgtn_adts_alloc tests/radio/test_cgtn_adts_alloc.c
run test_cgtn_mp3 tests/radio/test_cgtn_mp3.c main/audio/radio/cgtn_mp3.c
run test_cgtn_player tests/radio/test_cgtn_player.c main/audio/radio/cgtn_player.c
run test_cgtn_channels tests/radio/test_cgtn_channels.c main/audio/radio/cgtn_channels.c
echo "ALL RADIO HOST TESTS PASS"
