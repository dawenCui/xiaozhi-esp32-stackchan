# StackChan 蓝牙音频输出需求文档

## 背景

StackChan 基于 xiaozhi-esp32 v2.5.0 固件运行，当前音频输出通过 CoreS3 内置扬声器播放。用户希望将 TTS 语音通过外置蓝牙音箱（Atom Voice）播放，获得更好的音质和更大的音量。同时，Atom Voice 平时连接笔记本播放音乐，StackChan 对话时需要自动中断音乐、播放 TTS，对话结束后恢复音乐。

## 设计思路

**核心原则：StackChan 不做蓝牙音频开发，笔记本做所有音频路由。**

Atom Voice 始终通过 A2DP 连接笔记本，作为笔记本的系统音频输出设备。StackChan 通过 WiFi（HTTP API）将 TTS 音频和对话事件推送给笔记本上的配套小程序，由小程序控制音频焦点：暂停音乐 → 播放 TTS → 恢复音乐。

**优势：**
- StackChan 固件不需要改蓝牙栈（不需要 A2DP / AVRCP / Bluedroid）
- Atom Voice 刷出厂蓝牙音箱固件即可，不需要任何开发
- 所有音频编解码由笔记本处理，性能充裕
- 架构简单，风险低

## 硬件选型

### 蓝牙音箱：M5Stack Atom Voice

| 参数 | 规格 |
|------|------|
| 芯片 | ESP32-PICO-D4（Classic BT + BLE 4.0） |
| 音频协议 | A2DP |
| 扬声器 | 0.8W / NS4168 I2S 功放 |
| 麦克风 | SPM1423 PDM 数字麦克风 |
| 尺寸 | 24×24×17mm |
| 重量 | 9g |
| 安装 | M2 螺丝孔 |
| 出厂固件 | 蓝牙音箱模式，设备名 `M5_SPEAKER_T1` |

**选择理由：**
- 体积极小，可贴在 StackChan 身上不突兀
- M5Stack 生态，与 CoreS3 风格统一
- 支持 A2DP，可直接作为笔记本蓝牙音箱
- M2 安装孔，便于物理固定
- 出厂自带蓝牙音箱固件，无需开发

### 主控：M5Stack CoreS3

| 参数 | 规格 |
|------|------|
| 芯片 | ESP32-S3 |
| 蓝牙 | NimBLE（仅 BLE，用于 BluFi 配网）—— **不改动** |
| 音频输出 | AW88298 I2S 内置扬声器（作为 fallback） |
| 音频输入 | ES7210 I2S 麦克风 |
| 网络 | WiFi（已有 MQTT / WebSocket / HTTP） |

## 系统架构

### 整体拓扑

```
┌─────────────┐     WiFi/HTTP      ┌─────────────┐     A2DP      ┌─────────────┐
│  StackChan  │ ──────────────────→ │   笔记本     │ ────────────→ │ Atom Voice  │
│  (CoreS3)   │   TTS 音频 + 事件   │  配套小程序   │   系统音频    │  蓝牙音箱    │
└─────────────┘                    └─────────────┘              └─────────────┘
       ↑                                   ↑
       │                                   │
  用户对话/唤醒                        笔记本音乐播放
```

### 音频数据流

```
场景 A：笔记本正常播放音乐
  笔记本音乐 App → 系统音频 → A2DP → Atom Voice 播放

场景 B：StackChan 对话
  1. StackChan 发送 conversation_start 事件 → 笔记本小程序
  2. 笔记本小程序暂停音乐
  3. StackChan 生成 TTS PCM → 通过 HTTP 推送给笔记本
  4. 笔记本小程序收到 PCM → 走系统音频输出 → A2DP → Atom Voice 播放
  5. TTS 播放完毕
  6. StackChan 发送 conversation_end 事件 → 笔记本小程序
  7. 笔记本小程序恢复音乐播放

场景 C：Atom Voice 未连接（独立使用 StackChan）
  StackChan TTS → CoreS3 内置扬声器播放（fallback）
```

## 功能需求

### 需求 1：StackChan TTS 音频推送

StackChan 将 TTS 音频通过 HTTP 推送给笔记本配套小程序。

**详细要求：**
- 在 `AudioOutputTask`（audio_service.cc）中拦截 TTS PCM 数据
- 通过 HTTP POST 或 WebSocket 推送 PCM 数据到笔记本
- 同时保留本地扬声器输出（作为 fallback）
- PCM 格式：24kHz mono 16-bit（笔记本端负责重采样）

### 需求 2：对话事件通知

StackChan 在对话开始和结束时通知笔记本，让笔记本控制音频焦点。

**详细要求：**
- 对话开始（唤醒/按钮按下）→ 发送 `conversation_start` 事件
- 对话结束（TTS 播放完毕）→ 发送 `conversation_end` 事件
- 事件通过 HTTP POST 发送到笔记本小程序
- 事件包含：事件类型、时间戳、可选的会话 ID

### 需求 3：笔记本配套小程序

笔记本端运行一个轻量服务，负责音频路由和焦点管理。

**详细要求：**
- 监听 StackChan 的对话事件（HTTP 或 WebSocket）
- 收到 `conversation_start` → 暂停当前音乐播放
- 接收 StackChan 推送的 TTS 音频 → 通过系统音频输出播放
- 收到 `conversation_end` → 恢复音乐播放
- 支持 macOS（主要）和 Windows（可选）

### 需求 4：本地扬声器 fallback

