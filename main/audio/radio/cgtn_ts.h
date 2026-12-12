// main/cgtn_ts.h —— 最小 MPEG-TS 解复用:从直播 TS 字节流中提取 ADTS AAC 帧
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CGTN_TS_PID_NONE 0x1FFF

typedef struct cgtn_ts cgtn_ts_t;

// 每提取出一个完整 ADTS 帧回调一次;frame 仅在回调期间有效。
typedef void (*cgtn_ts_frame_cb_t)(const uint8_t* frame, size_t len, void* arg);

cgtn_ts_t* cgtn_ts_new(void);
void cgtn_ts_delete(cgtn_ts_t* ts);

// 喂入任意长度的 TS 字节流,切出的完整 ADTS 帧经回调返回。
// 仅在内存分配失败时返回 false。
bool cgtn_ts_feed(cgtn_ts_t* ts, const uint8_t* data, size_t len, cgtn_ts_frame_cb_t cb, void* arg);

// 已识别到的 ADTS AAC 音频 PID;尚未识别时返回 CGTN_TS_PID_NONE。
uint16_t cgtn_ts_audio_pid(const cgtn_ts_t* ts);

#ifdef __cplusplus
}
#endif
