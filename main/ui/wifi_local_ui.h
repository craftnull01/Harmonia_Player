#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file wifi_local_ui.h
 * @brief 飞地「Wi-Fi 传歌」二级选择页：连接本地WiFi / WiFi热点传歌
 *
 * 2026-12 新增：飞地点击「WiFi 传歌」先进入本选择页。
 *   - 「连接本地WiFi」：读取 /sdcard/info/wifi.txt（每项两行：第一行名称、
 *     第二行密码，支持多组），只有一组时自动连接，多组时弹窗选择；
 *     Wi-Fi 凭证仅存 RAM（WIFI_STORAGE_RAM），绝不写入 NVS。
 *   - 「WiFi热点传歌」：进入原 SoftAP + 网页传歌全屏页。
 * 全部接口须在 LVGL 任务/持锁上下文调用。
 */

/** @brief 打开选择页（只建一次；重复调用重新置于最前） */
void harmonia_wifi_local_ui_open(void);

/** @brief 退出飞地前收尾：等待连接任务结束并关闭 STA 射频 */
void harmonia_wifi_local_ui_shutdown(void);

#ifdef __cplusplus
}
#endif
