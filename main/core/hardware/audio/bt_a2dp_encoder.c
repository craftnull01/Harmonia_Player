// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/hardware/audio/bt_a2dp_encoder.h"

#include <string.h>

#include "core/hardware/audio/bt_audio.h"
#include "core/hardware/audio/bt_ldac_cie.h"
#include "core/storage/bt_store.h"
#include "core/utils/task_psram.h"

#include "esp_a2dp_api.h"
#include "esp_audio_enc.h"
#include "esp_audio_types.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_sbc_def.h"
#include "esp_sbc_enc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "aacenc_lib.h"
#include "ldacBT.h"

#if defined(CONFIG_BT_A2DP_CODEC_AAC_ENABLED) && CONFIG_BT_A2DP_CODEC_AAC_ENABLED
#define BT_A2DP_AAC_SUPPORTED 1
#else
#define BT_A2DP_AAC_SUPPORTED 0
#endif
#define BT_A2DP_LDAC_SUPPORTED 1

static const char *TAG = "bt_a2dp_enc";

/* ------------------------------------------------------------------ */
/* 协议栈发送路径唤醒（poke）                                            */
/* ------------------------------------------------------------------ */

/* 背景同旧编码器：external codec 的官方发送入口只在**入队成功**时顺带
   poke 一次；队列满（27 槽）后若没人 poke，发送队列会永远排不空。
   队友：只在入队被拒期间每 20ms poke 一次；不要无条件高频 poke。 */
#define ENC_BTA_AV_CHNL_AUDIO   0x40
#define ENC_POKE_GAP_US         (20LL * 1000)
extern void bta_av_ci_src_data_ready(uint8_t chnl);

/* ------------------------------------------------------------------ */
/* 参数                                                                 */
/* ------------------------------------------------------------------ */

#define ENC_TASK_STACK          (12 * 1024)
#define ENC_TASK_PRIO           6
#define ENC_TASK_CORE           1

/* 每次从 ring 读 512 字节立体声 PCM（128 帧）；与参考实现一致 */
#define ENC_CHUNK_BYTES         512
#define ENC_CHUNK_FRAMES        (ENC_CHUNK_BYTES / 4)

/* 媒体时钟：提前 100ms 发送，落后超过 200ms 则重置节奏（不突发补发） */
#define ENC_LEAD_MS             100
#define ENC_MAX_LAG_MS          200

/* 单包发送重试上限（同时作为队列满时给协议栈排空的窗口） */
#define ENC_SEND_RETRY_MS       100

/* 没拿到 MTU 时的保守值（A2DP 最常见的 672 减去开销） */
#define ENC_DEFAULT_MTU         652
/* 单包预留：SBC 沿用保守的 20 字节（LATM 同款余量）；AAC 需要 LATM 头
   20 字节 + FDK 峰值误差 2 字节；LDAC 媒体包头 1 字节（协议栈补）。 */
#define ENC_SBC_MTU_RESERVE     20
#define ENC_AAC_LATM_RESERVE    20
#define ENC_AAC_PEAK_MARGIN     2
#define ENC_LDAC_MTU_RESERVE    1

/* A2DP 包内帧计数字段只有 4bit，最多 15 帧 */
#define ENC_MAX_FRAMES_PER_PKT  15

/* AAC-LC 目标码率：FDK 支持按 MTU 再压峰值码率，256k 比原先 192k 更高
   且仍能装进常见 652 字节媒体包（超出部分由 AACENC_PEAK_BITRATE 限制）。 */
#define ENC_AAC_DEFAULT_BITRATE 256000u
#define ENC_AAC_FRAME_SAMPLES   1024u

/* LDAC：Sony 推荐传输预算 679 字节（预留 18 字节内部开销，最大 660 字节
   编码数据）。媒体 MTU 至少 661 才能装下一个完整 LDAC 包。 */
#define ENC_LDAC_TRANSPORT_BUDGET  679
#define ENC_LDAC_MIN_MTU           661
#define ENC_LDAC_FRAME_SAMPLES     LDACBT_ENC_LSU   /* 128 */

/* 统计日志周期 */
#define ENC_LOG_US              (2 * 1000 * 1000)

/* ------------------------------------------------------------------ */
/* 类型与状态                                                           */
/* ------------------------------------------------------------------ */

typedef enum {
    CODEC_NONE = 0,
    CODEC_SBC,
    CODEC_AAC,
    CODEC_LDAC,
} codec_type_t;

typedef struct {
    codec_type_t       type;
    uint32_t           fs;
    uint8_t            channels;
    /* SBC */
    esp_sbc_ch_mode_t  sbc_ch_mode;
    uint8_t            sbc_block_len;
    uint8_t            sbc_subbands;
    esp_sbc_allocation_method_t sbc_alloc;
    uint16_t           sbc_bitpool;
    /* AAC */
    uint32_t           aac_bitrate;
} codec_cfg_t;

typedef struct {
    codec_type_t    type;
    union {
        esp_audio_enc_handle_t sbc;
        HANDLE_AACENCODER      aac;
        HANDLE_LDAC_BT         ldac;
    } h;
    uint32_t        gen;
    uint32_t        fs;
    uint8_t         channels;
    uint32_t        in_sz;
    uint32_t        out_sz;
    uint32_t        frame_samples;
    uint32_t        max_payload;
    uint8_t         frames_cap;
    uint8_t         ldac_eqmid;
    uint32_t        bitrate;
    uint16_t        conn_hdl;
    uint16_t        mtu;
    uint32_t        acc_len;
    uint32_t        acc_cap;
    uint8_t        *pcm_acc;
    uint8_t        *out_buf;
    esp_a2d_audio_buff_t *pending;
    uint32_t        timestamp;
    int64_t         start_us;
    uint32_t        pcm_bytes;
    uint32_t        sent_pkts;
    uint32_t        drop_pkts;
    uint32_t        enc_errs;
    uint32_t        under_chunks;
    /* 编码耗时统计（us） */
    uint32_t        enc_us_sum;
    uint32_t        enc_us_max;
    uint32_t        enc_batches;
} enc_ctx_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static codec_cfg_t  s_cfg;
static uint32_t     s_gen;
static uint16_t     s_conn_hdl;
static uint16_t     s_mtu = ENC_DEFAULT_MTU;
static bool         s_run;
static TaskHandle_t s_task;
static bool         s_inited;
static bool         s_sbc_ok;
static bool         s_aac_ok;
static bool         s_ldac_ok;
static uint8_t      s_pref = BT_CODEC_PREF_AUTO;
static uint8_t      s_ldac_quality = BT_LDAC_QUALITY_SQ;
static bt_a2dp_codec_info_t s_info;   /* UI 轮询快照（s_mux 保护） */
static volatile uint16_t s_sink_delay;

/* ------------------------------------------------------------------ */
/* 小工具                                                               */
/* ------------------------------------------------------------------ */

static void *enc_alloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return p;
}

static void enc_free(void *p)
{
    if (p != NULL) {
        heap_caps_free(p);
    }
}

