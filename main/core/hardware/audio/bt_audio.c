// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/hardware/audio/bt_audio.h"

#include <math.h>
#include <string.h>

#include "core/hardware/audio/audio.h"
#include "core/hardware/audio/eq.h"
#include "core/hardware/audio/resampler.h"
#include "core/utils/power_service.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "bt_audio";

/* 输出缓冲帧容量：512 输入帧 × 最大 1.5 倍上采样（32k→48k）+ 相位余量 */
#define BT_AUDIO_OUT_FRAMES  1024

/* ringbuf 满时最长等待（ms）：给播放任务一点背压，但也不能无上限（暂停/切歌
 * 需要它尽快返回）；超时说明蓝牙侧严重滞后，丢块比拖死整条链路好。
 * ⚠ 2026-11 真机蓝牙实测：debug 的 performance_monitor 每 2 秒采集一次任务
 * 统计（会短暂停住系统 ~20ms），20ms 的等待会导致 ringbuf 每 2 秒丢 512 帧
 * （约 10ms 音频，可闻的周期性"咔哒"）。2026-11-18 由 100ms 提到 300ms：
 * ringbuf 已加大到 192KB，正常切歌/抖动不应再满，300ms 只是兜底；
 * ⚠ 该等待在 s_lock 内，极端情况下会让切歌/暂停最多晚 300ms 进入。 */
#define BT_AUDIO_SEND_WAIT_MS  300

static RingbufHandle_t s_rb = NULL;
static SemaphoreHandle_t s_lock = NULL;   /* 保护激活状态与重采样器（写线程/控制线程） */

static resampler_t s_rs;
static volatile bool s_active = false;
static volatile bool s_inited = false;
static volatile bool s_streaming = false;
static uint32_t s_src_fs = 0;
static uint32_t s_out_fs = 0;
/* 待应用的输出采样率（见 bt_audio_set_out_fs）：由生产者任务在下一块 PCM
   前应用，避免控制任务与高频写锁抢同一把 mutex。0 = 无挂起请求。 */
static volatile uint32_t s_pending_out_fs = 0;

static uint32_t s_gain_q16 = AUDIO_REPLAY_GAIN_UNITY;
static float s_soft_gain = 1.0f;

/* DSP 临时缓冲（PSRAM）：int16 → float、重采样输出、最终 int16 */
static float   *s_out_f32 = NULL;
static int16_t *s_i16 = NULL;

/* EQ 运行时（在 BT 线程内演化；参数版本变化时整体重载） */
static eq_runtime_t s_eq_rt;

/* 绝对音量 / 流控制回调（bt_service 注册） */
static bt_audio_absvol_cb_t s_absvol_cb = NULL;
static volatile bool s_absvol = false;
static bt_audio_stream_cb_t s_stream_cb = NULL;

static void *psram_alloc(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return p;
}

esp_err_t bt_audio_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_rb = xRingbufferCreateWithCaps(BT_AUDIO_RING_BYTES, RINGBUF_TYPE_BYTEBUF,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_rb == NULL) {
        ESP_LOGE(TAG, "create PCM ringbuf failed");
        return ESP_ERR_NO_MEM;
    }
    s_out_f32 = psram_alloc(BT_AUDIO_OUT_FRAMES * 2 * sizeof(float));
    s_i16     = psram_alloc(BT_AUDIO_OUT_FRAMES * 2 * sizeof(int16_t));
    if (s_out_f32 == NULL || s_i16 == NULL) {
        ESP_LOGE(TAG, "allocate DSP buffers failed");
        return ESP_ERR_NO_MEM;
    }
    memset(&s_eq_rt, 0, sizeof(s_eq_rt));
    s_inited = true;
    ESP_LOGI(TAG, "ready: ringbuf %u KB, out cap %d frames",
             (unsigned)(BT_AUDIO_RING_BYTES / 1024), BT_AUDIO_OUT_FRAMES);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 激活 / 采样率                                                        */
/* ------------------------------------------------------------------ */

/* 控制路径取锁：持锁者只做 DSP 计算（<1ms）、ring 发送已在锁外，所以这里
   正常是"立刻拿到"。给 5s 上限只是兜底（绝不 portMAX_DELAY 无限等），
   真超时说明有异常，打警告放弃本次调整，下一次事件会重试。 */
