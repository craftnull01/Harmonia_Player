#pragma once

/**
 * @brief 打开安全飞地里的 Wi-Fi 传歌全屏页（后台启动 SoftAP 与网页服务）。
 *
 * 必须在 LVGL 任务上下文中调用。关闭页面、退出飞地或重启前必须调用
 * harmonia_wifi_transfer_ui_shutdown()，等待启动/停止任务结束并关闭射频。
 */
void harmonia_wifi_transfer_ui_open(void);

/**
 * @brief 以「本地WiFi」模式打开传歌页：不开 SoftAP，只启动网页服务。
 *
 * 前提是 STA 已通过“连接本地WiFi”连上路由器（连接保持在线）。
 * 页面复用同一套网页与界面，仅提示文案/二维码换成 http://<ip>。
 * 退出时 harmonia_wifi_transfer_ui_shutdown() 只关网页服务，不断 STA。
 *
 * @param ssid 已连接的网络名称（用于页面提示）
 * @param ip   已获取的 IP 地址（用于访问地址与二维码）
 */
void harmonia_wifi_transfer_ui_open_local(const char *ssid, const char *ip);

/**
 * @brief 退出飞地前彻底关闭 Wi-Fi 传歌页与 SoftAP/HTTP 服务。
 *
 * 可重复调用；会等待正在进行的后台启停任务收尾。不要从后台任务调用。
 */
void harmonia_wifi_transfer_ui_shutdown(void);