当笔记本不在线或配套小程序未运行时，StackChan 回退到内置扬声器。

**详细要求：**
- 启动时检测笔记本小程序是否可达（HTTP 心跳或 ping）
- 可达 → TTS 推送到笔记本，本地扬声器静音
- 不可达 → TTS 走本地扬声器（现有行为不变）
- 切换过程无需重启，自动检测

## 非功能需求

### 性能
- TTS 音频推送延迟 < 100ms（WiFi 局域网内）
- 笔记本端音频焦点切换 < 500ms
- 不影响 StackChan 现有对话响应速度

### 兼容性
- 不影响现有 BLE BluFi 配网功能
- 不影响现有 WiFi / MQTT / WebSocket 功能
- 不影响现有显示、LED、运动控制功能
- 不影响 OTA 升级功能

### 可靠性
- 笔记本离线时 StackChan 正常工作（本地扬声器 fallback）
- 网络抖动时不丢失 TTS 音频（可重放）
- 小程序崩溃不影响 StackChan 核心功能

## StackChan 端开发计划

### 阶段 1：TTS 音频拦截与推送
- [ ] 在 AudioOutputTask 中拦截 PCM 数据
- [ ] 实现 HTTP 客户端，推送 PCM 到笔记本
- [ ] 实现笔记本在线检测（心跳/ping）
- [ ] 实现音频路由逻辑（笔记本在线 → 推送，离线 → 本地）

### 阶段 2：对话事件通知
- [ ] 实现对话状态检测（开始/结束）
- [ ] 实现 HTTP 事件推送（conversation_start / conversation_end）
- [ ] 集成到现有对话状态机

### 阶段 3：集成测试
- [ ] 完整对话流程测试（笔记本在线）
- [ ] fallback 测试（笔记本离线）
- [ ] 网络中断恢复测试
- [ ] 长时间稳定性测试

## 笔记本端开发计划

### 阶段 1：基础服务
- [ ] 搭建 HTTP 服务，接收 StackChan 事件和音频
- [ ] 实现系统音频播放（PCM → 系统输出）
- [ ] 实现音乐暂停/恢复（macOS AppleScript 或系统 API）

### 阶段 2：音频焦点管理
- [ ] 收到 conversation_start → 暂停音乐
- [ ] 接收并播放 TTS 音频
- [ ] 收到 conversation_end → 恢复音乐
- [ ] 处理边界情况（连续对话、中断等）

### 阶段 3：UI 与配置
- [ ] 系统托盘图标（显示连接状态）
- [ ] 配置页面（StackChan IP 地址等）
- [ ] 日志输出

## 物理安装

Atom Voice 通过 M2 螺丝固定在 StackChan 背部或侧面，不遮挡接口，保持整体美观。具体安装位置待实物测试确定。

## API 设计（草案）

### StackChan → 笔记本

```
POST http://<laptop-ip>:<port>/api/event
Content-Type: application/json

{
  "event": "conversation_start",
  "timestamp": 1696665600000,
  "session_id": "abc123"
}
```

```
POST http://<laptop-ip>:<port>/api/audio
Content-Type: application/octet-stream
X-Sample-Rate: 24000
X-Channels: 1
X-Bits: 16

<PCM raw data>
```

```
POST http://<laptop-ip>:<port>/api/event
Content-Type: application/json

{
  "event": "conversation_end",
  "timestamp": 1696665660000,
  "session_id": "abc123"
}
```

### 笔记本 → StackChan（可选，用于心跳）

```
GET http://<stackchan-ip>/api/ping
→ 200 OK
```

## 风险与约束

1. **笔记本必须在线**：StackChan 对话时如果笔记本不在线，回退到本地扬声器（可接受）
2. **WiFi 延迟**：局域网内 HTTP 推送延迟通常 < 100ms，可接受
3. **音乐暂停延迟**：笔记本端暂停音乐可能有 200-500ms 延迟，TTS 播放可稍作缓冲
4. **跨平台**：笔记本小程序需适配不同操作系统的音频控制 API
5. **网络发现**：StackChan 需要知道笔记本的 IP 地址（可通过 BluFi 配置或 mDNS 自动发现）

## 与旧方案对比

| 维度 | 旧方案（A2DP Source on StackChan） | 新方案（笔记本中转） |
|------|------|------|
| StackChan 蓝牙改动 | 需要切换到 Bluedroid + BTDM | 不改动 |
| A2DP 开发 | 需要完整 A2DP Source 实现 | 不需要 |
| AVRCP 开发 | 需要实现焦点管理 | 不需要 |
| PCM 重采样 | StackChan 端做（24k→44.1k） | 笔记本端做 |
| Atom Voice 固件 | 出厂固件即可 | 出厂固件即可 |
| 复杂度 | 高（嵌入式蓝牙开发） | 低（HTTP + 桌面小程序） |
| 依赖 | 无外部依赖 | 需要笔记本在线 |
| 延迟 | A2DP 固有延迟 ~200ms | WiFi + 系统音频 ~100-300ms |

## 参考资料

- [M5Stack Atom Voice 文档](https://docs.m5stack.com/zh_CN/atom/Atom_Voice)
- [xiaozhi-esp32 audio_service.cc](../main/audio/audio_service.cc)
- [ESP-IDF HTTP Client](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-reference/protocols/esp_http_client.html)

## 版本历史

- 2026-10-07: v1 — 初始版本（A2DP Source 方案）
- 2026-10-07: v2 — 改为笔记本中转方案，StackChan 不做蓝牙音频开发
