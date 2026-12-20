// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/hardware/audio/bt_a2dp_encoder.h"

#include <string.h>

#include "core/hardware/audio/bt_audio.h"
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

#if defined(CONFIG_BT_A2DP_CODEC_AAC_ENABLED) && CONFIG_AUDIO_ENCODER_AAC_SUPPORT
#include "esp_aac_enc.h"
#define BT_A2DP_AAC_SUPPORTED 1
#else
#define BT_A2DP_AAC_SUPPORTED 0
#endif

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
/* 单包预留：SBC 帧计数头 1 字节 + RTP/余量；AAC 需要 LATM 头 20 字节 */
#define ENC_MTU_RESERVE         20

/* A2DP 包内帧计数字段只有 4bit，最多 15 帧 */
#define ENC_MAX_FRAMES_PER_PKT  15

/* AAC-LC 默认码率：192kbps 立体声在 44.1k/48k 下每帧约 557/512 字节，
   加上 LATM 头仍在常见 652 字节 MTU 内；256k 会超过多数耳机的 MTU。 */
#define ENC_AAC_DEFAULT_BITRATE 192000u

/* 统计日志周期 */
#define ENC_LOG_US              (2 * 1000 * 1000)

/* ------------------------------------------------------------------ */
/* 类型与状态                                                           */
/* ------------------------------------------------------------------ */

typedef enum {
    CODEC_NONE = 0,
    CODEC_SBC,
    CODEC_AAC,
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
    esp_audio_enc_handle_t enc;
    codec_type_t    type;
    uint32_t        gen;
    uint32_t        fs;
    uint8_t         channels;
    uint32_t        in_sz;
    uint32_t        out_sz;
    uint32_t        frame_samples;
    uint32_t        max_payload;
    uint8_t         frames_cap;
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

/* AAC-LC 码率允许范围（与 esp_aac_enc.h 的注释一致）；返回夹取后的值 */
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
    if (c->enc != NULL) {
        esp_audio_enc_close(c->enc);
        c->enc = NULL;
    }
    enc_free(c->pcm_acc);
    enc_free(c->out_buf);
    memset(c, 0, sizeof(*c));
}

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

    esp_audio_enc_config_t enc_cfg;
    memset(&enc_cfg, 0, sizeof(enc_cfg));

    esp_sbc_enc_config_t sbc;
    memset(&sbc, 0, sizeof(sbc));
#if BT_A2DP_AAC_SUPPORTED
    esp_aac_enc_config_t aac;
    memset(&aac, 0, sizeof(aac));
