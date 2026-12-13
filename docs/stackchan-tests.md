# StackChan 回归测试用例

只覆盖**我们改动带来的风险**（StackChan 定制功能与几条硬约束），不重复上游自带特性的通用测试。

## 0. 怎么用

- **P0 每次改动必跑**（约 10 分钟，全部机器可判定，由执行改动的一方跑完并报出结果与日志原文）。
- **P1 按第 4 节的映射表选跑**：碰到哪个模块就跑哪一组。改到 `main/application.cc`、`main/audio/engines/afe_audio_engine.cc`、`main/boards/common/*` 这类公共文件，按表里"额外带上"的要求加跑。
- **merge 上游之后：P0 + 全部 P1 一条不落。** 上游一次 200+ commit 的合并一定会撞到音频链路和 CoreS3 板卡文件。
- **一条用例只有拿到证据才算 PASS。** 证据就是下面指定的那行日志 / 那个返回值；证据缺失即 FAIL，不允许"看起来没问题"。
- 两个维度别混在一起看：
  - `[机]` / `[人]` / `[机+人]` 说的是**判定证据**由命令给出，还是必须用耳朵和眼睛；
  - **要不要你动手**是另一回事 —— 不少 `[机]` 用例（A1、S1、R1、AL-4…）也得你先开口说一句、摸一下头或重启 bridge，事情才会发生。所有需要你动手的条目集中收在第 3 节末尾的「人工清单」。
- **回归固定分两步跑**（2026-12-01 定）：
  1. 执行改动的一方先把 **P0 全部 + 第 4 节映射到的 P1 `[机]` 项**自动跑完，逐条贴命令返回值 / 日志原文；
  2. 再把本次受影响的「人工清单」条目**原样发给用户**（编号 + 你要做的那一步 + 我在旁边看什么），等用户回 OK / 不 OK。判"不 OK"的当场进 §6 或 §7。
  - 报告里必须显式写出"哪些没跑、为什么"，不要用"其余正常"糊过去。

### 更新这份清单的规则

1. **新需求 → 先加用例再加代码**：在第 5 节登记需求（一句话 + 引入它的 commit），并至少写一条能判定它完成的用例；能做成机器判定的必须进 P0。
2. **用例只在验收标准变化时改**，实现细节变了不动用例。
3. **删用例要留痕**：把该行标注"已废弃 + 原因"，不要直接抹掉，否则下次 merge 上游时没人知道这条约束曾经存在。
4. **回归中暴露的新失效模式**（比如这次 `HTTPD_WS_SUPPORT` 丢失）当场补一条用例，写清"当初是怎么坏的"。

## 1. 前置条件

- 设备：M5Stack CoreS3 装在 StackChan K151 底座上，**机身电源开关拨到 ON**，USB 连着这台 Mac。舵机不转九成是没上电，不是代码问题。
- 编译环境：见 `BUILD.md`。**注意**这台机器上 `source export.sh` 在非交互 shell 里不生效，用下面这套显式变量：

  ```sh
  export IDF_PATH=/Users/dajun/esp/esp-idf-v6.0.3
  export IDF_PYTHON_ENV_PATH=/Users/dajun/.espressif/python_env/idf6.0_py3.14_env
  export PATH="$IDF_PYTHON_ENV_PATH/bin:$IDF_PATH/tools:$PATH"
  export ESP_IDF_VERSION=6.0.3
  eval "$($IDF_PYTHON_ENV_PATH/bin/python $IDF_PATH/tools/idf_tools.py export)"
  ```

- 抓串口（复位 + 采 N 秒，一条命令搞定，**不要**同时再开 `idf.py monitor` 或 `cat`，会让 esptool 的校验和抓日志一起乱）：

  ```sh
  PORT=/dev/cu.usbmodem14101 SECONDS=75 $IDF_PYTHON_ENV_PATH/bin/python3 - <<'PY'
  import serial, time, os
  port, secs = os.environ["PORT"], int(os.environ["SECONDS"])
  s = serial.Serial(port, 115200, timeout=0.5); time.sleep(0.3); s.reset_input_buffer()
  s.setDTR(False); s.setRTS(True); time.sleep(0.15); s.setRTS(False)   # hard reset
  with open("/tmp/regress.log", "wb") as f:
      t = time.time()
      while time.time() - t < secs:
          d = s.read(8192)
          if d:
              f.write(d); f.flush()
  s.close()
  PY
  ```

  后文所有"日志里必须有/必须没有"都是指 `/tmp/regress.log`。

  **注意**：光是 `serial.Serial()` 打开端口就可能把芯片复位一次（日志里会出现 `rst:0x15 (USB_UART_CHIP_RESET)`），不一定需要显式拉 RTS。所以网络类用例（P0-10、AL 组）必须**先开串口、等 `NotifyHttp: Notify HTTP server started` 之后再连 TCP**；反过来先连再开串口，握手会超时。已经开着的端口再读不会再复位。

