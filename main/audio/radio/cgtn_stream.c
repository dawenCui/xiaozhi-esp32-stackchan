// main/audio/radio/cgtn_stream.c —— 电台直播引擎(拉流任务 → 解复用 + 解码任务 → PCM 出口回调)。
// 支持三种源:HLS + TS/AAC(CGTN)、HLS + ADTS/AAC(VOA)、连续 ICY + MP3(BBC/NPR)。
// 控制任务持有状态机,接收按键/网络事件。
//
// 为什么拆两个任务:分片边界必须换 HTTP 请求(含潜在的 TCP 重连),若下载与播放串行,
// 每次换片都会饿死 I2S DMA(仅 30ms 深度),产生周期性断音。拉流任务先跑进 20KB 环形
// 缓冲(96kbps 约 1.7s、128kbps AAC 约 1.3s 音频),解码任务按实时速度消费,握手开销与
// 网络抖动被缓冲区吸收。
// 容量权衡(真机实测):16KB 时 NPR 96kbps 只剩 1.3s,晚高峰跨境链路低谷缓冲反复穿底
// 跳音;加到 24KB 后播放期堆最大连续块从 ~14KB 降到 3.5KB,esp_http_client 的分块接收
// 缓冲(约 4KB)分配失败、致 HLS 分片重连;折中取 20KB:首帧解码所需 ~35.5KB 连续块
// 仍有富余,播放期最大连续块 ~8KB,HTTP 分配安全。上限参考:32KB 时首帧解码失败。
#include "cgtn_stream.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cgtn_adts.h"
#include "cgtn_channels.h"
#include "cgtn_hls.h"
#include "cgtn_mp3.h"
#include "cgtn_ts.h"
#include "esp_aac_dec.h"
#include "esp_ae_rate_cvt.h"
#include "esp_mp3_dec.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

static const char *TAG = "cgtn_stream";

// 96kbps MP3(NPR)消耗 12KB/s,16KB 只有约 1.3 秒抗抖动余量;实测跨境
// 链路低谷时缓冲反复穿底到 0(连续十余秒欠载)导致跳音,加到 20KB 约
// 1.7 秒。24KB 实测压缩 HLS 路径的堆余量(见文件头权衡说明),取 20KB。
#define CGTN_STREAM_BUF_BYTES (20 * 1024)
#define HTTP_TIMEOUT_MS 8000
// 僵死连接看门狗:跨境高 RTT 链路上,tiny-window TCP 一旦在慢启动早期吃到
// 丢包,会塌缩到 cwnd=1 并按 RTO 退避涓流(实测同一时段:新连接稳定
// 15~18KB/s,而坏连接终生卡在 3~5KB/s 且永不恢复;双连接并行会互相拖累
// 只剩 3~9KB/s,不可取)。连接速率在 10 秒窗口内低于"近期分片码率的一半"
// (下限 4KB/s)即判定僵死:断开重连并用 Range 从已收字节续传,重新抽签。
// 窗口不能太短:Mac 冷连接实测前几秒也只有 ~18KB/s,6 秒窗口会误杀正在
// 慢启动爬坡的健康连接,导致"杀连接-重新爬坡-再被杀"的自伤循环。
#define STALL_WINDOW_US (10 * 1000000LL)
#define STALL_MIN_BPS (4 * 1024)
#define SEG_RESUME_ATTEMPTS 2
#define WORKER_STOP_TIMEOUT_MS 8000
// 打开全屏设置浮层要等 worker 停止(解码器释放约 94KB 连续堆)后才能建界面。
#define SUSPEND_ACK_TIMEOUT_MS 3000
// 首播前先攒一段数据再开始解码/写 I2S:推送初始化、列表与首片下载的
// 抖动由这段缓冲吸收,避免刚开机就欠载。超时兜底,慢网也能起播。
#define PREBUF_BYTES (8 * 1024)
#define PREBUF_TIMEOUT_US (1500 * 1000)
// 初始 PCM 缓冲只需容纳一帧 AAC-LC(1024 样本 × 2ch × 2B = 4096B)。
// 更大的帧由 BUFF_NOT_ENOUGH 路径扩容;初始值小一些,首帧解码时堆里
// 才留得出 AAC 解码器需要的 35,460B 连续块(真机实测)。
#define PCM_INIT_BYTES 4096
#define PCM_MAX_BYTES 65536

typedef struct {
    uint8_t channel;
    uint8_t gen;
} fetch_ctx_t;

static StreamBufferHandle_t s_buf;
// 拉流工作区整体迁到 PSRAM(radio_stream_init 里 heap_caps_malloc 一次),
// boot 期不再占内部 SRAM。I/O 缓冲仍不能放任务栈:fetch 任务栈只有 6KB,
// HTTP/TCP 调用链较深,2KB 级栈缓冲曾在真机上触发栈溢出(溢出还会踩坏
// 相邻堆块)。同一时刻只有一个拉流任务,工作区复用安全。
typedef struct {
    uint8_t io[2048];                      // HLS 下载 / ICY 读取的 I/O 缓冲
    char pl[4096];                         // 播放列表文本
    cgtn_hls_playlist_t playlist;          // 解析后的分片列表
    char seg_url[CGTN_HLS_URI_MAX + 128];  // 拼接后的分片 URL
} radio_ws_t;
static radio_ws_t* s_ws;
static SemaphoreHandle_t s_ack_fetch;
static SemaphoreHandle_t s_ack_audio;
static SemaphoreHandle_t s_dec_ready;
static TaskHandle_t s_fetch_task;
static TaskHandle_t s_audio_task;

