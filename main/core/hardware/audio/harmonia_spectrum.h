#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 播放链路的无锁频谱采样通道（Harmonia Grid 26 段柱状图的数据源）。
 *
 * 音频任务只做两次小块内存拷贝，不分配、不加锁、不做 FFT；
 * FFT 与对数分档由 UI 任务按需调用 harmonia_spectrum_analyze() 完成。
 */
#define HARMONIA_SPEC_FFT_N     512u
#define HARMONIA_SPEC_BARS      26u

/** 清空采样状态（播放器重新初始化时调用，不分配内存）。 */
void harmonia_spectrum_reset(void);

/**
 * @brief 音频任务提交一段解码后的立体声 float PCM
 * @param interleaved L/R 交替样本，调用后不再被本模块引用
 * @param frames 帧数（每帧两个 float）
 *
 * 只写模块静态环形缓冲和最新 512 帧镜像，属于固定耗时的实时路径；
 * 不做频域运算，也不调用任何可能阻塞的 LVGL / NVS / 日志接口。
 */
void harmonia_spectrum_push_pcm(const float *interleaved, size_t frames);

/**
 * @brief UI 任务读取最新 PCM 快照
 * @param out 512 个单声道样本（按时间先后排列）
 * @param epoch_out 可选：采样位置计数；未变化说明没有新 PCM，可直接输出低电平
 * @return true 读到一致快照；false 表示音频任务恰在写入，可沿用上一帧
 */
bool harmonia_spectrum_copy(float out[HARMONIA_SPEC_FFT_N], uint32_t *epoch_out);

/**
 * @brief 对一拍 512 帧做 Hann 窗 FFT，并映射成 26 个 0..100 的对数频段能量值
 * @param samples 512 个单声道样本
 * @param sample_rate 当前解码器输出采样率（例如 44100/48000/96000）
 * @param out 26 个柱高百分比
 *
 * 仅允许单个 UI 消费方调用；工作区为模块内静态缓冲，避免占用 LVGL 任务栈。
 */
void harmonia_spectrum_analyze(const float samples[HARMONIA_SPEC_FFT_N],
                               uint32_t sample_rate,
                               uint8_t out[HARMONIA_SPEC_BARS]);

#ifdef __cplusplus
}
#endif
