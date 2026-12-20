// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

/**
 * 音频解码注册表 + 各格式包装层
 *
 * 结构（自上而下）：
 *   audio_codec_registry.h（对外门面）
 *     → 本文件：ops 表 + 静态注册表 + 每格式的薄包装
 *       → wav_decoder.c / aac_decoder.c（自研格式会话）
 *         → minimp3 / dr_flac / Tremor / Helix（第三方码流库）
 *
 * 为什么要包装层：各解码库的"读"接口位深不同（int16 / s32 / 直接 float），
 * 中转缓冲需求不同（MP3/OGG/AAC 要 int16 scratch、FLAC 要 s32 scratch、WAV
 * 不需要），stdio 缓冲与 FILE* 的所有权也不同。这些差异全部收敛在下面每个
 * 格式的 `*_open/read/seek/close` 里，门面只负责"按扩展名查表 + 转发"，
 * 所以门面里没有任何 `if (type == ...)`。
 *
 * 注册是**静态**的（编译期常量表）：不引入动态注册/段注册，保证
 * CONFIG_AUDIO_ENABLE_AAC=n 时 AAC 的实现完全不进镜像。
 *
 * 内存归属（与旧分发器一致）：
 *   · MP3/FLAC 16KB、OGG 64KB 的 stdio 缓冲：优先 PSRAM，失败退回内部 RAM；
 *   · 解码中转 scratch：512 帧 × 双声道（int16 2KB / int32 4KB），优先 PSRAM；
 *   · WAV 不占 scratch（wav_decoder 自己直出 float32）。
 */

#include "core/audio_decoders/audio_codec_registry.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

/* 第三方解码库：minimp3 / dr_flac 的实现在各自 *_impl.c（单文件库），
   OGG 用 Tremor（libvorbisidec，定点 Vorbis）。 */
#include "dr_flac.h"
#include "ivorbisfile.h"
#include "minimp3_ex.h"
#include "ogg/ogg_alloc.h"

#include "core/audio_decoders/wav_decoder.h"
#if CONFIG_AUDIO_ENABLE_AAC
#include "core/audio_decoders/aac_decoder.h"
#endif

static const char *TAG = "audio_codec";

/* 一次 read 的最大帧数：与播放任务的 PCM 块一致（512 帧 ≈ 11.6ms @44.1kHz）。
   各格式的中转缓冲按这个上限分配，超过的请求在门面层截断。 */
#define CODEC_MAX_FRAMES   512

/* stdio 读缓冲：MP3/FLAC 16KB；OGG 每次读的 Ogg 页更大，给 64KB */
#define CODEC_IO_BUF_SIZE  (16 * 1024)
#define OGG_IO_BUF_SIZE    (64 * 1024)

/* 打开后一次性填好、之后只读的格式信息 */
typedef struct {
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bits_per_sample;   /* 原始位深（解码器输出或容器声明的位深） */
    uint64_t total_frames;
} audio_codec_info_t;

/**
 * @brief 单个解码器的操作表（注册表的最小单位）
 *
 * - open：分配并初始化私有状态，成功时 *self 有效、info 填好；
 * - read：输出**交织 float32**（±1.0），返回帧数（0=EOF，<0=错误）；
 * - seek：按秒跳转（越界由实现自己钳制）；
 * - close：释放全部资源，必须能安全处理"open 到一半"的状态。
 */
typedef struct audio_codec_ops {
    const char *name;              /* 日志/诊断用格式名，如 "MP3" */
    const char *const *exts;       /* 扩展名表（小写、无点、NULL 结尾） */
    esp_err_t (*open)(void **self, const char *path, audio_codec_info_t *info,
                      char *err, size_t err_len);
    int (*read)(void *self, float *out, int max_frames);
    esp_err_t (*seek)(void *self, uint32_t seconds);
    void (*close)(void *self);
} audio_codec_ops_t;

struct audio_codec {
    const audio_codec_ops_t *ops;
    void *self;
    audio_codec_info_t info;
};

/* ------------------------------------------------------------------ */
/* 公共小工具                                                          */
/* ------------------------------------------------------------------ */

static void codec_err(char *err, size_t err_len, const char *fmt, ...)
{
    if (err == NULL || err_len == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_len, fmt, ap);
    va_end(ap);
}