static volatile bool s_run;
static volatile uint8_t s_gen;
static bool s_streaming;
static fetch_ctx_t s_ctx;

static uint8_t s_channel;

// 出口回调（由 radio_broadcast.cc 注入）
static radio_pcm_sink_t s_sink;
static radio_fail_notify_t s_fail_cb;
static radio_playing_t s_playing_cb;

// ---------------------------------------------------------------------------
// 事件出口：起播/失败经回调交给 radio_broadcast.cc 的状态机
// ---------------------------------------------------------------------------
typedef enum {
    MSG_EVT_PLAYING = 1,
    MSG_EVT_FETCH_FAIL,
    MSG_EVT_AUDIO_FAIL,
} msg_type_t;

static void post_msg(uint8_t type, uint8_t value, uint8_t gen) {
    (void)value;
    (void)gen;
    if (type == MSG_EVT_PLAYING) {
        if (s_playing_cb) s_playing_cb();
    } else if (type == MSG_EVT_FETCH_FAIL) {
        if (s_fail_cb) s_fail_cb(RADIO_FAIL_FETCH);
    } else if (type == MSG_EVT_AUDIO_FAIL) {
        if (s_fail_cb) s_fail_cb(RADIO_FAIL_DECODE);
    }
}

// ---------------------------------------------------------------------------
// HTTP
// ---------------------------------------------------------------------------
// ICY 响应头经事件回调捕获(ICY 头不属于 HTTP 标准,IDF 不存入 header 列表)。
static struct {
    int metaint;
    char br[16];
    char name[64];
} s_icy;

static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
    if (evt->event_id != HTTP_EVENT_ON_HEADER || !evt->header_key || !evt->header_value) {
        return ESP_OK;
    }
    if (strcasecmp(evt->header_key, "icy-metaint") == 0) {
        s_icy.metaint = atoi(evt->header_value);
    } else if (strcasecmp(evt->header_key, "icy-br") == 0) {
        strlcpy(s_icy.br, evt->header_value, sizeof(s_icy.br));
    } else if (strcasecmp(evt->header_key, "icy-name") == 0) {
        strlcpy(s_icy.name, evt->header_value, sizeof(s_icy.name));
    }
    return ESP_OK;
}

static esp_http_client_handle_t http_client_new(const char *url) {
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .buffer_size = 4096,
        .keep_alive_enable = true,
        .user_agent = "cgtn-radio/1.0 (esp32c3)",
        .event_handler = http_event_handler,
    };
    return esp_http_client_init(&cfg);
}

static bool playlist_fetch_once(esp_http_client_handle_t client, const char *url) {
    if (esp_http_client_set_url(client, url) != ESP_OK) return false;
    if (esp_http_client_open(client, 0) != ESP_OK) return false;
    if (esp_http_client_fetch_headers(client) < 0) {
        esp_http_client_close(client);
        return false;
    }
    if (esp_http_client_get_status_code(client) != 200) {
        esp_http_client_close(client);
        return false;
    }
    size_t got = 0;
    int n = 0;
    while (got < sizeof(s_ws->pl)) {
        n = esp_http_client_read(client, s_ws->pl + got, (int)(sizeof(s_ws->pl) - got));
        if (n < 0) break;
        if (n == 0) break;
        got += (size_t)n;
    }
    if (n < 0) {
        esp_http_client_close(client);
        return false;
    }
    return cgtn_hls_parse(s_ws->pl, got, &s_ws->playlist) == CGTN_HLS_OK;
}

