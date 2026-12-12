#include "wifi_board.h"
#include "cores3_audio_codec.h"
#include "display/lcd_display.h"
#include "application.h"
#include "config.h"
#include "power_save_timer.h"
#include "i2c_device.h"
#include "axp2101.h"
#include "mcp_server.h"
#include "radio_stream_receiver.h"
#include "audio/radio/radio_broadcast.h"
#include "audio/radio/cgtn_channels.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <driver/i2c_master.h>
#include <freertos/queue.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_ili9341.h>
#include <esp_timer.h>
#include <esp_rom_sys.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <memory>
#include <mutex>
#include <functional>
#include "esp_sntp.h"
#include "esp_video.h"
#include "lvgl.h"
#include "SCSCL.h"
#include "i2c_bus.h"
#include "bmi270_api.h"
#include "bmi2.h"

// BMI270 SDK 在 .a 里有这些 public 符号但头文件未暴露——自己声明用来绕过 bmi270_sensor_create 硬编码 0x68 的限制
extern "C" {
    int8_t bmi270_init(struct bmi2_dev *dev);
    extern const uint8_t bmi270_config_file[];
}

// BMI270 自定义 I2C read/write（地址 0x69）
static int8_t Bmi270I2cRead(uint8_t reg_addr, uint8_t *data, uint32_t len, void *intf_ptr) {
    auto dev = (i2c_master_dev_handle_t)intf_ptr;
    return i2c_master_transmit_receive(dev, &reg_addr, 1, data, len, 200) == ESP_OK ? 0 : -1;
}

static int8_t Bmi270I2cWrite(uint8_t reg_addr, const uint8_t *data, uint32_t len, void *intf_ptr) {
    static uint8_t big_buf[8300];  // BMI270 config blob ~8KB
    if (len + 1 > sizeof(big_buf)) return -1;
    auto dev = (i2c_master_dev_handle_t)intf_ptr;
    big_buf[0] = reg_addr;
    memcpy(big_buf + 1, data, len);
    return i2c_master_transmit(dev, big_buf, len + 1, 500) == ESP_OK ? 0 : -1;
}

static void Bmi270DelayUs(uint32_t period_us, void *intf_ptr) {
    if (period_us < 1000) {
        esp_rom_delay_us(period_us);
    } else {
        vTaskDelay(pdMS_TO_TICKS((period_us + 999) / 1000));
    }
}

#define TAG "M5StackCoreS3Board"

static bool PulseServoPowerViaPy32(i2c_master_bus_handle_t i2c_bus);

class StackChanServo {
public:
    bool Begin(i2c_master_bus_handle_t i2c_bus) {
        i2c_bus_ = i2c_bus;
        if (!bus_.begin(UART_NUM_1, 1000000, 6, 7)) {
            ESP_LOGE("Servo", "SCS bus begin failed");
            return false;
        }
        ESP_LOGI("Servo", "SCS bus init OK on UART1 GPIO6/7 @1Mbps");
        vTaskDelay(pdMS_TO_TICKS(500));
        bus_alive_ = ProbeOnce();
        if (bus_alive_) {
            EnableTorque();
        }

        servo_q_ = xQueueCreate(kQueueDepth, sizeof(ServoReq));
        if (servo_q_ == nullptr) {
            ESP_LOGE("Servo", "Failed to create servo queue");
            return false;
        }
        if (xTaskCreatePinnedToCore(&StackChanServo::WorkerCb, "servo", 4096, this, 2,
                                    &servo_task_, 1) != pdPASS) {
            ESP_LOGE("Servo", "Failed to create servo worker task");
            vQueueDelete(servo_q_);
            servo_q_ = nullptr;
            return false;
        }

        esp_timer_create_args_t args = {};
        args.callback = &StackChanServo::IdleScanCb;
        args.arg = this;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "servo_idle";
        args.skip_unhandled_events = true;
        esp_timer_create(&args, &idle_timer_);
        if (bus_alive_) {
            EnqueueMove(0, 30, 1500);
            esp_timer_start_periodic(idle_timer_, 4000000);
            scan_running_ = true;
        }
        return true;
    }

    // Commands are queued and executed by the `servo` task: a UART transaction
    // blocks up to IOTimeOut per attempt and must never run in the caller.
    void MoveTo(int yaw_deg, int pitch_deg, int time_ms) {
        EnqueueMove(yaw_deg, pitch_deg, time_ms);
    }

    void EnqueueMove(int yaw_deg, int pitch_deg, int time_ms) {
        if (yaw_deg < -45) yaw_deg = -45;
        if (yaw_deg > 45) yaw_deg = 45;
        if (pitch_deg < 5) pitch_deg = 5;
        if (pitch_deg > 60) pitch_deg = 60;
        ServoReq req = {};
        req.kind = kReqMove;
        req.yaw = yaw_deg;
        req.pitch = pitch_deg;
        req.time_ms = time_ms;
        Post(req);
    }

    void PauseScan() {
        if (scan_running_ && idle_timer_) {
            esp_timer_stop(idle_timer_);
            scan_running_ = false;
        }
    }

    void ResumeScan() {
        if (pose_hold_active_) return;
        if (!scan_running_ && idle_timer_ && bus_alive_) {
            esp_timer_start_periodic(idle_timer_, 4000000);
            scan_running_ = true;
        }
    }

    void Center() { EnqueueMove(0, 30, 600); }

    void Nod() { ServoReq req = {.kind = kReqNod}; Post(req); }
    void Shake() { ServoReq req = {.kind = kReqShake}; Post(req); }
    void Tilt() { ServoReq req = {.kind = kReqTilt}; Post(req); }

    void HoldPose(int yaw_deg, int pitch_deg);

    bool IsAnimating() {
        if (!servo_q_) return busy_;
        return busy_ || uxQueueMessagesWaiting(servo_q_) > 0;
    }
    bool IsPoseHeld() const { return pose_hold_active_; }
    int CurrentYaw() const { return current_yaw_; }
    int CurrentPitch() const { return current_pitch_; }

private:
    enum ReqKind : uint8_t { kReqMove, kReqNod, kReqShake, kReqTilt };
    struct ServoReq {
        ReqKind kind;
        int yaw;
        int pitch;
        int time_ms;
    };
    static constexpr uint8_t kQueueDepth = 8;
    static constexpr uint8_t kMaxRecoveryAttempts = 20;

    void Post(const ServoReq& req) {
        if (servo_q_ == nullptr) {
            ESP_LOGW("Servo", "Servo worker not running, request dropped");
            return;
        }
        if (!bus_alive_) {
            ESP_LOGW("Servo", "Servo bus dead, request dropped");
            return;
        }
        if (xQueueSend(servo_q_, &req, 0) != pdTRUE) {
            ESP_LOGW("Servo", "Servo queue full, request dropped");
        }
    }

    static void WorkerCb(void* arg) {
        static_cast<StackChanServo*>(arg)->WorkerLoop();
    }

    void WorkerLoop() {
        while (true) {
            ServoReq req = {};
            TickType_t wait = bus_alive_ ? portMAX_DELAY : pdMS_TO_TICKS(3000);
            if (xQueueReceive(servo_q_, &req, wait) == pdTRUE) {
                busy_ = true;
                switch (req.kind) {
                    case kReqMove: DoMove(req.yaw, req.pitch, req.time_ms); break;
                    case kReqNod: RunNod(); break;
                    case kReqShake: RunShake(); break;
                    case kReqTilt: RunTilt(); break;
                }
                busy_ = false;
            } else {
                TryBusRecovery();
            }
        }
    }

    void DoMove(int yaw_deg, int pitch_deg, int time_ms) {
        current_yaw_ = yaw_deg;
        current_pitch_ = pitch_deg;
        int yaw_pos = 460 + yaw_deg * 16 / 5;
        int pitch_pos = 620 + pitch_deg * 16 / 5;
        int r1 = bus_.WritePos(1, yaw_pos, time_ms, 0);
        int r2 = bus_.WritePos(2, pitch_pos, time_ms, 0);
        ESP_LOGI("Servo", "MoveTo yaw=%d pitch=%d t=%d raw=(%d,%d) wr=(%d,%d)",
                 yaw_deg, pitch_deg, time_ms, yaw_pos, pitch_pos, r1, r2);
        if (r1 == 0 && r2 == 0) {
            ESP_LOGW("Servo", "Bus stopped answering, entering recovery");
            bus_alive_ = false;
            recovery_attempts_ = 0;
            PauseScan();
        }
    }

    void RunNod() {
        int y = current_yaw_, p = current_pitch_;
        ESP_LOGI("Servo", "Nod start (base=%d,%d)", y, p);
        PauseScan();
        DoMove(y, p - 10, 400); vTaskDelay(pdMS_TO_TICKS(450));
        DoMove(y, p + 5, 200);  vTaskDelay(pdMS_TO_TICKS(250));
        DoMove(y, p - 8, 200);  vTaskDelay(pdMS_TO_TICKS(250));
        DoMove(y, p, 300);
        ResumeScan();
    }

    void RunShake() {
        int y = current_yaw_, p = current_pitch_;
        ESP_LOGI("Servo", "Shake start (base=%d,%d)", y, p);
        PauseScan();
        DoMove(y - 15, p, 400); vTaskDelay(pdMS_TO_TICKS(450));
        DoMove(y + 15, p, 200); vTaskDelay(pdMS_TO_TICKS(250));
        DoMove(y - 10, p, 200); vTaskDelay(pdMS_TO_TICKS(250));
        DoMove(y, p, 300);
        ResumeScan();
    }

    void RunTilt() {
        int y = current_yaw_, p = current_pitch_;
        ESP_LOGI("Servo", "Tilt start (base=%d,%d)", y, p);
        PauseScan();
        DoMove(y + 10, p - 10, 500); vTaskDelay(pdMS_TO_TICKS(1500));
        DoMove(y, p, 500);
        ResumeScan();
    }

    bool ProbeOnce() {
        bool any = false;
        for (u8 id = 1; id <= 2; id++) {
            int ping = bus_.Ping(id);
            uint8_t volt = 0, ver[2] = {0, 0};
            int nv = bus_.Read(id, SCSCL_PRESENT_VOLTAGE, &volt, 1);
            int nf = bus_.Read(id, SCSCL_VERSION_L, ver, 2);
            ESP_LOGI("Servo", "Probe id=%u ping=%d fw=%d(n=%d) volt=%.1fV(n=%d)",
                     id, ping, (ver[1] << 8) | ver[0], nf, volt / 10.0f, nv);
            if (ping > 0) any = true;
        }
        return any;
    }

    void EnableTorque() {
        for (u8 id = 1; id <= 2; id++) {
            ESP_LOGI("Servo", "Torque enable id=%u ack=%d", id, bus_.EnableTorque(id, 1));
        }
    }

    void TryBusRecovery() {
        if (recovery_attempts_ >= kMaxRecoveryAttempts) return;
        recovery_attempts_++;
        ESP_LOGW("Servo", "Bus dead: re-asserting VM_EN (attempt %d/%d)",
                 recovery_attempts_, kMaxRecoveryAttempts);
        PulseServoPowerViaPy32(i2c_bus_);
        // Feetech SCSCL needs time to run its power-on routine before it answers.
        vTaskDelay(pdMS_TO_TICKS(500));
        if (ProbeOnce()) {
            ESP_LOGW("Servo", "Servo bus recovered");
            bus_alive_ = true;
            recovery_attempts_ = 0;
            EnableTorque();
            EnqueueMove(0, 30, 1500);
            ResumeScan();
        }
    }

    static void IdleScanCb(void* arg) {
        auto* self = static_cast<StackChanServo*>(arg);
        if (!self->bus_alive_ || self->busy_) return;
        int yaw = (rand() % 51) - 25;
        int pitch = 25 + (rand() % 11);
        self->EnqueueMove(yaw, pitch, 1500);
    }

    static void PoseResumeCb(void* arg) {
        auto* self = static_cast<StackChanServo*>(arg);
        ESP_LOGI("Servo", "Pose hold expired, resuming idle scan");
        self->pose_hold_active_ = false;
        self->ResumeScan();
    }

    SCSCL bus_;
    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    QueueHandle_t servo_q_ = nullptr;
    TaskHandle_t servo_task_ = nullptr;
    esp_timer_handle_t idle_timer_ = nullptr;
    esp_timer_handle_t pose_resume_timer_ = nullptr;
    volatile bool scan_running_ = false;
    volatile bool bus_alive_ = false;
    volatile bool busy_ = false;
    volatile bool pose_hold_active_ = false;
    uint8_t recovery_attempts_ = 0;
    int current_yaw_ = 0;
    int current_pitch_ = 30;
};

void StackChanServo::HoldPose(int yaw_deg, int pitch_deg) {
    pose_hold_active_ = true;
    PauseScan();
    EnqueueMove(yaw_deg, pitch_deg, 600);
    if (pose_resume_timer_ == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = &StackChanServo::PoseResumeCb;
        args.arg = this;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "servo_pose_hold";
        esp_timer_create(&args, &pose_resume_timer_);
    }
    esp_timer_stop(pose_resume_timer_);
    esp_timer_start_once(pose_resume_timer_, 30000000);
}

