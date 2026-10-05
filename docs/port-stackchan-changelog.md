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
