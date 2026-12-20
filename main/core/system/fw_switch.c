// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/system/fw_switch.h"

#include <stdio.h>

#include "core/hardware/rtc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"

static const char *TAG = "fw_switch";

/* PCF85063A RAM_byte(0x03) 的位域（**唯一使用者就是本模块**：自定义
   bootloader 已于 2026-11-24 删除，启动分区不再由它选择）：

     bit1:0  运行域请求  0b00 = 交互域（默认）；0b01 = 本次启动进飞地
     bit2    充电界面  1 = 本次启动进充电界面（App 消费后立刻清 0）
     bit7:3  保留（恒 0）

   本模块写任何一位都是"读-改-写"，不会顺手抹掉另一位。 */
#define RTC_BOOT_RAM_REG        0x03
#define RTC_BOOT_PART_MASK      0x03u
#define RTC_BOOT_PART_INNER     0x01u
#define RTC_BOOT_FLAG_CHARGE_UI 0x04u

/* 本次启动已选定的运行域：fw_world_boot_request_consume() 写入一次，之后只读。
   默认交互域（RTC 读失败 / 请求位为 0 时都是它）。 */
static fw_world_t s_world = FW_WORLD_PLAYER;

fw_world_t fw_world_boot_request_consume(void)
{
    uint8_t b = 0;
    if (rtc_read_reg(RTC_BOOT_RAM_REG, &b) != ESP_OK) {
        /* RTC 不可用：按交互域启动（主固件，降级方向安全，与双固件时代
           "bootloader 读 RTC 失败就进 factory" 一致）。 */
        ESP_LOGW(TAG, "RTC unavailable: boot as player world");
        s_world = FW_WORLD_PLAYER;
        return s_world;
    }

    const uint8_t part = (uint8_t)(b & RTC_BOOT_PART_MASK);
    s_world = (part == RTC_BOOT_PART_INNER) ? FW_WORLD_INNER : FW_WORLD_PLAYER;

    if (part == 0) {
        ESP_LOGI(TAG, "boot request: none (rtc03=0x%02X) -> player world", b);
        return s_world;
    }

    /* 消费请求位：只清 bit1:0，bit2（充电界面）与保留位原样留着——交互域分支
       随后还要用它判定"本次是否进充电界面"。清掉之后飞地内任何复位（崩溃/
       看门狗/断电重启）都会回交互域。 */
    const uint8_t want = (uint8_t)(b & (uint8_t)~RTC_BOOT_PART_MASK);
    esp_err_t err = rtc_write_reg(RTC_BOOT_RAM_REG, want);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "clear boot request failed (%s); still booting %s once",
                 esp_err_to_name(err), fw_world_name());
    }
    uint8_t rb = 0;
    if (rtc_read_reg(RTC_BOOT_RAM_REG, &rb) == ESP_OK) {
        ESP_LOGI(TAG, "boot request: rtc03=0x%02X -> %s world (flags kept 0x%02X)",
                 b, fw_world_name(), rb);
    } else {
        ESP_LOGI(TAG, "boot request: rtc03=0x%02X -> %s world", b, fw_world_name());
    }
    return s_world;
}

bool fw_world_is_inner(void)
{
    return s_world == FW_WORLD_INNER;
}

const char *fw_world_name(void)
{
    return (s_world == FW_WORLD_INNER) ? "inner" : "player";
}

const char *fw_running_partition_label(void)
{
    /* esp_partition_t 的 label 是指向分区表 mmap 区的指针，拷出来更安全 */
    static char s_label[20];
    const esp_partition_t *p = esp_ota_get_running_partition();
    if (p == NULL) {
        snprintf(s_label, sizeof(s_label), "?");
    } else {
        snprintf(s_label, sizeof(s_label), "%s", p->label);
    }
    return s_label;
}

