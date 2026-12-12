// tests/test_cgtn_hls.c —— HLS 解析与直播选片规则的主机测试(无 IDF 依赖)。
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "cgtn_hls.h"

static const char* SAMPLE_PLAYLIST =
    "#EXTM3U\r\n"
    "#EXT-X-VERSION:3\r\n"
    "#EXT-X-TARGETDURATION:3\r\n"
    "#EXT-X-MEDIA-SEQUENCE:1796263906\r\n"
    "#EXTINF:3.008,\r\n"
    "am846-1796263906.ts?txspiseq=aaa\r\n"
    "#EXTINF:3.008,\r\n"
    "am846-1796263909.ts?txspiseq=bbb\r\n"
    "#EXTINF:3.008,\r\n"
    "am846-1796263912.ts?txspiseq=ccc\r\n"
    "#EXTINF:3.008,\r\n"
    "am846-1796263915.ts?txspiseq=ddd\r\n";

static void test_parse_sample(void) {
    cgtn_hls_playlist_t pl;
    assert(cgtn_hls_parse(SAMPLE_PLAYLIST, strlen(SAMPLE_PLAYLIST), &pl) == CGTN_HLS_OK);
    assert(pl.count == 4);
    assert(pl.media_sequence == 1796263906ULL);
    assert(pl.target_duration_s == 3);
    assert(!pl.end_list);
    assert(strcmp(pl.uris[0], "am846-1796263906.ts?txspiseq=aaa") == 0);
    assert(cgtn_hls_seg_seq(&pl, 3) == 1796263909ULL);
    assert(cgtn_hls_start_index(&pl) == 2);
}

static void test_parse_errors(void) {
    cgtn_hls_playlist_t pl;
    const char* not_playlist = "<html>404</html>\n";
    assert(cgtn_hls_parse(not_playlist, strlen(not_playlist), &pl) == CGTN_HLS_ERR_FORMAT);

    const char* no_segments = "#EXTM3U\n#EXT-X-TARGETDURATION:3\n";
    assert(cgtn_hls_parse(no_segments, strlen(no_segments), &pl) == CGTN_HLS_ERR_NO_SEGMENTS);

    char long_uri[512];
    memset(long_uri, 'a', sizeof(long_uri));
    long_uri[0] = '#';
    long_uri[1] = '\n';
    char playlist[600];
    snprintf(playlist, sizeof(playlist), "#EXTM3U\n%s\n", long_uri + 2);
    assert(cgtn_hls_parse(playlist, strlen(playlist), &pl) == CGTN_HLS_ERR_OVERFLOW);
}

static void test_parse_window_overflow(void) {
    // 12 个分片只保留最新 8 个,media_sequence 相应抬高。
    char text[1024];
    size_t at = (size_t)snprintf(text, sizeof(text), "#EXTM3U\n#EXT-X-MEDIA-SEQUENCE:100\n");
    for (int i = 0; i < 12; i++) {
        at += (size_t)snprintf(text + at, sizeof(text) - at, "#EXTINF:3.0,\nseg%d.ts\n", i);
    }
    cgtn_hls_playlist_t pl;
    assert(cgtn_hls_parse(text, strlen(text), &pl) == CGTN_HLS_OK);
    assert(pl.count == CGTN_HLS_MAX_SEGMENTS);
    assert(pl.media_sequence == 104);
    assert(strcmp(pl.uris[0], "seg4.ts") == 0);
    assert(strcmp(pl.uris[7], "seg11.ts") == 0);
}

static void test_resolve(void) {
    char out[512];
    assert(cgtn_hls_resolve_uri("https://sk.cri.cn/am846.m3u8", "am846-1.ts?txspiseq=x", out,
                                sizeof(out)));
    assert(strcmp(out, "https://sk.cri.cn/am846-1.ts?txspiseq=x") == 0);

    assert(cgtn_hls_resolve_uri("https://sk.cri.cn/path/am846.m3u8", "seg.ts", out, sizeof(out)));
    assert(strcmp(out, "https://sk.cri.cn/path/seg.ts") == 0);

    assert(cgtn_hls_resolve_uri("https://sk.cri.cn/path/am846.m3u8", "/root.ts", out, sizeof(out)));
    assert(strcmp(out, "https://sk.cri.cn/root.ts") == 0);

    assert(cgtn_hls_resolve_uri("https://sk.cri.cn/am846.m3u8", "https://cdn.example.com/a.ts", out,
                                sizeof(out)));
    assert(strcmp(out, "https://cdn.example.com/a.ts") == 0);

    // 列表 URL 无路径时,相对分片落在主机根目录。
    assert(cgtn_hls_resolve_uri("https://sk.cri.cn", "seg.ts", out, sizeof(out)));
    assert(strcmp(out, "https://sk.cri.cn/seg.ts") == 0);

    // 输出缓冲不足时失败而不是截断。
    assert(!cgtn_hls_resolve_uri("https://sk.cri.cn/am846.m3u8", "seg.ts", out, 8));
    assert(!cgtn_hls_resolve_uri("sk.cri.cn/am846.m3u8", "seg.ts", out, sizeof(out)));
}

static void test_next(void) {
    cgtn_hls_playlist_t pl;
    assert(cgtn_hls_parse(SAMPLE_PLAYLIST, strlen(SAMPLE_PLAYLIST), &pl) == CGTN_HLS_OK);
    const uint64_t first = pl.media_sequence;
    const uint64_t last = first + pl.count - 1;

    // 首次起播:从缓冲点开始。
    cgtn_hls_next_t n = cgtn_hls_next(&pl, false, 0);
    assert(n.action == CGTN_HLS_NEXT_PLAY && n.index == 2);

    // 顺序播放。
    n = cgtn_hls_next(&pl, true, first);
    assert(n.action == CGTN_HLS_NEXT_PLAY && n.index == 1);
    n = cgtn_hls_next(&pl, true, last - 1);
    assert(n.action == CGTN_HLS_NEXT_PLAY && n.index == pl.count - 1);

    // 已追平最新分片。
    assert(cgtn_hls_next(&pl, true, last).action == CGTN_HLS_NEXT_WAIT);

    // 上一片已滑出窗口:跳回直播点。
    n = cgtn_hls_next(&pl, true, first - 2);
    assert(n.action == CGTN_HLS_NEXT_JUMP && n.index == 2);
}

int main(void) {
    test_parse_sample();
    test_parse_errors();
    test_parse_window_overflow();
    test_resolve();
    test_next();
    printf("test_cgtn_hls: PASS\n");
    return 0;
}
