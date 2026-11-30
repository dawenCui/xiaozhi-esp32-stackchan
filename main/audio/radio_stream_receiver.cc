#include "radio_stream_receiver.h"

#include <cstring>
#include <sys/socket.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>

#include "audio_service.h"
#include "application.h"
#include "board.h"

#define TAG "RadioReceiver"

// BinaryProtocol2 帧头长度: version(2) + type(2) + reserved(4) + timestamp(4) + payload_size(4) = 16
constexpr size_t kBinaryProtocol2HeaderSize = 16;

// /notify 请求体上限，与 Pi 侧 NOTIFY_MAX_BYTES 保持一致
constexpr size_t kNotifyMaxBodyBytes = 512;

RadioStreamReceiver* RadioStreamReceiver::instance_ = nullptr;

RadioStreamReceiver::RadioStreamReceiver(AudioService& audio_service, int port)
    : audio_service_(audio_service), port_(port) {
    instance_ = this;
}

RadioStreamReceiver::~RadioStreamReceiver() {
    Stop();
    instance_ = nullptr;
}

bool RadioStreamReceiver::Start() {
    if (server_ != nullptr) {
        ESP_LOGW(TAG, "Already running");
        return true;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = port_;
    config.ctrl_port = port_ + 1;
    config.max_uri_handlers = 2;
    config.max_open_sockets = 2;  // 减少并发连接数
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 30;  // 减少超时时间，避免长时间占用

    esp_err_t err = httpd_start(&server_, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(err));
        return false;
    }

    httpd_uri_t ws_uri = {
        .uri = "/audio",
        .method = HTTP_GET,
        .handler = WsHandler,
        .user_ctx = this,
        .is_websocket = true,
        // 控制帧交给 handler：IDF 默认会自行消费 CLOSE/PING，应用层收不到断开事件
        .handle_ws_control_frames = true,
    };
    httpd_register_uri_handler(server_, &ws_uri);

    httpd_uri_t notify_uri = {
        .uri = "/notify",
        .method = HTTP_POST,
        .handler = NotifyHandler,
        .user_ctx = this,
    };
    httpd_register_uri_handler(server_, &notify_uri);

    // 创建延迟重新启用语音处理的定时器
    if (voice_reenable_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = VoiceReenableCallback;
        timer_args.arg = this;
        timer_args.name = "voice_reenable";
        timer_args.dispatch_method = ESP_TIMER_TASK;
        timer_args.skip_unhandled_events = true;
        esp_timer_create(&timer_args, &voice_reenable_timer_);
    }

    ESP_LOGI(TAG, "WebSocket server started on port %d", port_);
    return true;
}

void RadioStreamReceiver::Stop() {
    if (voice_reenable_timer_ != nullptr) {
        esp_timer_stop(voice_reenable_timer_);
        esp_timer_delete(voice_reenable_timer_);
        voice_reenable_timer_ = nullptr;
    }
    if (server_ != nullptr) {
        httpd_stop(server_);
        server_ = nullptr;
        clients_.clear();
        ESP_LOGI(TAG, "WebSocket server stopped");
    }
}

esp_err_t RadioStreamReceiver::WsHandler(httpd_req_t* req) {
    if (instance_ == nullptr) {
        return ESP_FAIL;
    }
    return instance_->HandleWebSocket(req);
}

esp_err_t RadioStreamReceiver::HandleWebSocket(httpd_req_t* req) {
    int sock_fd = httpd_req_to_sockfd(req);

    // 先读帧头（类型 + 长度）
    httpd_ws_frame_t ws_pkt;
    memset(&ws_pkt, 0, sizeof(ws_pkt));
    esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);

    // 读失败或收到 CLOSE：客户端已断开（FIN/RST 由 IDF 走 EOF 路径标记为 CLOSE），清理并恢复语音
    if (ret != ESP_OK || ws_pkt.type == HTTPD_WS_TYPE_CLOSE) {
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "WebSocket close frame received");
            httpd_ws_frame_t close_ack;
            memset(&close_ack, 0, sizeof(close_ack));
            close_ack.type = HTTPD_WS_TYPE_CLOSE;
            httpd_ws_send_frame(req, &close_ack);
        } else {
            ESP_LOGW(TAG, "WebSocket read failed (fd=%d): %s", sock_fd, esp_err_to_name(ret));
        }
        RemoveClient(req);
        return ret;
    }

    // 读取帧载荷
    std::vector<uint8_t> payload(ws_pkt.len);
    if (ws_pkt.len > 0) {
        ws_pkt.payload = payload.data();
        ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to read WS payload (fd=%d): %s", sock_fd, esp_err_to_name(ret));
            RemoveClient(req);
            return ret;
        }
    }

    switch (ws_pkt.type) {
        case HTTPD_WS_TYPE_BINARY:
            // 首个二进制帧才算电台客户端；纯握手/心跳连接不进电台模式
            if (clients_.find(sock_fd) == clients_.end()) {
                ESP_LOGI(TAG, "WebSocket handshake done, new connection: fd=%d", sock_fd);
                AddClient(req);
            }
            HandleBinaryFrame(req, ws_pkt.payload, ws_pkt.len);
            break;
        case HTTPD_WS_TYPE_PING: {
            // 控制帧转交后 IDF 不再自动回 PONG，需回显，否则 Pi 端心跳会判超时
            httpd_ws_frame_t pong;
            memset(&pong, 0, sizeof(pong));
            pong.type = HTTPD_WS_TYPE_PONG;
            pong.payload = ws_pkt.payload;
            pong.len = ws_pkt.len;
            httpd_ws_send_frame(req, &pong);
            break;
        }
        case HTTPD_WS_TYPE_PONG:
            break;
        case HTTPD_WS_TYPE_TEXT:
            ESP_LOGW(TAG, "Text frames not supported for audio streaming");
            break;
        default:
            break;
    }

    return ESP_OK;
}

