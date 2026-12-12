# 固件端网络电台（云端 MCP 触发）设计

**日期**：2026-12-12
**状态**：待用户评审
**仓库**：xiaozhi-esp32-stackchan（固件）/ pi-xiaozhi-mcp（第二阶段删除）
**移植来源**：folo-cgtn（FoloToy AI Passport 国际广播电台，ESP32-C3 已验证同一条链路）

## 1. 背景与目标

现状：设备播放"广播电台"必须由 Pi bridge 拉流、ffmpeg 转 OGG/Opus、经 WebSocket（:8888 `/audio`）推 BinaryProtocol2 帧，固件只做 Opus 解码。

目标：**去掉 Pi 中转**。固件直接 HTTP 拉公共广播流、自行解码播放；云端 xiaozhi LLM 通过 MCP 工具 `self.radio.play` 触发。验证通过后删除 Pi 侧电台推流与固件 `/audio` 接收器；`/alert` 通知、任务提示等其余 Pi 逻辑保留。

**该需求由用户 2026-12-12 明确批准，取代旧的"格式转换全在 Pi 侧"原则**——仅限广播电台这一条链路。

## 2. 已确认的决策

| 决策点 | 结论 |
|---|---|
| 频道范围 | 全量 4 台：CGTN（HLS/TS/AAC）、RNZ、BBC、NPR（ICY/MP3），含 HLS+TS 解复用 |
| 起播时序 | 工具调用后挂起，等设备回到 Idle（云 TTS 回话说完）再起播 |
| 停止方式 | 仅摸头/触屏打断（沿用现有 3 个打断点）；不做云端 stop 工具，播放中唤醒词关闭（旧限制不变） |
| 播放态 UI | 专用表情（视觉层新增 radio 变体）+ 状态栏台名 |
| 旧链路 | 验证通过后删除 Pi 电台推流 + 固件 `/audio` WS 接收器；其余 Pi 逻辑保留 |

## 3. 方案比较

- **A（采纳）**：folo-cgtn 模块整体移植为独立子系统，解码仍在其自带音频任务里完成，**解码 PCM 降混单声道、重采样到 24 kHz 后以"PCM 直通包"灌入 `audio_service` 解码队列**。common 音频代码改动极小（`AudioStreamPacket` 加 `codec` 字段 + PCM 直通分支），输出使能/音量/清队列/打断语义全部复用现有机制。
- B：把 MP3/AAC 解码中心化进 `AudioService::OpusCodecTask`。common 改动大、要管理多解码器生命周期，无收益。否决。
- C：照 folo-cgtn 原样直写 I2S。与 `AudioService` 抢输出所有权（音量、EnableOutput、ClearDecodeQueue 全要另做），否决。

## 4. 架构

### 4.1 模块布局

新增目录 `main/audio/radio/`：

| 文件 | 来源 | 说明 |
|---|---|---|
| `cgtn_hls.c/h` | 原样移植 | m3u8 解析（纯逻辑） |
| `cgtn_ts.c/h` | 原样移植 | MPEG-TS → ADTS 帧解复用 |
| `cgtn_adts.c/h` | 原样移植 | 裸 ADTS 解复用（HLS .aac 分片用，本期无频道使用但保留） |
| `cgtn_mp3.c/h` | 原样移植 | ICY MP3 帧解复用 |
| `cgtn_player.c/h` | 原样移植 | 重连状态机（退避 1s/2s/4s/8s/15s，封顶 15s） |
| `cgtn_channels.c/h` | 改编 | 频道表，4 台（见 4.2）；删掉 Wi-Fi/UI 依赖 |
| `cgtn_stream.c/h` | 改编 | fetch/audio 双任务 + 20 KB 流缓冲。剥离 folo-cgtn 的 ctrl 任务、snap/UI 消息与计时展示；**PCM 出口**由 `downmix_mono → bsp_audio_write(I2S)` 改为 `downmix_mono → 重采样 24 kHz → PushPacketToDecodeQueue(PCM 包)` |
| `radio_broadcast.h/.cc`（新增 C++ 门面） | — | `Start(channel)` / `Stop()` / `IsPlaying()` / `CurrentTag()`；持有任务、重采样器与状态，供板级和 MCP 工具调用 |