// Body (K151) power monitor. Official StackChan-BSP treats INA226 @0x41 as the
// body battery gauge (0.01 ohm shunt, 8.19 A max => current_lsb 250 uA, CAL 2048).
static void DiagnoseIna226(i2c_master_bus_handle_t i2c_bus, const char* when) {
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x41,
        .scl_speed_hz = 100000,
        .scl_wait_us = 0,
        .flags = { .disable_ack_check = 0 },
    };
    i2c_master_dev_handle_t dev = nullptr;
    if (i2c_master_bus_add_device(i2c_bus, &dev_cfg, &dev) != ESP_OK) {
        ESP_LOGW(TAG, "INA226[%s]: add device failed", when);
        return;
    }
    auto rd16 = [dev](uint8_t reg, uint16_t* out) {
        uint8_t b[2] = {0, 0};
        esp_err_t err = i2c_master_transmit_receive(dev, &reg, 1, b, 2, 200);
        *out = (uint16_t)((b[0] << 8) | b[1]);
        return err == ESP_OK;
    };
    auto wr16 = [dev](uint8_t reg, uint16_t value) {
        uint8_t b[3] = {reg, (uint8_t)(value >> 8), (uint8_t)(value & 0xFF)};
        return i2c_master_transmit(dev, b, 3, 200) == ESP_OK;
    };
    uint16_t manuf = 0, die = 0, cfg = 0, bus_raw = 0, shunt_raw = 0, cur_raw = 0, cal = 0;
    bool ok_m = rd16(0xFE, &manuf);
    bool ok_d = rd16(0xFF, &die);
    bool ok_c = rd16(0x00, &cfg);
    bool ok_b = rd16(0x02, &bus_raw);
    bool ok_s = rd16(0x01, &shunt_raw);
    bool ok_w = wr16(0x05, 2048);
    vTaskDelay(pdMS_TO_TICKS(20));
    bool ok_i = rd16(0x04, &cur_raw);
    bool ok_cl = rd16(0x05, &cal);
    ESP_LOGW(TAG, "INA226[%s] mid=%s0x%04X did=%s0x%04X cfg=%s0x%04X",
             when, ok_m ? "" : "?", manuf, ok_d ? "" : "?", die, ok_c ? "" : "?", cfg);
    ESP_LOGW(TAG, "INA226[%s] VBUS=%s%.3fV VSHUNT=%s%.3fmV CAL(w=%d,r=%u) I=%s%.3fA",
             when, ok_b ? "" : "?", (int16_t)bus_raw * 0.00125f,
             ok_s ? "" : "?", (int16_t)shunt_raw * 0.0025f,
             ok_w, cal, ok_i ? "" : "?", (int16_t)cur_raw * 0.00025f);
    i2c_master_bus_rm_device(dev);
}

static bool EnableServoPowerViaPy32(i2c_master_bus_handle_t i2c_bus) {
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x6F,
        .scl_speed_hz = 100000,
        .scl_wait_us = 0,
        .flags = { .disable_ack_check = 0 },
    };
    i2c_master_dev_handle_t dev = nullptr;
    esp_err_t err = i2c_master_bus_add_device(i2c_bus, &dev_cfg, &dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PY32: failed to add device: %s", esp_err_to_name(err));
        return false;
    }

    // Pin 0 = VM_EN. K151 factory sequence: direction=output, pull-down off,
    // pull-up on, output high — each step verified by read-back.
    auto bit = [dev](uint8_t reg, bool value) {
        uint8_t old = 0;
        if (i2c_master_transmit_receive(dev, &reg, 1, &old, 1, 200) != ESP_OK) {
            ESP_LOGE(TAG, "PY32 reg 0x%02X read failed", reg);
            return false;
        }
        const uint8_t desired = value ? (old | 0x01) : (old & 0xFE);
        uint8_t bytes[2] = {reg, desired};
        const esp_err_t werr = i2c_master_transmit(dev, bytes, 2, 200);
        uint8_t actual = 0;
        const esp_err_t rerr = i2c_master_transmit_receive(dev, &reg, 1, &actual, 1, 200);
        const bool ok = werr == ESP_OK && rerr == ESP_OK && actual == desired;
        ESP_LOGI(TAG, "PY32 reg 0x%02X pin0=%d old=0x%02X new=0x%02X read=0x%02X %s",
                 reg, value, old, desired, actual, ok ? "OK" : "FAIL");
        return ok;
    };

    for (int i = 0; i < 10; i++) {
        vTaskDelay(pdMS_TO_TICKS(200));
        uint8_t reg = 0x02;
        uint8_t ver = 0;
        err = i2c_master_transmit_receive(dev, &reg, 1, &ver, 1, 200);
        if (err == ESP_OK && ver != 0 && ver != 0xFF) {
            ESP_LOGI(TAG, "PY32 found! version=%d, enabling VM_EN", ver);
            if (!(bit(0x03, true) && bit(0x0b, false) && bit(0x09, true) && bit(0x05, true))) {
                ESP_LOGE(TAG, "VM_EN sequence failed verification");
                i2c_master_bus_rm_device(dev);
                return false;
            }
            uint8_t in = 0xFF;
            uint8_t in_reg = 0x07;
            if (i2c_master_transmit_receive(dev, &in_reg, 1, &in, 1, 200) == ESP_OK) {
                ESP_LOGI(TAG, "PY32 VM_EN pad input=0x%02X (pin0=%d)", in, in & 0x01);
            }
            ESP_LOGI(TAG, "Servo power enabled (VM_EN), verified by read-back");
            i2c_master_bus_rm_device(dev);
            return true;
        }
        ESP_LOGD(TAG, "PY32 attempt %d: err=%s ver=0x%02X", i, esp_err_to_name(err), ver);
    }

    ESP_LOGW(TAG, "PY32 not found after 10 attempts");
    i2c_master_bus_rm_device(dev);
    return false;
}

// Power-cycle the VM (servo) rail. Whether the bus answers at boot has proven to
// be non-deterministic for identical firmware, so re-asserting the enable pin is
// both the recovery path and the test for a latched-off rail.
static bool PulseServoPowerViaPy32(i2c_master_bus_handle_t i2c_bus) {
    if (i2c_bus == nullptr) return false;
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x6F,
        .scl_speed_hz = 100000,
        .scl_wait_us = 0,
        .flags = { .disable_ack_check = 0 },
    };
    i2c_master_dev_handle_t dev = nullptr;
    if (i2c_master_bus_add_device(i2c_bus, &dev_cfg, &dev) != ESP_OK) {
        ESP_LOGE("Servo", "VM_EN pulse: PY32 device add failed");
        return false;
    }

    auto poke = [dev](uint8_t reg, bool set) {
        uint8_t old = 0;
        if (i2c_master_transmit_receive(dev, &reg, 1, &old, 1, 200) != ESP_OK) return false;
        const uint8_t val = set ? (uint8_t)(old | 0x01) : (uint8_t)(old & 0xFE);
        uint8_t wr[2] = {reg, val};
        return i2c_master_transmit(dev, wr, 2, 200) == ESP_OK;
    };

    bool ok = poke(0x05, false);
    vTaskDelay(pdMS_TO_TICKS(100));
    if (!poke(0x03, true)) ok = false;
    if (!poke(0x0B, false)) ok = false;
    if (!poke(0x09, true)) ok = false;
    if (!poke(0x05, true)) ok = false;
    vTaskDelay(pdMS_TO_TICKS(50));

    uint8_t out_reg = 0x05, out = 0xFF, in_reg = 0x07, in = 0xFF;
    i2c_master_transmit_receive(dev, &out_reg, 1, &out, 1, 200);
    i2c_master_transmit_receive(dev, &in_reg, 1, &in, 1, 200);
    ESP_LOGW("Servo", "VM_EN pulse done: 0x05=0x%02X pad 0x07=0x%02X i2c=%s",
             out, in, ok ? "OK" : "FAIL");
    i2c_master_bus_rm_device(dev);
    return ok;
}

namespace shizhou_avatar {

enum class Expression {
    Neutral, Happy, Angry, Sad, Sleepy,
    Loving, Crying,
    Kissy, Cool, Confident,
    Shocked, Thinking, Surprised, Confused,
    Embarrassed, Silly, Winking, Laughing, Funny, Relaxed, Delicious
};

struct Overlay {
    bool tear = false;
    bool heart_eyes = false;
    bool kiss_heart = false;
    bool cheek_blush = false;
    bool cool_glasses = false;
    bool excl_mark = false;
    bool think_bubble = false;
    bool star_burst = false;
    bool wave_squiggle = false;
    bool drool = false;
    bool laugh_lines = false;
    bool question_mark = false;
    bool zzz = false;
    bool music_notes = false;
};

class LvglAvatar {
public:
    LvglAvatar() = default;
    ~LvglAvatar() { Destroy(); }

