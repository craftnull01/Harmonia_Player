// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_a2dp_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file bt_a2dp_encoder.h
 * @brief A2DP Source 应用层编码器（external codec，SBC + AAC-LC）
 *
 * 方案参考 ESP32-A2DP 的 managed encoder：
 *   - SEP 由应用注册（SBC 32/44.1/48k，AAC-LC 32/44.1/48k）；
 *     SBC 只声明 stereo/mono，避免个别廉价音箱的 joint stereo 解码兼容问题；
 *   - 常驻编码任务按媒体时钟从 bt_audio ring 取 PCM，逐帧编码后经
 *     esp_a2d_source_audio_data_send() 发出；
 *   - 协议栈只负责 AVDTP/L2CAP 以及写 SBC/LATM 头，不做编码。
 *
 * 与历史 bt_sbc_encoder（已删除）的差别：不再使用 PCM 欠账 + 漂移 trim + 自愈状态机，
 * 改为 ESP32-A2DP 的媒体时钟（提前量 lead / 最大落后 lag）与在途包重试；
 * 队列满时仍会 poke BTA 的 call-in 接口，避免 external codec 下发送队列
 * 无人排空的死锁（见 A2DP_SINK_CRACKLE.md §10）。
 */

/** @brief 初始化：注册 SBC/AAC 编码器并创建常驻编码任务（只调用一次） */
void bt_a2dp_encoder_init(void);

/** @brief 注册 A2DP Source 的流端点（profile init 之后、连接建立之前调用） */
void bt_a2dp_encoder_register_seps(void);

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

/** @brief 是否正在编码 */

#ifdef __cplusplus
}
#endif
