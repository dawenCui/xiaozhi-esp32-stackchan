#ifndef RADIO_STREAM_RECEIVER_H
#define RADIO_STREAM_RECEIVER_H

#include <esp_http_server.h>
#include <esp_timer.h>
#include <functional>
#include <map>
#include <memory>
#include <vector>

#include "audio_service.h"

// 电台音频流接收器 - WebSocket 方式
// Pi bridge 解析 OGG 后发送 raw Opus 帧（BinaryProtocol2 格式）
class RadioStreamReceiver {
public:
    // 状态变化回调：playing=true 表示开始播放，false 表示停止
    using StateCallback = std::function<void(bool playing)>;

    RadioStreamReceiver(AudioService& audio_service, int port = 8888);
    ~RadioStreamReceiver();

    bool Start();
    void Stop();
    
    // 断开所有客户端连接，中断当前播放
    void DisconnectAllClients();
    
    // 检查是否正在播放（有客户端连接）
    bool IsPlaying() const { return !clients_.empty(); }

    // 设置状态变化回调
    void SetStateCallback(StateCallback callback) { state_callback_ = std::move(callback); }

private:
    AudioService& audio_service_;
    int port_;
    httpd_handle_t server_ = nullptr;
    StateCallback state_callback_;
    
    // WebSocket 客户端管理
    struct ClientInfo {
        int sock_fd;
        bool active;
    };
    std::map<int, ClientInfo> clients_;
    
    // WebSocket handler
    static esp_err_t WsHandler(httpd_req_t* req);

    // POST /alert：任务完成静默提示点亮；POST /alert/clear：用户问过熄灭
    static esp_err_t AlertOnHandler(httpd_req_t* req);
    static esp_err_t AlertClearHandler(httpd_req_t* req);
    
    // 实例方法
    esp_err_t HandleWebSocket(httpd_req_t* req);
    void HandleBinaryFrame(httpd_req_t* req, const uint8_t* data, size_t len);
    void AddClient(httpd_req_t* req);
    void RemoveClient(httpd_req_t* req);
    
    // 单例访问（用于 static handler）
    static RadioStreamReceiver* instance_;
    
    // 延迟重新启用语音处理的定时器（防止切换电台时的窗口期）
    esp_timer_handle_t voice_reenable_timer_ = nullptr;
    static void VoiceReenableCallback(void* arg);
};

#endif  // RADIO_STREAM_RECEIVER_H
