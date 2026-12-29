// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/**
 * @file bt_ldac_cie.h
 * @brief LDAC A2DP 非标准 CIE（8 字节）判定工具
 *
 * LDAC 走 A2DP 的 NON-A2DP 厂商码通路：CIE 前 6 字节固定为
 * `2d 01 00 00 aa 00`（Sony 厂商号 0x012D + 编解码 ID 0x00AA，
 * 小端存放；注意不是 `2d 01 00 00 00 aa`），第 7 字节是采样率掩码
 * （44.1k=0x20 / 48k=0x10，能力集可同时置位），第 8 字节是声道
 * （stereo=0x01）。与 scripts/repo_ldac_transport.h 的协议栈侧判定
 * 保持一致（这里只给应用层编码器/策略使用，不依赖生成目录头文件）。
 */
#define BT_LDAC_CIE_LEN       8
#define BT_LDAC_RATE_44100    0x20
#define BT_LDAC_RATE_48000    0x10
#define BT_LDAC_RATES         (BT_LDAC_RATE_44100 | BT_LDAC_RATE_48000)
#define BT_LDAC_STEREO        0x01

static inline bool bt_ldac_cie_known(const uint8_t *cie)
{
    static const uint8_t id[6] = {0x2d, 0x01, 0x00, 0x00, 0xaa, 0x00};
    return cie != NULL && memcmp(cie, id, sizeof(id)) == 0;
}

/**
 * @brief 校验 LDAC CIE
 * @param cie    8 字节 CIE
 * @param config true=单次协商配置（只能一个采样率 + stereo），
 *               false=对端能力集（采样率可多选、stereo 位存在即可）
 */
static inline bool bt_ldac_cie_valid(const uint8_t *cie, bool config)
{
    if (!bt_ldac_cie_known(cie)) {
        return false;
    }
    if (config) {
        return (cie[6] == BT_LDAC_RATE_44100 || cie[6] == BT_LDAC_RATE_48000) &&
               cie[7] == BT_LDAC_STEREO;
    }
    return (cie[6] & BT_LDAC_RATES) && (cie[7] & BT_LDAC_STEREO);
}