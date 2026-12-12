// main/cgtn_mp3.c —— 裸 MP3 解复用,见 cgtn_mp3.h。
#include "cgtn_mp3.h"

#include <stdlib.h>
#include <string.h>

#define ID3_HEADER_BYTES 10
#define ID3_MAX_TAG_BYTES (1024 * 1024)

struct cgtn_mp3 {
    uint8_t* acc;
    size_t cap;
    size_t len;
};

cgtn_mp3_t* cgtn_mp3_new(void) { return calloc(1, sizeof(cgtn_mp3_t)); }

void cgtn_mp3_delete(cgtn_mp3_t* m) {
    if (!m)
        return;
    free(m->acc);
    free(m);
}

static bool mp3_sync_at(const uint8_t* f, size_t len) {
    return len >= 2 && f[0] == 0xFF && (f[1] & 0xE0) == 0xE0;
}

// 需要 ≥4 字节且同步字已校验。只接受 Layer III:实测目标电台全部使用它。
static bool mp3_frame_len(const uint8_t* f, size_t* out) {
    const unsigned ver = (f[1] >> 3) & 0x03;    // 0=2.5, 2=MPEG2, 3=MPEG1; 1=保留
    const unsigned layer = (f[1] >> 1) & 0x03;  // 1=Layer III
    if (ver == 1 || layer != 1)
        return false;
    const unsigned br_idx = (f[2] >> 4) & 0x0F;
    const unsigned sr_idx = (f[2] >> 2) & 0x03;
    if (br_idx == 0 || br_idx == 0x0F || sr_idx == 3)
        return false;
    static const uint16_t kbps_mpeg1[16] = {0,   32,  40,  48,  56,  64,  80,  96,
                                            112, 128, 160, 192, 224, 256, 320, 0};
    static const uint16_t kbps_mpeg2[16] = {0,  8,  16, 24,  32,  40,  48,  56,
                                            64, 80, 96, 112, 128, 144, 160, 0};
    static const uint32_t rate_mpeg1[3] = {44100, 48000, 32000};
    static const uint32_t rate_mpeg2[3] = {22050, 24000, 16000};
    static const uint32_t rate_mpeg25[3] = {11025, 12000, 8000};
    const uint32_t bitrate = (uint32_t)(ver == 3 ? kbps_mpeg1[br_idx] : kbps_mpeg2[br_idx]) * 1000u;
    const uint32_t rate =
        ver == 3 ? rate_mpeg1[sr_idx] : (ver == 2 ? rate_mpeg2[sr_idx] : rate_mpeg25[sr_idx]);
    const size_t pad = ((f[2] >> 1) & 1u);
    *out = (ver == 3 ? 144u : 72u) * (size_t)bitrate / rate + pad;
    return *out >= 4;
}

static bool acc_append(cgtn_mp3_t* m, const uint8_t* q, size_t n) {
    if (m->len + n > m->cap) {
        size_t cap = m->cap ? m->cap : 2048;
        while (cap < m->len + n)
            cap <<= 1;
        uint8_t* p = realloc(m->acc, cap);
        if (!p)
            return false;
        m->acc = p;
        m->cap = cap;
    }
    memcpy(m->acc + m->len, q, n);
    m->len += n;
    return true;
}

static void drop(cgtn_mp3_t* m, size_t n) {
    memmove(m->acc, m->acc + n, m->len - n);
    m->len -= n;
}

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

bool cgtn_mp3_feed(cgtn_mp3_t* m, const uint8_t* data, size_t len, cgtn_mp3_frame_cb_t cb,
                   void* arg) {
    if (!m || !cb)
        return true;
    if (len && !acc_append(m, data, len)) {
        // 正常帧在解析循环里立即出队,积压到需要扩容只可能是大 ID3 标签或
        // 伪同步帧。丢弃积压数据后重新同步,避免一次瞬态堆碎片化重启整轮
        // 直播。
        m->len = 0;
        if (!acc_append(m, data, len))
            return false;
    }
    for (;;) {
        if (m->len == 0)
            return true;
        if (m->len >= 3 && memcmp(m->acc, "ID3", 3) == 0) {
            if (m->len < ID3_HEADER_BYTES)
                return true;
            size_t tag = 0;
            if (!id3_total(m->acc, &tag)) {
                drop(m, 1);
                continue;
            }
            if (m->len < tag)
                return true;
            drop(m, tag);
            continue;
        }
        if (m->len < 3 && m->acc[0] == 'I')
            return true;
        if (!mp3_sync_at(m->acc, m->len)) {
            drop(m, 1);
            continue;
        }
        if (m->len < 4)
            return true;
        size_t flen = 0;
        if (!mp3_frame_len(m->acc, &flen)) {
            drop(m, 1);
            continue;
        }
        if (m->len < flen)
            return true;
        cb(m->acc, flen, arg);
        drop(m, flen);
    }
}