- P0-3 需要重复冷启动（间歇性事件一次抓不够），把上面脚本改成 N 轮、每轮写到独立文件：

  ```sh
  for i in $(seq 1 10); do
    PORT=/dev/cu.usbmodem14101 SECONDS=30 OUT=/tmp/repro-$i.log \
      $IDF_PYTHON_ENV_PATH/bin/python3 - <<'PY' >/dev/null 2>&1
  import serial, time, os
  port, secs, out = os.environ["PORT"], int(os.environ["SECONDS"]), os.environ["OUT"]
  s = serial.Serial(port, 115200, timeout=0.5); time.sleep(0.3); s.reset_input_buffer()
  s.setDTR(False); s.setRTS(True); time.sleep(0.15); s.setRTS(False)
  with open(out, "wb") as f:
      t = time.time()
      while time.time() - t < secs:
          d = s.read(8192)
          if d: f.write(d); f.flush()
  s.close()
  PY
    printf '%2d bytes=%s boots=%s abort=%s ESP_ERR_CHECK=%s\n' "$i" \
      "$(stat -f %z /tmp/repro-$i.log)" \
      "$(grep -c 'ESP-ROM:esp32s3' /tmp/repro-$i.log)" \
      "$(grep -c 'abort() was called' /tmp/repro-$i.log)" \
      "$(grep -c 'ESP_ERROR_CHECK' /tmp/repro-$i.log)"
  done
  ```

  判定：`boots` 必须是 1，`abort` / `ESP_ERR_CHECK` 必须是 0。崩过一次的设备后面还能正常跑，所以**只看尾部一段日志会把崩溃漏掉** —— 必须按轮次统计。

## 2. P0 —— 每次改动必跑

| # | 检查 | 怎么跑 | PASS 判据 |
|---|---|---|---|
| P0-1 | 干净配置能编译 | `python3 scripts/build.py m5stack/core-s3` | 退出码 0，且 `build/xiaozhi.bin` 比之前新；把 `shasum -a 256 build/xiaozhi.bin` 记进报告 |
| P0-2 | 5 个分区都刷进去 | `$IDF_PYTHON_ENV_PATH/bin/python3 $IDF_PATH/tools/idf.py -p /dev/cu.usbmodem14101 flash` | `0x0 / 0x8000 / 0xd000 / 0x800000 / 0x20000` 五次都是 `Hash of data verified` |
| P0-3 | 开机不崩、不喂狗 | **连续 10 次冷启动，每次抓 30 秒**（循环脚本见 §1 末尾；单次 75 秒窗口不够，原因见 §7） | 每份日志只允许 1 个 boot（`grep -c "ESP-ROM:esp32s3"` = 1）；**不得**出现 `Guru Meditation`、`abort()`、`ESP_ERROR_CHECK failed`、`Backtrace:`、`task_wdt`、`Ringbuffer of AFE(FEED) is full`、`Rebooting` |
| P0-4 | 舵机总线可用 | 同上 | `Servo: SCS bus init OK on UART1 GPIO6/7 @1Mbps`；`Probe id=1 ... fw=` 与 `Probe id=2 ... fw=` 各一条；`Torque enable id=1 ack=1`、`id=2 ack=1` |
| P0-5 | idle scan 真在动 | 同上 | 至少 3 条 `Servo: MoveTo yaw=... wr=(1,1)`，相邻间隔约 4 s；`wr=(0,0)` 说明总线没写进去 |
| P0-6 | 舵机供电链路 | 同上 | `PY32 found! version=`、`Servo power enabled (VM_EN), verified by read-back`，且周期性健康行 `PY32 (0x6F): OK \| Servo bus: OK` |
| P0-7 | 音频参数没被改回去 | 同上 | `CoreS3AudioCodec: Input sample rate: 24000, Output sample rate: 24000`；`AFE: Input PCM Config: total 1 channels(1 microphone, 0 playback)` —— `0 playback` 就是没有回采通道，动了它等于把 AEC 又打开 |
| P0-8 | NS-Net2 仍然关闭 | `grep -n "ns_init" main/audio/engines/afe_audio_engine.cc` | `afe_config->ns_init = false;`。这一项**没有日志可看**，只能读代码；它一旦被改回 true，识别率会直接崩掉（见 `docs/stackchan.md` 已知限制） |
| P0-9 | 唤醒词模型装载 | 抓串口 | `AfeAudioEngine: Model 0: wn9_nihaoxiaozhi_tts` 与 `MC Quantized wakenet9:` |
| P0-10 | 通知服务端在 | 先拿 IP（日志里 `sta ip:`），再 `nc -z -G 3 <ip> 8888` | 日志有 `NotifyHttp: Notify HTTP server started on port 8888`；`nc` 退出码 0（2026-12-12 删除 Pi 推流后此端口只剩 `/alert`、`/alert/clear`，WebSocket 握手探针已废弃） |
| P0-11 | MCP 工具齐全 | 抓串口 | `MCP: Add tool: self.robot.head_action`、`self.robot.set_head_pose`、`self.camera.take_photo`、`self.pai.ask`、`self.pai.results`、`self.pai.status`、`self.pai.stop` 七条都在 |
| P0-12 | 人脸追踪确实被删掉了 | 抓串口 | **不得**出现任何 FaceTracker / 追踪相关日志；代码里 `grep -rn "FaceTracker" main/` 应为空 |
| P0-13 | 联网与版本通道正常 | 抓串口 | `sta ip: 192.168.x.x`、`Ota: Current version:`、`Application: Activation done` |
| P0-14 | 内存没有恶化 | 抓串口 | `SystemInfo: free sram:` 稳态 ≥ 60000，`minimal sram:` ≥ 25000（基线：free 75675 / min 33468；2026-12-12 电台缓冲 PSRAM 化后 free 定标 ≈69.5–70.6K，min 不变） |