#endif

    uint32_t frame_samples = 0;
    uint32_t reserve = ENC_MTU_RESERVE;

    if (cfg->type == CODEC_SBC) {
        sbc.sbc_mode = ESP_SBC_MODE_STD;
        sbc.allocation_method = cfg->sbc_alloc;
        sbc.ch_mode = cfg->sbc_ch_mode;
        sbc.sample_rate = cfg->fs;
        sbc.bits_per_sample = 16;
        sbc.bitpool = cfg->sbc_bitpool;
        sbc.block_length = cfg->sbc_block_len;
        sbc.sub_bands_num = cfg->sbc_subbands;
        enc_cfg.type = ESP_AUDIO_TYPE_SBC;
        enc_cfg.cfg = &sbc;
        enc_cfg.cfg_sz = sizeof(sbc);
        frame_samples = (uint32_t)cfg->sbc_block_len * cfg->sbc_subbands;
    } else if (cfg->type == CODEC_AAC) {
#if BT_A2DP_AAC_SUPPORTED
        uint32_t br = enc_aac_clamp_bitrate(cfg->fs, cfg->channels, cfg->aac_bitrate);
        /* 如果 MTU 较小，按"单帧 + 10% 余量"再压低码率 */
        uint32_t cch = (cfg->channels == 2) ? 2u : 1u;
        if (c->mtu > reserve) {
            uint32_t payload = (uint32_t)c->mtu - reserve;
            uint32_t max_br = payload * 8u * cfg->fs / 1024u;
            max_br = max_br * 9u / 10u;
            if (max_br < br) {
                br = enc_aac_clamp_bitrate(cfg->fs, cfg->channels, max_br);
            }
        }
        aac.sample_rate = cfg->fs;
        aac.channel = cch;
        aac.bits_per_sample = 16;
        aac.bitrate = (int)br;
        aac.adts_used = false;      /* 输出裸 AAC 帧，由协议栈加 LATM 头 */
        enc_cfg.type = ESP_AUDIO_TYPE_AAC;
        enc_cfg.cfg = &aac;
        enc_cfg.cfg_sz = sizeof(aac);
        frame_samples = 1024;
#else
        ESP_LOGE(TAG, "AAC codec requested but encoder support is disabled");
        return false;
#endif
    } else {
        return false;
    }

    esp_audio_err_t err = esp_audio_enc_open(&enc_cfg, &c->enc);
    if (err != ESP_AUDIO_ERR_OK || c->enc == NULL) {
        ESP_LOGE(TAG, "encoder open failed: %d (type=%d, %u Hz, ch=%u)",
                 (int)err, (int)cfg->type, (unsigned)cfg->fs,
                 (unsigned)cfg->channels);
        enc_ctx_close(c);
        return false;
    }

    int in_sz = 0;
    int out_sz = 0;
    /* ⚠ 必须用通用的 esp_audio_enc_get_frame_size()：专用 API 与通用句柄
       不配对，2.6.2 上曾返回 0/垃圾值（历史 bt_sbc_encoder.c 的教训）。 */
    if (esp_audio_enc_get_frame_size(c->enc, &in_sz, &out_sz) != ESP_AUDIO_ERR_OK ||
        in_sz <= 0 || out_sz <= 0) {
        if (cfg->type == CODEC_SBC) {
            uint32_t ch = (uint32_t)cfg->channels;
            uint32_t joint = (cfg->sbc_ch_mode == ESP_SBC_CH_MODE_JOINT_STEREO)
                                 ? cfg->sbc_subbands : 0u;
            in_sz = (int)(frame_samples * ch * 2u);
            out_sz = (int)(4u + (4u * cfg->sbc_subbands * ch) / 8u +
                           (joint + (uint32_t)cfg->sbc_block_len * cfg->sbc_bitpool) / 8u + 4u);
        } else {
            in_sz = (int)(1024u * cfg->channels * 2u);
            out_sz = in_sz * 2;
        }
        ESP_LOGW(TAG, "frame size API invalid, use computed %d/%d", in_sz, out_sz);
    }
    if (in_sz <= 0 || out_sz <= 0) {
        ESP_LOGE(TAG, "encoder frame size invalid (%d/%d)", in_sz, out_sz);
        enc_ctx_close(c);
        return false;
    }

    if (c->mtu <= reserve) {
        c->mtu = ENC_DEFAULT_MTU;
    }
    c->max_payload = (uint32_t)c->mtu - reserve;
    uint32_t frames_cap = c->max_payload / (uint32_t)out_sz;
    if (frames_cap < 1) {
        frames_cap = 1;
    }
    if (frames_cap > ENC_MAX_FRAMES_PER_PKT) {
        frames_cap = ENC_MAX_FRAMES_PER_PKT;
    }
    /* AAC 的 A2DP 载荷是"一个 LATM AudioMuxElement 包一个裸 AAC 帧"：
       IDF btc_a2d_src_audio_data_send() 按整个 data_len 生成一次 LATM 头，
       如果这里把多帧拼进同一个包，LATM 头会把多帧误认为一帧，接收端解码
       会出错（表现为杂音/卡顿/断流）。因此 AAC 固定一帧一包。 */
    if (cfg->type == CODEC_AAC) {
        frames_cap = 1;
    }
    c->frames_cap = (uint8_t)frames_cap;
    c->in_sz = (uint32_t)in_sz;
    c->out_sz = (uint32_t)out_sz;
    c->frame_samples = (uint32_t)in_sz / ((uint32_t)cfg->channels * 2u);
    c->acc_cap = c->in_sz + ENC_CHUNK_BYTES + 4u;
    c->pcm_acc = enc_alloc(c->acc_cap);
    c->out_buf = enc_alloc((size_t)c->out_sz);
    if (c->pcm_acc == NULL || c->out_buf == NULL) {
        ESP_LOGE(TAG, "alloc encoder buffers failed (%u/%u)",
                 (unsigned)c->acc_cap, (unsigned)c->out_sz);
        enc_ctx_close(c);
        return false;
    }

    if (cfg->type == CODEC_AAC) {
        ESP_LOGI(TAG, "encoder ready: AAC-LC %u Hz %u ch, bitrate %u, frame %u smp %u/%u, "
                      "%u frames/pkt (mtu %u)",
                 (unsigned)c->fs, (unsigned)cfg->channels,
                 (unsigned)aac.bitrate, (unsigned)c->frame_samples,
                 (unsigned)c->in_sz, (unsigned)c->out_sz,
                 (unsigned)c->frames_cap, (unsigned)c->mtu);
    } else {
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
                            uint32_t len, uint32_t samples)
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
    c->pending->number_frame++;
    c->timestamp += samples;

    if (c->pending->number_frame >= c->frames_cap) {
        enc_send_pending(c);
    }
}

/* AAC 编码器若意外带上 ADTS 头，剥掉后再交给协议栈（协议栈补 LATM 头） */
static uint32_t enc_aac_strip_adts(const uint8_t *in, uint32_t len,
                                   const uint8_t **out)
{
    if (len >= 7 && in[0] == 0xFF && (in[1] & 0xF6) == 0xF0) {
        uint32_t hdr = (in[1] & 0x01) ? 7u : 9u;
        if (hdr < len) {
            *out = in + hdr;
            return len - hdr;
        }
    }
    *out = in;
    return len;
}

