// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-FileCopyrightText: 2026 sAkura-IO
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "core/hardware/audio/eq.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 音频播放 API（I2S 主机 + CS43131 DAC + PCM 播放）
 *
 * 硬件连接：
 *  - GPIO40 = BCK（I2S 位时钟，主机输出）
 *  - GPIO38 = LRCK/WS（帧时钟，主机输出）
 *  - GPIO39 = DIN（数据输出）
 *  - MCLK 由板载 24.576MHz 晶振直接提供（不占用 GPIO）
 *
 * 数据格式：I2S 标准（Philips），32bit slot，双声道；样本为 float32 归一化
 * （±1.0）经 EQ/增益后换算成 int32 左对齐（MSB 对齐，与 CS43131 的 32bit
 * slot 匹配）。解码器直出 float32，24/32bit 源不再被截成 16bit。
 */

/** 采样率枚举（值即 Hz；CS43131 ASP_SPRATE 支持 32k/44.1k/48k/88.2k/96k） */
typedef enum {
    AUDIO_FS_32000 = 32000,
    AUDIO_FS_44100 = 44100,
    AUDIO_FS_48000 = 48000,
    AUDIO_FS_88200 = 88200,   /* 44.1k 家族 Double-Speed */
    AUDIO_FS_96000 = 96000,   /* 48k 家族 Double-Speed */
} audio_fs_t;

/**
 * @brief CS43131 PCM 过采样滤波器档位（0x090000 的 Bit[7:5] 组合）
 *
 * 枚举值是应用层逻辑编号，与 NVS / 设置菜单的排列顺序一致；具体寄存器位
 * 映射由 cs43131 驱动完成。默认 FAST_MIN（陡峭滚降 + 最小相位 + 高通），
 * 与芯片复位值一致。NOS 会关闭数字内插滤波，20kHz 附近会有明显高频滚降。
 */
typedef enum {
    AUDIO_FILTER_FAST_MIN = 0,   /* 陡峭滚降 + 最小相位（默认） */
    AUDIO_FILTER_FAST_LIN,       /* 陡峭滚降 + 线性相位 */
    AUDIO_FILTER_SLOW_MIN,       /* 缓慢滚降 + 最小相位 */
    AUDIO_FILTER_SLOW_LIN,       /* 缓慢滚降 + 线性相位 */
    AUDIO_FILTER_NOS,            /* 无过采样（关闭内插滤波） */
    AUDIO_FILTER_MAX,            /* 档位数量边界，不是合法选项 */
} audio_dac_filter_t;

/**
 * @brief 切换 DAC 过采样滤波器并持久化
 *
 * 运行时切换会先软斜坡静音、等 150ms、写 0x090000 再恢复 PCM 控制寄存器；
 * DAC 尚未上电时只记录档位和配置，下一次 cs43131_init() 上电配置直接写入
 * （不额外等待）。非法枚举返回 ESP_ERR_INVALID_ARG；I2C 错误不写 NVS。
 *
 * @param filter 目标档位（AUDIO_FILTER_FAST_MIN ~ AUDIO_FILTER_NOS）
 * @return ESP_OK 成功（含尚未上电的暂存）；其它为参数或 I2C 错误
 */
esp_err_t audio_set_dac_filter(audio_dac_filter_t filter);

/** @brief 当前生效（或已暂存）的 DAC 过采样滤波器档位 */
audio_dac_filter_t audio_get_dac_filter(void);

/** @brief 过采样滤波器显示名；非法值回退到默认档名称 */
const char *audio_get_dac_filter_name(audio_dac_filter_t filter);

/**
 * @brief 初始化音频子系统（I2S 通道 + CS43131）
 *
 * 前置条件：touch_init() 已完成（I2C_NUM_0 总线已安装）。
 * 默认采样率 48kHz，默认音量 20 档。
 *
 * @return ESP_OK 成功
 */
esp_err_t audio_init(void);

/**
 * @brief 音频子系统是否已成功初始化（2026-11，飞地用）
 *
 * 交互域在开机流程里只调一次 audio_init；飞地（蓝牙接收 / USB 声卡）
 * 是"进入模式时才初始化音频"，用本接口判断是否需要（再）初始化。
 * 失败过的 audio_init 不会置位，可重试。
 */
bool audio_is_initialized(void);

