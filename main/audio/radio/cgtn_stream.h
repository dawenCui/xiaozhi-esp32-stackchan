// main/audio/radio/cgtn_stream.h —— 固件电台引擎接口（拉流/解码/PCM 出口）。
//
// 与 folo-cgtn 版本的区别：去掉控制任务/快照/音量/挂起/暂停；
// 解码后的 PCM 经回调交给 radio_broadcast.cc（已重采样到 RADIO_OUTPUT_RATE）。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define RADIO_OUTPUT_RATE 24000  // 设备扬声器输出率（CoreS3，24 kHz）

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RADIO_FAIL_FETCH = 1,   // 拉流/播放列表/分片失败
    RADIO_FAIL_DECODE = 2,  // 解码器初始化失败或连续坏帧超限
} radio_fail_kind_t;

// 把一帧单声道 int16 PCM 交给上层播放；返回 false 表示上层已拒绝（停止/切代）。
typedef bool (*radio_pcm_sink_t)(const uint8_t* mono16, size_t bytes, uint32_t sample_rate);
// 失败通知；在 worker 任务上下文调用，实现方禁止阻塞。
typedef void (*radio_fail_notify_t)(radio_fail_kind_t kind);
// 首帧成功交给出口时调用一次；在 audio 任务上下文，禁止阻塞。
typedef void (*radio_playing_t)(void);

// 回调可能运行在 audio/fetch worker 或调用 radio_stream_start 的任务中；
// 回调内禁止调用 radio_stream_stop/radio_stream_start（会自等 ack 或误删自身）。
// 流失败后 worker 不自行回收：门面必须先 radio_stream_stop() 再重连。

// 一次性初始化（建 20KB 流缓冲与信号量）。可重复调用，仅更新回调。
esp_err_t radio_stream_init(radio_pcm_sink_t sink, radio_fail_notify_t fail,
                            radio_playing_t playing);

// 起一轮拉流+解码。channel 为 CGTN_CHANNELS 下标。
esp_err_t radio_stream_start(uint8_t channel);

// 停止当前一轮，回收两个 worker 任务。
void radio_stream_stop(void);

bool radio_stream_running(void);

#ifdef __cplusplus
}
#endif
