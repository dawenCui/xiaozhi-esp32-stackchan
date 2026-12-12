# StackChan 定制固件

本仓库是 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 的 fork，目标是让 **M5Stack StackChan**（CoreS3 主机 + K151 舵机底座）跑通语音助手 + 头部动作 + 触摸中断 + 电台播放。

上游文档（板卡开发、协议、音频设计）仍然有效，见 `README.md` 与 `docs/`。本文件只讲 StackChan 相关的差异。改完必须回归的项在 `docs/stackchan-tests.md`。

## 编译与烧录

本仓库只放源码。完整流程（环境见 `BUILD.md`）：

```sh
python3 scripts/build.py m5stack/core-s3      # 配置 + 编译
idf.py -p /dev/cu.usbmodem14101 flash         # 串口按实际设备名替换
```

`idf.py flash` 会按 `build/flasher_args.json` 把下面 5 个镜像一次性刷进去，包括 `0x800000` 的资源分区 —— 少刷资源分区的话屏幕能亮但没有表情/字体：

| 偏移 | 文件 | 作用 |
|---|---|---|
| `0x0` | `build/bootloader/bootloader.bin` | 二级引导 |
| `0x8000` | `build/partition_table/partition-table.bin` | 分区表（16MB 方案） |
| `0xd000` | `build/ota_data_initial.bin` | OTA 选择位，刷成"从 ota_0 启动" |
| `0x20000` | `build/xiaozhi.bin` | 应用 |
| `0x800000` | `build/generated_assets.bin` | 表情/字体/音频资源 |

只改了应用层时刷 `build/xiaozhi.bin` 到 `0x20000` 就够（前提是分区表和 assets 没变），比整包快得多。

首次烧录后设备会进入 **AP 配网模式**（热点 `Xiaozhi-xxxx`），用手机连上并按 `README.md` 的配网流程填入你自己的 WiFi；小智云那边的 agent 配置需要你自己绑定。

> 烧录时**不要让另一个进程同时占用串口**（比如 `cat /dev/cu.usbmodem*`）。esptool 写完会回读校验，并发读会报 `MD5 of file does not match data in flash` —— 那是抓串口的进程捣乱，不是刷坏了。

## 硬件前提

- **M5Stack CoreS3**（ESP32-S3，16MB Flash + 8MB PSRAM）装在 **StackChan K151 底座**上。
- **机身电池必须接好、底座要通着电。** 舵机供电走 PY32 IO 扩展器的 `VM_EN`（pin0）。我们踩过一个坑：底座/机身电源状态不对时，舵机总线对任何波特率都不回包，看起来像固件坏了，实际是电没到。刷官方固件能动、刷本固件不动，多数是这个原因。
- 头部两个舵机走 UART1：`TX=GPIO6`、`RX=GPIO7`，1 Mbps，Feetech SCSCL 协议；`id1` 左右（yaw，中位 460）、`id2` 俯仰（pitch，中位 620），raw = 中位 + 角度 × 16 / 5。
- 音频：喇叭功放 **AW88298**、麦克风阵列 **ES7210**，I2S `MCLK=GPIO0 WS=GPIO33 BCLK=GPIO34 DIN=GPIO14 DOUT=GPIO13`，输入输出都是 **24000 Hz**。`AUDIO_INPUT_REFERENCE=false` —— ES7210 拿不到喇叭的回采信号，所以板端物理上做不了 AEC（本 fork 也没有开服务端 AEC 路径，见"已知限制"）。

## 功能清单

### 头部 MCP 工具（小智云直接调用）

| 工具 | 参数 | 说明 |
|---|---|---|
| `self.robot.head_action` | `action=nod\|shake` | 点头 / 摇头，一次调用做完整套动作 |
| `self.robot.set_head_pose` | `pose=center\|up\|down\|left\|right` | 摆到指定方向并保持 30 秒 |

实现对齐官方 StackChan 固件：**舵机命令由一个常驻 worker 任务串行执行**（8 深度队列，priority 2 / core 1），不在 esp_timer 线程里做阻塞 UART。这样云端把"摇头三下"拆成间隔 ~470ms 的三次调用时，三次都会排队跑完而不是被丢弃。总线连续两次无应答时，worker 会通过 PY32 重新拉一次 `VM_EN` 并每 3 秒重试探测（最多 20 次）。

### 触摸与中断

两条独立的触摸通路，都会打断电台播放：

- **SI12T 三区块电容触摸**（StackChan 头顶的触摸片，I2C，状态寄存器 `0x10`，每区块 2 bit）：检测到新的按下会随机挑一句中文场景描述（如「（主人摸了摸小智的头）」）作为 system 消息发给云端，让大模型以角色身份回应；5 秒冷却。电台正在播时先断开所有 WS 客户端并清空解码队列。
- **电阻触摸屏**：在屏幕上按住并拖动（超过 `PET_TOUCH_MS` 且累计位移过阈值，避免把"压着不动"当成摸头）触发 `OnPetted()` —— 爱心眼 + 腮红 + 歪头 `Tilt()`。

电台播放期间会关掉 AFE 的语音处理与唤醒词（`main/audio/radio_stream_receiver.cc:217`），退出时恢复。也就是说电台模式下**不能用语音唤醒打断**，只能靠上面两种触摸或云端指令。

