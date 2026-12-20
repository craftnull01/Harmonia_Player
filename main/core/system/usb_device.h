// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "tinyusb.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file usb_device.h
 * @brief USB 设备栈管理器（TinyUSB 只安装一次，模式互斥）
 *
 * 里世界有两个 USB 功能，**同一时刻只会有其中一个**：
 *   - `USB_DEVICE_MODE_MSC`：USB 传歌（SD 卡当 U 盘）；
 *   - `USB_DEVICE_MODE_UAC`：USB 声卡（电脑把本机当播放设备）。
 *
 * 两者共用同一个 TinyUSB 设备栈（同一块 PHY、同一个后台任务），
 * 差别只在**描述符与类初始化**。因此把"安装/查询模式"收敛到这里，
 * 业务模块（usb_msc / usb_uac）各自准备描述符与类数据。
 *
 * ⚠ TinyUSB 的 `tinyusb_driver_install()` **只能成功调用一次**：
 *   重复安装返回错误，也没有可靠的 uninstall 路径（本机未验证）。
 *   所以两个模式都是"进入后只能重启回表世界"，与 UI 的约定一致。
 * ⚠ 新增 USB 功能时：加一个 `USB_DEVICE_MODE_*` 值 + 在业务模块里准备
 *   描述符即可，不要复制一份 PHY/驱动安装代码。
 */

/** USB 设备模式 */
typedef enum {
    USB_DEVICE_MODE_NONE = 0,   /**< 未安装（表世界 / 里世界尚未进入 USB 功能） */
    USB_DEVICE_MODE_MSC,        /**< U 盘：SD 卡通过 MSC 暴露给电脑 */
    USB_DEVICE_MODE_UAC,        /**< USB 声卡：电脑音频经 UAC2 送进 DAC */
} usb_device_mode_t;

/**
 * @brief 安装 TinyUSB 设备栈（仅一次）并记录模式
 *
 * @param mode 本次要进入的模式
 * @param cfg  TinyUSB 配置（描述符/任务参数，由业务模块提供；指针内容必须在
 *             安装期间有效，安装函数内部会拷贝所需字段）
 * @return ESP_OK 成功；ESP_ERR_INVALID_STATE 已安装过；其它为底层安装失败
 */
esp_err_t usb_device_install(usb_device_mode_t mode, const tinyusb_config_t *cfg);

/** @brief 当前模式（未安装为 NONE） */
usb_device_mode_t usb_device_mode(void);

/** @brief 是否已安装（无论哪个模式） */
bool usb_device_installed(void);

/** @brief 当前模式名（日志/UI 用："none"/"msc"/"uac"） */
const char *usb_device_mode_name(void);

#ifdef __cplusplus
}
#endif