不移植：`cgtn_net`（Wi-Fi 配网/重连——xiaozhi 已有）、全部 UI/console/provision/电量模块。

### 4.2 频道表（4 台，folo-cgtn 2026-12-07 实测可用，一律明文 HTTP）

| key | 显示台名 | URL | 格式 | 原生采样率 |
|---|---|---|---|---|
| `cgtn` | CGTN RADIO  AM 846 | `http://sk.cri.cn/am846.m3u8` | HLS / TS / AAC-LC | 48 kHz 立体声 |
| `rnz` | RNZ PACIFIC | `http://radionz-ice.streamguys.com/international.mp3` | ICY / MP3 | 24 kHz |
| `bbc` | BBC WORLD SERVICE | `http://stream.live.vc.bbcmedia.co.uk/bbc_world_service` | ICY / MP3 | 24 kHz 单声道 |
| `npr` | NPR NEWS | `http://npr-ice.streamguys1.com/live.mp3` | ICY / MP3 | 44.1 kHz |

RNZ/BBC 原生 24 kHz 无需重采样；CGTN/NPR 经 `esp_ae_rate_cvt` 重采样到 24 kHz。一律降混单声道（与设备输出一致）。

### 4.3 数据流

```
HTTP fetch 任务 → 20 KB 环形缓冲 → audio 任务（解复用 → esp_audio_codec 解码）
  → downmix mono → esp_ae_rate_cvt 重采样到 24 kHz
  → AudioStreamPacket{codec=kPcm24kMono, sample_rate=24000} → audio_service 解码队列
  → （PCM 直通，不再解码）→ playback 队列 → codec_->OutputData
```

### 4.4 common 音频改动（`main/audio/audio_service.{h,cc}`）

1. `AudioStreamPacket`（`main/protocols/protocol.h`）加字段：
   ```cpp
   enum class AudioPayloadCodec : uint8_t { kOpus = 0, kPcm24kMono = 1 };
   AudioPayloadCodec codec = AudioPayloadCodec::kOpus;  // 现有包默认值不变
   ```
2. `OpusCodecTask` 解码分支开头判 `packet->codec == kPcm24kMono`：`task.pcm` 直接从 payload 拷贝，**跳过** `SetDecodeSampleRate`、Opus 解码与重采样。其余（playback 队列、generation、drained 回调）不变。
3. 不新增解码器实例；MP3/AAC 解码器归电台子系统所有。

### 4.5 MCP 工具（板级注册，`m5stack_core_s3.cc` 新增 `RegisterRadioMcpTools()`）

```
name: self.radio.play
description: Play an international radio broadcast on the speaker. Call only when the user
  explicitly asks to listen to a radio station/broadcast. Channels: cgtn (CGTN English),
  rnz (RNZ Pacific, New Zealand), bbc (BBC World Service), npr (NPR News, US).
properties: channel (string, enum: cgtn|rnz|bbc|npr, required)
返回: {"ok":true,"channel":"<key>","status":"scheduled"|"playing"}
```

行为：校验频道 → 记 `pending_radio_channel_` → 立即返回；若当前已是 Idle 则同步起播（不会再有 TTS），否则等状态回 Idle 时起播。播放中再次调用（理论不可达，语音已关）按"先停再换台"处理。

### 4.6 起播时序（pending start）