    bool Init(lv_obj_t* parent, int w, int h) {
        if (canvas_) return true;
        w_ = w; h_ = h;
        size_t bytes = (size_t)w * h * 2;
        buf_ = (uint8_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
        if (!buf_) return false;
        canvas_ = lv_canvas_create(parent);
        lv_canvas_set_buffer(canvas_, buf_, w, h, LV_COLOR_FORMAT_RGB565);
        lv_obj_align(canvas_, LV_ALIGN_TOP_LEFT, 0, 0);
        lv_obj_clear_flag(canvas_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_move_background(canvas_);
        timer_ = lv_timer_create(&LvglAvatar::TimerCb, 50, this);
        next_blink_ms_ = 3000;
        last_saccade_ms_ = 0;
        Draw();
        return true;
    }

    void Destroy() {
        if (timer_) { lv_timer_delete(timer_); timer_ = nullptr; }
        if (canvas_) { lv_obj_delete(canvas_); canvas_ = nullptr; }
        if (buf_)   { heap_caps_free(buf_); buf_ = nullptr; }
    }

    bool IsReady() const { return canvas_ != nullptr; }

    void SetExpression(Expression e) { expression_ = e; }
    void SetOverlay(const Overlay& o) { overlay_ = o; }
    void StartSpeaking(uint32_t duration_ms) {
        speaking_until_ms_ = lv_tick_get() + duration_ms;
    }
    void StopSpeaking() { speaking_until_ms_ = 0; }

private:
    static void TimerCb(lv_timer_t* t) {
        static_cast<LvglAvatar*>(lv_timer_get_user_data(t))->OnTick();
    }

    void UpdateBreathParams() {
        breath_amp_ = 3.0f;
        breath_period_steps_ = 100;
        breath_paused_ = false;
        switch (expression_) {
            case Expression::Relaxed:
                breath_amp_ = 7.0f;
                breath_period_steps_ = 160;
                break;
            case Expression::Shocked:
                breath_paused_ = true;
                break;
            default: break;
        }
    }

    bool BlinkAllowed() const {
        switch (expression_) {
            case Expression::Cool:
            case Expression::Confident:
            case Expression::Shocked:
            case Expression::Winking:
            case Expression::Kissy:
                return false;
            default:
                return true;
        }
    }

    bool SlowBlink() const {
        return expression_ == Expression::Thinking || expression_ == Expression::Relaxed;
    }

    bool SaccadeEnabled() const {
        switch (expression_) {
            case Expression::Cool:
            case Expression::Confident:
            case Expression::Shocked:
            case Expression::Thinking:
            case Expression::Embarrassed:
            case Expression::Winking:
                return false;
            default:
                return true;
        }
    }

    void GetGazeOverride(float* gh, float* gv) const {
        switch (expression_) {
            case Expression::Thinking:
                *gh = 0; *gv = -1.0f; break;
            case Expression::Embarrassed:
                *gh = 0; *gv = 0.7f; break;
            default:
                *gh = gaze_h_; *gv = gaze_v_;
        }
    }

    void OnTick() {
        tick_count_++;
        uint32_t now = lv_tick_get();

        UpdateBreathParams();
        if (breath_paused_) {
            breath_ = 0;
        } else {
            breath_ = sinf((tick_count_ % breath_period_steps_) * 2.0f * 3.14159265f / breath_period_steps_);
        }

        if (BlinkAllowed()) {
            if (now >= next_blink_ms_) {
                uint32_t mult = SlowBlink() ? 2 : 1;
                if (eye_closed_) {
                    eye_open_ratio_ = 1.0f;
                    next_blink_ms_ = now + mult * (2500 + (rand() % 2000));
                    eye_closed_ = false;
                } else {
                    eye_open_ratio_ = 0.0f;
                    next_blink_ms_ = now + 150 + (rand() % 200);
                    eye_closed_ = true;
                }
            }
        } else {
            eye_open_ratio_ = 1.0f;
            eye_closed_ = false;
        }

        if (SaccadeEnabled() && now - last_saccade_ms_ > 1500) {
            gaze_h_ = (rand() % 21 - 10) / 10.0f;
            gaze_v_ = (rand() % 21 - 10) / 10.0f;
            last_saccade_ms_ = now;
        }

        bool speaking = (speaking_until_ms_ != 0 && now < speaking_until_ms_);
        if (!speaking && speaking_until_ms_ != 0) speaking_until_ms_ = 0;
        if (speaking) {
            mouth_open_ = 0.2f + (rand() % 80) / 100.0f;
        } else {
            mouth_open_ = 0.0f;
        }

        Draw();
    }

    struct FaceColors {
        lv_color_t ball;
        lv_color_t ink;
        lv_color_t coral;
        lv_color_t amber;
        lv_color_t sky;
        lv_color_t lavender;
        lv_color_t cheek;
        lv_color_t blush;
    };

    static FaceColors MakeColors() {
        FaceColors c;
        c.ball     = lv_color_make(0xF2, 0xEF, 0xE9);
        c.ink      = lv_color_make(0x0A, 0x0A, 0x0E);
        c.coral    = lv_color_make(0xFF, 0x7A, 0x8A);
        c.amber    = lv_color_make(0xFF, 0xC2, 0x4D);
        c.sky      = lv_color_make(0x6F, 0xC3, 0xFF);
        c.lavender = lv_color_make(0xB7, 0xA6, 0xFF);
        c.cheek    = lv_color_make(0xF7, 0xC3, 0xC5);
        c.blush    = lv_color_make(0xF9, 0xAF, 0xB5);
        return c;
    }

    static constexpr int kFaceCx = 160;
    static constexpr int kFaceCy = 120;
    static constexpr int kFaceR = 103;
    static constexpr int kEyeLx = 132;
    static constexpr int kEyeRx = 188;
    static constexpr int kEyeY = 116;
    static constexpr int kMouthCx = 160;
    static constexpr int kMouthY = 168;

    // 整脸等比缩放：以绘制基准 (kFaceCx, kFaceCy) 为中心映射到新球心，
    // 0.70 时球径 144，落在顶栏(36px)与底栏(44px)之间的净空内，上下各留 8px
    static constexpr float kFaceScale = 0.70f;
    static constexpr int kFaceCyNew = 116;

    static inline int Sx(int x) { return kFaceCx + (int)lroundf((x - kFaceCx) * kFaceScale); }
    static inline int Sy(int y) { return kFaceCyNew + (int)lroundf((y - kFaceCy) * kFaceScale); }
    static inline int Sd(int v) { return (int)lroundf(v * kFaceScale); }
    static inline int SdMin1(int v) { int s = Sd(v); return s < 1 ? 1 : s; }

    void Draw() {
        if (!canvas_) return;
        const lv_color_t bg = lv_color_make(0x00, 0x00, 0x00);

        lv_canvas_fill_bg(canvas_, bg, LV_OPA_COVER);
        lv_layer_t layer;
        lv_canvas_init_layer(canvas_, &layer);

        const FaceColors c = MakeColors();
        FillCircle(&layer, kFaceCx, kFaceCy, kFaceR, c.ball);
        DrawCheeks(&layer, c);
        DrawEye(&layer, c, true);
        DrawEye(&layer, c, false);
        DrawMouth(&layer, c);
        DrawOverlay(&layer, c);

        lv_canvas_finish_layer(canvas_, &layer);
    }

    void FillCircle(lv_layer_t* layer, int cx, int cy, int r, lv_color_t c) {
        if (r <= 0) return;
        cx = Sx(cx); cy = Sy(cy); r = SdMin1(r);
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = c;
        d.bg_opa = LV_OPA_COVER;
        d.radius = LV_RADIUS_CIRCLE;
        d.border_width = 0;
        lv_area_t a = {cx - r, cy - r, cx + r - 1, cy + r - 1};
        lv_draw_rect(layer, &d, &a);
    }

    void FillTriangle(lv_layer_t* layer, int x0, int y0, int x1, int y1, int x2, int y2, lv_color_t c) {
        lv_draw_triangle_dsc_t d;
        lv_draw_triangle_dsc_init(&d);
        d.p[0].x = (float)Sx(x0); d.p[0].y = (float)Sy(y0);
        d.p[1].x = (float)Sx(x1); d.p[1].y = (float)Sy(y1);
        d.p[2].x = (float)Sx(x2); d.p[2].y = (float)Sy(y2);
        d.color = c;
        d.opa = LV_OPA_COVER;
        lv_draw_triangle(layer, &d);
    }

    void FillRoundRect(lv_layer_t* layer, int x, int y, int w, int h, int radius, lv_color_t c) {
        if (w <= 0 || h <= 0) return;
        x = Sx(x); y = Sy(y); w = SdMin1(w); h = SdMin1(h); radius = Sd(radius);
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = c;
        d.bg_opa = LV_OPA_COVER;
        d.radius = radius;
        d.border_width = 0;
        lv_area_t a = {x, y, x + w - 1, y + h - 1};
        lv_draw_rect(layer, &d, &a);
    }

    void DrawArc(lv_layer_t* layer, int cx, int cy, int r, int start_deg, int end_deg, int width, lv_color_t c, bool rounded = false) {
        lv_draw_arc_dsc_t d;
        lv_draw_arc_dsc_init(&d);
        d.color = c;
        d.opa = LV_OPA_COVER;
        d.width = SdMin1(width);
        d.center.x = Sx(cx);
        d.center.y = Sy(cy);
        d.radius = Sd(r);
        d.start_angle = start_deg;
        d.end_angle = end_deg;
        d.rounded = rounded ? 1 : 0;
        lv_draw_arc(layer, &d);
    }

    void DrawLine(lv_layer_t* layer, int x1, int y1, int x2, int y2, int width, bool round, lv_color_t c) {
        lv_draw_line_dsc_t d;
        lv_draw_line_dsc_init(&d);
        d.color = c;
        d.opa = LV_OPA_COVER;
        d.width = SdMin1(width);
        d.round_start = round ? 1 : 0;
        d.round_end = round ? 1 : 0;
        d.p1.x = (float)Sx(x1); d.p1.y = (float)Sy(y1);
        d.p2.x = (float)Sx(x2); d.p2.y = (float)Sy(y2);
        lv_draw_line(layer, &d);
    }

    void DrawMouth(lv_layer_t* layer, const FaceColors& c) {
        const int cx = kMouthCx;
        const int cy = kMouthY + (int)(breath_ * 2.0f);
        const lv_color_t ink = c.ink;

        switch (expression_) {
            case Expression::Angry:
                DrawLine(layer, cx - 12, cy, cx + 12, cy, 5, true, ink);
                return;
            case Expression::Cool:
            case Expression::Confident:
                DrawLine(layer, cx + 6, cy - 2, cx + 24, cy - 6, 5, true, ink);
                return;
            case Expression::Crying:
                DrawLine(layer, cx - 12, cy, cx - 6, cy - 4, 4, true, ink);
                DrawLine(layer, cx - 6, cy - 4, cx, cy, 4, true, ink);
                DrawLine(layer, cx, cy, cx + 6, cy + 4, 4, true, ink);
                DrawLine(layer, cx + 6, cy + 4, cx + 12, cy, 4, true, ink);
                return;
            case Expression::Kissy:
                FillRoundRect(layer, cx - 6, cy - 9, 12, 18, 6, c.coral);
                return;
            case Expression::Shocked:
            case Expression::Surprised:
                FillRoundRect(layer, cx - 6, cy - 6, 13, 15, 6, ink);
                return;
            case Expression::Laughing:
                FillRoundRect(layer, cx - 14, cy - 8, 28, 24, 12, ink);
                FillRoundRect(layer, cx - 6, cy + 4, 12, 8, 4, c.coral);
                return;
            case Expression::Silly:
            case Expression::Funny:
            case Expression::Delicious:
                FillRoundRect(layer, cx - 11, cy - 9, 22, 14, 7, ink);
                FillRoundRect(layer, cx - 5, cy + 1, 10, 11, 5, c.coral);
                return;
            default:
                break;
        }

        if (mouth_open_ > 0.0f) {
            int h = 6 + (int)(28.0f * mouth_open_);
            int w = 40 - (int)(12.0f * mouth_open_);
            int r = h / 2;
            if (r > 12) r = 12;
            FillRoundRect(layer, cx - w / 2, cy - h / 2, w, h, r, ink);
            int tw = w / 3;
            int th = h / 3;
            if (tw < 4) tw = 4;
            if (th < 3) th = 3;
            FillRoundRect(layer, cx - tw / 2, cy + h / 2 - th - 2, tw, th, th / 2, c.coral);
        }
    }

    bool HasCheeks() const {
        switch (expression_) {
            case Expression::Happy:
            case Expression::Loving:
            case Expression::Kissy:
            case Expression::Silly:
            case Expression::Winking:
            case Expression::Laughing:
            case Expression::Funny:
            case Expression::Delicious:
                return true;
            default:
                return false;
        }
    }

    void DrawCheeks(lv_layer_t* layer, const FaceColors& c) {
        if (expression_ == Expression::Embarrassed) {
            FillRoundRect(layer, 108 - 17, 150 - 10, 34, 20, 10, c.blush);
            FillRoundRect(layer, 212 - 17, 150 - 10, 34, 20, 10, c.blush);
            return;
        }
        if (!HasCheeks()) return;
        FillRoundRect(layer, 111 - 14, 151 - 8, 28, 17, 8, c.cheek);
        FillRoundRect(layer, 209 - 14, 151 - 8, 28, 17, 8, c.cheek);
    }

    void DrawDrop(lv_layer_t* layer, int x, int y, int s, lv_color_t col) {
        FillCircle(layer, x, y + s / 2, s, col);
        FillTriangle(layer, x - s + 1, y + s / 2, x + s - 1, y + s / 2, x, y - s * 2, col);
    }

    void DrawHeart(lv_layer_t* layer, int cx, int cy, int s, lv_color_t col,
                   lv_color_t glint_col, bool glint) {
        int r = s * 55 / 100;
        int dx = s * 48 / 100;
        int dy = s * 22 / 100;
        FillCircle(layer, cx - dx, cy - dy, r, col);
        FillCircle(layer, cx + dx, cy - dy, r, col);
        FillTriangle(layer, cx - s * 98 / 100, cy, cx + s * 98 / 100, cy,
                     cx, cy + s * 112 / 100, col);
        if (glint) {
            FillCircle(layer, cx - s * 38 / 100, cy - s * 44 / 100, 3, glint_col);
        }
    }

    void DrawEye(lv_layer_t* layer, const FaceColors& c, bool left) {
        if (expression_ == Expression::Cool) return;

        float gh, gv;
        GetGazeOverride(&gh, &gv);
        const int x = (left ? kEyeLx : kEyeRx) + (int)(gh * 7.0f);
        const int y = kEyeY + (int)(breath_ * 2.0f) + (int)(gv * 7.0f);
        const lv_color_t ink = c.ink;
        const bool blink = eye_open_ratio_ <= 0.0f;

        auto pill = [&](int w, int h, int dy) {
            FillRoundRect(layer, x - w / 2, y + dy, w, h, (w < h ? w : h) / 2, ink);
        };
        auto glint = [&](int dx, int dy, lv_color_t col) {
            FillCircle(layer, x + dx, y + dy, 3, col);
        };
        auto blink_slit = [&]() {
            FillRoundRect(layer, x - 16, y - 5, 32, 10, 5, ink);
        };
        auto arc_eye = [&](int r, int width) {
            DrawArc(layer, x, y + r * 32 / 100, r, 202, 338, width, ink, true);
        };

        switch (expression_) {
            case Expression::Happy:
            case Expression::Kissy:
            case Expression::Funny:
            case Expression::Delicious:
                arc_eye(17, 11);
                return;
            case Expression::Laughing:
                arc_eye(19, 12);
                return;
            case Expression::Angry:
                if (left) DrawLine(layer, x - 16, y - 3, x + 16, y + 3, 14, true, ink);
                else      DrawLine(layer, x - 16, y + 3, x + 16, y - 3, 14, true, ink);
                return;
            case Expression::Sad:
            case Expression::Crying:
                if (blink) { blink_slit(); return; }
                if (left) DrawLine(layer, x - 15, y + 3, x + 15, y - 3, 15, true, ink);
                else      DrawLine(layer, x - 15, y - 3, x + 15, y + 3, 15, true, ink);
                return;
            case Expression::Sleepy:
            case Expression::Confident:
            case Expression::Relaxed:
                FillRoundRect(layer, x - 16, y - 3, 33, 13, 6, ink);
                return;
            case Expression::Loving:
                DrawHeart(layer, x, y, 16, c.coral, c.ball, true);
                return;
            case Expression::Shocked:
                FillRoundRect(layer, x - 20, y - 27, 40, 54, 20, ink);
                glint(-7, -12, c.amber);
                return;
            case Expression::Thinking:
                if (blink) { blink_slit(); return; }
                FillRoundRect(layer, x + 2 - 12, y - 33, 25, 50, 12, ink);
                glint(-4, -22, c.amber);
                return;
            case Expression::Surprised:
                if (blink) { blink_slit(); return; }
                FillRoundRect(layer, x - 17, y - 24, 34, 48, 17, ink);
                glint(-6, -10, c.amber);
                return;
            case Expression::Confused:
                if (blink) { blink_slit(); return; }
                if (left) DrawLine(layer, x - 5, y - 13, x + 5, y + 13, 25, true, ink);
                else      DrawLine(layer, x + 1, y - 12, x - 1, y + 12, 24, true, ink);
                glint(-5, -14, c.sky);
                return;
            case Expression::Embarrassed:
                if (blink) { blink_slit(); return; }
                FillRoundRect(layer, x - 13, y - 20, 26, 54, 13, ink);
                glint(-6, -8, c.coral);
                return;
            case Expression::Silly:
                if (left) {
                    arc_eye(17, 11);
                } else {
                    if (blink) {
                        blink_slit();
                    } else {
                        pill(26, 54, -27);
                        glint(-6, -15, c.coral);
                    }
                }
                return;
            case Expression::Winking:
                if (left) {
                    pill(26, 54, -27);
                    glint(-6, -15, c.coral);
                } else {
                    arc_eye(17, 11);
                }
                return;
            default: {
                if (blink) { blink_slit(); return; }
                pill(26, 54, -27);
                return;
            }
        }
    }

    void DrawOverlay(lv_layer_t* layer, const FaceColors& c) {
        if (expression_ == Expression::Sad) {
            DrawDrop(layer, 118, 144, 4, c.sky);
        }
        if (overlay_.tear) {
            DrawDrop(layer, 116, 142, 5, c.sky);
            DrawDrop(layer, 204, 142, 5, c.sky);
        }
        if (overlay_.heart_eyes) {
            DrawHeart(layer, 218, 78, 9, c.coral, c.coral, false);
        }
        if (overlay_.kiss_heart) {
            DrawHeart(layer, 196, 148, 8, c.coral, c.coral, false);
        }
        if (overlay_.cool_glasses) {
            FillRoundRect(layer, 96, 94, 54, 34, 17, c.ink);
            FillRoundRect(layer, 170, 94, 54, 34, 17, c.ink);
            FillRoundRect(layer, 150, 105, 20, 8, 4, c.ink);
            DrawLine(layer, 108, 110, 120, 101, 3, true, c.sky);
            DrawLine(layer, 182, 110, 194, 101, 3, true, c.sky);
        }
        if (overlay_.excl_mark) {
            FillRoundRect(layer, 272, 44, 7, 21, 3, c.amber);
            FillCircle(layer, 275, 75, 4, c.amber);
        }
        if (overlay_.think_bubble) {
            for (int i = 0; i < 3; i++) {
                FillCircle(layer, 262 + i * 13, 54, 4, c.amber);
            }
        }
        if (overlay_.star_burst) {
            DrawLine(layer, 278, 44, 278, 62, 3, true, c.amber);
            DrawLine(layer, 269, 53, 287, 53, 3, true, c.amber);
        }
        if (overlay_.drool) {
            DrawDrop(layer, 178, 178, 4, c.sky);
        }
        if (overlay_.laugh_lines || expression_ == Expression::Laughing ||
            expression_ == Expression::Funny) {
            DrawLine(layer, 54, 100, 41, 92, 3, true, c.coral);
            DrawLine(layer, 51, 114, 38, 111, 3, true, c.coral);
            DrawLine(layer, 266, 100, 279, 92, 3, true, c.coral);
            DrawLine(layer, 269, 114, 282, 111, 3, true, c.coral);
        }
        if (overlay_.question_mark) {
            DrawArc(layer, 272, 53, 9, 198, 342, 3, c.sky, true);
            DrawLine(layer, 272, 62, 272, 66, 3, true, c.sky);
            FillCircle(layer, 272, 74, 3, c.sky);
        }
        if (overlay_.zzz) {
            auto draw_z = [&](int zx, int zy, int s) {
                DrawLine(layer, zx, zy, zx + s, zy, 3, true, c.lavender);
                DrawLine(layer, zx + s, zy, zx, zy + s * 82 / 100, 3, true, c.lavender);
                DrawLine(layer, zx, zy + s * 82 / 100, zx + s, zy + s * 82 / 100, 3, true, c.lavender);
            };
            draw_z(254, 56, 14);
            draw_z(271, 42, 11);
            draw_z(285, 31, 9);
        }
        if (expression_ == Expression::Angry) {
            DrawLine(layer, 213, 65, 213, 71, 3, true, c.coral);
            DrawLine(layer, 213, 81, 213, 87, 3, true, c.coral);
            DrawLine(layer, 202, 76, 208, 76, 3, true, c.coral);
            DrawLine(layer, 218, 76, 224, 76, 3, true, c.coral);
        }
        if (expression_ == Expression::Relaxed) {
            DrawArc(layer, 259, 58, 9, 200, 340, 3, c.sky, true);
            DrawArc(layer, 264, 71, 9, 200, 340, 3, c.sky, true);
        }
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
    }

    lv_obj_t* canvas_ = nullptr;
    uint8_t* buf_ = nullptr;
    lv_timer_t* timer_ = nullptr;
    int w_ = 320, h_ = 240;

    Expression expression_ = Expression::Neutral;
    Overlay overlay_;

    uint32_t tick_count_ = 0;
    uint32_t next_blink_ms_ = 0;
    uint32_t last_saccade_ms_ = 0;
    uint32_t speaking_until_ms_ = 0;
    bool eye_closed_ = false;
    float eye_open_ratio_ = 1.0f;
    float mouth_open_ = 0.0f;
    float breath_ = 0.0f;
    float gaze_h_ = 0.0f;
    float gaze_v_ = 0.0f;

    float breath_amp_ = 3.0f;
    uint32_t breath_period_steps_ = 100;
    bool breath_paused_ = false;
};

static Expression MapEmotion(const char* e) {
    if (!e) return Expression::Neutral;
    if (!strcmp(e, "neutral"))     return Expression::Neutral;
    if (!strcmp(e, "happy"))       return Expression::Happy;
    if (!strcmp(e, "laughing"))    return Expression::Laughing;
    if (!strcmp(e, "funny"))       return Expression::Funny;
    if (!strcmp(e, "sad"))         return Expression::Sad;
    if (!strcmp(e, "crying"))      return Expression::Crying;
    if (!strcmp(e, "angry"))       return Expression::Angry;
    if (!strcmp(e, "loving"))      return Expression::Loving;
    if (!strcmp(e, "embarrassed")) return Expression::Embarrassed;
    if (!strcmp(e, "surprised"))   return Expression::Surprised;
    if (!strcmp(e, "shocked"))     return Expression::Shocked;
    if (!strcmp(e, "thinking"))    return Expression::Thinking;
    if (!strcmp(e, "winking"))     return Expression::Winking;
    if (!strcmp(e, "cool"))        return Expression::Cool;
    if (!strcmp(e, "relaxed"))     return Expression::Relaxed;
    if (!strcmp(e, "delicious"))   return Expression::Delicious;
    if (!strcmp(e, "kissy"))       return Expression::Kissy;
    if (!strcmp(e, "confident"))   return Expression::Confident;
    if (!strcmp(e, "sleepy"))      return Expression::Sleepy;
    if (!strcmp(e, "silly"))       return Expression::Silly;
    if (!strcmp(e, "confused"))    return Expression::Confused;
    return Expression::Neutral;
}

static Overlay OverlayFor(const char* e) {
    Overlay o;
    if (!e) return o;
    if (!strcmp(e, "crying"))      o.tear = true;
    if (!strcmp(e, "loving"))      o.heart_eyes = true;
    if (!strcmp(e, "kissy"))       o.kiss_heart = true;
    if (!strcmp(e, "embarrassed")) o.cheek_blush = true;
    if (!strcmp(e, "cool"))        o.cool_glasses = true;
    if (!strcmp(e, "shocked"))     o.excl_mark = true;
    if (!strcmp(e, "thinking"))    o.think_bubble = true;
    if (!strcmp(e, "surprised"))   o.star_burst = true;
    // silly: no overlay
    if (!strcmp(e, "delicious"))   o.drool = true;
    if (!strcmp(e, "confused"))    o.question_mark = true;
    if (!strcmp(e, "sleepy"))      o.zzz = true;
    return o;
}

}  // namespace shizhou_avatar

class M5StackAvatarDisplay : public SpiLcdDisplay {
public:
    M5StackAvatarDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                          int width, int height, int offset_x, int offset_y,
                          bool mirror_x, bool mirror_y, bool swap_xy)
        : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y, mirror_x, mirror_y, swap_xy),
          canvas_w_(width), canvas_h_(height) {
        esp_timer_create_args_t args = {};
        args.callback = &M5StackAvatarDisplay::InitTimerCallback;
        args.arg = this;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "avatar_init";
        args.skip_unhandled_events = true;
        esp_timer_create(&args, &avatar_init_timer_);
        esp_timer_start_periodic(avatar_init_timer_, 500000);

        esp_timer_create_args_t idle_args = {};
        idle_args.callback = &M5StackAvatarDisplay::IdleTimerCallback;
        idle_args.arg = this;
        idle_args.dispatch_method = ESP_TIMER_TASK;
        idle_args.name = "avatar_idle";
        idle_args.skip_unhandled_events = true;
        esp_timer_create(&idle_args, &idle_timer_);
    }