static void enc_wake(void)
{
    TaskHandle_t t = s_task;
    if (t != NULL) {
        xTaskNotifyGive(t);
    }
}

static void enc_info_clear(void)
{
    taskENTER_CRITICAL(&s_mux);
    memset(&s_info, 0, sizeof(s_info));
    taskEXIT_CRITICAL(&s_mux);
}

static void enc_info_publish(const enc_ctx_t *c)
{
    taskENTER_CRITICAL(&s_mux);
    memset(&s_info, 0, sizeof(s_info));
    switch (c->type) {
    case CODEC_SBC:  s_info.type = BT_A2DP_CODEC_SBC;  break;
    case CODEC_AAC:  s_info.type = BT_A2DP_CODEC_AAC;  break;
    case CODEC_LDAC: s_info.type = BT_A2DP_CODEC_LDAC; break;
    default:         s_info.type = BT_A2DP_CODEC_NONE; break;
    }
    s_info.channels = c->channels;
    s_info.ldac_eqmid = (uint8_t)c->ldac_eqmid;
    s_info.mtu = c->mtu;
    s_info.fs = c->fs;
    s_info.bitrate = c->bitrate;
    taskEXIT_CRITICAL(&s_mux);
}

static int enc_ldac_eqmid_for(uint8_t quality);

static uint32_t enc_sbc_estimate_bitrate(const codec_cfg_t *cfg)
{
    uint32_t ch = (uint32_t)cfg->channels;
    uint32_t joint = (cfg->sbc_ch_mode == ESP_SBC_CH_MODE_JOINT_STEREO)
                         ? cfg->sbc_subbands : 0u;
    uint32_t fsamp = (uint32_t)cfg->sbc_block_len * cfg->sbc_subbands;
    if (fsamp == 0) {
        return 0;
    }
    uint32_t bytes = 4u + (4u * cfg->sbc_subbands * ch) / 8u +
                     (joint + (uint32_t)cfg->sbc_block_len * cfg->sbc_bitpool) / 8u;
    return (uint32_t)((uint64_t)bytes * 8u * cfg->fs / fsamp);
}

/* 协商完成但还没开始编码时先发布一份参数预览，UI 的“当前编码”不用等起流 */
static void enc_info_publish_cfg(const codec_cfg_t *cfg)
{
    uint8_t q = s_ldac_quality;
    taskENTER_CRITICAL(&s_mux);
    memset(&s_info, 0, sizeof(s_info));
    switch (cfg->type) {
    case CODEC_SBC:
        s_info.type = BT_A2DP_CODEC_SBC;
        s_info.bitrate = enc_sbc_estimate_bitrate(cfg);
        break;
    case CODEC_AAC:
        s_info.type = BT_A2DP_CODEC_AAC;
        s_info.bitrate = cfg->aac_bitrate;
        break;
    case CODEC_LDAC: {
        s_info.type = BT_A2DP_CODEC_LDAC;
        uint8_t eqmid = (uint8_t)enc_ldac_eqmid_for(q);
        s_info.ldac_eqmid = eqmid;
        s_info.bitrate = (q == BT_LDAC_QUALITY_HQ) ? 990000u :
                         (q == BT_LDAC_QUALITY_MQ) ? 330000u : 660000u;
        break;
    }
    default:
        s_info.type = BT_A2DP_CODEC_NONE;
        break;
    }
    s_info.channels = cfg->channels;
    s_info.mtu = s_mtu;
    s_info.fs = cfg->fs;
    taskEXIT_CRITICAL(&s_mux);
}

static int enc_ldac_eqmid_for(uint8_t quality)
{
    switch (quality) {
    case BT_LDAC_QUALITY_HQ: return LDACBT_EQMID_HQ;
    case BT_LDAC_QUALITY_MQ: return LDACBT_EQMID_MQ;
    default:                 return LDACBT_EQMID_SQ;
    }
}

static uint32_t enc_sbc_pick_fs(uint8_t mask)
{
    if (mask & ESP_A2D_SBC_CIE_SF_44K) {
        return 44100;
    }
    if (mask & ESP_A2D_SBC_CIE_SF_48K) {
        return 48000;
    }
    if (mask & ESP_A2D_SBC_CIE_SF_32K) {
        return 32000;
    }
    return 0;
}

static uint32_t enc_aac_pick_fs(const esp_a2d_cie_m24_t *a)
{
    if (a->samp_freq2 & ESP_A2D_M24_CIE_SF2_48K) {
        return 48000;
    }
    if (a->samp_freq1 & ESP_A2D_M24_CIE_SF1_44K) {
        return 44100;
    }
    if (a->samp_freq1 & ESP_A2D_M24_CIE_SF1_32K) {
        return 32000;
    }
    if (a->samp_freq1 & ESP_A2D_M24_CIE_SF1_24K) {
        return 24000;
    }
    if (a->samp_freq1 & ESP_A2D_M24_CIE_SF1_22K) {
        return 22050;
    }
    if (a->samp_freq1 & ESP_A2D_M24_CIE_SF1_16K) {
        return 16000;
    }
    return 0;
}

/* AAC-LC 码率允许范围（沿用原先 esp_aac_enc 的夹取表）；返回夹取后的值 */
static uint32_t enc_aac_clamp_bitrate(uint32_t fs, uint8_t channels, uint32_t br)
{
    uint32_t min_br = 64000;
    uint32_t max_br = 320000;
    switch (fs) {
    case 8000:   min_br = 12000;  max_br = 48000;  break;
    case 11025:  min_br = 18000;  max_br = 66000;  break;
    case 12000:  min_br = 20000;  max_br = 72000;  break;
    case 16000:  min_br = 22000;  max_br = 96000;  break;
    case 22050:  min_br = 25000;  max_br = 132000; break;
    case 24000:  min_br = 31000;  max_br = 144000; break;
    case 32000:  min_br = 33000;  max_br = 160000; break;
    case 44100:  min_br = 57000;  max_br = 160000; break;
    case 48000:  min_br = 59000;  max_br = 160000; break;
    default: break;
    }
    if (channels == 2) {
        min_br *= 2;
        max_br *= 2;
    }
    if (br < min_br) {
        br = min_br;
    }
    if (br > max_br) {
        br = max_br;
    }
    return br;
}