- 状态观察复用现有钩子：`Application` 每次 `SetDeviceState` 都会调 `led->OnStateChanged()`（板级 `CallbackLed ring_led_`），在其现有 `RefreshLeds()` 调用处追加 `MaybeStartPendingRadio()`——无需新增 Application API。
- `MaybeStartPendingRadio()`：`pending_radio_channel_ >= 0 && GetDeviceState() == kDeviceStateIdle` → `StartRadio(channel)`。
- `StartRadio(channel)`：
  1. `audio_service_.ClearDecodeQueue()`；
  2. `EnableOutput(true)`（若未开）；
  3. `EnableVoiceProcessing(false)` + `EnableWakeWordDetection(false)`（与旧电台模式一致）；
  4. 板级 `radio_active_ = true`，切 radio 表情、状态栏显示台名；
  5. `radio_broadcast_->Start(channel)`（失败则直接走 `StopRadio` 并记日志）。
- `StopRadio(reason)`：`radio_broadcast_->Stop()` → `ClearDecodeQueue()` → 恢复语音处理/唤醒词 → 清表情与台名 → `RefreshLeds()`。

### 4.7 打断（3 处现有接线点全部替换）

`SI12T 摸头`（~L1930）、`触屏短按唤醒`（~L2248）、`长按摸头`（~L2284）：把
`radio_receiver_->IsPlaying() → DisconnectAllClients()` 替换为
`radio_broadcast_ && radio_broadcast_->IsPlaying() → StopRadio("touch") + SetChatMessage("system","已退出电台模式")`；随后原有逻辑（发消息/唤醒）不变。

### 4.8 显示

- `Display` 基类加虚函数 `ShowRadioChannel(const std::string& tag) {}` / `HideRadioChannel() {}`（默认空实现，其他板不受影响）；`LcdDisplay` 覆写：状态栏 TOP_MID 新增 `radio_label_`（文本字体，默认隐藏），仿 `bell_label_` 的创建方式，两处消息样式分支都要建。
- 表情：`M5StackAvatarDisplay` 绘制层新增 radio 变体（闭眼弯月 + 音符点缀 + 微笑），由板级 `radio_active_` 直接驱动，**不走 `SetEmotion`**，避免触发舵机/情绪→LED 语义（视觉层硬约束不变）。停止后恢复 `last_emotion_` 对应表情。

## 5. 状态与边界

| 场景 | 行为 |
|---|---|
| 云端调完工具后 TTS 回话 | 挂起；Idle 后自动起播（用户先听到回话） |
| 播放中收到 `/alert` / `/alert/clear` | 灯效/铃铛照常（音频不受影响） |
| 播放中设备入睡 | 不会：playback 队列持续非空，`CanEnterSleepMode` 要求 `audio_service_.IsIdle()` |
| 播放中 WiFi/流断开 | player 状态机自动重连（1→15 s 退避，无限次），日志可见 |
| 解码连续失败 >200 帧 | 按流失败处理，走重连退避 |
| 起播时解码器/缓冲分配失败 | `StartRadio` 失败 → `StopRadio`，串口 ERROR，云端已收到 `scheduled` 不感知（可接受） |
| 播放中用户说话 | 不可唤醒（唤醒词关闭），只能摸头停——与旧电台限制一致 |
| 停止后 | 恢复语音/唤醒词、表情、台名；LED 按现有优先级链 |

## 6. 构建配置

`main/boards/m5stack/core-s3/config.json` → `sdkconfig_append` 追加（esp_audio_codec 解码器注册，folo-cgtn 同款）：

```json
"CONFIG_AUDIO_DECODER_MP3_SUPPORT=y",
"CONFIG_AUDIO_DECODER_AAC_SUPPORT=y"
```

`main/CMakeLists.txt` 或组件 glob：加入 `main/audio/radio/*.c` 与 `radio_broadcast.cc`（沿用本项目现有源文件组织方式）。

## 7. 内存与性能预算

- 流缓冲 20 KB + 解复用输入 2 KB + PCM 帧缓冲（数 KB）→ 内部堆可承受；如紧张可挪 PSRAM。
- 双任务：fetch（6144 字节栈）+ audio（8192 字节栈），folo-cgtn 在 C3 单核已跑通，S3 双核更宽裕。
- 播放中 AFE/NS 关闭（沿用旧电台模式的省 CPU 策略），不触碰 NS-Net2 约束（始终关闭）。

