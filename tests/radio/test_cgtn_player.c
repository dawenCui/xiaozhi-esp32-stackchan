// tests/test_cgtn_player.c —— 直播状态机的主机测试(无 IDF 依赖)。
#include <assert.h>
#include <stdio.h>

#include "cgtn_player.h"

int main(void) {
    cgtn_player_t p;
    cgtn_player_init(&p);
    assert(p.state == CGTN_STATE_CONNECTING);

    // 正常起播。
    cgtn_player_step_t s = cgtn_player_handle(&p, CGTN_EV_WIFI_UP);
    assert(p.state == CGTN_STATE_BUFFERING && s.action == CGTN_ACT_START_STREAM);
    s = cgtn_player_handle(&p, CGTN_EV_PLAYING_STARTED);
    assert(p.state == CGTN_STATE_PLAYING && s.action == CGTN_ACT_NONE);
    assert(p.retry == 0);

    // 暂停/继续。
    s = cgtn_player_handle(&p, CGTN_EV_PAUSE);
    assert(p.state == CGTN_STATE_PAUSED && s.action == CGTN_ACT_STOP_AUDIO);
    s = cgtn_player_handle(&p, CGTN_EV_RESUME);
    assert(p.state == CGTN_STATE_BUFFERING && s.action == CGTN_ACT_START_STREAM);
    s = cgtn_player_handle(&p, CGTN_EV_PLAYING_STARTED);
    assert(p.state == CGTN_STATE_PLAYING);

    // 播放中切频道。
    s = cgtn_player_handle(&p, CGTN_EV_RESTART);
    assert(p.state == CGTN_STATE_BUFFERING && s.action == CGTN_ACT_START_STREAM);

    // 网络断:进入退避,计时后重试。
    s = cgtn_player_handle(&p, CGTN_EV_WIFI_DOWN);
    assert(p.state == CGTN_STATE_RECONNECTING);
    assert(s.action == CGTN_ACT_STOP_AUDIO);
    assert(s.delay_ms == 1000 && p.retry == 1);
    s = cgtn_player_handle(&p, CGTN_EV_RETRY_TICK);
    assert(p.state == CGTN_STATE_BUFFERING && s.action == CGTN_ACT_START_STREAM);

    // 连续失败退避递增并封顶 15s(上面的断网已计 1 次,故这里从 2s 起算)。
    s = cgtn_player_handle(&p, CGTN_EV_SEGMENT_FAIL);
    assert(p.state == CGTN_STATE_RECONNECTING && s.delay_ms == 2000 && p.retry == 2);
    cgtn_player_handle(&p, CGTN_EV_RETRY_TICK);
    s = cgtn_player_handle(&p, CGTN_EV_DECODE_FAIL);
    assert(s.delay_ms == 4000 && p.retry == 3);
    cgtn_player_handle(&p, CGTN_EV_RETRY_TICK);
    s = cgtn_player_handle(&p, CGTN_EV_PLAYLIST_FAIL);
    assert(s.delay_ms == 8000 && p.retry == 4);
    cgtn_player_handle(&p, CGTN_EV_RETRY_TICK);
    s = cgtn_player_handle(&p, CGTN_EV_PLAYLIST_FAIL);
    assert(s.delay_ms == 15000 && p.retry == 5);
    cgtn_player_handle(&p, CGTN_EV_RETRY_TICK);
    s = cgtn_player_handle(&p, CGTN_EV_PLAYLIST_FAIL);
    assert(s.delay_ms == 15000 && p.retry == 6);

    // 退避期间 Wi-Fi 自己恢复了:立即重试,不走计时。
    s = cgtn_player_handle(&p, CGTN_EV_WIFI_UP);
    assert(p.state == CGTN_STATE_BUFFERING && s.action == CGTN_ACT_START_STREAM);

    cgtn_player_handle(&p, CGTN_EV_PLAYING_STARTED);
    assert(p.state == CGTN_STATE_PLAYING && p.retry == 0 && p.backoff_ms == 0);

    // 未配置 Wi-Fi:进入 ERROR,等串口配置。
    s = cgtn_player_handle(&p, CGTN_EV_NO_CREDENTIALS);
    assert(p.state == CGTN_STATE_ERROR && s.action == CGTN_ACT_STOP_AUDIO);
    s = cgtn_player_handle(&p, CGTN_EV_CREDENTIALS_SET);
    assert(p.state == CGTN_STATE_CONNECTING && s.action == CGTN_ACT_NONE);
    s = cgtn_player_handle(&p, CGTN_EV_WIFI_UP);
    assert(p.state == CGTN_STATE_BUFFERING);

    // ERROR 下网络事件不应把状态拉回去。
    cgtn_player_handle(&p, CGTN_EV_NO_CREDENTIALS);
    s = cgtn_player_handle(&p, CGTN_EV_WIFI_DOWN);
    assert(p.state == CGTN_STATE_ERROR && s.action == CGTN_ACT_NONE);

    // 暂停中网络断开:保持暂停,恢复网络不应擅自播放。
    cgtn_player_init(&p);
    cgtn_player_handle(&p, CGTN_EV_WIFI_UP);
    cgtn_player_handle(&p, CGTN_EV_PLAYING_STARTED);
    s = cgtn_player_handle(&p, CGTN_EV_PAUSE);
    assert(p.state == CGTN_STATE_PAUSED);
    s = cgtn_player_handle(&p, CGTN_EV_WIFI_DOWN);
    assert(p.state == CGTN_STATE_PAUSED && s.action == CGTN_ACT_NONE);
    s = cgtn_player_handle(&p, CGTN_EV_WIFI_UP);
    assert(p.state == CGTN_STATE_PAUSED && s.action == CGTN_ACT_NONE);
    // 用户主动继续时若网络仍不可用,由 worker 检测后转入重连。
    s = cgtn_player_handle(&p, CGTN_EV_RESUME);
    assert(p.state == CGTN_STATE_BUFFERING && s.action == CGTN_ACT_START_STREAM);

    // 无意义事件不改变状态。
    cgtn_player_init(&p);
    s = cgtn_player_handle(&p, CGTN_EV_RESUME);
    assert(p.state == CGTN_STATE_CONNECTING && s.action == CGTN_ACT_NONE);
    s = cgtn_player_handle(&p, CGTN_EV_PLAYING_STARTED);
    assert(p.state == CGTN_STATE_CONNECTING && s.action == CGTN_ACT_NONE);

    // 退避表边界。
    assert(cgtn_player_backoff_ms(0) == 1000);
    assert(cgtn_player_backoff_ms(1) == 1000);
    assert(cgtn_player_backoff_ms(2) == 2000);
    assert(cgtn_player_backoff_ms(5) == 15000);
    assert(cgtn_player_backoff_ms(200) == 15000);

    printf("test_cgtn_player: PASS\n");
    return 0;
}
