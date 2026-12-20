// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief CS43131 DAC 驱动（I2C 控制 + 复位，依据官方数据手册 DS1155 编写）
 *
 * 硬件连接（FakePodNano）：
 *  - I2C 总线与触摸共用 I2C_NUM_0（SCL=GPIO2, SDA=GPIO3），实测设备地址 0x30
 *  - RESET# 经 3.3V→1.8V 电平转换接 GPIO41（低有效复位）
 *  - XTI/XTO 接 24.576MHz 无源晶振，直接作为内部 MCLK（Direct XTAL 模式）
 *  - ASP 为从机（Slave），BCK/LRCK/DIN 由 ESP32 I2S 主机提供
 *
 * 时钟策略（数据手册 7.1.7）：除 384kHz 主模式外，内部 MCLK 既可为 22.5792MHz
 * 也可为 24.576MHz，因此全程固定使用 24.576MHz 直通（MCLK_SRC_SEL=00, MCLK_INT=0），
 * 切换采样率只改 ASP 采样率寄存器，完全不触碰 PLL 与 MCLK 源，
 * 从根本上避免 MCLK 源切换导致的芯片失响应（卡死）。
 */

/* 电源控制寄存器（0x020000）各电源域 PDN 位（置 1 = 掉电）。
   仅 XTAL/ASP/HP 参与上电配置（cs43131_apply_full_config），其余域
   （XSP/DSDIF/PLL/CLKOUT）默认掉电且本项目不使用。 */
#define CS43131_PWR_ASP    (1U << 6)
#define CS43131_PWR_HP     (1U << 4)
#define CS43131_PWR_XTAL   (1U << 3)

/**
 * @brief 初始化 CS43131（复位 → 晶振 → 直通 MCLK → ASP → HP → PCM 路径）
 *
 * 前置条件：I2C_NUM_0 总线已由 touch_init() 安装。
 * 默认按 48kHz 采样率配置，音量 0dB。
 *
 * @return ESP_OK 成功；ESP_ERR_NOT_FOUND 未找到设备；其它为 I2C 错误
 */
esp_err_t cs43131_init(void);

/**
 * @brief 设置 ASP 采样率（仅写 0x01000B，不切换 MCLK）
 *
 * @param sample_rate 32000 / 44100 / 48000 / 88200 / 96000（88.2/96k 为 Double-Speed 模式）
 * @return ESP_OK 成功
 */
esp_err_t cs43131_set_sample_rate(uint32_t sample_rate);

/**
 * @brief 设置 PCM 数字音量（双通道）
 *
 * @param vol 0x00 = 0dB（最大），0xFF = 数字静音
 * @return ESP_OK 成功
 */
esp_err_t cs43131_set_volume(uint8_t vol);

/**
 * @brief 设置 PCM 静音
 *
 * @param mute true = 静音，false = 取消静音
 * @return ESP_OK 成功
 */
esp_err_t cs43131_set_mute(bool mute);

/**
 * @brief PCM 内插滤波器档位（0x090000，数据手册 7.5.2）
 *
 * 五种组合：快速/慢速滚降 × 最小相位/线性相位，再加 NOS（关闭内插滤波）。
 * 默认 FAST_LL = 0x02，等于芯片复位默认值（老用户升级后音色不变）。
 * 详见 ideas_and_exps/CS43131_FILTER_OPTIONS.md。
 */
typedef enum {
    CS43131_FILTER_FAST_LL = 0x02,   /* 快速滚降 + 最小相位（默认/现状） */
    CS43131_FILTER_FAST_PC = 0x42,   /* 快速滚降 + 线性相位 */
    CS43131_FILTER_SLOW_LL = 0x82,   /* 慢速滚降 + 最小相位 */
    CS43131_FILTER_SLOW_PC = 0xC2,   /* 慢速滚降 + 线性相位 */
    CS43131_FILTER_NOS     = 0x22,   /* 无过采样 NOS（实验性：20kHz 约 -3.2dB） */
} cs43131_filter_t;

