// main/cgtn_ts.c —— 最小 MPEG-TS 解复用器
// 只处理直播需要的子集:PAT → PMT 找到 ADTS AAC 音频 PID,剥离 PES 头,
// 再按 ADTS 帧长切出完整帧。对缺包/错位只做本地重同步,不中断整体流。
#include "cgtn_ts.h"

#include <stdlib.h>
#include <string.h>

#define TS_PKT_SIZE 188
#define TS_SYNC 0x47
#define PID_PAT 0x0000
#define PID_NULL 0x1FFF

struct cgtn_ts {
    uint8_t pkt[TS_PKT_SIZE];
    size_t pkt_len;

    uint16_t pmt_pid;
    uint16_t audio_pid;

    bool in_pes;
    size_t skip;
    uint8_t pes_hdr[9];
    size_t pes_hdr_len;

    uint8_t* acc;
    size_t acc_cap;
    size_t acc_len;
};

cgtn_ts_t* cgtn_ts_new(void) {
    cgtn_ts_t* ts = calloc(1, sizeof(*ts));
    if (ts) {
        ts->pmt_pid = PID_NULL;
        ts->audio_pid = PID_NULL;
    }
    return ts;
}

void cgtn_ts_delete(cgtn_ts_t* ts) {
    if (!ts)
        return;
    free(ts->acc);
    free(ts);
}

uint16_t cgtn_ts_audio_pid(const cgtn_ts_t* ts) { return ts ? ts->audio_pid : PID_NULL; }

static void parse_pat(cgtn_ts_t* ts, const uint8_t* pl, size_t plen) {
    if (plen < 1)
        return;
    const size_t ptr = pl[0];
    if (plen < 1 + ptr + 8)
        return;
    const uint8_t* s = pl + 1 + ptr;
    const size_t avail = plen - 1 - ptr;
    if (s[0] != 0x00)
        return;
    const size_t slen = ((size_t)(s[1] & 0x0F) << 8) | s[2];
    if (slen < 9 || slen + 3 > avail)
        return;
    const size_t end = 3 + slen - 4;  // 去掉 CRC32
    for (size_t i = 8; i + 4 <= end; i += 4) {
        const uint16_t prog = ((uint16_t)s[i] << 8) | s[i + 1];
        if (prog == 0)
            continue;
        ts->pmt_pid = (uint16_t)(((s[i + 2] & 0x1F) << 8) | s[i + 3]);
        return;
    }
}

static void parse_pmt(cgtn_ts_t* ts, const uint8_t* pl, size_t plen) {
    if (plen < 1)
        return;
    const size_t ptr = pl[0];
    if (plen < 1 + ptr + 12)
        return;
    const uint8_t* s = pl + 1 + ptr;
    const size_t avail = plen - 1 - ptr;
    if (s[0] != 0x02)
        return;
    const size_t slen = ((size_t)(s[1] & 0x0F) << 8) | s[2];
    if (slen < 13 || slen + 3 > avail)
        return;
    const size_t prog_info_len = ((size_t)(s[10] & 0x0F) << 8) | s[11];
    const size_t end = 3 + slen - 4;
    size_t i = 12 + prog_info_len;
    while (i + 5 <= end) {
        const uint8_t stream_type = s[i];
        const uint16_t es_pid = (uint16_t)(((s[i + 1] & 0x1F) << 8) | s[i + 2]);
        const size_t es_info_len = ((size_t)(s[i + 3] & 0x0F) << 8) | s[i + 4];
        if (stream_type == 0x0F) {  // ISO/IEC 13818-7 ADTS AAC
            ts->audio_pid = es_pid;
            return;
        }
        i += 5 + es_info_len;
    }
}

static bool adts_sync_at(const uint8_t* f, size_t len) {
    return len >= 2 && f[0] == 0xFF && (f[1] & 0xF6) == 0xF0;
}

static size_t adts_frame_len(const uint8_t* f) {
    return ((size_t)(f[3] & 0x03) << 11) | ((size_t)f[4] << 3) | (f[5] >> 5);
}

static bool acc_append(cgtn_ts_t* ts, const uint8_t* q, size_t n) {
    if (ts->acc_len + n > ts->acc_cap) {
        size_t cap = ts->acc_cap ? ts->acc_cap : 2048;
        while (cap < ts->acc_len + n)
            cap <<= 1;
        uint8_t* p = realloc(ts->acc, cap);
        if (!p)
            return false;
        ts->acc = p;
        ts->acc_cap = cap;
    }
    memcpy(ts->acc + ts->acc_len, q, n);
    ts->acc_len += n;
    return true;
}

