// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/system/usb_trace.h"

#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* idfc quickconfig：`idfc build -qc USB_TRACE` 才启用（见 idfc_buildconfig.json） */
#if defined(__has_include)
#  if __has_include("idfc_quickconfig.h")
#    include "idfc_quickconfig.h"
#  endif
#endif
#ifndef QCONF_USB_TRACE
#define QCONF_USB_TRACE 0
#endif

static const char *TAG = "usbtrace";

#if QCONF_USB_TRACE

/* 96 条足够覆盖"插入 → 枚举 → 一次播放"的全部关键节点 */
#define USB_TRACE_N 96

/* RTC 不初始化内存：软件复位/看门狗复位都保留，只有掉电才丢。
   magic 用来分辨"上电后的垃圾数据"和"上次运行留下的轨迹"。 */
#define USB_TRACE_MAGIC 0x55534254u   /* "USBT" */

typedef struct {
    uint32_t magic;
    uint16_t head;      /* 下一条写入位置 */
    uint16_t count;     /* 已写入条数（≤ USB_TRACE_N） */
    uint32_t tick[USB_TRACE_N];   /* ms（xTaskGetTickCount） */
    uint16_t arg[USB_TRACE_N];
    uint8_t code[USB_TRACE_N];
} usb_trace_buf_t;

static RTC_NOINIT_ATTR usb_trace_buf_t s_trace;

static const char *code_name(uint8_t code)
{
    switch (code) {
    case USB_TRACE_INSTALL_OK:   return "INSTALL_OK";
    case USB_TRACE_INSTALL_FAIL: return "INSTALL_FAIL";
    case USB_TRACE_MOUNT:        return "MOUNT";
    case USB_TRACE_UMOUNT:       return "UMOUNT";
    case USB_TRACE_SET_ITF:      return "SET_ITF";
    case USB_TRACE_CLOSE_EP:     return "CLOSE_EP";
    case USB_TRACE_GET_CUR:      return "GET_CUR";
    case USB_TRACE_GET_UNKNOWN:  return "GET_UNKNOWN";
    case USB_TRACE_SET_CUR:      return "SET_CUR";
    case USB_TRACE_SET_UNKNOWN:  return "SET_UNKNOWN";
    case USB_TRACE_STREAM_ON:    return "STREAM_ON";
    case USB_TRACE_FIRST_PCM:    return "FIRST_PCM";
    case USB_TRACE_PCM_PEAK:     return "PCM_PEAK";
    case USB_TRACE_PCM_ALIGN:    return "PCM_ALIGN";
    case USB_TRACE_PCM_LEVEL:    return "PCM_LEVEL";
    case USB_TRACE_FIFO_MIN:     return "FIFO_MIN";
    case USB_TRACE_SHORT_SEC:    return "SHORT_SEC";
    case USB_TRACE_UAC_START:    return "UAC_START";
    case USB_TRACE_AUDIO_START:  return "AUDIO_START";
    case USB_TRACE_PLAY_TASK:    return "PLAY_TASK";
    default:                     return "?";
    }
}

void usb_trace_add(uint8_t code, uint16_t arg)
{
    if (s_trace.magic != USB_TRACE_MAGIC) {
        /* 上电后的第一次：清空并打上标记 */
        s_trace.magic = USB_TRACE_MAGIC;
        s_trace.head = 0;
        s_trace.count = 0;
    }
    const uint16_t i = s_trace.head;
    s_trace.tick[i] = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    s_trace.arg[i] = arg;
    s_trace.code[i] = code;
    s_trace.head = (uint16_t)((i + 1) % USB_TRACE_N);
    if (s_trace.count < USB_TRACE_N) {
        s_trace.count++;
    }
}

void usb_trace_dump(void)
{
    if (s_trace.magic != USB_TRACE_MAGIC || s_trace.count == 0) {
        return;
    }
    ESP_LOGW(TAG, "=== 上次运行的 USB 轨迹（%u 条，串口死掉期间记的）===",
             (unsigned)s_trace.count);
    /* 从最老的一条开始（环形缓冲） */
    uint16_t start = (uint16_t)((s_trace.head + USB_TRACE_N - s_trace.count) % USB_TRACE_N);
    for (uint16_t n = 0; n < s_trace.count; n++) {
        const uint16_t i = (uint16_t)((start + n) % USB_TRACE_N);
        ESP_LOGW(TAG, "  +%6u ms  %-12s arg=%u",
                 (unsigned)s_trace.tick[i], code_name(s_trace.code[i]),
                 (unsigned)s_trace.arg[i]);
    }
    ESP_LOGW(TAG, "=== USB 轨迹结束 ===");
    /* 打过一次就清掉，避免每次开机都重复 */
    s_trace.magic = 0;
    s_trace.count = 0;
}

#else  /* !QCONF_USB_TRACE */

void usb_trace_add(uint8_t code, uint16_t arg)
{
    (void)code;
    (void)arg;
}

void usb_trace_dump(void)
{
}

#endif /* QCONF_USB_TRACE */
