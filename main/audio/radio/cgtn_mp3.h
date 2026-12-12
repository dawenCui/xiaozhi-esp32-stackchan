// main/cgtn_mp3.h —— 裸 MP3 解复用(MPEG1/2/2.5 Layer III,可带 ID3v2 前缀)。
// 供连续 ICY 流的电台使用(BBC World Service / NPR):传输无分片边界,
// 流也可能从一帧中间开始,解析器丢弃残片后按帧长重新对齐。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cgtn_mp3 cgtn_mp3_t;

// 每切出一个完整 MP3 帧回调一次;frame 仅在回调期间有效。
typedef void (*cgtn_mp3_frame_cb_t)(const uint8_t* frame, size_t len, void* arg);

cgtn_mp3_t* cgtn_mp3_new(void);
void cgtn_mp3_delete(cgtn_mp3_t* m);

// 喂入任意长度字节流;返回 false 表示内存分配失败。
bool cgtn_mp3_feed(cgtn_mp3_t* m, const uint8_t* data, size_t len, cgtn_mp3_frame_cb_t cb,
                   void* arg);

#ifdef __cplusplus
}
#endif