static bool bt_audio_lock(void)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(5000)) != pdTRUE) {
        TaskHandle_t holder = xSemaphoreGetMutexHolder(s_lock);
        ESP_LOGW(TAG, "lock timeout (control path), holder=%s",
                 holder != NULL ? pcTaskGetName(holder) : "none");
        return false;
    }
    return true;
}

void bt_audio_output_start(uint32_t src_fs, uint32_t out_fs)
{
    if (!s_inited || s_lock == NULL) {
        return;
    }
    if (src_fs == 0 || out_fs == 0) {
        return;
    }
    if (!bt_audio_lock()) {
        return;
    }

    /* 换输出起点：清掉旧数据/滤波器历史，避免上一路径的残留 */
    bt_audio_flush();
    eq_reset_state();

    if (s_rs.inited && s_rs.fs_in == src_fs && s_rs.fs_out == out_fs) {
        resampler_reset(&s_rs);
    } else if (resampler_init(&s_rs, src_fs, out_fs, BT_AUDIO_MAX_FRAMES) != ESP_OK) {
        ESP_LOGE(TAG, "resampler init failed (%u -> %u)", (unsigned)src_fs,
                 (unsigned)out_fs);
        s_active = false;
        xSemaphoreGive(s_lock);
        return;
    }
    s_src_fs = src_fs;
    s_out_fs = out_fs;
    s_pending_out_fs = 0;
    s_active = true;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "output active: %u -> %u Hz", (unsigned)src_fs,
             (unsigned)out_fs);
}

void bt_audio_output_stop(void)
{
    if (!s_inited || s_lock == NULL) {
        return;
    }
    if (!bt_audio_lock()) {
        return;
    }
    bool was = s_active;
    s_active = false;
    bt_audio_flush();
    if (s_rs.inited) {
        resampler_reset(&s_rs);
    }
    xSemaphoreGive(s_lock);

    if (was) {
        ESP_LOGI(TAG, "output stopped");
    }
}

void bt_audio_set_source_fs(uint32_t fs)
{
    if (!s_inited || fs == 0 || s_lock == NULL) {
        return;
    }
    if (!bt_audio_lock()) {
        return;
    }
    if (s_active && fs != s_src_fs && s_out_fs != 0) {
        if (resampler_init(&s_rs, fs, s_out_fs, BT_AUDIO_MAX_FRAMES) == ESP_OK) {
            s_src_fs = fs;
            resampler_reset(&s_rs);
            ESP_LOGI(TAG, "source fs -> %u Hz", (unsigned)fs);
        } else {
            ESP_LOGE(TAG, "resampler re-init failed for %u Hz", (unsigned)fs);
        }
    } else {
        s_src_fs = fs;
    }
    xSemaphoreGive(s_lock);
}

void bt_audio_set_out_fs(uint32_t fs)
{
    if (!s_inited || fs == 0 || s_lock == NULL) {
        return;
    }
    if (s_out_fs == fs) {
        return;   /* 已经是这个采样率：连锁都不用碰 */
    }
    if (!s_active) {
        /* 没有生产者：直接生效（仍加锁，避免与 output_start 交叉） */
        if (!bt_audio_lock()) {
            return;
        }
        s_out_fs = fs;
        s_pending_out_fs = 0;
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "output fs -> %u Hz (idle)", (unsigned)fs);
        return;
    }
    /* ⚠ 有生产者时**不在控制任务里重建重采样器**：生产者在 Core1 上优先级
       更高、每 10ms 左右拿一次锁，控制任务（bt_svc，prio 5）实测会连续 5s
       抢不到锁（真机日志 `lock timeout (control path)`）。改成写一个挂起值，
       由生产者自己在下一块 PCM 前应用——它是唯一使用重采样器的人，天然安全。 */
    s_pending_out_fs = fs;
    ESP_LOGI(TAG, "output fs -> %u Hz (deferred to producer)", (unsigned)fs);
}

uint32_t bt_audio_get_out_fs(void)
{
    return s_out_fs;
}

/* ------------------------------------------------------------------ */
/* PCM 写入与 DSP 链                                                     */
/* ------------------------------------------------------------------ */

