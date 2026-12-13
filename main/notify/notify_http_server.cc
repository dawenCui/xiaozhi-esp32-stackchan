#include "notify_http_server.h"

#include <esp_log.h>

#include "application.h"

#define TAG "NotifyHttp"

NotifyHttpServer::NotifyHttpServer(int port) : port_(port) {}

NotifyHttpServer::~NotifyHttpServer() { Stop(); }

bool NotifyHttpServer::Start() {
    if (server_ != nullptr) {
        ESP_LOGW(TAG, "Already running");
        return true;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = port_;
    config.ctrl_port = port_ + 1;
    config.max_uri_handlers = 2;
    config.max_open_sockets = 2;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 30;

    esp_err_t err = httpd_start(&server_, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(err));
        return false;
    }

    httpd_uri_t alert_uri = {
        .uri = "/alert",
        .method = HTTP_POST,
        .handler = AlertOnHandler,
        .user_ctx = this,
    };
    httpd_register_uri_handler(server_, &alert_uri);

    httpd_uri_t alert_clear_uri = {
        .uri = "/alert/clear",
        .method = HTTP_POST,
        .handler = AlertClearHandler,
        .user_ctx = this,
    };
    httpd_register_uri_handler(server_, &alert_clear_uri);

    ESP_LOGI(TAG, "Notify HTTP server started on port %d", port_);
    return true;
}

void NotifyHttpServer::Stop() {
    if (server_ != nullptr) {
        httpd_stop(server_);
        server_ = nullptr;
        ESP_LOGI(TAG, "Notify HTTP server stopped");
    }
}

esp_err_t NotifyHttpServer::AlertOnHandler(httpd_req_t* req) {
    Application::GetInstance().SetNotifyBadge(true);
    return httpd_resp_send(req, "ok", HTTPD_RESP_USE_STRLEN);
}

esp_err_t NotifyHttpServer::AlertClearHandler(httpd_req_t* req) {
    Application::GetInstance().SetNotifyBadge(false);
    return httpd_resp_send(req, "ok", HTTPD_RESP_USE_STRLEN);
}
