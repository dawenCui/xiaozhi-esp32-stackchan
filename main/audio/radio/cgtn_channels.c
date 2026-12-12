// main/audio/radio/cgtn_channels.c —— 固定 4 台（folo-cgtn 2026-12-07 实测可用）。
#include "cgtn_channels.h"

#include <string.h>

const cgtn_channel_t CGTN_CHANNELS[] = {
    {"cgtn", "CGTN RADIO", "CGTN RADIO AM 846", "http://sk.cri.cn/am846.m3u8", CGTN_FMT_HLS_TS_AAC},
    {"rnz", "RNZ PACIFIC", "RNZ PACIFIC", "http://radionz-ice.streamguys.com/international.mp3",
     CGTN_FMT_ICY_MP3},
    {"bbc", "BBC WORLD SERVICE", "BBC WORLD SERVICE",
     "http://stream.live.vc.bbcmedia.co.uk/bbc_world_service", CGTN_FMT_ICY_MP3},
    {"npr", "NPR NEWS", "NPR NEWS", "http://npr-ice.streamguys1.com/live.mp3", CGTN_FMT_ICY_MP3},
};

const size_t CGTN_CHANNEL_COUNT = sizeof(CGTN_CHANNELS) / sizeof(CGTN_CHANNELS[0]);

int radio_channel_index(const char* key) {
    if (key == NULL)
        return -1;
    for (size_t i = 0; i < CGTN_CHANNEL_COUNT; i++) {
        if (strcmp(CGTN_CHANNELS[i].key, key) == 0)
            return (int)i;
    }
    return -1;
}