/* 取扩展名（不含点）；无扩展名返回空串 */
static const char *ext_of(const char *path)
{
    const char *dot = strrchr(path, '.');
    return (dot != NULL && dot != path) ? dot + 1 : "";
}

/* fopen 后、任何流 I/O 前调用；失败返回 NULL（继续无缓冲读写）。
   缓冲放 PSRAM：减少 FATFS 小读，同时不挤占内部 RAM。 */
static char *io_buf_attach(FILE *fp, size_t size)
{
    char *buf = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(size);
    }
    if (buf == NULL) {
        return NULL;
    }
    if (setvbuf(fp, buf, _IOFBF, size) != 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* 解码中转缓冲：512 帧 × 双声道；优先 PSRAM，失败退回内部 RAM */
static int16_t *scratch_s16_alloc(void)
{
    const size_t bytes = (size_t)CODEC_MAX_FRAMES * 2u * sizeof(int16_t);   /* 2KB */
    int16_t *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return (p != NULL) ? p : (int16_t *)malloc(bytes);
}

static int32_t *scratch_s32_alloc(void)
{
    const size_t bytes = (size_t)CODEC_MAX_FRAMES * 2u * sizeof(int32_t);   /* 4KB */
    int32_t *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return (p != NULL) ? p : (int32_t *)malloc(bytes);
}

/* int16 → float32（÷2^15），与 WAV 的 16bit 路径同一约定 */
static void pcm_s16_to_f32(const int16_t *in, float *out, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        out[i] = (float)in[i] * (1.0f / 32768.0f);
    }
}

/* dr_flac 的 s32 是 MSB 左对齐（16bit←16、24bit←8），÷2^31 归一化到 ±1.0，
   24bit 无损（float 尾数 24bit） */
static void pcm_s32_to_f32(const int32_t *in, float *out, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        out[i] = (float)in[i] * (1.0f / 2147483648.0f);
    }
}

/* ------------------------------------------------------------------ */
/* MP3：minimp3（mp3dec_ex 文件流，DO_NOT_SCAN + SEEK_TO_SAMPLE）      */
/* ------------------------------------------------------------------ */

typedef struct {
    FILE *fp;
    mp3dec_ex_t ex;
    mp3dec_io_t io;
    char *io_buf;
    int16_t *scratch;
    uint32_t sample_rate;
    uint32_t channels;
} mp3_state_t;

static size_t mp3_read_cb(void *buf, size_t size, void *user_data)
{
    return fread(buf, 1, size, (FILE *)user_data);
}

static int mp3_seek_cb(uint64_t position, void *user_data)
{
    return fseek((FILE *)user_data, (long)position, SEEK_SET) == 0 ? 0 : -1;
}

/* 可安全处理部分初始化（ex 零初始化时 mp3dec_ex_close 只做空检查） */
static void mp3_close(void *self)
{
    mp3_state_t *st = (mp3_state_t *)self;
    if (st == NULL) {
        return;
    }
    mp3dec_ex_close(&st->ex);
    if (st->fp != NULL) {
        fclose(st->fp);
    }
    free(st->io_buf);
    free(st->scratch);
    free(st);
}