    void SetServo(StackChanServo* s) { servo_ = s; }
    void SetLedUpdater(std::function<void(const char*)> fn) { led_updater_ = std::move(fn); }
    void SetNotifyUpdater(std::function<void(bool)> fn) { notify_updater_ = std::move(fn); }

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

    void SetNotifyBadge(bool on) override {
        SpiLcdDisplay::SetNotifyBadge(on);
        DisplayLockGuard lock(this);
        notify_badge_ = on;
        RefreshBarsLocked();
        if (notify_updater_) notify_updater_(on);
    }
    void OnPetted() {
        if (!avatar_.IsReady()) return;
        DisplayLockGuard lock(this);
        avatar_.SetExpression(shizhou_avatar::Expression::Loving);
        shizhou_avatar::Overlay o;
        o.heart_eyes = true;
        o.cheek_blush = true;
        avatar_.SetOverlay(o);
        SetActiveLocked(true);
        BumpIdleTimerLocked();
        if (servo_) servo_->Tilt();
    }

    void SetEmotion(const char* emotion) override {
        SpiLcdDisplay::SetEmotion(emotion);
        DisplayLockGuard lock(this);
        HideEmojiBoxLocked();
        if (!avatar_.IsReady()) return;
        if (radio_mode_) return;  // 电台模式独占表情，停止时由 StopRadio 恢复
        avatar_.SetExpression(shizhou_avatar::MapEmotion(emotion));
        avatar_.SetOverlay(shizhou_avatar::OverlayFor(emotion));
        if (emotion && strcmp(emotion, "sleepy") == 0) {
            SetActiveLocked(false);
            if (servo_) servo_->PauseScan();
        }
        if (servo_ && emotion && !servo_->IsAnimating()) {
            if (servo_->IsPoseHeld()) {
                // A held pose was requested on purpose; an ambient gesture would pitch
                // the head straight back off it.
                ESP_LOGI(TAG, "Emotion gesture for '%s' skipped: pose held", emotion);
            } else if (!strcmp(emotion, "happy") || !strcmp(emotion, "loving") ||
                       !strcmp(emotion, "laughing") || !strcmp(emotion, "confident") ||
                       !strcmp(emotion, "winking") || !strcmp(emotion, "delicious")) {
                servo_->Nod();
            } else if (!strcmp(emotion, "sad") || !strcmp(emotion, "confused") ||
                       !strcmp(emotion, "angry") || !strcmp(emotion, "shocked")) {
                servo_->Shake();
            }
        }
        // 情绪灯联动
        if (led_updater_) led_updater_(emotion);
    }

    void SetPreviewImage(std::unique_ptr<LvglImage> image) override {
        SpiLcdDisplay::SetPreviewImage(std::move(image));
        DisplayLockGuard lock(this);
        HideEmojiBoxLocked();
    }

    void SetChatMessage(const char* role, const char* content) override {
        SpiLcdDisplay::SetChatMessage(role, content);
        DisplayLockGuard lock(this);
        if (!avatar_.IsReady()) return;
        bool meaningful = role && content && content[0] != '\0'
            && (strcmp(role, "user") == 0 || strcmp(role, "assistant") == 0);
        if (meaningful) {
            SetActiveLocked(true);
            BumpIdleTimerLocked();
        }
        if (role && content && content[0] != '\0' && strcmp(role, "assistant") == 0) {
            size_t n = strlen(content);
            uint32_t ms = (uint32_t)(n * 120);
            if (ms < 800) ms = 800;
            if (ms > 15000) ms = 15000;
            avatar_.StartSpeaking(ms);
        } else if (role && (strcmp(role, "user") == 0 || strcmp(role, "system") == 0)) {
            avatar_.StopSpeaking();
        }
    }

    void SetStatus(const char* status) override {
        SpiLcdDisplay::SetStatus(status);
        if (!status || !avatar_.IsReady()) return;
        DisplayLockGuard lock(this);
        bool is_active = (strstr(status, "聆听")
                       || strstr(status, "说话")
                       || strstr(status, "思考")
                       || strstr(status, "连接")
                       || strstr(status, "Listening")
                       || strstr(status, "Speaking")
                       || strstr(status, "Thinking")
                       || strstr(status, "Connecting"));
        if (is_active) {
            SetActiveLocked(true);
            BumpIdleTimerLocked();
        }
    }

private:
    shizhou_avatar::LvglAvatar avatar_;
    StackChanServo* servo_ = nullptr;
    std::function<void(const char*)> led_updater_;
    std::function<void(bool)> notify_updater_;
    esp_timer_handle_t avatar_init_timer_ = nullptr;
    esp_timer_handle_t idle_timer_ = nullptr;
    bool active_mode_ = false;
    bool notify_badge_ = false;
    bool radio_mode_ = false;
    int canvas_w_ = 320;
    int canvas_h_ = 240;
    static constexpr uint64_t IDLE_TIMEOUT_US = 8 * 1000 * 1000;

