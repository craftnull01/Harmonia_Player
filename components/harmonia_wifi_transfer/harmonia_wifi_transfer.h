#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file harmonia_wifi_transfer.h
 * @brief 安全飞地 · Wi-Fi 传歌服务（SoftAP + 局域网网页上传）
 *
 * 网页可浏览 SD 卡（/sdcard）全部内容并逐级切换目录；浏览到的目录即传歌目标，
 * 上传文件写入该目录（未选择时写入根目录）。服务只在安全飞地内运行；
 * 退出页面、退出飞地或关机前必须先停止，关闭射频和 HTTP 任务。
 * 不使用 NVS 保存 Wi-Fi 配置，也不会擦除/改写系统 NVS。
 */

#define HARMONIA_WIFI_TRANSFER_SSID       "Harmonia-HiFi"
#define HARMONIA_WIFI_TRANSFER_PASSWORD   "12345678"
#define HARMONIA_WIFI_TRANSFER_URL        "http://192.168.4.1"

/**
 * @brief 启动 SoftAP 与网页传歌服务
 *
 * 可重复调用；已在运行时直接返回 ESP_OK。password 可为 NULL 或空串创建
 * 开放热点，否则必须是 8..63 字节。失败时不会留下射频或 HTTP 服务。
 * ⚠ 会阻塞数秒（Wi-Fi 初始化），只能在飞地空闲时调用。
 */
esp_err_t harmonia_wifi_transfer_start(const char *mount_point,
                                       const char *ssid,
                                       const char *password);

/** @brief 停止传歌并彻底关闭 Wi-Fi；无运行时为空操作。 */
esp_err_t harmonia_wifi_transfer_stop(void);

/**
 * @brief 仅启动网页传歌 HTTP 服务（不开 SoftAP）
 *
 * 供“连接本地WiFi”后使用：STA 连接已由 harmonia_local_wifi 建立，
 * 本函数只把网页服务跑在现有网络栈上，同网段设备访问
 * http://<STA IP> 即可传歌，页面与热点模式完全一致。
 * 可重复调用；已在运行时直接返回 ESP_OK。
 */
esp_err_t harmonia_wifi_transfer_start_server_only(const char *mount_point);

/**
 * @brief 仅关闭网页传歌 HTTP 服务；不影响正在进行的 STA 连接。
 * 无运行时为空操作。
 */
esp_err_t harmonia_wifi_transfer_stop_server_only(void);

/** @brief 服务是否已就绪（AP + HTTP 都在运行）。 */
bool harmonia_wifi_transfer_is_running(void);

/** @brief 当前是否正在接收上传文件。 */
bool harmonia_wifi_transfer_is_uploading(void);

/** @brief 当前上传的已接收字节数与总字节数（无上传时均为 0）。 */
void harmonia_wifi_transfer_get_upload_progress(uint32_t *received,
                                                uint32_t *total);

/**
 * @brief 读取本次服务启动以来的上传结果计数（成功与失败都单调递增）
 *
 * UI 可以轮询这两个计数，检测两次轮询之间已经结束的上传，避免很短的上传
 * 在轮询间隔内完成而被遗漏。每轮成功或失败的 POST /upload 只计数一次；
 * 文件名非法、空间不足、同名冲突、空文件、接收中断等失败也计入 failures。
 * 新一次 harmonia_wifi_transfer_start() 成功建立服务时计数清零。
 */
void harmonia_wifi_transfer_get_upload_events(uint32_t *successes,
                                              uint32_t *failures);

/** @brief 当前连接到 SoftAP 的手机/电脑数量。 */
int harmonia_wifi_transfer_client_count(void);

#ifdef __cplusplus
}
#endif