## 3. P1 —— 按改动区域选跑

### A 组：音频上行（改 `main/audio/**`、`cores3_audio_codec.cc`、采样率/增益配置时）

| # | 用例 | 操作 | PASS |
|---|---|---|---|
| A1 `[人]` | 待机唤醒 | 安静房间离设备 1 m 说"你好小智" | 1～2 秒内进入对话状态（屏幕与 `Application` 状态变化），连续 5 次至少成功 4 次 |
| A2 `[人]` | 对话识别率 | 唤醒后问三个日常问题 | 云端转写与你的话基本一致，没有把后半句吃掉（AEC 误消除的老症状，见 `fd59853`） |
| A3 `[机]` | 播放时不会被自己打断 | 让它说一段长回答，期间不要碰设备 | 日志无 `Ringbuffer ... full`、无 `task_wdt`，回答不被截断 |
| A4 `[人]` | 聆听中可被唤醒词打断 | 对话进行中再说一次"你好小智" | 当前回答被打断、重新进入唤醒。这条是 `CONFIG_WAKE_WORD_DETECTION_IN_LISTENING=y` 的行为验证 |

### S 组：头部动作（改 `m5stack_core_s3.cc` 舵机部分、SCS/SCSCL、VM_EN 时）

| # | 用例 | 操作 | PASS |
|---|---|---|---|
| S1 `[机]` | 显式指令成串执行 | 对它说"摇头三下试试" | 日志连续三条 `Servo: Shake start (base=...)`，每条 `wr=(1,1)`，中间没有 `Bus stopped answering` |
| S2 `[人]` | 姿势保持 | 说"向左看"，然后 30 秒内让它输出 happy/sad 情绪（例如问它一句会开心的话） | 头**停在** `yaw=-25`（日志 `Servo: MoveTo yaw=-25 ...`），期间不出现情绪自动点头；出现 `Emotion gesture for 'happy' skipped: pose held` 即正解 |
| S3 `[机]` | 保持到期恢复扫描 | 上条之后等 30 秒以上 | 日志 `Servo: Pose hold expired, resuming idle scan`，随后回到 ~4 s 一条的 `MoveTo` |
| S4 `[机]` | 总线掉线自愈 | 播放电台期间观察（电压被拉低时最容易掉） | 允许出现 `Servo: Bus dead: re-asserting VM_EN (attempt n/20)`，但必须在 20 次内出现 `Servo: Servo bus recovered`，不能停在 `Bus stopped answering` |
| S5 `[人]` | 动作不突兀 | 观察 idle scan 转头 | 平滑到位、不抖、不持续啸叫（啸叫=供电不足或力矩反复抢，见 `6ffbd52`） |

### T 组：触摸与中断（改触摸、avatar、`SendUserText` 路径时）

| # | 用例 | 操作 | PASS |
|---|---|---|---|
| T1 `[机]` | 三区电容触摸初始化 | 抓开机日志 | `SI12T 3-zone touch initialized` |
| T2 `[人]` | 摸头有反馈并上报云端 | 摸头顶 | 日志 `SI12T touch -> ...`（内容形如"（主人摸了摸小智的头）"），角色随后做出对应反应，表情变爱心 |
| T3 `[机]` | 电台播放中被触摸打断 | 播电台 → 摸头 | 日志 `Radio playing interrupted by SI12T touch`，声音立刻停 |

