// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file usb_uac.h
 * @brief USB 声卡（UAC2）——里世界「USB声卡」模式
 *
 * 播放器作为 USB Audio Class 2.0 的扬声器（Sink）：
 *   - 电脑把本机识别成一个 48 kHz / 24 bit / 立体声 播放设备；
 *   - 主机音量（Feature Unit 的 volume/mute）直接映射到 DAC 音量档；
 *   - PCM 经 `audio_pcm_write()` 输出，所以里世界的 DAC EQ（与蓝牙接收
 *     共用一套）照常生效。
 *
 * 与「USB 传歌」（MSC）的关系：两者共用同一个 TinyUSB 设备栈，**同一时刻
 * 只能进入一个**（TinyUSB 只能安装一次），由 core/system/usb_device.c 统一
 * 管理；两个模式都是"进入后只能重启回表世界"。
 *
 * ⚠ 进入本模式必须连接电脑（USB 供电 → AXP2101 判定为充电中，不会触发
 *   "未充电 10 分钟自动关机"），因此**不需要**额外唤醒锁。
 */

/** 启动结果（UI 据此显示失败原因） */
typedef enum {
    USB_UAC_OK = 0,        /**< 已进入 USB 声卡模式 */
    USB_UAC_ERR_STATE,     /**< 已在运行 / 另一个 USB 模式已占用 */
    USB_UAC_ERR_AUDIO,     /**< 音频子系统初始化失败 */
    USB_UAC_ERR_USB,       /**< TinyUSB 安装失败 */
    USB_UAC_ERR_NO_MEM,    /**< 任务/缓冲分配失败 */
} usb_uac_result_t;

/**
 * @brief 启动 USB 声卡（同步，数百 ms；不能从 LVGL 事件回调直接调用）
 *
 * 步骤：初始化音频（首次）→ 应用 DAC EQ/音量 → audio_pcm_start(48k) →
 * 创建播放任务 → 安装 TinyUSB（UAC2 描述符）。
 *
 * @return 启动结果
 */
usb_uac_result_t usb_uac_start(void);

/** @brief 是否已成功进入 USB 声卡模式 */
bool usb_uac_is_active(void);

/**
 * @brief 停止 USB 声卡（**重启回播放器前的收尾专用**，不可重入模式）
 *
 * 动作：清 active（播放任务随即停止往 I2S 写）→ 最多等 100ms 让它停在
 * 空闲分支。TinyUSB 设备栈**不**卸载（没有可靠 uninstall 路径，见
 * usb_device.h），之后必须跟一次重启。
 *
 * ⚠ 必须在 `audio_shutdown()` 之前调用：直接在播放任务还在写 I2S 时关
 *   DAC，会打断 pop-free 掉电序列（软斜坡静音需要时钟），耳机里会有一声
 *   "咔哒"。同理适用于里世界「回到播放器」的整个收尾流程。
 * ⚠ 幂等；未启动时为空操作。
 */
void usb_uac_stop(void);

/** @brief 电脑是否已枚举/挂载本设备 */
bool usb_uac_host_mounted(void);

/** @brief 是否正在接收音频（主机已打开 alt=1 的流） */
bool usb_uac_is_streaming(void);

/** @brief 当前 DAC 音量档（0~30，UI 显示用） */

/**
 * @brief 周期维护（由里世界 UI 的 500ms 定时器调用）
 *
 * 主机音量请求发生在 TinyUSB 任务里，不能在那里写 NVS（一次 commit 会关
 * 5~20ms 外部缓存、可能丢 USB 包）。这里负责把"待落盘"的 UAC 音量写回
 * NVS（每 500ms 最多一次）。
 */
void usb_uac_poll(void);

/** @brief 结果码对应的中文提示（Toast 用） */
const char *usb_uac_result_text(usb_uac_result_t result);

#ifdef __cplusplus
}
#endif
