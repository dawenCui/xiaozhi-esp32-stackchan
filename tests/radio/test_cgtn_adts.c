// tests/test_cgtn_adts.c —— cgtn_adts 主机测试:ID3v2 前缀、任意分块、垃圾重同步。
// 帧与 ID3 标签在测试内合成,逐字节比对回调结果。
#include "cgtn_adts.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FRAME_A 339
#define FRAME_B 512

static int failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

typedef struct {
    uint8_t data[8][FRAME_B];
    size_t lens[8];
    int count;
} frame_sink_t;

static void on_frame(const uint8_t* frame, size_t len, void* arg) {
    frame_sink_t* s = arg;
    if (s->count < (int)(sizeof(s->lens) / sizeof(s->lens[0]))) {
        memcpy(s->data[s->count], frame, len);
        s->lens[s->count] = len;
        s->count++;
    }
}

static size_t build_id3(uint8_t* out, size_t body_len, unsigned seed) {
    out[0] = 'I';
    out[1] = 'D';
    out[2] = '3';
    out[3] = 0x04;
    out[4] = 0x00;
    out[5] = 0x00;
    out[6] = (uint8_t)((body_len >> 21) & 0x7F);
    out[7] = (uint8_t)((body_len >> 14) & 0x7F);
    out[8] = (uint8_t)((body_len >> 7) & 0x7F);
    out[9] = (uint8_t)(body_len & 0x7F);
    for (size_t i = 0; i < body_len; i++)
        out[10 + i] = (uint8_t)(0x40 + seed + i);
    return 10 + body_len;
}

static void build_adts(uint8_t* f, size_t len, unsigned seed) {
    memset(f, 0, len);
    f[0] = 0xFF;
    f[1] = 0xF1;  // MPEG-4, layer 0, 无 CRC
    f[2] = 0x4C;  // AAC-LC, 48kHz, 立体声
    f[3] = (uint8_t)(0x80 | ((len >> 11) & 0x03));
    f[4] = (uint8_t)((len >> 3) & 0xFF);
    f[5] = (uint8_t)((len & 0x07) << 5);
    f[6] = 0x00;
    for (size_t i = 7; i < len; i++)
        f[i] = (uint8_t)(i * 3u + seed * 11u);
}

static void check_frames(const frame_sink_t* sink, const uint8_t* a, const uint8_t* b) {
    CHECK(sink->count == 2);
    if (sink->count >= 1) {
        CHECK(sink->lens[0] == FRAME_A);
        CHECK(memcmp(sink->data[0], a, FRAME_A) == 0);
    }
    if (sink->count >= 2) {
        CHECK(sink->lens[1] == FRAME_B);
        CHECK(memcmp(sink->data[1], b, FRAME_B) == 0);
    }
}

int main(void) {
    static uint8_t frame_a[FRAME_A];
    static uint8_t frame_b[FRAME_B];
    static uint8_t stream[4096];
    static frame_sink_t sink;
    build_adts(frame_a, FRAME_A, 1);
    build_adts(frame_b, FRAME_B, 2);

    // 1) ID3 标签 + 两帧,一次性喂入。
    size_t off = build_id3(stream, 63, 5);
    memcpy(stream + off, frame_a, FRAME_A);
    off += FRAME_A;
    memcpy(stream + off, frame_b, FRAME_B);
    off += FRAME_B;

    cgtn_adts_t* adts = cgtn_adts_new();
    CHECK(adts != NULL);
    memset(&sink, 0, sizeof(sink));
    CHECK(cgtn_adts_feed(adts, stream, off, on_frame, &sink));
    check_frames(&sink, frame_a, frame_b);
    cgtn_adts_delete(adts);

    // 2) 任意 TCP 分块长度,包含跨块帧头与 ID3 标签。
    static const size_t chunks[] = {1, 2, 9, 37, 200, 3, 511};
    adts = cgtn_adts_new();
    CHECK(adts != NULL);
    memset(&sink, 0, sizeof(sink));
    size_t pos = 0;
    size_t ci = 0;
    int ok = 1;
    while (pos < off) {
        size_t n = chunks[ci++ % (sizeof(chunks) / sizeof(chunks[0]))];
        if (n > off - pos)
            n = off - pos;
        if (!cgtn_adts_feed(adts, stream + pos, n, on_frame, &sink)) {
            ok = 0;
            break;
        }
        pos += n;
    }
    CHECK(ok);
    check_frames(&sink, frame_a, frame_b);
    cgtn_adts_delete(adts);

    // 3) 连续两个 ID3 标签(VOA 分片实测为 2 个)。
    static uint8_t two_tags[2048];
    size_t t = build_id3(two_tags, 63, 1);
    t += build_id3(two_tags + t, 70, 2);
    memcpy(two_tags + t, frame_a, FRAME_A);
    t += FRAME_A;
    adts = cgtn_adts_new();
    CHECK(adts != NULL);
    memset(&sink, 0, sizeof(sink));
    CHECK(cgtn_adts_feed(adts, two_tags, t, on_frame, &sink));
    CHECK(sink.count == 1);
    CHECK(sink.lens[0] == FRAME_A);
    CHECK(memcmp(sink.data[0], frame_a, FRAME_A) == 0);
    cgtn_adts_delete(adts);

    // 4) 流从一帧中间开始:丢残片,在下一定界对齐。
    adts = cgtn_adts_new();
    CHECK(adts != NULL);
    memset(&sink, 0, sizeof(sink));
    CHECK(cgtn_adts_feed(adts, frame_a + 100, FRAME_A - 100, on_frame, &sink));
    CHECK(cgtn_adts_feed(adts, frame_b, FRAME_B, on_frame, &sink));
    CHECK(sink.count == 1);
    CHECK(sink.lens[0] == FRAME_B);
    CHECK(memcmp(sink.data[0], frame_b, FRAME_B) == 0);
    cgtn_adts_delete(adts);

    // 5) 垃圾字节 + 伪同步(帧长不足 7)后仍能恢复。
    static const uint8_t junk[] = {0x12, 0xAA, 0xFF, 0xF1, 0x4C, 0x80,
                                   0x00, 0x00, 0x00, 0x55, 0x66};
    adts = cgtn_adts_new();
    CHECK(adts != NULL);
    memset(&sink, 0, sizeof(sink));
    CHECK(cgtn_adts_feed(adts, junk, sizeof(junk), on_frame, &sink));
    CHECK(cgtn_adts_feed(adts, frame_a, FRAME_A, on_frame, &sink));
    CHECK(cgtn_adts_feed(adts, frame_b, FRAME_B, on_frame, &sink));
    check_frames(&sink, frame_a, frame_b);
    cgtn_adts_delete(adts);

    if (failures) {
        fprintf(stderr, "test_cgtn_adts: %d failure(s)\n", failures);
        return 1;
    }
    puts("test_cgtn_adts: PASS");
    return 0;
}