### R 组：电台（改 `radio_stream_receiver.cc`、`BinaryProtocol2`、Pi 侧推流时）

| # | 用例 | 操作 | PASS |
|---|---|---|---|
| R1 `[机]` | 首帧解码入队 | Pi 推一首歌，抓设备日志 | `RadioReceiver: WebSocket handshake done` → `Client connected` → `Frame #n: timestamp=... payload=... bytes`，且 `Opus frame DROPPED` 不出现（出现=队列满/CPU 过载） |
| R2 `[人]` | 真的出声 | 同上 | 喇叭有清晰音频，无连续爆音/卡顿；断 WS 后立刻停 |
| R3 `[机]` | 电台期间不抢麦克风 | 观察 R1 之后的日志 | `Disabling voice processing during radio streaming`，且**没有** AFE feed 溢出 |
| R4 `[人]` | 切台不混音 | 从 A 台切到 B 台 | 旧流残帧不会叠进新台（`514b90c` 修的这个问题），过渡干净 |
| R5 `[机]` | 断连后语音自动恢复 | 握手、发 1 个二进制帧，然后分别用正常 close(1000) 和 RST（`SO_LINGER 0`）断开；抓串口 | 两种断开都出现 `Client disconnected` → `Scheduling delayed voice re-enable (3s)`，3 秒后 `Delayed voice re-enable triggered (no radio clients)`；之后唤醒词可正常唤醒 |
| R6 `[机]` | 控制帧不破坏连接 | 连接后发 PING（payload 任意），等 25 s 再断开 | 收到同 payload 的 PONG；连接期间无 `WebSocket read failed`；断开后按 R5 恢复 |

### AL 组：静默通知提示（改 `/alert`、`SetNotifyBadge` 路径时）

**总规则（2026-12-01 定）**：任务完成只做视觉提示（琥珀呼吸灯 + 状态栏铃铛），不注入对话、不打断任何声音；用户问过结果（云端调 `pi_check_results`）后提示立即熄灭，否则 30 分钟兜底自动熄灭。灯色优先级：手动 MCP 色 > 通知琥珀呼吸 > 情绪色 > 听/说状态色（听=蓝、说=绿、连接=暗蓝）> 待机熄灭（待机不亮灯，橙色系只留给通知）。**睡眠（省电）期间灯环保持熄灭**，唯一能点亮的是 `/alert` 琥珀呼吸，clear 后恢复熄灭。

| # | 用例 | 操作 | PASS |
|---|---|---|---|
| AL-1 `[机+人]` | 点亮 | 待机时 `curl -X POST http://<设备IP>:8888/alert` | 200；日志 `NotifyBadge on` + `LED notify: amber breathing`；状态栏右侧出现琥珀色铃铛（人工确认）；灯转琥珀色呼吸 35%→100% 脉动（人工确认） |
| AL-2 `[机+人]` | 熄灭 | `curl -X POST http://<设备IP>:8888/alert/clear` | 200；日志 `NotifyBadge off`；铃铛消失、灯恢复自动色（待机熄灭 / 当前情绪色；睡眠中则同样熄灭） |
| AL-3 `[机]` | 30 分钟兜底 | 点亮后不询问，等待 30 分钟（或临时把超时常量改 5s 重编验证一次后改回） | 日志 `NotifyBadge off`；铃铛消失 |
| AL-4 `[机]` | 联调点亮 | 设备侧配置 `PI_ALERT_URL=http://<设备IP>:8888` 重启 bridge；跑一个后台任务 | bridge 日志 `alert 已发送: /alert`；设备铃铛亮起 |
| AL-5 `[机]` | 问过即灭 | 对上一步结果说"任务完成了吗"触发 `pi_check_results` | bridge 日志 `alert 已发送: /alert/clear`；设备铃铛熄灭 |
| AL-6 `[机]` | 不打断 | 电台播放中 / 对话中 `curl -X POST http://<设备IP>:8888/alert` | 200；日志无 `Radio playing interrupted`、无会话关闭/状态切换；声音不中断 |
| AL-7 `[机+人]` | 通知覆盖听说 | 让它进入说话（或唤醒进入听取）后 `curl -X POST /alert` | 灯由绿/蓝切为琥珀呼吸（人工确认）；`/alert/clear` 后回到绿/蓝 |
| AL-8 `[机+人]` | 听/说状态色 | 中性情绪下唤醒（listening）、再让它回答（speaking，情绪为 neutral 时） | 灯分别呈蓝 (0,110,255) / 绿 (0,170,70)（人工确认；情绪色优先，回复带 happy 等情绪时显示情绪色属预期） |
| AL-9 `[机+人]` | 手动色优先 | 通知亮着时调 MCP `self.led.set_color`，再调 `self.led.auto` | 先立即变为手动色并停止呼吸；auto 后若通知仍在则恢复琥珀呼吸（人工确认） |
| AL-10 `[机+人]` | 睡眠中通知 | 等设备进入睡眠（Idle 60 s 后背光变暗、灯环熄灭）→ `curl -X POST /alert` → 数秒后 `/alert/clear` | 睡眠中仍亮琥珀呼吸；clear 后灯环**保持熄灭**（人工确认；不得出现暗蓝紫 (10,5,30)——那是 `sleepy` 情绪色被误点亮的老 bug）；唤醒后恢复正常灯色 |