static esp_err_t mp3_open(void **self, const char *path, audio_codec_info_t *info,
                          char *err, size_t err_len)
{
    mp3_state_t *st = calloc(1, sizeof(*st));
    if (st == NULL) {
        codec_err(err, err_len, "内存不足");
        return ESP_ERR_NO_MEM;
    }

    st->fp = fopen(path, "rb");
    if (st->fp == NULL) {
        codec_err(err, err_len, "无法打开文件");
        free(st);
        return ESP_ERR_NOT_FOUND;
    }
    st->io_buf = io_buf_attach(st->fp, CODEC_IO_BUF_SIZE);

    /* 无 Xing/VBR 头时用文件长度 + 首帧码率估算总时长，保证 UI 有进度 */
    fseek(st->fp, 0, SEEK_END);
    const long file_size = ftell(st->fp);
    fseek(st->fp, 0, SEEK_SET);

    st->io.read = mp3_read_cb;
    st->io.read_data = st->fp;
    st->io.seek = mp3_seek_cb;
    st->io.seek_data = st->fp;

    /* 真正的文件流式解码：DO_NOT_SCAN 不做全文件扫描，打开后边读边解；
       SEEK_TO_SAMPLE 让 mp3dec_ex_seek 的 position 按样本数解释。 */
    const int ret = mp3dec_ex_open_cb(&st->ex, &st->io,
                                      MP3D_DO_NOT_SCAN | MP3D_SEEK_TO_SAMPLE);
    if (ret != 0) {
        codec_err(err, err_len, "MP3 打开失败（错误 %d）", ret);
        mp3_close(st);
        return ESP_FAIL;
    }

    if (st->ex.info.hz <= 0 || st->ex.info.channels <= 0) {
        codec_err(err, err_len, "MP3 无有效音频帧");
        mp3_close(st);
        return ESP_ERR_INVALID_RESPONSE;
    }

    st->sample_rate = (uint32_t)st->ex.info.hz;
    st->channels = (uint32_t)st->ex.info.channels;
    st->scratch = scratch_s16_alloc();
    if (st->scratch == NULL) {
        codec_err(err, err_len, "MP3 中转缓冲分配失败");
        mp3_close(st);
        return ESP_ERR_NO_MEM;
    }

    info->sample_rate = st->sample_rate;
    info->channels = st->channels;
    info->bits_per_sample = 16;   /* minimp3 输出 int16 → float32 */
    if (st->ex.samples > 0) {
        info->total_frames = st->ex.samples / st->channels;
    } else if (file_size > 0 && st->ex.info.bitrate_kbps > 0) {
        const uint64_t duration_s = (uint64_t)file_size * 8 /
                                    ((uint64_t)st->ex.info.bitrate_kbps * 1000);
        info->total_frames = duration_s * info->sample_rate;
    }
    *self = st;
    return ESP_OK;
}

static int mp3_read(void *self, float *out, int max_frames)
{
    mp3_state_t *st = (mp3_state_t *)self;
    if (st == NULL || st->channels == 0 || st->scratch == NULL) {
        return -1;
    }
    const size_t want = (size_t)max_frames * st->channels;
    const size_t got = mp3dec_ex_read(&st->ex, st->scratch, want);
    const int frames = (int)(got / st->channels);
    pcm_s16_to_f32(st->scratch, out, (size_t)frames * st->channels);
    return frames;
}

