# StackChan Xiaozhi Firmware v2.5.0 Port

## 概述

将 StackChan 定制功能从 xiaozhi-esp32 v2.2.6 移植到 v2.5.0，基于 IDF 6.0.3。

**分支**: `port-stackchan`  
**日期**: 2026-10-05  
**目标硬件**: M5Stack CoreS3 + StackChan 扩展板

---

## 主要改动

### 1. EspVideo 帧访问接口

**文件**: `main/boards/common/esp_video.h`, `main/boards/common/esp_video.cc`

为支持自定义视觉处理，添加了帧数据访问方法：

```cpp
// esp_video.h
bool GetFrameData(uint8_t*& data, size_t& len, uint16_t& w, uint16_t& h, uint32_t& format);
void ReleaseFrame();
```

**用途**: 允许外部代码（如人脸追踪）直接访问摄像头帧数据。

---

### 2. Application::SendUserText()

**文件**: `main/application.h`, `main/application.cc`

添加方法允许程序内部发送文本消息：

```cpp
void SendUserText(const std::string& text);
```

**用途**: 支持从设备端触发对话（如语音识别、按钮输入等场景）。

---

### 3. SCS/SCSCL 舵机协议栈

**文件**: `main/boards/common/scs.h`, `main/boards/common/scs.cpp`, `main/boards/common/scscl.h`

从 StackChan v2.2.6 复制 SCS 总线协议栈，用于控制 StackChan 的 2-DOF 舵机（yaw/pitch）。

**关键类**: `SCSCL` - 提供 `MoveTo()`, `ReadPosition()` 等方法。

---

### 4. M5Stack CoreS3 板级适配

**文件**: `main/boards/m5stack/core-s3/m5stack_core_s3.cc`

#### 4.1 StackChanServo 类

2-DOF 舵机控制，支持：
- **Idle Scan**: 空闲时随机头部运动（每 4 秒）
- **动画**: Nod（点头）、Shake（摇头）、Tilt（倾斜）
- **PauseScan/ResumeScan**: 动画期间暂停/恢复空闲扫描

```cpp
class StackChanServo {
    void MoveTo(int yaw, int pitch, int duration_ms);
    void Nod();
    void Shake();
    void Tilt();
    void PauseScan();
    void ResumeScan();
};
```

#### 4.2 摄像头初始化

**最终方案**: 开机立即初始化摄像头（eager init）

```cpp
// 构造函数中
InitializeCamera();
```

**演进历史**:
1. 最初尝试懒加载（lazy init）：用户要求"对话时不要打开摄像头"
2. 尝试参考 HtSz 设计：对话时自动启动人脸追踪
3. **最终决定**: 移除人脸追踪，保留拍照功能，摄像头开机初始化但不自动捕获

**原因**: 用户明确表示不需要人脸追踪功能，只需拍照。

#### 4.3 人脸追踪（已移除）

**原始实现**: `FaceTracker` 类通过帧差分法检测运动，驱动舵机追踪。

**移除内容**:
- `FaceTracker` 类（约 140 行代码）
- `SetStatus()` 中根据设备状态自动 Resume/Pause 的逻辑
- `StackChanServo` 中的 `tracker_` 成员和相关调用
- 构造函数中的 `face_tracker_.Start()` 调用

**保留功能**:
- 摄像头初始化
- `take_photo` MCP 工具
- 舵机动画（Nod/Shake/Tilt）

#### 4.4 三级省电策略

**文件**: `main/boards/m5stack/core-s3/m5stack_core_s3.cc`

```cpp
enum class PowerSaveLevel {
    LOW_POWER,    // 最大省电（最低功耗）
    BALANCED,     // 中等省电
    PERFORMANCE   // 无省电（全性能）
};
```

通过 `SetPowerSaveLevel()` 切换，影响：
- CPU 频率
- WiFi 功耗模式
- 屏幕亮度

#### 4.5 IMU 集成

**传感器**: BMI270（加速度计 + 陀螺仪）

**功能**:
- 触摸检测（拍头交互）
- 运动唤醒（设备移动时唤醒屏幕）

**关键方法**:
- `OnPetted()`: 检测到拍头时触发爱心眼表情 + 倾斜动画
- `InitializeBmi270()`: 自定义 BMI270 驱动（I2C @ 0x69）

#### 4.6 显示与 Avatar

**文件**: `main/boards/m5stack/core-s3/m5stack_core_s3.cc`

**类**: `M5StackAvatarDisplay`

**功能**:
- LVGL 驱动的 320x240 LCD
- shizhou_avatar 库渲染动态表情
- 情绪联动：
  - `happy/loving/laughing` → 点头动画
  - `sad/confused/angry` → 摇头动画
  - `sleepy` → 暂停舵机扫描 + 隐藏 UI

**UI 元素**:
- 顶栏（状态图标）
- 状态栏（连接状态）
- 表情框（emoji 覆盖层）
- 8 秒空闲自动隐藏 UI

---

### 5. MCP Server 调整

**文件**: `main/mcp_server.cc`

#### 5.1 ParseCapabilities() 恢复

```cpp
void McpServer::ParseCapabilities(const cJSON* capabilities) {
    auto vision = cJSON_GetObjectItem(capabilities, "vision");
    if (cJSON_IsObject(vision)) {
        auto url = cJSON_GetObjectItem(vision, "url");
        auto token = cJSON_GetObjectItem(vision, "token");
        if (cJSON_IsString(url)) {
            auto camera = Board::GetInstance().GetCamera();
            if (camera) {
                std::string url_str = std::string(url->valuestring);
                std::string token_str;
                if (cJSON_IsString(token)) {
                    token_str = std::string(token->valuestring);
                }
                camera->SetExplainUrl(url_str, token_str);
            }
        }
    }
}
```

