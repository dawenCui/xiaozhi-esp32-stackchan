# 固件端网络电台（云端 MCP 触发）实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 固件直接 HTTP 拉公共广播流（CGTN/RNZ/BBC/NPR）、自行解码播放，由云端 MCP 工具 `self.radio.play` 触发，去掉 Pi 中转（第二阶段删除）。

**Architecture:** 从 folo-cgtn 移植纯逻辑模块与拉流/解码引擎到 `main/audio/radio/`；解码 PCM 降混单声道、重采样到 24 kHz 后以 PCM 直通包（`AudioPayloadCodec::kPcm24kMono`）灌入现有 `audio_service` 解码队列，输出/音量/清队列/打断语义全部复用。板级新增 `RadioBroadcast` 门面（起停 + 退避重连 + pending 状态机）、MCP 工具与摸头打断接线。

**Tech Stack:** ESP-IDF 6.0.3（`~/esp/esp-idf-v6.0.3`）、esp_audio_codec ~2.5.0（MP3/AAC 解码）、esp_audio_effects ~1.3.0（`esp_ae_rate_cvt`）、FreeRTOS 双任务、LVGL、mcpserver（板级 `mcp.AddTool`）。

**Spec:** `docs/superpowers/specs/2026-12-12-firmware-radio-design.md`（已批准 `818f720a`）

## Global Constraints

- 全中文回复；实现代码前设计已获批准（本计划 + spec 即批准载体）。
- **永远不要删除 `build/` 目录**；**绝不切换/重装共享的 `~/esp/esp-idf`，只用 `~/esp/esp-idf-v6.0.3`**。
- **不要相信 `| tail` 的退出码**：所有验证命令直接看退出码/完整输出。
- 保持 `AUDIO_INPUT_REFERENCE=false`、`CONFIG_USE_SERVER_AEC=n`、输出 24000 Hz；**NS-Net2 必须保持关闭（ns_init=false）**。
- 评审改动贴真实 diff；**未经批准不得 push/发布到外部系统**。
- **烧录是需用户明确同意的外部动作**，每次烧录前单独征求同意。设备串口 `/dev/cu.usbmodem14201`，设备 IP `192.168.3.163`。
- 不在仓库提交固件二进制；不读取/打印 `.env` 敏感值。
- bridge 由用户手动重启（本计划只提醒）。
- 已两次否决的想法不得再提：**「听/说状态色提到情绪色之上」不得再提议**。
- 视觉层硬约束：表情改动只碰绘制层，情绪→舵机/LED 语义（`MapEmotion`/`OverlayFor`/`SetEmotion`/`OnTick`）不变。
- 一律明文 HTTP 流；不引入 HTTPS/TLS、暂停/续播、云端 stop 工具（Out of scope 见 spec §10）。
- folo-cgtn 移植来源固定为 `/Users/dajun/Git/folo-cgtn/main/`；仓库根 `/Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan`。

**构建环境激活（每个编译/烧录步骤前执行一次）：**

```bash
export IDF_PATH=/Users/dajun/esp/esp-idf-v6.0.3
export IDF_PYTHON_ENV_PATH=/Users/dajun/.espressif/python_env/idf6.0_py3.14_env
export ESP_IDF_VERSION=6.0.3
export PATH="$IDF_PATH/tools:$PATH"
eval "$($IDF_PYTHON_ENV_PATH/bin/python $IDF_PATH/tools/idf_tools.py export)"
cd /Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan
python3 scripts/build.py m5stack/core-s3
```
（`build.py` 每次轮换 `sdkconfig`；`config.json` 的 `sdkconfig_append` 每轮自动生效。）

---

### Task 1: 纯逻辑模块移植 + 主机测试脚手架

**Files:**
- Create: `tests/radio/`（6 个从 folo-cgtn 复制的测试 + 1 个自写频道表测试）
- Create: `scripts/test_radio_host.sh`
- Create: `main/audio/radio/cgtn_hls.{c,h}` / `cgtn_ts.{c,h}` / `cgtn_adts.{c,h}` / `cgtn_mp3.{c,h}` / `cgtn_player.{c,h}`（原样复制（仅为 C++ 调用方补 extern "C" 声明保护））
- Create: `main/audio/radio/cgtn_channels.{c,h}`（改编：加 `key` 字段与 `radio_channel_index`）
- Modify: `main/CMakeLists.txt`（SOURCES 加 6 个 .c；INCLUDE_DIRS 加 `audio/radio`）

**Interfaces:**
- Produces: 纯 C 解复用/解析 API（`cgtn_hls_parse`、`cgtn_ts_new/feed/audio_pid`、`cgtn_adts_*`、`cgtn_mp3_*`、`cgtn_player_handle`、`cgtn_player_backoff_ms`）与 `CGTN_CHANNELS[]`、`CGTN_CHANNEL_COUNT`、`radio_channel_index(const char*) -> int`（未知 -1）。Task 3/4/6 使用。

- [ ] **Step 1: 复制测试文件并写频道表测试（RED 前置）**

```bash
cd /Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan
mkdir -p tests/radio
cp /Users/dajun/Git/folo-cgtn/tests/test_cgtn_hls.c tests/radio/
cp /Users/dajun/Git/folo-cgtn/tests/test_cgtn_ts.c tests/radio/
cp /Users/dajun/Git/folo-cgtn/tests/test_cgtn_adts.c tests/radio/
cp /Users/dajun/Git/folo-cgtn/tests/test_cgtn_adts_alloc.c tests/radio/
cp /Users/dajun/Git/folo-cgtn/tests/test_cgtn_mp3.c tests/radio/
cp /Users/dajun/Git/folo-cgtn/tests/test_cgtn_player.c tests/radio/
```

把 `tests/radio/test_cgtn_adts_alloc.c` 中的 `#include "../main/cgtn_adts.c"` 改为 `#include "../../main/audio/radio/cgtn_adts.c"`。

新建 `tests/radio/test_cgtn_channels.c`：

```c
// tests/radio/test_cgtn_channels.c —— 频道表与 key 查询的主机测试。
#include <assert.h>
#include <string.h>

#include "cgtn_channels.h"

int main(void) {
    assert(CGTN_CHANNEL_COUNT == 4);
    assert(strcmp(CGTN_CHANNELS[0].key, "cgtn") == 0);
    assert(strcmp(CGTN_CHANNELS[1].key, "rnz") == 0);
    assert(strcmp(CGTN_CHANNELS[2].key, "bbc") == 0);
    assert(strcmp(CGTN_CHANNELS[3].key, "npr") == 0);
    assert(CGTN_CHANNELS[0].format == CGTN_FMT_HLS_TS_AAC);
    assert(CGTN_CHANNELS[2].format == CGTN_FMT_ICY_MP3);
    assert(radio_channel_index("bbc") == 2);
    assert(radio_channel_index("npr") == 3);
    assert(radio_channel_index("hitfm") == -1);
    assert(radio_channel_index(NULL) == -1);
    return 0;
}
```

新建 `scripts/test_radio_host.sh`（`chmod +x`）：

```bash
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
```

- [ ] **Step 2: 运行测试确认失败（RED）**

Run: `bash scripts/test_radio_host.sh`
Expected: 失败，`cgtn_hls.h: No such file or directory`（模块尚未移植）。

- [ ] **Step 3: 复制纯逻辑模块并编写改编频道表**

```bash
cd /Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan
mkdir -p main/audio/radio
for f in cgtn_hls cgtn_ts cgtn_adts cgtn_mp3 cgtn_player; do
  cp /Users/dajun/Git/folo-cgtn/main/$f.c main/audio/radio/
  cp /Users/dajun/Git/folo-cgtn/main/$f.h main/audio/radio/
done
```

新建 `main/audio/radio/cgtn_channels.h`：

```c
// main/audio/radio/cgtn_channels.h —— 固件电台频道表（含播放地址与流格式）。
#pragma once

#include <stddef.h>

typedef enum {
    CGTN_FMT_HLS_TS_AAC = 0,  // HLS 分片 + MPEG-TS + ADTS AAC（CGTN）
    CGTN_FMT_HLS_ADTS,        // HLS 分片直接是 ADTS AAC，可带 ID3 前缀（当前无频道使用）
    CGTN_FMT_ICY_MP3,         // 连续 ICY 流，MPEG Layer III（RNZ / BBC / NPR）
} cgtn_channel_fmt_t;

typedef struct {
    const char *key;          // MCP 工具参数用的频道 key（ASCII 小写）
    const char *name;         // 显示名
    const char *tag;          // 状态栏显示台名（仅 ASCII）
    const char *url;          // HLS 播放列表（m3u8）或 ICY 流地址
    cgtn_channel_fmt_t format;
} cgtn_channel_t;

extern const cgtn_channel_t CGTN_CHANNELS[];
extern const size_t CGTN_CHANNEL_COUNT;

// key → 频道下标；未知 key 返回 -1。
int radio_channel_index(const char *key);
```

新建 `main/audio/radio/cgtn_channels.c`：