/**
 * @brief 设置 PCM 过采样滤波器（运行时切换，内部含静音保护）
 *
 * 按手册 §5.2 / §5.9.1 统一走显式静音路径：
 *   软斜坡静音 → 等 150ms → 写 0x090000 → 恢复 0x090003 的软斜坡/静音位。
 * 因此**播放中也可以切换**（约 150ms 无声），不会产生爆音；暂停/停止时
 * 切换会保留原来的静音状态，不会把 DAC 悄悄取消静音。
 *
 * ⚠ DAC 未初始化（!s_ready）时只记录档位、不访问 I2C，返回
 *   ESP_ERR_NOT_FOUND；audio_init 在 cs43131_init 之前就是走这条路径，
 *   随后上电配置会用该档位写 0x090000。
 * ⚠ 切换期间（约 150ms）不要让别的任务并发改 0x090003（暂停/切歌路径），
 *   本函数用 static 标志拒绝重入。
 *
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 非法档位；
 *         ESP_ERR_NOT_FOUND DAC 未就绪（已记录）；其它为 I2C 错误
 */
esp_err_t cs43131_set_pcm_filter(cs43131_filter_t f);

/** @brief 当前记录/生效的 PCM 过采样滤波器档位 */

/**
 * @brief 输出档（耳机增益 / 线路输出），移植自 QYOS 固件的「输出设置」
 *
 * 硬件只认两个寄存器，四种组合正好覆盖 QYOS 的三档耳机增益 + 线路输出：
 *   - 0x0B0000 HV_MODE：0x1C = 关闭 Class H 高压，0x1E = 使能（自适应功率）
 *   - 0x080000 HP_OUT_CTL1 的 OUT_FS 位：00 = 0.5Vrms，01 = 1.0Vrms，
 *     11（0x30）= 1.73Vrms 满幅（QYOS 2.0.0 文案亦标 1.73V）
 *
 * ⚠ 「仅高阻」与「线路」在寄存器上完全相同（QYOS 也是同一组值），差别只在
 *   软件语义（线路档会给外部设备用满幅输出）。「直通」（数字音量锁 0 dB）
 *   不在这层实现，见 audio_set_output_profile()。
 */
typedef enum {
    CS43131_OUT_HP_LOW_Z  = 0,  /* 低阻：0x00 → 0.5Vrms，Class H 关 */
    CS43131_OUT_HP_MID_Z  = 1,  /* 中阻：0x10 → 1.0Vrms，Class H 关 */
    CS43131_OUT_HP_HIGH_Z = 2,  /* 仅高阻：0x30 → 满幅 + Class H 开 */
    CS43131_OUT_LINE      = 3,  /* 线路：0x30 → 满幅 + Class H 开 */
} cs43131_out_profile_t;

/**
 * @brief 切换输出档（会先关断耳放、改档、再按 pop-free 时序上电）
 *
 * 直接改 0x080000 的满幅电压会在耳机里产生爆音，所以按 QYOS 的做法做一次
 * 受控的重上电：pop-free 掉电设置 → 关 PDN_HP → 等放大器掉电 → 写
 * HV_MODE/HP_OUT_CTL1 → pop-free 上电时序 → 等 12ms → 复原 pop-free 寄存器。
 * 整个过程约 35ms，播放中切换会听到一个极短的断续（QYOS 也是同样行为）。
 *
 * ⚠ DAC 未初始化（!s_ready）时只记录档位、不访问 I2C，返回 ESP_ERR_NOT_FOUND；
 *   cs43131_init 的上电配置会用该档位写寄存器（保证开机就落在用户选择上）。
 *
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 非法档位；ESP_ERR_NOT_FOUND 未就绪
 */
esp_err_t cs43131_set_output_profile(cs43131_out_profile_t profile);

/**
 * @brief 获取当前配置的采样率
 * @return 当前采样率（Hz）
 */

