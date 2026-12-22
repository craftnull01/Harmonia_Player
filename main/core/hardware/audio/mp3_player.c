// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-FileCopyrightText: 2026 sAkura-IO
// SPDX-License-Identifier: Unlicense

#include "core/hardware/audio/mp3_player.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "core/audio_decoders/audio_codec_registry.h"
#include "core/hardware/audio/audio.h"
#include "core/hardware/audio/eq.h"
#include "core/utils/power_service.h"
#include "core/utils/task_psram.h"

#define PLAYER_PATH_MAX     512
/* 每次解码 512 帧（≈11.6ms @44.1k），与 audio.c 的输出块一致：
   小块高频写 I2S，缩短单次“解码→写”间隙，避免 80MHz 下 DMA 欠载。 */
#define PLAYER_PCM_FRAMES   512
/* Tremor 在首次解码时用 alloca 建 codebook 索引（约 8 字节/条目），
   24KB 对高复杂度 OGG 偏紧；栈在 PSRAM，直接给足余量。
   ⚠ 2026-11 由 64KB 提到 80KB：合并蓝牙后，`bt_audio_write()`（重采样 + 10 段
   EQ + 增益）在**同一个任务栈**上被调用，实测 48kHz OGG + 10 段 EQ + BT 流的
   高水位已到 61,016 B / 64KB（只剩 4.5KB）。栈在 PSRAM，加大不占内部 RAM。 */
#define PLAYER_TASK_STACK   (80 * 1024)
/* 解码/输出是用户可感知的最高优先级业务：取 FreeRTOS 可用的最高任务优先级，
 * 高于 LVGL（2）、UI 辅助任务与 deep_worker（6）。任务在 SD/I2S 读取和 DMA
 * 等待时阻塞让出 CPU，并不是忙等；UI 成帧/FFT/控件刷新不得压过解码任务。 */
#define PLAYER_TASK_PRIO    (configMAX_PRIORITIES - 1)
#define PLAYER_TASK_CORE    1

static const char *TAG = "mp3_player";

static volatile mp3_player_state_t s_state = MP3_STATE_IDLE;
static volatile bool s_paused;
static volatile bool s_stop;
static volatile bool s_seek_req;
static volatile uint32_t s_seek_target;
static volatile uint32_t s_frames_played;
static volatile uint32_t s_sample_rate;
static volatile uint32_t s_bits_per_sample;   /* 当前曲目原始位深（供 UI 显示） */
static volatile uint32_t s_duration_s;
static char s_path[PLAYER_PATH_MAX];
static uint32_t s_pending_gain = AUDIO_REPLAY_GAIN_UNITY;
/* 常驻播放任务（2026-11-24 起：**创建一次、永不删除**）
   ────────────────────────────────────────────────────────────────────
   原来是"每首歌建一个新任务、播完自删"：80KB PSRAM 栈 + TCB 每次分配/释放，
   既产生碎片（PSRAM 里 80KB 大块反复进出），又踩了 IDF WithCaps 的坑
   （静态任务必须 vTaskDeleteWithCaps，否则整块泄漏 —— 详见
   ideas_and_exps/PSRAM_TASK_STACK.md §6）。
   现在改成常驻 worker + 请求序号：切歌只是"写 s_path、s_req_seq++、唤醒"，
   栈与 TCB 从头到尾只有一份。 */
static TaskHandle_t s_task;
static volatile uint32_t s_req_seq;    /* 播放请求序号（mp3_play_locked 自增） */
static volatile uint32_t s_req_seen;   /* 任务已取走的序号 */
static volatile bool s_busy;           /* 任务正在处理一首（含"已请求、未开始"） */
static SemaphoreHandle_t s_done;
/* 串行化 mp3_player_play：player_controller 正常只在一个任务里调用，
 * 但停止回调里续播 + 用户/蓝牙事件可能并发进来，必须在入口互斥。 */
static SemaphoreHandle_t s_play_mux = NULL;
static mp3_player_stopped_cb_t s_stopped_cb;

/* 控制请求（恢复/停止/seek/切歌）唤醒播放任务：
   暂停期间任务阻塞在 ulTaskNotifyTake(portMAX_DELAY)，不能再靠 50ms 轮询
   发现状态变化，因此所有能解除暂停等待的接口都必须先改状态、再发通知。
   任务正在播放时收到通知也安全：计数信号会在之后的暂停等待或空闲等待中
   被消费一次并重新检查状态，不会丢失请求，也不会误触发播放。 */
