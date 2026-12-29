#pragma once

#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file harmonia_local_wifi.h
 * @brief 飞地「连接本地WiFi」后端：wifi.txt 加密流转 + STA 扫描连接
 *
 * 文件流转（参考配网方案；优先级从高到低）：
 *   1. /sdcard/info/wifi.txt（明文，每项两行：第一行名称、第二行密码，可多组，
 *      仅剔除行尾 \r\n，保留空格与特殊字符，兼容 UTF-8 BOM）→ 密码
 *      AES-128-CBC + Base64 加密 → 写入 /sdcard/info/WiFi → 清空 wifi.txt；
 *   2. /sdcard/info/WiFi（密文，RAM 中解密后使用）；
 *   3. /sdcard/wifi.txt（根目录明文，兼容配网方案）→ 加密写入 /sdcard/WiFi；
 *   4. /sdcard/WiFi（根目录密文）。
 * Wi-Fi 凭证仅驻留 RAM（WIFI_STORAGE_RAM），绝不写入 NVS Flash。
 */

#define HARMONIA_LW_NET_MAX 8

typedef struct {
    char ssid[33];
    char pass[64];
} harmonia_lw_net_t;

/**
 * @brief 加载 Wi-Fi 信息（自动完成明文→加密流转）
 * @param nets  输出条目数组（调用方提供 HARMONIA_LW_NET_MAX 个）
 * @param max   数组容量
 * @return 条目数；0=文件存在但无有效条目；-1=wifi.txt 与 WiFi 都不存在
 */
int harmonia_lw_load(harmonia_lw_net_t *nets, int max);

/**
 * @brief 阻塞式连接指定 Wi-Fi（先扫描锁定信道再连接）
 *
 * 调用方应放在自己的任务里执行。成功返回 ESP_OK 并保持连接，
 * 之后用 harmonia_lw_stop() 断开；失败会自行收回射频。
 *
 * 可重复调用：若已连接到同一个 SSID 会直接复用并返回当前 IP；
 * 若射频仍占用（未连接/连接已断/目标不同）会先完整收回再重新初始化连接。
 *
 * @param net        目标网络
 * @param timeout_ms 连接超时（毫秒）
 * @param ip_out     成功后写入 IP 地址文本（可 NULL）
 * @param ip_size    ip_out 容量
 * @param err_out    失败时写入原因说明（可 NULL）
 * @param err_size   err_out 容量
 */
esp_err_t harmonia_lw_connect(const harmonia_lw_net_t *net,
                              uint32_t timeout_ms,
                              char *ip_out, size_t ip_size,
                              char *err_out, size_t err_size);

/** @brief 断开并收回 STA 射频（未启动时为空操作） */
void harmonia_lw_stop(void);

#ifdef __cplusplus
}
#endif
