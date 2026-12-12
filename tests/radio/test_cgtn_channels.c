// tests/radio/test_cgtn_channels.c —— 频道表与 key 查询的主机测试。
#include <assert.h>
#include <string.h>

#include "cgtn_channels.h"

int main(void) {
    assert(CGTN_CHANNEL_COUNT == 4);
    assert(strcmp(CGTN_CHANNELS[0].key, "cgtn") == 0);
    assert(strcmp(CGTN_CHANNELS[1].key, "rnz") == 0);
    assert(strcmp(CGTN_CHANNELS[2].key, "bbc") == 0);
    assert(strcmp(CGTN_CHANNELS[3].key, "npr") == 0);
    assert(CGTN_CHANNELS[0].format == CGTN_FMT_HLS_TS_AAC);
    assert(CGTN_CHANNELS[2].format == CGTN_FMT_ICY_MP3);
    assert(radio_channel_index("bbc") == 2);
    assert(radio_channel_index("npr") == 3);
    assert(radio_channel_index("hitfm") == -1);
    assert(radio_channel_index(NULL) == -1);
    return 0;
}