static esp_err_t mp3_seek(void *self, uint32_t seconds)
{
    mp3_state_t *st = (mp3_state_t *)self;
    if (st == NULL || st->channels == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint64_t pos = (uint64_t)seconds * st->sample_rate * st->channels;
    return mp3dec_ex_seek(&st->ex, pos) == 0 ? ESP_OK : ESP_FAIL;
}

/* ------------------------------------------------------------------ */
/* FLAC：dr_flac（自定义 read/seek/tell 回调 + stdio 缓冲）             */
/* ------------------------------------------------------------------ */

typedef struct {
    FILE *fp;
    drflac *dec;
    char *io_buf;
    int32_t *scratch;
    uint32_t sample_rate;
    uint32_t channels;
} flac_state_t;

static size_t flac_read_cb(void *user_data, void *out, size_t bytes)
{
    return fread(out, 1, bytes, (FILE *)user_data);
}

static drflac_bool32 flac_seek_cb(void *user_data, int offset,
                                  drflac_seek_origin origin)
{
    int whence;
    switch (origin) {
    case DRFLAC_SEEK_SET: whence = SEEK_SET; break;
    case DRFLAC_SEEK_CUR: whence = SEEK_CUR; break;
    case DRFLAC_SEEK_END: whence = SEEK_END; break;
    default: return DRFLAC_FALSE;
    }
    return fseek((FILE *)user_data, offset, whence) == 0 ? DRFLAC_TRUE : DRFLAC_FALSE;
}

static drflac_bool32 flac_tell_cb(void *user_data, drflac_int64 *cursor)
{
    const long pos = ftell((FILE *)user_data);
    if (pos < 0) {
        return DRFLAC_FALSE;
    }
    *cursor = (drflac_int64)pos;
    return DRFLAC_TRUE;
}

static void flac_close(void *self)
{
    flac_state_t *st = (flac_state_t *)self;
    if (st == NULL) {
        return;
    }
    if (st->dec != NULL) {
        drflac_close(st->dec);   /* 自定义回调不关 fp，由下面 fclose 负责 */
    }
    if (st->fp != NULL) {
        fclose(st->fp);
    }
    free(st->io_buf);
    free(st->scratch);
    free(st);
}

static esp_err_t flac_open(void **self, const char *path, audio_codec_info_t *info,
                           char *err, size_t err_len)
{
    flac_state_t *st = calloc(1, sizeof(*st));
    if (st == NULL) {
        codec_err(err, err_len, "内存不足");
        return ESP_ERR_NO_MEM;
    }

    st->fp = fopen(path, "rb");
    if (st->fp == NULL) {
        codec_err(err, err_len, "无法打开文件");
        free(st);
        return ESP_ERR_NOT_FOUND;
    }
    st->io_buf = io_buf_attach(st->fp, CODEC_IO_BUF_SIZE);

    /* 不用 drflac_open_file()：它内部自己 fopen，无法 setvbuf。
       自定义回调下 drflac_close() 不会 fclose，需由本模块关闭 fp。 */
    st->dec = drflac_open(flac_read_cb, flac_seek_cb, flac_tell_cb, st->fp, NULL);
    if (st->dec == NULL) {
        codec_err(err, err_len, "FLAC 解码器打开失败");
        flac_close(st);
        return ESP_FAIL;
    }
    if (st->dec->sampleRate == 0 || st->dec->channels == 0) {
        codec_err(err, err_len, "FLAC 无有效音频帧");
        flac_close(st);
        return ESP_ERR_INVALID_RESPONSE;
    }

    st->sample_rate = st->dec->sampleRate;
    st->channels = st->dec->channels;
    st->scratch = scratch_s32_alloc();
    if (st->scratch == NULL) {
        codec_err(err, err_len, "FLAC 中转缓冲分配失败");
        flac_close(st);
        return ESP_ERR_NO_MEM;
    }

    info->sample_rate = st->sample_rate;
    info->channels = st->channels;
    info->bits_per_sample = st->dec->bitsPerSample;
    info->total_frames = st->dec->totalPCMFrameCount;
    *self = st;
    return ESP_OK;
}

static int flac_read(void *self, float *out, int max_frames)
{
    flac_state_t *st = (flac_state_t *)self;
    if (st == NULL || st->channels == 0 || st->scratch == NULL) {
        return -1;
    }
    const drflac_uint64 n = drflac_read_pcm_frames_s32(
        st->dec, (drflac_uint64)max_frames, (drflac_int32 *)st->scratch);
    const int frames = (int)n;
    pcm_s32_to_f32(st->scratch, out, (size_t)frames * st->channels);
    return frames;
}

static esp_err_t flac_seek(void *self, uint32_t seconds)
{
    flac_state_t *st = (flac_state_t *)self;
    if (st == NULL || st->sample_rate == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    const drflac_bool32 ok = drflac_seek_to_pcm_frame(
        st->dec, (drflac_uint64)seconds * st->sample_rate);
    return ok ? ESP_OK : ESP_FAIL;
}

/* ------------------------------------------------------------------ */
/* OGG Vorbis：Tremor（定点；所有堆分配走 1MB PSRAM 专用 arena）        */
/* ------------------------------------------------------------------ */

typedef struct {
    FILE *fp;              /* ov_open 成功后置 NULL（ov_clear 负责 fclose） */
    OggVorbis_File vf;
    char *io_buf;
    int16_t *scratch;
    uint32_t sample_rate;
    uint32_t channels;
    bool opened;
} ogg_state_t;

static void ogg_close(void *self)
{
    ogg_state_t *st = (ogg_state_t *)self;
    if (st == NULL) {
        return;
    }
    if (st->opened) {
        ov_clear(&st->vf);   /* 内部经 close 回调 fclose(fp) */
    } else if (st->fp != NULL) {
        fclose(st->fp);
    }
    free(st->io_buf);
    free(st->scratch);
    free(st);
}

static esp_err_t ogg_open(void **self, const char *path, audio_codec_info_t *info,
                          char *err, size_t err_len)
{
    ogg_state_t *st = calloc(1, sizeof(*st));
    if (st == NULL) {
        codec_err(err, err_len, "内存不足");
        return ESP_ERR_NO_MEM;
    }

    st->fp = fopen(path, "rb");
    if (st->fp == NULL) {
        codec_err(err, err_len, "无法打开文件");
        free(st);
        return ESP_ERR_NOT_FOUND;
    }
    st->io_buf = io_buf_attach(st->fp, OGG_IO_BUF_SIZE);

    /* OGG 解码的所有堆分配走 1MB PSRAM 专用堆：默认 malloc 会吃光
       内部 DMA 池，导致 sdmmc_read_blocks 分配 DMA 缓冲失败、整轨中断。 */
    ogg_psram_alloc_init();

    /* 失败时 ov_clear() 负责释放部分状态并 fclose(fp)（ov_open 已登记
       close 回调与 datasource）；成功时同理，所以成功后把 fp 置 NULL。 */
    const int ret = ov_open(st->fp, &st->vf, NULL, 0);
    if (ret != 0) {
        codec_err(err, err_len, "OGG Vorbis 打开失败（错误 %d）", ret);
        ov_clear(&st->vf);
        st->fp = NULL;
        free(st->io_buf);
        free(st);
        return ESP_FAIL;
    }
    st->opened = true;
    st->fp = NULL;

    const vorbis_info *vi = ov_info(&st->vf, -1);
    if (vi == NULL || vi->rate <= 0 || vi->channels <= 0) {
        codec_err(err, err_len, "OGG 无有效音频流");
        ogg_close(st);
        return ESP_ERR_INVALID_RESPONSE;
    }
    st->sample_rate = (uint32_t)vi->rate;
    st->channels = (uint32_t)vi->channels;

    st->scratch = scratch_s16_alloc();
    if (st->scratch == NULL) {
        codec_err(err, err_len, "OGG 中转缓冲分配失败");
        ogg_close(st);
        return ESP_ERR_NO_MEM;
    }

    info->sample_rate = st->sample_rate;
    info->channels = st->channels;
    info->bits_per_sample = 16;   /* Tremor 解码输出 int16 */
    const ogg_int64_t total = ov_pcm_total(&st->vf, -1);
    info->total_frames = total > 0 ? (uint64_t)total : 0;
    *self = st;
    return ESP_OK;
}

static int ogg_read(void *self, float *out, int max_frames)
{
    ogg_state_t *st = (ogg_state_t *)self;
    if (st == NULL || st->channels == 0 || st->scratch == NULL) {
        return -1;
    }
    const int bytes_req = max_frames * (int)st->channels * (int)sizeof(int16_t);
    int bitstream = 0;
    long got = ov_read(&st->vf, (char *)st->scratch, bytes_req, &bitstream);
    /* 损坏页面会在流中产生 HOLE；跳过有限次数，避免坏块直接中断播放 */
    for (int holes = 0; got == OV_HOLE && holes < 8; holes++) {
        got = ov_read(&st->vf, (char *)st->scratch, bytes_req, &bitstream);
    }
    if (got <= 0) {
        return (int)got;
    }
    const int frames = (int)(got / (2 * (int)st->channels));
    pcm_s16_to_f32(st->scratch, out, (size_t)frames * st->channels);
    return frames;
}

static esp_err_t ogg_seek(void *self, uint32_t seconds)
{
    ogg_state_t *st = (ogg_state_t *)self;
    if (st == NULL || st->sample_rate == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    const int ok = ov_pcm_seek(&st->vf, (ogg_int64_t)seconds * st->sample_rate);
    return ok == 0 ? ESP_OK : ESP_FAIL;
}

/* ------------------------------------------------------------------ */
/* WAV：自研 wav_decoder（RIFF 解析 + 位宽归一化，直出 float32）        */
/* ------------------------------------------------------------------ */

typedef struct {
    wav_decoder_t *w;
} wav_state_t;

static void wav_close(void *self)
{
    wav_state_t *st = (wav_state_t *)self;
    if (st == NULL) {
        return;
    }
    wav_decoder_close(st->w);   /* 内部负责 fclose 与帧缓冲释放 */
    free(st);
}

static esp_err_t wav_open(void **self, const char *path, audio_codec_info_t *info,
                          char *err, size_t err_len)
{
    wav_state_t *st = calloc(1, sizeof(*st));
    if (st == NULL) {
        codec_err(err, err_len, "内存不足");
        return ESP_ERR_NO_MEM;
    }

    /* RIFF/fmt/data 解析与位宽转换全在 wav_decoder.c；失败原因已写好 */
    st->w = wav_decoder_open(path, err, err_len);
    if (st->w == NULL) {
        free(st);
        return ESP_FAIL;
    }

    info->sample_rate = wav_decoder_sample_rate(st->w);
    info->channels = wav_decoder_channels(st->w);
    info->bits_per_sample = wav_decoder_bits(st->w);
    info->total_frames = wav_decoder_total_frames(st->w);
    if (info->sample_rate == 0 || info->channels == 0) {
        codec_err(err, err_len, "WAV 无有效音频帧");
        wav_close(st);
        return ESP_ERR_INVALID_RESPONSE;
    }
    *self = st;
    return ESP_OK;
}

static int wav_read(void *self, float *out, int max_frames)
{
    wav_state_t *st = (wav_state_t *)self;
    if (st == NULL) {
        return -1;
    }
    return wav_decoder_read(st->w, out, max_frames);
}

static esp_err_t wav_seek(void *self, uint32_t seconds)
{
    wav_state_t *st = (wav_state_t *)self;
    if (st == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return wav_decoder_seek(st->w, seconds);
}

/* ------------------------------------------------------------------ */
/* AAC-LC：Helix + 自研 MP4/ADTS 解析（CONFIG_AUDIO_ENABLE_AAC 时编入） */
/* ------------------------------------------------------------------ */

#if CONFIG_AUDIO_ENABLE_AAC
typedef struct {
    aac_decoder_t *d;
    int16_t *scratch;     /* Helix 定点输出 int16，本层统一转 float32 */
    uint32_t channels;
} aac_state_t;

static void aac_close(void *self)
{
    aac_state_t *st = (aac_state_t *)self;
    if (st == NULL) {
        return;
    }
    aac_decoder_close(st->d);   /* 内部负责 fclose、arena 与 PSRAM 释放 */
    free(st->scratch);
    free(st);
}

static esp_err_t aac_open(void **self, const char *path, audio_codec_info_t *info,
                          char *err, size_t err_len)
{
    aac_state_t *st = calloc(1, sizeof(*st));
    if (st == NULL) {
        codec_err(err, err_len, "内存不足");
        return ESP_ERR_NO_MEM;
    }

    /* MP4/ADTS 解析与 1024→512 残帧全在 aac_decoder.c；失败原因已写好 */
    st->d = aac_decoder_open(path, err, err_len);
    if (st->d == NULL) {
        free(st);
        return ESP_FAIL;
    }
    st->channels = aac_decoder_channels(st->d);
    st->scratch = scratch_s16_alloc();
    if (st->scratch == NULL) {
        codec_err(err, err_len, "AAC 中转缓冲分配失败");
        aac_close(st);
        return ESP_ERR_NO_MEM;
    }

    info->sample_rate = aac_decoder_sample_rate(st->d);
    info->channels = st->channels;
    info->bits_per_sample = 16;   /* Helix 定点解码输出 int16 */
    info->total_frames = aac_decoder_total_frames(st->d);
    *self = st;
    return ESP_OK;
}

static int aac_read(void *self, float *out, int max_frames)
{
    aac_state_t *st = (aac_state_t *)self;
    if (st == NULL || st->channels == 0 || st->scratch == NULL) {
        return -1;
    }
    const int frames = aac_decoder_read(st->d, st->scratch, max_frames);
    if (frames <= 0) {
        return frames;
    }
    pcm_s16_to_f32(st->scratch, out, (size_t)frames * st->channels);
    return frames;
}

static esp_err_t aac_seek(void *self, uint32_t seconds)
{
    aac_state_t *st = (aac_state_t *)self;
    if (st == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return aac_decoder_seek(st->d, seconds);
}
#endif /* CONFIG_AUDIO_ENABLE_AAC */

/* ------------------------------------------------------------------ */
/* 静态注册表：加格式只在这里加一行                                     */
/* ------------------------------------------------------------------ */

static const char *const exts_mp3[] = { "mp3", NULL };
static const char *const exts_flac[] = { "flac", NULL };
static const char *const exts_ogg[] = { "ogg", NULL };
static const char *const exts_wav[] = { "wav", NULL };
#if CONFIG_AUDIO_ENABLE_AAC
static const char *const exts_aac[] = { "m4a", "aac", NULL };
#endif

static const audio_codec_ops_t mp3_ops = {
    .name = "MP3",
    .exts = exts_mp3,
    .open = mp3_open,
    .read = mp3_read,
    .seek = mp3_seek,
    .close = mp3_close,
};

static const audio_codec_ops_t flac_ops = {
    .name = "FLAC",
    .exts = exts_flac,
    .open = flac_open,
    .read = flac_read,
    .seek = flac_seek,
    .close = flac_close,
};

static const audio_codec_ops_t ogg_ops = {
    .name = "OGG",
    .exts = exts_ogg,
    .open = ogg_open,
    .read = ogg_read,
    .seek = ogg_seek,
    .close = ogg_close,
};

static const audio_codec_ops_t wav_ops = {
    .name = "WAV",
    .exts = exts_wav,
    .open = wav_open,
    .read = wav_read,
    .seek = wav_seek,
    .close = wav_close,
};

#if CONFIG_AUDIO_ENABLE_AAC
static const audio_codec_ops_t aac_ops = {
    .name = "AAC",
    .exts = exts_aac,
    .open = aac_open,
    .read = aac_read,
    .seek = aac_seek,
    .close = aac_close,
};
#endif

/* 注册顺序 = 查表顺序；扩展名不重叠，所以顺序不影响结果 */
static const audio_codec_ops_t *const s_registry[] = {
    &mp3_ops,
    &flac_ops,
    &ogg_ops,
    &wav_ops,
#if CONFIG_AUDIO_ENABLE_AAC
    &aac_ops,
#endif
};

#define REGISTRY_COUNT (sizeof(s_registry) / sizeof(s_registry[0]))

static const audio_codec_ops_t *find_by_ext(const char *ext)
{
    for (size_t i = 0; i < REGISTRY_COUNT; i++) {
        const audio_codec_ops_t *ops = s_registry[i];
        for (const char *const *e = ops->exts; *e != NULL; e++) {
            if (strcasecmp(ext, *e) == 0) {
                return ops;
            }
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 对外门面                                                            */
/* ------------------------------------------------------------------ */

audio_codec_t *audio_codec_open(const char *path, char *err, size_t err_len)
{
    if (err != NULL && err_len > 0) {
        err[0] = '\0';
    }
    if (path == NULL) {
        codec_err(err, err_len, "路径为空");
        return NULL;
    }

    const char *ext = ext_of(path);
    const audio_codec_ops_t *ops = find_by_ext(ext);
    if (ops == NULL) {
        codec_err(err, err_len, "不支持的音频格式：.%s", ext);
        return NULL;
    }

    audio_codec_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        codec_err(err, err_len, "内存不足");
        return NULL;
    }
    c->ops = ops;

    const esp_err_t e = ops->open(&c->self, path, &c->info, err, err_len);
    if (e != ESP_OK) {
        free(c);
        return NULL;
    }

    ESP_LOGI(TAG, "%s opened: %s %uHz %uch %llu frames", ops->name, path,
             (unsigned)c->info.sample_rate, (unsigned)c->info.channels,
             (unsigned long long)c->info.total_frames);
    return c;
}

int audio_codec_read(audio_codec_t *c, float *out, int max_frames)
{
    if (c == NULL || c->ops == NULL || out == NULL || max_frames <= 0) {
        return -1;
    }
    /* 中转缓冲按 CODEC_MAX_FRAMES 分配；更大的请求在此截断 */
    if (max_frames > CODEC_MAX_FRAMES) {
        max_frames = CODEC_MAX_FRAMES;
    }
    return c->ops->read(c->self, out, max_frames);
}

esp_err_t audio_codec_seek(audio_codec_t *c, uint32_t seconds)
{
    if (c == NULL || c->ops == NULL || c->info.sample_rate == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    return c->ops->seek(c->self, seconds);
}

uint32_t audio_codec_sample_rate(const audio_codec_t *c)
{
    return (c != NULL) ? c->info.sample_rate : 0;
}

uint32_t audio_codec_channels(const audio_codec_t *c)
{
    return (c != NULL) ? c->info.channels : 0;
}

uint32_t audio_codec_bits_per_sample(const audio_codec_t *c)
{
    return (c != NULL) ? c->info.bits_per_sample : 0;
}

uint64_t audio_codec_total_frames(const audio_codec_t *c)
{
    return (c != NULL) ? c->info.total_frames : 0;
}

void audio_codec_close(audio_codec_t *c)
{
    if (c == NULL) {
        return;
    }
    if (c->ops != NULL && c->ops->close != NULL) {
        c->ops->close(c->self);
    }
    free(c);
}
