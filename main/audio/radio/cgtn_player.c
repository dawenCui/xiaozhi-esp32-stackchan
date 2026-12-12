// main/cgtn_player.c —— 直播状态机,见 cgtn_player.h。
#include "cgtn_player.h"

static const uint32_t RETRY_DELAYS_MS[CGTN_RETRY_DELAY_LEVELS] = {
    1000, 2000, 4000, 8000, 15000,
};

uint32_t cgtn_player_backoff_ms(uint8_t attempts) {
    if (attempts == 0)
        return RETRY_DELAYS_MS[0];
    uint8_t i = attempts > CGTN_RETRY_DELAY_LEVELS ? CGTN_RETRY_DELAY_LEVELS : attempts;
    return RETRY_DELAYS_MS[i - 1];
}

void cgtn_player_init(cgtn_player_t* p) {
    p->state = CGTN_STATE_CONNECTING;
    p->retry = 0;
    p->backoff_ms = 0;
}

static cgtn_player_step_t enter_retry(cgtn_player_t* p) {
    p->state = CGTN_STATE_RECONNECTING;
    if (p->retry < UINT8_MAX)
        p->retry++;
    p->backoff_ms = cgtn_player_backoff_ms(p->retry);
    cgtn_player_step_t step = {.action = CGTN_ACT_STOP_AUDIO, .delay_ms = p->backoff_ms};
    return step;
}

cgtn_player_step_t cgtn_player_handle(cgtn_player_t* p, cgtn_event_t ev) {
    cgtn_player_step_t step = {.action = CGTN_ACT_NONE, .delay_ms = 0};

    switch (ev) {
        case CGTN_EV_WIFI_UP:
            if (p->state == CGTN_STATE_CONNECTING || p->state == CGTN_STATE_RECONNECTING) {
                p->state = CGTN_STATE_BUFFERING;
                step.action = CGTN_ACT_START_STREAM;
            }
            break;

        case CGTN_EV_WIFI_DOWN:
            // 暂停是用户意图:网络断了也保持暂停,恢复网络不应擅自开始播放。
            if (p->state == CGTN_STATE_PAUSED)
                break;
            if (p->state != CGTN_STATE_ERROR)
                return enter_retry(p);
            break;

        case CGTN_EV_PLAYLIST_FAIL:
        case CGTN_EV_SEGMENT_FAIL:
        case CGTN_EV_DECODE_FAIL:
            if (p->state == CGTN_STATE_BUFFERING || p->state == CGTN_STATE_PLAYING) {
                return enter_retry(p);
            }
            break;

        case CGTN_EV_PLAYING_STARTED:
            if (p->state == CGTN_STATE_BUFFERING) {
                p->state = CGTN_STATE_PLAYING;
                p->retry = 0;
                p->backoff_ms = 0;
            }
            break;

        case CGTN_EV_PAUSE:
            if (p->state == CGTN_STATE_PLAYING || p->state == CGTN_STATE_BUFFERING) {
                p->state = CGTN_STATE_PAUSED;
                step.action = CGTN_ACT_STOP_AUDIO;
            }
            break;

        case CGTN_EV_RESUME:
            if (p->state == CGTN_STATE_PAUSED) {
                p->state = CGTN_STATE_BUFFERING;
                step.action = CGTN_ACT_START_STREAM;
            }
            break;

        case CGTN_EV_RESTART:
            if (p->state == CGTN_STATE_PLAYING || p->state == CGTN_STATE_BUFFERING ||
                p->state == CGTN_STATE_PAUSED || p->state == CGTN_STATE_RECONNECTING) {
                p->state = CGTN_STATE_BUFFERING;
                step.action = CGTN_ACT_START_STREAM;
            }
            break;

        case CGTN_EV_RETRY_TICK:
            if (p->state == CGTN_STATE_RECONNECTING) {
                p->state = CGTN_STATE_BUFFERING;
                step.action = CGTN_ACT_START_STREAM;
            }
            break;

        case CGTN_EV_NO_CREDENTIALS:
            if (p->state != CGTN_STATE_PAUSED) {
                p->state = CGTN_STATE_ERROR;
                step.action = CGTN_ACT_STOP_AUDIO;
            }
            break;

        case CGTN_EV_CREDENTIALS_SET:
            if (p->state == CGTN_STATE_ERROR)
                p->state = CGTN_STATE_CONNECTING;
            break;
    }

    return step;
}