/* 解析 ESP_A2D_AUDIO_CFG_EVT / REPORT_SNK_CODEC_CAPS 的 mcc */
static bool enc_parse_mcc(const esp_a2d_mcc_t *m, codec_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    if (m->type == ESP_A2D_MCT_SBC && s_sbc_ok) {
        const esp_a2d_cie_sbc_t *s = &m->cie.sbc_info;
        uint32_t fs = enc_sbc_pick_fs(s->samp_freq);
        if (fs == 0) {
            return false;
        }
        cfg->type = CODEC_SBC;
        cfg->fs = fs;
        if (s->ch_mode & ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO) {
            cfg->sbc_ch_mode = ESP_SBC_CH_MODE_JOINT_STEREO;
        } else if (s->ch_mode & ESP_A2D_SBC_CIE_CH_MODE_STEREO) {
            cfg->sbc_ch_mode = ESP_SBC_CH_MODE_STEREO;
        } else if (s->ch_mode & ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL) {
            cfg->sbc_ch_mode = ESP_SBC_CH_MODE_DUAL;
        } else if (s->ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) {
            cfg->sbc_ch_mode = ESP_SBC_CH_MODE_MONO;
        } else {
            cfg->sbc_ch_mode = ESP_SBC_CH_MODE_STEREO;
        }
        cfg->channels = (cfg->sbc_ch_mode == ESP_SBC_CH_MODE_MONO) ? 1 : 2;
        if (s->block_len & ESP_A2D_SBC_CIE_BLOCK_LEN_16) {
            cfg->sbc_block_len = 16;
        } else if (s->block_len & ESP_A2D_SBC_CIE_BLOCK_LEN_12) {
            cfg->sbc_block_len = 12;
        } else if (s->block_len & ESP_A2D_SBC_CIE_BLOCK_LEN_8) {
            cfg->sbc_block_len = 8;
        } else {
            cfg->sbc_block_len = 4;
        }
        cfg->sbc_subbands = (s->num_subbands & ESP_A2D_SBC_CIE_NUM_SUBBANDS_8) ? 8 : 4;
        cfg->sbc_alloc = (s->alloc_mthd & ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS)
                             ? ESP_SBC_ALLOC_LOUDNESS
                             : ESP_SBC_ALLOC_SNR;
        uint8_t bp = s->max_bitpool;
        if (bp < 2) {
            bp = 2;
        }
        if (bp > 53) {
            bp = 53;
        }
        cfg->sbc_bitpool = bp;
        return true;
    }
#if BT_A2DP_AAC_SUPPORTED
    if (m->type == ESP_A2D_MCT_M24 && s_aac_ok) {
        const esp_a2d_cie_m24_t *a = &m->cie.m24_info;
        uint32_t fs = enc_aac_pick_fs(a);
        if (fs == 0) {
            return false;
        }
        cfg->type = CODEC_AAC;
        cfg->fs = fs;
        cfg->channels = (a->ch & ESP_A2D_M24_CIE_CH_2) ? 2 : 1;
        uint32_t br = ((uint32_t)(a->br1 & ESP_A2D_M24_CIE_BR1_MSK) << 16) |
                      ((uint32_t)a->br2 << 8) | (uint32_t)a->br3;
        if (br < 8000) {
            br = ENC_AAC_DEFAULT_BITRATE;
        }
        cfg->aac_bitrate = enc_aac_clamp_bitrate(fs, cfg->channels, br);
        return true;
    }
#endif
    if (m->type == ESP_A2D_MCT_NON_A2DP && s_ldac_ok) {
        const uint8_t *cie = m->cie.vendor_info;
        if (!bt_ldac_cie_valid(cie, true)) {
            return false;
        }
        cfg->type = CODEC_LDAC;
        cfg->fs = (cie[6] == BT_LDAC_RATE_48000) ? 48000 : 44100;
        cfg->channels = 2;
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* 编码上下文                                                           */
/* ------------------------------------------------------------------ */

static void enc_ctx_close(enc_ctx_t *c)
{
    if (c->pending != NULL) {
        esp_a2d_audio_buff_free(c->pending);
        c->pending = NULL;
    }
    switch (c->type) {
    case CODEC_SBC:
        if (c->h.sbc != NULL) {
            esp_audio_enc_close(c->h.sbc);
        }
        break;
    case CODEC_AAC:
#if BT_A2DP_AAC_SUPPORTED
        if (c->h.aac != NULL) {
            HANDLE_AACENCODER h = c->h.aac;
            aacEncClose(&h);
        }
#endif
        break;
    case CODEC_LDAC:
        if (c->h.ldac != NULL) {
            ldacBT_free_handle(c->h.ldac);
        }
        break;
    default:
        break;
    }
    enc_free(c->pcm_acc);
    enc_free(c->out_buf);
    bool had_ctx = (c->type != CODEC_NONE);
    memset(c, 0, sizeof(*c));
    if (had_ctx) {
        enc_info_clear();
    }
}

#if BT_A2DP_AAC_SUPPORTED
/* 打开 FDK AAC-LC 编码器。峰值码率由 MTU 反推（每帧 1024 样本），
   保证 CBR 帧不会超过 (MTU - LATM 头 - 误差余量) → 不会再触发丢帧。 */
static bool enc_aac_open(enc_ctx_t *c, uint32_t fs, uint8_t channels,
                         uint32_t target_br)
{
    HANDLE_AACENCODER h = NULL;
    if (aacEncOpen(&h, 0x01 /* AAC core only：不带 SBR / MPS */,
                   (UINT)channels) != AACENC_OK) {
        ESP_LOGE(TAG, "AAC: aacEncOpen failed");
        return false;
    }
    c->h.aac = h;

    uint32_t peak = 0;
    if (c->mtu > ENC_AAC_LATM_RESERVE + ENC_AAC_PEAK_MARGIN) {
        peak = (uint32_t)((uint64_t)(c->mtu - ENC_AAC_LATM_RESERVE - ENC_AAC_PEAK_MARGIN) *
                          8u * fs / ENC_AAC_FRAME_SAMPLES);
    }
    uint32_t min_br = enc_aac_clamp_bitrate(fs, channels, 0);
    uint32_t br = enc_aac_clamp_bitrate(fs, channels, target_br);
    if (peak != 0) {
        if (peak < min_br) {
            ESP_LOGE(TAG, "AAC: MTU %u too small for %u Hz (peak %u < min %u)",
                     (unsigned)c->mtu, (unsigned)fs, (unsigned)peak, (unsigned)min_br);
            return false;
        }
        if (br > peak) {
            br = enc_aac_clamp_bitrate(fs, channels, peak);
        }
    }

    const struct { AACENC_PARAM param; UINT value; } params[] = {
        { AACENC_AOT, AOT_AAC_LC },
        { AACENC_SAMPLERATE, (UINT)fs },
        { AACENC_CHANNELMODE, (UINT)(channels == 1 ? MODE_1 : MODE_2) },
        { AACENC_CHANNELORDER, 1 },          /* WAV order: left, right */
        { AACENC_GRANULE_LENGTH, ENC_AAC_FRAME_SAMPLES },
        { AACENC_BITRATEMODE, 0 },           /* CBR，与 SEP 声明一致 */
        { AACENC_BITRATE, (UINT)br },
        { AACENC_TRANSMUX, TT_MP4_RAW },     /* 裸 AAC 帧，协议栈加 LATM */
        { AACENC_AFTERBURNER, 0 },
    };
    for (size_t i = 0; i < sizeof(params) / sizeof(params[0]); i++) {
        if (aacEncoder_SetParam(h, params[i].param, params[i].value) != AACENC_OK) {
            ESP_LOGE(TAG, "AAC: set param %d = %u failed", (int)params[i].param,
                     (unsigned)params[i].value);
            return false;
        }
    }
    if (peak != 0 &&
        aacEncoder_SetParam(h, AACENC_PEAK_BITRATE, (UINT)peak) != AACENC_OK) {
        ESP_LOGE(TAG, "AAC: set peak bitrate %u failed", (unsigned)peak);
        return false;
    }
    AACENC_InfoStruct info;
    memset(&info, 0, sizeof(info));
    if (aacEncEncode(h, NULL, NULL, NULL, NULL) != AACENC_OK ||
        aacEncInfo(h, &info) != AACENC_OK ||
        info.frameLength != ENC_AAC_FRAME_SAMPLES) {
        ESP_LOGE(TAG, "AAC: encoder init failed (frameLength=%u)",
                 (unsigned)info.frameLength);
        return false;
    }
    c->in_sz = ENC_AAC_FRAME_SAMPLES * channels * 2u;
    c->out_sz = info.maxOutBufBytes;
    if (c->out_sz == 0) {
        c->out_sz = 2048;
    }
    c->frame_samples = ENC_AAC_FRAME_SAMPLES;
    c->frames_cap = 1;
    c->bitrate = (uint32_t)aacEncoder_GetParam(h, AACENC_BITRATE);
    ESP_LOGI(TAG, "AAC(FDK): %u Hz %u ch, %u bit/s (target %u, peak %u, %u B max), "
                  "delay %u smp",
             (unsigned)fs, (unsigned)channels, (unsigned)c->bitrate,
             (unsigned)target_br, (unsigned)peak, (unsigned)c->out_sz,
             (unsigned)info.nDelay);
    return true;
}
#endif

#if BT_A2DP_LDAC_SUPPORTED
static bool enc_ldac_open(enc_ctx_t *c, uint32_t fs, uint8_t quality)
{
    if (c->mtu < ENC_LDAC_MIN_MTU) {
        ESP_LOGE(TAG, "LDAC: MTU %u < %u (transport budget %u)",
                 (unsigned)c->mtu, (unsigned)ENC_LDAC_MIN_MTU,
                 (unsigned)ENC_LDAC_TRANSPORT_BUDGET);
        return false;
    }
    HANDLE_LDAC_BT h = ldacBT_get_handle();
    if (h == NULL) {
        ESP_LOGE(TAG, "LDAC: ldacBT_get_handle failed");
        return false;
    }
    c->h.ldac = h;
    int eqmid = enc_ldac_eqmid_for(quality);
    if (ldacBT_init_handle_encode(h, ENC_LDAC_TRANSPORT_BUDGET, eqmid,
                                  LDACBT_CHANNEL_MODE_STEREO,
                                  LDACBT_SMPL_FMT_S16, (int)fs) != 0) {
        ESP_LOGE(TAG, "LDAC: init failed (err 0x%x)", (unsigned)ldacBT_get_error_code(h));
        return false;
    }
    int br = ldacBT_get_bitrate(h);
    c->in_sz = LDACBT_ENC_LSU * 2u * 2u;   /* 128 帧 × 2ch × 16bit = 512B */
    c->out_sz = LDACBT_MAX_NBYTES;
    c->frame_samples = ENC_LDAC_FRAME_SAMPLES;
    c->ldac_eqmid = (uint8_t)eqmid;
    /* 每包帧数：HQ=2（5.8ms）、SQ=3（8.7ms）、MQ=6（17.4ms） */
    c->frames_cap = (eqmid == LDACBT_EQMID_HQ) ? 2 :
                    (eqmid == LDACBT_EQMID_SQ) ? 3 : 6;
    c->bitrate = (br > 0) ? (uint32_t)br * 1000u : 0;
    ESP_LOGI(TAG, "LDAC: %u Hz 2ch 16bit, eqmid=%d, %d kbit/s, %u frames/pkt (mtu %u)",
             (unsigned)fs, (int)eqmid, br, (unsigned)c->frames_cap,
             (unsigned)c->mtu);
    return true;
}
#endif

static bool enc_ctx_open(enc_ctx_t *c, const codec_cfg_t *cfg,
                         uint32_t gen, uint16_t conn_hdl, uint16_t mtu)
{
    memset(c, 0, sizeof(*c));
    c->type = cfg->type;
    c->gen = gen;
    c->fs = cfg->fs;
    c->channels = cfg->channels;
    c->conn_hdl = conn_hdl;
    c->mtu = (mtu != 0) ? mtu : ENC_DEFAULT_MTU;

    uint32_t reserve = ENC_SBC_MTU_RESERVE;
    bool opened = false;

    if (cfg->type == CODEC_SBC) {
        esp_sbc_enc_config_t sbc;
        memset(&sbc, 0, sizeof(sbc));
        sbc.sbc_mode = ESP_SBC_MODE_STD;
        sbc.allocation_method = cfg->sbc_alloc;
        sbc.ch_mode = cfg->sbc_ch_mode;
        sbc.sample_rate = cfg->fs;
        sbc.bits_per_sample = 16;
        sbc.bitpool = cfg->sbc_bitpool;
        sbc.block_length = cfg->sbc_block_len;
        sbc.sub_bands_num = cfg->sbc_subbands;

        esp_audio_enc_config_t enc_cfg;
        memset(&enc_cfg, 0, sizeof(enc_cfg));
        enc_cfg.type = ESP_AUDIO_TYPE_SBC;
        enc_cfg.cfg = &sbc;
        enc_cfg.cfg_sz = sizeof(sbc);

        esp_audio_err_t err = esp_audio_enc_open(&enc_cfg, &c->h.sbc);
        if (err != ESP_AUDIO_ERR_OK || c->h.sbc == NULL) {
            ESP_LOGE(TAG, "SBC encoder open failed: %d", (int)err);
            enc_ctx_close(c);
            return false;
        }
        int in_sz = 0;
        int out_sz = 0;
        /* ⚠ 必须用通用的 esp_audio_enc_get_frame_size()：专用 API 与通用句柄
           不配对，2.6.2 上曾返回 0/垃圾值（历史 bt_sbc_encoder.c 的教训）。 */
        if (esp_audio_enc_get_frame_size(c->h.sbc, &in_sz, &out_sz) != ESP_AUDIO_ERR_OK ||
            in_sz <= 0 || out_sz <= 0) {
            uint32_t ch = (uint32_t)cfg->channels;
            uint32_t joint = (cfg->sbc_ch_mode == ESP_SBC_CH_MODE_JOINT_STEREO)
                                 ? cfg->sbc_subbands : 0u;
            uint32_t fsamp = (uint32_t)cfg->sbc_block_len * cfg->sbc_subbands;
            in_sz = (int)(fsamp * ch * 2u);
            out_sz = (int)(4u + (4u * cfg->sbc_subbands * ch) / 8u +
                           (joint + (uint32_t)cfg->sbc_block_len * cfg->sbc_bitpool) / 8u + 4u);
            ESP_LOGW(TAG, "SBC frame size API invalid, use computed %d/%d", in_sz, out_sz);
        }
        c->in_sz = (uint32_t)in_sz;
        c->out_sz = (uint32_t)out_sz;
        c->frame_samples = (uint32_t)in_sz / ((uint32_t)cfg->channels * 2u);
        c->frames_cap = 1;   /* 下面按 payload 重新算 */
        esp_audio_enc_info_t info;
        if (esp_sbc_enc_get_info(c->h.sbc, &info) == ESP_AUDIO_ERR_OK &&
            info.bitrate > 0) {
            c->bitrate = info.bitrate;
        } else {
            c->bitrate = enc_sbc_estimate_bitrate(cfg);
        }
        opened = (c->in_sz > 0 && c->out_sz > 0);
    } else if (cfg->type == CODEC_AAC) {
#if BT_A2DP_AAC_SUPPORTED
        reserve = ENC_AAC_LATM_RESERVE;
        opened = enc_aac_open(c, cfg->fs, cfg->channels, cfg->aac_bitrate);
#else
        ESP_LOGE(TAG, "AAC codec requested but encoder support is disabled");
        return false;
#endif
    } else if (cfg->type == CODEC_LDAC) {
#if BT_A2DP_LDAC_SUPPORTED
        reserve = ENC_LDAC_MTU_RESERVE;
        opened = enc_ldac_open(c, cfg->fs, s_ldac_quality);
#else
        ESP_LOGE(TAG, "LDAC codec requested but encoder support is disabled");
        return false;
#endif
    } else {
        return false;
    }

    if (!opened || c->in_sz <= 0 || c->out_sz <= 0) {
        ESP_LOGE(TAG, "encoder open failed (type=%d, %u Hz, ch=%u)",
                 (int)cfg->type, (unsigned)cfg->fs, (unsigned)cfg->channels);
        enc_ctx_close(c);
        return false;
    }

    if (c->mtu <= reserve) {
        c->mtu = ENC_DEFAULT_MTU;
    }
    c->max_payload = (uint32_t)c->mtu - reserve;
    if (cfg->type == CODEC_SBC) {
        uint32_t frames_cap = c->max_payload / c->out_sz;
        if (frames_cap < 1) {
            frames_cap = 1;
        }
        if (frames_cap > ENC_MAX_FRAMES_PER_PKT) {
            frames_cap = ENC_MAX_FRAMES_PER_PKT;
        }
        c->frames_cap = (uint8_t)frames_cap;
    }

    c->acc_cap = c->in_sz + ENC_CHUNK_BYTES + 4u;
    c->pcm_acc = enc_alloc(c->acc_cap);
    c->out_buf = enc_alloc((size_t)c->out_sz);
    if (c->pcm_acc == NULL || c->out_buf == NULL) {
        ESP_LOGE(TAG, "alloc encoder buffers failed (%u/%u)",
                 (unsigned)c->acc_cap, (unsigned)c->out_sz);
        enc_ctx_close(c);
        return false;
    }

    enc_info_publish(c);
    if (cfg->type == CODEC_SBC) {
        ESP_LOGI(TAG, "encoder ready: SBC %u Hz %u ch, bl=%u sb=%u bp=%u, "
                      "frame %u smp %u/%u, %u frames/pkt (mtu %u)",
                 (unsigned)c->fs, (unsigned)cfg->channels,
                 (unsigned)cfg->sbc_block_len, (unsigned)cfg->sbc_subbands,
                 (unsigned)cfg->sbc_bitpool, (unsigned)c->frame_samples,
                 (unsigned)c->in_sz, (unsigned)c->out_sz,
                 (unsigned)c->frames_cap, (unsigned)c->mtu);
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* 发包                                                                 */
/* ------------------------------------------------------------------ */

static void enc_send_pending(enc_ctx_t *c)
{
    if (c->pending == NULL) {
        return;
    }
    if (c->pending->data_len == 0) {
        esp_a2d_audio_buff_free(c->pending);
        c->pending = NULL;
        return;
    }

    int64_t deadline = esp_timer_get_time() + (int64_t)ENC_SEND_RETRY_MS * 1000;
    int64_t next_poke = 0;
    while (true) {
        esp_err_t err = esp_a2d_source_audio_data_send(
            (esp_a2d_conn_hdl_t)c->conn_hdl, c->pending);
        if (err == ESP_OK) {
            c->pending = NULL;
            c->sent_pkts++;
            return;
        }
        if (err != ESP_FAIL) {
            ESP_LOGW(TAG, "audio send failed: %s", esp_err_to_name(err));
            break;
        }
        int64_t now = esp_timer_get_time();
        if (now >= next_poke) {
            bta_av_ci_src_data_ready(ENC_BTA_AV_CHNL_AUDIO);
            next_poke = now + ENC_POKE_GAP_US;
        }
        if (now >= deadline) {
            break;
        }
        vTaskDelay(1);
    }

    c->drop_pkts++;
    esp_a2d_audio_buff_free(c->pending);
    c->pending = NULL;
}

static void enc_pending_new(enc_ctx_t *c, uint32_t len)
{
    uint32_t alloc = (c->frames_cap > 1) ? c->max_payload : len;
    if (alloc < len) {
        alloc = len;
    }
    if (alloc > 0xFFFFu) {
        alloc = 0xFFFFu;
    }
    c->pending = esp_a2d_audio_buff_alloc((uint16_t)alloc);
    if (c->pending == NULL) {
        c->enc_errs++;
        return;
    }
    c->pending->data_len = 0;
    c->pending->number_frame = 0;
    c->pending->timestamp = c->timestamp;
}

static void enc_queue_frame(enc_ctx_t *c, const uint8_t *data,
                            uint32_t len, uint32_t nframes, uint32_t samples)
{
    if (c->pending != NULL &&
        (uint32_t)c->pending->data_len + len > c->max_payload) {
        enc_send_pending(c);
    }
    if (c->pending == NULL) {
        enc_pending_new(c, len);
        if (c->pending == NULL) {
            return;
        }
    }
    memcpy(c->pending->data + c->pending->data_len, data, len);
    c->pending->data_len = (uint16_t)(c->pending->data_len + len);
    c->pending->number_frame = (uint16_t)(c->pending->number_frame + nframes);
    c->timestamp += samples;

    if (c->pending->number_frame >= c->frames_cap) {
        enc_send_pending(c);
    }
}

static void enc_note_encode_time(enc_ctx_t *c, int64_t t0)
{
    uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    c->enc_us_sum += us;
    if (us > c->enc_us_max) {
        c->enc_us_max = us;
    }
    c->enc_batches++;
}

static void enc_encode_one(enc_ctx_t *c)
{
    int64_t t0 = esp_timer_get_time();

    if (c->type == CODEC_LDAC) {
#if BT_A2DP_LDAC_SUPPORTED
        int used = 0, bytes = 0, frames = 0;
        int e = ldacBT_encode(c->h.ldac, c->pcm_acc, &used, c->out_buf,
                              &bytes, &frames);
        enc_note_encode_time(c, t0);
        if (e != 0 || used != (int)c->in_sz || bytes < 0 || frames < 0) {
            c->enc_errs++;
            if (c->enc_errs == 1 || (c->enc_errs % 100u) == 0) {
                ESP_LOGW(TAG, "LDAC encode failed: e=%d used=%d bytes=%d frames=%d (errs=%u)",
                         e, used, bytes, frames, (unsigned)c->enc_errs);
            }
            return;
        }
        if (bytes == 0) {
            return;   /* 编码器 priming */
        }
        if (frames <= 0 || frames > ENC_MAX_FRAMES_PER_PKT ||
            (uint32_t)bytes > c->max_payload) {
            c->drop_pkts++;
            return;
        }
        enc_queue_frame(c, c->out_buf, (uint32_t)bytes, (uint32_t)frames,
                        (uint32_t)frames * ENC_LDAC_FRAME_SAMPLES);
#endif
        return;
    }

    if (c->type == CODEC_AAC) {
#if BT_A2DP_AAC_SUPPORTED
        void *in_buffer = c->pcm_acc;
        void *out_buffer = c->out_buf;
        INT in_id = IN_AUDIO_DATA;
        INT in_bytes = (INT)c->in_sz;
        INT in_width = 2;
        INT out_id = OUT_BITSTREAM_DATA;
        INT out_bytes = (INT)c->out_sz;
        INT out_width = 1;
        AACENC_BufDesc in_desc = { 1, &in_buffer, &in_id, &in_bytes, &in_width };
        AACENC_BufDesc out_desc = { 1, &out_buffer, &out_id, &out_bytes, &out_width };
        AACENC_InArgs args;
        AACENC_OutArgs result;
        memset(&args, 0, sizeof(args));
        memset(&result, 0, sizeof(result));
        args.numInSamples = (INT)(c->in_sz / 2u);
        AACENC_ERROR e = aacEncEncode(c->h.aac, &in_desc, &out_desc, &args, &result);
        enc_note_encode_time(c, t0);
        if (e != AACENC_OK || result.numInSamples != args.numInSamples ||
            result.numOutBytes < 0) {
            c->enc_errs++;
            if (c->enc_errs == 1 || (c->enc_errs % 100u) == 0) {
                ESP_LOGW(TAG, "AAC encode failed: %d in=%d/%d out=%d (errs=%u)",
                         (int)e, (int)result.numInSamples, (int)args.numInSamples,
                         (int)result.numOutBytes, (unsigned)c->enc_errs);
            }
            return;
        }
        uint32_t len = (uint32_t)result.numOutBytes;
        if (len == 0) {
            return;
        }
        if (len > c->max_payload) {
            c->drop_pkts++;
            if (c->drop_pkts == 1 || (c->drop_pkts % 100u) == 0) {
                ESP_LOGW(TAG, "AAC frame %u B > payload %u B (mtu %u), dropped (drops=%u)",
                         (unsigned)len, (unsigned)c->max_payload,
                         (unsigned)c->mtu, (unsigned)c->drop_pkts);
            }
            return;
        }
        enc_queue_frame(c, c->out_buf, len, 1, c->frame_samples);
#endif
        return;
    }

    /* SBC */
    esp_audio_enc_in_frame_t in = {
        .buffer = c->pcm_acc,
        .len = c->in_sz,
    };
    esp_audio_enc_out_frame_t out = {
        .buffer = c->out_buf,
        .len = c->out_sz,
        .encoded_bytes = 0,
        .pts = 0,
    };
    esp_audio_err_t err = esp_audio_enc_process(c->h.sbc, &in, &out);
    enc_note_encode_time(c, t0);
    if (err != ESP_AUDIO_ERR_OK) {
        c->enc_errs++;
        if (c->enc_errs == 1 || (c->enc_errs % 100u) == 0) {
            ESP_LOGW(TAG, "SBC encode failed: %d (errs=%u)", (int)err,
                     (unsigned)c->enc_errs);
        }
        return;
    }
    if (out.encoded_bytes == 0) {
        return;
    }
    if (out.encoded_bytes > c->max_payload) {
        c->drop_pkts++;
        return;
    }
    enc_queue_frame(c, c->out_buf, out.encoded_bytes, 1, c->frame_samples);
}

/*
 * 把一块立体声 PCM 写入累加器；下混仅在协商 mono 时进行。
 * acc 里余量不足一整帧时返回，等下一块继续。
 */
static void enc_feed(enc_ctx_t *c, const int16_t *pcm, size_t frames)
{
    if (c->acc_len + ENC_CHUNK_BYTES > c->acc_cap) {
        /* 理论不会发生（acc_cap = in_sz + chunk）；防御性清空 */
        ESP_LOGW(TAG, "pcm accum overflow (%u/%u)", (unsigned)c->acc_len,
                 (unsigned)c->acc_cap);
        c->acc_len = 0;
    }
    uint8_t *dst = c->pcm_acc + c->acc_len;
    uint32_t bytes;
    if (c->channels == 1) {
        for (size_t i = 0; i < frames; i++) {
            int32_t m = ((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) / 2;
            dst[2 * i] = (uint8_t)(m & 0xFF);
            dst[2 * i + 1] = (uint8_t)((m >> 8) & 0xFF);
        }
        bytes = (uint32_t)(frames * 2u);
    } else {
        memcpy(dst, pcm, frames * 4u);
        bytes = (uint32_t)(frames * 4u);
    }
    c->acc_len += bytes;

    while (c->acc_len >= c->in_sz) {
        enc_encode_one(c);
        c->acc_len -= c->in_sz;
        if (c->acc_len > 0) {
            memmove(c->pcm_acc, c->pcm_acc + c->in_sz, c->acc_len);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 常驻编码任务                                                         */
/* ------------------------------------------------------------------ */

static unsigned enc_ring_pct(void)
{
    size_t frames = bt_audio_ring_frames();
    return (unsigned)(frames * 100u / (size_t)BT_AUDIO_RING_FRAMES);
}

static void enc_task(void *arg)
{
    (void)arg;
    enc_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    int64_t last_log = esp_timer_get_time();

    while (true) {
        codec_cfg_t cfg;
        uint32_t gen;
        uint16_t hdl;
        uint16_t mtu;
        bool run;
        taskENTER_CRITICAL(&s_mux);
        cfg = s_cfg;
        gen = s_gen;
        hdl = s_conn_hdl;
        mtu = s_mtu;
        run = s_run;
        taskEXIT_CRITICAL(&s_mux);

        if (!run) {
            enc_ctx_close(&ctx);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (hdl == 0 || cfg.type == CODEC_NONE) {
            if (ctx.type != CODEC_NONE) {
                enc_ctx_close(&ctx);
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }
        if (ctx.type == CODEC_NONE || ctx.gen != gen ||
            ctx.conn_hdl != hdl || ctx.mtu != mtu) {
            enc_ctx_close(&ctx);
            if (!enc_ctx_open(&ctx, &cfg, gen, hdl, mtu)) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
                continue;
            }
            last_log = esp_timer_get_time();
        }

        int64_t now = esp_timer_get_time();
        if (ctx.start_us == 0) {
            ctx.start_us = now;
        }
        int64_t denom = (int64_t)ctx.fs * 4;
        int64_t due_us = ctx.start_us +
                         (int64_t)ctx.pcm_bytes * 1000000LL / denom;
        int64_t ahead_us = due_us - now - (int64_t)ENC_LEAD_MS * 1000;
        if (ahead_us > 0) {
            uint32_t wait_ms = (uint32_t)(ahead_us / 1000);
            if (wait_ms < 1) {
                wait_ms = 1;
            }
            if (wait_ms > 50) {
                wait_ms = 50;
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
            continue;
        }
        if (now - due_us > (int64_t)ENC_MAX_LAG_MS * 1000) {
            /* 落后太多：重置节奏，不突发补发旧时间线 */
            ctx.start_us = now;
            ctx.pcm_bytes = 0;
            if (ctx.pending != NULL) {
                enc_send_pending(&ctx);
            }
        }

        uint8_t pcm[ENC_CHUNK_BYTES];
        size_t got = bt_audio_read_pcm((int16_t *)pcm, ENC_CHUNK_FRAMES);
        if (got < ENC_CHUNK_FRAMES) {
            memset(pcm + got * 4u, 0, ENC_CHUNK_BYTES - got * 4u);
            ctx.under_chunks++;
        }
        ctx.pcm_bytes += ENC_CHUNK_BYTES;
        enc_feed(&ctx, (const int16_t *)pcm, ENC_CHUNK_FRAMES);

        int64_t log_now = esp_timer_get_time();
        if (log_now - last_log >= ENC_LOG_US) {
            last_log = log_now;
            uint32_t avg_us = ctx.enc_batches ? (ctx.enc_us_sum / ctx.enc_batches) : 0;
            ESP_LOGI(TAG, "pkt sent=%u drop=%u err=%u under=%u ring=%u%% "
                          "delay=%u.%ums enc=%lu/%luus",
                     (unsigned)ctx.sent_pkts, (unsigned)ctx.drop_pkts,
                     (unsigned)ctx.enc_errs, (unsigned)ctx.under_chunks,
                     enc_ring_pct(), (unsigned)(s_sink_delay / 10),
                     (unsigned)(s_sink_delay % 10), (unsigned long)avg_us,
                     (unsigned long)ctx.enc_us_max);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                             */
/* ------------------------------------------------------------------ */

void bt_a2dp_encoder_init(void)
{
    if (s_inited) {
        return;
    }
    s_inited = true;

    memset(&s_cfg, 0, sizeof(s_cfg));
    memset(&s_info, 0, sizeof(s_info));
    s_cfg.fs = 44100;
    s_cfg.channels = 2;
    s_gen = 0;
    s_conn_hdl = 0;
    s_mtu = ENC_DEFAULT_MTU;
    s_run = false;
    s_pref = bt_store_get_codec_pref();
    s_ldac_quality = bt_store_get_ldac_quality();

    esp_audio_err_t r = esp_sbc_enc_register();
    if (r == ESP_AUDIO_ERR_OK || r == ESP_AUDIO_ERR_ALREADY_EXIST) {
        s_sbc_ok = true;
    } else {
        ESP_LOGE(TAG, "SBC encoder register failed: %d", (int)r);
    }

#if BT_A2DP_AAC_SUPPORTED
    s_aac_ok = true;   /* FDK AAC 编译进固件即支持，无需注册 */
#endif
    s_ldac_ok = true;  /* libldac 编译进固件即支持 */

    if (task_create_psram_stack(enc_task, "bt_a2dp_enc", ENC_TASK_STACK,
                                NULL, ENC_TASK_PRIO, &s_task,
                                ENC_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "create encoder task failed");
    } else {
        ESP_LOGI(TAG, "encoder task ready (SBC=%d AAC=%d LDAC=%d pref=%u ldac_q=%u)",
                 s_sbc_ok ? 1 : 0, s_aac_ok ? 1 : 0, s_ldac_ok ? 1 : 0,
                 (unsigned)s_pref, (unsigned)s_ldac_quality);
    }
}

void bt_a2dp_encoder_set_pref(uint8_t pref)
{
    if (pref > BT_CODEC_PREF_MAX) {
        pref = BT_CODEC_PREF_AUTO;
    }
    taskENTER_CRITICAL(&s_mux);
    s_pref = pref;
    taskEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "codec preference -> %u", (unsigned)pref);
}

uint8_t bt_a2dp_encoder_get_pref(void)
{
    uint8_t p;
    taskENTER_CRITICAL(&s_mux);
    p = s_pref;
    taskEXIT_CRITICAL(&s_mux);
    return p;
}

void bt_a2dp_encoder_set_ldac_quality(uint8_t quality)
{
    if (quality > BT_LDAC_QUALITY_MAX) {
        quality = BT_LDAC_QUALITY_SQ;
    }
    taskENTER_CRITICAL(&s_mux);
    bool changed = (s_ldac_quality != quality);
    s_ldac_quality = quality;
    if (changed) {
        s_gen++;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (changed) {
        ESP_LOGI(TAG, "LDAC quality -> %u (0=HQ 990k, 1=SQ 660k, 2=MQ 330k)",
                 (unsigned)quality);
        enc_wake();
    }
}

void bt_a2dp_encoder_register_seps(void)
{
    uint8_t pref = bt_a2dp_encoder_get_pref();
    bool want_ldac = s_ldac_ok && (pref == BT_CODEC_PREF_AUTO || pref == BT_CODEC_PREF_LDAC);
    bool want_sbc  = s_sbc_ok  && (pref == BT_CODEC_PREF_AUTO || pref == BT_CODEC_PREF_SBC);
    bool want_aac  = s_aac_ok  && (pref == BT_CODEC_PREF_AUTO || pref == BT_CODEC_PREF_AAC);
    uint8_t seid = 0;

    /* LDAC 先注册（seid 最小 → 发起协商时优先级最高）。 */
    if (want_ldac) {
        esp_a2d_mcc_t mcc;
        memset(&mcc, 0, sizeof(mcc));
        mcc.type = ESP_A2D_MCT_NON_A2DP;
        const uint8_t cie[BT_LDAC_CIE_LEN] = {
            0x2d, 0x01, 0x00, 0x00, 0xaa, 0x00,
            BT_LDAC_RATES, BT_LDAC_STEREO,
        };
        memcpy(mcc.cie.vendor_info, cie, sizeof(cie));
        esp_err_t err = esp_a2d_source_register_stream_endpoint(seid, &mcc);
        ESP_LOGI(TAG, "source LDAC SEP (seid %u) register: %s",
                 (unsigned)seid, esp_err_to_name(err));
        if (err == ESP_OK) {
            seid++;
        }
    }

    if (want_sbc) {
        esp_a2d_mcc_t mcc;
        memset(&mcc, 0, sizeof(mcc));
        mcc.type = ESP_A2D_MCT_SBC;
        mcc.cie.sbc_info.samp_freq = ESP_A2D_SBC_CIE_SF_44K |
                                     ESP_A2D_SBC_CIE_SF_48K |
                                     ESP_A2D_SBC_CIE_SF_32K;
        mcc.cie.sbc_info.ch_mode = ESP_A2D_SBC_CIE_CH_MODE_STEREO |
                                   ESP_A2D_SBC_CIE_CH_MODE_MONO;
        mcc.cie.sbc_info.block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_16 |
                                     ESP_A2D_SBC_CIE_BLOCK_LEN_12 |
                                     ESP_A2D_SBC_CIE_BLOCK_LEN_8 |
                                     ESP_A2D_SBC_CIE_BLOCK_LEN_4;
        mcc.cie.sbc_info.num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_8 |
                                        ESP_A2D_SBC_CIE_NUM_SUBBANDS_4;
        mcc.cie.sbc_info.alloc_mthd = ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS |
                                      ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR;
        mcc.cie.sbc_info.min_bitpool = 2;
        mcc.cie.sbc_info.max_bitpool = 53;
        esp_err_t err = esp_a2d_source_register_stream_endpoint(seid, &mcc);
        ESP_LOGI(TAG, "source SBC SEP (seid %u) register: %s",
                 (unsigned)seid, esp_err_to_name(err));
        if (err == ESP_OK) {
            seid++;
        }
    }

#if BT_A2DP_AAC_SUPPORTED
    if (want_aac) {
        esp_a2d_mcc_t aac;
        memset(&aac, 0, sizeof(aac));
        aac.type = ESP_A2D_MCT_M24;
        aac.cie.m24_info.drc = ESP_A2D_M24_CIE_DRC_NS;
        aac.cie.m24_info.obj_type = ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC |
                                    ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC;
        aac.cie.m24_info.samp_freq1 = ESP_A2D_M24_CIE_SF1_44K |
                                      ESP_A2D_M24_CIE_SF1_32K;
        aac.cie.m24_info.samp_freq2 = ESP_A2D_M24_CIE_SF2_48K;
        aac.cie.m24_info.ch = ESP_A2D_M24_CIE_CH_1 |
                              ESP_A2D_M24_CIE_CH_2;
        aac.cie.m24_info.vbr = ESP_A2D_M24_CIE_VBR_NS;
        uint32_t br = ENC_AAC_DEFAULT_BITRATE;
        aac.cie.m24_info.br1 = (uint8_t)((br >> 16) & ESP_A2D_M24_CIE_BR1_MSK);
        aac.cie.m24_info.br2 = (uint8_t)((br >> 8) & ESP_A2D_M24_CIE_BR2_MSK);
        aac.cie.m24_info.br3 = (uint8_t)(br & ESP_A2D_M24_CIE_BR3_MSK);
        esp_err_t err = esp_a2d_source_register_stream_endpoint(seid, &aac);
        ESP_LOGI(TAG, "source AAC SEP (seid %u) register: %s (br=%u)",
                 (unsigned)seid, esp_err_to_name(err), (unsigned)br);
        if (err == ESP_OK) {
            seid++;
        }
    }
#endif

    ESP_LOGI(TAG, "A2DP source SEPs registered: %u (pref=%u ldac=%d sbc=%d aac=%d)",
             (unsigned)seid, (unsigned)pref, want_ldac ? 1 : 0,
             want_sbc ? 1 : 0, want_aac ? 1 : 0);
}

void bt_a2dp_encoder_set_link(uint16_t conn_hdl, uint16_t mtu)
{
    taskENTER_CRITICAL(&s_mux);
    s_conn_hdl = conn_hdl;
    s_mtu = (mtu != 0) ? mtu : ENC_DEFAULT_MTU;
    s_gen++;
    if (conn_hdl == 0) {
        memset(&s_info, 0, sizeof(s_info));
    }
    taskEXIT_CRITICAL(&s_mux);
    enc_wake();
}

void bt_a2dp_encoder_note_sink_delay(uint16_t delay_tenth_ms)
{
    s_sink_delay = delay_tenth_ms;
}

uint32_t bt_a2dp_encoder_set_codec(const esp_a2d_mcc_t *mcc)
{
    codec_cfg_t cfg;
    if (mcc == NULL || !enc_parse_mcc(mcc, &cfg)) {
        taskENTER_CRITICAL(&s_mux);
        s_cfg.type = CODEC_NONE;
        s_gen++;
        memset(&s_info, 0, sizeof(s_info));
        taskEXIT_CRITICAL(&s_mux);
        enc_wake();
        ESP_LOGE(TAG, "unsupported A2DP codec type %d", mcc ? (int)mcc->type : -1);
        return 0;
    }

    taskENTER_CRITICAL(&s_mux);
    s_cfg = cfg;
    s_gen++;
    taskEXIT_CRITICAL(&s_mux);
    enc_info_publish_cfg(&cfg);
    enc_wake();

    if (cfg.type == CODEC_AAC) {
        ESP_LOGI(TAG, "A2DP codec: AAC-LC %u Hz %u ch br=%u",
                 (unsigned)cfg.fs, (unsigned)cfg.channels,
                 (unsigned)cfg.aac_bitrate);
    } else if (cfg.type == CODEC_LDAC) {
        ESP_LOGI(TAG, "A2DP codec: LDAC %u Hz 2ch",
                 (unsigned)cfg.fs);
    } else {
        ESP_LOGI(TAG, "A2DP codec: SBC %u Hz %u ch mode=%d bl=%u sb=%u bp=%u",
                 (unsigned)cfg.fs, (unsigned)cfg.channels,
                 (int)cfg.sbc_ch_mode, (unsigned)cfg.sbc_block_len,
                 (unsigned)cfg.sbc_subbands, (unsigned)cfg.sbc_bitpool);
    }
    return cfg.fs;
}

void bt_a2dp_encoder_start(void)
{
    taskENTER_CRITICAL(&s_mux);
    if (!s_run) {
        s_run = true;
        s_gen++;
    }
    taskEXIT_CRITICAL(&s_mux);
    enc_wake();
}

void bt_a2dp_encoder_stop(void)
{
    taskENTER_CRITICAL(&s_mux);
    if (s_run) {
        s_run = false;
        s_gen++;
    }
    taskEXIT_CRITICAL(&s_mux);
    enc_wake();
}

bool bt_a2dp_encoder_get_info(bt_a2dp_codec_info_t *out)
{
    if (out == NULL) {
        return false;
    }
    taskENTER_CRITICAL(&s_mux);
    *out = s_info;
    taskEXIT_CRITICAL(&s_mux);
    return out->type != BT_A2DP_CODEC_NONE;
}