### RB 组：固件端网络电台（MCP 触发）

总规则：起播需人工说一句触发语（云端 LLM 调 `self.radio.play`）；停止只能摸头/触屏
（播放中唤醒词关闭）。机器项看串口/接口，人眼人耳项单独发用户。

- RB-1 编译与配置：IDF 6.0.3 全量编译通过；`sdkconfig` 含
  `CONFIG_AUDIO_DECODER_MP3_SUPPORT=y` / `CONFIG_AUDIO_DECODER_AAC_SUPPORT=y`。
- RB-2 烧录 + boot 健康：开机日志 IP 192.168.3.163、`24000 Hz`、无 Guru/task_wdt/
  ESP_ERROR_CHECK；自由 SRAM 空闲指纹 ≈69.5–70.6K（2026-12-12 电台拉流缓冲迁
  PSRAM 后实测定标，10 轮冷启动）。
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

### PA 组：Pai 任务桥接（设备端 MCP，改 `pai_bridge.*`、`config.h` 的 `PAI_BRIDGE_URL` 时）

总规则：设备通过 `self.pai.*` 直连 Mac 上的 pi-xiaozhi-mcp HTTP 服务（`http://192.168.3.210:8787`，
契约：`POST /pi/ask`、`GET /pi/results`、`GET /pi/status`、`POST /pi/stop`，均返回 `{"reply": "..."}`）。
ask 立即回执，完成靠 Pi 侧 `/alert` 铃铛，用户追问再取结果。

- PA-1 `[机+人]` 发起任务：对设备说"让 Pai 算一下 1 加 1"。PASS：日志 `MCP pai.ask:` +
  `PaiBridge: POST /pi/ask -> 200`，LLM 念出回执（含"正在处理"）；无 Guru/task_wdt。
- PA-2 `[机+人]` 取结果：铃铛亮后说"结果呢"。PASS：日志 `MCP pai.results` +
  `PaiBridge: GET /pi/results -> 200`，回答含 Pi 真实输出；铃铛熄灭。
- PA-3 `[机+人]` 桥不可达降级：停掉 Mac bridge 后说"让 Pai 算一下 1+1"。PASS：日志
  `PaiBridge: POST /pi/ask failed`，LLM 回答"Pai 不可达"类文案；设备不崩溃、语音链路正常。
  恢复 bridge 后按 PA-1 重试成功。
- PA-4 `[机]` 状态与停止：说"Pai 在吗"→ 日志 `MCP pai.status` + `GET /pi/status -> 200`；
  长任务进行中说"算了停下"→ 日志 `MCP pai.stop` + `POST /pi/stop -> 200`。

### C 组：摄像头（改 `esp_video.cc`、相机 Kconfig、config.json 的 `build_options` 时）

| # | 用例 | 操作 | PASS |
|---|---|---|---|
| C1 `[机]` | 相机初始化 | 抓开机日志 | `gc0308: Detected Camera sensor PID=`、`EspVideo: Camera init success`、健康行 `Camera: OK` |
| C2 `[人]` | 拍照可用且方向正确 | 让它拍一张照并发给 Pi/云端 | 出图、不上下颠倒、不左右镜像（`CONFIG_XIAOZHI_CAMERA_MIRROR_CONFIGURED` 一变，这条就可能翻车） |

### 人工清单（回归时把本次相关的部分原样发给用户）

这里收的是**必须由人配合**的条目 —— 不管是判定本身要靠耳朵/眼睛，还是事件得靠人开口/触摸/操作 Pi 才会发生。表里没有的（P0 全部、R5、R6、S3 的等待部分）都能自动跑完。

