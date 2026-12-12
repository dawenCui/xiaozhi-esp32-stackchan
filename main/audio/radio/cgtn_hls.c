// main/cgtn_hls.c —— HLS 播放列表解析,见 cgtn_hls.h。
#include "cgtn_hls.h"

#include <stdio.h>
#include <string.h>

#define MEDIA_SEQUENCE_TAG "#EXT-X-MEDIA-SEQUENCE:"
#define TARGET_DURATION_TAG "#EXT-X-TARGETDURATION:"
#define ENDLIST_TAG "#EXT-X-ENDLIST"
#define EXTM3U_TAG "#EXTM3U"

static bool parse_u64(const char* s, size_t len, uint64_t* out) {
    if (len == 0)
        return false;
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        if (v > (UINT64_MAX - (uint64_t)(s[i] - '0')) / 10)
            return false;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    *out = v;
    return true;
}

static void push_uri(cgtn_hls_playlist_t* pl, const char* line, size_t len) {
    if (pl->count == CGTN_HLS_MAX_SEGMENTS) {
        // 只保留窗口内最新的一批:丢掉最旧一片并抬高序号,保持序号与内容对应。
        memmove(pl->uris[0], pl->uris[1], (CGTN_HLS_MAX_SEGMENTS - 1) * CGTN_HLS_URI_MAX);
        pl->count--;
        pl->media_sequence++;
    }
    memcpy(pl->uris[pl->count], line, len);
    pl->uris[pl->count][len] = '\0';
    pl->count++;
}

cgtn_hls_err_t cgtn_hls_parse(const char* text, size_t len, cgtn_hls_playlist_t* out) {
    if (!text || !out)
        return CGTN_HLS_ERR_FORMAT;
    memset(out, 0, sizeof(*out));

    // 容忍 UTF-8 BOM。
    size_t pos = 0;
    if (len >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
        (unsigned char)text[2] == 0xBF) {
        pos = 3;
    }

    bool seen_header = false;
    while (pos < len) {
        size_t line_end = pos;
        while (line_end < len && text[line_end] != '\n')
            line_end++;
        size_t line_len = line_end - pos;
        if (line_len > 0 && text[pos + line_len - 1] == '\r')
            line_len--;
        const char* line = text + pos;

        if (line_len > 0) {
            if (!seen_header) {
                if (line_len < strlen(EXTM3U_TAG) ||
                    memcmp(line, EXTM3U_TAG, strlen(EXTM3U_TAG)) != 0) {
                    return CGTN_HLS_ERR_FORMAT;
                }
                seen_header = true;
            } else if (line[0] != '#') {
                if (line_len >= CGTN_HLS_URI_MAX)
                    return CGTN_HLS_ERR_OVERFLOW;
                push_uri(out, line, line_len);
            } else if (line_len > strlen(MEDIA_SEQUENCE_TAG) &&
                       memcmp(line, MEDIA_SEQUENCE_TAG, strlen(MEDIA_SEQUENCE_TAG)) == 0) {
                uint64_t seq = 0;
                if (parse_u64(line + strlen(MEDIA_SEQUENCE_TAG),
                              line_len - strlen(MEDIA_SEQUENCE_TAG), &seq)) {
                    out->media_sequence = seq;
                }
            } else if (line_len > strlen(TARGET_DURATION_TAG) &&
                       memcmp(line, TARGET_DURATION_TAG, strlen(TARGET_DURATION_TAG)) == 0) {
                uint64_t d = 0;
                if (parse_u64(line + strlen(TARGET_DURATION_TAG),
                              line_len - strlen(TARGET_DURATION_TAG), &d) &&
                    d <= 60) {
                    out->target_duration_s = (int)d;
                }
            } else if (line_len >= strlen(ENDLIST_TAG) &&
                       memcmp(line, ENDLIST_TAG, strlen(ENDLIST_TAG)) == 0) {
                out->end_list = true;
            }
        }
        pos = line_end + 1;
    }

    if (!seen_header)
        return CGTN_HLS_ERR_FORMAT;
    if (out->count == 0)
        return CGTN_HLS_ERR_NO_SEGMENTS;
    return CGTN_HLS_OK;
}

uint64_t cgtn_hls_seg_seq(const cgtn_hls_playlist_t* pl, size_t i) {
    return pl->media_sequence + (uint64_t)i;
}

size_t cgtn_hls_start_index(const cgtn_hls_playlist_t* pl) {
    return pl->count >= 3 ? pl->count - 2 : 0;
}

static bool copy_out(const char* prefix, size_t prefix_len, const char* uri, size_t uri_len,
                     bool need_slash, char* out, size_t out_size) {
    size_t total = prefix_len + (need_slash ? 1 : 0) + uri_len + 1;
    if (total > out_size)
        return false;
    memcpy(out, prefix, prefix_len);
    size_t at = prefix_len;
    if (need_slash)
        out[at++] = '/';
    memcpy(out + at, uri, uri_len);
    out[at + uri_len] = '\0';
    return true;
}

bool cgtn_hls_resolve_uri(const char* playlist_url, const char* uri, char* out, size_t out_size) {
    if (!playlist_url || !uri || !out || out_size == 0)
        return false;
    size_t uri_len = strlen(uri);
    if (uri_len == 0)
        return false;

    if (strncmp(uri, "http://", 7) == 0 || strncmp(uri, "https://", 8) == 0) {
        return copy_out(uri, uri_len, "", 0, false, out, out_size);
    }

    const char* scheme = strstr(playlist_url, "://");
    if (!scheme)
        return false;
    const char* host_start = scheme + 3;
    const char* path = strchr(host_start, '/');

    if (uri[0] == '/') {
        // 站内绝对路径:scheme://host + uri
        size_t host_len = path ? (size_t)(path - playlist_url) : strlen(playlist_url);
        return copy_out(playlist_url, host_len, uri, uri_len, false, out, out_size);
    }

    if (!path) {
        // 列表 URL 没有路径,分片相对主机根目录。
        return copy_out(playlist_url, strlen(playlist_url), uri, uri_len, true, out, out_size);
    }
    size_t dir_len = (size_t)(path - playlist_url);
    const char* last_slash = strrchr(path, '/');
    if (!last_slash) {
        dir_len = (size_t)(path - playlist_url) + 1;
    } else {
        dir_len = (size_t)(last_slash - playlist_url) + 1;
    }
    return copy_out(playlist_url, dir_len, uri, uri_len, false, out, out_size);
}

cgtn_hls_next_t cgtn_hls_next(const cgtn_hls_playlist_t* pl, bool has_last, uint64_t last_seq) {
    cgtn_hls_next_t r = {.action = CGTN_HLS_NEXT_WAIT, .index = 0};
    if (pl->count == 0)
        return r;

    uint64_t first = pl->media_sequence;
    uint64_t last = first + (uint64_t)pl->count - 1;
    size_t start = cgtn_hls_start_index(pl);

    if (!has_last) {
        r.action = CGTN_HLS_NEXT_PLAY;
        r.index = start;
        return r;
    }
    // last_seq + 1 已不在窗口内:落后超过一个分片窗口,直接跳回直播点。
    if (last_seq + 1 < first) {
        r.action = CGTN_HLS_NEXT_JUMP;
        r.index = start;
        return r;
    }
    if (last_seq + 1 <= last) {
        r.action = CGTN_HLS_NEXT_PLAY;
        r.index = (size_t)(last_seq + 1 - first);
        return r;
    }
    return r;
}
