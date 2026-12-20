// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/system/usb_device.h"

#include "core/system/usb_trace.h"

#include "esp_log.h"
#include "tinyusb.h"

static const char *TAG = "usb_device";

static usb_device_mode_t s_mode = USB_DEVICE_MODE_NONE;

esp_err_t usb_device_install(usb_device_mode_t mode, const tinyusb_config_t *cfg)
{
    if (mode == USB_DEVICE_MODE_NONE) {
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_mode != USB_DEVICE_MODE_NONE) {
        ESP_LOGW(TAG, "already installed as %s, refuse %d",
                 usb_device_mode_name(), (int)mode);
        return ESP_ERR_INVALID_STATE;
    }

    /* TinyUSB 设备栈只能安装一次：PHY/后台任务/端点都由它持有，没有可靠的
       uninstall 路径（本机未验证）。模式一旦确定就跑到重启为止。 */
    esp_err_t err = tinyusb_driver_install(cfg);
    if (err != ESP_OK) {
        usb_trace_add(USB_TRACE_INSTALL_FAIL, (uint16_t)(uint8_t)err);
        ESP_LOGE(TAG, "tinyusb_driver_install(%d) failed: %s", (int)mode,
                 esp_err_to_name(err));
        return err;
    }
    s_mode = mode;
    usb_trace_add(USB_TRACE_INSTALL_OK, (uint16_t)mode);
    ESP_LOGI(TAG, "TinyUSB installed as %s", usb_device_mode_name());
    return ESP_OK;
}

usb_device_mode_t usb_device_mode(void)
{
    return s_mode;
}

bool usb_device_installed(void)
{
    return s_mode != USB_DEVICE_MODE_NONE;
}

const char *usb_device_mode_name(void)
{
    switch (s_mode) {
    case USB_DEVICE_MODE_MSC: return "msc";
    case USB_DEVICE_MODE_UAC: return "uac";
    default: return "none";
    }
}
