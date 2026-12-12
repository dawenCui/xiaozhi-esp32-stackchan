#include "radio_broadcast.h"

#include <memory>

#include <esp_log.h>

#include "application.h"
#include "audio_service.h"
#include "protocols/protocol.h"

#include "cgtn_channels.h"
#include "cgtn_stream.h"

static const char* TAG = "radio";

RadioBroadcast* RadioBroadcast::s_instance = nullptr;

RadioBroadcast::RadioBroadcast() {
    cgtn_player_init(&player_);

    esp_timer_create_args_t retry_args = {};
    retry_args.callback = &RadioBroadcast::RetryTimerCb;
    retry_args.arg = this;
    retry_args.dispatch_method = ESP_TIMER_TASK;
    retry_args.name = "radio_retry";
    retry_args.skip_unhandled_events = true;
    esp_timer_create(&retry_args, &retry_timer_);

    esp_timer_create_args_t maint_args = {};
    maint_args.callback = &RadioBroadcast::MaintTimerCb;
    maint_args.arg = this;
    maint_args.dispatch_method = ESP_TIMER_TASK;
    maint_args.name = "radio_maint";
    maint_args.skip_unhandled_events = true;
    esp_timer_create(&maint_args, &maint_timer_);

    s_instance = this;
    engine_ready_ = radio_stream_init(&RadioBroadcast::OnPcm, &RadioBroadcast::OnFail,
                                      &RadioBroadcast::OnPlaying) == ESP_OK;
    if (!engine_ready_) {
        ESP_LOGE(TAG, "radio engine init failed");
    }
}

RadioBroadcast::~RadioBroadcast() {
    Stop();
    s_instance = nullptr;
}

bool RadioBroadcast::Start(int channel) {
    if (channel < 0 || channel >= static_cast<int>(CGTN_CHANNEL_COUNT))
        return false;
    std::lock_guard<std::mutex> lock(mu_);
    if (active_.load())
        return true;
    if (!engine_ready_)
        return false;
    channel_ = channel;
    cgtn_player_init(&player_);
    // xiaozhi 能收到云端工具调用就意味着 Wi-Fi 已就绪，直接按 WIFI_UP 进直播
    (void)cgtn_player_handle(&player_, CGTN_EV_WIFI_UP);
    pending_fail_kind_.store(0);
    pending_playing_.store(false);
    // 新一轮开始前打开失败回调闸门，避免上次停止窗口遗留的 stopping_ 丢弃真实失败
    stopping_.store(false);
    active_.store(true);
    if (!StartWorkersLocked()) {
        active_.store(false);
        return false;
    }
    esp_timer_start_periodic(maint_timer_, 200 * 1000);
    ESP_LOGI(TAG, "started: %s", CGTN_CHANNELS[channel_].tag);
    return true;
}

void RadioBroadcast::Stop() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!active_.load())
        return;
    active_.store(false);
    // 置位闸门：Stop 期间的 ResetDecoder 会触发伪 OnFail，必须丢弃且不得遗留重试定时器
    stopping_.store(true);
    if (retry_timer_ != nullptr)
        esp_timer_stop(retry_timer_);
    if (maint_timer_ != nullptr)
        esp_timer_stop(maint_timer_);
    // audio worker 可能正阻塞在 PushPacketToDecodeQueue(wait=true)（解码队列满）：
    // ResetDecoder 换代并 notify，使其立即返回 false 退出，避免 8s 超时强删持锁任务。
    Application::GetInstance().GetAudioService().ResetDecoder();
    radio_stream_stop();
    // worker 已被回收，关闭闸门恢复默认语义
    stopping_.store(false);
    ESP_LOGI(TAG, "stopped: %s", CGTN_CHANNELS[channel_].tag);
}

const char* RadioBroadcast::CurrentTag() const { return CGTN_CHANNELS[channel_].tag; }

// ---- worker 回调：禁止阻塞、禁止拿 mu_ ----
bool RadioBroadcast::OnPcm(const uint8_t* mono16, size_t bytes, uint32_t sample_rate) {
    RadioBroadcast* self = s_instance;
    if (self == nullptr || !self->active_.load())
        return false;
    if (bytes == 0 || bytes % sizeof(int16_t) != 0)
        return true;
    auto packet = std::make_unique<AudioStreamPacket>();
    packet->sample_rate = static_cast<int>(sample_rate);
    packet->frame_duration = 0;
    packet->codec = AudioPayloadCodec::kPcm24kMono;
    packet->payload.assign(mono16, mono16 + bytes);
    // wait=true 以播放速度为节奏反压拉流；ClearDecodeQueue 换代时返回 false
    return Application::GetInstance().GetAudioService().PushPacketToDecodeQueue(std::move(packet),
                                                                                true);
}