```c
// main/audio/radio/cgtn_channels.c —— 固定 4 台（folo-cgtn 2026-12-07 实测可用）。
#include "cgtn_channels.h"

#include <string.h>

const cgtn_channel_t CGTN_CHANNELS[] = {
    { "cgtn", "CGTN RADIO", "CGTN RADIO AM 846",
      "http://sk.cri.cn/am846.m3u8", CGTN_FMT_HLS_TS_AAC },
    { "rnz", "RNZ PACIFIC", "RNZ PACIFIC",
      "http://radionz-ice.streamguys.com/international.mp3", CGTN_FMT_ICY_MP3 },
    { "bbc", "BBC WORLD SERVICE", "BBC WORLD SERVICE",
      "http://stream.live.vc.bbcmedia.co.uk/bbc_world_service", CGTN_FMT_ICY_MP3 },
    { "npr", "NPR NEWS", "NPR NEWS",
      "http://npr-ice.streamguys1.com/live.mp3", CGTN_FMT_ICY_MP3 },
};

const size_t CGTN_CHANNEL_COUNT = sizeof(CGTN_CHANNELS) / sizeof(CGTN_CHANNELS[0]);

int radio_channel_index(const char *key) {
    if (key == NULL) return -1;
    for (size_t i = 0; i < CGTN_CHANNEL_COUNT; i++) {
        if (strcmp(CGTN_CHANNELS[i].key, key) == 0) return (int)i;
    }
    return -1;
}
```

- [ ] **Step 4: 运行测试确认通过（GREEN）**

Run: `bash scripts/test_radio_host.sh`
Expected: 7 行 `PASS ...` + `ALL RADIO HOST TESTS PASS`，退出码 0。

- [ ] **Step 5: 加进 IDF 构建并全量编译**

`main/CMakeLists.txt` SOURCES 中 `"audio/radio_stream_receiver.cc"` 一行后追加：

```cmake
            "audio/radio/cgtn_hls.c"
            "audio/radio/cgtn_ts.c"
            "audio/radio/cgtn_adts.c"
            "audio/radio/cgtn_mp3.c"
            "audio/radio/cgtn_player.c"
            "audio/radio/cgtn_channels.c"
```

INCLUDE_DIRS 改为（在 `"audio"` 后插入 `"audio/radio"`）：

```cmake
set(INCLUDE_DIRS "." "display" "display/lvgl_display" "display/lvgl_display/jpg" "audio" "audio/radio" "audio/demuxer" "protocols")
```

Run（按 Global Constraints 激活环境后）: `python3 scripts/build.py m5stack/core-s3`
Expected: 构建成功（退出码 0），无 `error:`；`main/audio/radio/*.c` 出现在编译日志。

- [ ] **Step 6: Commit**

```bash
git add tests/radio scripts/test_radio_host.sh main/audio/radio main/CMakeLists.txt
git commit -m "feat(radio): 移植 folo-cgtn 纯逻辑模块与主机测试"
```

---

### Task 2: AudioStreamPacket 支持 PCM 直通包

**Files:**
- Modify: `main/protocols/protocol.h`（加枚举 + 字段）
- Modify: `main/audio/audio_service.cc`（`OpusCodecTask` 解码分支加 PCM 直通）

**Interfaces:**
- Produces: `enum class AudioPayloadCodec : uint8_t { kOpus = 0, kPcm24kMono = 1 };` 与 `AudioStreamPacket::codec`（默认 `kOpus`）。Task 4 的 `OnPcm` 用 `kPcm24kMono` + `sample_rate=24000` 构造包。

- [ ] **Step 1: 给 `AudioStreamPacket` 加 codec 字段**

`main/protocols/protocol.h` 在 `struct AudioStreamPacket` 定义前加：

```cpp
enum class AudioPayloadCodec : uint8_t {
    kOpus = 0,       // 云端 Opus（现有链路，默认）
    kPcm24kMono = 1, // 电台子系统直通：16-bit 单声道 24 kHz PCM
};
```

struct 体内 `std::vector<uint8_t> payload;` 之后追加：

```cpp
    AudioPayloadCodec codec = AudioPayloadCodec::kOpus;
```

- [ ] **Step 2: 编译确认现有包不受影响**

Run: `python3 scripts/build.py m5stack/core-s3`
Expected: 成功。新字段带默认值，现有构造点（`websocket_protocol.cc` 等均为默认构造后赋值）不受影响。

- [ ] **Step 3: `OpusCodecTask` 加 PCM 直通分支**

`main/audio/audio_service.cc` 中把（约 409–444 行）原块：

```cpp
            SetDecodeSampleRate(packet->sample_rate, packet->frame_duration);
            bool decoded = false;
            if (opus_decoder_ != nullptr) {
                task.pcm.resize(decoder_frame_size_);
                esp_audio_dec_in_raw_t raw = {
                    .buffer = (uint8_t*)(packet->payload.data()),
                    .len = (uint32_t)(packet->payload.size()),
                    .consumed = 0,
                    .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
                };
                esp_audio_dec_out_frame_t out_frame = {
                    .buffer = (uint8_t*)(task.pcm.data()),
                    .len = (uint32_t)(task.pcm.size() * sizeof(int16_t)),
                    .decoded_size = 0,
                };
                esp_audio_dec_info_t dec_info = {};
                std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
                auto ret = esp_opus_dec_decode(opus_decoder_, &raw, &out_frame, &dec_info);
                decoder_lock.unlock();
                if (ret == ESP_AUDIO_ERR_OK) {
                    task.pcm.resize(out_frame.decoded_size / sizeof(int16_t));
                    if (decoder_sample_rate_ != codec_->output_sample_rate() &&
                        output_resampler_ != nullptr) {
                        uint32_t target_size = 0;
                        esp_ae_rate_cvt_get_max_out_sample_num(output_resampler_, task.pcm.size(),
                                                               &target_size);
                        std::vector<int16_t> resampled(target_size);
                        uint32_t actual_output = target_size;
                        esp_ae_rate_cvt_process(output_resampler_, (esp_ae_sample_t)task.pcm.data(),
                                                task.pcm.size(), (esp_ae_sample_t)resampled.data(),
                                                &actual_output);
                        resampled.resize(actual_output);
                        task.pcm = std::move(resampled);
                    }
                    decoded = true;
                } else {
                    ESP_LOGE(TAG, "Failed to decode audio after resize, error code: %d", ret);
                }
            } else {
                ESP_LOGE(TAG, "Audio decoder is not configured");
            }
```

替换为：

```cpp
            bool decoded = false;
            if (packet->codec == AudioPayloadCodec::kPcm24kMono) {
                // 电台 PCM 直通：已解码、已重采样到输出率（24 kHz 单声道 int16），跳过 Opus
                if (packet->payload.empty() || packet->payload.size() % sizeof(int16_t) != 0) {
                    ESP_LOGW(TAG, "Dropping malformed PCM packet (%u bytes)",
                             (unsigned)packet->payload.size());
                } else {
                    task.pcm.resize(packet->payload.size() / sizeof(int16_t));
                    std::memcpy(task.pcm.data(), packet->payload.data(), packet->payload.size());
                    decoded = true;
                }
            } else {
                SetDecodeSampleRate(packet->sample_rate, packet->frame_duration);
                if (opus_decoder_ != nullptr) {
                    task.pcm.resize(decoder_frame_size_);
                    esp_audio_dec_in_raw_t raw = {
                        .buffer = (uint8_t*)(packet->payload.data()),
                        .len = (uint32_t)(packet->payload.size()),
                        .consumed = 0,
                        .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
                    };
                    esp_audio_dec_out_frame_t out_frame = {
                        .buffer = (uint8_t*)(task.pcm.data()),
                        .len = (uint32_t)(task.pcm.size() * sizeof(int16_t)),
                        .decoded_size = 0,
                    };
                    esp_audio_dec_info_t dec_info = {};
                    std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
                    auto ret = esp_opus_dec_decode(opus_decoder_, &raw, &out_frame, &dec_info);
                    decoder_lock.unlock();
                    if (ret == ESP_AUDIO_ERR_OK) {
                        task.pcm.resize(out_frame.decoded_size / sizeof(int16_t));
                        if (decoder_sample_rate_ != codec_->output_sample_rate() &&
                            output_resampler_ != nullptr) {
                            uint32_t target_size = 0;
                            esp_ae_rate_cvt_get_max_out_sample_num(output_resampler_, task.pcm.size(),
                                                                   &target_size);
                            std::vector<int16_t> resampled(target_size);
                            uint32_t actual_output = target_size;
                            esp_ae_rate_cvt_process(output_resampler_, (esp_ae_sample_t)task.pcm.data(),
                                                    task.pcm.size(), (esp_ae_sample_t)resampled.data(),
                                                    &actual_output);
                            resampled.resize(actual_output);
                            task.pcm = std::move(resampled);
                        }
                        decoded = true;
                    } else {
                        ESP_LOGE(TAG, "Failed to decode audio after resize, error code: %d", ret);
                    }
                } else {
                    ESP_LOGE(TAG, "Audio decoder is not configured");
                }
            }
```

（`<cstring>` 已在文件第 3 行包含，`std::memcpy` 可直接用。）

- [ ] **Step 4: 编译验证**

Run: `python3 scripts/build.py m5stack/core-s3`
Expected: 成功（退出码 0）。

- [ ] **Step 5: 回归确认 Opus 路径未变**

Run: `bash scripts/test_radio_host.sh`（与本改动无关但保持全绿）；开机对讲留到 Task 8 的 RB 回归。
Expected: 全绿。

- [ ] **Step 6: Commit**

```bash
git add main/protocols/protocol.h main/audio/audio_service.cc
git commit -m "feat(audio): AudioStreamPacket 支持 PCM 直通包（kPcm24kMono）"
```

---

### Task 3: 电台引擎移植（cgtn_stream.c/h 改编）

**Files:**
- Create: `main/audio/radio/cgtn_stream.h`（全新接口）
- Create: `main/audio/radio/cgtn_stream.c`（由 folo-cgtn 复制后按下方补丁脚本改编：剥离控制任务/快照/音量/挂起，PCM 出口改为回调注入）
- Modify: `main/CMakeLists.txt`（SOURCES 加 `"audio/radio/cgtn_stream.c"`）

