# 通知交互简化：主动喊话 → 静默视觉提示

日期：2026-12-01
状态：设计已确认，待实施
涉及仓库：`xiaozhi-esp32-stackchan`（固件）、`pi-xiaozhi-mcp`（bridge）

## 1. 背景

2026-12-01 大样本实测（44/44 云端接受、32/32 工具调用）证明现有"任务完成 → 注入触发语 → 云端调工具 → 播报"链路是可靠的，但这条链路依赖云端 detect 通道、会打断电台/对话、Pi 侧需要 90 秒确认窗口 + 重发 + 409 预算等一整套保障逻辑。

用户决定改变交互模型：**任务完成不再主动喊，改为静默视觉提示（琥珀灯 + 状态栏小铃铛），用户主动问时才播报结果。** 旧主动喊链路彻底删除。

## 2. 已确认的决策

| 决策点 | 结论 |
|---|---|
| 提示形态 | 12 颗 WS2812 灯亮琥珀色 + 状态栏右侧小铃铛图标；**表情不变** |
| 消除条件 | 用户问过（云端调用 `pi_check_results`）→ 立即灭；30 分钟超时兜底自动灭 |
| 旧链路处置 | 彻底删除（固件 `InjectNotification` + Pi 触发语/确认/重发/409 预算） |

## 3. 目标 / 非目标

**目标**

- 任务完成时设备亮琥珀灯 + 状态栏铃铛，不打断任何进行中的声音（电台/对话）。
- 用户问结果后提示立即消失；用户不问则 30 分钟后自动消失。
- Pi 侧通知逻辑从"确认 + 重发 + 多预算重试"简化为"尽力而为的单次推送"。

**非目标**

- 不改变 `pi_check_results` 的工具语义与结果队列。
- 不新增端口、不新增 HTTP 服务器、不新增第三方依赖。
- 不改动上游通用的 `SendUserText` / `WakeWordInvoke` 机制（别家板子共用）。

## 4. 设计

### 4.1 总体流程

```
Pai 任务完成
  └→ bridge _complete_task → POST http://<device>:8888/alert   （尽力而为，失败仅记日志）
       └→ 固件 RadioStreamReceiver::HandleAlert
            └→ Application::SetNotifyBadge(true)（Schedule 到主任务）
                 ├→ 状态栏铃铛出现（琥珀色 FFB400），强制显示状态栏
                 ├→ 12 颗灯琥珀 (255,180,0) 常亮
                 └→ 30 分钟 esp_timer 兜底

用户问"任务完成了吗"
  └→ 云端 LLM 调 pi_check_results
       ├→ bridge 返回结果文本（行为不变）
       └→ bridge 异步 POST /alert/clear → SetNotifyBadge(false) → 铃铛灭、灯恢复
```

### 4.2 固件：HTTP 端点

文件：`main/audio/radio_stream_receiver.cc/.h`

- 删除：`/notify` URI 注册、`NotifyHandler`、`HandleNotify`、`kNotifyMaxBodyBytes`。
- 新增两个端点（无 body、恒 200，**无 409、不打断电台/对话**）：
  - `POST /alert` → `Application::GetInstance().SetNotifyBadge(true)`
  - `POST /alert/clear` → `Application::GetInstance().SetNotifyBadge(false)`
- `max_uri_handlers` 2 → 3（`/audio`、`/alert`、`/alert/clear`）。
- 串口日志：`NotifyBadge on` / `NotifyBadge off`（供回归判定）。

### 4.3 固件：状态与超时

文件：`main/application.cc/.h`

- 删除 `Application::InjectNotification()`（声明 + 实现；仅被 `/notify` 调用）。
- 新增 `void SetNotifyBadge(bool on)`：
  - 内部 `Schedule` 到主任务：更新 `notify_badge_on_`，调 `display_->SetNotifyBadge(on)`；`on` 时重置 30 分钟一次性 `esp_timer`，`off` 时停表。
  - 定时器回调里 `Schedule` 回到主任务执行 `SetNotifyBadge(false)`。

