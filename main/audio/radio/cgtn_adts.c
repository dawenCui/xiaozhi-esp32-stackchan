// main/cgtn_adts.c —— 裸 ADTS AAC 解复用,见 cgtn_adts.h。
#include "cgtn_adts.h"

#include <stdlib.h>
#include <string.h>

#define ID3_HEADER_BYTES 10
// 防御畸形标签把缓冲顶爆:超过该长度视为垃圾,逐字节重同步。
#define ID3_MAX_TAG_BYTES (1024 * 1024)

struct cgtn_adts {
    uint8_t* acc;
    size_t cap;
    size_t len;
};

cgtn_adts_t* cgtn_adts_new(void) { return calloc(1, sizeof(cgtn_adts_t)); }

void cgtn_adts_delete(cgtn_adts_t* a) {
    if (!a)
        return;
    free(a->acc);
    free(a);
}

static bool adts_sync_at(const uint8_t* f, size_t len) {
    return len >= 2 && f[0] == 0xFF && (f[1] & 0xF6) == 0xF0;
}

static size_t adts_frame_len(const uint8_t* f) {
    return ((size_t)(f[3] & 0x03) << 11) | ((size_t)f[4] << 3) | (f[5] >> 5);
}

static bool acc_append(cgtn_adts_t* a, const uint8_t* q, size_t n) {
    if (a->len + n > a->cap) {
        size_t cap = a->cap ? a->cap : 2048;
        while (cap < a->len + n)
            cap <<= 1;
        uint8_t* p = realloc(a->acc, cap);
        if (!p)
            return false;
        a->acc = p;
        a->cap = cap;
    }
    memcpy(a->acc + a->len, q, n);
    a->len += n;
    return true;
}

static void drop(cgtn_adts_t* a, size_t n) {
    memmove(a->acc, a->acc + n, a->len - n);
    a->len -= n;
}

// 返回 false 表示标签长度畸形(按垃圾处理);否则写总长度(含头/尾)。
static bool id3_total(const uint8_t* p, size_t* total) {
    const size_t size = ((size_t)(p[6] & 0x7F) << 21) | ((size_t)(p[7] & 0x7F) << 14) |
                        ((size_t)(p[8] & 0x7F) << 7) | (size_t)(p[9] & 0x7F);
    size_t t = ID3_HEADER_BYTES + size;
    if (p[3] == 0x04 && (p[5] & 0x10))
        t += ID3_HEADER_BYTES;  // v2.4 footer
    if (t > ID3_MAX_TAG_BYTES)
        return false;
    *total = t;
    return true;
}

bool cgtn_adts_feed(cgtn_adts_t* a, const uint8_t* data, size_t len, cgtn_adts_frame_cb_t cb,
                    void* arg) {
    if (!a || !cb)
        return true;
    if (len && !acc_append(a, data, len)) {
        // 正常帧在解析循环里立即出队,积压到需要扩容只可能是伪同步的大帧长
        // 或大 ID3 标签。丢弃积压数据后重新同步,避免一次瞬态堆碎片化
        // (实测 largest≈7.5KB 时请求 8KB)把整轮直播重启。
        a->len = 0;
        if (!acc_append(a, data, len))
            return false;
    }
    for (;;) {
        if (a->len == 0)
            return true;
        // ID3v2 标签可能连续出现(VOA 分片实测为两个)。
        if (a->len >= 3 && memcmp(a->acc, "ID3", 3) == 0) {
            if (a->len < ID3_HEADER_BYTES)
                return true;
            size_t tag = 0;
            if (!id3_total(a->acc, &tag)) {
                drop(a, 1);
                continue;
            }
            if (a->len < tag)
                return true;
            drop(a, tag);
            continue;
        }
        if (a->len < 3 && a->acc[0] == 'I')
            return true;  // 可能是截断的 "ID3"
        if (!adts_sync_at(a->acc, a->len)) {
            drop(a, 1);
            continue;
        }
        if (a->len < 7)
            return true;  // 帧头未收全
        const size_t flen = adts_frame_len(a->acc);
        if (flen < 7) {
            drop(a, 1);  // 伪同步:丢一个字节继续找
            continue;
        }
        if (a->len < flen)
            return true;  // 等后续数据
        cb(a->acc, flen, arg);
        drop(a, flen);
    }
}