**Interfaces:**
- Consumes: Task 1 的 cgtn_hls/ts/adts/mp3/channels；`esp_ae_rate_cvt`（`esp_audio_effects` 组件，`audio_service.cc` 已同源使用）。
- Produces: `radio_stream_init(radio_pcm_sink_t, radio_fail_notify_t, radio_playing_t)` / `radio_stream_start(uint8_t channel)` / `radio_stream_stop(void)` / `radio_stream_running(void)`；`RADIO_OUTPUT_RATE=24000`；失败种类 `RADIO_FAIL_FETCH/RADIO_FAIL_DECODE`。Task 4 门面调用。

**移植后行为**：fetch 任务（6 KB 栈）+ audio 任务（8 KB 栈）不变；`start_workers` 仍"先起解码任务等 `s_dec_ready`，再起拉流任务"（AAC 解码器需 ~52 KB 连续堆，必须先于 HTTP 缓冲分配）。解码帧 → downmix mono →（采样率≠24000 时）`esp_ae_rate_cvt` 重采样 → `s_sink(...)`；首帧成功回调 `s_playing_cb`；拉流/解码失败回调 `s_fail_cb`。**无 ctrl 任务、无消息队列、无快照/音量/挂起/暂停**——退避重试由 Task 4 门面驱动。

- [ ] **Step 1: 新建接口头 `main/audio/radio/cgtn_stream.h`**

```c
// main/audio/radio/cgtn_stream.h —— 固件电台引擎接口（拉流/解码/PCM 出口）。
//
// 与 folo-cgtn 版本的区别：去掉控制任务/快照/音量/挂起/暂停；
// 解码后的 PCM 经回调交给 radio_broadcast.cc（已重采样到 RADIO_OUTPUT_RATE）。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define RADIO_OUTPUT_RATE 24000  // 设备扬声器输出率（CoreS3，24 kHz）

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RADIO_FAIL_FETCH = 1,   // 拉流/播放列表/分片失败
    RADIO_FAIL_DECODE = 2,  // 解码器初始化失败或连续坏帧超限
} radio_fail_kind_t;

// 把一帧单声道 int16 PCM 交给上层播放；返回 false 表示上层已拒绝（停止/切代）。
typedef bool (*radio_pcm_sink_t)(const uint8_t *mono16, size_t bytes, uint32_t sample_rate);
// 失败通知；在 worker 任务上下文调用，实现方禁止阻塞。
typedef void (*radio_fail_notify_t)(radio_fail_kind_t kind);
// 首帧成功交给出口时调用一次；在 audio 任务上下文，禁止阻塞。
typedef void (*radio_playing_t)(void);

// 一次性初始化（建 20KB 流缓冲与信号量）。可重复调用，仅更新回调。
esp_err_t radio_stream_init(radio_pcm_sink_t sink, radio_fail_notify_t fail,
                            radio_playing_t playing);

// 起一轮拉流+解码。channel 为 CGTN_CHANNELS 下标。
esp_err_t radio_stream_start(uint8_t channel);

// 停止当前一轮，回收两个 worker 任务。
void radio_stream_stop(void);

bool radio_stream_running(void);

#ifdef __cplusplus
}
#endif
```

- [ ] **Step 2: 复制 folo-cgtn 引擎源**

```bash
cd /Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan
cp /Users/dajun/Git/folo-cgtn/main/cgtn_stream.c main/audio/radio/cgtn_stream.c
```

- [ ] **Step 3: 运行补丁脚本改编**

把以下脚本存到 `/tmp/patch_radio_engine.py` 并执行 `python3 /tmp/patch_radio_engine.py`（脚本内每处替换都断言"恰好命中 1 次"，任何不匹配立即报错，防止静默漏改）：