/**
 * @brief 读取耳机插入状态（CS43131 内置 HPDETECT，手册 §4.5.1 / §7.5.11 / §7.5.12）
 *
 * 原理与寄存器：
 *  - **0x0D0000 HP Detect（R/W）**：bit[7:6] HPDETECT_CTRL 置 11 使能检测电路；
 *    本驱动在完整配置里写 **0xEA**（CTRL=11 + HPDETECT_INV=1 + 两个方向各
 *    250ms 去抖）。手册 Example 5-17 的默认接法不反相，但**本板插座检测脚
 *    的极性与手册相反**（实测插入时引脚为高），必须置 HPDETECT_INV=1 把极性
 *    翻回来，保证软件层看到的 PLUG_DBC 仍是"1 = 已插入"。
 *  - **0x0D0001 HP Status（R/O）**：bit6 HPDETECT_PLUG_DBC = 1 表示已插入；
 *    bit5 是反相的 UNPLUG_DBC（正常时与 PLUG_DBC 互斥）。
 *
 * ⚠ 本板 CS43131 的 INT 引脚没有接到主控 GPIO，只能靠 I²C **轮询**
 *   0x0D0001。检测电路在 cs43131_init() 里已经常开；未初始化（!s_ready）
 *   时返回 ESP_ERR_NOT_FOUND。刚初始化后约 300ms 内（去抖窗口）也会返回
 *   ESP_ERR_NOT_FOUND——此时状态位还不可靠，调用方应按"无法判断"处理；
 *   需要在开机时立刻检查的话，先用 cs43131_hp_detect_settle_left_ms()
 *   取剩余时间并等待。
 *
 * @param[out] plugged true = 耳机已插入，false = 未插入
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG plugged 为空；
 *         ESP_ERR_NOT_FOUND DAC 未就绪或去抖窗口未过；其它为 I²C 错误
 */
esp_err_t cs43131_hp_detect_read(bool *plugged);

/**
 * @brief 距离耳机检测状态可靠还需等待的毫秒数（0 = 已过去抖窗口）
 *
 * 检测电路刚使能后约 250~300ms 内 `cs43131_hp_detect_read()` 会返回
 * ESP_ERR_NOT_FOUND。开机流程若恰好在窗口内要做一次性耳机检查，可先用本
 * 接口取剩余时间并等待，避免把"窗口未过"误当成"已插入"而提前开始播放。
 * DAC 未就绪 / 从未使能过检测时返回 0。
 */
uint32_t cs43131_hp_detect_settle_left_ms(void);

/**
 * @brief 优雅掉电（关机路径专用，避免耳机爆音）
 *
 * 按数据手册 **Example 5-6「PCM Pop-Free Power-Down Sequence（External
 * VCPFILT 模式）」** 执行，与上电用的 Example 5-5 / 本项目
 * cs43131_apply_full_config() 成对：
 *
 *   1. pop-free 掉电设置（0x010010=0x99、0x080046=0x21）；
 *   2. PCM 双声道静音（0x090003 |= 0x03，该寄存器配了 PCM_RAMP_DOWN
 *      软斜坡，音量是渐降而不是阶跃）；
 *   3. **等 150ms** 让软斜坡走完（手册要求；这期间 ASP/MCLK 时钟必须还在，
 *      所以调用方不要先停 I2S，见 audio_shutdown()）；
 *   4. 关耳机放大器（PDN_HP）并等其掉电；
 *   5. 关 ASP 数据路径（PDN_ASP）；
 *   6. 恢复手册要求的默认值（0x080046=0x20、0x010010=0x00，取消静音）；
 *   7. 关晶振（PDN_XTAL），最后把 RESET# 拉低 —— 芯片回到出厂
 *      "全部电源域掉电"态（0x020000=0xFE），PMU 随后切断整机电源时
 *      已经没有任何带偏置的模拟电路，是最安静的状态。
 *
 * ⚠ 手册第 4/6 步是"等 PDN_DONE 中断"，但寄存器级掉电（晶振仍开）时
 *   PDN_DONE 永不触发（手册 §4.12 边沿锁存机制），故改用固定延时兜底。
 * ⚠ 调用后 s_ready=false，音量/静音等接口一律返回 ESP_ERR_NOT_FOUND；
 *   若随后并没有真正断电（关机失败），必须重新 cs43131_init() 才能再用
 *   （audio 层封装成 audio_recover_after_failed_shutdown()）。
 * ⚠ 幂等：未探测到设备（audio 未初始化 / 初始化失败）时直接返回
 *   ESP_ERR_NOT_FOUND，不产生任何 I²C 流量。
 *
 * @return ESP_OK 成功；ESP_ERR_NOT_FOUND 设备不可用（无需掉电）
 */
esp_err_t cs43131_power_off(void);

#ifdef __cplusplus
}
#endif
