// main/cgtn_adts.h —— 裸 ADTS AAC 解复用:跳过 ID3v2 标签,按 ADTS 帧长切帧。
// 供 HLS 直接提供 .aac 分片的电台使用(VOA):分片开头是 1~2 个 ID3 标签,
// 之后是连续的 ADTS 帧,解码器可直接吃整帧。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cgtn_adts cgtn_adts_t;

// 每切出一个完整 ADTS 帧回调一次;frame 仅在回调期间有效。
typedef void (*cgtn_adts_frame_cb_t)(const uint8_t* frame, size_t len, void* arg);

cgtn_adts_t* cgtn_adts_new(void);
void cgtn_adts_delete(cgtn_adts_t* a);

// 喂入任意长度字节流;返回 false 表示内存分配失败。
bool cgtn_adts_feed(cgtn_adts_t* a, const uint8_t* data, size_t len, cgtn_adts_frame_cb_t cb,
                    void* arg);

#ifdef __cplusplus
}
#endif