```python
import pathlib
import sys

p = pathlib.Path("main/audio/radio/cgtn_stream.c")
s = p.read_text()

def rep(old, new, count=1):
    global s
    n = s.count(old)
    assert n == count, f"expected {count} match, got {n} for: {old[:60]!r}"
    s = s.replace(old, new)

# ---- 1) 头部注释 ----
rep("// main/cgtn_stream.c —— 直播引擎(独立拉流任务 → 解复用 + 解码任务 → bsp_audio_write)。",
    "// main/audio/radio/cgtn_stream.c —— 电台直播引擎(拉流任务 → 解复用 + 解码任务 → PCM 出口回调)。")

# ---- 2) includes：去掉 bsp_audio/cgtn_diag/cgtn_net/cgtn_store，加 esp_ae_rate_cvt ----
rep('''#include "cgtn_stream.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "bsp_audio.h"
#include "cgtn_adts.h"
#include "cgtn_channels.h"
#include "cgtn_diag.h"
#include "cgtn_hls.h"
#include "cgtn_mp3.h"
#include "cgtn_net.h"
#include "cgtn_store.h"
#include "cgtn_ts.h"
#include "esp_aac_dec.h"
#include "esp_mp3_dec.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
''',
'''#include "cgtn_stream.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cgtn_adts.h"
#include "cgtn_channels.h"
#include "cgtn_hls.h"
#include "cgtn_mp3.h"
#include "cgtn_ts.h"
#include "esp_aac_dec.h"
#include "esp_ae_rate_cvt.h"
#include "esp_mp3_dec.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
''')

# ---- 3) 删除旧消息枚举（保留三个事件，在下面的事件出口里重新定义） ----
rep('''typedef enum {
    MSG_NET_UP = 1,
    MSG_NET_DOWN,
    MSG_NO_CRED,
    MSG_CRED_SET,
    MSG_TOGGLE_PAUSE,
    MSG_SET_CHANNEL,
    MSG_SET_VOLUME,
    MSG_TOGGLE_MUTE,
    MSG_EVT_PLAYING,
    MSG_EVT_FETCH_FAIL,
    MSG_EVT_AUDIO_FAIL,
    MSG_SUSPEND,
    MSG_RESUME,
} msg_type_t;

typedef struct {
    uint8_t type;
    uint8_t value;
    uint8_t gen;
} msg_t;

''', '')

# ---- 4) 全局量：删队列/锁/挂起/音量/elapsed，加回调 ----
rep('''static QueueHandle_t s_queue;
static StreamBufferHandle_t s_buf;
''',
'''static StreamBufferHandle_t s_buf;
''')
rep('''static SemaphoreHandle_t s_snap_mutex;
static SemaphoreHandle_t s_audio_mutex;
static SemaphoreHandle_t s_ack_fetch;
static SemaphoreHandle_t s_ack_audio;
static SemaphoreHandle_t s_dec_ready;
static SemaphoreHandle_t s_ack_suspend;
''',
'''static SemaphoreHandle_t s_ack_fetch;
static SemaphoreHandle_t s_ack_audio;
static SemaphoreHandle_t s_dec_ready;
''')
rep('''// 设置浮层打开期间的挂起状态(只在控制任务里读写)。
static bool s_suspended;
static bool s_suspend_paused;      // 挂起导致过暂停,RESUME 时恢复
static bool s_pending_start;       // 挂起期间被压住的一次起流
static bool s_suspend_ack_pending; // worker 停止后回执 suspend()

static cgtn_snapshot_t s_snap;
static uint8_t s_channel;
static uint8_t s_volume;
static uint8_t s_prev_volume;
static bool s_vol_dirty;
static bool s_ch_dirty;
static uint64_t s_elapsed_ms;
''',
'''static uint8_t s_channel;

// 出口回调（由 radio_broadcast.cc 注入）
static radio_pcm_sink_t s_sink;
static radio_fail_notify_t s_fail_cb;
static radio_playing_t s_playing_cb;
''')

# ---- 5) 快照 + 命令投递 + 音量 整段 → 事件出口 ----
i = s.index("// ---------------------------------------------------------------------------\n// 快照\n")
end_marker = "static void apply_volume(uint8_t volume) {"
j = s.index(end_marker, i)
# apply_volume 函数体到其后第一个 "}\n" 结束（body 内无嵌套大括号）
k = s.index("}\n", s.index("xSemaphoreGive(s_audio_mutex);", j)) + 2
s = s[:i] + '''// ---------------------------------------------------------------------------
// 事件出口：起播/失败经回调交给 radio_broadcast.cc 的状态机
// ---------------------------------------------------------------------------
typedef enum {
    MSG_EVT_PLAYING = 1,
    MSG_EVT_FETCH_FAIL,
    MSG_EVT_AUDIO_FAIL,
} msg_type_t;

static void post_msg(uint8_t type, uint8_t value, uint8_t gen) {
    (void)value;
    (void)gen;
    if (type == MSG_EVT_PLAYING) {
        if (s_playing_cb) s_playing_cb();
    } else if (type == MSG_EVT_FETCH_FAIL) {
        if (s_fail_cb) s_fail_cb(RADIO_FAIL_FETCH);
    } else if (type == MSG_EVT_AUDIO_FAIL) {
        if (s_fail_cb) s_fail_cb(RADIO_FAIL_DECODE);
    }
}
''' + s[k:]

# ---- 6) audio_run_t 加重采样器字段 ----
rep('''    bool configured;
    bool started;
    bool failed;
''',
'''    bool configured;
    bool started;
    bool failed;
    esp_ae_rate_cvt_handle_t cvt;
    uint8_t *cvt_out;
    size_t cvt_cap;
''')

# ---- 7) pcm_reserve 之后追加 cvt_reserve ----
rep('''static bool pcm_reserve(audio_run_t *a, size_t need) {
    if (need <= a->cap) return true;
    if (need > PCM_MAX_BYTES) return false;
    uint8_t *p = realloc(a->pcm, need);
    if (!p) return false;
    a->pcm = p;
    a->cap = need;
    return true;
}
''',
'''static bool pcm_reserve(audio_run_t *a, size_t need) {
    if (need <= a->cap) return true;
    if (need > PCM_MAX_BYTES) return false;
    uint8_t *p = realloc(a->pcm, need);
    if (!p) return false;
    a->pcm = p;
    a->cap = need;
    return true;
}

static bool cvt_reserve(audio_run_t *a, size_t need) {
    if (need <= a->cvt_cap) return true;
    uint8_t *p = realloc(a->cvt_out, need);
    if (!p) return false;
    a->cvt_out = p;
    a->cvt_cap = need;
    return true;
}
''')

# ---- 8) audio_configure：去掉 BSP 输出设置，改为建重采样器 ----
rep('''static bool audio_configure(audio_run_t *a, uint32_t rate, uint8_t src_channels) {
    if (rate < 8000 || rate > 96000 || (src_channels != 1 && src_channels != 2)) return false;
    // Passport 只有单个扬声器:BSP 的 I2S 按 channel_mask 单槽(MONO)工作,
    // 双声道数据压进单槽会让播放速率减半(真机实测 48k 只消耗 24k)。
    // 与 leo-radio 相同的做法:解码后降混为单声道,按 1 ch 打开 codec。
    xSemaphoreTake(s_audio_mutex, portMAX_DELAY);
    esp_err_t err = bsp_audio_set_format(rate, 16, 1);
    if (err == ESP_OK) bsp_audio_set_volume(s_volume);
    xSemaphoreGive(s_audio_mutex);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "音频格式设置失败(%u Hz / 1 ch): %s", (unsigned)rate,
                 esp_err_to_name(err));
        return false;
    }
    a->rate = rate;
    a->src_channels = src_channels;
    a->configured = true;
    return true;
}
''',
'''static bool audio_configure(audio_run_t *a, uint32_t rate, uint8_t src_channels) {
    if (rate < 8000 || rate > 96000 || (src_channels != 1 && src_channels != 2)) return false;
    // 扬声器输出固定在 RADIO_OUTPUT_RATE：解码帧降混单声道后，非 24 kHz 的
    // 源（CGTN 48k / NPR 44.1k）在这里建重采样器。
    a->rate = rate;
    a->src_channels = src_channels;
    if (rate != RADIO_OUTPUT_RATE) {
        esp_ae_rate_cvt_cfg_t cfg = {
            .src_rate = rate,
            .dest_rate = RADIO_OUTPUT_RATE,
            .channel = 1,
            .bits_per_sample = ESP_AUDIO_BIT16,
            .complexity = 2,
            .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,
        };
        if (esp_ae_rate_cvt_open(&cfg, &a->cvt) != ESP_OK || a->cvt == nullptr) {
            ESP_LOGE(TAG, "重采样器创建失败(%u -> %u Hz)", (unsigned)rate,
                     (unsigned)RADIO_OUTPUT_RATE);
            return false;
        }
    }
    a->configured = true;
    return true;
}
''')

# ---- 9) decode_frame 尾部：bsp_audio_write + elapsed → 重采样 + sink ----
rep('''    size_t pcm_bytes = out.decoded_size;
    if (a->src_channels == 2) {
        pcm_bytes = downmix_mono(a->pcm, pcm_bytes);
        if (pcm_bytes == 0) return;
    }
    if (bsp_audio_write(a->pcm, pcm_bytes) != ESP_OK) {
        ESP_LOGW(TAG, "PCM 写入失败");
        a->failed = true;
        return;
    }
    s_elapsed_ms += (uint64_t)pcm_bytes * 1000ULL / ((uint64_t)a->rate * 2ULL);
    snap_set_elapsed_s((uint32_t)(s_elapsed_ms / 1000ULL));
    if (!a->started) {
        a->started = true;
        post_msg(MSG_EVT_PLAYING, 0, s_gen);
    }
''',
'''    size_t pcm_bytes = out.decoded_size;
    if (a->src_channels == 2) {
        pcm_bytes = downmix_mono(a->pcm, pcm_bytes);
        if (pcm_bytes == 0) return;
    }
    const uint8_t *out_buf = a->pcm;
    size_t out_bytes = pcm_bytes;
    if (a->cvt != nullptr) {
        const uint32_t in_samples = (uint32_t)(pcm_bytes / sizeof(int16_t));
        uint32_t max_out = 0;
        esp_ae_rate_cvt_get_max_out_sample_num(a->cvt, in_samples, &max_out);
        if (!cvt_reserve(a, (size_t)max_out * sizeof(int16_t))) {
            ESP_LOGE(TAG, "PCM 重采样缓冲扩容失败");
            a->failed = true;
            return;
        }
        uint32_t out_samples = max_out;
        esp_ae_rate_cvt_process(a->cvt, (esp_ae_sample_t)a->pcm, in_samples,
                                (esp_ae_sample_t)a->cvt_out, &out_samples);
        out_buf = a->cvt_out;
        out_bytes = (size_t)out_samples * sizeof(int16_t);
    }
    if (s_sink == nullptr || !s_sink(out_buf, out_bytes, RADIO_OUTPUT_RATE)) {
        ESP_LOGW(TAG, "PCM 出口拒收,结束本轮");
        a->failed = true;
        return;
    }
    if (!a->started) {
        a->started = true;
        post_msg(MSG_EVT_PLAYING, 0, s_gen);
    }
''')

# ---- 10) audio_task 清理段加重采样器释放 ----
rep('''    cgtn_ts_delete(ts);
    cgtn_adts_delete(adts);
    cgtn_mp3_delete(mp3);
    free(a.pcm);
''',
'''    cgtn_ts_delete(ts);
    cgtn_adts_delete(adts);
    cgtn_mp3_delete(mp3);
    if (a.cvt) esp_ae_rate_cvt_close(a.cvt);
    free(a.cvt_out);
    free(a.pcm);
''')

# ---- 11) 删 player_event（保留 drain_sem），start/stop_workers 里删 flush_pending ----
rep('''// ---------------------------------------------------------------------------
// 控制任务
// ---------------------------------------------------------------------------
static cgtn_player_step_t player_event(cgtn_player_t *p, cgtn_event_t ev) {
    cgtn_player_step_t step = cgtn_player_handle(p, ev);
    snap_set_state(p->state);
    return step;
}

static void drain_sem''',
'''static void drain_sem''')
rep('''static void start_workers(void) {
    flush_pending();
    s_gen++;''',
'''static void start_workers(void) {
    s_gen++;''')
rep('''    xStreamBufferReset(s_buf);
    flush_pending();  // 音频已停,落盘安全
}''',
'''    xStreamBufferReset(s_buf);
}''')

# ---- 12) 删 handle_msg + ctrl_task + 旧 init，追加新对外接口 ----
i = s.index("static void handle_msg(cgtn_player_t *p")
j = s.index("// ---------------------------------------------------------------------------\n// 初始化")
s = s[:i] + s[j:]
i = s.index("// ---------------------------------------------------------------------------\n// 初始化")
s = s[:i] + '''// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------
esp_err_t radio_stream_init(radio_pcm_sink_t sink, radio_fail_notify_t fail,
                            radio_playing_t playing) {
    s_sink = sink;
    s_fail_cb = fail;
    s_playing_cb = playing;
    if (s_buf != nullptr) return ESP_OK;
    s_ack_fetch = xSemaphoreCreateBinary();
    s_ack_audio = xSemaphoreCreateBinary();
    s_dec_ready = xSemaphoreCreateBinary();
    s_buf = xStreamBufferCreate(CGTN_STREAM_BUF_BYTES, 1024);
    if (!s_ack_fetch || !s_ack_audio || !s_dec_ready || !s_buf) {
        ESP_LOGE(TAG, "电台引擎资源创建失败");
        return ESP_ERR_NO_MEM;
    }
    log_heap("引擎就绪");
    return ESP_OK;
}

esp_err_t radio_stream_start(uint8_t channel) {
    if (channel >= CGTN_CHANNEL_COUNT) return ESP_ERR_INVALID_ARG;
    if (s_buf == nullptr) return ESP_ERR_INVALID_STATE;
    s_channel = channel;
    start_workers();
    return s_streaming ? ESP_OK : ESP_FAIL;
}

void radio_stream_stop(void) {
    stop_workers();
}

bool radio_stream_running(void) {
    return s_streaming;
}
'''

p.write_text(s)
print("patched OK, lines:", len(s.splitlines()))
```

- [ ] **Step 4: 静态审计残留引用**

Run: `grep -n "snap_\|s_volume\|s_prev_volume\|s_vol_dirty\|s_ch_dirty\|s_queue\|s_suspended\|s_suspend\|s_ack_suspend\|s_snap\|s_audio_mutex\|flush_pending\|apply_volume\|handle_msg\|ctrl_task\|player_event\|bsp_audio\|cgtn_store\|cgtn_diag\|cgtn_net\|s_elapsed" main/audio/radio/cgtn_stream.c`
Expected: 无输出（grep 退出码 1；不要用 `| tail` 判断）。

- [ ] **Step 5: CMake 加引擎源并编译**

`main/CMakeLists.txt` SOURCES 里 `"audio/radio/cgtn_channels.c"` 后追加：

```cmake
            "audio/radio/cgtn_stream.c"
```

Run: `python3 scripts/build.py m5stack/core-s3`
Expected: 成功（退出码 0），无 `error:` / `warning: unused` 相关 `-Werror` 失败。

- [ ] **Step 6: Commit**

```bash
git add main/audio/radio/cgtn_stream.c main/audio/radio/cgtn_stream.h main/CMakeLists.txt
git commit -m "feat(radio): 移植拉流解码引擎，PCM 出口改为音频队列注入"
```

---

### Task 4: RadioBroadcast 门面（起停 / 退避重连 / pending 友好接口）

