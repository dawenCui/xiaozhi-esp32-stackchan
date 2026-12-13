#include "pai_bridge.h"

#include <cstring>
#include <optional>
#include <string>

#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>

#include <cJSON.h>

#include "config.h"
#include "mcp_server.h"

static const char* TAG = "PaiBridge";

namespace {

constexpr int kHttpTimeoutMs = 2000;
constexpr size_t kMaxReplyBytes = 8192;
constexpr const char* kUnreachable = "Pai 不可达，请检查 Mac 上的桥接服务是否已启动";

struct ResponseBuffer {
    std::string data;
    bool overflow = false;
};

esp_err_t OnHttpEvent(esp_http_client_event_t* evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data != nullptr) {
        auto* buf = static_cast<ResponseBuffer*>(evt->user_data);
        if (buf->data.size() + static_cast<size_t>(evt->data_len) > kMaxReplyBytes) {
            buf->overflow = true;
            return ESP_FAIL;
        }
        buf->data.append(static_cast<const char*>(evt->data), evt->data_len);
    }
    return ESP_OK;
}

// 发一次请求并解析 {"reply": "..."}；任何失败返回 nullopt。
std::optional<std::string> Request(esp_http_client_method_t method, const char* path,
                                   const char* json_body) {
    const bool is_post = method == HTTP_METHOD_POST;
    ResponseBuffer buf;
    std::string url = std::string(PAI_BRIDGE_URL) + path;
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.method = method;
    cfg.timeout_ms = kHttpTimeoutMs;
    cfg.event_handler = OnHttpEvent;
    cfg.user_data = &buf;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        ESP_LOGW(TAG, "%s %s init failed", is_post ? "POST" : "GET", path);
        return std::nullopt;
    }
    if (json_body != nullptr) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, json_body, static_cast<int>(strlen(json_body)));
    } else if (is_post) {
        esp_http_client_set_post_field(client, "", 0);
    }
    const int64_t start_us = esp_timer_get_time();
    const esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    const int cost_ms = static_cast<int>((esp_timer_get_time() - start_us) / 1000);
    if (err != ESP_OK || status != 200 || buf.overflow) {
        ESP_LOGW(TAG, "%s %s failed: err=%s status=%d overflow=%d (%d ms)",
                 is_post ? "POST" : "GET", path, esp_err_to_name(err), status, buf.overflow,
                 cost_ms);
        return std::nullopt;
    }
    cJSON* root = cJSON_Parse(buf.data.c_str());
    if (root == nullptr) {
        ESP_LOGW(TAG, "%s %s: invalid JSON (%d ms)", is_post ? "POST" : "GET", path, cost_ms);
        return std::nullopt;
    }
    std::optional<std::string> reply;
    const cJSON* item = cJSON_GetObjectItem(root, "reply");
    if (cJSON_IsString(item) && item->valuestring != nullptr) {
        reply = item->valuestring;
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "%s %s -> 200 (%d ms, reply %d chars)", is_post ? "POST" : "GET", path, cost_ms,
             reply ? static_cast<int>(reply->size()) : -1);
    return reply;
}

std::optional<std::string> Ask(const std::string& task) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return std::nullopt;
    }
    cJSON_AddStringToObject(root, "task", task.c_str());
    char* body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == nullptr) {
        return std::nullopt;
    }
    auto reply = Request(HTTP_METHOD_POST, "/pi/ask", body);
    cJSON_free(body);
    return reply;
}

}  // namespace

void pai_bridge::RegisterMcpTools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool("self.pai.ask",
        "Send a task to Pai, the local AI agent running on the user's Mac (computing, lookup, "
        "writing, operating the computer). Use when the user asks Pai to do something "
        "(让Pai算一下/查一下/写一段). Returns a receipt immediately; the result arrives later "
        "(a bell badge lights up when done). Never claim the result in the same turn; the user "
        "will ask 结果呢 later and you call self.pai.results.",
        PropertyList({Property("task", kPropertyTypeString)}),
        [](const PropertyList& p) -> ReturnValue {
            const auto task = p["task"].value<std::string>();
            ESP_LOGI(TAG, "MCP pai.ask: %.80s", task.c_str());
            return Ask(task).value_or(kUnreachable);
        });

    mcp.AddTool("self.pai.results",
        "Fetch completed Pai task results. Call when the user asks 结果呢/查到了吗/写完了吗 after "
        "self.pai.ask. Reading the results also clears the bell badge.",
        PropertyList(), [](const PropertyList&) -> ReturnValue {
            ESP_LOGI(TAG, "MCP pai.results");
            return Request(HTTP_METHOD_GET, "/pi/results", nullptr).value_or(kUnreachable);
        });

    mcp.AddTool("self.pai.status",
        "Check whether Pai (the Mac-side AI agent) is available and idle. Call when the user asks "
        "Pai在吗/你还好吗/状态.",
        PropertyList(), [](const PropertyList&) -> ReturnValue {
            ESP_LOGI(TAG, "MCP pai.status");
            return Request(HTTP_METHOD_GET, "/pi/status", nullptr).value_or(kUnreachable);
        });

    mcp.AddTool("self.pai.stop",
        "Cancel the currently running Pai task. Call when the user says 停下/别弄了/取消/算了 "
        "while a Pai task is in progress.",
        PropertyList(), [](const PropertyList&) -> ReturnValue {
            ESP_LOGI(TAG, "MCP pai.stop");
            return Request(HTTP_METHOD_POST, "/pi/stop", nullptr).value_or(kUnreachable);
        });
}
