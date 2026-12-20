// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/hardware/audio/sound_preset.h"

#include "core/storage/config_store.h"

#include "esp_log.h"

static const char *TAG = "sound_preset";

/* ------------------------------------------------------------------ */
/* 内置方案参数表（QYOS fw 1.6.4 的 12 段参数均衡压缩到 10 段峰值）        */
/*                                                                     */
/* 每段 = { 中心频率 Hz, fQ 的倒数, 增益 dB }，与 .eq 文件同一套语义。     */
/* 原表数值见 ideas_and_exps/QYOS_AUDIO_PORT.md 的对照表。                */
/* preamp 取「最大提升量」的反向补偿（-max_gain_db），留 0.5dB 余量防削波。*/
/* ------------------------------------------------------------------ */

/* 0 原声直出：band_count = 0 = 直通（QYOS 预设 0 走的是"清零全部参数"分支） */
static const eq_preset_t PRESET_FLAT = {
    .band_count = 0,
    .preamp     = 1.0f,
};

/* 1 润泽人声（QYOS preset 1）：
   原表 18Hz 高通丢弃；40Hz 低架 → 40Hz 峰值；12kHz 高架 → 12kHz 峰值；
   丢弃原表 1600Hz +0.2dB 一段。 */
static const eq_preset_t PRESET_VOCAL = {
    .band_count = 10,
    .preamp     = 0.63f,          /* -4.0dB（最大提升在 62Hz）再留 0.5dB 余量 */
    .bands = {
        {   40.0f, 1.43f,  2.2f },   /* 40Hz 低架近似（Q0.5 → Q0.7） */
        {   62.0f, 1.54f,  4.0f },   /* 人声胸腔共鸣 */
        {  120.0f, 1.11f,  0.4f },
        {  250.0f, 1.18f, -0.3f },   /* 去掉一点浑浊 */
        {  800.0f, 1.00f, -0.5f },
        { 2600.0f, 1.11f,  0.8f },   /* 咬字清晰度 */
        { 3500.0f, 0.83f, -1.8f },   /* 压制齿音前段 */
        { 5600.0f, 1.25f,  0.3f },
        { 8000.0f, 1.43f,  0.6f },   /* 空气感 */
        {12000.0f, 1.43f, -3.4f },   /* 12kHz 高架近似：收掉刺耳的高频 */
    },
};

/* 2 古典交响（QYOS preset 2）：
   原表 18Hz 高通丢弃；10.5k/16k 两条高架都用峰值近似；丢弃原表 330Hz
   +1.6dB 一段（180Hz 与 600Hz 已覆盖该频段）。 */
static const eq_preset_t PRESET_CLASSICAL = {
    .band_count = 10,
    .preamp     = 0.69f,          /* -3.2dB（最大提升在 100Hz）再留 0.5dB 余量 */
    .bands = {
        {  100.0f, 1.82f,  3.2f },   /* 低音声部厚度 */
        {  180.0f, 1.18f,  2.2f },
        {  600.0f, 1.25f,  1.0f },
        { 1200.0f, 1.54f,  1.4f },   /* 中频饱满 */
        { 2600.0f, 1.11f,  0.8f },
        { 3500.0f, 0.83f, -1.8f },
        { 5600.0f, 1.25f,  1.5f },   /* 弦乐泛音 */
        { 7200.0f, 0.91f, -1.0f },
        {10500.0f, 1.43f, -0.8f },   /* 10.5k 高架近似 */
        {16000.0f, 1.43f, -1.0f },   /* 16k 高架近似：厅堂不刺耳 */
    },
};

static const struct {
    const char        *name;
    const eq_preset_t *preset;
} PRESETS[SOUND_PRESET_COUNT] = {
    { "原声直出", &PRESET_FLAT },
    { "润泽人声", &PRESET_VOCAL },
    { "古典交响", &PRESET_CLASSICAL },
};

const char *sound_preset_name(uint8_t idx)
{
    return (idx < SOUND_PRESET_COUNT) ? PRESETS[idx].name : NULL;
}

esp_err_t sound_preset_apply(uint8_t idx)
{
    if (idx >= SOUND_PRESET_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    /* 「原声直出」的 band_count = 0，eq_apply 内部按直通处理 */
    eq_apply(PRESETS[idx].preset);
    /* 内置方案与 .eq 文件互斥：清掉 .eq 选择，避免下次开机两份参数打架 */
    config_store_set_eq(NULL, NULL);
    config_store_set_sound_preset(idx);
    ESP_LOGI(TAG, "sound preset -> %s (bands=%u)", PRESETS[idx].name,
             (unsigned)PRESETS[idx].preset->band_count);
    return ESP_OK;
}

void sound_preset_restore(void)
{
    const uint8_t idx = config_store_get_sound_preset();
    if (idx == SOUND_PRESET_NONE) {
        return;   /* 没选内置方案：EQ 由 .eq 预设或"无 EQ"决定 */
    }
    if (idx >= SOUND_PRESET_COUNT) {
        ESP_LOGW(TAG, "invalid stored preset %u, ignored", (unsigned)idx);
        return;
    }
    eq_apply(PRESETS[idx].preset);
    ESP_LOGI(TAG, "sound preset restored: %s", PRESETS[idx].name);
}