### 4.4 固件：铃铛 UI 与 LED

**Display 接口**（`main/display/display.h`、`lcd_display.cc/.h`）

- `Display` 基类新增虚方法 `virtual void SetNotifyBadge(bool on) {}`。
- `LcdDisplay` 实现：状态栏 `status_bar_` 内新增 `bell_label_`：
  - 字体 `icon_font`，字形 `MATERIAL_SYMBOLS_NOTIFICATIONS`（已在现有字体子集内，无需重新生成字体）；
  - 颜色琥珀 `0xFFB400`，`LV_ALIGN_TOP_RIGHT`，默认隐藏；
  - `SetNotifyBadge(on)` 只负责铃铛标签的显示/隐藏。

**StackChan 板级**（`main/boards/m5stack/core-s3/m5stack_core_s3.cc`，`M5StackAvatarDisplay`）

- StackChan 待机时状态栏默认隐藏（8 秒无活动后隐藏），因此 badge 亮时需**强制显示 `status_bar_`**：
  - 新增 `notify_badge_` 成员；显示规则改为 `show = active_mode_ || notify_badge_`（`top_bar_` 仍只随 `active_mode_`）。
  - `SetActiveLocked`、`TryInitAvatar` 统一走 `RefreshBarsLocked()` 判断显隐。
- override `SetNotifyBadge`：调父类实现铃铛 → `RefreshBarsLocked()` → 触发通知回调。
- 新增 `SetNotifyUpdater(std::function<void(bool)>)`（同 `SetLedUpdater` 模式），板级注册：
  - `on`：12 颗灯 `Rgb888To565(255,180,0)` 常亮，置 `led_notify_ = true`；
  - `off`：仅当 `led_notify_` 为真（灯仍归通知所有）时恢复当前表情对应的灯色。
- 灯状态规则：
  - `UpdateLedsFromEmotion()` 顶部记录 `last_emotion_`；`led_notify_` 为真时跳过表情联动（通知期间灯不被云端情绪覆盖）；
  - MCP 工具 `self.led.set_color` / `self.led.turn_off` 会把 `led_notify_` 置 false（用户手动接管灯，清除通知时不覆盖）。

### 4.5 Pi：bridge 简化

文件：`/Users/dajun/Git/pi-xiaozhi-mcp/bridge/server.py`

**删除**

- 常量：`NOTIFY_TIMEOUT_SECS`、`NOTIFY_TRIGGER_MAX_BYTES`、`NOTIFY_MAX_ATTEMPTS`、`NOTIFY_BUSY_MAX_ATTEMPTS`、`NOTIFY_RETRY_DELAY_SECS`、`NOTIFY_CONFIRM_TIMEOUT_SECS`、`NOTIFY_CONFIRM_ATTEMPTS`、`PI_NOTIFY_URL`。
- 函数/状态：`_build_notify_text`、`_wait_for_results_check`、`_deliver_notify`、`_notify_worker`、`_get_notify_queue`、`_ensure_notify_worker`、`_enqueue_notify`、`_stop_radio_push_after_notify`、`_results_check_seq`（含 `pi_check_results` 内的自增）及其相关 globals。

**新增**

- `PI_ALERT_URL`：设备基础 URL（如 `http://192.168.3.163:8888`，默认空 = 关闭提示功能）。
- `_post_alert(path)`：单次 3 秒超时的 POST；网络错误最多尝试 2 次；任何失败只记日志，绝不抛出。
- `_spawn_alert(path)`：未配置时直接返回；否则 `asyncio.create_task(_post_alert(path))` fire-and-forget。
- `_complete_task`：原 `_enqueue_notify(item)` 处改为 `_spawn_alert("/alert")`（保留"用户 pi_stop 主动终止的任务不提示"的既有语义）。
- `pi_check_results`：入口处 `_spawn_alert("/alert/clear")`——用户问了就清提示，不管队列是否有结果。
- 启动日志打印 `PI_ALERT_URL=... or (disabled)`（替换原 `PI_NOTIFY_URL` 行）。

### 4.6 文档与回归更新

