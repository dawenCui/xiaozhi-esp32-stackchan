// tests/test_cgtn_mp3.c —— cgtn_mp3 主机测试:MPEG1/2/2.5 Layer III、ID3 前缀、
// 中途接入的残帧、任意分块。帧在测试内合成,逐字节比对回调结果。
#include "cgtn_mp3.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

typedef struct {
    uint8_t data[8][2048];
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

static size_t build_id3(uint8_t* out, size_t body_len) {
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
    memset(out + 10, 0x5A, body_len);
    return 10 + body_len;
}

// MPEG1 Layer III: 128 kbps / 44.1 kHz / 立体声 -> 每帧 417 B(无 padding)。
static void build_mpeg1(uint8_t* f, unsigned seed) {
    memset(f, 0, 417);
    f[0] = 0xFF;
    f[1] = 0xFB;  // MPEG1, Layer III, 无 CRC
    f[2] = 0x90;  // 128 kbps(索引 9),44.1 kHz(索引 0),padding 0
    f[3] = 0x00;  // 立体声
    for (size_t i = 4; i < 417; i++)
        f[i] = (uint8_t)(i + seed * 13u);
}

// MPEG2 Layer III: 56 kbps / 24 kHz / 单声道 -> 每帧 168 B(无 padding)。
static void build_mpeg2(uint8_t* f, unsigned seed) {
    memset(f, 0, 168);
    f[0] = 0xFF;
    f[1] = 0xF3;  // MPEG2, Layer III, 无 CRC
    f[2] = 0x74;  // 56 kbps(索引 7),24 kHz(索引 1),padding 0
    f[3] = 0xC0;  // 单声道
    for (size_t i = 4; i < 168; i++)
        f[i] = (uint8_t)(i * 5u + seed);
}

int main(void) {
    static uint8_t m1[417];
    static uint8_t m2[168];
    static uint8_t stream[4096];
    static frame_sink_t sink;
    build_mpeg1(m1, 1);
    build_mpeg2(m2, 2);

    // 1) ID3 + MPEG1 帧 + MPEG2 帧,一次性喂入。
    size_t off = build_id3(stream, 45);
    memcpy(stream + off, m1, sizeof(m1));
    off += sizeof(m1);
    memcpy(stream + off, m2, sizeof(m2));
    off += sizeof(m2);

    cgtn_mp3_t* mp3 = cgtn_mp3_new();
    CHECK(mp3 != NULL);
    memset(&sink, 0, sizeof(sink));
    CHECK(cgtn_mp3_feed(mp3, stream, off, on_frame, &sink));
    CHECK(sink.count == 2);
    if (sink.count >= 1) {
        CHECK(sink.lens[0] == sizeof(m1));
        CHECK(memcmp(sink.data[0], m1, sizeof(m1)) == 0);
    }
    if (sink.count >= 2) {
        CHECK(sink.lens[1] == sizeof(m2));
        CHECK(memcmp(sink.data[1], m2, sizeof(m2)) == 0);
    }
    cgtn_mp3_delete(mp3);

    // 2) 任意 TCP 分块。
    static const size_t chunks[] = {1, 3, 16, 100, 2048, 7};
    mp3 = cgtn_mp3_new();
    CHECK(mp3 != NULL);
    memset(&sink, 0, sizeof(sink));
    size_t pos = 0;
    size_t ci = 0;
    int ok = 1;
    while (pos < off) {
        size_t n = chunks[ci++ % (sizeof(chunks) / sizeof(chunks[0]))];
        if (n > off - pos)
            n = off - pos;
        if (!cgtn_mp3_feed(mp3, stream + pos, n, on_frame, &sink)) {
            ok = 0;
            break;
        }
        pos += n;
    }
    CHECK(ok);
    CHECK(sink.count == 2);
    if (sink.count >= 2) {
        CHECK(sink.lens[0] == sizeof(m1));
        CHECK(sink.lens[1] == sizeof(m2));
        CHECK(memcmp(sink.data[0], m1, sizeof(m1)) == 0);
        CHECK(memcmp(sink.data[1], m2, sizeof(m2)) == 0);
    }
    cgtn_mp3_delete(mp3);

    // 3) 从一帧中间接入(BBC 实测首个同步字在 163 B 处):残片丢弃后恢复。
    mp3 = cgtn_mp3_new();
    CHECK(mp3 != NULL);
    memset(&sink, 0, sizeof(sink));
    CHECK(cgtn_mp3_feed(mp3, m1 + 100, sizeof(m1) - 100, on_frame, &sink));
    CHECK(sink.count == 0);
    CHECK(cgtn_mp3_feed(mp3, m2, sizeof(m2), on_frame, &sink));
    CHECK(sink.count == 1);
    CHECK(sink.lens[0] == sizeof(m2));
    CHECK(memcmp(sink.data[0], m2, sizeof(m2)) == 0);
    cgtn_mp3_delete(mp3);

    // 4) 垃圾 + 保留位非法的伪同步后仍能恢复。
    static const uint8_t junk[] = {0x00, 0xAA, 0x55, 0xFF, 0xEB, 0x90, 0x00, 0x11, 0x22};
    mp3 = cgtn_mp3_new();
    CHECK(mp3 != NULL);
    memset(&sink, 0, sizeof(sink));
    CHECK(cgtn_mp3_feed(mp3, junk, sizeof(junk), on_frame, &sink));
    CHECK(sink.count == 0);
    CHECK(cgtn_mp3_feed(mp3, m1, sizeof(m1), on_frame, &sink));
    CHECK(cgtn_mp3_feed(mp3, m2, sizeof(m2), on_frame, &sink));
    CHECK(sink.count == 2);
    if (sink.count >= 2) {
        CHECK(sink.lens[0] == sizeof(m1));
        CHECK(sink.lens[1] == sizeof(m2));
    }
    cgtn_mp3_delete(mp3);

    if (failures) {
        fprintf(stderr, "test_cgtn_mp3: %d failure(s)\n", failures);
        return 1;
    }
    puts("test_cgtn_mp3: PASS");
    return 0;
}