void bt_audio_flush(void)
{
    if (s_rb == NULL) {
        return;
    }
    size_t sz = 0;
    void *item = NULL;
    while ((item = xRingbufferReceiveUpTo(s_rb, &sz, 0, BT_AUDIO_RING_BYTES)) != NULL) {
        vRingbufferReturnItem(s_rb, item);
    }
}

static inline int16_t f32_to_s16(float v)
{
    if (v > 1.0f) {
        v = 1.0f;
    } else if (v < -1.0f) {
        v = -1.0f;
    }
    return (int16_t)(v * 32767.0f);
}

void bt_audio_write(const float *samples, size_t frames)
{
    if (!s_active || !s_inited || samples == NULL || frames == 0 || s_lock == NULL) {
        return;
    }
    if (!s_rs.inited || s_out_fs == 0) {
        return;
    }
    /* 不检查 s_streaming：新歌/切歌时 A2DP 还处于 suspend→start 过渡期，
       这里先把 PCM 写进 ringbuf 预填充，start 后立即消费；若此时丢弃，
       会表现为「点开歌曲跳过开头」，且解码越快的格式（WAV）丢得越多。
       ringbuf 已加大到 192KB（约 1.1s@44.1k），覆盖 A2DP 切换间隙。 */

    const float gain = ((float)s_gain_q16 * (1.0f / 65536.0f)) * s_soft_gain;
    size_t done = 0;
    while (done < frames) {
        size_t chunk = frames - done;
        if (chunk > BT_AUDIO_MAX_FRAMES) {
            chunk = BT_AUDIO_MAX_FRAMES;
        }

        /* ⚠ 锁**只包住 DSP**，不包住 ring 发送：ring 满时 xRingbufferSend 会
           阻塞到 BT_AUDIO_SEND_WAIT_MS（300ms），持锁阻塞会饿死所有要拿
           s_lock 的控制路径（audio_bt_output_start 从 bt_svc 任务进来）。
           ⚠⚠ 同一函数里**只能有一对 take/give**（s_lock 是非递归互斥量，
           重复 take 会把自己永久锁死 —— 2026-11-24 真机事故：进度条不动、
           没有 PCM，就是外层 + 循环内各 take 一次导致的）。 */
        size_t n = 0;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool active = s_active;
        if (active && s_rs.inited) {
            /* 应用挂起的输出采样率变更（见 bt_audio_set_out_fs 注释） */
            uint32_t pending = s_pending_out_fs;
            if (pending != 0) {
                s_pending_out_fs = 0;
                if (pending != s_out_fs) {
                    uint32_t src = (s_src_fs != 0) ? s_src_fs : pending;
                    if (resampler_init(&s_rs, src, pending,
                                       BT_AUDIO_MAX_FRAMES) == ESP_OK) {
                        s_out_fs = pending;
                        resampler_reset(&s_rs);
                        ESP_LOGI(TAG, "output fs -> %u Hz (applied by producer)",
                                 (unsigned)pending);
                    } else {
                        ESP_LOGE(TAG, "resampler re-init failed for %u Hz out",
                                 (unsigned)pending);
                    }
                }
            }
            /* 重采样到蓝牙输出采样率（EQ 之前）；输入已是解码器直出的 float32 */
            n = resampler_process(&s_rs, samples + done * 2, chunk,
                                  s_out_f32, BT_AUDIO_OUT_FRAMES);
            if (n > 0) {
                /* EQ（系数已按 s_out_fs 计算）→ ×回放增益×软件音量 → int16 */
                eq_snapshot(&s_eq_rt);
                for (size_t i = 0; i < n; i++) {
                    float xl = eq_process_sample(&s_eq_rt, 0, s_out_f32[2 * i]);
                    float xr = eq_process_sample(&s_eq_rt, 1, s_out_f32[2 * i + 1]);
                    s_i16[2 * i]     = f32_to_s16(xl * gain);
                    s_i16[2 * i + 1] = f32_to_s16(xr * gain);
                }
            }
        }
        xSemaphoreGive(s_lock);

        if (!active) {
            /* 输出被停掉（断开/切回 DAC）：剩下的解码块不再需要 */
            return;
        }
        if (n > 0) {
            if (xRingbufferSend(s_rb, s_i16, n * 2 * sizeof(int16_t),
                                pdMS_TO_TICKS(BT_AUDIO_SEND_WAIT_MS)) != pdTRUE) {
                /* 蓝牙侧长时间不取数据（链路卡住）：丢弃本块，避免拖死播放 */
                static uint32_t s_drop_log_ms = 0;
                uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
                if (now_ms - s_drop_log_ms > 2000) {
                    s_drop_log_ms = now_ms;
                    ESP_LOGW(TAG, "ringbuf full, drop %u frames", (unsigned)n);
                }
            }
        }
        done += chunk;
    }
}

