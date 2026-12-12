// main/cgtn_hls.h —— HLS(m3u8)播放列表解析与直播选片规则,纯逻辑,无 IDF 依赖。
//
// 只覆盖 CGTN Radio 直播流的实际字段:EXT-X-MEDIA-SEQUENCE、EXT-X-TARGETDURATION、
// EXT-X-ENDLIST 与分片 URI(可带查询串)。加密、变体 playlist、字节范围均不支持。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CGTN_HLS_MAX_SEGMENTS 8
#define CGTN_HLS_URI_MAX 384
// 拉取播放列表时的保守上限;真实列表约 1KB,留足余量。
#define CGTN_HLS_PLAYLIST_MAX 16384

typedef enum {
    CGTN_HLS_OK = 0,
    CGTN_HLS_ERR_FORMAT,  // 不是 m3u8(缺少 #EXTM3U)
    CGTN_HLS_ERR_NO_SEGMENTS,
    CGTN_HLS_ERR_OVERFLOW,  // 单个 URI 超长
} cgtn_hls_err_t;

typedef struct {
    uint64_t media_sequence;  // 首个保留分片的序号;缺省 0
    int target_duration_s;    // 缺省 0
    bool end_list;
    size_t count;
    char uris[CGTN_HLS_MAX_SEGMENTS][CGTN_HLS_URI_MAX];
} cgtn_hls_playlist_t;

// 解析播放列表。分片多于 MAX 时保留最新的一段并同步抬高 media_sequence。
cgtn_hls_err_t cgtn_hls_parse(const char* text, size_t len, cgtn_hls_playlist_t* out);

// 第 i 个分片的序号。
uint64_t cgtn_hls_seg_seq(const cgtn_hls_playlist_t* pl, size_t i);

// 把分片 URI(相对/绝对路径/完整 URL)拼到播放列表 URL 上。
bool cgtn_hls_resolve_uri(const char* playlist_url, const char* uri, char* out, size_t out_size);

// 直播起播点:跳过最新 1 片作为缓冲,即 count>=3 时取 count-2,否则 0。
size_t cgtn_hls_start_index(const cgtn_hls_playlist_t* pl);

typedef enum {
    CGTN_HLS_NEXT_WAIT = 0,  // 已追平,等新分片出现后刷新列表
    CGTN_HLS_NEXT_PLAY,      // 播放 index 处
    CGTN_HLS_NEXT_JUMP,      // 落后太多,跳到直播点 index
} cgtn_hls_next_action_t;

typedef struct {
    cgtn_hls_next_action_t action;
    size_t index;
} cgtn_hls_next_t;

// 根据"上一片序号"和(可能刚刷新的)列表决定下一片。
cgtn_hls_next_t cgtn_hls_next(const cgtn_hls_playlist_t* pl, bool has_last, uint64_t last_seq);

#ifdef __cplusplus
}
#endif
