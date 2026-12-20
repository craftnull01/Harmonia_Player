// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file fw_switch.h
 * @brief 表世界 / 里世界的启动判定与切换（单固件双世界，2026-11-24 起）
 *
 * 本工程**只有一份固件**：播放器（表世界）与「WiFi对时 / USB传歌」（里世界）
 * 编进同一个 app（见 `ideas_and_exps/MERGED_FIRMWARE.md`）。开机时由 PCF85063A
 * 的 `RAM_byte(0x03)` 决定这次跑哪个分支：
 *
 * | 位 | 含义 |
 * |---|---|
 * | `bit1:0` | 世界：`0b00` = 表世界（默认）；`0b01` = 里世界；其它值按表世界 |
 * | `bit2` | `1` = 本次启动进充电界面（表世界消费后立刻清，与 `bit1:0` 无关） |
 * | `bit7:3` | 保留（恒 0） |
 *
 * 时序：`app_main` 一开始就准备好 I²C0 + PCF85063A，调用
 * `fw_world_boot_request_consume()` **读一次、缓存、立刻清零**：
 * - 请求是**一次性**的 —— 里世界内任何崩溃/看门狗复位，下次启动都回表世界。
 *   这是双固件时代自定义 bootloader 提供的同一条安全网，现在由 App 自己负责
 *   （标准 IDF bootloader 只会启动 `factory`）；
 * - RTC 读不到 → 按表世界启动（主固件，降级方向安全）。
 *
 * 切换：
 * - 去里世界：`fw_switch_to_inner()` 写 `bit1:0 = 0b01`（RTC SRAM，**0 次 flash
 *   擦写**），调用方随后 `esp_restart()`；
 * - 回表世界：`esp_restart()` 即可（请求在开机时已清零）。
 *
 * ⚠ 启动分区不再由 bootloader 选择：自定义 bootloader（`bootloader_components/`）
 *   已于 2026-11-24 删除，回归 IDF 标准 bootloader；`ota_0` 分区不再使用
 *   （启动永远只进 `factory`）。
 * ⚠ 标准 bootloader 开着 `CONFIG_BOOTLOADER_SKIP_VALIDATE_*`（开机不校验镜像），
 *   现在也不需要镜像校验了：镜像只有一个，不存在"切到坏镜像"的路径。
 */

/** @brief 运行世界 */
typedef enum {
    FW_WORLD_PLAYER = 0,   /**< 表世界：日常播放器（LVGL + 播放 + 蓝牙） */
    FW_WORLD_INNER  = 1,   /**< 里世界：更多功能（USB 声卡 + USB 传歌） */
} fw_world_t;

/**
 * @brief 读一次启动请求、缓存本次世界、并**立刻清掉**请求位（`bit1:0`）
 *
 * 必须在 `rtc_init()` 成功之后、任何分支初始化之前调用一次（`app_main` 开头）。
 * 判定结果以**第一次调用**为准：重复调用只重读 RTC 字节，不会改变已缓存的世界。
 *
 * @return 本次启动的世界（`FW_WORLD_PLAYER` / `FW_WORLD_INNER`）
 */
fw_world_t fw_world_boot_request_consume(void);

/** @brief 是否运行在里世界（表世界专属的初始化/流程必须用它兜住） */
bool fw_world_is_inner(void);

/** @brief 世界名（`"player"` / `"inner"`），只用于日志 */
const char *fw_world_name(void);

/**
 * @brief 正在运行的 app 分区标签（合并固件里恒为 `factory`）
 *
 * 启动日志与"关于"页用。分区找不到（理论上不会）时返回 `"?"`。
 */
const char *fw_running_partition_label(void);

/**
 * @brief 请求"下次启动进里世界"（写 RTC 分区位，不重启）
 *
 * **不碰 flash**（RTC SRAM 写 + 读回校验）。调用方负责先保存现场、优雅关音频，
 * 然后 `esp_restart()`。
 *
 * @return ESP_OK 写入并读回校验通过；
 *         其它 = RTC 不可用/写失败（调用方应提示"无法进入里世界"）
 */
esp_err_t fw_switch_to_inner(void);

/* ------------------------------------------------------------------ */
/* 跨复位启动标志（PCF85063A RAM_byte 0x03 的位域）                     */
/* ------------------------------------------------------------------ */
/*
 * 该字节由 PMU 的 RTCLDO 供电，跨 SoC 复位保持。
 * 布局（**只有 App 一个使用者**了：自定义 bootloader 已删除）：
 *
 *   bit1:0  世界请求  0b00 = 表世界（默认）；0b01 = 本次启动进里世界
 *   bit2    充电界面  1 = 本次启动进充电界面（App 消费后立刻清 0）
 *   bit7:3  保留（恒 0，留给以后的一次性短消息）
 *
 * 用它的场景：表世界"插着充电器关机"时不再 PMU 断电（断电后固件消失，
 * 限充与电量计检测都会失效），改为保存现场后置 bit2 并重启，由开机流程看到
 * 标志进充电界面。写任何一位都是"读-改-写"，不会顺手抹掉另一位。
 */

/**
 * @brief 置位"下次启动进充电界面"（bit2），不重启
 *
 * 调用方负责保存现场（播放位置/NVS）与优雅关音频，然后再 esp_restart()。
 * 表世界开机时消费该标志并立刻清零；里世界开机只清除、不进充电界面。
 *
 * @return ESP_OK 写入并读回校验通过；其它 = RTC 不可用/写失败（调用方应退回真关机）
 */
esp_err_t fw_switch_request_charge_ui(void);

/** @brief 当前是否挂着"进充电界面"标志（只读，不消费） */
bool fw_switch_charge_ui_requested(void);

/** @brief 消费"进充电界面"标志（清 bit2，其它位不动） */
void fw_switch_clear_charge_ui_request(void);

/**
 * @brief 兜底清掉全部一次性启动标志（世界请求位 + 充电界面位，保留 bit7:3）
 *
 * 正常流程里世界请求位已在开机时消费、表世界已消费 bit2；本函数只用于"读到陈旧值
 * 也不能把下次复位带错"的保险。
 */
void fw_switch_clear_boot_flags(void);

#ifdef __cplusplus
}
#endif