static void mp3_player_notify_task(void)
{
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

static esp_err_t init_sync(void)
{
    if (s_done == NULL) {
        s_done = xSemaphoreCreateBinary();
    }
    if (s_play_mux == NULL) {
        s_play_mux = xSemaphoreCreateMutex();
    }
    return (s_done != NULL && s_play_mux != NULL) ? ESP_OK : ESP_ERR_NO_MEM;
}

/* 播一首（在常驻播放任务上下文里调用）：按 s_path 打开解码器 → 解码写 I2S，
   直到播完 / 被要求停止 / 出错。返回停止原因。
   ⚠ 本函数**不创建也不删除任务**，也不改 s_task —— 任务本身常驻（见上）。 */
static mp3_player_stop_reason_t player_play_one(void)
{
    mp3_player_stop_reason_t reason = MP3_STOP_NATURAL;
    audio_codec_t *dec = NULL;
    float *pcm = NULL;
    audio_fs_t fs = AUDIO_FS_48000;
    uint32_t channels = 2;
    uint32_t sr = 0;
    bool paused_applied = false;
    bool started = false;
    char err[128] = "";

    /* 区分"文件不存在"和"解码失败"，供控制器的坏曲分类使用 */
    FILE *probe = fopen(s_path, "rb");
    if (!probe) {
        reason = MP3_STOP_FILE_MISSING;
        goto cleanup;
    }
    fclose(probe);

    dec = audio_codec_open(s_path, err, sizeof(err));
    if (!dec) {
        ESP_LOGE(TAG, "open decoder failed: %s (%s)", s_path, err);
        reason = MP3_STOP_DATA_CORRUPT;
        goto cleanup;
    }

    sr = audio_codec_sample_rate(dec);
    channels = audio_codec_channels(dec);
    /* 采样率白名单：32k/44.1k/48k/88.2k/96k（CS43131 ASP_SPRATE 支持；
       MP3 规格最高 48k，88.2/96k 只会来自 FLAC/WAV） */
    if (sr != 32000 && sr != 44100 && sr != 48000 &&
        sr != 88200 && sr != 96000) {
        ESP_LOGW(TAG, "unsupported sample rate: %u", (unsigned)sr);
        reason = MP3_STOP_FORMAT_UNSUPPORTED;
        goto cleanup;
    }
    if (channels != 1 && channels != 2) {
        ESP_LOGW(TAG, "unsupported channels: %u", (unsigned)channels);
        reason = MP3_STOP_FORMAT_UNSUPPORTED;
        goto cleanup;
    }
    fs = (audio_fs_t)sr;

    s_sample_rate = sr;
    s_bits_per_sample = audio_codec_bits_per_sample(dec);
    s_frames_played = 0;
    s_duration_s = (uint32_t)(audio_codec_total_frames(dec) / sr);

    if (s_stop) {
        reason = MP3_STOP_USER;
        goto cleanup;
    }

    /* PCM 512×2×4 = 4KB（float32），优先内部 RAM，避开 PSRAM 读延迟 */
    pcm = heap_caps_malloc(sizeof(float) * PLAYER_PCM_FRAMES * 2,
                           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!pcm) {
        pcm = heap_caps_malloc(sizeof(float) * PLAYER_PCM_FRAMES * 2,
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!pcm) {
        pcm = malloc(sizeof(int16_t) * PLAYER_PCM_FRAMES * 2);
    }
    if (!pcm) {
        reason = MP3_STOP_DATA_CORRUPT;
        goto cleanup;
    }

    /* 与旧曲的 EQ 历史状态解耦；采样率变化时 audio_configure_fs 会重算系数 */
    eq_reset_state();
    audio_set_replay_gain(s_pending_gain);

    if (audio_pcm_start(fs) != ESP_OK) {
        reason = MP3_STOP_DATA_CORRUPT;
        goto cleanup;
    }
    /* 息屏下切歌：立即按新采样率调频（否则守护任务的 1 秒 tick 会让
       96k 开头最多 1 秒跑在 80MHz 上，出现瞬间卡顿） */
    power_service_refresh_freq();

    while (!s_stop) {
        if (s_seek_req) {
            uint32_t target = s_seek_target;
            if (s_duration_s && target > s_duration_s) {
                target = s_duration_s;
            }
            bool was_playing = !s_paused && !paused_applied;
            if (was_playing) {
                audio_pcm_stop();
            }
            if (audio_codec_seek(dec, target) == ESP_OK) {
                s_frames_played = target * sr;
            } else {
                ESP_LOGW(TAG, "seek to %u s failed", (unsigned)target);
            }
            s_seek_req = false;
            if (was_playing) {
                if (audio_pcm_start(fs) != ESP_OK) {
                    reason = MP3_STOP_DATA_CORRUPT;
                    break;
                }
                power_service_refresh_freq();   /* seek 后恢复：采样率不变，但可能刚从暂停低频恢复 */
            }
        }

        if (s_paused) {
            if (!paused_applied) {
                audio_pcm_stop();
                paused_applied = true;
                /* 停掉 I2S 后立即刷新电源策略：息屏暂停时能马上允许
                   light sleep（不必等 power_service 的 1s 轮询） */
                power_service_refresh_freq();
            }
            /* 暂停态彻底阻塞（每秒 0 次唤醒），等 resume/stop/seek/切歌通知。
               **不能只等通知不看状态**：通知可能早于进入阻塞到达，也可能来自
               已经处理过的旧请求；每次醒来都重新检查条件，只有确实恢复播放
               才继续往下走，否则继续阻塞。 */
            while (s_paused && !s_stop && !s_seek_req) {
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            }
            continue;
        }
        if (paused_applied) {
            if (audio_pcm_start(fs) != ESP_OK) {
                reason = MP3_STOP_DATA_CORRUPT;
                break;
            }
            power_service_refresh_freq();   /* 暂停期间可能已降频，恢复立即升回 */
            paused_applied = false;
        }

        int frames = audio_codec_read(dec, pcm, PLAYER_PCM_FRAMES);
        if (frames <= 0) {
            break;
        }
        started = true;

        if (channels == 1) {
            for (int i = frames - 1; i >= 0; i--) {
                pcm[i * 2] = pcm[i];
                pcm[i * 2 + 1] = pcm[i];
            }
        }

        if (audio_pcm_write(pcm, (size_t)frames) != ESP_OK) {
            reason = MP3_STOP_DATA_CORRUPT;
            break;
        }
        s_frames_played += (uint32_t)frames;
    }

    if (s_stop) {
        reason = MP3_STOP_USER;
    } else if (!started && reason == MP3_STOP_NATURAL) {
        reason = MP3_STOP_DATA_CORRUPT;
    }

cleanup:
    if (pcm) {
        free(pcm);
    }
    audio_pcm_stop();
    if (dec) {
        audio_codec_close(dec);
    }
    return reason;
}

/* 常驻播放任务：等请求 → 播一首 → 复位状态 → 回调 → 再等请求。
   切歌/停止都不会销毁本任务，所以 80KB PSRAM 栈与 TCB 只分配一次。 */
static void player_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* 等新的播放请求。用 ulTaskNotifyTake（计数信号）：即使请求在
           "检查序号"与"进入阻塞"之间到达，通知值也不会丢。 */
        while (s_req_seen == s_req_seq) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
        s_req_seen = s_req_seq;

        const mp3_player_stop_reason_t reason = player_play_one();

        /* 复位到空闲：顺序与旧实现一致（先 IDLE、再给 s_done、最后回调），
           这样控制器可以在停止回调里安全地直接发起下一首 */
        s_stop = false;
        s_paused = false;
        s_seek_req = false;
        s_state = MP3_STATE_IDLE;
        s_busy = false;
        /* 播完/停止后状态从 PLAYING/PAUSED 变为 IDLE：立即通知电源服务重算
           目标频率与自动 light sleep（否则息屏下要等心跳才生效）。 */
        power_service_refresh_freq();
        if (s_done) {
            xSemaphoreGive(s_done);
        }

        mp3_player_stopped_cb_t cb = s_stopped_cb;
        if (cb) {
            cb(reason);
        }
        ESP_LOGI(TAG, "track finished (reason=%d), waiting for next request",
                 (int)reason);
    }
}