static void enc_encode_one(enc_ctx_t *c)
{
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
    esp_audio_err_t err = esp_audio_enc_process(c->enc, &in, &out);
    if (err != ESP_AUDIO_ERR_OK) {
        c->enc_errs++;
        if (c->enc_errs == 1 || (c->enc_errs % 100u) == 0) {
            ESP_LOGW(TAG, "encode failed: %d (errs=%u)", (int)err,
                     (unsigned)c->enc_errs);
        }
        return;
    }
    if (out.encoded_bytes == 0) {
        return;
    }

    const uint8_t *data = c->out_buf;
    uint32_t len = out.encoded_bytes;
    if (c->type == CODEC_AAC) {
        len = enc_aac_strip_adts(c->out_buf, len, &data);
    }
    if (len > c->max_payload) {
        c->drop_pkts++;
        return;
    }
    enc_queue_frame(c, data, len, c->frame_samples);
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
            if (ctx.enc != NULL) {
                enc_ctx_close(&ctx);
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }
        if (ctx.enc == NULL || ctx.gen != gen ||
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
            ESP_LOGI(TAG, "pkt sent=%u drop=%u err=%u under=%u ring=%u%% "
                          "delay=%u.%ums",
                     (unsigned)ctx.sent_pkts, (unsigned)ctx.drop_pkts,
                     (unsigned)ctx.enc_errs, (unsigned)ctx.under_chunks,
                     enc_ring_pct(), (unsigned)(s_sink_delay / 10),
                     (unsigned)(s_sink_delay % 10));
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
    s_cfg.fs = 44100;
    s_cfg.channels = 2;
    s_gen = 0;
    s_conn_hdl = 0;
    s_mtu = ENC_DEFAULT_MTU;
    s_run = false;

    esp_audio_err_t r = esp_sbc_enc_register();
    if (r == ESP_AUDIO_ERR_OK || r == ESP_AUDIO_ERR_ALREADY_EXIST) {
        s_sbc_ok = true;
    } else {
        ESP_LOGE(TAG, "SBC encoder register failed: %d", (int)r);
    }

#if BT_A2DP_AAC_SUPPORTED
    r = esp_aac_enc_register();
    if (r == ESP_AUDIO_ERR_OK || r == ESP_AUDIO_ERR_ALREADY_EXIST) {
        s_aac_ok = true;
    } else {
        ESP_LOGW(TAG, "AAC encoder register failed: %d", (int)r);
    }
#endif

    if (task_create_psram_stack(enc_task, "bt_a2dp_enc", ENC_TASK_STACK,
                                NULL, ENC_TASK_PRIO, &s_task,
                                ENC_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "create encoder task failed");
    } else {
        ESP_LOGI(TAG, "encoder task ready (SBC=%d AAC=%d)",
                 s_sbc_ok ? 1 : 0, s_aac_ok ? 1 : 0);
    }
}

void bt_a2dp_encoder_register_seps(void)
{
    if (s_sbc_ok) {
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
        esp_err_t err = esp_a2d_source_register_stream_endpoint(0, &mcc);
        ESP_LOGI(TAG, "source SBC SEP (seid 0) register: %s",
                 esp_err_to_name(err));
    }

#if BT_A2DP_AAC_SUPPORTED
    if (s_aac_ok) {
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
        esp_err_t err = esp_a2d_source_register_stream_endpoint(1, &aac);
        ESP_LOGI(TAG, "source AAC SEP (seid 1) register: %s (br=%u)",
                 esp_err_to_name(err), (unsigned)br);
    }
#endif
}

void bt_a2dp_encoder_set_link(uint16_t conn_hdl, uint16_t mtu)
{
    taskENTER_CRITICAL(&s_mux);
    s_conn_hdl = conn_hdl;
    s_mtu = (mtu != 0) ? mtu : ENC_DEFAULT_MTU;
    s_gen++;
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
        taskEXIT_CRITICAL(&s_mux);
        enc_wake();
        ESP_LOGE(TAG, "unsupported A2DP codec type %d", mcc ? (int)mcc->type : -1);
        return 0;
    }

    taskENTER_CRITICAL(&s_mux);
    s_cfg = cfg;
    s_gen++;
    taskEXIT_CRITICAL(&s_mux);
    enc_wake();

    if (cfg.type == CODEC_AAC) {
        ESP_LOGI(TAG, "A2DP codec: AAC-LC %u Hz %u ch br=%u",
                 (unsigned)cfg.fs, (unsigned)cfg.channels,
                 (unsigned)cfg.aac_bitrate);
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
