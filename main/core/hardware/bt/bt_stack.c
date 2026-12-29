// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/hardware/bt/bt_stack.h"

#include <stdio.h>
#include <string.h>

#include "core/hardware/audio/audio.h"

#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bt_stack";

/* ------------------------------------------------------------------ */
/* 状态                                                                */
/* ------------------------------------------------------------------ */

static volatile bool   s_up = false;
static const bt_stack_hooks_t *s_hooks = NULL;
static char s_device_name[64] = BT_STACK_DEVICE_NAME;

/* ------------------------------------------------------------------ */
/* GAP 公共处理                                                         */
/* ------------------------------------------------------------------ */

/* 协议栈公共 GAP 事件（配对确认 / legacy PIN / ACL 断开日志）在这里统一处理，
 * 业务策略只收它们关心的事件（扫描结果、扫描状态、配对完成、RSSI）。 */
static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin;
        memset(pin, 0, sizeof(pin));
        uint8_t pin_len = 4;
        if (param->pin_req.min_16_digit) {
            pin_len = 16;
        } else {
            pin[0] = '0';
            pin[1] = '0';
            pin[2] = '0';
            pin[3] = '0';
        }
        esp_bt_gap_pin_reply(param->pin_req.bda, true, pin_len, pin);
        ESP_LOGI(TAG, "legacy PIN requested, replied %u digits", (unsigned)pin_len);
        return;
    }
    case ESP_BT_GAP_CFM_REQ_EVT:
        ESP_LOGI(TAG, "SSP confirm requested (%06u), accept",
                 (unsigned)param->cfm_req.num_val);
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        return;
    case ESP_BT_GAP_KEY_NOTIF_EVT:
        ESP_LOGI(TAG, "SSP passkey: %06u", (unsigned)param->key_notif.passkey);
        return;
    case ESP_BT_GAP_KEY_REQ_EVT:
        ESP_LOGI(TAG, "SSP passkey requested");
        return;
    case ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT:
        ESP_LOGD(TAG, "ACL disconnected (reason %d)",
                 (int)param->acl_disconn_cmpl_stat.reason);
        return;
    case ESP_BT_GAP_GET_DEV_NAME_CMPL_EVT:
        ESP_LOGI(TAG, "local device name: %s", (char *)param->get_dev_name_cmpl.name);
        return;
    default:
        break;
    }

    /* 其余事件交给业务策略：DISC_RES / DISC_STATE_CHANGED / AUTH_CMPL /
     * READ_RSSI_DELTA。钩子可以为 NULL。 */
    if (s_hooks != NULL && s_hooks->on_gap_event != NULL) {
        s_hooks->on_gap_event(event, param);
    }
}

/* ------------------------------------------------------------------ */
/* 音量映射                                                            */
/* ------------------------------------------------------------------ */

uint8_t bt_stack_level_to_absvol(uint8_t level)
{
    if (level == 0) {
        return 0;
    }
    if (level > AUDIO_VOL_LEVEL_MAX) {
        level = AUDIO_VOL_LEVEL_MAX;
    }
    /* 1 -> 1、30 -> 127（满范围线性铺满，不沿用 DAC 的 35%~85% 曲线） */
    return (uint8_t)(1u + (uint32_t)(level - 1) * 126u
                          / (AUDIO_VOL_LEVEL_MAX - 1u));
}

uint8_t bt_stack_absvol_to_level(uint8_t vol127)
{
    if (vol127 == 0) {
        return 0;
    }
    if (vol127 >= 127) {
        return AUDIO_VOL_LEVEL_MAX;
    }
    uint32_t lvl = 1u + (uint32_t)(vol127 - 1)
                        * (AUDIO_VOL_LEVEL_MAX - 1u) / 126u;
    if (lvl > AUDIO_VOL_LEVEL_MAX) {
        lvl = AUDIO_VOL_LEVEL_MAX;
    }
    return (uint8_t)lvl;
}

/* ------------------------------------------------------------------ */
/* 生命周期                                                            */
/* ------------------------------------------------------------------ */

