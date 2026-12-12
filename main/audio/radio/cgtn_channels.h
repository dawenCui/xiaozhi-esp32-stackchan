// main/audio/radio/cgtn_channels.h —— 固件电台频道表（含播放地址与流格式）。
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CGTN_FMT_HLS_TS_AAC = 0,  // HLS 分片 + MPEG-TS + ADTS AAC（CGTN）
    CGTN_FMT_HLS_ADTS,        // HLS 分片直接是 ADTS AAC，可带 ID3 前缀（当前无频道使用）
    CGTN_FMT_ICY_MP3,         // 连续 ICY 流，MPEG Layer III（RNZ / BBC / NPR）
} cgtn_channel_fmt_t;

typedef struct {
    const char* key;   // MCP 工具参数用的频道 key（ASCII 小写）
    const char* name;  // 显示名
    const char* tag;   // 状态栏显示台名（仅 ASCII）
    const char* url;   // HLS 播放列表（m3u8）或 ICY 流地址
    cgtn_channel_fmt_t format;
} cgtn_channel_t;

extern const cgtn_channel_t CGTN_CHANNELS[];
extern const size_t CGTN_CHANNEL_COUNT;

// key → 频道下标；未知 key 返回 -1。
int radio_channel_index(const char* key);

#ifdef __cplusplus
}
#endif