static esp_err_t mp3_play_locked(const char *path)
{
    if (!path || !path[0] || strlen(path) >= sizeof(s_path)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (init_sync() != ESP_OK) {
        return ESP_ERR_NO_MEM;
    }

    /* 常驻任务：首次播放时建一次，之后一直复用 */
    if (s_task == NULL) {
        if (task_create_psram_stack(player_task, "mp3_play",
                                    PLAYER_TASK_STACK, NULL,
                                    PLAYER_TASK_PRIO, &s_task,
                                    PLAYER_TASK_CORE) != pdPASS) {
            s_task = NULL;
            s_state = MP3_STATE_IDLE;
            return ESP_ERR_NO_MEM;
        }
    }

    const bool from_player = (xTaskGetCurrentTaskHandle() == s_task);

    /* 旧曲必须完全退出后再换 s_path（任务只在"空闲"时读 s_path）。 */
    if (s_busy) {
        if (from_player) {
            /* 在**停止回调里续播**（player_controller 的自动下一首就走这里）：
               回调已经运行在播放任务自己身上，此时上一首已经收尾（s_busy 已
               清、s_done 已给），不能等 s_done —— 那是等自己，会死锁。
               直接登记请求返回，回调结束后任务循环立刻取到。 */
        } else {
            s_stop = true;
            s_paused = false;
            /* 暂停阻塞态需要主动唤醒，否则这里会等 s_done 超时（3s） */
            mp3_player_notify_task();
            if (xSemaphoreTake(s_done, pdMS_TO_TICKS(3000)) != pdTRUE) {
                ESP_LOGE(TAG, "stop old track timeout");
                return ESP_ERR_TIMEOUT;
            }
        }
    }
    xSemaphoreTake(s_done, 0);

    snprintf(s_path, sizeof(s_path), "%s", path);
    s_paused = false;
    s_stop = false;
    s_seek_req = false;
    s_seek_target = 0;
    s_frames_played = 0;
    s_sample_rate = 0;
    s_bits_per_sample = 0;
    s_duration_s = 0;
    s_state = MP3_STATE_PLAYING;

    /* 登记请求并唤醒常驻任务（s_busy 先置 true，供下一次 play 判断"要不要等旧曲"） */
    s_busy = true;
    s_req_seq++;
    mp3_player_notify_task();
    return ESP_OK;
}

esp_err_t mp3_player_play(const char *path)
{
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (init_sync() != ESP_OK) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_play_mux, portMAX_DELAY);
    esp_err_t ret = mp3_play_locked(path);
    xSemaphoreGive(s_play_mux);
    return ret;
}