/**
 * @brief 以指定采样率开始 PCM 播放（配置 CS43131 + I2S 时钟 + 取消静音）
 *
 * 用于向 I2S 写入解码器输出的 PCM 流（见 audio_pcm_write）。
 * 调用前无需额外停止动作；会复用采样率切换逻辑并冲刷 DMA 残留。
 *
 * @param fs 采样率（32000 / 44100 / 48000 / 88200 / 96000）
 * @return ESP_OK 成功
 */
esp_err_t audio_pcm_start(audio_fs_t fs);

/**
 * @brief 写入交织的 float32 PCM 样本（[L0,R0,L1,R1,...]，范围 ±1.0），阻塞直到送入 I2S DMA
 *
 * 处理链路：
 *   解码器直出 float32（±1.0）→ [×EQ 预增益 → 最多 10 段 PeakEQ 级联
 *   （eq.h，开启时）] → ×回放增益（audio_set_replay_gain 的 16.16 定点
 *   系数缩放回线性 float）→ Clamp 到 ±1.0 → ×2^31 转 int32 左对齐写入
 *   32bit slot。EQ 关闭（band_count=0）且回放增益为 1.0 时跳过 EQ，
 *   只做 Clamp + ×2^31。
 *   float32 尾数 24bit：24bit 及以下源无损；32bit 整数 PCM 的低 8 位
 *   无法表示（见 HIGH_RES_AUDIO_88K96K.md）。
 *
 * @param samples 交织样本（±1.0）
 * @param frames  帧数（每帧 = 左右各 1 个样本）
 * @return ESP_OK 成功
 */
esp_err_t audio_pcm_write(const float *samples, size_t frames);

/** 默认回放增益：1.0（0dB），16.16 定点 */
#define AUDIO_REPLAY_GAIN_UNITY 65536u

/**
 * @brief 设置回放增益（16.16 定点线性系数，65536 = 1.0 = 0dB）
 *
 * 切歌时由上层（player_controller）按歌曲元数据的 replaygain 调用，
 * 内部换算为 float 线性系数供 audio_pcm_write 使用（EQ 之后、Clamp 之前
 * 相乘）；1.0 且 EQ 关闭时跳过 EQ、只做 Clamp。0 或无效值会被
 * 钳位到默认 1.0。
 *
 * @param gain_q16 线性增益 × 65536（如 -6dB ≈ 0.5012 → 32854）
 */
void audio_set_replay_gain(uint32_t gain_q16);

/**
 * @brief 停止 PCM 播放（先软斜坡静音，再停 I2S）
 *
 * ⚠ 顺序是"静音 → 等 30ms → 停时钟"：反过来会在 DAC 仍在输出电平时抽掉
 *   BCK/LRCK，耳机里会有可闻的"咔哒"声。
 *
 * @return ESP_OK 成功
 */
esp_err_t audio_pcm_stop(void);

/**
 * @brief 取"短写"累计次数（诊断用）
 *
 * `i2s_channel_write` 在通道未运行或等不到 DMA 空间时会只写一部分并返回
 * ESP_OK，剩余数据被丢弃。audio_pcm_write 现在会循环写满并统计这种情形；
 * 正常播放时应保持 0，持续增长说明 I2S 供给/状态异常。
 */
uint32_t audio_pcm_short_writes(void);

/**
 * @brief 优雅关断音频子系统（**关机路径专用**，避免关机爆音）
 *
 * 流程：CS43131 pop-free 掉电序列（软斜坡静音 → 150ms → 关耳放 → 关 ASP
 * → 关晶振 → RESET# 拉低）→ 最后停 I2S 时钟。
 *
 * ⚠ 为什么需要它：S31 关机是 AXP2101 "一刀切"断电，若 DAC/耳放还在工作
 *   状态（带偏置、输出非零），电源轨塌陷会在耳机里炸出一声爆音，关机越快
 *   越明显。
 * ⚠ 必须在**停 I2S 之前**调用（软斜坡静音需要时钟）；本函数内部自己按这个
 *   顺序处理，调用方只需保证没有别的任务还在写 I2S（先 mp3_player_stop 并
 *   等 IDLE）。
 * ⚠ 幂等；audio 未初始化（充电界面拔充电器关机等场景）时为空操作。
 * ⚠ 调用后 DAC 处于复位/掉电态：若随后**没有**真正断电（关机失败），必须
 *   调 audio_recover_after_failed_shutdown() 把音频重新拉起来。
 */
void audio_shutdown(void);

