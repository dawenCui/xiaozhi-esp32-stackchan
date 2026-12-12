// tests/test_cgtn_ts.c —— cgtn_ts 主机测试:合成 PAT/PMT/PES/ADTS 流校验切帧。
// 不依赖二进制 fixture,期望帧在测试内生成,逐字节比对回调结果。
#include "cgtn_ts.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define PKT 188
#define FRAME_LEN 690
#define FRAMES_PER_PES 3
#define PES_COUNT 4
#define FRAME_COUNT (FRAMES_PER_PES * PES_COUNT)
#define STREAM_MAX (2 * PKT + PES_COUNT * (14 + FRAMES_PER_PES * FRAME_LEN + 183))
#define AUDIO_PID 256
#define PMT_PID 4096

static int failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

typedef struct {
    uint8_t data[FRAME_COUNT + 4][FRAME_LEN + 16];
    size_t lens[FRAME_COUNT + 4];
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

static void build_adts(uint8_t* f, unsigned seed) {
    memset(f, 0, FRAME_LEN);
    f[0] = 0xFF;
    f[1] = 0xF1;  // MPEG-4, layer 0, 无 CRC
    f[2] = 0x4C;  // AAC-LC, 48kHz, 立体声
    f[3] = (uint8_t)(0x80 | ((FRAME_LEN >> 11) & 0x03));
    f[4] = (uint8_t)((FRAME_LEN >> 3) & 0xFF);
    f[5] = (uint8_t)((FRAME_LEN & 0x07) << 5);
    f[6] = 0x00;
    for (size_t i = 7; i < FRAME_LEN; i++)
        f[i] = (uint8_t)(i + seed * 7u);
}

static void put_packet(uint8_t* out, uint16_t pid, int pusi, const uint8_t* pl, size_t plen) {
    memset(out, 0xFF, PKT);
    out[0] = 0x47;
    out[1] = (uint8_t)((pusi ? 0x40 : 0x00) | ((pid >> 8) & 0x1F));
    out[2] = (uint8_t)(pid & 0xFF);
    const size_t af = PKT - 4 - plen;
    if (af == 0) {
        out[3] = 0x10;
        memcpy(out + 4, pl, plen);
        return;
    }
    out[3] = 0x30;
    out[4] = (uint8_t)(af - 1);
    if (af > 1)
        out[5] = 0x00;  // flags 全 0,其余 0xFF 填充
    memcpy(out + 4 + af, pl, plen);
}

// 生成单包 PSI(PAT 或 PMT),返回整包长度。
static size_t build_psi(uint8_t* out, int pmt) {
    uint8_t pl[PKT - 4];
    uint8_t* s = pl + 1;
    const size_t slen = pmt ? 18 : 13;
    pl[0] = 0x00;  // pointer_field
    s[0] = pmt ? 0x02 : 0x00;
    s[1] = (uint8_t)(0xB0 | ((slen >> 8) & 0x0F));
    s[2] = (uint8_t)(slen & 0xFF);
    s[3] = 0x00;
    s[4] = 0x01;
    s[5] = 0xC1;
    s[6] = 0x00;
    s[7] = 0x00;
    if (!pmt) {
        s[8] = 0x00;
        s[9] = 0x01;  // program 1
        s[10] = (uint8_t)(0xE0 | ((PMT_PID >> 8) & 0x1F));
        s[11] = (uint8_t)(PMT_PID & 0xFF);
        memset(s + 12, 0, 4);  // CRC(解析器不校验)
        put_packet(out, 0, 1, pl, 1 + 3 + slen);
        return PKT;
    }
    s[8] = 0xE1;
    s[9] = 0x00;  // PCR PID 256
    s[10] = 0xF0;
    s[11] = 0x00;  // program_info_length 0
    s[12] = 0x0F;  // ADTS AAC
    s[13] = (uint8_t)(0xE0 | ((AUDIO_PID >> 8) & 0x1F));
    s[14] = (uint8_t)(AUDIO_PID & 0xFF);
    s[15] = 0xF0;
    s[16] = 0x00;  // ES_info_length 0
    memset(s + 17, 0, 4);
    put_packet(out, PMT_PID, 1, pl, 1 + 3 + slen);
    return PKT;
}

// 把一段 ES(多帧 ADTS)封成 PES 再切成 TS 包,返回总字节数。
static size_t build_pes(uint8_t* out, const uint8_t* es, size_t es_len) {
    uint8_t buf[14 + FRAMES_PER_PES * FRAME_LEN];
    const size_t pes_len = 8 + es_len;  // flags(2)+hdr_len(1)+PTS(5)+ES
    const uint8_t hdr[14] = {
        0x00,
        0x00,
        0x01,
        0xC0,
        (uint8_t)(pes_len >> 8),
        (uint8_t)(pes_len & 0xFF),
        0x80,
        0x80,
        0x05,
        0x21,
        0x00,
        0x01,
        0x00,
        0x01,  // 5 字节 PTS
    };
    memcpy(buf, hdr, sizeof(hdr));
    memcpy(buf + sizeof(hdr), es, es_len);
    const size_t total = sizeof(hdr) + es_len;
    size_t off = 0;
    size_t npkts = 0;
    while (off < total) {
        uint8_t pl[184];
        size_t n = total - off < sizeof(pl) ? total - off : sizeof(pl);
        memcpy(pl, buf + off, n);
        put_packet(out + npkts * PKT, AUDIO_PID, off == 0, pl, n);
        npkts++;
        off += n;
    }
    return npkts * PKT;
}

// 组装一个完整分片:PAT + PMT + PES_COUNT 个 PES,共 FRAME_COUNT 帧。
static size_t build_stream(uint8_t* out, uint8_t expected[][FRAME_LEN]) {
    static uint8_t es[FRAMES_PER_PES * FRAME_LEN];
    size_t off = 0;
    off += build_psi(out + off, 0);
    off += build_psi(out + off, 1);
    for (int p = 0; p < PES_COUNT; p++) {
        for (int k = 0; k < FRAMES_PER_PES; k++) {
            const unsigned idx = (unsigned)(p * FRAMES_PER_PES + k);
            build_adts(expected[idx], idx);
            memcpy(es + k * FRAME_LEN, expected[idx], FRAME_LEN);
        }
        off += build_pes(out + off, es, sizeof(es));
    }
    return off;
}

static void check_frames(const frame_sink_t* sink, uint8_t expected[][FRAME_LEN]) {
    CHECK(sink->count == FRAME_COUNT);
    const int n = sink->count < FRAME_COUNT ? sink->count : FRAME_COUNT;
    for (int i = 0; i < n; i++) {
        CHECK(sink->lens[i] == FRAME_LEN);
        CHECK(memcmp(sink->data[i], expected[i], FRAME_LEN) == 0);
    }
}

int main(void) {
    static uint8_t stream[STREAM_MAX];
    static uint8_t expected[FRAME_COUNT][FRAME_LEN];
    static frame_sink_t sink;

    const size_t total = build_stream(stream, expected);
    CHECK(total <= sizeof(stream));

    // 1) 一次性喂入。
    cgtn_ts_t* ts = cgtn_ts_new();
    CHECK(ts != NULL);
    memset(&sink, 0, sizeof(sink));
    CHECK(cgtn_ts_feed(ts, stream, total, on_frame, &sink));
    CHECK(cgtn_ts_audio_pid(ts) == AUDIO_PID);
    check_frames(&sink, expected);
    cgtn_ts_delete(ts);

    // 2) 非常规块长,模拟任意 TCP 分片。
    static const size_t chunks[] = {1, 7, 37, 188, 2048, 3, 509};
    ts = cgtn_ts_new();
    CHECK(ts != NULL);
    memset(&sink, 0, sizeof(sink));
    size_t off = 0;
    size_t ci = 0;
    int feed_ok = 1;
    while (off < total) {
        size_t n = chunks[ci++ % (sizeof(chunks) / sizeof(chunks[0]))];
        if (n > total - off)
            n = total - off;
        if (!cgtn_ts_feed(ts, stream + off, n, on_frame, &sink)) {
            feed_ok = 0;
            break;
        }
        off += n;
    }
    CHECK(feed_ok);
    CHECK(cgtn_ts_audio_pid(ts) == AUDIO_PID);
    check_frames(&sink, expected);
    cgtn_ts_delete(ts);

    // 3) 无 PAT/PMT:PID 未知,不应输出任何帧。
    ts = cgtn_ts_new();
    CHECK(ts != NULL);
    memset(&sink, 0, sizeof(sink));
    CHECK(cgtn_ts_feed(ts, stream + 2 * PKT, total - 2 * PKT, on_frame, &sink));
    CHECK(sink.count == 0);
    CHECK(cgtn_ts_audio_pid(ts) == CGTN_TS_PID_NONE);
    cgtn_ts_delete(ts);

    // 4) 前缀垃圾字节后仍能按 0x47 重新对齐。
    static const uint8_t junk[13] = {0xAA, 0x55, 0x12, 0x34, 0xFE, 0xED, 0x01,
                                     0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    ts = cgtn_ts_new();
    CHECK(ts != NULL);
    memset(&sink, 0, sizeof(sink));
    CHECK(cgtn_ts_feed(ts, junk, sizeof(junk), on_frame, &sink));
    CHECK(cgtn_ts_feed(ts, stream, total, on_frame, &sink));
    check_frames(&sink, expected);
    cgtn_ts_delete(ts);

    if (failures) {
        fprintf(stderr, "test_cgtn_ts: %d failure(s)\n", failures);
        return 1;
    }
    puts("test_cgtn_ts: PASS");
    return 0;
}
