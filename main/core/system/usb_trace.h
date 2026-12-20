// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file usb_trace.h
 * @brief USB 设备栈事件轨迹（快速落到 RTC 不初始化内存，下次开机打出来）
 *
 * 为什么需要它：这块板子的 **USB-C 与串口（USB-Serial-JTAG）共用一组引脚**
 * （反插是串口、正插是 USB OTG，见 partitions.csv 的 coredump 注释）。
 * 一旦进入 USB 声卡模式，串口立刻消失，枚举期间的所有 ESP_LOG 全部丢失；
 * 而这类"电脑端认不出设备"的问题恰恰全发生在那一小段时间里。
 *
 * 做法：把关键事件写进 `RTC_NOINIT_ATTR` 的环形缓冲（掉电才丢，软件复位
 * 保留），下次开机由 `usb_trace_dump()` 一次打到串口。
 * 只在 `idfc build -qc USB_TRACE` 的构建里生效（`QCONF_USB_TRACE`），
 * 普通构建里两个函数都是空操作，不占代码/内存。
 */

/* 事件码（`arg` 的含义见各枚举注释） */
typedef enum {
    USB_TRACE_INSTALL_OK = 1,   /* arg = usb_device_mode_t */
    USB_TRACE_INSTALL_FAIL,     /* arg = esp_err_t（截断到 8 位） */
    USB_TRACE_MOUNT,            /* arg = 0 全速 / 1 高速（TINYUSB_EVENT_ATTACHED） */
    USB_TRACE_UMOUNT,           /* arg = 0 */
    USB_TRACE_SET_ITF,          /* arg = alt（tud_audio_set_itf_cb） */
    USB_TRACE_CLOSE_EP,         /* arg = 0（tud_audio_set_itf_close_ep_cb） */
    USB_TRACE_GET_CUR,          /* arg = 控制选择子（已处理并回复） */
    USB_TRACE_GET_UNKNOWN,      /* arg = 控制选择子（返回 false → STALL） */
    USB_TRACE_SET_CUR,          /* arg = 控制选择子（已处理） */
    USB_TRACE_SET_UNKNOWN,      /* arg = 控制选择子（返回 false → STALL） */
    USB_TRACE_STREAM_ON,        /* arg = 首次进入 streaming 的标号（1） */
    USB_TRACE_FIRST_PCM,        /* arg = 首块帧数 */
    USB_TRACE_PCM_PEAK,         /* arg = 首块样本峰值 >> 16（判对齐用） */
    USB_TRACE_PCM_ALIGN,        /* arg = 判定结果：0 左对齐 / 1 右对齐 / 2 满 32 位 */
    USB_TRACE_PCM_LEVEL,        /* arg = 每秒最大块峰值（0..65535 = 0..满幅） */
    USB_TRACE_FIFO_MIN,         /* arg = 每秒 USB OUT FIFO 最低水位（帧） */
    USB_TRACE_SHORT_SEC,        /* arg = 每秒 I2S 短写/超时次数增量（DAC 欠载证据） */
    USB_TRACE_UAC_START,        /* arg = usb_uac_result_t */
    USB_TRACE_AUDIO_START,      /* arg = audio_pcm_start 的 esp_err_t */
    USB_TRACE_PLAY_TASK,        /* arg = 播放任务启动 */
    USB_TRACE_MAX
} usb_trace_code_t;

/** 记一条事件（未启用 USB_TRACE 时是空操作） */
void usb_trace_add(uint8_t code, uint16_t arg);

/** 若上次运行留过轨迹则打印到当前控制台并清空（未启用时是空操作） */
void usb_trace_dump(void);

#ifdef __cplusplus
}
#endif