static void log_heap(const char *when) {
    ESP_LOGI(TAG, "堆内存(%s): free=%u largest=%u", when,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

// 刷新播放列表;失败的连接(常见于服务端关掉了 keep-alive 空闲连接)换新连接重试一次。
static bool playlist_refresh(esp_http_client_handle_t *client, const char *url) {
    if (*client && playlist_fetch_once(*client, url)) return true;
    if (*client) esp_http_client_cleanup(*client);
    *client = http_client_new(url);
    return *client && playlist_fetch_once(*client, url);
}

// 返回 0=完成,1=可重试失败/僵死,2=被停止,3=无法续传(服务器忽略 Range)。
// *bytes 累计本分片已写入环形缓冲的字节数,续传时作为 Range 起点;
// expect_bps 供看门狗判定僵死(取近期分片码率的一半,下限 STALL_MIN_BPS)。
static int segment_download_once(esp_http_client_handle_t client, const char *url,
                                 size_t *bytes, size_t expect_bps) {
    if (esp_http_client_set_url(client, url) != ESP_OK) return 1;
    if (*bytes > 0) {
        char range[32];
        snprintf(range, sizeof(range), "bytes=%u-", (unsigned)*bytes);
        esp_http_client_set_header(client, "Range", range);
    } else {
        // 复用的连接可能残留上一次续传的 Range 头,必须显式清掉,
        // 否则新分片只会收到从中间开始的数据。
        esp_http_client_set_header(client, "Range", NULL);
    }
    if (esp_http_client_open(client, 0) != ESP_OK) return 1;
    if (esp_http_client_fetch_headers(client) < 0) {
        esp_http_client_close(client);
        return 1;
    }
    const int code = esp_http_client_get_status_code(client);
    if (*bytes > 0 && code == 200) {
        // 服务器不支持续传;把半片当整片用会在环形缓冲里造成字节重复,
        // 交给调用方跳过剩余部分(解复用器可从下一片任意字节重同步)。
        esp_http_client_close(client);
        return 3;
    }
    if (code != 200 && code != 206) {
        esp_http_client_close(client);
        return 1;
    }

    size_t wd_min = expect_bps / 2;
    if (wd_min < STALL_MIN_BPS) wd_min = STALL_MIN_BPS;
    const size_t wd_min_bytes = wd_min * (size_t)(STALL_WINDOW_US / 1000000LL);
    int64_t wd_t0 = esp_timer_get_time();
    size_t wd_bytes = 0;

    for (;;) {
        if (!s_run) {
            esp_http_client_close(client);
            return 2;
        }
        int n = esp_http_client_read(client, (char *)s_ws->io, (int)sizeof(s_ws->io));
        if (n < 0) {
            esp_http_client_close(client);
            return 1;
        }
        if (n == 0) break;  // 分片结束,保持连接给下一片
        *bytes += (size_t)n;
        wd_bytes += (size_t)n;
        const int64_t now = esp_timer_get_time();
        if (now - wd_t0 >= STALL_WINDOW_US) {
            if (wd_bytes < wd_min_bytes) {
                ESP_LOGW(TAG, "连接僵死(%u B/%lld ms,阈值 %u B),重连续传",
                         (unsigned)wd_bytes, (long long)((now - wd_t0) / 1000),
                         (unsigned)wd_min_bytes);
                esp_http_client_close(client);
                return 1;
            }
            wd_t0 = now;
            wd_bytes = 0;
        }
        size_t off = 0;
        while (off < (size_t)n) {
            if (!s_run) {
                esp_http_client_close(client);
                return 2;
            }
            off += xStreamBufferSend(s_buf, s_ws->io + off, (size_t)n - off,
                                     pdMS_TO_TICKS(1000));
        }
    }
    return 0;
}

// 返回 0=本片(全部或已被迫截断的剩余部分)处理完,1=客户端不可用(致命),
// 2=被停止。截断时解复用器会自动重同步,下次能对上直播窗口即可。
// 重连复用同一句柄、只重开连接:避免每次 malloc/free 整个客户端造成堆碎片,
// 也省去重复 DNS 解析(跨境链路上 DNS 也会偶发失败)。
static int segment_download(esp_http_client_handle_t *client, const char *url,
                            size_t *bytes, size_t expect_bps, bool *complete) {
    *complete = false;
    for (int attempt = 0; s_run; attempt++) {
        if (!*client) {
            *client = http_client_new(url);
            if (!*client) return 1;
        }
        const int r = segment_download_once(*client, url, bytes, expect_bps);
        if (r == 0) {
            *complete = true;
            return 0;
        }
        if (r == 2 || !s_run) return 2;
        if (r == 3) {
            ESP_LOGW(TAG, "服务器不支持续传,跳过本片剩余部分(已收 %u B)",
                     (unsigned)*bytes);
            return 0;
        }
        if (attempt >= SEG_RESUME_ATTEMPTS) {
            ESP_LOGW(TAG, "重连 %d 次仍失败,跳过本片剩余部分(已收 %u B)",
                     attempt, (unsigned)*bytes);
            return 0;
        }
    }
    return 2;
}

// ---------------------------------------------------------------------------
// 拉流任务
// ---------------------------------------------------------------------------
static void fetch_hls(const fetch_ctx_t *ctx) {
    const cgtn_channel_t *channel = &CGTN_CHANNELS[ctx->channel];
    esp_http_client_handle_t client = http_client_new(channel->url);
    bool ok = client != NULL;
    bool have_next = false;
    bool has_last = false;
    uint64_t last_seq = 0;
    size_t index = 0;
    // 看门狗用的码率估计:每片完成后按 字节数/目标时长 更新。
    size_t expect_bps = 12 * 1024;

    if (!ok) {
        ESP_LOGE(TAG, "HTTP 客户端创建失败");
        post_msg(MSG_EVT_FETCH_FAIL, 0, ctx->gen);
    } else if (!playlist_refresh(&client, channel->url)) {
        ESP_LOGE(TAG, "播放列表拉取失败");
        log_heap("列表失败");
        ok = false;
        post_msg(MSG_EVT_FETCH_FAIL, 0, ctx->gen);
    } else {
        const cgtn_hls_next_t start = cgtn_hls_next(&s_ws->playlist, false, 0);
        index = start.index;
        have_next = true;
        ESP_LOGI(TAG, "开流: %s, %u 个分片,从序 %llu 起播", channel->name,
                 (unsigned)s_ws->playlist.count,
                 (unsigned long long)cgtn_hls_seg_seq(&s_ws->playlist, index));
        log_heap("开流");
    }

    while (ok && s_run) {
        if (!have_next) {
            // 已追平:第一轮立即刷新,之后每 4×300ms 刷新一次。不能先空等:
            // 环形缓冲只有约 1～2 秒,空等 1.2 秒会抽干缓冲造成周期性断音,
            // 且每次空等都会让拉流位置累积落后,约 70 秒跌出 9 秒播放窗口
            // 触发跳片(真机日志实测)。
            int waits = 0;
            while (s_run && !have_next) {
                if (waits > 0) {
                    vTaskDelay(pdMS_TO_TICKS(300));
                    if (waits < 4) {
                        waits++;
                        continue;
                    }
                }
                waits = 1;
                if (!playlist_refresh(&client, channel->url)) {
                    ESP_LOGW(TAG, "追平阶段刷新列表失败");
                    ok = false;
                    post_msg(MSG_EVT_FETCH_FAIL, 0, ctx->gen);
                    break;
                }
                const cgtn_hls_next_t n = cgtn_hls_next(&s_ws->playlist, true, last_seq);
                if (n.action == CGTN_HLS_NEXT_PLAY) {
                    have_next = true;
                    index = n.index;
                } else if (n.action == CGTN_HLS_NEXT_JUMP) {
                    ESP_LOGW(TAG, "落后于直播窗口,跳到序 %llu",
                             (unsigned long long)cgtn_hls_seg_seq(&s_ws->playlist, n.index));
                    have_next = true;
                    index = n.index;
                }
            }
            if (!ok || !s_run) break;
        }

        if (!cgtn_hls_resolve_uri(channel->url, s_ws->playlist.uris[index],
                                  s_ws->seg_url, sizeof(s_ws->seg_url))) {
            ESP_LOGE(TAG, "分片 URL 拼接失败");
            post_msg(MSG_EVT_FETCH_FAIL, 0, ctx->gen);
            break;
        }
        size_t seg_bytes = 0;
        bool complete = false;
        const int64_t seg_t0 = esp_timer_get_time();
        const int res = segment_download(&client, s_ws->seg_url, &seg_bytes,
                                         expect_bps, &complete);
        if (res == 2 || !s_run) break;
        if (res == 1) {
            ESP_LOGW(TAG, "分片下载失败: %s", s_ws->seg_url);
            log_heap("分片失败");
            post_msg(MSG_EVT_FETCH_FAIL, 0, ctx->gen);
            break;
        }
        ESP_LOGI(TAG, "分片 %u B / %lld ms%s", (unsigned)seg_bytes,
                 (long long)((esp_timer_get_time() - seg_t0) / 1000),
                 complete ? "" : "(截断)");
        if (complete && s_ws->playlist.target_duration_s > 0) {
            expect_bps = seg_bytes / (size_t)s_ws->playlist.target_duration_s;
            if (expect_bps < 4 * 1024) expect_bps = 4 * 1024;
        }

        last_seq = cgtn_hls_seg_seq(&s_ws->playlist, index);
        has_last = true;
        const cgtn_hls_next_t n = cgtn_hls_next(&s_ws->playlist, has_last, last_seq);
        if (n.action == CGTN_HLS_NEXT_PLAY) {
            index = n.index;
        } else if (n.action == CGTN_HLS_NEXT_JUMP) {
            ESP_LOGW(TAG, "窗口已滑动,跳过到序 %llu",
                     (unsigned long long)cgtn_hls_seg_seq(&s_ws->playlist, n.index));
            index = n.index;
        } else {
            have_next = false;
        }
    }

    if (client) esp_http_client_cleanup(client);
}

// 连续 ICY 流(BBC / NPR):没有分片边界,连接断开即整轮失败,由状态机退避重连。
// icy-metaint>0 时按协议剥离穿插的元数据块,实测两个目标台都未启用。
static void fetch_icy(const fetch_ctx_t *ctx) {
    const cgtn_channel_t *channel = &CGTN_CHANNELS[ctx->channel];
    memset(&s_icy, 0, sizeof(s_icy));
    esp_http_client_handle_t client = http_client_new(channel->url);
    bool ok = client != NULL;
    if (ok && esp_http_client_open(client, 0) != ESP_OK) ok = false;
    if (ok && esp_http_client_fetch_headers(client) < 0) ok = false;
    if (ok && esp_http_client_get_status_code(client) != 200) ok = false;
    if (!ok) {
        ESP_LOGE(TAG, "ICY 连接失败: %s", channel->url);
        log_heap("ICY 失败");
        if (client) esp_http_client_cleanup(client);
        post_msg(MSG_EVT_FETCH_FAIL, 0, ctx->gen);
        return;
    }
    if (s_icy.metaint < 0) s_icy.metaint = 0;
    ESP_LOGI(TAG, "ICY 流: %s, %s kbps, metaint=%d",
             s_icy.name[0] ? s_icy.name : "-", s_icy.br[0] ? s_icy.br : "-", s_icy.metaint);

    const int metaint = s_icy.metaint;
    size_t audio_left = metaint > 0 ? (size_t)metaint : 0;
    size_t meta_left = 0;
    bool meta_len_pending = false;
    // 元数据剥离缓冲按需分配:目标台均未启用 metadata,不为罕见路径常驻 2KB。
    uint8_t *meta_buf = NULL;
    if (metaint > 0) {
        meta_buf = malloc(sizeof(s_ws->io));
        if (!meta_buf) {
            ESP_LOGE(TAG, "ICY 元数据缓冲分配失败");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            post_msg(MSG_EVT_FETCH_FAIL, 0, ctx->gen);
            return;
        }
    }
    // 僵死连接看门狗(ICy 无分片边界,思路同 HLS 的 segment 看门狗):
    // 按 ICY 头码率的一半判定,未知码率时用 3KB/s 下限。
    const int icy_kbps = atoi(s_icy.br);
    size_t wd_min = icy_kbps > 0 ? (size_t)icy_kbps * 62 : 3 * 1024;
    const size_t wd_min_bytes = wd_min * (size_t)(STALL_WINDOW_US / 1000000LL);
    int64_t wd_t0 = esp_timer_get_time();
    size_t wd_bytes = 0;
    while (s_run) {
        const int n = esp_http_client_read(client, (char *)s_ws->io, (int)sizeof(s_ws->io));
        if (n < 0) {
            ESP_LOGW(TAG, "ICY 读取失败");
            post_msg(MSG_EVT_FETCH_FAIL, 0, ctx->gen);
            break;
        }
        if (n == 0) {
            ESP_LOGW(TAG, "ICY 流结束");
            post_msg(MSG_EVT_FETCH_FAIL, 0, ctx->gen);
            break;
        }
        wd_bytes += (size_t)n;
        const int64_t now = esp_timer_get_time();
        if (now - wd_t0 >= STALL_WINDOW_US) {
            if (wd_bytes < wd_min_bytes) {
                ESP_LOGW(TAG, "ICY 连接僵死(%u B/%lld ms),重连",
                         (unsigned)wd_bytes, (long long)((now - wd_t0) / 1000));
                post_msg(MSG_EVT_FETCH_FAIL, 0, ctx->gen);
                break;
            }
            wd_t0 = now;
            wd_bytes = 0;
        }
        const uint8_t *audio = s_ws->io;
        size_t send_len = (size_t)n;
        if (metaint > 0) {
            send_len = 0;
            for (int i = 0; i < n; i++) {
                if (meta_left) {
                    if (--meta_left == 0) audio_left = (size_t)metaint;
                    continue;
                }
                if (meta_len_pending) {
                    meta_left = (size_t)s_ws->io[i] * 16u;
                    meta_len_pending = false;
                    if (meta_left == 0) audio_left = (size_t)metaint;
                    continue;
                }
                meta_buf[send_len++] = s_ws->io[i];
                if (--audio_left == 0) meta_len_pending = true;
            }
            audio = meta_buf;
        }
        size_t off = 0;
        int64_t send_block_us = 0;
        while (off < send_len && s_run) {
            const int64_t s_t0 = esp_timer_get_time();
            off += xStreamBufferSend(s_buf, audio + off, send_len - off,
                                     pdMS_TO_TICKS(1000));
            send_block_us += esp_timer_get_time() - s_t0;
        }
        // ring 满造成的发送阻塞是消费背压,不是网络僵死:把阻塞时长移出看门狗窗口
        wd_t0 += send_block_us;
    }
    free(meta_buf);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
}

static void fetch_task(void *arg) {
    const fetch_ctx_t *ctx = arg;
    if (CGTN_CHANNELS[ctx->channel].format == CGTN_FMT_ICY_MP3) {
        fetch_icy(ctx);
    } else {
        fetch_hls(ctx);
    }
    xSemaphoreGive(s_ack_fetch);
    vTaskSuspend(NULL);
}

// ---------------------------------------------------------------------------
// 解码任务
// ---------------------------------------------------------------------------
typedef struct {
    void *dec;
    esp_audio_err_t (*decode)(void *dec, esp_audio_dec_in_raw_t *raw,
                              esp_audio_dec_out_frame_t *frame, esp_audio_dec_info_t *info);
    uint8_t *pcm;
    size_t cap;
    uint32_t rate;
    uint8_t src_channels;  // 解码器输出声道数(通常 2),再降混为 1 声道播放
    bool configured;
    bool started;
    bool failed;
    esp_ae_rate_cvt_handle_t cvt;
    uint8_t *cvt_out;
    size_t cvt_cap;
    uint32_t err_streak;
    uint32_t frames;
    uint64_t decode_us;
} audio_run_t;

static bool pcm_reserve(audio_run_t *a, size_t need) {
    if (need <= a->cap) return true;
    if (need > PCM_MAX_BYTES) return false;
    uint8_t *p = realloc(a->pcm, need);
    if (!p) return false;
    a->pcm = p;
    a->cap = need;
    return true;
}

static bool cvt_reserve(audio_run_t *a, size_t need) {
    if (need <= a->cvt_cap) return true;
    uint8_t *p = realloc(a->cvt_out, need);
    if (!p) return false;
    a->cvt_out = p;
    a->cvt_cap = need;
    return true;
}

static bool audio_configure(audio_run_t *a, uint32_t rate, uint8_t src_channels) {
    if (rate < 8000 || rate > 96000 || (src_channels != 1 && src_channels != 2)) return false;
    // 扬声器输出固定在 RADIO_OUTPUT_RATE：解码帧降混单声道后，非 24 kHz 的
    // 源（CGTN 48k / NPR 44.1k）在这里建重采样器。
    a->rate = rate;
    a->src_channels = src_channels;
    if (rate != RADIO_OUTPUT_RATE) {
        esp_ae_rate_cvt_cfg_t cfg = {
            .src_rate = rate,
            .dest_rate = RADIO_OUTPUT_RATE,
            .channel = 1,
            .bits_per_sample = ESP_AUDIO_BIT16,
            .complexity = 2,
            .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,
        };
        if (esp_ae_rate_cvt_open(&cfg, &a->cvt) != ESP_OK || a->cvt == nullptr) {
            ESP_LOGE(TAG, "重采样器创建失败(%u -> %u Hz)", (unsigned)rate,
                     (unsigned)RADIO_OUTPUT_RATE);
            return false;
        }
    }
    a->configured = true;
    return true;
}

// 原地把交织 int16 立体声降混为单声道,返回新的字节数(原地压缩,升序安全)。
static size_t downmix_mono(uint8_t *buf, size_t bytes) {
    if (bytes < 4) return 0;
    int16_t *s = (int16_t *)buf;
    const size_t frames = bytes / 4;
    for (size_t i = 0; i < frames; i++) {
        s[i] = (int16_t)(((int32_t)s[i * 2] + (int32_t)s[i * 2 + 1]) / 2);
    }
    return frames * 2;
}

// 解复用回调:每次进来恰好一个完整帧(ADTS 或 MP3)。
static void decode_frame(const uint8_t *frame, size_t len, void *arg) {
    audio_run_t *a = arg;
    if (a->failed) return;
    esp_audio_dec_in_raw_t raw = {
        .buffer = (uint8_t *)frame,
        .len = (uint32_t)len,
        .consumed = 0,
        .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
    };
    esp_audio_dec_out_frame_t out = { .buffer = a->pcm, .len = (uint32_t)a->cap };
    esp_audio_dec_info_t info = { 0 };
    const int64_t t0 = esp_timer_get_time();
    esp_audio_err_t r = a->decode(a->dec, &raw, &out, &info);
    if (r == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
        const size_t need = out.needed_size > a->cap * 2 ? out.needed_size : a->cap * 2;
        if (!pcm_reserve(a, need)) {
            ESP_LOGE(TAG, "PCM 输出缓冲扩容失败");
            a->failed = true;
            return;
        }
        raw.consumed = 0;
        out.buffer = a->pcm;
        out.len = (uint32_t)a->cap;
        r = a->decode(a->dec, &raw, &out, &info);
    }
    a->decode_us += (uint64_t)(esp_timer_get_time() - t0);
    if (++a->frames >= 100) {
        ESP_LOGI(TAG, "解码: %llu us/帧, 缓冲 %u B",
                 (unsigned long long)(a->decode_us / a->frames),
                 (unsigned)xStreamBufferBytesAvailable(s_buf));
        a->frames = 0;
        a->decode_us = 0;
    }
    if (r != ESP_AUDIO_ERR_OK || out.decoded_size == 0) {
        a->err_streak++;
        if (a->err_streak == 1) {
            ESP_LOGW(TAG, "音频帧解码失败(0x%x),跳过坏帧", (unsigned)r);
            log_heap("解码失败");
        }
        if (a->err_streak > 200) {
            ESP_LOGE(TAG, "连续 %u 帧解码失败,停止本轮", (unsigned)a->err_streak);
            a->failed = true;
        }
        return;
    }
    a->err_streak = 0;
    if (!a->configured) {
        if (!audio_configure(a, info.sample_rate, info.channel)) {
            a->failed = true;
            return;
        }
        ESP_LOGI(TAG, "音频参数: %u Hz / %u ch -> 1 ch / %u bit", (unsigned)info.sample_rate,
                 (unsigned)info.channel, (unsigned)info.bits_per_sample);
    }
    size_t pcm_bytes = out.decoded_size;
    if (a->src_channels == 2) {
        pcm_bytes = downmix_mono(a->pcm, pcm_bytes);
        if (pcm_bytes == 0) return;
    }
    const uint8_t *out_buf = a->pcm;
    size_t out_bytes = pcm_bytes;
    if (a->cvt != nullptr) {
        const uint32_t in_samples = (uint32_t)(pcm_bytes / sizeof(int16_t));
        uint32_t max_out = 0;
        esp_ae_rate_cvt_get_max_out_sample_num(a->cvt, in_samples, &max_out);
        if (!cvt_reserve(a, (size_t)max_out * sizeof(int16_t))) {
            ESP_LOGE(TAG, "PCM 重采样缓冲扩容失败");
            a->failed = true;
            return;
        }
        uint32_t out_samples = max_out;
        esp_ae_rate_cvt_process(a->cvt, (esp_ae_sample_t)a->pcm, in_samples,
                                (esp_ae_sample_t)a->cvt_out, &out_samples);
        out_buf = a->cvt_out;
        out_bytes = (size_t)out_samples * sizeof(int16_t);
    }
    if (s_sink == nullptr || !s_sink(out_buf, out_bytes, RADIO_OUTPUT_RATE)) {
        ESP_LOGW(TAG, "PCM 出口拒收,结束本轮");
        a->failed = true;
        return;
    }
    if (!a->started) {
        a->started = true;
        post_msg(MSG_EVT_PLAYING, 0, s_gen);
    }
}

static void audio_task(void *arg) {
    (void)arg;
    const uint8_t gen = s_gen;
    const cgtn_channel_fmt_t fmt = CGTN_CHANNELS[s_channel].format;
    audio_run_t a = { 0 };
    a.cap = PCM_INIT_BYTES;
    a.pcm = malloc(a.cap);
    cgtn_ts_t *ts = NULL;
    cgtn_adts_t *adts = NULL;
    cgtn_mp3_t *mp3 = NULL;
    bool ok = a.pcm != NULL;
    if (ok) {
        if (fmt == CGTN_FMT_HLS_TS_AAC) {
            ts = cgtn_ts_new();
            ok = ts != NULL;
        } else if (fmt == CGTN_FMT_HLS_ADTS) {
            adts = cgtn_adts_new();
            ok = adts != NULL;
        } else {
            mp3 = cgtn_mp3_new();
            ok = mp3 != NULL;
        }
    }
    if (ok) {
        // MP3 解码器同样要先于拉流任务分配(见 start_workers),避免连续堆被挤占。
        if (fmt == CGTN_FMT_ICY_MP3) {
            a.decode = esp_mp3_dec_decode;
            ok = esp_mp3_dec_open(NULL, 0, &a.dec) == ESP_AUDIO_ERR_OK;
        } else {
            a.decode = esp_aac_dec_decode;
            ok = esp_aac_dec_open(NULL, 0, &a.dec) == ESP_AUDIO_ERR_OK;
        }
        if (!ok) a.dec = NULL;
    }
    if (!ok) {
        ESP_LOGE(TAG, "解码器初始化失败");
        log_heap("解码器失败");
    }
    xSemaphoreGive(s_dec_ready);

    bool pid_logged = false;
    bool prebuffered = false;
    const int64_t start_us = esp_timer_get_time();
    uint8_t in[2048];
    while (ok && s_run && !a.failed) {
        if (!prebuffered) {
            const size_t avail = xStreamBufferBytesAvailable(s_buf);
            if (avail >= PREBUF_BYTES ||
                esp_timer_get_time() - start_us >= PREBUF_TIMEOUT_US) {
                prebuffered = true;
                ESP_LOGI(TAG, "预缓冲 %u B,开始解码", (unsigned)avail);
            } else {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
        }
        const size_t n = xStreamBufferReceive(s_buf, in, sizeof(in), pdMS_TO_TICKS(500));
        if (n == 0) continue;
        bool fed = true;
        if (ts) {
            fed = cgtn_ts_feed(ts, in, n, decode_frame, &a);
        } else if (adts) {
            fed = cgtn_adts_feed(adts, in, n, decode_frame, &a);
        } else {
            fed = cgtn_mp3_feed(mp3, in, n, decode_frame, &a);
        }
        if (!fed) {
            ESP_LOGE(TAG, "解复用缓冲分配失败");
            a.failed = true;
            break;
        }
        if (ts && !pid_logged && cgtn_ts_audio_pid(ts) != CGTN_TS_PID_NONE) {
            pid_logged = true;
            ESP_LOGI(TAG, "TS 音频 PID: %u", (unsigned)cgtn_ts_audio_pid(ts));
        }
    }

    if (a.dec) {
        if (fmt == CGTN_FMT_ICY_MP3) {
            esp_mp3_dec_close(a.dec);
        } else {
            esp_aac_dec_close(a.dec);
        }
    }
    cgtn_ts_delete(ts);
    cgtn_adts_delete(adts);
    cgtn_mp3_delete(mp3);
    if (a.cvt) esp_ae_rate_cvt_close(a.cvt);
    free(a.cvt_out);
    free(a.pcm);
    if (!ok || a.failed) post_msg(MSG_EVT_AUDIO_FAIL, 0, gen);
    xSemaphoreGive(s_ack_audio);
    vTaskSuspend(NULL);
}

static void drain_sem(SemaphoreHandle_t sem) {
    while (xSemaphoreTake(sem, 0) == pdTRUE) {
    }
}

static void start_workers(void) {
    s_gen++;
    s_ctx.channel = s_channel;
    s_ctx.gen = s_gen;
    xStreamBufferReset(s_buf);
    drain_sem(s_ack_fetch);
    drain_sem(s_ack_audio);
    drain_sem(s_dec_ready);
    s_run = true;
    s_fetch_task = NULL;
    s_audio_task = NULL;
    s_streaming = true;

    // 解码器要 ~52KB 连续堆,必须赶在拉流任务的大批内存(HTTP 缓冲、TS 缓冲等
    // 约 30KB+)之前分配:先起解码任务,等它完成解码器打开,再起拉流任务。
    // 8 KB 栈:任务内有 2 KB 输入缓冲,首次解码后还会经 vfprintf 走 USB 串口
    // 打印"音频参数";4 KB 栈实测在该日志处栈溢出(Stack protection fault)。
    if (xTaskCreate(audio_task, "cgtn_audio", 8192, NULL, 6, &s_audio_task) != pdPASS) {
        ESP_LOGE(TAG, "解码任务创建失败");
        s_audio_task = NULL;
        s_run = false;
        s_streaming = false;
        post_msg(MSG_EVT_AUDIO_FAIL, 0, s_gen);
        return;
    }
    if (xSemaphoreTake(s_dec_ready, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGW(TAG, "解码器就绪等待超时,继续启动拉流");
    }
    if (xTaskCreate(fetch_task, "cgtn_fetch", 6144, &s_ctx, 5, &s_fetch_task) != pdPASS) {
        ESP_LOGE(TAG, "拉流任务创建失败");
        s_fetch_task = NULL;
        s_run = false;
        (void)xSemaphoreTake(s_ack_audio, pdMS_TO_TICKS(WORKER_STOP_TIMEOUT_MS));
        if (s_audio_task) vTaskDelete(s_audio_task);
        s_audio_task = NULL;
        s_streaming = false;
        xStreamBufferReset(s_buf);
        return;
    }
}

static void stop_workers(void) {
    if (!s_streaming) return;
    s_run = false;
    s_gen++;  // 使在途 worker 事件失效
    const bool fetch_ok = xSemaphoreTake(s_ack_fetch, pdMS_TO_TICKS(WORKER_STOP_TIMEOUT_MS)) == pdTRUE;
    const bool audio_ok = xSemaphoreTake(s_ack_audio, pdMS_TO_TICKS(WORKER_STOP_TIMEOUT_MS)) == pdTRUE;
    if (s_fetch_task) vTaskDelete(s_fetch_task);
    if (s_audio_task) vTaskDelete(s_audio_task);
    s_fetch_task = s_audio_task = NULL;
    s_streaming = false;
    if (!fetch_ok) ESP_LOGE(TAG, "拉流任务停止超时,已强制删除");
    if (!audio_ok) ESP_LOGE(TAG, "解码任务停止超时,已强制删除");
    xStreamBufferReset(s_buf);
}

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------
esp_err_t radio_stream_init(radio_pcm_sink_t sink, radio_fail_notify_t fail,
                            radio_playing_t playing) {
    s_sink = sink;
    s_fail_cb = fail;
    s_playing_cb = playing;
    if (s_buf != nullptr) return ESP_OK;
    if (s_ws == nullptr) {
        s_ws = heap_caps_malloc(sizeof(radio_ws_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_ws == nullptr) {
            ESP_LOGW(TAG, "工作区 PSRAM 分配失败,回退内部 RAM");
            s_ws = heap_caps_malloc(sizeof(radio_ws_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
    }
    if (s_ws == nullptr) {
        ESP_LOGE(TAG, "电台引擎资源创建失败");
        return ESP_ERR_NO_MEM;
    }
    s_ack_fetch = xSemaphoreCreateBinary();
    s_ack_audio = xSemaphoreCreateBinary();
    s_dec_ready = xSemaphoreCreateBinary();
    s_buf = xStreamBufferCreateWithCaps(CGTN_STREAM_BUF_BYTES, 1024, MALLOC_CAP_SPIRAM);
    if (s_buf == nullptr) {
        ESP_LOGW(TAG, "流缓冲 PSRAM 分配失败,回退内部 RAM");
        s_buf = xStreamBufferCreate(CGTN_STREAM_BUF_BYTES, 1024);
    }
    if (!s_ack_fetch || !s_ack_audio || !s_dec_ready || !s_buf) {
        ESP_LOGE(TAG, "电台引擎资源创建失败");
        return ESP_ERR_NO_MEM;
    }
    log_heap("引擎就绪");
    return ESP_OK;
}

esp_err_t radio_stream_start(uint8_t channel) {
    if (channel >= CGTN_CHANNEL_COUNT) return ESP_ERR_INVALID_ARG;
    if (s_buf == nullptr) return ESP_ERR_INVALID_STATE;
    s_channel = channel;
    start_workers();
    return s_streaming ? ESP_OK : ESP_FAIL;
}

void radio_stream_stop(void) {
    stop_workers();
}

bool radio_stream_running(void) {
    return s_streaming;
}
