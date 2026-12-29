// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_a2dp_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file bt_a2dp_encoder.h
 * @brief A2DP Source 应用层编码器（external codec，SBC + AAC-LC + LDAC）
 *
 * 方案参考 ESP32-A2DP / sendspin-bt-bridge 的 managed encoder：
 *   - SEP 由应用注册：LDAC（44.1/48k stereo，seid 0）、SBC（seid 1）、
 *     AAC-LC（seid 2）；偏好为「自动」时按此顺序协商（LDAC 最优先，
 *     SBC 兼容性兜底，只支持 AAC 的耳机回退到 AAC）；
 *   - SBC 用 esp_audio_codec 的 esp_sbc_enc_*，AAC-LC 用本地 fdk-aac
 *     （按 MTU 限制峰值码率，保证每帧装进一个媒体包，不再丢超长帧），
 *     LDAC 用本地 libldac（固定 44.1k/48k、16bit stereo）；
 *   - 常驻编码任务按媒体时钟从 bt_audio ring 取 PCM，逐帧编码后经
 *     esp_a2d_source_audio_data_send() 发出；
 *   - 协议栈只负责 AVDTP/L2CAP 以及写媒体包头，不做编码。
 *
 * 与历史 bt_sbc_encoder（已删除）的差别：不再使用 PCM 欠账 + 漂移 trim + 自愈状态机，
 * 改为 ESP32-A2DP 的媒体时钟（提前量 lead / 最大落后 lag）与在途包重试；
 * 队列满时仍会 poke BTA 的 call-in 接口，避免 external codec 下发送队列
 * 无人排空的死锁（见 A2DP_SINK_CRACKLE.md §10）。
 */

/** 当前编码器状态（UI 显示 / 诊断用；type 取值见下） */
enum {
    BT_A2DP_CODEC_NONE = 0,
    BT_A2DP_CODEC_SBC  = 1,
    BT_A2DP_CODEC_AAC  = 2,
    BT_A2DP_CODEC_LDAC = 3,
};

typedef struct {
    uint8_t  type;          /* BT_A2DP_CODEC_* */
    uint8_t  channels;      /* 1 / 2 */
    uint8_t  ldac_eqmid;    /* libldac EQMID（仅 LDAC；0=HQ 1=SQ 2=MQ） */
    uint16_t mtu;           /* 当前链路的 A2DP 媒体 MTU */
    uint32_t fs;            /* 输出采样率 Hz */
    uint32_t bitrate;       /* 目标/实际码率 bps（SBC 为估算值，未知为 0） */
} bt_a2dp_codec_info_t;

/** @brief 初始化：注册 SBC 编码器并创建常驻编码任务（只调用一次） */
void bt_a2dp_encoder_init(void);

/** @brief 注册 A2DP Source 的流端点（profile init 之后、连接建立之前调用） */
void bt_a2dp_encoder_register_seps(void);

/**
 * @brief 设置编码偏好（BT_CODEC_PREF_AUTO / LDAC / AAC / SBC，见 bt_store.h）
 *
 * 只影响下一次 bt_a2dp_encoder_register_seps()（即重启蓝牙后生效）；
 * 运行中的编码上下文不受影响（调用方负责重启协议栈/重连）。
 */
void bt_a2dp_encoder_set_pref(uint8_t pref);

/** @brief 当前编码偏好（BT_CODEC_PREF_*） */
uint8_t bt_a2dp_encoder_get_pref(void);

/**
 * @brief 设置 LDAC 音质档位（BT_LDAC_QUALITY_HQ/SQ/MQ，见 bt_store.h）
 *
 * 若当前正在跑 LDAC 上下文，会 bump 代次让编码任务按新档位重建编码器。
 */
void bt_a2dp_encoder_set_ldac_quality(uint8_t quality);

/** @brief 记录当前 A2DP 链路（连接/断开时调用；mtu=0 表示断开） */
void bt_a2dp_encoder_set_link(uint16_t conn_hdl, uint16_t mtu);

/** @brief 记录耳机上报的缓冲延迟（1/10ms，仅日志观察用） */
void bt_a2dp_encoder_note_sink_delay(uint16_t delay_tenth_ms);

/**
 * @brief 设置协商后的 codec 配置（ESP_A2D_AUDIO_CFG_EVT 到达时调用）
 *
 * @return 协商后的采样率；0 表示 codec 不受支持（调用方应标记不支持）
 */
uint32_t bt_a2dp_encoder_set_codec(const esp_a2d_mcc_t *mcc);

/** @brief 开始编码/发包（A2DP 流 STARTED；幂等） */
void bt_a2dp_encoder_start(void);

/** @brief 停止编码/发包（SUSPENDED / 断开；幂等） */
void bt_a2dp_encoder_stop(void);

/**
 * @brief 读取当前实际编码器状态（线程安全；未就绪返回 false）
 *
 * UI 每 500ms 轮询用：type/bitrate/fs 在编码器打开后才有值；
 * 断开或停止编码后 type 归 0。
 */
bool bt_a2dp_encoder_get_info(bt_a2dp_codec_info_t *out);

#ifdef __cplusplus
}
#endif