static bool es_sink(cgtn_ts_t* ts, const uint8_t* q, size_t n, cgtn_ts_frame_cb_t cb, void* arg) {
    if (!acc_append(ts, q, n)) {
        // 伪同步的大帧长会把积压撑到需要扩容;瞬态堆碎片化导致的分配失败
        // 丢弃积压重同步即可,不把整轮直播判死。
        ts->acc_len = 0;
        if (!acc_append(ts, q, n))
            return false;
    }
    for (;;) {
        // 丢垃圾直到同步字位于缓冲头部。
        size_t scanned = 0;
        while (!adts_sync_at(ts->acc + scanned, ts->acc_len - scanned)) {
            if (ts->acc_len - scanned < 2)
                break;
            scanned++;
        }
        if (scanned) {
            memmove(ts->acc, ts->acc + scanned, ts->acc_len - scanned);
            ts->acc_len -= scanned;
        }
        if (ts->acc_len < 2)
            return true;  // 至多残留一个可能的 0xFF 前缀
        if (ts->acc_len < 7)
            return true;  // 帧头未收全
        const size_t flen = adts_frame_len(ts->acc);
        if (flen < 7) {
            // 伪同步:丢一个字节继续找。
            memmove(ts->acc, ts->acc + 1, ts->acc_len - 1);
            ts->acc_len--;
            continue;
        }
        if (ts->acc_len < flen)
            return true;  // 等后续数据
        cb(ts->acc, flen, arg);
        memmove(ts->acc, ts->acc + flen, ts->acc_len - flen);
        ts->acc_len -= flen;
    }
}

static bool feed_pes(cgtn_ts_t* ts, bool pusi, const uint8_t* q, size_t n, cgtn_ts_frame_cb_t cb,
                     void* arg) {
    if (pusi) {
        ts->in_pes = true;
        ts->pes_hdr_len = 0;
        ts->skip = 0;
    } else if (!ts->in_pes) {
        return true;
    }
    if (ts->pes_hdr_len < 9) {
        while (n && ts->pes_hdr_len < 9) {
            ts->pes_hdr[ts->pes_hdr_len++] = *q++;
            n--;
        }
        if (ts->pes_hdr_len < 9)
            return true;
        const uint8_t* h = ts->pes_hdr;
        if (h[0] != 0x00 || h[1] != 0x00 || h[2] != 0x01) {
            ts->in_pes = false;  // 不是 PES 起点,等下一个 PUSI 重新开始
            return true;
        }
        ts->skip = h[8];  // PES 可选头长度
    }
    while (n && ts->skip) {
        const size_t k = ts->skip < n ? ts->skip : n;
        q += k;
        n -= k;
        ts->skip -= k;
    }
    if (n == 0)
        return true;
    return es_sink(ts, q, n, cb, arg);
}

static bool process_packet(cgtn_ts_t* ts, const uint8_t* p, cgtn_ts_frame_cb_t cb, void* arg) {
    if (p[0] != TS_SYNC)
        return true;
    if (p[1] & 0x80)
        return true;  // transport_error_indicator
    const bool pusi = (p[1] & 0x40) != 0;
    const uint16_t pid = (uint16_t)(((p[1] & 0x1F) << 8) | p[2]);
    const uint8_t afc = (uint8_t)((p[3] >> 4) & 0x03);
    if ((afc & 0x01) == 0)
        return true;  // 无 payload

    size_t off = 4;
    if (afc & 0x02) {
        const size_t afl = p[4];
        if (afl > 182)
            return true;
        off = 5 + afl;
    }
    const uint8_t* pl = p + off;
    const size_t plen = TS_PKT_SIZE - off;

    if (pid == PID_PAT) {
        if (pusi)
            parse_pat(ts, pl, plen);
        return true;
    }
    if (ts->pmt_pid != PID_NULL && pid == ts->pmt_pid) {
        if (pusi)
            parse_pmt(ts, pl, plen);
        return true;
    }
    if (ts->audio_pid != PID_NULL && pid == ts->audio_pid) {
        return feed_pes(ts, pusi, pl, plen, cb, arg);
    }
    return true;
}

bool cgtn_ts_feed(cgtn_ts_t* ts, const uint8_t* data, size_t len, cgtn_ts_frame_cb_t cb,
                  void* arg) {
    while (len > 0) {
        if (ts->pkt_len == 0) {
            while (len > 0 && *data != TS_SYNC) {
                data++;
                len--;
            }
            if (len == 0)
                break;
        }
        size_t k = TS_PKT_SIZE - ts->pkt_len;
        if (k > len)
            k = len;
        memcpy(ts->pkt + ts->pkt_len, data, k);
        ts->pkt_len += k;
        data += k;
        len -= k;
        if (ts->pkt_len < TS_PKT_SIZE)
            break;
        ts->pkt_len = 0;
        if (ts->pkt[0] != TS_SYNC) {
            // 失步:丢掉首字节后保留余下字节,逐字节重新对齐。
            memmove(ts->pkt, ts->pkt + 1, TS_PKT_SIZE - 1);
            ts->pkt_len = TS_PKT_SIZE - 1;
            continue;
        }
        if (!process_packet(ts, ts->pkt, cb, arg))
            return false;
    }
    return true;
}