| 编号 | 你要做的那一步 | 我同时在看的证据 |
|---|---|---|
| A1 | 安静房间、离设备 1 m，说"你好小智"，连做 5 次 | 状态切到 listening 的日志；5 次里至少成 4 次 |
| A2 | 唤醒后问三个日常问题 | 转写与回答；有没有把后半句吃掉（AEC 误消除的老症状） |
| A3 | 问一个需要长篇解释的问题，播放期间**别碰设备** | 无 `Ringbuffer ... full`、无 `task_wdt`，回答完整播完 |
| A4 | 对话进行中再说一次"你好小智" | 当前回答被打断 + 重新进入唤醒 |
| S1 | 说"摇头三下试试" | 三条 `Servo: Shake start (base=...)` 全 `wr=(1,1)`，无 `Bus stopped answering` |
| S2 | 说"向左看"，然后 30 秒内问一句它会高兴的话（S3 的 30 秒等待顺带在这条里跑） | `MoveTo yaw=-25`、`Emotion gesture for 'happy' skipped: pose held`，之后 `Pose hold expired, resuming idle scan` |
| S4 | 播一段电台（电压被拉低才是这条的意义），期间让它转个头 | 允许 `Servo: Bus dead: re-asserting VM_EN (attempt n/20)`，但必须 20 次内 `Servo: Servo bus recovered` |
| S5 | 眼看它 idle 转头 | 平滑、不抖、不持续啸叫 —— 只有你能判 |
| T2 | 摸一下头顶 | `SI12T touch -> （主人摸了摸小智的头）`，角色有反应、表情变爱心 |
| T3 | 电台播放中摸头 | `Radio playing interrupted by SI12T touch`，声音立刻停 |
| R1–R3 | 在 Pi 上触发一次电台播放（bridge 要在跑），放完一首的头几秒即可 | `WebSocket handshake done` → `Client connected` → `Frame #n`，无 `Opus frame DROPPED`，有 `Disabling voice processing` |
| R2 | 耳朵听：有无连续爆音/卡顿；断流后是否立刻停 | — |
| R4 | 从 A 台直接切到 B 台 | 过渡干净，没有旧台残帧混音（`514b90` 修的行为） |
| AL-1 / AL-2 | 眼看：状态栏右侧琥珀铃铛亮起 / 消失，12 颗灯转琥珀呼吸 35%→100% 脉动 / 恢复自动色（待机熄灭或当前情绪色） | HTTP 200 + `Application: NotifyBadge on` / `off` + `LED notify: amber breathing`（生效延迟应在 0.5 s 内） |
| AL-3 | 什么都不用做，但要么真等 30 分钟，要么同意我临时把超时常量改成 5 s 重编验一次再改回 | 到时日志出现 `NotifyBadge off`，铃铛熄灭 |
| AL-4 / AL-5 | 重启 bridge（`PI_ALERT_URL` 已经写进 `bridge/.env`），跑一个后台任务，等提示亮了之后问一句"任务完成了吗" | bridge 日志 `alert 已发送: /alert` → 设备亮；`alert 已发送: /alert/clear` → 设备灭 |
| AL-7 / AL-8 | 唤醒它（灯应转蓝），问一句话等它开口（情绪为中性时灯应转绿）；说话中让我 curl 一次 `/alert`，再 `/alert/clear` | 灯蓝→绿→琥珀呼吸→绿；串口见 `LED notify: amber breathing` |
| AL-9 | 通知亮着时让我调一次 `self.led.set_color`（比如设成紫色），再调 `self.led.auto` | 灯立刻变紫且停止呼吸；auto 后恢复琥珀呼吸（通知未清时） |
| AL-10 | 等它睡着（屏幕变暗、灯环熄了）后让我 curl `/alert`，过几秒再 `/alert/clear` | 睡眠中灯环琥珀呼吸 → clear 后彻底熄灭；不得出现暗蓝紫 |
| PA-1 / PA-2 | 说"让 Pai 算一下 1 加 1"，等铃铛亮后说"结果呢" | `MCP pai.ask` / `MCP pai.results` 与对应 200 日志；先回执后真实结果 |
| PA-3 | 手动停掉 Mac 上的 bridge，说"让 Pai 算一下 1+1"，然后恢复 bridge | `pai.ask failed` 日志 + "Pai 不可达"回答，设备不崩；恢复后重试成功 |
| PA-4 | 说"Pai 在吗"；发一个长任务后说"算了停下" | status / stop 两条 200 日志 |
| C2 | 让它拍一张照并发给 Pi/云端，把图给你看 | 出图成功；方向不颠倒、不镜像 |

## 4. 改了什么 → 跑哪些

