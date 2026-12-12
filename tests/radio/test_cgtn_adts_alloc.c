// tests/test_cgtn_adts_alloc.c —— 注入 realloc 失败,验证解复用器扩容失败时
// 丢弃积压垃圾重新同步,而不是向上层报错掐断整轮直播。通过编译期替换
// realloc 与被测源共处同一翻译单元。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fail_realloc;

void* test_realloc(void* p, size_t n) {
    if (fail_realloc)
        return NULL;
    return realloc(p, n);
}

#define realloc test_realloc
#include "../../main/audio/radio/cgtn_adts.c"

static int failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

typedef struct {
    uint8_t data[2][600];
    size_t lens[2];
    int count;
} frame_sink_t;

static void on_frame(const uint8_t* frame, size_t len, void* arg) {
    frame_sink_t* s = arg;
    if (s->count < 2) {
        memcpy(s->data[s->count], frame, len);
        s->lens[s->count] = len;
        s->count++;
    }
}

static void build_adts(uint8_t* f, size_t len, unsigned seed) {
    memset(f, 0, len);
    f[0] = 0xFF;
    f[1] = 0xF1;
    f[2] = 0x4C;
    f[3] = (uint8_t)(0x80 | ((len >> 11) & 0x03));
    f[4] = (uint8_t)((len >> 3) & 0xFF);
    f[5] = (uint8_t)((len & 0x07) << 5);
    for (size_t i = 6; i < len; i++)
        f[i] = (uint8_t)(i * 7u + seed);
}

int main(void) {
    // 伪同步:帧头声明 8000 字节,远超正常帧;后续垃圾持续累积迫使扩容。
    uint8_t junk[2048];
    memset(junk, 0x11, sizeof(junk));
    uint8_t fake[7] = {0xFF, 0xF1, 0x4C, 0x83, 0xE8, 0x00, 0x00};  // flen=8000

    // 1) 扩容失败一次:积压被丢弃,本块数据重试成功,后续帧照常解析。
    cgtn_adts_t* a = cgtn_adts_new();
    CHECK(a != NULL);
    frame_sink_t sink = {0};
    CHECK(cgtn_adts_feed(a, fake, sizeof(fake), on_frame, &sink));
    CHECK(cgtn_adts_feed(a, junk, sizeof(junk), on_frame, &sink));
    CHECK(a->len == sizeof(fake) + sizeof(junk));  // 等待伪帧补全,已扩容一次
    fail_realloc = 1;
    CHECK(cgtn_adts_feed(a, junk, sizeof(junk), on_frame, &sink));  // 丢弃积压后重同步
    fail_realloc = 0;
    uint8_t frame_a[339], frame_b[512];
    build_adts(frame_a, sizeof(frame_a), 1);
    build_adts(frame_b, sizeof(frame_b), 2);
    CHECK(cgtn_adts_feed(a, frame_a, sizeof(frame_a), on_frame, &sink));
    CHECK(cgtn_adts_feed(a, frame_b, sizeof(frame_b), on_frame, &sink));
    CHECK(sink.count == 2);
    CHECK(sink.lens[0] == sizeof(frame_a) && sink.lens[1] == sizeof(frame_b));
    CHECK(memcmp(sink.data[0], frame_a, sizeof(frame_a)) == 0);
    CHECK(memcmp(sink.data[1], frame_b, sizeof(frame_b)) == 0);
    cgtn_adts_delete(a);

    // 2) 重试仍失败(单块大于当前容量):如实向上层报错,不假装成功。
    a = cgtn_adts_new();
    CHECK(a != NULL);
    CHECK(cgtn_adts_feed(a, fake, sizeof(fake), on_frame, &sink));
    CHECK(cgtn_adts_feed(a, junk, sizeof(junk), on_frame, &sink));
    static uint8_t big[5000];
    memset(big, 0x11, sizeof(big));
    fail_realloc = 1;
    CHECK(!cgtn_adts_feed(a, big, sizeof(big), on_frame, &sink));
    fail_realloc = 0;
    cgtn_adts_delete(a);

    // 3) 首次分配就失败:直接报错,不静默吞掉 OOM。
    a = cgtn_adts_new();
    CHECK(a != NULL);
    fail_realloc = 1;
    CHECK(!cgtn_adts_feed(a, frame_a, sizeof(frame_a), on_frame, &sink));
    fail_realloc = 0;
    cgtn_adts_delete(a);

    if (failures) {
        fprintf(stderr, "test_cgtn_adts_alloc: %d failure(s)\n", failures);
        return 1;
    }
    puts("test_cgtn_adts_alloc: PASS");
    return 0;
}
