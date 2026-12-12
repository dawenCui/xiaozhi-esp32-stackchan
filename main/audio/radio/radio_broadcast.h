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
    std::atomic<bool> stopping_{false};
    bool engine_ready_ = false;

    static RadioBroadcast* s_instance;
};