esp_err_t RadioStreamReceiver::NotifyHandler(httpd_req_t* req) {
    if (instance_ == nullptr) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no instance");
    }
    return instance_->HandleNotify(req);
}

esp_err_t RadioStreamReceiver::HandleNotify(httpd_req_t* req) {
    if (req->content_len == 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
    }
    if (req->content_len > kNotifyMaxBodyBytes) {
        return httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "body too large");
    }

    char body[kNotifyMaxBodyBytes + 1];
    size_t received = 0;
    while (received < req->content_len) {
        int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret <= 0) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv failed");
        }
        received += ret;
    }
    body[received] = '\0';

    // 电台播放中收到通知：打断电台，通知优先送达（非 Speaking 必达）
    if (IsPlaying()) {
        ESP_LOGI(TAG, "Radio playing interrupted by notify");
        DisconnectAllClients();
    }

    if (!Application::GetInstance().InjectNotification(std::string(body, received))) {
        // Speaking/启动中/配网中/协议未连接：409，交给 Pi 侧重试
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_send(req, "device busy", HTTPD_RESP_USE_STRLEN);
    }

    ESP_LOGI(TAG, "Notify injected (%zu bytes): %.40s", received, body);
    return httpd_resp_send(req, "ok", HTTPD_RESP_USE_STRLEN);
}

void RadioStreamReceiver::HandleBinaryFrame(httpd_req_t* req, const uint8_t* data, size_t len) {
    int sock_fd = httpd_req_to_sockfd(req);
    auto it = clients_.find(sock_fd);
    if (it == clients_.end()) {
        ESP_LOGW(TAG, "Received data from unknown client: fd=%d", sock_fd);
        return;
    }

    // 检查帧长度是否至少包含头部
    if (len < kBinaryProtocol2HeaderSize) {
        ESP_LOGW(TAG, "Binary frame too short: %zu bytes (need %zu)", len, kBinaryProtocol2HeaderSize);
        return;
    }

    // 解析 BinaryProtocol2 头部（大端序）
    uint16_t version = (data[0] << 8) | data[1];
    uint16_t msg_type = (data[2] << 8) | data[3];
    uint32_t timestamp_ms = (data[8] << 24) | (data[9] << 16) | (data[10] << 8) | data[11];
    uint32_t payload_size = (data[12] << 24) | (data[13] << 16) | (data[14] << 8) | data[15];

    // 验证版本和类型
    if (version != 2) {
        ESP_LOGW(TAG, "Unsupported protocol version: %u", version);
        return;
    }
    if (msg_type != 0) {
        ESP_LOGW(TAG, "Unsupported message type: %u (expected 0 for Opus)", msg_type);
        return;
    }

    // 验证 payload 大小
    if (kBinaryProtocol2HeaderSize + payload_size > len) {
        ESP_LOGW(TAG, "Payload size mismatch: header says %u, available %zu", 
                 payload_size, len - kBinaryProtocol2HeaderSize);
        return;
    }

    const uint8_t* opus_payload = data + kBinaryProtocol2HeaderSize;
    
    static size_t total_frames = 0;
    total_frames++;
    if (total_frames % 100 == 1) {
        ESP_LOGI(TAG, "Frame #%zu: timestamp=%ums, payload=%u bytes, free_heap=%lu", 
                 total_frames, timestamp_ms, payload_size, esp_get_free_heap_size());
    }

    // 创建 AudioStreamPacket 并推送到解码队列
    auto packet = std::make_unique<AudioStreamPacket>();
    packet->sample_rate = 48000;  // Opus 标准采样率是 48kHz
    packet->frame_duration = 20;  // Opus 默认 20ms
    packet->payload.resize(payload_size);
    std::memcpy(packet->payload.data(), opus_payload, payload_size);
    
    bool pushed = audio_service_.PushPacketToDecodeQueue(std::move(packet), true);  // wait=true
    if (!pushed) {
        ESP_LOGW(TAG, "Opus frame DROPPED (queue full or stopped): frame=%zu, len=%u", total_frames, payload_size);
    }
}