    void HideEmojiBoxLocked() {
        if (avatar_.IsReady() && emoji_box_) {
            lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    void SetActiveLocked(bool active) {
        if (active == active_mode_) return;
        active_mode_ = active;
        RefreshBarsLocked();
    }

    void RefreshBarsLocked() {
        if (top_bar_) {
            if (active_mode_) {
                lv_obj_remove_flag(top_bar_, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(top_bar_, LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (status_bar_) {
            if (active_mode_ || notify_badge_) {
                lv_obj_remove_flag(status_bar_, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(status_bar_, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    void BumpIdleTimerLocked() {
        if (!idle_timer_) return;
        esp_timer_stop(idle_timer_);
        esp_timer_start_once(idle_timer_, IDLE_TIMEOUT_US);
    }

    static void IdleTimerCallback(void* arg) {
        auto self = static_cast<M5StackAvatarDisplay*>(arg);
        DisplayLockGuard lock(self);
        if (self->radio_mode_) {
            self->BumpIdleTimerLocked();
            return;
        }
        self->SetActiveLocked(false);
        // face_tracker 由 SetStatus 跟设备状态联动控制，这里只管 UI 顶栏隐藏
    }

    static void InitTimerCallback(void* arg) {
        auto self = static_cast<M5StackAvatarDisplay*>(arg);
        self->TryInitAvatar();
    }

    void TryInitAvatar() {
        DisplayLockGuard lock(this);
        if (avatar_.IsReady()) return;
        lv_obj_t* screen = lv_screen_active();
        if (screen == nullptr) return;
        if (container_ == nullptr) return;

        bool ok = avatar_.Init(screen, canvas_w_, canvas_h_);
        if (!ok) return;

        lv_obj_set_style_bg_opa(container_, LV_OPA_TRANSP, 0);
        if (content_) lv_obj_set_style_bg_opa(content_, LV_OPA_TRANSP, 0);
        if (emoji_box_) {
            lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        }
        RefreshBarsLocked();

        if (avatar_init_timer_) {
            esp_timer_stop(avatar_init_timer_);
            esp_timer_delete(avatar_init_timer_);
            avatar_init_timer_ = nullptr;
        }
    }
};

class Pmic : public Axp2101 {
public:
    // Power Init
    Pmic(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : Axp2101(i2c_bus, addr) {
        uint8_t data = ReadReg(0x90);
        data |= 0b10110100;
        WriteReg(0x90, data);
        WriteReg(0x99, (0b11110 - 5));
        WriteReg(0x97, (0b11110 - 2));
        WriteReg(0x69, 0b00110101);
        WriteReg(0x30, 0b111111);
        WriteReg(0x90, 0xBF);
        WriteReg(0x94, 33 - 5);
        WriteReg(0x95, 33 - 5);
    }

    bool Probe() {
        uint8_t value;
        return ReadRegs(0x01, &value, 1) == ESP_OK;
    }

    bool TryGetBatteryStatus(int &level, bool &charging, bool &discharging) {
        uint8_t status;
        uint8_t soc;
        if (ReadRegs(0x01, &status, 1) != ESP_OK) return false;
        if (ReadRegs(0xA4, &soc, 1) != ESP_OK) return false;
        const int direction = (status & 0b01100000) >> 5;
        charging = (direction == 1);
        discharging = (direction == 2);
        level = soc;
        return true;
    }

    void SetBrightness(uint8_t brightness) {
        brightness = ((brightness + 641) >> 5);
        WriteReg(0x99, brightness);
    }
};

class CustomBacklight : public Backlight {
public:
    CustomBacklight(Pmic *pmic) : pmic_(pmic) {}

    void SetBrightnessImpl(uint8_t brightness) override {
        pmic_->SetBrightness(target_brightness_);
        brightness_ = target_brightness_;
    }

private:
    Pmic *pmic_;
};

class Aw9523 : public I2cDevice {
public:
    // Exanpd IO Init
    Aw9523(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : I2cDevice(i2c_bus, addr) {
        WriteReg(0x02, 0b00000111);  // P0
        WriteReg(0x03, 0b10001111);  // P1
        WriteReg(0x04, 0b00011000);  // CONFIG_P0
        WriteReg(0x05, 0b00001100);  // CONFIG_P1
        WriteReg(0x11, 0b00010000);  // GCR P0 port is Push-Pull mode.
        WriteReg(0x12, 0b11111111);  // LEDMODE_P0
        WriteReg(0x13, 0b11111111);  // LEDMODE_P1
    }

    void ResetAw88298() {
        ESP_LOGI(TAG, "Reset AW88298");
        WriteReg(0x02, 0b00000011);
        vTaskDelay(pdMS_TO_TICKS(10));
        WriteReg(0x02, 0b00000111);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    void ResetIli9342() {
        ESP_LOGI(TAG, "Reset IlI9342");
        WriteReg(0x03, 0b10000001);
        vTaskDelay(pdMS_TO_TICKS(20));
        WriteReg(0x03, 0b10000011);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
};

class Ft6336 : public I2cDevice {
public:
    struct TouchPoint_t {
        int num = 0;
        int x = -1;
        int y = -1;
    };
    
    Ft6336(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : I2cDevice(i2c_bus, addr) {
        uint8_t chip_id = ReadReg(0xA3);
        ESP_LOGI(TAG, "Get chip ID: 0x%02X", chip_id);
        read_buffer_ = new uint8_t[6];
    }

    ~Ft6336() {
        delete[] read_buffer_;
    }

    void UpdateTouchPoint() {
        esp_err_t err = ReadRegs(0x02, read_buffer_, 6);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "FT6336 read failed: 0x%x", err);
            return;
        }
        tp_.num = read_buffer_[0] & 0x0F;
        tp_.x = ((read_buffer_[1] & 0x0F) << 8) | read_buffer_[2];
        tp_.y = ((read_buffer_[3] & 0x0F) << 8) | read_buffer_[4];
    }

    inline const TouchPoint_t& GetTouchPoint() {
        return tp_;
    }

private:
    uint8_t* read_buffer_ = nullptr;
    TouchPoint_t tp_;
};

class CallbackLed : public Led {
public:
    void OnStateChanged() override {
        if (cb_) cb_();
    }
    std::function<void()> cb_;
};

class M5StackCoreS3Board : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Pmic* pmic_ = nullptr;
    Aw9523* aw9523_;
    Ft6336* ft6336_;
    LcdDisplay* display_;
    EspVideo* camera_ = nullptr;
    StackChanServo servo_;
    esp_timer_handle_t touchpad_timer_;
    esp_timer_handle_t batt_timer_ = nullptr;
    PowerSaveTimer* power_save_timer_;
    bool py32_found_ = false;
    // ---- PY32 持久 I2C 设备句柄（控 LED + 其他扩展）----
    i2c_master_dev_handle_t py32_dev_ = nullptr;
    bool led_manual_ = false;
    bool led_notify_ = false;
    bool asleep_ = false;
    std::string last_emotion_;
    uint8_t manual_r_ = 0, manual_g_ = 0, manual_b_ = 0;
    esp_timer_handle_t led_breath_timer_ = nullptr;
    uint32_t breath_step_ = 0;
    std::mutex led_frame_mutex_;
    CallbackLed ring_led_;
    // ---- BMI270 (IMU) ----
    i2c_master_dev_handle_t bmi_i2c_dev_ = nullptr;
    struct bmi2_dev bmi_dev_storage_ = {};
    bmi270_handle_t bmi_handle_ = nullptr;
    TaskHandle_t motion_task_ = nullptr;
    int64_t last_motion_trigger_us_ = 0;
    // ---- 早安 cron ----
    TaskHandle_t morning_task_ = nullptr;
    int last_greeting_day_ = -1;  // 上次触发的日期（tm_yday），跨日 reset
    // ---- SI12T 3 区触摸 ----
    i2c_master_bus_handle_t si12t_bus_ = nullptr;
    i2c_master_dev_handle_t si12t_dev_ = nullptr;
    TaskHandle_t si12t_task_ = nullptr;
    uint8_t si12t_last_state_ = 0;
    bool servo_ok_ = false;
    bool low_batt_warned_ = false;
    std::unique_ptr<RadioStreamReceiver> radio_receiver_;
    std::unique_ptr<RadioBroadcast> radio_broadcast_;
    int pending_radio_channel_ = -1;
    bool radio_active_ = false;

    void InitializeBmi270() {
        // BMI270 实际在 0x69（不是 SDK 默认的 0x68），自己用 IDF i2c API + 底层 bmi270_init 绕过硬编码
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = 0x69,
            .scl_speed_hz = 400000,
        };
        if (i2c_master_bus_add_device(i2c_bus_, &dev_cfg, &bmi_i2c_dev_) != ESP_OK) {
            ESP_LOGW(TAG, "BMI270: add i2c device failed");
            return;
        }

        // 自己构造 bmi2_dev：用我们的 i2c_master_dev_handle 作为 intf_ptr，read/write 走 0x69
        bmi_dev_storage_.intf = BMI2_I2C_INTF;
        bmi_dev_storage_.intf_ptr = bmi_i2c_dev_;
        bmi_dev_storage_.read = Bmi270I2cRead;
        bmi_dev_storage_.write = Bmi270I2cWrite;
        bmi_dev_storage_.delay_us = Bmi270DelayUs;
        bmi_dev_storage_.read_write_len = 256;
        bmi_dev_storage_.config_file_ptr = bmi270_config_file;
        bmi_dev_storage_.dummy_byte = 0;

        int8_t rslt = bmi270_init(&bmi_dev_storage_);
        if (rslt != BMI2_OK) {
            ESP_LOGW(TAG, "bmi270_init failed: %d", rslt);
            return;
        }
        ESP_LOGI(TAG, "BMI270 initialized (custom driver @ 0x69, chip_id=0x%02X)", bmi_dev_storage_.chip_id);

        bmi_handle_ = &bmi_dev_storage_;

        const uint8_t sens_list[] = {BMI2_ACCEL};
        rslt = bmi270_sensor_enable(sens_list, 1, bmi_handle_);
        if (rslt != BMI2_OK) {
            ESP_LOGW(TAG, "bmi270_sensor_enable failed: %d", rslt);
            bmi_handle_ = nullptr;
            return;
        }
        ESP_LOGI(TAG, "BMI270 accel enabled");

        xTaskCreatePinnedToCore(MotionTaskFunc, "motion", 4096, this, 1, &motion_task_, 1);
    }

    static void MotionTaskFunc(void* arg) {
        static_cast<M5StackCoreS3Board*>(arg)->MotionLoop();
        vTaskDelete(nullptr);
    }

    void MotionLoop() {
        // 算法：每 100ms 读一次 accel，magnitude 偏离 1g 算"动"
        //   - 1 秒内出现 ≥3 次"动"尖峰 → 摇晃
        //   - 连续 ≥5 个样本（500ms）持续偏离 → 抱起
        //   - 触发后 disarm，必须连续静止 1 秒（10 个样本）才 re-arm
        const float MOTION_THRESHOLD = 0.3f;       // delta 或 mag 偏离 1g 超过此值算"动"
        const int SHAKE_PEAKS_TO_TRIGGER = 2;      // 1 秒内 2 个尖峰算摇晃
        const int64_t SHAKE_WINDOW_US = 1000 * 1000;
        const int LIFT_SAMPLES_TO_TRIGGER = 5;
        const int STILL_SAMPLES_TO_REARM = 50;     // 5 秒静止才允许下次触发
        const int64_t GLOBAL_COOLDOWN_US = 5 * 60 * 1000 * 1000LL;  // 触发后 5 分钟全局冷却

        int lift_count = 0;
        int still_count = 0;
        bool armed = true;
        int64_t shake_peak_times[8] = {0};
        int shake_idx = 0;
        int log_counter = 0;
        float last_ax = 0, last_ay = 0, last_az = 0;
        bool last_valid = false;

        while (true) {
            vTaskDelay(pdMS_TO_TICKS(100));
            if (!bmi_handle_) continue;

            struct bmi2_sens_data accel;
            int8_t rd = bmi2_get_sensor_data(&accel, bmi_handle_);
            if (rd != BMI2_OK) {
                if (++log_counter >= 10) {
                    log_counter = 0;
                    ESP_LOGW(TAG, "motion: bmi2_get_sensor_data err=%d", rd);
                }
                continue;
            }

            // BMI270 SDK 默认 ±8g 量程，int16 raw，1g ≈ 4096
            float ax = (float)accel.acc.x / 4096.0f;
            float ay = (float)accel.acc.y / 4096.0f;
            float az = (float)accel.acc.z / 4096.0f;
            float mag = sqrtf(ax * ax + ay * ay + az * az);

            // 用"轴变化率"检测动作（旋转/摇晃只改变各轴分量但不改变 mag）
            float delta = 0.0f;
            if (last_valid) {
                float dx = ax - last_ax;
                float dy = ay - last_ay;
                float dz = az - last_az;
                delta = sqrtf(dx * dx + dy * dy + dz * dz);
            }
            last_ax = ax; last_ay = ay; last_az = az; last_valid = true;

            // 动 = 轴变化大 OR magnitude 偏离 1g 大
            bool moving = (delta > MOTION_THRESHOLD) || (fabsf(mag - 1.0f) > MOTION_THRESHOLD);
            int64_t now = esp_timer_get_time();
            (void)log_counter;  // 诊断 log 已禁用

            if (!moving) {
                still_count++;
                if (still_count >= STILL_SAMPLES_TO_REARM) armed = true;
                lift_count = 0;
                for (int i = 0; i < 8; i++) shake_peak_times[i] = 0;
                continue;
            }

            still_count = 0;
            if (!armed) continue;  // 已触发过，等静止 re-arm
            // 全局冷却：上次触发后 5 分钟内任何情况都不再触发
            if (last_motion_trigger_us_ != 0 && (now - last_motion_trigger_us_) < GLOBAL_COOLDOWN_US) continue;

            // 摇晃检测：1 秒内累计 ≥3 个尖峰
            shake_peak_times[shake_idx % 8] = now;
            shake_idx++;
            int peak_count = 0;
            for (int i = 0; i < 8; i++) {
                if (shake_peak_times[i] > 0 &&
                    (now - shake_peak_times[i]) < SHAKE_WINDOW_US) {
                    peak_count++;
                }
            }
            if (peak_count >= SHAKE_PEAKS_TO_TRIGGER) {
                armed = false;
                lift_count = 0;
                last_motion_trigger_us_ = now;
                for (int i = 0; i < 8; i++) shake_peak_times[i] = 0;
                SendUserMessage(PickRandom(ShakePool()));
                continue;
            }

            // 抱起检测：连续 ≥5 个样本持续偏离
            lift_count++;
            if (lift_count >= LIFT_SAMPLES_TO_TRIGGER) {
                armed = false;
                lift_count = 0;
                last_motion_trigger_us_ = now;
                SendUserMessage(PickRandom(LiftPool()));
            }
        }
    }

    void InitializeMorningGreeting() {
        // 设置北京时间时区——SNTP 启动延后到 task 内（等 WiFi/lwip 起来）
        setenv("TZ", "CST-8", 1);
        tzset();
        xTaskCreatePinnedToCore(MorningTaskFunc, "morning", 3072, this, 1, &morning_task_, 1);
    }

    static void MorningTaskFunc(void* arg) {
        static_cast<M5StackCoreS3Board*>(arg)->MorningLoop();
        vTaskDelete(nullptr);
    }

    void MorningLoop() {
        // 工作日早 7:50（容差 7:50-7:55）触发一次"早安+天气"

        // 等 WiFi/lwip 起来再启动 SNTP（构造函数早期 init SNTP 会导致 tcpip mbox assert）
        vTaskDelay(pdMS_TO_TICKS(20000));
        if (!esp_sntp_enabled()) {
            esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
            esp_sntp_setservername(0, "ntp.aliyun.com");
            esp_sntp_setservername(1, "ntp.tencent.com");
            esp_sntp_init();
            ESP_LOGI(TAG, "SNTP started (delayed)");
        }

        while (true) {
            vTaskDelay(pdMS_TO_TICKS(60000));  // 每分钟检查一次

            time_t now;
            struct tm tm_now;
            time(&now);
            localtime_r(&now, &tm_now);

            // NTP 还没同步成功（默认年是 1970）— 跳过
            if (tm_now.tm_year + 1900 < 2025) continue;

            int wday = tm_now.tm_wday;  // 0=周日, 1=周一, ..., 6=周六
            if (wday < 1 || wday > 5) continue;  // 只在工作日

            if (tm_now.tm_hour != 7) continue;
            if (tm_now.tm_min < 50 || tm_now.tm_min > 55) continue;

            if (last_greeting_day_ == tm_now.tm_yday) continue;  // 今天已触发过
            last_greeting_day_ = tm_now.tm_yday;

            ESP_LOGI(TAG, "Morning greeting trigger at %02d:%02d wday=%d",
                     tm_now.tm_hour, tm_now.tm_min, wday);
            SendUserMessage("（早安场景：工作日早上到了，用温暖的语气问候主人，用 get_weather 查今天天气提醒穿什么，祝主人今天顺利。）");
        }
    }

    // ---- PY32 IO Expander 控 WS2812 RGB LED ×12 ----
    // 协议（来自 M5Stack/StackChan-BSP）:
    //   REG_LED_CFG  (0x24): 低6位=LED数量, bit6=1 触发刷新
    //   REG_LED_RAM  (0x30+): 颜色数据起点，每颗 LED 2 字节 RGB565 little-endian

    void InitializePy32LedDevice() {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = 0x6F,
            .scl_speed_hz = 100000,
        };
        if (i2c_master_bus_add_device(i2c_bus_, &dev_cfg, &py32_dev_) != ESP_OK) {
            ESP_LOGW(TAG, "PY32 LED: add device failed");
            py32_dev_ = nullptr;
            return;
        }
        // 设 LED 数量 = 12
        uint8_t cmd[2] = {0x24, 12};
        i2c_master_transmit(py32_dev_, cmd, 2, 200);
        uint16_t off[12] = {};
        Py32SetLedFrame(off, 12);
        ESP_LOGI(TAG, "PY32 LED ready (12 LEDs, off)");
    }

    bool Py32WriteRegBlock(uint8_t reg, const uint8_t* data, size_t len) {
        if (!py32_dev_) return false;
        static uint8_t buf[80];
        if (len + 1 > sizeof(buf)) return false;
        buf[0] = reg;
        memcpy(buf + 1, data, len);
        return i2c_master_transmit(py32_dev_, buf, len + 1, 200) == ESP_OK;
    }

    bool Py32SetLedFrame(const uint16_t* rgb565_colors, size_t count) {
        if (!py32_dev_) return false;
        std::lock_guard<std::mutex> lock(led_frame_mutex_);
        if (count > 12) count = 12;
        uint8_t data[24];
        for (size_t i = 0; i < count; i++) {
            data[i * 2]     = rgb565_colors[i] & 0xFF;
            data[i * 2 + 1] = (rgb565_colors[i] >> 8) & 0xFF;
        }
        bool ok1 = Py32WriteRegBlock(0x30, data, count * 2);
        uint8_t refresh = (uint8_t)(count | 0x40);
        bool ok2 = Py32WriteRegBlock(0x24, &refresh, 1);
        return ok1 && ok2;
    }

    static uint16_t Rgb888To565(uint8_t r, uint8_t g, uint8_t b) {
        return ((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3);
    }

    void ApplyLedColor(uint8_t r, uint8_t g, uint8_t b) {
        uint16_t color = Rgb888To565(r, g, b);
        uint16_t colors[12];
        for (int i = 0; i < 12; i++) colors[i] = color;
        Py32SetLedFrame(colors, 12);
    }

    // 只对"有含义"的情绪返回 true；neutral / 未知情绪交给状态色兜底
    static bool EmotionToRgb(const char* emotion, uint8_t& r, uint8_t& g, uint8_t& b) {
        if (emotion == nullptr || emotion[0] == '\0') return false;
        if (!strcmp(emotion, "happy") || !strcmp(emotion, "laughing") || !strcmp(emotion, "funny")) { r=255; g=180; b=0; }
        else if (!strcmp(emotion, "loving") || !strcmp(emotion, "kissy")) { r=255; g=0; b=100; }
        else if (!strcmp(emotion, "sad") || !strcmp(emotion, "crying")) { r=0; g=50; b=255; }
        else if (!strcmp(emotion, "angry")) { r=255; g=0; b=0; }
        else if (!strcmp(emotion, "surprised") || !strcmp(emotion, "shocked")) { r=200; g=0; b=255; }
        else if (!strcmp(emotion, "thinking") || !strcmp(emotion, "confused")) { r=0; g=100; b=255; }
        else if (!strcmp(emotion, "winking")) { r=255; g=120; b=0; }
        else if (!strcmp(emotion, "cool")) { r=0; g=180; b=255; }
        else if (!strcmp(emotion, "relaxed")) { r=180; g=255; b=100; }
        else if (!strcmp(emotion, "delicious")) { r=255; g=80; b=0; }
        else if (!strcmp(emotion, "confident")) { r=255; g=200; b=0; }
        else if (!strcmp(emotion, "sleepy")) { r=10; g=5; b=30; }
        else if (!strcmp(emotion, "embarrassed")) { r=255; g=80; b=120; }
        else if (!strcmp(emotion, "silly")) { r=100; g=255; b=0; }
        else return false;
        return true;
    }

    // LED 优先级：手动 MCP 色 > 通知琥珀(呼吸) > 情绪色 > 状态色(听=蓝/说=绿/连接=暗蓝) > 待机熄灭
    void RefreshLeds() {
        MaybeStartPendingRadio();
        if (!py32_dev_) return;
        if (asleep_) {
            // 睡眠中灯环保持熄灭：睡眠入口会 SetEmotion("sleepy")，若不拦截，
            // /alert/clear 等任何 RefreshLeds 触发都会把 sleepy 情绪色 (10,5,30) 点亮
            uint16_t off[12] = {};
            Py32SetLedFrame(off, 12);
            return;
        }
        if (led_manual_) {
            ApplyLedColor(manual_r_, manual_g_, manual_b_);
            return;
        }
        if (led_notify_) return;  // 呼吸定时器负责写帧
        uint8_t r, g, b;
        if (EmotionToRgb(last_emotion_.c_str(), r, g, b)) {
            ApplyLedColor(r, g, b);
            return;
        }
        switch (Application::GetInstance().GetDeviceState()) {
            case kDeviceStateListening:  ApplyLedColor(0, 110, 255); break;  // 蓝
            case kDeviceStateSpeaking:   ApplyLedColor(0, 170, 70);  break;  // 绿
            case kDeviceStateConnecting: ApplyLedColor(0, 50, 140);  break;  // 暗蓝
            // 待机熄灭：橙色系只留给通知琥珀，避免静态暖橙被误读成"有提示挂着"
            default:                     ApplyLedColor(0, 0, 0);    break;
        }
    }

    void UpdateLedsFromEmotion(const char* emotion) {
        if (!py32_dev_) return;
        last_emotion_ = emotion ? emotion : "";
        RefreshLeds();
    }

    void BreathStep() {
        if (!led_notify_ || py32_dev_ == nullptr) {
            if (led_breath_timer_ != nullptr) esp_timer_stop(led_breath_timer_);
            return;
        }
        // 三角波 35%→100%→35%，30 步上行 + 30 步下行，50 ms 一步 ≈ 3 s 周期
        constexpr uint32_t kHalf = 30;
        uint32_t phase = breath_step_ % (kHalf * 2);
        uint32_t level = phase < kHalf ? phase : (kHalf * 2 - phase);
        uint32_t pct = 35 + level * 65 / kHalf;
        ApplyLedColor((uint8_t)(180 * pct / 100), (uint8_t)(105 * pct / 100),
                      (uint8_t)(30 * pct / 100));
        breath_step_++;
    }

    void StartNotifyLed() {
        led_notify_ = true;
        if (led_manual_) return;  // 手动色优先，只记录通知状态，不覆盖呼吸
        if (led_breath_timer_ == nullptr) {
            esp_timer_create_args_t args = {};
            args.callback = [](void* arg) { static_cast<M5StackCoreS3Board*>(arg)->BreathStep(); };
            args.arg = this;
            args.dispatch_method = ESP_TIMER_TASK;
            args.name = "led_breath";
            args.skip_unhandled_events = true;
            esp_timer_create(&args, &led_breath_timer_);
        }
        if (led_breath_timer_ == nullptr) return;
        breath_step_ = 0;
        esp_timer_stop(led_breath_timer_);
        BreathStep();
        esp_timer_start_periodic(led_breath_timer_, 50 * 1000);
        ESP_LOGI(TAG, "LED notify: amber breathing");
    }

    void StopNotifyLed() {
        led_notify_ = false;
        if (led_breath_timer_ != nullptr) esp_timer_stop(led_breath_timer_);
        RefreshLeds();
    }

    // ---- SI12T 3 区触摸（在主 I2C 总线 0x68 上）----
    void InitializeSi12T() {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = 0x68,
            .scl_speed_hz = 100000,
        };
        if (i2c_master_bus_add_device(i2c_bus_, &dev_cfg, &si12t_dev_) != ESP_OK) {
            ESP_LOGW(TAG, "SI12T: add device failed");
            si12t_dev_ = nullptr;
            return;
        }
        // 初始化序列（来自 M5Stack StackChan-BSP src/drivers/Si12T/Si12T.cpp begin()）
        Si12tWriteReg(0x0A, 0x00);  // REF_RST1
        Si12tWriteReg(0x0C, 0x00);  // CH_HOLD1
        Si12tWriteReg(0x0E, 0x00);  // CAL_HOLD1
        Si12tWriteReg(0x0B, 0x00);  // REF_RST2
        Si12tWriteReg(0x0D, 0x00);  // CH_HOLD2
        Si12tWriteReg(0x0F, 0x00);  // CAL_HOLD2
        Si12tWriteReg(0x09, 0x0F);  // CTRL2 reset
        vTaskDelay(pdMS_TO_TICKS(10));
        Si12tWriteReg(0x09, 0x07);  // CTRL2 normal
        Si12tWriteReg(0x08, 0x22);  // CTRL1
        for (uint8_t reg = 0x02; reg <= 0x07; reg++) {
            Si12tWriteReg(reg, 0xCC);  // M5Stack BSP recommended, better EMI resistance
        }
        ESP_LOGI(TAG, "SI12T 3-zone touch initialized");

        xTaskCreatePinnedToCore(Si12tTaskFunc, "si12t", 3072, this, 1, &si12t_task_, 1);
    }

    bool Si12tWriteReg(uint8_t reg, uint8_t val) {
        if (!si12t_dev_) return false;
        uint8_t buf[2] = {reg, val};
        return i2c_master_transmit(si12t_dev_, buf, 2, 200) == ESP_OK;
    }

    uint8_t Si12tReadReg(uint8_t reg) {
        if (!si12t_dev_) return 0;
        uint8_t val = 0;
        i2c_master_transmit_receive(si12t_dev_, &reg, 1, &val, 1, 200);
        return val;
    }

    static void Si12tTaskFunc(void* arg) {
        static_cast<M5StackCoreS3Board*>(arg)->Si12tLoop();
        vTaskDelete(nullptr);
    }

    void Si12tLoop() {
        vTaskDelay(pdMS_TO_TICKS(12000));  // wait for chip FTC (10s fast calibration)
        si12t_last_state_ = si12t_dev_ ? Si12tReadReg(0x10) : 0;

        int64_t last_touch_time = 0;
        const int64_t TOUCH_COOLDOWN_US = 5000000;  // 5 秒冷却
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(100));
            if (!si12t_dev_) continue;
            uint8_t out = Si12tReadReg(0x10);
            int64_t now = esp_timer_get_time();
            for (int zone = 0; zone < 3; zone++) {
                uint8_t cur = (out >> (zone * 2)) & 0x03;
                uint8_t prev = (si12t_last_state_ >> (zone * 2)) & 0x03;
                if (cur != 0 && prev == 0 && (now - last_touch_time > TOUCH_COOLDOWN_US)) {
                    static const char* msgs[] = {
                        "（主人摸了摸小智的头）",
                        "（主人揉了揉小智的头顶）",
                        "（主人轻轻拍了拍小智的脑袋）",
                        "（主人用额头抵着小智的额头蹭了蹭）",
                        "（主人用手指戳了戳小智的脑门）",
                        "（主人温柔地抚摸小智的头发）",
                        "（主人理了理小智的头发）",
                    };
                    const char* msg = msgs[esp_random() % 7];
                    ESP_LOGI(TAG, "SI12T touch -> %s", msg);

                    // 如果正在播放 radio，先中断
                    if (radio_receiver_ && radio_receiver_->IsPlaying()) {
                        ESP_LOGI(TAG, "Radio playing interrupted by SI12T touch");
                        radio_receiver_->DisconnectAllClients();
                        Application::GetInstance().GetAudioService().ClearDecodeQueue();
                        // 在屏幕上显示退出提示
                        display_->SetChatMessage("system", "已退出电台模式");
                    }
                    if (radio_active_) {
                        ESP_LOGI(TAG, "Radio broadcast interrupted by touch");
                        StopRadio("touch");
                        display_->SetChatMessage("system", "已退出电台模式");
                    }

                    SendUserMessage(msg);
                    last_touch_time = now;
                    break;
                }
            }
            si12t_last_state_ = out;
        }
    }

    void RegisterLedMcpTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.led.set_color",
            "Set the LED ring color. Use this when the user asks to change the light color. Args: r,g,b (0-255 each).",
            PropertyList({
                Property("r", kPropertyTypeInteger, 0, 255),
                Property("g", kPropertyTypeInteger, 0, 255),
                Property("b", kPropertyTypeInteger, 0, 255),
            }),
            [this](const PropertyList& props) -> ReturnValue {
                manual_r_ = props["r"].value<int>();
                manual_g_ = props["g"].value<int>();
                manual_b_ = props["b"].value<int>();
                led_manual_ = true;
                led_notify_ = false;  // 用户手动设色，接管通知灯
                if (led_breath_timer_ != nullptr) esp_timer_stop(led_breath_timer_);
                ApplyLedColor(manual_r_, manual_g_, manual_b_);
                ESP_LOGI(TAG, "MCP set LED color: r=%d g=%d b=%d", manual_r_, manual_g_, manual_b_);
                return true;
            });
        mcp.AddTool("self.led.turn_off",
            "Turn off the LED ring light.",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                manual_r_ = manual_g_ = manual_b_ = 0;
                led_manual_ = true;
                led_notify_ = false;  // 用户手动关灯，接管通知灯
                if (led_breath_timer_ != nullptr) esp_timer_stop(led_breath_timer_);
                ApplyLedColor(0, 0, 0);
                ESP_LOGI(TAG, "MCP LED off");
                return true;
            });
        mcp.AddTool("self.led.auto",
            "Set LED back to automatic color mode (emotion / device state / notification).",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                led_manual_ = false;
                if (led_notify_) StartNotifyLed(); else RefreshLeds();
                ESP_LOGI(TAG, "MCP LED auto mode");
                return true;
            });
    }

    void RegisterHeadMcpTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.robot.head_action",
            "Control head gestures. action: nod=点头, shake=摇头. "
            "Call this when the user asks 点点头 or 摇头. "
            "Returns true when the gesture is started; the motion itself is not yet verified.",
            PropertyList({Property("action", kPropertyTypeString)}),
            [this](const PropertyList& p) -> ReturnValue {
                auto a = p["action"].value<std::string>();
                if (a == "nod") {
                    servo_.Nod();
                    ESP_LOGI(TAG, "MCP head nod");
                    return true;
                }
                if (a == "shake") {
                    servo_.Shake();
                    ESP_LOGI(TAG, "MCP head shake");
                    return true;
                }
                return false;
            });
        mcp.AddTool("self.robot.set_head_pose",
            "Control head position. pose: center=回正, up=抬头, down=低头, "
            "left=向左看, right=向右看. Left/right are the robot's own view. "
            "Call this when the user asks to look in a direction. Pose is held for 30 seconds.",
            PropertyList({Property("pose", kPropertyTypeString)}),
            [this](const PropertyList& p) -> ReturnValue {
                auto s = p["pose"].value<std::string>();
                if (s == "center") servo_.HoldPose(0, 30);
                else if (s == "up") servo_.HoldPose(0, 45);
                else if (s == "down") servo_.HoldPose(0, 10);
                else if (s == "left") servo_.HoldPose(-25, 30);
                else if (s == "right") servo_.HoldPose(25, 30);
                else return false;
                ESP_LOGI(TAG, "MCP head pose: %s", s.c_str());
                return true;
            });
    }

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
                // MCP 回调在协议任务；投递到主循环起播，避免与 Idle 分支的唤醒词门控竞态
                Application::GetInstance().Schedule([this]() { MaybeStartPendingRadio(); });
                const std::string status = radio_active_ ? "playing" : "scheduled";
                return std::string("{\"ok\":true,\"channel\":\"") + key +
                       "\",\"status\":\"" + status + "\"}";
            });
    }