**Files:**
- Create: `main/audio/radio/radio_broadcast.h`
- Create: `main/audio/radio/radio_broadcast.cc`
- Modify: `main/CMakeLists.txt`（SOURCES 加 `"audio/radio/radio_broadcast.cc"`）

**Interfaces:**
- Consumes: Task 3 引擎 API；Task 2 `AudioPayloadCodec::kPcm24kMono`；`cgtn_player_handle`（Task 1）；`Application::GetInstance().GetAudioService().PushPacketToDecodeQueue`。
- Produces: `class RadioBroadcast { bool Start(int channel); void Stop(); bool IsPlaying(); const char* CurrentTag(); }`。Task 6 板级使用。

**线程模型（关键设计，实现必须保持）：**
- worker 回调（`OnPcm/OnFail/OnPlaying`）**绝不拿 `mu_`**，只做原子标记 / 立即排一次 10 ms 的 `retry_timer_`，避免 `Stop()`（持 `mu_` 等 worker ack，最长 `WORKER_STOP_TIMEOUT_MS=8s`）与 worker 自锁。
- 所有引擎启停与 player 状态机推进都发生在 `mu_` 保护下的 `retry_timer_` / `maint_timer_` / 板级 `Start/Stop` 里。
- `pending_playing_` 由 200 ms 周期 `maint_timer_` 吸收（`PLAYING_STARTED` 只重置退避计数，不阻塞 worker）。

- [ ] **Step 1: 新建 `main/audio/radio/radio_broadcast.h`**

```cpp
// main/audio/radio/radio_broadcast.h —— 固件电台门面：状态机 + 重试调度。
//
// 拉流/解码任务在 cgtn_stream.c；本类只负责起停、退避重连与生命周期。
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "esp_timer.h"

#include "cgtn_player.h"
#include "cgtn_stream.h"

class RadioBroadcast {
public:
    RadioBroadcast();
    ~RadioBroadcast();

    // channel 为 CGTN_CHANNELS 下标；成功后 IsPlaying() 为 true（含退避重连期）。
    bool Start(int channel);
    void Stop();
    bool IsPlaying() const { return active_.load(); }
    const char* CurrentTag() const;

private:
    static bool OnPcm(const uint8_t* mono16, size_t bytes, uint32_t sample_rate);
    static void OnFail(radio_fail_kind_t kind);
    static void OnPlaying(void);
    static void RetryTimerCb(void* arg);
    static void MaintTimerCb(void* arg);

    void ApplyPendingPlayingLocked();
    void ScheduleRetryLocked(uint32_t delay_ms);
    bool StartWorkersLocked();

    mutable std::mutex mu_;
    cgtn_player_t player_ = {};
    esp_timer_handle_t retry_timer_ = nullptr;
    esp_timer_handle_t maint_timer_ = nullptr;
    int channel_ = 0;
    std::atomic<bool> active_{false};
    std::atomic<bool> pending_playing_{false};
    std::atomic<int> pending_fail_kind_{0};
    bool engine_ready_ = false;

    static RadioBroadcast* s_instance;
};
```

- [ ] **Step 2: 新建 `main/audio/radio/radio_broadcast.cc`**

```cpp
#include "radio_broadcast.h"

#include <memory>

#include <esp_log.h>

#include "application.h"
#include "audio_service.h"
#include "protocols/protocol.h"

#include "cgtn_channels.h"
#include "cgtn_stream.h"

static const char* TAG = "radio";

RadioBroadcast* RadioBroadcast::s_instance = nullptr;

RadioBroadcast::RadioBroadcast() {
    cgtn_player_init(&player_);

    esp_timer_create_args_t retry_args = {};
    retry_args.callback = &RadioBroadcast::RetryTimerCb;
    retry_args.arg = this;
    retry_args.dispatch_method = ESP_TIMER_TASK;
    retry_args.name = "radio_retry";
    retry_args.skip_unhandled_events = true;
    esp_timer_create(&retry_args, &retry_timer_);

    esp_timer_create_args_t maint_args = {};
    maint_args.callback = &RadioBroadcast::MaintTimerCb;
    maint_args.arg = this;
    maint_args.dispatch_method = ESP_TIMER_TASK;
    maint_args.name = "radio_maint";
    maint_args.skip_unhandled_events = true;
    esp_timer_create(&maint_args, &maint_timer_);

    s_instance = this;
    engine_ready_ = radio_stream_init(&RadioBroadcast::OnPcm, &RadioBroadcast::OnFail,
                                      &RadioBroadcast::OnPlaying) == ESP_OK;
    if (!engine_ready_) {
        ESP_LOGE(TAG, "radio engine init failed");
    }
}

RadioBroadcast::~RadioBroadcast() {
    Stop();
    s_instance = nullptr;
}

bool RadioBroadcast::Start(int channel) {
    if (channel < 0 || channel >= static_cast<int>(CGTN_CHANNEL_COUNT)) return false;
    std::lock_guard<std::mutex> lock(mu_);
    if (active_.load()) return true;
    if (!engine_ready_) return false;
    channel_ = channel;
    cgtn_player_init(&player_);
    // xiaozhi 能收到云端工具调用就意味着 Wi-Fi 已就绪，直接按 WIFI_UP 进直播
    (void)cgtn_player_handle(&player_, CGTN_EV_WIFI_UP);
    pending_fail_kind_.store(0);
    pending_playing_.store(false);
    active_.store(true);
    if (!StartWorkersLocked()) {
        active_.store(false);
        return false;
    }
    esp_timer_start_periodic(maint_timer_, 200 * 1000);
    ESP_LOGI(TAG, "started: %s", CGTN_CHANNELS[channel_].tag);
    return true;
}

void RadioBroadcast::Stop() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!active_.load()) return;
    active_.store(false);
    if (retry_timer_ != nullptr) esp_timer_stop(retry_timer_);
    if (maint_timer_ != nullptr) esp_timer_stop(maint_timer_);
    radio_stream_stop();
    ESP_LOGI(TAG, "stopped: %s", CGTN_CHANNELS[channel_].tag);
}

const char* RadioBroadcast::CurrentTag() const {
    return CGTN_CHANNELS[channel_].tag;
}

// ---- worker 回调：禁止阻塞、禁止拿 mu_ ----
bool RadioBroadcast::OnPcm(const uint8_t* mono16, size_t bytes, uint32_t sample_rate) {
    RadioBroadcast* self = s_instance;
    if (self == nullptr || !self->active_.load()) return false;
    if (bytes == 0 || bytes % sizeof(int16_t) != 0) return true;
    auto packet = std::make_unique<AudioStreamPacket>();
    packet->sample_rate = static_cast<int>(sample_rate);
    packet->frame_duration = 0;
    packet->codec = AudioPayloadCodec::kPcm24kMono;
    packet->payload.assign(mono16, mono16 + bytes);
    // wait=true 以播放速度为节奏反压拉流；ClearDecodeQueue 换代时返回 false
    return Application::GetInstance().GetAudioService().PushPacketToDecodeQueue(
        std::move(packet), true);
}

void RadioBroadcast::OnFail(radio_fail_kind_t kind) {
    RadioBroadcast* self = s_instance;
    if (self == nullptr || !self->active_.load()) return;
    self->pending_fail_kind_.store(static_cast<int>(kind));
    if (self->retry_timer_ != nullptr) {
        esp_timer_stop(self->retry_timer_);
        // 10ms 后交给定时器任务收尸重试：此刻 worker 正在回调里，不能同步停它
        esp_timer_start_once(self->retry_timer_, 10 * 1000);
    }
}

void RadioBroadcast::OnPlaying(void) {
    RadioBroadcast* self = s_instance;
    if (self == nullptr) return;
    self->pending_playing_.store(true);
}

// ---- 定时器：持 mu_，推进状态机 ----
void RadioBroadcast::RetryTimerCb(void* arg) {
    auto* self = static_cast<RadioBroadcast*>(arg);
    std::lock_guard<std::mutex> lock(self->mu_);
    if (!self->active_.load()) return;
    radio_stream_stop();  // 失败后 worker 已自行挂起并让出 ack，这里只收尸
    const int kind = self->pending_fail_kind_.exchange(0);
    if (kind != 0) {
        cgtn_event_t ev =
            (kind == RADIO_FAIL_DECODE) ? CGTN_EV_DECODE_FAIL : CGTN_EV_SEGMENT_FAIL;
        cgtn_player_step_t step = cgtn_player_handle(&self->player_, ev);
        ESP_LOGW(TAG, "stream failure (kind=%d), retry in %u ms", kind, (unsigned)step.delay_ms);
        self->ScheduleRetryLocked(step.delay_ms ? step.delay_ms : 1000);
        return;
    }
    self->ApplyPendingPlayingLocked();
    cgtn_player_step_t step = cgtn_player_handle(&self->player_, CGTN_EV_RETRY_TICK);
    if (step.action != CGTN_ACT_START_STREAM || !self->StartWorkersLocked()) {
        step = cgtn_player_handle(&self->player_, CGTN_EV_SEGMENT_FAIL);
        ESP_LOGW(TAG, "radio restart failed, retry in %u ms", (unsigned)step.delay_ms);
        self->ScheduleRetryLocked(step.delay_ms ? step.delay_ms : 1000);
    }
}

void RadioBroadcast::MaintTimerCb(void* arg) {
    auto* self = static_cast<RadioBroadcast*>(arg);
    std::lock_guard<std::mutex> lock(self->mu_);
    if (!self->active_.load()) return;
    self->ApplyPendingPlayingLocked();
}

void RadioBroadcast::ApplyPendingPlayingLocked() {
    if (pending_playing_.exchange(false)) {
        (void)cgtn_player_handle(&player_, CGTN_EV_PLAYING_STARTED);
    }
}

void RadioBroadcast::ScheduleRetryLocked(uint32_t delay_ms) {
    if (retry_timer_ == nullptr) return;
    esp_timer_stop(retry_timer_);
    esp_timer_start_once(retry_timer_, static_cast<uint64_t>(delay_ms) * 1000);
}

bool RadioBroadcast::StartWorkersLocked() {
    if (radio_stream_start(static_cast<uint8_t>(channel_)) != ESP_OK) {
        ESP_LOGE(TAG, "radio_stream_start failed: %s", CGTN_CHANNELS[channel_].tag);
        return false;
    }
    return true;
}
```