/**
 * @brief 关机失败（PMU 未响应、设备继续运行）后重新拉起音频
 *
 * 重新执行 CS43131 的复位 + 完整配置并恢复原音量；I2S 通道对象仍在，下一次
 * audio_pcm_start() 会重新配置时钟并 enable。未处于关断态时为空操作。
 *
 * @return ESP_OK 成功；其它为 CS43131 重新初始化失败
 */
esp_err_t audio_recover_after_failed_shutdown(void);

/** 音量档位：0 = 静音，1~30 线性映射 35%~85%（人耳有效区间线性化） */
#define AUDIO_VOL_LEVEL_MUTE    0u   /* 静音档：音量寄存器写最小 0xFF */
#define AUDIO_VOL_LEVEL_MIN     1u   /* 最小非静音档（对应 35%） */
#define AUDIO_VOL_LEVEL_MAX     30u  /* 最大用户档（对应 85%） */
#define AUDIO_VOL_LEVEL_DEFAULT 16u  /* 默认档（NVS 无设置时，对应约 59%） */

/* 档位→百分比端点：1 档 = 35%，30 档 = 85%（每档约 1.72 个百分点）；
   ⚠ AUDIO_VOL_PERCENT_MAX 的 "MAX" 指**受限模式**的 30 档端点，不是 DAC 满码；
   解除限制后 31..39 档线性延伸到 39 档 = 100%（DAC 0x00）。 */
#define AUDIO_VOL_PERCENT_MIN   35u
#define AUDIO_VOL_PERCENT_MAX   85u

/* 解除音量限制：DAC 有效档 = 用户档 + 9（1..30 → 10..39）。
   注意 AUDIO_VOL_LEVEL_MAX 仍是 30（用户可见上限），不要改。 */
#define AUDIO_VOL_UNLOCK_OFFSET  9u
#define AUDIO_VOL_DAC_LEVEL_MAX  (AUDIO_VOL_LEVEL_MAX + AUDIO_VOL_UNLOCK_OFFSET) /* 39 */

/**
 * @brief 设置音量档位（映射到 CS43131 音量寄存器）
 *
 * 档位 1~30 线性映射 35%~85%；0 档直接写音量寄存器最小值 0xFF 实现静音
 * （原配置下 <10 已几乎无声，无需走 CS43131 静音控制位）。
 * 解除音量限制开关开启时，内部 DAC 有效档整体 +9（30 档 = DAC 满音量），
 * 但本接口与 UI 仍只接受 0~30 的用户档。
 *
 * @param level 0~30（0 = 静音，越界自动钳位到 30）
 * @return ESP_OK 成功
 */
esp_err_t audio_set_volume_level(uint8_t level);

/** @brief 当前播放采样率 */
audio_fs_t audio_get_fs(void);

/**
 * @brief 切换输出档（移植自 QYOS 的「输出设置」，参数已按 2.0.0 复核一致）
 *
 * 0~2 = 耳机 低阻16Ω / 中阻32Ω / 仅高阻，3 = 线路，4 = 直通。
 *   前四种只改 CS43131 的 Class H 与满幅电压（见 cs43131_out_profile_t）；
 *   「直通」= 线路档 + **数字音量锁 0dB**（QYOS 的「直通锁定 / 固定 0 dB /
 *   最小损失」，给外接耳放/功放用，音量交给外部设备）。
 *
 * ⚠ 播放中切换会有约 35ms 的短暂断续（耳放受控重上电，防爆音），QYOS 同行为。
 * ⚠ DAC 未初始化时只记录档位并返回 ESP_ERR_NOT_FOUND（开机流程就是这么用的：
 *   先按 NVS 设定档位，再由 audio_init 的上电配置写进寄存器）。
 *
 * @param profile 0~4（越界按 3 = 线路处理）
 * @return ESP_OK 成功；ESP_ERR_NOT_FOUND DAC 未就绪（已记录）
 */
esp_err_t audio_set_output_profile(uint8_t profile);

/** @brief 当前音量档位（0~30） */
uint8_t audio_get_volume_level(void);

/* ------------------------------------------------------------------ */
/* 耳机插入检测（CS43131 HPDETECT，2026-12）                            */
/* ------------------------------------------------------------------ */

