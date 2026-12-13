#ifndef NOTIFY_HTTP_SERVER_H
#define NOTIFY_HTTP_SERVER_H

#include <esp_http_server.h>

// Pi bridge 静默提示端点: POST /alert 点亮徽标, POST /alert/clear 熄灭
class NotifyHttpServer {
public:
    explicit NotifyHttpServer(int port = 8888);
    ~NotifyHttpServer();

    bool Start();
    void Stop();

private:
    int port_;
    httpd_handle_t server_ = nullptr;

    static esp_err_t AlertOnHandler(httpd_req_t* req);
    static esp_err_t AlertClearHandler(httpd_req_t* req);
};

#endif  // NOTIFY_HTTP_SERVER_H