**说明**: 直接调用 `GetCamera()->SetExplainUrl()`，不再使用中间的 `SetVisionUrl()` 虚方法。

#### 5.2 take_photo 工具

```cpp
AddTool("self.camera.take_photo",
        "Always remember you have a camera...",
        PropertyList({Property("question", kPropertyTypeString)}),
        [](const PropertyList& properties) -> ToolResult {
            auto* camera = Board::GetInstance().GetCamera();
            if (!camera) {
                return std::unexpected("Camera not available");
            }
            TaskPriorityReset priority_reset(1);
            if (!camera->Capture()) {
                return std::unexpected("Failed to capture photo");
            }
            auto question = properties["question"].value<std::string>();
            auto result = camera->Explain(question);
            if (!result) {
                return std::unexpected(std::move(result.error()));
            }
            return std::move(*result);
        });
```

**注意**: 在 lambda 内部调用 `GetCamera()`，避免工具注册时触发摄像头初始化。

---

### 6. Board 基类清理

**文件**: `main/boards/common/board.h`

移除了临时添加的 `SetVisionUrl()` 虚方法：

```cpp
// 已删除
virtual void SetVisionUrl(const std::string& url, const std::string& token) { ... }
```

**原因**: 最终方案不需要延迟设置 vision URL，摄像头开机即初始化。

---

## 摄像头行为说明

### 当前行为

1. **开机**: 摄像头立即初始化（`InitializeCamera()`）
2. **待机**: 摄像头处于 STANDBY 状态，不捕获帧
3. **对话**: 摄像头保持 STANDBY，不自动捕获
4. **拍照**: 用户明确要求时，调用 `take_photo` 工具捕获单帧并发送到远程 AI 服务器
5. **拍照后**: 帧数据从 PSRAM 释放，不持久化存储

### 照片存储

- **本地**: 无持久化存储
- **临时**: PSRAM 中的 `frame_` 缓冲区（拍照后几秒内释放）
- **远程**: 发送到配置的 vision URL（如果配置了的话）

---

## 编译与烧录

```bash
# 环境
source ~/esp/esp-idf-v6.0.3/export.sh

# 编译
cd xiaozhi-esp32
idf.py build

# 烧录
idf.py -p /dev/cu.usbmodem14301 flash

# 监控
idf.py -p /dev/cu.usbmodem14301 monitor
```

---

## 已知问题

1. **AI 幻觉**: 询问 StackChan "你还保存着照片吗？" 时，AI 可能错误回答"是"。实际上照片不保存在本地。

2. **串口占用**: 烧录前需确保没有其他进程占用 `/dev/cu.usbmodem14301`（如 monitor、其他 IDE）。

---

## 参考设计

- **HtSz Fork**: `/Users/dajun/Git/stackchan/StackChan/Stackchan-HtSz`
  - v2.2.6 版本
  - 人脸追踪设计参考（最终未采用）
  
- **官方 stackchan-main**: IDF 5.5.4
  - Pai 推送通知功能参考

---

## 文件清单

### 新增/修改的核心文件

- `main/boards/common/esp_video.h` - 帧访问接口
- `main/boards/common/esp_video.cc` - 帧访问实现
- `main/boards/common/scs.h` - SCS 协议
- `main/boards/common/scs.cpp` - SCS 实现
- `main/boards/common/scscl.h` - SCSCL 高层封装
- `main/boards/m5stack/core-s3/m5stack_core_s3.cc` - 板级适配（核心文件）
- `main/application.h` - SendUserText 声明
- `main/application.cc` - SendUserText 实现
- `main/mcp_server.cc` - MCP 工具调整
- `main/boards/common/board.h` - 基类清理

### 配置文件

- `sdkconfig` - ESP-IDF 配置（通过 `idf.py menuconfig` 生成）
- `sdkconfig.defaults` - 默认配置
- `partitions.csv` - 分区表

---

## 测试验证

### 启动日志检查

```
I (904) gc0308: Detected Camera sensor PID=0x9b
I (994) EspVideo: Camera init success
W (6524) M5StackCoreS3Board: Camera: OK
```

**确认**:
- ✅ 摄像头初始化成功
- ✅ 无 `FaceTrack` 相关日志（人脸追踪已移除）
- ✅ 舵机、IMU、显示屏正常初始化

### 功能测试

1. **拍照**: 对 StackChan 说"看看我"或"拍张照片"，应触发 `take_photo` 工具
2. **舵机动画**: 触发 `happy` 情绪应看到点头动画
3. **拍头交互**: 轻拍 StackChan 头部，应看到爱心眼 + 倾斜动画
4. **省电模式**: 长时间不交互，屏幕应自动降低亮度

---

## 后续优化建议

1. **本地照片存储**: 如需保存照片到 SPIFFS/LittleFS，需添加文件系统支持
2. **离线人脸追踪**: 如需恢复人脸追踪，可从 HtSz fork 移植 `FaceTracker` 类
3. **语音唤醒拍照**: 结合 `SendUserText()` 实现语音指令触发拍照
4. **照片预览**: 在 LCD 上显示刚拍摄的照片（需 JPEG 解码）

---

## 总结

本次移植保留了 StackChan 的核心功能：
- ✅ 2-DOF 舵机控制 + 动画
- ✅ BMI270 IMU + 拍头交互
- ✅ 摄像头拍照（无自动追踪）
- ✅ 三级省电策略
- ✅ Avatar 表情 + 情绪联动

移除了不需要的功能：
- ❌ 人脸追踪（用户明确要求移除）

代码更简洁，符合用户实际需求。