/**
 * @brief 当前耳机是否插入（采纳"耳机拔出检测"设置）
 *
 * - 设置关闭（默认）：直接返回 true，即**代码层视为耳机始终插入**，
 *   不产生任何 I²C 流量；
 * - 设置开启：读 CS43131 的 0x0D0001（见 cs43131_hp_detect_read）。
 *   DAC 未就绪 / 刚初始化去抖窗口内 / I²C 读失败时按 **true** 处理——
 *   检测不可用不应该导致误暂停。
 *
 * 供设置页「播放设置」的状态条目（约 1s 刷新一次）与
 * audio_has_valid_audio_output() 使用。
 */
bool audio_hp_is_plugged(void);

/**
 * @brief 当前是否存在有效的音频输出（耳机拔出检测的语义封装）
 *
 * 返回 true 的条件（任一成立）：
 *   - 「耳机拔出检测」设置关闭（视为耳机始终插入）；
 *   - 音频输出已切到蓝牙（A2DP，耳机拔不拔都不影响）；
 *   - 耳机已插入。
 *
 * 只有"设置开启 + 未走蓝牙 + 耳机已拔出"时返回 false。
 * player_controller 用它实现：开机未插耳机不自动播放；播放中约 5s 采样一次，
 * **只在 有效→无效 的边沿暂停一次**（拔掉耳机只停一次，之后手动再播放不会
 * 被反复暂停；蓝牙播放中拔耳机不暂停；断开蓝牙导致失效则暂停）。
 */
bool audio_has_valid_audio_output(void);

/* ------------------------------------------------------------------ */
/* 蓝牙输出（2026-11，经典蓝牙 A2DP）                                    */
/* ------------------------------------------------------------------ */

/**
 * @brief 用户音量档 → DAC 有效档（纯函数，不读写硬件/配置）
 *
 * unlock=false：原样返回（0~30）。
 * unlock=true ：0 仍为 0；1~30 → 10~39（+9，钳到 AUDIO_VOL_DAC_LEVEL_MAX）。
 */
uint8_t audio_volume_effective_level(uint8_t level, bool unlock);

/**
 * @brief DAC 有效档 → 百分比（1 档 = 35%，30 档 = 85%，39 档 = 100%）
 *
 * 输入是 DAC 有效档（不是用户档）：受限模式 1..30，解锁模式 10..39。
 * 1..30 的输出与旧实现逐值一致；31..39 为线性延伸；>39 钳到 100%。
 * ⚠ 只有 DAC 路径调用；蓝牙绝对音量用 bt_service.c 的独立 1..127 映射。
 */
uint8_t audio_volume_level_to_percent(uint8_t level);

/**
 * @brief 进入"蓝牙设备配置优先"模式（连接成功时由 bt_service 调用）
 *
 * 连接期间：音量取该设备记忆的档位、EQ 用该设备的预设（**优先于配置槽位**），
 * 且不写 config_store（避免把设备音量污染到全局配置）。
 *
 * @param volume 设备记忆的音量档位（0~30）
 * @param eq     设备 EQ 预设（NULL 或 band_count=0 = 无 EQ）
 */
void audio_bt_profile_enter(uint8_t volume, const eq_preset_t *eq);

/** @brief 退出设备配置优先模式（断开时调用）：恢复配置槽位的音量与 EQ */
void audio_bt_profile_leave(void);

/** @brief 当前是否处于蓝牙设备配置优先模式 */
bool audio_bt_profile_active(void);

/**
 * @brief 把音频输出切到蓝牙（连接成功 / A2DP 就绪）
 *
 * 动作：静音 DAC、停 I2S、启动蓝牙重采样缓冲、把 EQ 系数切到蓝牙输出
 * 采样率、按"绝对音量/软件音量"重新应用当前音量。正在播放时会自动请求
 * A2DP 起流（由 bt_service 处理）。
 *
 * @param out_fs 蓝牙输出采样率（48000 / 44100）
 */
void audio_bt_output_enable(uint32_t out_fs);

/** @brief 把音频输出切回 DAC（断开 / 关闭蓝牙）：重新配置 I2S + CS43131 */
void audio_bt_output_disable(void);

/** @brief A2DP 协商出的采样率变化（耳机只支持 44.1k 时） */
void audio_bt_set_out_fs(uint32_t out_fs);

/** @brief 绝对音量能力变化后重新应用音量（软件增益 ↔ 绝对音量切换） */
void audio_bt_refresh_volume(void);

/**
 * @brief 耳机侧改了音量（AVRCP 音量变化通知）：同步本机档位但不回发命令
 *
 * @param level 0~30
 */
void audio_volume_from_remote(uint8_t level);

#ifdef __cplusplus
}
#endif
