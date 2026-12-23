#include "core/hardware/audio/harmonia_recorder.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/hardware/audio/audio.h"
#include "core/hardware/rtc.h"
#include "core/hardware/sd_card.h"
#include "core/storage/config_store.h"
#include "core/utils/task_psram.h"

#include "driver/i2s_pdm.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "harmonia_rec";

/*
 * WAV 固定参数：IMA-ADPCM 每个数据块 256 字节、含 505 个采样，
 * 最大程度沿用说明文档的格式；16k 单声道每秒约 8110 字节。
 */
#define REC_BLOCK_ALIGN          256u
#define REC_SAMPLES_PER_BLOCK    505u
#define REC_WAV_HEADER_BYTES     60u
#define REC_TASK_STACK_BYTES     (16u * 1024u)
#define REC_TASK_PRIORITY        5
#define REC_SYNC_BLOCK_INTERVAL  64u
#define PLAY_SAMPLES_PER_CHUNK   320u

/* ---------------- IMA-ADPCM 编解码表（标准 DVI4 系数） ---------------- */

static const int8_t s_ima_index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
};

static const int16_t s_ima_step_table[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31,
    34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143,
    157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544,
    598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878,
    2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894,
    6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
    18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

static inline uint16_t rec_get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rec_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void rec_put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void rec_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline int16_t rec_clamp_s16(int32_t v)
{
    if (v > 32767) {
        return 32767;
    }
    if (v < -32768) {
        return -32768;
    }
    return (int16_t)v;
}

static inline int rec_clamp_index(int v)
{
    if (v < 0) {
        return 0;
    }
    if (v > 88) {
        return 88;
    }
    return v;
}

/* 编码一个采样，返回 4-bit nibble，同时更新预测器与步长索引。 */
static uint8_t rec_ima_encode(int16_t sample, int32_t *pred, int *index)
{
    const int32_t step = s_ima_step_table[*index];
    int32_t diff = (int32_t)sample - *pred;
    uint8_t nibble = 0;
    if (diff < 0) {
        nibble = 8;
        diff = -diff;
    }

    int32_t vpdiff = step >> 3;
    if (diff >= step) {
        nibble |= 4;
        diff -= step;
        vpdiff += step;
    }
    if (diff >= (step >> 1)) {
        nibble |= 2;
        diff -= step >> 1;
        vpdiff += step >> 1;
    }
    if (diff >= (step >> 2)) {
        nibble |= 1;
        diff -= step >> 2;
        vpdiff += step >> 2;
    }

    if (nibble & 8) {
        *pred = rec_clamp_s16(*pred - vpdiff);
    } else {
        *pred = rec_clamp_s16(*pred + vpdiff);
    }
    *index = rec_clamp_index(*index + s_ima_index_table[nibble]);
    return nibble;
}

static int16_t rec_ima_decode(uint8_t nibble, int32_t *pred, int *index)
{
    const int32_t step = s_ima_step_table[*index];
    int32_t vpdiff = step >> 3;
    if (nibble & 4) {
        vpdiff += step;
    }
    if (nibble & 2) {
        vpdiff += step >> 1;
    }
    if (nibble & 1) {
        vpdiff += step >> 2;
    }
    if (nibble & 8) {
        *pred = rec_clamp_s16(*pred - vpdiff);
    } else {
        *pred = rec_clamp_s16(*pred + vpdiff);
    }
    *index = rec_clamp_index(*index + s_ima_index_table[nibble & 7]);
    return (int16_t)*pred;
}

static void rec_decode_block(const uint8_t block[REC_BLOCK_ALIGN],
                             int16_t *pcm, uint32_t pcm_capacity)
{
    int32_t pred = (int16_t)rec_get_le16(block);
    int index = rec_clamp_index(block[2]);
    const uint32_t count = (pcm_capacity < REC_SAMPLES_PER_BLOCK)
                               ? pcm_capacity
                               : REC_SAMPLES_PER_BLOCK;
    if (count == 0) {
        return;
    }
    pcm[0] = (int16_t)pred;
    uint32_t out = 1;
    for (uint32_t i = 0; i < REC_BLOCK_ALIGN - 4 && out < count; i++) {
        const uint8_t b = block[4 + i];
        pcm[out++] = rec_ima_decode(b & 0x0f, &pred, &index);
        if (out < count) {
            pcm[out++] = rec_ima_decode((b >> 4) & 0x0f, &pred, &index);
        }
    }
}

/* ---------------- WAV 存储格式 ---------------- */

typedef struct {
    uint32_t total_samples;
    uint32_t data_bytes;
    uint32_t sample_rate;
    uint32_t duration_ms;
} rec_wav_info_t;

static void rec_build_header(uint8_t h[REC_WAV_HEADER_BYTES],
                             uint32_t total_samples, uint32_t data_bytes)
{
    memset(h, 0, REC_WAV_HEADER_BYTES);
    memcpy(h + 0, "RIFF", 4);
    rec_put_le32(h + 4, (uint32_t)(REC_WAV_HEADER_BYTES - 8u) + data_bytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    rec_put_le32(h + 16, 20);
    rec_put_le16(h + 20, 17);                  /* WAVE_FORMAT_IMA_ADPCM */
    rec_put_le16(h + 22, 1);                   /* 单声道 */
    rec_put_le32(h + 24, HARMONIA_RECORDER_RATE_HZ);
    rec_put_le32(h + 28, (HARMONIA_RECORDER_RATE_HZ * REC_BLOCK_ALIGN) /
                             REC_SAMPLES_PER_BLOCK);
    rec_put_le16(h + 32, REC_BLOCK_ALIGN);
    rec_put_le16(h + 34, 4);                   /* 每采样 4 bit */
    rec_put_le16(h + 36, 2);                   /* cbSize */
    rec_put_le16(h + 38, REC_SAMPLES_PER_BLOCK);
    memcpy(h + 40, "fact", 4);
    rec_put_le32(h + 44, 4);
    rec_put_le32(h + 48, total_samples);
    memcpy(h + 52, "data", 4);
    rec_put_le32(h + 56, data_bytes);
}

static bool rec_write_header(FILE *fp, uint32_t total_samples, uint32_t data_bytes)
{
    uint8_t h[REC_WAV_HEADER_BYTES];
    rec_build_header(h, total_samples, data_bytes);
    if (fseek(fp, 0, SEEK_SET) != 0) {
        return false;
    }
    if (fwrite(h, 1, sizeof(h), fp) != sizeof(h)) {
        return false;
    }
    return fflush(fp) == 0;
}

static bool rec_parse_wav(FILE *fp, rec_wav_info_t *out)
{
    uint8_t h[REC_WAV_HEADER_BYTES];
    if (fseek(fp, 0, SEEK_SET) != 0 || fread(h, 1, sizeof(h), fp) != sizeof(h)) {
        return false;
    }
    if (memcmp(h, "RIFF", 4) != 0 || memcmp(h + 8, "WAVEfmt ", 8) != 0 ||
        memcmp(h + 40, "fact", 4) != 0 || memcmp(h + 52, "data", 4) != 0) {
        return false;
    }
    if (rec_get_le16(h + 20) != 17 || rec_get_le16(h + 22) != 1 ||
        rec_get_le32(h + 24) != HARMONIA_RECORDER_RATE_HZ ||
        rec_get_le16(h + 32) != REC_BLOCK_ALIGN || rec_get_le16(h + 34) != 4 ||
        rec_get_le16(h + 38) != REC_SAMPLES_PER_BLOCK ||
        rec_get_le32(h + 16) != 20 || rec_get_le32(h + 44) != 4) {
        return false;
    }
    const uint32_t sample_rate = rec_get_le32(h + 24);
    const uint32_t total = rec_get_le32(h + 48);
    const uint32_t data_bytes = rec_get_le32(h + 56);
    if (data_bytes % REC_BLOCK_ALIGN != 0) {
        return false;
    }
    const uint32_t max_samples =
        (data_bytes / REC_BLOCK_ALIGN) * REC_SAMPLES_PER_BLOCK;
    if (total == 0 || total > max_samples) {
        return false;
    }
    out->total_samples = total;
    out->data_bytes = data_bytes;
    out->sample_rate = sample_rate;
    out->duration_ms = (uint32_t)(((uint64_t)total * 1000u) / sample_rate);
    return true;
}

static bool rec_item_from_path(const char *path, const char *name,
                               harmonia_recorder_item_t *out)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return false;
    }
    rec_wav_info_t info;
    bool ok = rec_parse_wav(fp, &info);
    fclose(fp);
    if (!ok) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (strlen(name) >= sizeof(out->name)) {
        return false;
    }
    strcpy(out->name, name);
    out->duration_ms = info.duration_ms;
    out->file_bytes = info.data_bytes + REC_WAV_HEADER_BYTES;
    out->sample_rate = info.sample_rate;
    return true;
}