esp_err_t fw_switch_to_inner(void)
{
    /* 合并固件里"切到飞地"只是写一位请求标志（SRAM），不再有第二个 app
       镜像要校验、也没有 bootloader 参与——重启后由 app_main 读这一位分派。 */
    uint8_t cur = 0;
    if (rtc_read_reg(RTC_BOOT_RAM_REG, &cur) != ESP_OK) {
        ESP_LOGE(TAG, "RTC unavailable: cannot request inner world");
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t want = (uint8_t)((cur & (uint8_t)~RTC_BOOT_PART_MASK)
                                   | RTC_BOOT_PART_INNER);
    esp_err_t rtc_err = rtc_write_reg(RTC_BOOT_RAM_REG, want);
    if (rtc_err != ESP_OK) {
        ESP_LOGE(TAG, "inner world request write failed: %s",
                 esp_err_to_name(rtc_err));
        return rtc_err;
    }
    uint8_t rb = 0;
    if (rtc_read_reg(RTC_BOOT_RAM_REG, &rb) != ESP_OK
            || (rb & (uint8_t)RTC_BOOT_PART_MASK) != RTC_BOOT_PART_INNER) {
        ESP_LOGE(TAG, "inner world request readback mismatch (0x%02X), abort",
                 rb);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "RTC inner-world request written (rtc03=0x%02X): next boot = "
                  "inner world; no flash erase", rb);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 启动标志：本次启动是否要进充电界面（bit2）                            */
/* ------------------------------------------------------------------ */

esp_err_t fw_switch_request_charge_ui(void)
{
    uint8_t b = 0;
    if (rtc_read_reg(RTC_BOOT_RAM_REG, &b) != ESP_OK) {
        b = 0;   /* 读失败：从 0 起写（运行域请求位为 0 = 交互域，正是我们要的） */
    }
    const uint8_t want = (uint8_t)(b | RTC_BOOT_FLAG_CHARGE_UI);
    esp_err_t err = rtc_write_reg(RTC_BOOT_RAM_REG, want);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "charge-ui request write failed: %s", esp_err_to_name(err));
        return err;
    }
    uint8_t rb = 0;
    if (rtc_read_reg(RTC_BOOT_RAM_REG, &rb) != ESP_OK
            || (rb & RTC_BOOT_FLAG_CHARGE_UI) == 0) {
        ESP_LOGE(TAG, "charge-ui request readback mismatch (0x%02X)", rb);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "RTC boot flag set: next boot -> charging UI (rtc03=0x%02X)", rb);
    return ESP_OK;
}

bool fw_switch_charge_ui_requested(void)
{
    uint8_t b = 0;
    if (rtc_read_reg(RTC_BOOT_RAM_REG, &b) != ESP_OK) {
        return false;
    }
    return (b & RTC_BOOT_FLAG_CHARGE_UI) != 0;
}

void fw_switch_clear_charge_ui_request(void)
{
    uint8_t b = 0;
    if (rtc_read_reg(RTC_BOOT_RAM_REG, &b) != ESP_OK) {
        return;
    }
    if ((b & RTC_BOOT_FLAG_CHARGE_UI) == 0) {
        return;
    }
    const uint8_t want = (uint8_t)(b & (uint8_t)~RTC_BOOT_FLAG_CHARGE_UI);
    if (rtc_write_reg(RTC_BOOT_RAM_REG, want) != ESP_OK) {
        ESP_LOGW(TAG, "clear charge-ui flag failed (still 0x%02X)", b);
    } else {
        ESP_LOGI(TAG, "charge-ui flag consumed (rtc03 0x%02X -> 0x%02X)", b, want);
    }
}

void fw_switch_clear_boot_flags(void)
{
    /* 兜底清掉所有一次性标志（运行域请求位 + 充电界面位），保留 bit7:3 给以后用。
       正常情况下运行域请求位在 app_main 开头已被消费、交互域已消费 bit2，这里只是
       防止陈旧值把下一次复位带错（例如 RTC 写入失败时没清掉）。 */
    uint8_t b = 0;
    if (rtc_read_reg(RTC_BOOT_RAM_REG, &b) != ESP_OK) {
        return;
    }
    const uint8_t want = (uint8_t)(b & (uint8_t)~(RTC_BOOT_PART_MASK
                                                  | RTC_BOOT_FLAG_CHARGE_UI));
    if (want != b && rtc_write_reg(RTC_BOOT_RAM_REG, want) == ESP_OK) {
        ESP_LOGI(TAG, "stale boot flags cleared (rtc03 0x%02X -> 0x%02X)", b, want);
    }
}

/* 2026-11 删除「跨固件结果交接」（NVS "tsync/res"）：
   交互域不再在开机时确认 WiFi 对时结果（用户要求），对时结果只在飞地
   列表里显示，因此不需要跨固件传递文本了。 */