void bt_audio_set_gain_q16(uint32_t gain_q16)
{
    if (gain_q16 == 0) {
        gain_q16 = AUDIO_REPLAY_GAIN_UNITY;
    }
    s_gain_q16 = gain_q16;
}

void bt_audio_set_soft_gain(float gain)
{
    if (gain < 0.0f) {
        gain = 0.0f;
    } else if (gain > 1.0f) {
        gain = 1.0f;
    }
    s_soft_gain = gain;
}

/* ------------------------------------------------------------------ */
/* 绝对音量 / 流控制                                                     */
/* ------------------------------------------------------------------ */

void bt_audio_set_absvol_handler(bt_audio_absvol_cb_t cb)
{
    s_absvol_cb = cb;
}

void bt_audio_set_absvol_supported(bool supported)
{
    s_absvol = supported;
}

bool bt_audio_absvol_supported(void)
{
    return s_absvol;
}

void bt_audio_send_absvol(uint8_t level)
{
    if (s_absvol && s_absvol_cb != NULL) {
        s_absvol_cb(level);
    }
}

void bt_audio_set_stream_handler(bt_audio_stream_cb_t cb)
{
    s_stream_cb = cb;
}

void bt_audio_request_stream(bool start)
{
    if (s_stream_cb != NULL && s_active) {
        s_stream_cb(start);
    }
}

void bt_audio_notify_streaming(bool streaming)
{
    if (s_streaming == streaming) {
        return;
    }
    s_streaming = streaming;
    /* 播放线程的性能需求：蓝牙音频（重采样 + SBC/AAC 编码）在熄屏时不能只跑
       80MHz（实测会卡顿），交给 power_service 提高熄屏频率 */
    power_service_perf_set(POWER_PERF_BT_AUDIO, streaming);
    ESP_LOGI(TAG, "streaming %s", streaming ? "started" : "stopped");
}

/* ------------------------------------------------------------------ */
/* 应用层 A2DP 编码器的 PCM 取数口（bt_a2dp_encoder 任务上下文）           */
/* ------------------------------------------------------------------ */

size_t bt_audio_ring_frames(void)
{
    if (!s_inited || s_rb == NULL) {
        return 0;
    }
    /* BYTEBUF 的 GetCurFreeSize 返回"还能塞多少字节"；只读，不加锁
       （编码任务的统计用，水位误差一个数据块无所谓） */
    size_t free_sz = xRingbufferGetCurFreeSize(s_rb);
    if (free_sz >= BT_AUDIO_RING_BYTES) {
        return 0;
    }
    return (BT_AUDIO_RING_BYTES - free_sz) / (2u * sizeof(int16_t));
}

/**
 * @brief 从 ring 取 frames 帧交织 int16 PCM（不阻塞、不补静音）
 *
 * 由 bt_a2dp_encoder 的编码任务按媒体时钟节奏调用（见 bt_a2dp_encoder.c）。
 * 返回值可能小于 frames（ring 里数据不够），调用方负责把剩余部分补 0。
 */
size_t bt_audio_read_pcm(int16_t *dst, size_t frames)
{
    if (dst == NULL || frames == 0 || !s_inited || s_rb == NULL) {
        return 0;
    }
    const size_t want = frames * 2u * sizeof(int16_t);
    size_t got = 0;
    while (got < want) {
        size_t sz = 0;
        void *item = xRingbufferReceiveUpTo(s_rb, &sz, 0, want - got);
        if (item == NULL) {
            break;
        }
        memcpy((uint8_t *)dst + got, item, sz);
        vRingbufferReturnItem(s_rb, item);
        got += sz;
    }
    return got / (2u * sizeof(int16_t));
}