## 8. 测试计划（新 RB 组，写入 docs/stackchan-tests.md）

机器项（我自动跑，需一次人工触发语音）：

- RB-1 编译：IDF 6.0.3 全量编译通过，生成的 sdkconfig 含 `CONFIG_AUDIO_DECODER_MP3_SUPPORT=y` / `AAC=y`。
- RB-2 烧录 + boot 健康（IP、24000 Hz、无崩溃）。
- RB-3 起播链路：说"播放 BBC 广播" → 串口见 MCP 工具调用、pending、Idle 后 Start、`音频参数: … -> 1 ch`、预缓冲日志；无解密/看门狗错误。
- RB-4 四台逐一 ≥30 s：CGTN 需见 `TS 音频 PID` 日志；RNZ/BBC/NPR 需见帧率/解码日志。
- RB-5 摸头打断：播放中摸头 → 日志停止 + 语音恢复（再说"你好小智"能唤醒）。
- RB-6 断网重连：播放中拔/关热点（或临时改错 URL 重编测一次）→ 退避重连日志；恢复后自动续播。
- RB-7 播放中不入睡：>60 s 无 `Enabling power save mode`；停止后 60 s 正常入睡。
- RB-8 通知共存：播放中 `/alert` → `NotifyBadge on` + 琥珀呼吸；clear 后灯按优先级恢复。

人眼/人耳项（发给用户）：声音清晰无爆音、台名显示正确、电台表情在播放/停止时正确切换、铃铛与呼吸灯可见。

## 9. 第二阶段删除（新链路验证通过后，用户已原则同意）

固件（stackchan 仓库）：

- `main/audio/radio_stream_receiver.{h,cc}`：删除 `/audio` WS 注册、`WsHandler/HandleWebSocket/HandleBinaryFrame/AddClient/RemoveClient/DisconnectAllClients/VoiceReenableCallback`、`clients_`、BinaryProtocol2 常量；**保留 httpd（:8888）与 `/alert`、`/alert/clear`**；文件与类改名 `notify_http_server.{h,cc}` / `NotifyHttpServer`，板级 4 处引用同步。
- `docs/stackchan.md` 电台段重写为"固件直连广播 + MCP 触发"；`docs/stackchan-tests.md` R 组重写（R1–R6 中推流项替换为 RB 组）、§4 映射表、§5 追溯表、人工清单同步。

Pi（pi-xiaozhi-mcp 仓库）：

- `bridge/server.py`：删除 `/radio/play/{key}`、`/radio/stop`、`/radio/status` 端点，`_RADIO_URLS`、`_current_radio_*`、`_resolve_stream_url`、`_extract_stream_url`、`_is_direct_stream`、`_kill_current_ffmpeg`、`_push_opus_to_target`、`OggOpusParser`、`create_binary_protocol2`、`_radio_active` 及 worldradiomap 抓取逻辑。
- `bridge/mcp_bridge.py`：删除电台相关 MCP 工具（以 grep "radio" 的全集为准）。
- 测试与文档同步；`/alert` 链与其余工具不动；bridge 由用户手动重启。

**频道集合变化说明**：Pi 时代的世界电台 map（hitfm、love radio 等）随删除消失；新固件固定 4 台，后续加台只需改 `cgtn_channels.c`。

## 10. 不做的事（Out of scope）

- 播放中语音打断（唤醒词保持关闭）；
- 云端 stop/切台工具（摸头停，切台需停止后重新发起）；
- HTTPS/TLS 流与加密 HLS（沿用明文 HTTP，已验证可用且省内存）；
- folo-cgtn 的 UI、配网、控制台、电量、暂停/续播交互（暂停无意义——直接停）。