### 电台播放（需要 Pi 侧 bridge）

设备在 **`ws://<设备IP>:8888`** 起一个 WebSocket server，等待 Pi 侧 bridge 连接并**推送已经解码好的 raw Opus 帧**（BinaryProtocol2 格式）。

设计原则：**所有格式/协议转换都在 Pi 上做，ESP32 只负责收上来就能播。** 所以：

- 电台 URL 的解析、OGG 拆包、重采样、编码全部在 Pi；
- 固件里没有任何电台地址、没有第三方解码库；
- Pi 侧 bridge 脚本**不在本仓库**，需要自己按上面的帧格式实现（`main/audio/radio_stream_receiver.cc` 是设备侧的接收契约）。

### 任务完成静默提示（`POST /alert`）

同一个 8888 httpd 上还注册了两个无 body、恒返回 200 的端点，供 Pi 侧任务完成时调用：

- `POST /alert`：点亮徽标——状态栏右侧出现琥珀色小铃铛（`FFB400`），12 颗 RGB 灯转为**琥珀色呼吸**（基色 (180,105,30)，亮度 35%→100%→35% 三角波、周期约 3 s），**表情不变、不开音频通道、不打断电台或对话**；设备睡眠中也会亮，提示仍然可见；
- `POST /alert/clear`：熄灭，灯回到当前优先级最高的自动颜色；睡眠中则直接恢复熄灭。

灯色优先级（`RefreshLeds()`）：手动 MCP 色（`self.led.set_color` / `self.led.turn_off`）> 通知琥珀呼吸 > 情绪色 > 设备状态色（听=蓝 (0,110,255)、说=绿 (0,170,70)、连接=暗蓝 (0,50,140)）> 待机熄灭（不亮灯）。橙色系（含呼吸）只用于通知提示，避免静态暖橙被误读成"有提示挂着"。通知期间听/说状态色被呼吸琥珀覆盖，但通知不清除情绪记忆，clear 后立即恢复。`self.led.auto` 清掉手动色回到该优先级链。

**睡眠例外**：进入省电睡眠后灯环保持熄灭，手动色、情绪色、状态色都不再点亮（睡眠入口会调 `SetEmotion("sleepy")`，其灯色 (10,5,30) 曾导致 `/alert/clear` 后亮暗蓝紫）；唯一能点亮的是 `/alert` 的琥珀呼吸，`/alert/clear` 或 30 分钟兜底后立即熄灭。唤醒后按上述优先级链恢复。

徽标状态由 `Application::SetNotifyBadge(bool)` 统一维护（`main/application.cc`），点亮时同时启动 30 分钟 `esp_timer` 兜底，超时自动熄灭。语义是"尽力而为"：设备离线或端口不通时 Pi 侧只记日志，不重试、不排队。

### 固件端网络电台（MCP 触发，2026-12）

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

### 表情头像与情绪灯

屏幕上是代码绘制的 avatar（不是贴图，`shizhou_avatar` 命名空间），情绪会驱动表情、12 颗 RGB 灯（写 PY32 的 LED RAM 后统一 refresh）与舵机动作。灯色遵循上面的优先级链：`neutral` 等中性情绪不产出颜色，交给听/说状态色兜底，待机时熄灭。`set_head_pose` 保持期间会**跳过情绪自动触发的点头/摇头**，否则刚摆好的方向会被自己晃掉。

## 已知限制

- **NS-Net2 降噪是关闭的**（`ns_init = false`）。esp-sr 的 NS-Net2 是在 `afe_feed()` 里同步跑的，单帧开销超过 10ms 预算，会把 `audio_input` 任务撑爆：表现为 `Ringbuffer of AFE(FEED) is full` 刷屏 + `task_wdt` 每 5 秒触发 + 舵机丢包。要降噪只能换 `AFE_NS_MODE_WEBRTC`，代价是效果弱很多。
- 头部姿势只有 5 个离散方向，yaw 被限制在 ±25°，说"往右转 80 度"只会转到上限。
- 电台播放时绕过了 AFE（`EnableVoiceProcessing(false)` + 关唤醒词），此时不能语音打断，只能靠触摸停止。
- 本项目直接改的是 `m5stack/core-s3` 这个板卡目录本身。如果你手上是**裸 CoreS3（没有 StackChan 底座）**，刷进去只是头部功能报总线失联，屏幕/语音仍可用；但请不要把它当作 CoreS3 的通用固件做 OTA 分发。
- 内部 I2C 总线偶发超时，`I2cDevice::ReadReg` 是 `ESP_ERROR_CHECK`，撞上就会 `abort()` + 多重启一次（现场与根因登记在 `docs/stackchan-tests.md` §7 D1，当前决定不修）。重启后功能正常，判断依据是日志里的 `ESP_ERROR_CHECK failed ... i2c_device.cc line 43`。

## 相关文档

- 编译环境与可复现构建：`BUILD.md`
- 与上游的关系、后续 merge 流程：`UPSTREAM.md`
- 移植过程记录的改动细节：`STACKCHAN_CHANGES.md`、`docs/port-stackchan-changelog.md`