esp_err_t bt_stack_start(const bt_stack_hooks_t *hooks)
{
    if (s_up) {
        return ESP_OK;
    }

    s_hooks = hooks;

    /* 只用 Classic：释放 BLE 控制器内存（未编译 BLE 时返回错误，无害） */
    esp_bt_controller_mem_release(ESP_BT_MODE_BLE);

    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "controller init failed: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "controller enable failed: %s", esp_err_to_name(err));
        esp_bt_controller_deinit();
        return err;
    }

    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    err = esp_bluedroid_init_with_cfg(&bd_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid init failed: %s", esp_err_to_name(err));
        esp_bt_controller_disable();
        esp_bt_controller_deinit();
        return err;
    }
    err = esp_bluedroid_enable();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid enable failed: %s", esp_err_to_name(err));
        esp_bluedroid_deinit();
        esp_bt_controller_disable();
        esp_bt_controller_deinit();
        return err;
    }

    esp_bt_gap_register_callback(gap_cb);
    esp_bt_gap_set_device_name(s_device_name);

    /* 无屏幕键盘的从设备角色：Just Works（SSP），legacy PIN 回 0000。 */
    esp_bt_sp_param_t sp_param = ESP_BT_SP_IOCAP_MODE;
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    esp_bt_gap_set_security_param(sp_param, &iocap, sizeof(iocap));
    esp_bt_pin_type_t pin_type = ESP_BT_PIN_TYPE_VARIABLE;
    esp_bt_pin_code_t pin_code;
    memset(pin_code, 0, sizeof(pin_code));
    esp_bt_gap_set_pin(pin_type, 0, pin_code);

    /* 让策略先注册 A2DP/AVRCP 回调（顺序与拆分前一致：注册在 profile
       init 之前），再初始化 profile。注册失败必须返回失败：否则会继续用
       一个没有 A2DP 回调的协议栈，UI 却显示蓝牙已开启。 */
    if (s_hooks != NULL && s_hooks->register_callbacks != NULL) {
        err = s_hooks->register_callbacks();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register profile callbacks failed: %s", esp_err_to_name(err));
            esp_bluedroid_disable();
            esp_bluedroid_deinit();
            esp_bt_controller_disable();
            esp_bt_controller_deinit();
            s_hooks = NULL;
            return err;
        }
    }

    /* AVRCP CT：Source 用它同步耳机音量与播放控制。 */
    err = esp_avrc_ct_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "avrc ct init failed: %s", esp_err_to_name(err));
        esp_bluedroid_disable();
        esp_bluedroid_deinit();
        esp_bt_controller_disable();
        esp_bt_controller_deinit();
        s_hooks = NULL;
        return err;
    }

    /* A2DP 回调与数据回调由策略在 register_callbacks 里注册好，这里只做
       Source profile init。 */
    err = esp_a2d_source_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "a2d source init failed: %s", esp_err_to_name(err));
        esp_avrc_ct_deinit();
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_bluedroid_disable();
        esp_bluedroid_deinit();
        esp_bt_controller_disable();
        esp_bt_controller_deinit();
        s_hooks = NULL;
        return err;
    }

    s_up = true;
    ESP_LOGI(TAG, "stack up (source, name \"%s\")", s_device_name);

    /* 给 profile 一点初始化时间（异步事件），调用方随后设置扫描模式 */
    vTaskDelay(pdMS_TO_TICKS(300));
    return ESP_OK;
}

void bt_stack_stop(void)
{
    if (!s_up) {
        return;
    }

    /* ⚠ 关 host 之前必须**等两个 profile 都真正 deinit 完**。
       esp_a2d_source_deinit() 只是向 BTC 任务异步投递请求；如果 A2DP 还在
       连接/关闭流程，BTC 会先挂起 g_a2dp_source_ongoing_deinit，等 AV 状态机
       回到 IDLE 后才释放资源。此前固定 delay(300ms) 就关 host，实测连接中
       关蓝牙时异步清理来不及执行，重开时依次报：
         a2d register callback failed: ESP_ERR_INVALID_STATE
         a2d source init failed: ESP_ERR_INVALID_STATE
         source SBC/AAC SEP register: ESP_ERR_INVALID_STATE
       于是开关显示已开却无法连接。这里轮询 profile 状态，确认 A2DP Source
       已释放（a2d_src_inited=false）再关闭 Bluedroid。 */
    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) {
        esp_err_t err = esp_avrc_ct_deinit();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "avrc ct deinit: %s", esp_err_to_name(err));
        }
        err = esp_a2d_source_deinit();
        if (err == ESP_OK) {
            TickType_t start = xTaskGetTickCount();
            esp_a2d_profile_status_t prof = {0};
            bool released = false;
            while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(3000)) {
                memset(&prof, 0, sizeof(prof));
                if (esp_a2d_get_profile_status(&prof) == ESP_OK && !prof.a2d_src_inited) {
                    released = true;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            if (!released) {
                ESP_LOGE(TAG, "a2dp source deinit timeout (inited=%d)",
                         (int)prof.a2d_src_inited);
            }
        } else {
            ESP_LOGW(TAG, "a2d source deinit: %s", esp_err_to_name(err));
        }
    }

    esp_bluedroid_disable();
    esp_bluedroid_deinit();
    esp_bt_controller_disable();
    esp_bt_controller_deinit();

    s_up = false;
    s_hooks = NULL;
    ESP_LOGI(TAG, "stack down");
}

void bt_stack_set_device_name(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return;
    }
    snprintf(s_device_name, sizeof(s_device_name), "%s", name);
    if (s_up) {
        esp_bt_gap_set_device_name(s_device_name);
    }
}

void bt_stack_set_scan_mode(bool connectable, bool discoverable)
{
    if (!s_up) {
        return;
    }
    esp_bt_discovery_mode_t disc = discoverable ? ESP_BT_GENERAL_DISCOVERABLE
                                                : ESP_BT_NON_DISCOVERABLE;
    esp_bt_connection_mode_t conn = connectable ? ESP_BT_CONNECTABLE
                                                : ESP_BT_NON_CONNECTABLE;
    esp_bt_gap_set_scan_mode(conn, disc);
}