- [ ] **Step 3: CMake 加门面源并编译**

`main/CMakeLists.txt` SOURCES 里 `"audio/radio/cgtn_stream.c"` 后追加：

```cmake
            "audio/radio/radio_broadcast.cc"
```

Run: `python3 scripts/build.py m5stack/core-s3`
Expected: 成功（退出码 0），`radio_broadcast.cc` 编译通过、无链接错误（此时尚无调用方，正常）。

- [ ] **Step 4: Commit**

```bash
git add main/audio/radio/radio_broadcast.h main/audio/radio/radio_broadcast.cc main/CMakeLists.txt
git commit -m "feat(radio): RadioBroadcast 门面（起停/退避重连/播放态跟踪）"
```

---

### Task 5: 显示与表情（状态栏台名 + radio 表情）

**Files:**
- Modify: `main/display/display.h`（加两个虚函数，默认空实现）
- Modify: `main/display/lcd_display.h`（成员 + override 声明）
- Modify: `main/display/lcd_display.cc`（两个消息样式分支建 `radio_label_`；实现 Show/Hide）
- Modify: `main/boards/m5stack/core-s3/m5stack_core_s3.cc`（`shizhou_avatar::Overlay` 加 `music_notes`、`DrawOverlay` 画音符、`LvglAvatar` 无改动表情逻辑；`M5StackAvatarDisplay` 加 `SetRadioFace(bool)`、`radio_mode_` 保活）

**Interfaces:**
- Produces: `Display::ShowRadioChannel(const std::string& tag)` / `Display::HideRadioChannel()`（基类空实现）；`M5StackAvatarDisplay::SetRadioFace(bool on)`。Task 6 板级调用。
- 视觉层硬约束：只加绘制与显隐，不改 `MapEmotion/OverlayFor/SetEmotion/OnTick` 语义。

- [ ] **Step 1: `display.h` 加虚函数**

`main/display/display.h` 在 `virtual void SetNotifyBadge(bool on) {}` 之后加：

```cpp
    // 电台模式：状态栏显示台名（基类空实现）
    virtual void ShowRadioChannel(const std::string& tag) {}
    virtual void HideRadioChannel() {}
```

- [ ] **Step 2: `lcd_display.h` 加成员与声明**

成员区 `lv_obj_t* bell_label_ = nullptr;` 之后加：

```cpp
    lv_obj_t* radio_label_ = nullptr;
```

public 区 `virtual void SetNotifyBadge(bool on) override;` 之后加：

```cpp
    virtual void ShowRadioChannel(const std::string& tag) override;
    virtual void HideRadioChannel() override;
```

- [ ] **Step 3: 两个消息样式分支各建 `radio_label_`**

`main/display/lcd_display.cc` 在**两处** `bell_label_` 创建块（现为 484–489 与 978–983 行附近）之后各插入：

```cpp
    radio_label_ = lv_label_create(status_bar_);
    lv_label_set_text(radio_label_, "");
    lv_obj_set_style_text_font(radio_label_, text_font, 0);
    lv_obj_set_style_text_color(radio_label_, lv_color_hex(0x29B6F6), 0);
    lv_label_set_long_mode(radio_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_width(radio_label_, LV_HOR_RES * 0.6);
    lv_obj_set_style_text_align(radio_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(radio_label_, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_add_flag(radio_label_, LV_OBJ_FLAG_HIDDEN);
```

（若某分支的字体变量名不是 `text_font`，以其本分支现有文本标签所用字体为准。）

- [ ] **Step 4: 实现 Show/Hide（放在 `SetNotifyBadge` 实现之后）**

```cpp
void LcdDisplay::ShowRadioChannel(const std::string& tag) {
    DisplayLockGuard lock(this);
    if (radio_label_ == nullptr) {
        return;
    }
    lv_label_set_text(radio_label_, tag.c_str());
    lv_obj_remove_flag(radio_label_, LV_OBJ_FLAG_HIDDEN);
    // 台名占用居中位，暂时让出状态文案（停止时恢复）
    if (status_label_ != nullptr) {
        lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    }
}

void LcdDisplay::HideRadioChannel() {
    DisplayLockGuard lock(this);
    if (radio_label_ == nullptr) {
        return;
    }
    lv_obj_add_flag(radio_label_, LV_OBJ_FLAG_HIDDEN);
    if (status_label_ != nullptr) {
        lv_obj_remove_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    }
}
```

- [ ] **Step 5: 表情层加音符 Overlay**

`m5stack_core_s3.cc` `struct Overlay`（约 507–521 行）末尾 `bool zzz = false;` 后加：

```cpp
    bool music_notes = false;
```

`DrawOverlay` 函数末尾（`if (expression_ == Expression::Relaxed) { ... }` 块之后、函数收尾 `}` 之前）加：

```cpp
        if (overlay_.music_notes) {
            // 电台聆听：两枚琥珀音符飘在右上角
            auto draw_note = [&](int nx, int ny, int s) {
                DrawLine(layer, nx, ny, nx, ny + s * 12 / 10, 3, true, c.amber);
                FillCircle(layer, nx - 5, ny + s * 12 / 10, 4, c.amber);
                DrawLine(layer, nx, ny, nx + s / 2, ny + s / 3, 3, true, c.amber);
            };
            draw_note(258, 40, 16);
            draw_note(282, 28, 12);
        }
```

- [ ] **Step 6: `M5StackAvatarDisplay` 加 radio 面与空闲保活**

成员区 `bool notify_badge_ = false;` 后加：

```cpp
    bool radio_mode_ = false;
```

public 区（`SetNotifyUpdater` 附近）加：

```cpp
    void SetRadioFace(bool on) {
        if (!avatar_.IsReady()) return;
        DisplayLockGuard lock(this);
        radio_mode_ = on;
        shizhou_avatar::Overlay o;
        if (on) {
            o.music_notes = true;
            avatar_.SetExpression(shizhou_avatar::Expression::Relaxed);
            SetActiveLocked(true);
            BumpIdleTimerLocked();
        }
        avatar_.SetOverlay(o);
    }
```

`IdleTimerCallback` 改为（电台播放期间保持顶栏与表情，不进入空闲收起）：

```cpp
    static void IdleTimerCallback(void* arg) {
        auto self = static_cast<M5StackAvatarDisplay*>(arg);
        DisplayLockGuard lock(self);
        if (self->radio_mode_) {
            self->BumpIdleTimerLocked();
            return;
        }
        self->SetActiveLocked(false);
    }
```

- [ ] **Step 7: 编译验证**

Run: `python3 scripts/build.py m5stack/core-s3`
Expected: 成功；两个 `radio_label_` 创建分支都编过。

- [ ] **Step 8: Commit**

```bash
git add main/display main/boards/m5stack/core-s3/m5stack_core_s3.cc
git commit -m "feat(display): 电台状态栏台名与头像音符表情"
```

---

### Task 6: 板级接线（MCP 工具 / pending 起播 / 摸头打断 / 构建配置）

**Files:**
- Modify: `main/boards/m5stack/core-s3/m5stack_core_s3.cc`
- Modify: `main/boards/m5stack/core-s3/config.json`

**Interfaces:**
- Consumes: `RadioBroadcast`（Task 4）、`M5StackAvatarDisplay::SetRadioFace` / `Display::ShowRadioChannel`（Task 5）、`radio_channel_index` / `CGTN_CHANNELS`（Task 1）、`AudioService::EnableOutput/EnableVoiceProcessing/EnableWakeWordDetection/ClearDecodeQueue`。
- Produces: MCP 工具 `self.radio.play`；板级 `StartRadio/StopRadio/MaybeStartPendingRadio`、成员 `radio_broadcast_/pending_radio_channel_/radio_active_`。

- [ ] **Step 1: 头文件与成员**

include 区（`#include "radio_stream_receiver.h"` 之后）加：

```cpp
#include "audio/radio/radio_broadcast.h"
#include "audio/radio/cgtn_channels.h"
```

成员区 `std::unique_ptr<RadioStreamReceiver> radio_receiver_;` 之后加：

```cpp
    std::unique_ptr<RadioBroadcast> radio_broadcast_;
    int pending_radio_channel_ = -1;
    bool radio_active_ = false;
```

- [ ] **Step 2: 构造器里创建门面 + 注册 MCP 工具**

构造器中 `InitializeMorningGreeting();` 之后加：

```cpp
        radio_broadcast_ = std::make_unique<RadioBroadcast>();
        RegisterRadioMcpTools();
```

- [ ] **Step 3: 新增 `RegisterRadioMcpTools()`（与 `RegisterHeadMcpTools()` 并列）**