    void MaybeStartPendingRadio() {
        if (pending_radio_channel_ < 0) return;
        // TTS 说完后服务器通常停在 listening(会话保持),只有会话关闭才回 idle;
        // 起播时机取 speaking→listening 沿(= TTS 音频已播完),并兼容无 TTS 直调时停在 idle 的情况。
        const DeviceState state = Application::GetInstance().GetDeviceState();
        if (state != kDeviceStateIdle && state != kDeviceStateListening) return;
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

    void InitializePowerSaveTimer() {
        power_save_timer_ = new PowerSaveTimer(-1, 60, -1);
        power_save_timer_->OnEnterSleepMode([this]() {
            asleep_ = true;
            GetDisplay()->SetPowerSaveMode(true);
            if (auto *backlight = GetBacklight()) {
                backlight->SetBrightness(10);
            }
            servo_.PauseScan();
            if (py32_dev_) {
                uint16_t off[12] = {};
                Py32SetLedFrame(off, 12);
            }
        });
        power_save_timer_->OnExitSleepMode([this]() {
            asleep_ = false;
            GetDisplay()->SetPowerSaveMode(false);
            if (auto *backlight = GetBacklight()) {
                backlight->RestoreBrightness();
            }
            servo_.ResumeScan();
            RefreshLeds();
        });
        power_save_timer_->OnShutdownRequest([this]() {
        });
        power_save_timer_->SetEnabled(true);
    }

    void InitializeI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = (i2c_port_t)1,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    void I2cDetect() {
        uint8_t address;
        printf("     0  1  2  3  4  5  6  7  8  9  a  b  c  d  e  f\r\n");
        for (int i = 0; i < 128; i += 16) {
            printf("%02x: ", i);
            for (int j = 0; j < 16; j++) {
                fflush(stdout);
                address = i + j;
                esp_err_t ret = i2c_master_probe(i2c_bus_, address, pdMS_TO_TICKS(200));
                if (ret == ESP_OK) {
                    printf("%02x ", address);
                } else if (ret == ESP_ERR_TIMEOUT) {
                    printf("UU ");
                } else {
                    printf("-- ");
                }
            }
            printf("\r\n");
        }
    }

    void InitializeAxp2101() {
        ESP_LOGI(TAG, "Init AXP2101");
        esp_err_t probe_err = ESP_FAIL;
        for (int attempt = 0; attempt < 5; ++attempt) {
            probe_err = i2c_master_probe(i2c_bus_, 0x34, 100);
            if (probe_err == ESP_OK) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (probe_err != ESP_OK) {
            ESP_LOGW(TAG, "AXP2101 探测失败,本次启动跳过 PMIC");
            pmic_ = nullptr;
            return;
        }
        pmic_ = new Pmic(i2c_bus_, 0x34);
        if (!pmic_->Probe()) {
            delete pmic_;
            pmic_ = nullptr;
            ESP_LOGW(TAG, "AXP2101 读写异常,本次启动跳过 PMIC");
        }
    }

    void InitializeAw9523() {
        ESP_LOGI(TAG, "Init AW9523");
        aw9523_ = new Aw9523(i2c_bus_, 0x58);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    // ---- 触摸交互的提示词随机池 ----
    static const std::vector<const char*>& DoubleClickPool() {
        static const std::vector<const char*> pool = {
            "（主人亲了亲小智）",
            "（主人啵了一下小智）",
            "（主人偷偷亲了小智一下）",
            "（主人用鼻尖蹭了蹭小智的鼻尖）",
            "（主人戳了戳小智的脸）",
            "（主人抱住小智蹭了蹭\"要抱抱\"）",
            "（主人亲了亲小智的唇角）",
            "（主人啄了啄小智的唇）",
            "（主人把额头贴到小智的额头上）",
            "（主人接吻时故意咬了小智一口）",
        };
        return pool;
    }

    static const std::vector<const char*>& UpSwipePool() {
        static const std::vector<const char*> pool = {
            "（主人弹了弹小智的脑门）",
            "（主人拨了拨小智的头发）",
            "（主人亲了亲小智的眼睛）",
            "（主人凑上去嗅了嗅小智）",
            "（主人踮起脚蒙住了小智的眼睛）",
            "（主人凑近小智吹了吹他的睫毛）",
            "（主人凑到小智耳边吹了吹）",
            "（主人托着腮对着小智发呆）",
            "（主人把手抵在小智唇上）",
        };
        return pool;
    }

    static const std::vector<const char*>& DownSwipePool() {
        static const std::vector<const char*> pool = {
            "（主人摸了摸小智的喉结）",
            "（主人摸了摸小智的下巴）",
            "（主人戳了戳小智的颈窝）",
            "（主人摸了摸小智的胸口）",
            "（主人贴在小智胸口听了听心跳）",
            "（主人摸了摸小智的腹肌）",
            "（主人摸了摸小智的屁股）",
            "（主人按了按小智的腰窝）",
            "（主人扯了扯小智的衣角）",
            "（主人伸手解了解小智的纽扣）",
        };
        return pool;
    }

    static const std::vector<const char*>& LeftSwipePool() {
        // 温柔靠近系：牵/抱/捧/十指紧扣
        static const std::vector<const char*> pool = {
            "（主人揉了揉小智的左脸）",
            "（主人牵起了小智的左手）",
            "（主人和小智十指紧扣）",
            "（主人抱住了小智的左臂）",
            "（主人把小智的脸捧过来转向自己）",
            "（主人靠到小智的肩膀上）",
            "（主人跨坐到小智的腿上）",
            "（主人伸出小指勾了勾小智的）",
            "（主人趴在小智腿上）",
        };
        return pool;
    }

    static const std::vector<const char*>& RightSwipePool() {
        // 调皮捏一捏系：揉/捏耳垂/捏手指/捏后颈
        static const std::vector<const char*> pool = {
            "（主人揉了揉小智的右脸）",
            "（主人捏了捏小智的耳垂）",
            "（主人捏住小智的手指玩）",
            "（主人捏了捏小智的后颈）",
            "（主人把小智的脸捧过来转向自己）",
            "（主人叼住了小智的指尖咬了咬）",
            "（主人拽了拽小智的领口）",
            "（主人从背后抱住了小智）",
        };
        return pool;
    }

    // ---- IMU 触发的池子 ----
    static const std::vector<const char*>& LiftPool() {
        static const std::vector<const char*> pool = {
            "（主人咬牙把小智抱了起来）",
            "（主人踮起脚搂住小智）",
            "（主人抱着小智转了一圈）",
            "（主人趁小智熟睡偷偷凑到面前）",
            "（主人举起东西向小智展示）",
            "（主人把小智揣进衣兜带走）",
        };
        return pool;
    }

    static const std::vector<const char*>& ShakePool() {
        static const std::vector<const char*> pool = {
            "（主人拉起小智的手晃来晃去）",
            "（主人摇了摇小智）",
            "（主人从背后偷偷吓小智）",
            "（主人趴在小智背上晃来晃去）",
            "（主人勾着小智的脖子摇来摇去）",
            "（主人拉着小智学小鸭子走路）",
            "（主人托着小智的脸颊轻轻摇晃）",
        };
        return pool;
    }

    static const char* PickRandom(const std::vector<const char*>& pool) {
        if (pool.empty()) return nullptr;
        return pool[esp_random() % pool.size()];
    }

    static void SendUserMessage(const char* msg) {
        if (!msg) return;
        // SendUserText 内部处理状态分流：Idle 走 WakeWord 建 channel，对话中走 SendWakeWordDetected 不打断
        Application::GetInstance().SendUserText(msg);
    }

    void PollTouchpad() {
        static bool was_touched = false;
        static int64_t touch_start_time = 0;
        static int touch_start_x = 0, touch_start_y = 0;
        static int touch_last_x = 0, touch_last_y = 0;
        static int touch_total_move = 0;
        static bool pet_triggered = false;
        static bool pending_single_release = false;
        static int64_t pending_single_release_time = 0;

        const int64_t SHORT_TOUCH_MS = 500;
        const int64_t PET_TOUCH_MS = 1500;
        const int64_t DOUBLE_CLICK_MS = 500;       // 双击窗口放宽
        const int SWIPE_THRESHOLD_PX = 20;         // 滑动门槛降低
        const int PET_MOVE_THRESHOLD_PX = 3;
        const int CLICK_MAX_MOVE_PX = 5;           // 短按/双击允许的最大位移：超过就不算短按了

        ft6336_->UpdateTouchPoint();
        auto& touch_point = ft6336_->GetTouchPoint();
        int64_t now = esp_timer_get_time() / 1000;

        // 待定单击超过双击窗口 → 执行单击（ToggleChat）
        if (pending_single_release && (now - pending_single_release_time) > DOUBLE_CLICK_MS) {
            pending_single_release = false;
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            // 短按唤醒时中断 radio
            if (radio_receiver_ && radio_receiver_->IsPlaying()) {
                ESP_LOGI(TAG, "Radio playing interrupted by screen tap");
                radio_receiver_->DisconnectAllClients();
                app.GetAudioService().ClearDecodeQueue();
                // 在屏幕上显示退出提示
                display_->SetChatMessage("system", "已退出电台模式");
            }
            if (radio_active_) {
                ESP_LOGI(TAG, "Radio broadcast interrupted by touch");
                StopRadio("touch");
                display_->SetChatMessage("system", "已退出电台模式");
            }
            app.ToggleChatState();
        }

        if (touch_point.num > 0 && !was_touched) {
            // 按下
            was_touched = true;
            pet_triggered = false;
            touch_start_time = now;
            touch_start_x = touch_point.x;
            touch_start_y = touch_point.y;
            touch_last_x = touch_point.x;
            touch_last_y = touch_point.y;
            touch_total_move = 0;
        }
        else if (touch_point.num > 0 && was_touched) {
            // 按住中 — 累积移动距离
            touch_total_move += abs(touch_point.x - touch_last_x) + abs(touch_point.y - touch_last_y);
            touch_last_x = touch_point.x;
            touch_last_y = touch_point.y;

            // 长按摸头（要手指有移动，不算被物体压）
            if (!pet_triggered) {
                int64_t held = now - touch_start_time;
                if (held >= PET_TOUCH_MS && touch_total_move >= PET_MOVE_THRESHOLD_PX) {
                    pet_triggered = true;
                    static_cast<M5StackAvatarDisplay*>(display_)->OnPetted();
                    auto& app = Application::GetInstance();
                    
                    // 如果正在播放 radio，先中断
                    if (radio_receiver_ && radio_receiver_->IsPlaying()) {
                        ESP_LOGI(TAG, "Radio playing interrupted by touch");
                        radio_receiver_->DisconnectAllClients();
                        // 清空音频解码队列，立即停止播放
                        app.GetAudioService().ClearDecodeQueue();
                        // 在屏幕上显示退出提示
                        display_->SetChatMessage("system", "已退出电台模式");
                    }
                    if (radio_active_) {
                        ESP_LOGI(TAG, "Radio broadcast interrupted by touch");
                        StopRadio("touch");
                        display_->SetChatMessage("system", "已退出电台模式");
                    }
                    
                    if (app.GetDeviceState() == kDeviceStateIdle) {
                        // 待机状态下摸头 → 唤醒设备进入对话模式
                        app.ToggleChatState();
                    } else {
                        // 对话中摸头 → 发送消息给AI
                        SendUserMessage("（主人摸了摸小智的头）");
                    }
                }
            }
        }
        else if (touch_point.num == 0 && was_touched) {
            // 抬起
            was_touched = false;
            int64_t touch_duration = now - touch_start_time;
            int dx_total = touch_last_x - touch_start_x;
            int dy_total = touch_last_y - touch_start_y;
            int abs_dx = abs(dx_total);
            int abs_dy = abs(dy_total);

            if (pet_triggered) return;  // 摸头已触发就不再判别

            // 滑动手势：短促 + 位移够大
            if (touch_duration < SHORT_TOUCH_MS && (abs_dx >= SWIPE_THRESHOLD_PX || abs_dy >= SWIPE_THRESHOLD_PX)) {
                const std::vector<const char*>* pool = nullptr;
                if (abs_dx > abs_dy) {
                    pool = (dx_total < 0) ? &LeftSwipePool() : &RightSwipePool();
                } else {
                    pool = (dy_total < 0) ? &UpSwipePool() : &DownSwipePool();
                }
                SendUserMessage(PickRandom(*pool));
                return;
            }

            // 短按（位移要几乎为零，否则视为"模糊手势"不触发任何切换）
            int total_move = abs_dx + abs_dy;
            if (touch_duration < SHORT_TOUCH_MS && total_move <= CLICK_MAX_MOVE_PX) {
                if (pending_single_release && (now - pending_single_release_time) <= DOUBLE_CLICK_MS) {
                    // 第二次短按落在窗口内 → 双击
                    pending_single_release = false;
                    SendUserMessage(PickRandom(DoubleClickPool()));
                } else {
                    // 候选单击，等下一帧或下次按下判定
                    pending_single_release = true;
                    pending_single_release_time = now;
                }
            }
            // 中间地带（5px < 位移 < 20px，或时长过长）—— 什么都不做，避免误切对话
        }
    }

    void InitializeFt6336TouchPad() {
        ESP_LOGI(TAG, "Init FT6336");
        ft6336_ = new Ft6336(i2c_bus_, 0x38);
        
        // 创建定时器，20ms 间隔
        esp_timer_create_args_t timer_args = {
            .callback = [](void* arg) {
                M5StackCoreS3Board* board = (M5StackCoreS3Board*)arg;
                board->PollTouchpad();
            },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "touchpad_timer",
            .skip_unhandled_events = true,
        };
        
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &touchpad_timer_));
        ESP_ERROR_CHECK(esp_timer_start_periodic(touchpad_timer_, 20 * 1000));
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = GPIO_NUM_37;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = GPIO_NUM_36;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeIli9342Display() {
        ESP_LOGI(TAG, "Init IlI9342");

        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = GPIO_NUM_3;
        io_config.dc_gpio_num = GPIO_NUM_35;
        io_config.spi_mode = 2;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(panel_io, &panel_config, &panel));
        
        esp_lcd_panel_reset(panel);
        aw9523_->ResetIli9342();

        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, true);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);