void RadioStreamReceiver::AddClient(httpd_req_t* req) {
    int sock_fd = httpd_req_to_sockfd(req);
    if (clients_.find(sock_fd) == clients_.end()) {
        // 取消延迟重新启用语音处理的定时器（如果有）
        if (voice_reenable_timer_ != nullptr) {
            esp_timer_stop(voice_reenable_timer_);
        }

        // 启用音频输出（和 PlaySound 一样）
        if (!audio_service_.IsOutputEnabled()) {
            ESP_LOGI(TAG, "Enabling audio output for radio streaming");
            audio_service_.EnableOutput(true);
        }
        
        // 禁用语音处理（麦克风输入 + 唤醒词检测），减少CPU负载
        ESP_LOGI(TAG, "Disabling voice processing during radio streaming");
        audio_service_.ClearDecodeQueue();
        audio_service_.EnableVoiceProcessing(false);
        audio_service_.EnableWakeWordDetection(false);
        
        clients_[sock_fd] = ClientInfo{
            .sock_fd = sock_fd,
            .active = true
        };
        
        ESP_LOGI(TAG, "Client connected: fd=%d (total: %zu, free_heap=%lu)", 
                 sock_fd, clients_.size(), esp_get_free_heap_size());
        
        // 通知状态变化：开始播放
        if (state_callback_) {
            state_callback_(true);
        }
    }
}

void RadioStreamReceiver::RemoveClient(httpd_req_t* req) {
    int sock_fd = httpd_req_to_sockfd(req);
    auto it = clients_.find(sock_fd);
    if (it != clients_.end()) {
        clients_.erase(it);
        ESP_LOGI(TAG, "Client disconnected: fd=%d (total: %zu, free_heap=%lu)", 
                 sock_fd, clients_.size(), esp_get_free_heap_size());
        
        // 如果没有其他client，延迟重新启用语音处理
        // 避免切换电台时的窗口期（旧连接断开→新连接建立之间麦克风误收音）
        if (clients_.empty()) {
            ESP_LOGI(TAG, "Scheduling delayed voice re-enable (3s)");
            audio_service_.ClearDecodeQueue();
            if (voice_reenable_timer_ != nullptr) {
                esp_timer_stop(voice_reenable_timer_);
                esp_timer_start_once(voice_reenable_timer_, 3000000);  // 3秒
            }
        }
    }
}

void RadioStreamReceiver::DisconnectAllClients() {
    if (clients_.empty()) {
        return;
    }
    
    ESP_LOGI(TAG, "Disconnecting all %zu clients (user wake-up interrupt)", clients_.size());
    
    // 真正关闭 socket 连接，阻止 Pi 继续发送数据
    for (auto& [fd, info] : clients_) {
        shutdown(fd, SHUT_RDWR);
        ESP_LOGI(TAG, "Shut down socket fd=%d", fd);
    }
    
    // 清空客户端列表
    clients_.clear();
    
    // 取消延迟重新启用定时器（显式中断不需要延迟）
    if (voice_reenable_timer_ != nullptr) {
        esp_timer_stop(voice_reenable_timer_);
    }
    
    // 重新启用语音处理和唤醒词检测
    ESP_LOGI(TAG, "Re-enabling voice processing after radio interrupt");
    audio_service_.ClearDecodeQueue();
    audio_service_.EnableVoiceProcessing(true);
    audio_service_.EnableWakeWordDetection(true);
    
    // 通知状态变化：停止播放
    if (state_callback_) {
        state_callback_(false);
    }
}

void RadioStreamReceiver::VoiceReenableCallback(void* arg) {
    auto* self = static_cast<RadioStreamReceiver*>(arg);
    // 只有在没有客户端连接时才重新启用
    if (self->clients_.empty()) {
        ESP_LOGI(TAG, "Delayed voice re-enable triggered (no radio clients)");
        self->audio_service_.EnableVoiceProcessing(true);
        self->audio_service_.EnableWakeWordDetection(true);
        if (self->state_callback_) {
            self->state_callback_(false);
        }
    }
}