```cpp
    void RegisterRadioMcpTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.radio.play",
            "Play an international radio broadcast on the speaker. Call only when the user "
            "explicitly asks to listen to a radio station or broadcast. Channels: "
            "cgtn (CGTN English AM 846), rnz (RNZ Pacific, New Zealand), "
            "bbc (BBC World Service), npr (NPR News, US).",
            PropertyList({Property("channel", kPropertyTypeString)}),
            [this](const PropertyList& p) -> ReturnValue {
                auto key = p["channel"].value<std::string>();
                int idx = radio_channel_index(key.c_str());
                if (idx < 0) {
                    ESP_LOGW(TAG, "MCP radio.play unknown channel: %s", key.c_str());
                    return std::string("{\"ok\":false,\"error\":\"unknown channel\"}");
                }
                pending_radio_channel_ = idx;
                ESP_LOGI(TAG, "MCP radio.play pending: %s", key.c_str());
                MaybeStartPendingRadio();
                const std::string status = radio_active_ ? "playing" : "scheduled";
                return std::string("{\"ok\":true,\"channel\":\"") + key +
                       "\",\"status\":\"" + status + "\"}";
            });
    }
```

- [ ] **Step 4: 新增 Start/Stop/MaybeStart（私有成员函数，放在 `RegisterRadioMcpTools` 之后）**

```cpp
    void MaybeStartPendingRadio() {
        if (pending_radio_channel_ < 0) return;
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) return;
        const int channel = pending_radio_channel_;
        pending_radio_channel_ = -1;
        StartRadio(channel);
    }

    void StartRadio(int channel) {
        if (radio_active_) return;
        auto& app = Application::GetInstance();
        app.GetAudioService().ClearDecodeQueue();
        app.GetAudioService().EnableOutput(true);
        app.GetAudioService().EnableVoiceProcessing(false);
        app.GetAudioService().EnableWakeWordDetection(false);
        radio_active_ = true;
        if (!radio_broadcast_ || !radio_broadcast_->Start(channel)) {
            ESP_LOGE(TAG, "Radio start failed: channel=%d", channel);
            StopRadio("start_failed");
            if (display_) display_->SetChatMessage("system", "广播起播失败");
            return;
        }
        if (display_) {
            static_cast<M5StackAvatarDisplay*>(display_)->SetRadioFace(true);
            display_->ShowRadioChannel(CGTN_CHANNELS[channel].tag);
        }
        RefreshLeds();
        ESP_LOGI(TAG, "Radio started: %s", CGTN_CHANNELS[channel].tag);
    }

    void StopRadio(const char* reason) {
        if (!radio_active_) return;
        radio_active_ = false;
        if (radio_broadcast_) radio_broadcast_->Stop();
        auto& app = Application::GetInstance();
        app.GetAudioService().ClearDecodeQueue();
        app.GetAudioService().EnableVoiceProcessing(true);
        app.GetAudioService().EnableWakeWordDetection(true);
        if (display_) {
            static_cast<M5StackAvatarDisplay*>(display_)->SetRadioFace(false);
            display_->HideRadioChannel();
            if (!last_emotion_.empty()) display_->SetEmotion(last_emotion_.c_str());
        }
        RefreshLeds();
        ESP_LOGI(TAG, "Radio stopped (%s)", reason);
    }
```

- [ ] **Step 5: 状态观察钩子（Idle 后起播）**

`RefreshLeds()` 函数体最前一行加：

```cpp
        MaybeStartPendingRadio();
```

（`ring_led_.cb_ = RefreshLeds` 已挂在 `CallbackLed::OnStateChanged`，Application 每次 `SetDeviceState` 都会触发；无需新增 Application API。）

- [ ] **Step 6: 三处打断点接线（保留旧 `radio_receiver_` 块，其后追加新块；旧块在第二阶段删除）**

SI12T 摸头（原 `radio_receiver_->IsPlaying()` 块之后）、触屏短按、长按摸头，各追加：

```cpp
                    if (radio_active_) {
                        ESP_LOGI(TAG, "Radio broadcast interrupted by touch");
                        StopRadio("touch");
                        display_->SetChatMessage("system", "已退出电台模式");
                    }
```

（短按处变量作用域是 `app`，同样可用 `display_`/`radio_active_`；缩进随所在块。）

- [ ] **Step 7: 构建配置（解码器 Kconfig）**

`main/boards/m5stack/core-s3/config.json` 的 `sdkconfig_append` 数组末尾（`CONFIG_CAMERA_GC0308_DVP_YUV422_320X240_20FPS=y` 之后）加：

```json
                "CONFIG_AUDIO_DECODER_MP3_SUPPORT=y",
                "CONFIG_AUDIO_DECODER_AAC_SUPPORT=y"
```

- [ ] **Step 8: 编译验证**

Run: `python3 scripts/build.py m5stack/core-s3`
Expected: 成功；随后确认残留 sdkconfig（`build.py` 轮换出的项目根 `sdkconfig`）：

Run: `grep -c "CONFIG_AUDIO_DECODER_MP3_SUPPORT=y" sdkconfig` → `1`；`grep -c "CONFIG_AUDIO_DECODER_AAC_SUPPORT=y" sdkconfig` → `1`。

- [ ] **Step 9: Commit**

```bash
git add main/boards/m5stack/core-s3/m5stack_core_s3.cc main/boards/m5stack/core-s3/config.json
git commit -m "feat(core-s3): MCP self.radio.play 与摸头打断起播接线"
```

---

### Task 7: 文档（stackchan.md 电台段 + stackchan-tests.md RB 组）

**Files:**
- Modify: `docs/stackchan.md`（新增「固件端网络电台（MCP 触发）」一节）
- Modify: `docs/stackchan-tests.md`（新增 RB 组、§5 追溯表一行、人工清单追加）

- [ ] **Step 1: `docs/stackchan.md` 追加一节**

在「任务完成静默提示」一节后追加：

```markdown
## 固件端网络电台（MCP 触发，2026-12）

- 云端 LLM 调用 MCP 工具 `self.radio.play(channel)`（`cgtn` / `rnz` / `bbc` / `npr`），
  固件记录 pending，等设备回到 Idle（云 TTS 回话播完）后自动起播。
- 固件直接 HTTP 拉流（一律明文）：CGTN = HLS/TS/AAC-LC 48 kHz；RNZ/BBC/NPR = ICY/MP3
  （24 kHz / 24 kHz / 44.1 kHz）。解码在 `main/audio/radio/` 子系统内完成，PCM 降混
  单声道、重采样到 24 kHz，以 PCM 直通包（`AudioPayloadCodec::kPcm24kMono`）灌入
  `AudioService` 解码队列——输出使能、音量、清队列、播放中不入睡语义全部复用。
- 停止：仅摸头/触屏打断（沿用 3 个旧打断点）；播放中唤醒词关闭，不能语音打断。
- 重连：`cgtn_player` 状态机 1/2/4/8/15 s 退避、无限重试；解码连续失败 >200 帧按流
  失败处理。
- 显示：头像切 radio 表情（Relaxed + 琥珀音符点缀，视觉层新增 Overlay，不走
  `SetEmotion` 情绪语义）；状态栏显示台名（橙色系仍只留给通知琥珀）。
- 播放中 `/alert`、`/alert/clear` 照常生效（灯效/铃铛与音频互不影响）。
- 第二阶段（RB 验证通过后）：删除 Pi 侧电台推流与固件 `/audio` WS 接收器，`/alert`
  通知链路保留。
```

- [ ] **Step 2: `docs/stackchan-tests.md` 追加 RB 组**

在 AL 组之后追加：

```markdown
## RB 组：固件端网络电台（MCP 触发）

总规则：起播需人工说一句触发语（云端 LLM 调 `self.radio.play`）；停止只能摸头/触屏
（播放中唤醒词关闭）。机器项看串口/接口，人眼人耳项单独发用户。

- RB-1 编译与配置：IDF 6.0.3 全量编译通过；`sdkconfig` 含
  `CONFIG_AUDIO_DECODER_MP3_SUPPORT=y` / `CONFIG_AUDIO_DECODER_AAC_SUPPORT=y`。
- RB-2 烧录 + boot 健康：开机日志 IP 192.168.3.163、`24000 Hz`、无 Guru/task_wdt/
  ESP_ERROR_CHECK；自由 SRAM 空闲指纹 ≈74.9–75.1K。
- RB-3 起播链路（人工触发）：说"播放 BBC 广播"→ 串口依次见 `MCP radio.play pending`、
  `radio started: BBC WORLD SERVICE`、`音频参数: … -> 1 ch`、`预缓冲 … 开始解码`。
- RB-4 四台逐一 ≥30 s（人工触发 4 次）：CGTN 需见 `TS 音频 PID`；RNZ/BBC/NPR 需见
  预缓冲与解码日志；全程 0 错误行。
- RB-5 摸头打断（人工配合）：播放中摸头 → `Radio stopped (touch)` + 语音恢复
  （再说"你好小智"能唤醒）。
- RB-6 断网重连（人工配合，可顺延）：播放中短暂关热点/路由器 → 日志 `stream failure`
  + 退避 `retry in … ms`；网络恢复后自动续播。
- RB-7 播放中不入睡：起播后 >90 s 无 `Enabling power save mode`；停止后 60 s 正常入睡。
- RB-8 通知共存：播放中 `curl -X POST http://192.168.3.163:8888/alert` → 日志
  `NotifyBadge on` + 琥珀呼吸；`/alert/clear` 后恢复。

人工清单（人眼/人耳）：声音清晰无爆音；状态栏台名正确（4 台各一遍）；radio 表情在
起播/停止时切换、停止后回到原情绪表情；播放中铃铛/呼吸灯可见。

追溯：RB 组对应 `docs/stackchan.md`「固件端网络电台（MCP 触发）」；第二阶段删除 Pi
推流后，R 组中 `/audio` 推流用例并入 RB 组。
```

§5 追溯表追加一行：`| 固件电台（MCP 触发） | RB-1..RB-8 | docs/stackchan.md#固件端网络电台mcp-触发2026-12 |`。

- [ ] **Step 3: Commit**