void RadioBroadcast::OnFail(radio_fail_kind_t kind) {
    RadioBroadcast* self = s_instance;
    if (self == nullptr || !self->active_.load() || self->stopping_.load())
        return;
    self->pending_fail_kind_.store(static_cast<int>(kind));
    if (self->retry_timer_ != nullptr) {
        esp_timer_stop(self->retry_timer_);
        // 10ms 后交给定时器任务收尸重试：此刻 worker 正在回调里，不能同步停它
        esp_timer_start_once(self->retry_timer_, 10 * 1000);
    }
}

void RadioBroadcast::OnPlaying(void) {
    RadioBroadcast* self = s_instance;
    if (self == nullptr)
        return;
    self->pending_playing_.store(true);
}

// ---- 定时器：持 mu_，推进状态机 ----
void RadioBroadcast::RetryTimerCb(void* arg) {
    auto* self = static_cast<RadioBroadcast*>(arg);
    std::lock_guard<std::mutex> lock(self->mu_);
    if (!self->active_.load())
        return;
    // 失败后先换代唤醒可能阻塞在 push 的 audio worker（队列满时它在等 generation
    // 变化），让它立即返回 false 退出，避免下面的 radio_stream_stop 等满 8s 强删。
    // 置位闸门：本次换代唤起的 worker 会 post 伪 DECODE_FAIL，丢弃它以免覆盖真实 kind
    self->stopping_.store(true);
    Application::GetInstance().GetAudioService().ResetDecoder();
    radio_stream_stop();  // 失败后 worker 已自行挂起并让出 ack，这里只收尸
    const int kind = self->pending_fail_kind_.exchange(0);
    // 收尸完毕关闭闸门：两条分支结束前都不再遗留会被伪 OnFail 拉起的定时器
    self->stopping_.store(false);
    if (kind != 0) {
        cgtn_event_t ev = (kind == RADIO_FAIL_DECODE) ? CGTN_EV_DECODE_FAIL : CGTN_EV_SEGMENT_FAIL;
        cgtn_player_step_t step = cgtn_player_handle(&self->player_, ev);
        ESP_LOGW(TAG, "stream failure (kind=%d), retry in %u ms", kind, (unsigned)step.delay_ms);
        self->ScheduleRetryLocked(step.delay_ms ? step.delay_ms : 1000);
        return;
    }
    self->ApplyPendingPlayingLocked();
    cgtn_player_step_t step = cgtn_player_handle(&self->player_, CGTN_EV_RETRY_TICK);
    if (step.action != CGTN_ACT_START_STREAM || !self->StartWorkersLocked()) {
        step = cgtn_player_handle(&self->player_, CGTN_EV_SEGMENT_FAIL);
        ESP_LOGW(TAG, "radio restart failed, retry in %u ms", (unsigned)step.delay_ms);
        self->ScheduleRetryLocked(step.delay_ms ? step.delay_ms : 1000);
    }
}

void RadioBroadcast::MaintTimerCb(void* arg) {
    auto* self = static_cast<RadioBroadcast*>(arg);
    std::lock_guard<std::mutex> lock(self->mu_);
    if (!self->active_.load())
        return;
    self->ApplyPendingPlayingLocked();
}

void RadioBroadcast::ApplyPendingPlayingLocked() {
    if (pending_playing_.exchange(false)) {
        (void)cgtn_player_handle(&player_, CGTN_EV_PLAYING_STARTED);
    }
}

void RadioBroadcast::ScheduleRetryLocked(uint32_t delay_ms) {
    if (retry_timer_ == nullptr)
        return;
    esp_timer_stop(retry_timer_);
    esp_timer_start_once(retry_timer_, static_cast<uint64_t>(delay_ms) * 1000);
}

bool RadioBroadcast::StartWorkersLocked() {
    if (radio_stream_start(static_cast<uint8_t>(channel_)) != ESP_OK) {
        ESP_LOGE(TAG, "radio_stream_start failed: %s", CGTN_CHANNELS[channel_].tag);
        return false;
    }
    return true;
}
