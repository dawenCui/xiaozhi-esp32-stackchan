// main/cgtn_player.h —— 直播状态机(纯逻辑,无 IDF 依赖)。
// 只决定"处于哪个状态、下一步动作、退避多久";真正拉流/解码/写音频由 worker 执行。
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CGTN_RETRY_DELAY_LEVELS 5

typedef enum {
    CGTN_STATE_CONNECTING = 0,  // 等 Wi-Fi 就绪
    CGTN_STATE_BUFFERING,       // 拉列表/起播缓冲
    CGTN_STATE_PLAYING,
    CGTN_STATE_PAUSED,
    CGTN_STATE_RECONNECTING,  // 等退避计时后重试
    CGTN_STATE_ERROR,         // 需要用户干预(未配置 Wi-Fi)
} cgtn_state_t;

typedef enum {
    CGTN_EV_WIFI_UP = 0,
    CGTN_EV_WIFI_DOWN,
    CGTN_EV_PLAYLIST_FAIL,
    CGTN_EV_SEGMENT_FAIL,
    CGTN_EV_DECODE_FAIL,
    CGTN_EV_PLAYING_STARTED,
    CGTN_EV_PAUSE,
    CGTN_EV_RESUME,
    CGTN_EV_RESTART,  // 切频道
    CGTN_EV_RETRY_TICK,
    CGTN_EV_NO_CREDENTIALS,
    CGTN_EV_CREDENTIALS_SET,
} cgtn_event_t;

typedef enum {
    CGTN_ACT_NONE = 0,
    CGTN_ACT_START_STREAM,  // 起一条流(拉列表→解码→出声)
    CGTN_ACT_STOP_AUDIO,    // 关闭 HTTP/解码器,停止出声
} cgtn_action_t;

typedef struct {
    cgtn_state_t state;
    uint8_t retry;        // 连续失败次数,PLAYING_STARTED 归零
    uint32_t backoff_ms;  // 本次进入 RECONNECTING 的等待时长
} cgtn_player_t;

typedef struct {
    cgtn_action_t action;
    uint32_t delay_ms;  // >0 时 worker 需要安排一次 EV_RETRY_TICK
} cgtn_player_step_t;

void cgtn_player_init(cgtn_player_t* p);

cgtn_player_step_t cgtn_player_handle(cgtn_player_t* p, cgtn_event_t ev);

// 第 attempts 次连续失败后的退避(1s/2s/4s/8s/15s,封顶 15s)。
uint32_t cgtn_player_backoff_ms(uint8_t attempts);

#ifdef __cplusplus
}
#endif