```bash
git add docs/stackchan.md docs/stackchan-tests.md
git commit -m "docs(radio): 固件电台说明与 RB 回归用例"
```

---

### Task 8: 编译、烧录与机器回归（阶段一终点）

**前置：烧录前必须获得用户明确同意（Global Constraints）。RB-3/4/5 需要用户语音配合。**

- [ ] **Step 1: 最终编译与指纹**

Run: `python3 scripts/build.py m5stack/core-s3`（退出码 0）
Run: `shasum -a 256 build/xiaozhi.bin` 与 `shasum -a 256 build/xiaozhi.elf`，记录 bin 大小。
Expected: 构建成功；记录指纹备查（不写入仓库）。

- [ ] **Step 2: 征求烧录同意并烧录**

向用户确认后：

```bash
"$IDF_PYTHON_ENV_PATH/bin/python3" "$IDF_PATH/tools/idf.py" -p /dev/cu.usbmodem14201 flash
```

Expected: 写入校验通过（`Hash of data verified`）。

- [ ] **Step 3: boot 健康检查（RB-2）**

```bash
"$IDF_PYTHON_ENV_PATH/bin/python3" - <<'PY'
import serial, time
ser = serial.Serial('/dev/cu.usbmodem14201', 115200, timeout=1)
end = time.time() + 40
while time.time() < end:
    line = ser.readline()
    if line:
        print(line.decode('utf-8', 'replace'), end='')
PY
```
Expected: IP 192.168.3.163、`24000 Hz`、无 Guru/task_wdt/ESP_ERROR_CHECK；free sram ≈75K。

- [ ] **Step 4: RB-3/RB-4 起播（请用户说触发语，同时抓串口）**

请用户说"播放 BBC 广播"，采 60 s 串口（同 Step 3 脚本）。再请用户依次说 RNZ / CGTN / NPR，各采 ≥40 s。
Expected: 见 `MCP radio.play pending` → `radio started` → `音频参数` → `预缓冲`；CGTN 见 `TS 音频 PID`；无错误行；free sram 播放期 ≈71–72K。

- [ ] **Step 5: RB-5 打断（播放中请用户摸头）**

Expected: `Radio stopped (touch)`；随后用户说"你好小智"能正常唤醒对话。

- [ ] **Step 6: RB-7/RB-8**

RB-7：起播后静置 90 s 采串口，Expected: 无 `Enabling power save mode`；摸头停止后再等 70 s，Expected: 出现 `Enabling power save mode`。
RB-8：播放中 `curl -X POST http://192.168.3.163:8888/alert` → 串口 `LED notify: amber breathing` + `NotifyBadge on`；`curl -X POST http://192.168.3.163:8888/alert/clear` → `NotifyBadge off`。

- [ ] **Step 7: 人眼/人耳项发给用户（两步回归的第二步）**

把 Task 7 人工清单（声音、台名、表情、铃铛/呼吸）单独发给用户确认；RB-6 与用户约定时间（关热点）或顺延。

- [ ] **Step 8: 记录与收尾**

若本轮有文档修正，commit（`docs(radio): …`）；把 bin/ELF 指纹、机器项结果写入会话记忆。**任一项失败：按 systematic-debugging 定位根因，不绕过。**

---

### Task 9: 第二阶段删除（门控：Task 8 全部通过且用户确认后）

**Files:**
- Rename: `main/audio/radio_stream_receiver.{h,cc}` → `main/audio/notify_http_server.{h,cc}`（类 `NotifyHttpServer`）
- Modify: `main/audio/notify_http_server.cc`（删 `/audio` WS 接收器，保留 httpd + `/alert`、`/alert/clear`）
- Modify: `main/boards/m5stack/core-s3/m5stack_core_s3.cc`（4 处引用 + 删除旧打断块与旧接收器定时器）
- Modify: `main/CMakeLists.txt`
- Modify: `docs/stackchan.md`、`docs/stackchan-tests.md`（R 组推流项替换为 RB 组）
- 另仓库：`/Users/dajun/Git/pi-xiaozhi-mcp/bridge/server.py`、`bridge/mcp_bridge.py`

**门控规则：未获得用户对 RB 结果的确认前，不得开始本任务。**

- [ ] **Step 1: 固件侧剥离 `/audio` WS 接收器**

```bash
cd /Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan
git mv main/audio/radio_stream_receiver.cc main/audio/notify_http_server.cc
git mv main/audio/radio_stream_receiver.h main/audio/notify_http_server.h
```

在 `notify_http_server.cc` 中：类名改 `NotifyHttpServer`；删除 `/audio` URI 注册、`HandleWebSocket`/`HandleBinaryFrame`/`AddClient`/`RemoveClient`/`DisconnectAllClients`/`VoiceReenableCallback`、`clients_` 与互斥量、BinaryProtocol2 常量与相关 include、`SetStateCallback` 与 `IsPlaying`、构造函数里的 `AudioService&` 参数（`/alert` handler 只需 `Application`）；保留 `Start()/Stop()` 与 `AlertOnHandler/AlertClearHandler`。头文件同步。

- [ ] **Step 2: 板级同步**

- include 改 `#include "notify_http_server.h"`；成员 `std::unique_ptr<NotifyHttpServer> notify_server_;`
- 构造器 `radio_start` 定时器改为：10 s 后 `self->notify_server_ = std::make_unique<NotifyHttpServer>(8888);` 失败则 reset + WARN（保留定时器与日志）。
- 删除三处旧 `radio_receiver_->IsPlaying()` 打断块（新 `radio_active_` 块保留）。
- CMake：`"audio/radio_stream_receiver.cc"` → `"audio/notify_http_server.cc"`。

Run: `grep -rn "RadioStreamReceiver\|radio_receiver_\|BinaryProtocol2\|IsPlaying()" main/boards/m5stack/core-s3/m5stack_core_s3.cc main/audio/notify_http_server.cc main/CMakeLists.txt`
Expected: 无输出。

- [ ] **Step 3: 编译 + 烧录（再次征求同意）+ /alert 机器项**

Run: `python3 scripts/build.py m5stack/core-s3`（0）；烧录与 `curl /alert`、`/alert/clear` 机器项同 Task 8 Step 2/6。
Expected: 机器项全绿；`netstat`/日志无 8888 `/audio` 注册。

- [ ] **Step 4: 文档重写**

`docs/stackchan.md` 旧「电台模式（Pi 推流）」段重写为「固件直连广播 + MCP 触发」（即 Task 7 新节）；`docs/stackchan-tests.md` R 组中 `/audio` 推流用例删除、映射表/追溯表/人工清单同步（spec §9）。

```bash
git add -A main docs
git commit -m "refactor(radio): 删除 Pi 推流接收器，仅保留 /alert HTTP 通知"
```

- [ ] **Step 5: Pi 仓库删除电台推流**

```bash
cd /Users/dajun/Git/pi-xiaozhi-mcp
grep -n "radio\|RADIO\|opus_push\|OggOpusParser\|BinaryProtocol2" bridge/server.py bridge/mcp_bridge.py
```

按 spec §9 清单删除：`/radio/play/{key}`、`/radio/stop`、`/radio/status` 端点；`_RADIO_URLS`、`_current_radio_*`、`_resolve_stream_url`、`_extract_stream_url`、`_is_direct_stream`、`_kill_current_ffmpeg`、`_push_opus_to_target`、`OggOpusParser`、`create_binary_protocol2`、`_radio_active` 及 worldradiomap 抓取；`mcp_bridge.py` 电台工具按 grep 全集删除；测试/文档同步。

验证：

```bash
python3 -m py_compile bridge/server.py bridge/mcp_bridge.py
grep -rn "radio\|RADIO" bridge/server.py bridge/mcp_bridge.py   # 期望无输出；PI_ALERT_URL 与 /alert 链不动
```
若仓库有 pytest：`python3 -m pytest -q`（失败项应仅限 radio 相关并已同步删除）。

```bash
git add bridge && git commit -m "refactor(radio): 删除电台推流端点（固件已直连广播）"
```

- [ ] **Step 6: 收尾**

提醒用户手动重启 bridge（改完只提醒）；把「频道集合变化（worldradiomap 频道消失、固定 4 台）」写进会话记忆与 `docs/stackchan.md`。**push 仍需用户单独批准。**

---

## 附：关键接口一致性清单（自审用）

- 枚举/字段：`AudioPayloadCodec::kPcm24kMono`（Task 2）↔ Task 4 `OnPcm` 构造 ↔ Task 2 `OpusCodecTask` 分支。
- 引擎出口：`radio_pcm_sink_t(const uint8_t*, size_t, uint32_t)`（Task 3 头）↔ `RadioBroadcast::OnPcm`（Task 4）签名逐字一致。
- 失败种类：`RADIO_FAIL_FETCH/RADIO_FAIL_DECODE`（Task 3）↔ Task 4 `OnFail/RetryTimerCb` 映射 `SEGMENT_FAIL/DECODE_FAIL`。
- 输出率：`RADIO_OUTPUT_RATE=24000`（Task 3 头）↔ PCM 包 `sample_rate=24000`（Task 4）↔ 设备 `codec_->output_sample_rate()=24000`。
- 显示：`ShowRadioChannel/HideRadioChannel`（Task 5 `Display` 虚函数）↔ 板级调用（Task 6）↔ `SetRadioFace(bool)`（Task 5 头像类）。
- 频道：`CGTN_CHANNELS[].tag`（Task 1）用于状态栏台名（Task 6）。
- 打断点：SI12T / 触屏短按 / 长按摸头三处（Task 6）与旧接线位置（~1930 / ~2248 / ~2284）一一对应。
- 构建：`config.json` 两个 Kconfig（Task 6）↔ RB-1 机器项（Task 7）。