esp_err_t mp3_player_pause(void)
{
    if (s_state != MP3_STATE_PLAYING) {
        return ESP_ERR_INVALID_STATE;
    }
    s_paused = true;
    s_state = MP3_STATE_PAUSED;
    return ESP_OK;
}

esp_err_t mp3_player_resume(void)
{
    if (s_state != MP3_STATE_PAUSED) {
        return ESP_ERR_INVALID_STATE;
    }
    s_paused = false;
    s_state = MP3_STATE_PLAYING;
    mp3_player_notify_task();
    return ESP_OK;
}

esp_err_t mp3_player_stop(void)
{
    /* ⚠ 任务常驻，所以判断条件改用 s_busy（"有没有在播"），不能用 s_task==NULL
       （它从首次播放起就一直非空） */
    if (s_state == MP3_STATE_IDLE && !s_busy) {
        return ESP_OK;
    }
    /* 非阻塞：与旧实现一致，由播放任务收尾后置 IDLE */
    s_stop = true;
    s_paused = false;
    mp3_player_notify_task();
    return ESP_OK;
}

esp_err_t mp3_player_seek(uint32_t target_s)
{
    if (s_state == MP3_STATE_IDLE) {
        return ESP_ERR_INVALID_STATE;
    }
    s_seek_target = target_s;
    s_seek_req = true;
    mp3_player_notify_task();
    return ESP_OK;
}

mp3_player_state_t mp3_player_get_state(void)
{
    return s_state;
}

uint32_t mp3_player_get_position_s(void)
{
    uint32_t sr = s_sample_rate;
    return sr ? s_frames_played / sr : 0;
}

uint32_t mp3_player_get_position_ms(void)
{
    uint32_t sr = s_sample_rate;
    if (sr == 0) {
        return 0;
    }
    /* 先扩成 64 位再乘 1000，避免 32 位溢出；s_frames_played 由播放任务
       单调写入，读取本身是原子的，最多比实际晚一个 PCM 块。 */
    return (uint32_t)(((uint64_t)s_frames_played * 1000u) / sr);
}

uint32_t mp3_player_get_duration_s(void)
{
    return s_duration_s;
}

uint32_t mp3_player_get_sample_rate(void)
{
    return s_sample_rate;
}

uint32_t mp3_player_get_bits_per_sample(void)
{
    return s_bits_per_sample;
}

void mp3_player_set_stopped_callback(mp3_player_stopped_cb_t cb)
{
    s_stopped_cb = cb;
}

void mp3_player_set_gain(uint32_t gain_q16)
{
    s_pending_gain = gain_q16;
}