static bool rec_ensure_dir(void)
{
    struct stat st;
    if (stat(HARMONIA_RECORDER_DIR, &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    if (mkdir(HARMONIA_RECORDER_DIR, 0775) == 0 || errno == EEXIST) {
        return stat(HARMONIA_RECORDER_DIR, &st) == 0 && S_ISDIR(st.st_mode);
    }
    return false;
}

/* ---------------- 共享状态 ---------------- */

static bool s_initialized;
static char s_last_error[64] = "";
static volatile bool s_rec_active;
static volatile bool s_rec_stop_requested;
static volatile bool s_rec_paused;
static volatile bool s_rec_done = true;
static volatile bool s_rec_saved_ok;
static volatile uint32_t s_rec_samples;
static volatile uint32_t s_rec_data_bytes;
static volatile uint8_t s_rec_peak;
static FILE *s_rec_fp;
static char s_rec_path[160];

static i2s_chan_handle_t s_pdm_rx;
static bool s_pdm_ready;

static volatile bool s_play_active;
static volatile bool s_play_stop_requested;
static volatile bool s_play_paused;
static volatile bool s_play_seek_pending;
static volatile uint32_t s_play_seek_ms;
static volatile uint32_t s_play_position_samples;
static volatile uint32_t s_play_total_samples;
static volatile uint32_t s_play_rate;
static volatile uint8_t s_play_peak;
static FILE *s_play_fp;
static char s_play_name[48];
static float *s_play_out;

static char s_active_name[48];
static volatile bool s_event_pending;
static harmonia_recorder_save_event_t s_event;

/* 波形峰值：约 -12dBFS 映射到满幅，并带少量保持，避免 UI 50ms 刷新错过短促语音。 */
static uint8_t rec_wave_peak(int32_t peak)
{
    if (peak < 0) {
        peak = -peak;
    }
    if (peak >= 8192) {
        return 255u;
    }
    return (uint8_t)(peak >> 5);
}

static void rec_wave_peak_update(volatile uint8_t *held, int32_t peak)
{
    const uint8_t fresh = rec_wave_peak(peak);
    if (fresh >= *held) {
        *held = fresh;
    } else if (*held > 0) {
        const uint8_t fall = (uint8_t)(*held / 8u + 1u);
        *held = (*held > fall) ? (uint8_t)(*held - fall) : 0u;
    }
}

static void rec_set_error(const char *text)
{
    snprintf(s_last_error, sizeof(s_last_error), "%s", text != NULL ? text : "");
}

const char *harmonia_recorder_last_error(void)
{
    return s_last_error;
}

bool harmonia_recorder_last_saved_ok(void)
{
    return s_rec_saved_ok;
}

static harmonia_recorder_mode_t rec_mode(void)
{
    if (s_rec_active) {
        return s_rec_paused ? HARMONIA_REC_MODE_REC_PAUSED
                            : HARMONIA_REC_MODE_RECORDING;
    }
    if (s_play_active) {
        return s_play_paused ? HARMONIA_REC_MODE_PLAY_PAUSED
                             : HARMONIA_REC_MODE_PLAYING;
    }
    return HARMONIA_REC_MODE_IDLE;
}

/* ---------------- PDM 麦克风 ---------------- */

static bool rec_pdm_init(void)
{
    if (s_pdm_ready) {
        return true;
    }
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    cc.dma_desc_num = 8;
    cc.dma_frame_num = 240;
    cc.auto_clear_after_cb = false;
    esp_err_t err = i2s_new_channel(&cc, NULL, &s_pdm_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel(PDM RX) failed: %s", esp_err_to_name(err));
        return false;
    }

    i2s_pdm_rx_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.clk_cfg = (i2s_pdm_rx_clk_config_t)I2S_PDM_RX_CLK_DEFAULT_CONFIG(
        HARMONIA_RECORDER_RATE_HZ);
    cfg.slot_cfg = (i2s_pdm_rx_slot_config_t)I2S_PDM_RX_SLOT_PCM_FMT_DEFAULT_CONFIG(
        I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
    /* 原理图 L/R# 接 3V3，麦克风数据在右声道时隙输出。 */
    cfg.slot_cfg.slot_mask = I2S_PDM_SLOT_RIGHT;
    cfg.slot_cfg.hp_en = true;
    cfg.slot_cfg.hp_cut_off_freq_hz = 35.5f;
    /* 数字放大 8 倍，让正常说话/环境声的 PCM 峰谷足够驱动电平显示。 */
    cfg.slot_cfg.amplify_num = 8;
    cfg.gpio_cfg.clk = GPIO_NUM_6;
    cfg.gpio_cfg.din = GPIO_NUM_2;
    cfg.gpio_cfg.invert_flags.clk_inv = false;

    err = i2s_channel_init_pdm_rx_mode(s_pdm_rx, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_pdm_rx_mode failed: %s", esp_err_to_name(err));
        i2s_del_channel(s_pdm_rx);
        s_pdm_rx = NULL;
        return false;
    }
    s_pdm_ready = true;
    ESP_LOGI(TAG, "PDM RX ready: DATA=GPIO2 CLK=GPIO6 16kHz mono");
    return true;
}

/* ---------------- 录音后台任务 ---------------- */

static int16_t s_rec_pending[REC_SAMPLES_PER_BLOCK];
static uint32_t s_rec_pending_count;

static bool rec_write_adpcm_block(bool force)
{
    if (s_rec_pending_count == 0 || (!force && s_rec_pending_count < REC_SAMPLES_PER_BLOCK)) {
        return true;
    }
    uint8_t block[REC_BLOCK_ALIGN];
    memset(block, 0, sizeof(block));
    const uint32_t actual = s_rec_pending_count;
    for (uint32_t i = actual; i < REC_SAMPLES_PER_BLOCK; i++) {
        s_rec_pending[i] = 0;
    }

    int32_t pred = s_rec_pending[0];
    int index = 0;
    rec_put_le16(block, (uint16_t)(int16_t)pred);
    block[2] = (uint8_t)index;
    block[3] = 0;
    for (uint32_t i = 0; i < (REC_SAMPLES_PER_BLOCK - 1) / 2; i++) {
        const uint8_t lo = rec_ima_encode(s_rec_pending[1 + i * 2], &pred, &index);
        const uint8_t hi = rec_ima_encode(s_rec_pending[2 + i * 2], &pred, &index);
        block[4 + i] = (uint8_t)(lo & 0x0f) | (uint8_t)((hi & 0x0f) << 4);
    }

    if (fwrite(block, 1, sizeof(block), s_rec_fp) != sizeof(block)) {
        ESP_LOGE(TAG, "录音写入失败：%s", strerror(errno));
        s_rec_pending_count = 0;
        return false;
    }
    s_rec_pending_count = 0;
    s_rec_data_bytes += REC_BLOCK_ALIGN;
    const uint32_t blocks = s_rec_data_bytes / REC_BLOCK_ALIGN;
    if (force || (blocks % REC_SYNC_BLOCK_INTERVAL) == 0) {
        /* 中途刷新时只把已经落盘的完整块计入头；最后一块可能含静音补位，
           此时才按真实采样数（s_rec_samples）封口。 */
        const uint32_t header_samples = force ? s_rec_samples
                                              : blocks * REC_SAMPLES_PER_BLOCK;
        if (!rec_write_header(s_rec_fp, header_samples, s_rec_data_bytes)) {
            return false;
        }
        if (!force && fseek(s_rec_fp, 0, SEEK_END) != 0) {
            return false;
        }
    }
    return true;
}

static void rec_record_task(void *arg)
{
    (void)arg;
    bool ok = true;
    /* 暂停时关掉 PDM RX，清空 DMA 中已经录下的样本，恢复时只接新声音。 */
    bool pdm_enabled = true;
    while (!s_rec_stop_requested && ok) {
        if (s_rec_paused) {
            s_rec_peak = 0;
            if (pdm_enabled) {
                esp_err_t derr = i2s_channel_disable(s_pdm_rx);
                if (derr != ESP_OK) {
                    ESP_LOGE(TAG, "暂停麦克风失败：%s", esp_err_to_name(derr));
                    ok = false;
                    break;
                }
                pdm_enabled = false;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (!pdm_enabled) {
            esp_err_t rerr = i2s_channel_enable(s_pdm_rx);
            if (rerr != ESP_OK) {
                ESP_LOGE(TAG, "恢复麦克风失败：%s", esp_err_to_name(rerr));
                ok = false;
                break;
            }
            pdm_enabled = true;
        }
        const uint32_t need = REC_SAMPLES_PER_BLOCK - s_rec_pending_count;
        size_t got = 0;
        esp_err_t err = i2s_channel_read(s_pdm_rx,
                                         &s_rec_pending[s_rec_pending_count],
                                         need * sizeof(int16_t), &got,
                                         pdMS_TO_TICKS(100));
        if (err == ESP_ERR_TIMEOUT || (err == ESP_OK && got == 0)) {
            continue;
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "麦克风读取失败：%s", esp_err_to_name(err));
            ok = false;
            break;
        }
        const uint32_t samples = got / sizeof(int16_t);
        int32_t peak = 0;
        for (uint32_t i = 0; i < samples; i++) {
            int32_t v = s_rec_pending[s_rec_pending_count + i];
            if (v < 0) {
                v = -v;
            }
            if (v > peak) {
                peak = v;
            }
        }
        rec_wave_peak_update(&s_rec_peak, peak);
        s_rec_pending_count += samples;
        s_rec_samples += samples;
        if (s_rec_pending_count >= REC_SAMPLES_PER_BLOCK) {
            ok = rec_write_adpcm_block(false);
        }
    }

    if (s_pdm_rx != NULL && pdm_enabled) {
        i2s_channel_disable(s_pdm_rx);
    }
    /* 起始后立刻停止、尚未采到任何样本时不留下无法播放的空壳文件。 */
    if (ok && s_rec_samples == 0) {
        ok = false;
    }
    if (ok && s_rec_pending_count > 0) {
        ok = rec_write_adpcm_block(true);
    } else if (ok) {
        ok = rec_write_header(s_rec_fp, s_rec_samples, s_rec_data_bytes);
    }
    if (s_rec_fp != NULL) {
        if (fclose(s_rec_fp) != 0) {
            ok = false;
        }
        s_rec_fp = NULL;
    }
    if (!ok) {
        unlink(s_rec_path);
    }
    s_rec_saved_ok = ok;
    s_rec_peak = 0;
    s_event.success = ok;
    snprintf(s_event.name, sizeof(s_event.name), "%s", s_active_name);
    s_event_pending = true;
    s_rec_done = true;
    s_rec_active = false;
    ESP_LOGI(TAG, "录音结束: %s (%s), %lu samples, %lu data bytes",
             s_rec_path, ok ? "saved" : "failed",
             (unsigned long)s_rec_samples, (unsigned long)s_rec_data_bytes);
    task_psram_delete_self();
}

static void rec_make_filename(char *name, size_t size)
{
    rtc_time_t t;
    if (rtc_get_time(&t) != ESP_OK) {
        memset(&t, 0, sizeof(t));
        t.year = 2000;
        t.month = 1;
        t.day = 1;
    }
    for (unsigned suffix = 1; suffix < 100; suffix++) {
        if (suffix == 1) {
            snprintf(name, size, "REC_%04u%02u%02u_%02u%02u%02u.wav",
                     (unsigned)t.year, (unsigned)t.month, (unsigned)t.day,
                     (unsigned)t.hour, (unsigned)t.minute, (unsigned)t.second);
        } else {
            snprintf(name, size, "REC_%04u%02u%02u_%02u%02u%02u_%u.wav",
                     (unsigned)t.year, (unsigned)t.month, (unsigned)t.day,
                     (unsigned)t.hour, (unsigned)t.minute, (unsigned)t.second,
                     suffix);
        }
        char path[160];
        snprintf(path, sizeof(path), "%s/%s", HARMONIA_RECORDER_DIR, name);
        struct stat st;
        if (stat(path, &st) != 0) {
            return;
        }
    }
}

bool harmonia_recorder_start_recording(void)
{
    if (rec_mode() != HARMONIA_REC_MODE_IDLE) {
        rec_set_error("当前正在录音或回放");
        return false;
    }
    if (!sd_card_is_mounted()) {
        rec_set_error("未检测到存储卡");
        return false;
    }
    if (!rec_ensure_dir()) {
        rec_set_error("无法创建 record 目录");
        return false;
    }
    if (!rec_pdm_init()) {
        rec_set_error("麦克风初始化失败");
        return false;
    }

    char name[48];
    rec_make_filename(name, sizeof(name));
    snprintf(s_rec_path, sizeof(s_rec_path), "%s/%s", HARMONIA_RECORDER_DIR, name);
    FILE *fp = fopen(s_rec_path, "w+b");
    if (fp == NULL) {
        rec_set_error("无法创建录音文件");
        return false;
    }
    uint8_t dummy[REC_WAV_HEADER_BYTES];
    rec_build_header(dummy, 0, 0);
    if (fwrite(dummy, 1, sizeof(dummy), fp) != sizeof(dummy) || fflush(fp) != 0) {
        fclose(fp);
        unlink(s_rec_path);
        rec_set_error("写入录音文件失败");
        return false;
    }

    s_rec_fp = fp;
    s_rec_pending_count = 0;
    s_rec_samples = 0;
    s_rec_data_bytes = 0;
    s_rec_peak = 0;
    s_rec_paused = false;
    s_rec_stop_requested = false;
    s_rec_saved_ok = false;
    s_rec_done = false;
    snprintf(s_active_name, sizeof(s_active_name), "%s", name);
    esp_err_t err = i2s_channel_enable(s_pdm_rx);
    if (err != ESP_OK) {
        fclose(fp);
        s_rec_fp = NULL;
        unlink(s_rec_path);
        rec_set_error("麦克风启动失败");
        return false;
    }
    s_rec_active = true;
    TaskHandle_t handle = NULL;
    BaseType_t created = task_create_psram_stack(rec_record_task, "rec_audio",
                                                  REC_TASK_STACK_BYTES, NULL,
                                                  REC_TASK_PRIORITY, &handle, 1);
    if (created != pdPASS) {
        i2s_channel_disable(s_pdm_rx);
        fclose(fp);
        s_rec_fp = NULL;
        s_rec_active = false;
        s_rec_done = true;
        unlink(s_rec_path);
        rec_set_error("内存不足，无法开始录音");
        return false;
    }
    rec_set_error("");
    ESP_LOGI(TAG, "开始录音: %s", s_rec_path);
    return true;
}

void harmonia_recorder_stop_recording(void)
{
    if (s_rec_active) {
        s_rec_stop_requested = true;
    }
}

void harmonia_recorder_toggle_recording_pause(void)
{
    if (s_rec_active && !s_rec_stop_requested) {
        s_rec_paused = !s_rec_paused;
        if (s_rec_paused) {
            s_rec_peak = 0;
        }
    }
}

/* ---------------- 回放后台任务 ---------------- */

static void rec_play_task(void *arg)
{
    (void)arg;
    uint8_t enc[REC_BLOCK_ALIGN];
    int16_t dec[REC_SAMPLES_PER_BLOCK];
    uint32_t dec_count = 0;
    uint32_t dec_pos = 0;
    uint32_t block_base = 0;
    uint32_t total = s_play_total_samples;
    float prev = 0.0f;
    bool have_prev = false;
    bool ok = true;

    while (!s_play_stop_requested && ok) {
        if (s_play_seek_pending) {
            uint32_t target = (uint32_t)(((uint64_t)s_play_seek_ms * s_play_rate) / 1000u);
            if (target >= total) {
                target = total > 0 ? total - 1 : 0;
            }
            const uint32_t block_idx = target / REC_SAMPLES_PER_BLOCK;
            block_base = block_idx * REC_SAMPLES_PER_BLOCK;
            if (fseek(s_play_fp, REC_WAV_HEADER_BYTES + block_idx * REC_BLOCK_ALIGN,
                      SEEK_SET) != 0 ||
                fread(enc, 1, sizeof(enc), s_play_fp) != sizeof(enc)) {
                ok = false;
                break;
            }
            dec_count = total - block_base;
            if (dec_count > REC_SAMPLES_PER_BLOCK) {
                dec_count = REC_SAMPLES_PER_BLOCK;
            }
            rec_decode_block(enc, dec, dec_count);
            dec_pos = target - block_base;
            s_play_position_samples = target;
            have_prev = false;
            s_play_seek_pending = false;
        }

        if (s_play_paused) {
            s_play_peak = 0;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (s_play_position_samples >= total) {
            break;
        }
        if (dec_pos >= dec_count) {
            const uint32_t block_idx = s_play_position_samples / REC_SAMPLES_PER_BLOCK;
            block_base = block_idx * REC_SAMPLES_PER_BLOCK;
            if (fseek(s_play_fp, REC_WAV_HEADER_BYTES + block_idx * REC_BLOCK_ALIGN,
                      SEEK_SET) != 0 ||
                fread(enc, 1, sizeof(enc), s_play_fp) != sizeof(enc)) {
                ok = false;
                break;
            }
            dec_count = total - block_base;
            if (dec_count > REC_SAMPLES_PER_BLOCK) {
                dec_count = REC_SAMPLES_PER_BLOCK;
            }
            rec_decode_block(enc, dec, dec_count);
            dec_pos = 0;
        }

        uint32_t n = dec_count - dec_pos;
        if (n > PLAY_SAMPLES_PER_CHUNK) {
            n = PLAY_SAMPLES_PER_CHUNK;
        }
        if (n == 0 || s_play_out == NULL) {
            ok = false;
            break;
        }
        int32_t peak = 0;
        size_t out_idx = 0;
        for (uint32_t i = 0; i < n; i++) {
            const int32_t raw = dec[dec_pos + i];
            int32_t a = raw < 0 ? -raw : raw;
            if (a > peak) {
                peak = a;
            }
            const float cur = (float)raw / 32768.0f;
            if (!have_prev) {
                prev = cur;
                have_prev = true;
            }
            for (int k = 1; k <= 3; k++) {
                const float v = prev + (cur - prev) * ((float)k / 3.0f);
                s_play_out[out_idx++] = v;
                s_play_out[out_idx++] = v;
            }
            prev = cur;
        }
        rec_wave_peak_update(&s_play_peak, peak);
        dec_pos += n;
        s_play_position_samples = block_base + dec_pos;
        esp_err_t err = audio_pcm_write(s_play_out, (size_t)n * 3u);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "audio_pcm_write failed: %s", esp_err_to_name(err));
            ok = false;
            break;
        }
    }

    audio_pcm_stop();
    if (s_play_fp != NULL) {
        fclose(s_play_fp);
        s_play_fp = NULL;
    }
    if (s_play_out != NULL) {
        heap_caps_free(s_play_out);
        s_play_out = NULL;
    }
    s_play_peak = 0;
    s_play_paused = false;
    s_play_active = false;
    ESP_LOGI(TAG, "回放结束: %s (%s)", s_play_name, ok ? "ok" : "error");
    task_psram_delete_self();
}

bool harmonia_recorder_start_playback(const char *path)
{
    if (rec_mode() != HARMONIA_REC_MODE_IDLE) {
        rec_set_error("当前正在录音或回放");
        return false;
    }
    if (path == NULL) {
        rec_set_error("未选择录音");
        return false;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        rec_set_error("无法打开录音文件");
        return false;
    }
    rec_wav_info_t info;
    if (!rec_parse_wav(fp, &info)) {
        fclose(fp);
        rec_set_error("录音文件格式无效");
        return false;
    }
    s_play_out = heap_caps_malloc(PLAY_SAMPLES_PER_CHUNK * 3u * 2u * sizeof(float),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_play_out == NULL) {
        fclose(fp);
        rec_set_error("内存不足，无法回放");
        return false;
    }

    if (!audio_is_initialized()) {
        esp_err_t err = audio_init();
        if (err != ESP_OK) {
            heap_caps_free(s_play_out);
            s_play_out = NULL;
            fclose(fp);
            rec_set_error("音频输出初始化失败");
            return false;
        }
    }
    audio_set_volume_level(config_store_get_volume());
    esp_err_t err = audio_pcm_start(AUDIO_FS_48000);
    if (err != ESP_OK) {
        heap_caps_free(s_play_out);
        s_play_out = NULL;
        fclose(fp);
        rec_set_error("音频输出启动失败");
        return false;
    }

    const char *base = strrchr(path, '/');
    snprintf(s_play_name, sizeof(s_play_name), "%s", base != NULL ? base + 1 : path);
    s_play_fp = fp;
    s_play_rate = info.sample_rate;
    s_play_total_samples = info.total_samples;
    s_play_position_samples = 0;
    s_play_seek_pending = false;
    s_play_stop_requested = false;
    s_play_paused = false;
    s_play_peak = 0;
    snprintf(s_active_name, sizeof(s_active_name), "%s", s_play_name);
    s_play_active = true;
    TaskHandle_t handle = NULL;
    BaseType_t created = task_create_psram_stack(rec_play_task, "rec_play",
                                                  REC_TASK_STACK_BYTES, NULL,
                                                  REC_TASK_PRIORITY, &handle, 1);
    if (created != pdPASS) {
        audio_pcm_stop();
        fclose(fp);
        s_play_fp = NULL;
        heap_caps_free(s_play_out);
        s_play_out = NULL;
        s_play_active = false;
        rec_set_error("内存不足，无法回放");
        return false;
    }
    rec_set_error("");
    ESP_LOGI(TAG, "开始回放: %s, %lu samples @%lu Hz", path,
             (unsigned long)info.total_samples, (unsigned long)info.sample_rate);
    return true;
}

void harmonia_recorder_stop_playback(void)
{
    if (s_play_active) {
        s_play_stop_requested = true;
    }
}

void harmonia_recorder_toggle_playback_pause(void)
{
    if (s_play_active && !s_play_stop_requested) {
        s_play_paused = !s_play_paused;
        if (s_play_paused) {
            s_play_peak = 0;
        }
    }
}

bool harmonia_recorder_seek_ms(uint32_t target_ms)
{
    if (!s_play_active) {
        return false;
    }
    s_play_seek_ms = target_ms;
    s_play_seek_pending = true;
    return true;
}

/* ---------------- 列表 / 公共快照 ---------------- */

bool harmonia_recorder_init(void)
{
    s_initialized = true;
    return true;
}

int harmonia_recorder_scan(harmonia_recorder_item_t *items, int max_items)
{
    if (items == NULL || max_items <= 0) {
        return 0;
    }
    int count = 0;
    DIR *dir = opendir(HARMONIA_RECORDER_DIR);
    if (dir == NULL) {
        return 0;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max_items) {
        const char *name = ent->d_name;
        const size_t len = strlen(name);
        if (len < 5 || strcmp(name + len - 4, ".wav") != 0 ||
            strncmp(name, "REC_", 4) != 0) {
            continue;
        }
        char path[160];
        snprintf(path, sizeof(path), "%s/%s", HARMONIA_RECORDER_DIR, name);
        harmonia_recorder_item_t item;
        if (!rec_item_from_path(path, name, &item)) {
            continue;
        }
        int pos = count;
        while (pos > 0 && strcmp(items[pos - 1].name, name) < 0) {
            if (pos < max_items) {
                items[pos] = items[pos - 1];
            }
            pos--;
        }
        if (pos < max_items) {
            items[pos] = item;
            if (count < max_items) {
                count++;
            }
        }
    }
    closedir(dir);
    return count;
}

void harmonia_recorder_get_status(harmonia_recorder_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    const harmonia_recorder_mode_t mode = rec_mode();
    out->mode = mode;
    if (mode == HARMONIA_REC_MODE_RECORDING || mode == HARMONIA_REC_MODE_REC_PAUSED) {
        out->position_ms = (uint32_t)(((uint64_t)s_rec_samples * 1000u) /
                                      HARMONIA_RECORDER_RATE_HZ);
        out->total_ms = out->position_ms;
        out->sample_rate = HARMONIA_RECORDER_RATE_HZ;
        out->peak = s_rec_peak;
        snprintf(out->name, sizeof(out->name), "%s", s_active_name);
    } else if (mode == HARMONIA_REC_MODE_PLAYING || mode == HARMONIA_REC_MODE_PLAY_PAUSED) {
        out->total_ms = (uint32_t)(((uint64_t)s_play_total_samples * 1000u) /
                                   s_play_rate);
        uint32_t pos = (uint32_t)(((uint64_t)s_play_position_samples * 1000u) /
                                  s_play_rate);
        if (pos > out->total_ms) {
            pos = out->total_ms;
        }
        out->position_ms = pos;
        out->sample_rate = s_play_rate;
        out->peak = s_play_peak;
        snprintf(out->name, sizeof(out->name), "%s", s_play_name);
    }
}

bool harmonia_recorder_take_save_event(harmonia_recorder_save_event_t *out)
{
    if (!s_event_pending || out == NULL) {
        return false;
    }
    *out = s_event;
    s_event_pending = false;
    return true;
}

bool harmonia_recorder_wait_idle(uint32_t timeout_ms)
{
    const uint32_t start = xTaskGetTickCount();
    const uint32_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    while (rec_mode() != HARMONIA_REC_MODE_IDLE) {
        if ((xTaskGetTickCount() - start) > timeout_ticks) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return true;
}

bool harmonia_recorder_delete_file(const char *path)
{
    if (path == NULL || rec_mode() != HARMONIA_REC_MODE_IDLE) {
        return false;
    }
    return unlink(path) == 0;
}