| 改动位置 | 必跑 | 额外带上 |
|---|---|---|
| `main/boards/m5stack/core-s3/m5stack_core_s3.cc` | P0 全部 | S 组 + T 组 |
| `main/boards/m5stack/core-s3/pai_bridge.*`、`config.h` 的 `PAI_BRIDGE_URL` | P0 全部 | PA 组 |
| `main/boards/m5stack/core-s3/config.h`、`config.json` | P0 全部 | A1 A4、C2（引脚/采样率/相机镜像都在这里） |
| `main/audio/**`、`cores3_audio_codec.cc` | P0 全部 | A 组 + R 组 |
| ~~`main/audio/radio_stream_receiver.cc`~~（2026-12-12 已删除，见 `011c8b5`） | — | 已并入 RB 组 |
| `main/audio/radio/**`、固件电台起播/停止路径 | P0 全部 | RB 组 + T3、AL-6 |
| `main/protocols/**`、`main/application.*` | P0 全部 | A 组 + T2 + AL 组 |
| `main/boards/common/esp_video.cc`、相机相关 Kconfig | P0 全部 | C 组 |
| `sdkconfig.defaults*`、`partitions/**` | P0 全部（P0-1 必须**删掉 `sdkconfig` 重跑**） | A 组 + R 组 |
| merge `upstream/main` | P0 全部 | **P1 全部** |

映射到某一组之后：该组的 `[机]` 项自动跑完，其中需要人配合的部分按 §3 末尾「人工清单」挑出对应编号发给用户，不要让用户自己回头翻这份文档。

## 5. 需求 ↔ 用例追溯

| 需求 | 引入 commit | 覆盖用例 |
|---|---|---|
| 待机状态能被"你好小智"唤醒（AEC 不再吃掉麦克风） | `fd5985` | P0-7、A1、A2 |
| 移除人脸追踪，但保留拍照 | `fd5985` | P0-12、C1、C2 |
| 上行音频 mono + 36 dB 增益 | `84652c` | A2 |
| 电台：Pi 推 Opus，设备只解码 | `6674c6`、`ba14fb` | P0-10、R1、R2 |
| 电台播放可被触摸中断 + socket 清理 | `0f6097`、`6b2f66` | T3、R2 |
| 切台不混入旧流残帧 | `514b90` | R4 |
| 头部 MCP 工具（点头/摇头/五个姿势） | `c92d89` | P0-11、S1、S2 |
| NS-Net2 必须保持关闭（撑爆 `audio_input`） | `837aa7`（回退 `d772ca`） | P0-3、P0-8、A3 |
| 舵机命令走常驻 worker，串行 + 掉线自愈 | `87a821` | P0-4、P0-5、P0-6、S1、S4 |
| 姿势保持期间不被情绪动作抢走 | `a661da` | S2、S3 |
| 电台/打断所需 Kconfig 落进 `config.json`（干净 clone 可编译） | `996522` | P0-1、P0-10、A4 |
| 静默通知提示：任务完成只亮琥珀呼吸灯+状态栏铃铛，不注入对话；问过即灭、30 分钟兜底（`POST /alert`、`POST /alert/clear` → `SetNotifyBadge`）；LED 优先级 = 手动 > 通知 > 情绪 > 听/说状态色 > 待机熄灭（待机不亮灯，橙色系只留给通知），睡眠中一律保持熄灭（`RefreshLeds`/`StartNotifyLed`/`asleep_`） | `b55de87` | AL-1、AL-2、AL-3、AL-4、AL-5、AL-6、AL-7、AL-8、AL-9、AL-10 |
| 固件电台（MCP 触发，`self.radio.play`） | `746e895e` | RB-1、RB-2、RB-3、RB-4、RB-5、RB-6、RB-7、RB-8、T3 |
| Pai 任务桥接（设备端 MCP `self.pai.*` → Mac HTTP `:8787`，异步回执 + 铃铛取结果） | fccbd3fe | P0-11、PA-1、PA-2、PA-3、PA-4 |

## 6. 已知的"看起来坏了但其实不是"

- 开机 `W (2194) i2s_common: the rx channel on I2S0 is switched from master to slave for full-duplex mode` —— 正常，ES7210 全双工配置就是这个行为。
- 一段时间不操作后 `PowerSaveTimer: Enabling power save mode`、亮度降到 10，随后 idle scan 的 `MoveTo` 停止 —— 正常，省电把扫描挂了；唤醒后应恢复。
- `INA226[sample]` 一堆 W 级日志是诊断打印，不是错误。
- P0-2 只刷 app（`--app-offset` 或单独 `0x20000`）时，其他分区是旧的；改了资源或分区表却不整片刷，会看到与代码不符的怪现象。
- `could not open port /dev/cu.usbmodem14101` / `/dev/cu.usb*` 整个消失：CoreS3 走的是原生 USB-CDC，机身断电、拔线或一次复位失败都会让它从系统里消失，不是固件崩溃。先看机身开关和线，再重跑；不要为了"让它出现"去刷 `merged-binary.bin`（那会连 NVS 一起抹掉，得重新配网）。

## 7. 已登记、暂不修复的缺陷

### D1 — AXP2101 读超时会让设备多重启一次（2026-11-30 登记，2026-12-12 已修复）