- `docs/stackchan-tests.md`：
  - 删除 P0-15..18（notify 注入）与第 5 节 notify 需求条目；
  - 第 5 节登记新需求："静默通知提示（琥珀灯 + 状态栏铃铛），2026-12-01，替代主动喊链路"；
  - 新增 AL 组用例（见第 5 节测试计划）。
- `pi-xiaozhi-mcp/README.md`：功能描述、环境变量（`PI_NOTIFY_URL` → `PI_ALERT_URL`，语义改为设备基础 URL）、删除触发语/确认窗口/409 预算相关段落。
- `TEST_REPORT.md`（Pi 仓库）：同步删除 notify 相关条目。
- 固件 `docs/stackchan.md` 若提及 `/notify` 行为，同步更新（实施时 grep 确认）。

## 5. 测试计划

### 5.1 Pi 单测（pytest）

- 删除所有 notify 相关用例（触发语构造、确认、重发、409 预算等）。
- 新增：
  1. 任务完成且配置了 `PI_ALERT_URL` → 发出 `POST /alert`（mock HTTP）。
  2. 未配置 `PI_ALERT_URL` → 不发任何请求。
  3. `pi_check_results` 调用 → 发出 `POST /alert/clear`，且返回文本不受影响。
  4. HTTP 失败（超时/非 200）→ 只记日志，任务结果与工具返回正常。
  5. 用户主动终止的任务（`任务已被用户终止`）→ 不发提示。

### 5.2 固件回归（`docs/stackchan-tests.md`）

| 用例 | 判定方式 |
|---|---|
| AL-1 `POST /alert` | HTTP 200 + 串口 `NotifyBadge on` + 状态栏铃铛出现（人工观察/截图）+ 灯变琥珀（人工观察，串口日志辅助） |
| AL-2 `POST /alert/clear` | HTTP 200 + 串口 `NotifyBadge off` + 铃铛消失、灯恢复 |
| AL-3 30 分钟超时 | 人工/低频：临时把超时常量改小（如 5s）编译验证一次后改回；标注为需人配合 |
| AL-4 联调：Pi 任务完成 | bridge 日志出现 alert 发送记录 + 设备铃铛亮起 |
| AL-5 联调：用户问结果 | `pi_check_results` 被调 → bridge 日志 clear + 设备熄灭 |
| AL-6 不打断性 | 电台播放中 / 对话中 `POST /alert` → 200，声音不中断（串口无 `Radio playing interrupted`，无状态切换） |

- 删除 P0-15..18 后，P0 其余条目全量回归 + 受影响 P1 组。
- 烧录需用户明确同意后执行。

### 5.3 验证顺序

1. Pi 单测全绿 → 2. 固件编译（IDF 6.0.3）→ 3. 用户批准烧录 → 4. AL-1..6 + P0 回归 → 5. 真实任务联调（AL-4/5）。

## 6. 错误处理与边界

- **设备离线/请求失败**：bridge 只记日志，不重试排队。兜底路径是用户主动问（`pi_check_results` 永远能取到结果）。
- **设备重启**：badge 状态丢失（正常现象），结果仍在 Pi 队列中。
- **连续多个任务完成**：badge 保持 on，30 分钟定时器重置（从最后一次完成起算）。
- **通知期间用户语音设灯色**：用户设置优先，清除通知不覆盖。
- **bridge 未配置 `PI_ALERT_URL`**：纯被动模式，其余功能不受影响。
- **同一 HTTP server 并发**：`/alert` 为短请求，`max_open_sockets=2` 可容纳 1 个电台 WS + 1 个短请求；不改配置。

## 7. 风险

- 状态栏在待机时本应隐藏，badge 强制显示属于新行为，需确认视觉上不突兀（AL-1 人工观察项）。
- 铃铛位于状态栏右侧，与居中滚动状态文本可能重叠（极长文本场景）；实施时把 `notification_label_` 宽度从 80% 收窄以让位（如 70%）。
- 琥珀色与表情 "happy" 的灯色相同，视觉上难以区分"通知"与"开心"——用户已确认可接受。
