# StackChan Port 改动记录

> 基于 xiaozhi-esp32 v2.5.0，分支 `port-stackchan`
>
> 最后更新：2026-10-05

---

## 1. 待机状态语音唤醒修复

**文件**：`main/audio/engines/afe_audio_engine.cc`

**问题**：设备在待机（idle）状态下，说"你好小智"无法唤醒。只有手动点击屏幕才能唤醒。

**根因**：`ApplyAfeControls()` 中 AEC（回声消除）的启用条件包含了 `kWakeWordEnabled`，导致待机状态下仅运行唤醒词检测时 AEC 也被启用。CoreS3 的 ES7210 是纯麦克风 ADC，无法提供真实的播放参考信号——第二个通道实际是 MIC2，不是扬声器回环。AEC 在缺少真实参考信号的情况下，以 `NLP_VERY_AGGRESSIVE` 模式将麦克风输入（包括唤醒词）当作回声消除了。

**修复**：移除 `kWakeWordEnabled` 对 AEC 的启用条件，AEC 仅在对话模式（voice processing）且 `device_aec_enabled_` 为 true 时才启用。

```diff
- const bool enable_aec = (bits & kWakeWordEnabled) ||
-                         (device_aec_enabled_.load() && (bits & kVoiceProcessingEnabled));
+ const bool enable_aec = device_aec_enabled_.load() && (bits & kVoiceProcessingEnabled);
```

**影响**：
- 待机状态：AEC 关闭，唤醒词检测正常
- 对话模式：AEC 行为不变（仍由 `device_aec_enabled_` 和 `kVoiceProcessingEnabled` 控制）

---

## 2. 移除 FaceTracker

**文件**：`main/boards/m5stack/core-s3/m5stack_core_s3.cc`

**改动**：删除整个 `FaceTracker` 类及其与 `StackChanServo`、`M5StackAvatarDisplay` 的所有关联。

**原因**：v2.5.0 移植时决定不在启动时自动追踪人脸。摄像头仍然在启动时初始化（可供拍照等使用），但不再运行帧差追踪算法驱动舵机。

**具体清理**：
- 删除 `FaceTracker` 类定义（约 140 行）
- 删除 `StackChanServo::SetFaceTracker()` 及 `tracker_` 成员
- 删除 `M5StackAvatarDisplay::SetFaceTracker()` 及 `face_tracker_` 成员
- 删除 `Nod()` / `Shake()` / `Tilt()` 动画中与 FaceTracker 的 Pause/Resume 交互
- 删除 `SetStatus()` 和 `SetActiveLocked()` 中根据设备状态控制 FaceTracker 的逻辑
- 调整初始化顺序：先创建 avatar display，再初始化摄像头（不再在摄像头初始化前启动 face tracking）

---

## 3. Camera MCP Tool 改为按需获取

**文件**：`main/mcp_server.cc`

**改动**：`self.camera.take_photo` 工具不再在注册时捕获 `camera` 指针，改为在工具被调用时通过 `Board::GetInstance().GetCamera()` 动态获取。

**原因**：摄像头可能在注册 tool 时尚未初始化完成，或者在运行过程中状态变化。按需获取避免了空指针和生命周期问题。

**改动前**：
```cpp
auto camera = board.GetCamera();
if (camera) {
    AddTool("self.camera.take_photo", ..., [camera](...) { ... });
}
```

**改动后**：
```cpp
AddTool("self.camera.take_photo", ..., [](const PropertyList& properties) -> ToolResult {
    auto* camera = Board::GetInstance().GetCamera();
    if (!camera) {
        return std::unexpected("Camera not available");
    }
    // ...
});
```

即使摄像头不可用，tool 也会注册（返回友好的错误信息），而不是直接跳过注册。

---

## 4. 舵机动画突兀转动修复

**文件**：`main/boards/m5stack/core-s3/m5stack_core_s3.cc`

**问题**：每次 AI 回答时，舵机猛地转头并点头，速度很快，非常突兀。

**根因**：三个问题叠加：
1. `Nod()`/`Shake()`/`Tilt()` 的动画起点硬编码为 `base_yaw=90`，被 `MoveTo` 的 clamp 截断到 45（最大值）。空闲扫描在 yaw=[-25, 25] 范围内，舵机需要从当前位置猛转到最右边
2. 第一个 `MoveTo` 只给 200ms，大角度跳变在极短时间内完成
3. 动画期间空闲扫描未暂停，扫描定时器与动画竞争控制权

**修复**：
1. 新增 `current_yaw_` / `current_pitch_` 成员，`MoveTo()` 时自动更新，记录舵机当前位置
2. 动画起点改为 `CurrentYaw()` / `CurrentPitch()`，从当前位置开始动画
3. 动画开始前调 `PauseScan()`，结束后调 `ResumeScan()`，避免扫描干扰
4. 首帧 `MoveTo` 时间从 200ms 增加到 400ms，减小视觉突兀感

---

## 5. 音频输入优化（减少服务端 VAD 误截断）

**文件**：
- `main/boards/m5stack/core-s3/config.h`
- `main/boards/m5stack/core-s3/cores3_audio_codec.cc`

**问题**：对话时经常还没说完，设备就开始回答。服务端 VAD 误判语音已结束。

**根因**：
1. `AUDIO_INPUT_REFERENCE = true` 导致 AFE 配置为 "MR"（1麦克风+1参考）双通道格式，但 ES7210 是纯麦克风 ADC，第二个通道（MIC2）不是扬声器回环。AEC 虽然运行时未启用（`CONFIG_USE_DEVICE_AEC` 未设置），但 AFE 仍按双通道格式处理，增加不必要的通道提取
2. 麦克风增益 30dB 偏低，发送给服务端的语音信号强度不够，服务端 VAD 容易把语音尾段误判为静音

**修复**：
1. `AUDIO_INPUT_REFERENCE` 改为 `false`：单通道输入，AFE 格式变为 "M"，AEC 完全不初始化，音频路径更干净
2. `input_gain_` 从 30 提高到 36（+6dB），增强语音信号
3. `EnableInput()` 中 `channel` 字段从硬编码 2 改为跟随 `input_reference_` 配置

**影响**：
- 对话模式：音频信号更强，服务端 VAD 更准确
- 唤醒词检测：不受影响（WakeNet 同样支持单通道）
- AEC：无变化（本来就没启用）
