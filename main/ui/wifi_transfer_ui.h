#pragma once

/**
 * @brief 打开安全飞地里的 Wi-Fi 传歌全屏页（后台启动 SoftAP 与网页服务）。
 *
 * 必须在 LVGL 任务上下文中调用。关闭页面、退出飞地或重启前必须调用
 * harmonia_wifi_transfer_ui_shutdown()，等待启动/停止任务结束并关闭射频。
 */
void harmonia_wifi_transfer_ui_open(void);

/**
 * @brief 退出飞地前彻底关闭 Wi-Fi 传歌页与 SoftAP/HTTP 服务。
 *
 * 可重复调用；会等待正在进行的后台启停任务收尾。不要从后台任务调用。
 */
void harmonia_wifi_transfer_ui_shutdown(void);