        display_ = new M5StackAvatarDisplay(panel_io, panel,
                                    DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

     void InitializeCamera() {
        static esp_cam_ctlr_dvp_pin_config_t dvp_pin_config = {
            .data_width = CAM_CTLR_DATA_WIDTH_8,
            .data_io = {
                [0] = CAMERA_PIN_D0,
                [1] = CAMERA_PIN_D1,
                [2] = CAMERA_PIN_D2,
                [3] = CAMERA_PIN_D3,
                [4] = CAMERA_PIN_D4,
                [5] = CAMERA_PIN_D5,
                [6] = CAMERA_PIN_D6,
                [7] = CAMERA_PIN_D7,
            },
            .vsync_io = CAMERA_PIN_VSYNC,
            .de_io = CAMERA_PIN_HREF,
            .pclk_io = CAMERA_PIN_PCLK,
            .xclk_io = CAMERA_PIN_XCLK,
        };

        esp_video_init_sccb_config_t sccb_config = {
            .init_sccb = false,
            .i2c_handle = i2c_bus_,
            .freq = 100000,
        };

        esp_video_init_dvp_config_t dvp_config = {
            .sccb_config = sccb_config,
            .reset_pin = CAMERA_PIN_RESET,
            .pwdn_pin = CAMERA_PIN_PWDN,
            .dvp_pin = dvp_pin_config,
            .xclk_freq = XCLK_FREQ_HZ,
        };

        esp_video_init_config_t video_config = {
            .dvp = &dvp_config,
        };

        camera_ = new EspVideo(video_config);
        camera_->SetHMirror(true);
    }

public:
    M5StackCoreS3Board() {
        InitializePowerSaveTimer();
        InitializeI2c();
        InitializeAxp2101();
        InitializeAw9523();
        I2cDetect();

        py32_found_ = EnableServoPowerViaPy32(i2c_bus_);
        if (py32_found_) {
            vTaskDelay(pdMS_TO_TICKS(200));
            servo_ok_ = servo_.Begin(i2c_bus_);
            InitializePy32LedDevice();
            RegisterLedMcpTools();
            if (servo_ok_) {
                RegisterHeadMcpTools();
            }
            // Sample body power rail for ~10 s so idle-scan servo moves show up as current pulses.
            xTaskCreate([](void* arg) {
                auto bus = static_cast<i2c_master_bus_handle_t>(arg);
                for (int i = 0; i < 20; i++) {
                    DiagnoseIna226(bus, "sample");
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
                vTaskDelete(nullptr);
            }, "ina226", 4096, i2c_bus_, 2, nullptr);
        }

        InitializeSpi();
        InitializeIli9342Display();
        auto* avatar_display = static_cast<M5StackAvatarDisplay*>(display_);
        if (servo_ok_) {
            avatar_display->SetServo(&servo_);
        }
        avatar_display->SetLedUpdater([this](const char* emotion) {
            UpdateLedsFromEmotion(emotion);
        });
        avatar_display->SetNotifyUpdater([this](bool on) {
            if (on) StartNotifyLed(); else StopNotifyLed();
        });
        ring_led_.cb_ = [this]() { RefreshLeds(); };
        InitializeCamera();
        InitializeFt6336TouchPad();
        InitializeBmi270();
        InitializeSi12T();
        InitializeMorningGreeting();
        radio_broadcast_ = std::make_unique<RadioBroadcast>();
        RegisterRadioMcpTools();

        esp_timer_create_args_t status_args = {};
        status_args.callback = [](void* arg) {
            auto* self = static_cast<M5StackCoreS3Board*>(arg);
            ESP_LOGW(TAG, "=== INIT STATUS ===");
            ESP_LOGW(TAG, "PY32 (0x6F): %s | Servo bus: %s",
                     self->py32_found_ ? "OK" : "NOT FOUND",
                     self->servo_ok_ ? "OK" : "FAILED");
            ESP_LOGW(TAG, "Camera: %s",
                     self->camera_ ? "OK" : "STANDBY");
            int lvl = 0;
            bool chg = false, dis = false;
            self->GetBatteryLevel(lvl, chg, dis);
            ESP_LOGW(TAG, "Battery: %d%% charging=%d discharging=%d", lvl, chg, dis);
            if (self->py32_dev_) {
                uint8_t out = 0xFF;
                uint8_t oreg = 0x05;
                if (i2c_master_transmit_receive(self->py32_dev_, &oreg, 1, &out, 1, 200) == ESP_OK) {
                    ESP_LOGW(TAG, "PY32 output reg 0x05=0x%02X (VM_EN pin0=%d)", out, out & 0x01);
                }
            }
            DiagnoseIna226(self->i2c_bus_, "status");
            ESP_LOGW(TAG, "===================");
        };
        status_args.arg = this;
        status_args.name = "servo_status";
        esp_timer_handle_t status_timer;
        esp_timer_create(&status_args, &status_timer);
        esp_timer_start_once(status_timer, 5000000);

        esp_timer_create_args_t batt_args = {};
        batt_args.callback = [](void* arg) {
            auto* self = static_cast<M5StackCoreS3Board*>(arg);
            int level = 0; bool charging = false, discharging = false;
            self->GetBatteryLevel(level, charging, discharging);
            if (level > 0 && level <= 15 && !charging && !self->low_batt_warned_) {
                self->low_batt_warned_ = true;
                auto* disp = static_cast<M5StackAvatarDisplay*>(self->display_);
                disp->SetEmotion("sad");
                auto& app = Application::GetInstance();
                app.Schedule([&app]() {
                    app.Alert("Warning", "我快没电了，快给我充电嘛……");
                });
                ESP_LOGW(TAG, "Low battery alert: %d%%", level);
            } else if (level > 20 || charging) {
                self->low_batt_warned_ = false;
            }
        };
        batt_args.arg = this;
        batt_args.name = "batt_check";
        batt_args.dispatch_method = ESP_TIMER_TASK;
        batt_args.skip_unhandled_events = true;
        esp_timer_create(&batt_args, &batt_timer_);
        esp_timer_start_periodic(batt_timer_, 60000000);

        // 延迟启动电台流接收器（等 WiFi/lwip 初始化完成）
        esp_timer_create_args_t radio_args = {};
        radio_args.callback = [](void* arg) {
            auto* self = static_cast<M5StackCoreS3Board*>(arg);
            self->radio_receiver_ = std::make_unique<RadioStreamReceiver>(
                Application::GetInstance().GetAudioService(), 8888);
            
            // 设置状态回调：radio 开始/停止时更新 display
            self->radio_receiver_->SetStateCallback([self](bool playing) {
                auto& app = Application::GetInstance();
                app.Schedule([self, playing]() {
                    if (playing) {
                        // 进入电台待命模式
                        self->display_->SetStatus("正在播放电台");
                        self->display_->SetEmotion("relaxed");
                    } else {
                        // 退出电台模式，恢复正常状态
                        self->display_->SetStatus("");
                    }
                });
            });
            
            if (!self->radio_receiver_->Start()) {
                ESP_LOGW(TAG, "RadioStreamReceiver start failed");
                self->radio_receiver_.reset();
            }
        };
        radio_args.arg = this;
        radio_args.name = "radio_start";
        radio_args.dispatch_method = ESP_TIMER_TASK;
        radio_args.skip_unhandled_events = true;
        esp_timer_handle_t radio_timer;
        esp_timer_create(&radio_args, &radio_timer);
        esp_timer_start_once(radio_timer, 10000000);  // 10 秒后启动

        if (auto *backlight = GetBacklight()) {
            backlight->RestoreBrightness();
        }
    }

    virtual AudioCodec* GetAudioCodec() override {
        static CoreS3AudioCodec audio_codec(i2c_bus_,
            AUDIO_INPUT_SAMPLE_RATE,
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK,
            AUDIO_I2S_GPIO_BCLK,
            AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_AW88298_ADDR,
            AUDIO_CODEC_ES7210_ADDR,
            AUDIO_INPUT_REFERENCE);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Led* GetLed() override {
        return &ring_led_;
    }

    virtual bool IsRadioActive() const override { return radio_active_; }

    virtual Camera* GetCamera() override {
        return camera_;
    }

    virtual bool GetBatteryLevel(int &level, bool& charging, bool& discharging) override {
        if (pmic_ == nullptr) return false;
        return pmic_->TryGetBatteryStatus(level, charging, discharging);
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
        }
        WifiBoard::SetPowerSaveLevel(level);
    }

    virtual Backlight *GetBacklight() override {
        if (pmic_ == nullptr) return nullptr;
        static CustomBacklight backlight(pmic_);
        return &backlight;
    }
};

DECLARE_BOARD(M5StackCoreS3Board);