- **现象**：刷完机后的第一次启动，约 7.3 秒处出现这一段，之后设备恢复正常，舵机/音频/电台全都好用，所以很容易被当成"刷机抖动"忽略：

  ```
  W (7354) M5StackCoreS3Board: FT6336 read failed: 0x107
  ESP_ERROR_CHECK failed: esp_err_t 0x107 (ESP_ERR_TIMEOUT) at 0x42028d9a
  file: "./main/boards/common/i2c_device.cc" line 43
  func: uint8_t I2cDevice::ReadReg(uint8_t)
  abort() was called at PC 0x403862ea on core 0
  Backtrace: 0x40386329:0x3fcb18a0 0x403862f5:0x3fcb18c0 ...
  Rebooting...
  ```

- **根因**（用 addr2line 打出来的实际栈，不是猜的）：`app_main → Application::Run() → LvglDisplay::UpdateStatusBar() → M5StackCoreS3Board::GetBatteryLevel() → Axp2101::IsCharging() → Axp2101::GetBatteryCurrentDirection() → I2cDevice::ReadReg()`。`i2c_device.cc:43` 与 `axp2101.cc` 都是**上游原样代码**，`ReadReg` 里是 `ESP_ERROR_CHECK` —— 内部 I2C 总线只要有一次超时，状态栏的周期电量读取就会直接 abort。同一时间窗口里 FT6336 也报 `0x107`，而 170 ms 前 INA226 还读成功，说明是总线**瞬时争用/卡塞**，不是某个器件坏了。
- **频率**：整场只见到 1 次（刷机后首启）；随后连续 4 轮冷启动 × 30 秒全部干净。更早的日志里"宽容侧"的 `FT6336 read failed` 出现过 2 次 —— 那条走 `ReadRegs`，是我们移植时特意改成返回错误码的，所以只告警不崩。
- **为什么不修**：修要么改公共层 `ReadReg` 的语义（所有板卡都可能拿到静默错值，比如电量读成 0），要么只给我们板卡的 `GetBatteryLevel` 加探测再跳过。当前选择保持上游行为，接受"极低概率多重启一次"。
- **再遇到时的处理**：先核对日志里的 `ELF file SHA256` 与 `build/xiaozhi.bin` 是同一份，再符号化：

  ```sh
  ~/.espressif/tools/xtensa-esp-elf/*/xtensa-esp-elf/bin/xtensa-esp32s3-elf-addr2line \
    -pfiaC -e build/xiaozhi.elf 0x40386329 0x403862f5 0x40384833 0x403862ea 0x42028d9a
  ```

- **重新评估的触发条件**：P0-3 的 10 轮里出现 ≥ 1 次，或实际使用中报告"没人碰它自己重启" —— 那就回来修，优先做板卡级探测（先 `ReadRegs` 探一次，失败就本轮跳过 PMIC），不动公共层。

- **修复（2026-12-12，commit `0f3c3c62`，仅 `main/boards/m5stack/core-s3/m5stack_core_s3.cc`）**：
  - 触发记录：P0-3 十轮冷启动 2/10 命中 —— boot-01 状态栏路径（`0x107 TIMEOUT` @11.3 s，栈同上方根因）与 boot-08 PMIC 构造路径（`0x108 INVALID_RESPONSE` @165 ms，`Pmic::Pmic` 内首次 `ReadReg`）。按上述触发条件启动修复。
  - 修法：`InitializeAxp2101` 先 `i2c_master_probe(0x34)` 重试 5×100 ms 门控，探测成功才 `new Pmic` 并 `Pmic::Probe()`（`ReadRegs`）复核，失败则本次启动跳过 PMIC（NULL + `ESP_LOGW`）；电池读取改 `Pmic::TryGetBatteryStatus`（`ReadRegs` 容错，0x01 位 6:5 与 0xA4 电量语义与 `axp2101.cc` 逐位一致）；`GetBatteryLevel` 读失败返回 false（状态栏优雅跳过、下轮自愈）；`GetBacklight` 空 PMIC 返回 nullptr（与基类默认语义一致），板内 3 处调用已判空。公共层未动。
  - 复验：同日 P0-3 重跑 10/10 干净（每轮 boot=1，无 `ESP_ERROR_CHECK failed`/`abort()`/`Guru Meditation`/`Rebooting`/`task_wdt`；free 69,499–70,595、min 33,468/33,500）；无"跳过 PMIC"警告，电池/亮度行为与修复前一致。
  - 残留风险（接受）：`Pmic` 构造内写寄存器序列与运行期 `CustomBacklight` 写路径仍是 `ESP_ERROR_CHECK`（探测把窗口收窄数个数量级，但非彻底消除）；Aw9523/FT6336 构造仍走 `ReadReg`，同类问题未改。后续加固登记：公共层增加返回 `esp_err_t` 的容错写接口。
