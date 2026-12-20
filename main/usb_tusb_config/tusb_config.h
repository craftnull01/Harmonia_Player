// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

/*
 * 本项目自己的 TinyUSB 配置（overlay）—— 2026-11-24 起取代
 * `patches/esp_tinyusb_uac/include/tusb_config.h`（整份文件回写补丁）。
 *
 * 为什么需要 overlay：
 *   `CFG_TUD_AUDIO*` 是一大组**编译期**参数（通道数/位深/EP 大小/FIFO 深度/
 *   反馈方法），esp_tinyusb 的 Kconfig 没法表达，它只覆盖 CDC/MSC/MTP/HID/
 *   MIDI/VENDOR/DFU/BTH/NET（**没有 AUDIO**）。而 `tusb_config.h` 本来就是
 *   "由上层提供给 tinyusb 组件"的：esp_tinyusb 自己的 CMakeLists 就是
 *   ```
 *   idf_component_get_property(tusb_lib ${tinyusb_name} COMPONENT_LIB)
 *   target_include_directories(${tusb_lib} PRIVATE "include")
 *   ```
 *   （Espressif 的 usb_device_uac、oto-clock 也都用同一招把自己那份注入进去）。
 *
 * 做法：
 *   `#include_next "tusb_config.h"` 先吃进 esp_tinyusb 组件自带的那份
 *   （拿到 CFG_TUD_MSC / PHY / 任务 / 描述符等既有配置），再追加本项目的
 *   UAC2 段。`main/CMakeLists.txt` 会把本目录以 `BEFORE PRIVATE` 注入
 *   `espressif__tinyusb`、`espressif__esp_tinyusb` 和 main 三个目标的最前面，
 *   保证三者看到的是同一份配置。
 *
 * 好处（对比整份文件回写补丁）：
 *   · 不再修改 `managed_components/`（升级 esp_tinyusb 不会被覆盖）；
 *   · 上游 `tusb_config.h` 新增的配置项自动继承，不需要每次升级都 diff 回填；
 *   · 不需要 `idfc build --reconfigure` 才生效（除非改本文件路径/CMake）。
 *
 * ⚠ 升级 esp_tinyusb 后要复查：上游若有与 UAC 冲突的新默认值（例如自己打开
 *   CFG_TUD_AUDIO 或改了 MSC 缓冲），这里的追加段要相应调整。
 */
#pragma once

/* 先吃进 esp_tinyusb 组件自带的那份（include_next：从"找到本文件的下一个
   目录"继续找同名头，即 managed_components/espressif__esp_tinyusb/include/） */
#include_next "tusb_config.h"

/* ==================================================================== */
/* 【本项目追加】USB Audio Class 2.0（里世界「USB 声卡」，2026-11）        */
/* -------------------------------------------------------------------- */
/* 参数（与 ideas_and_exps/INNER_WORLD_DAC.md 对应）：                    */
/*   · 扬声器（host→device，RX）立体声，48 kHz，24 bit 有效位装在 32 bit   */
/*     子槽里（bSubslotSize=4 / bBitResolution=24；主机实际按左对齐发，     */
/*     转换见 core/system/usb_uac.c 的自动判定）                           */
/*   · 不使用麦克风（N_CHANNELS_TX 不定义 = 0）                            */
/*   · 异步端点 + feedback（FIFO_COUNT 方法）：主机按本机 FIFO 水位调整速率 */
/*   · 端点大小：FS 每 1 ms 一个包（392 B），HS 每 125 us 一个包（56 B）；   */
/*     两种速度各准备一份配置描述符（见 core/system/usb_uac.c）            */
/* ==================================================================== */
#define CFG_TUD_AUDIO                       1

#define CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX  2
#define CFG_TUD_AUDIO_FUNC_1_N_BYTES_PER_SAMPLE_RX  4   /* 24-bit in 32-bit slot */
#define CFG_TUD_AUDIO_FUNC_1_RESOLUTION_RX  24

/* 采样率只支持 48 kHz（UI 与设备端固定；主机侧 44.1k 音乐会由其重采样） */
#define CFG_TUD_AUDIO_FUNC_1_MAX_SAMPLE_RATE_FS  48000
#define CFG_TUD_AUDIO_FUNC_1_MAX_SAMPLE_RATE_HS  48000

/* 端点大小：FS 每 1 ms 一个包、HS 每 125 us 一个包。
   48 kHz × 2ch × 4B = 384 B/ms（FS） = 48 B/微帧（HS）；
   加 1 帧余量 → FS 49 帧×8B = 392 B，HS 7 帧×8B = 56 B。
   ⚠ 这里直接写字面量而不是 TUD_AUDIO_EP_SIZE 宏：tusb_config.h 是
   `tusb.h` 最先包含的头文件，此时 usbd.h 里的 TUD_AUDIO_EP_SIZE 还没定义。 */
#define CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_FS   392
#define CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_HS   56
#define CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX  392

/* 软件 FIFO（主机 OUT 数据先落这里，再由播放任务搬进 I2S）。
   8192 B = 1024 帧 = 21 ms @48k/8B：
   · 2026-11-24 实测 1568 B（196 帧 = 4 ms）时听感"细碎爆音"——缓冲太浅，
     主机包节奏/反馈环的抖动很容易把它顶到满或抽空，TinyUSB 的
     `tu_fifo_write_n()` 在满的时候只写进去一部分、**丢掉整段样本**（等间隔
     的细碎爆音正是这么来的）；
   · 2026-11-24 复测 **4096 B（512 帧 = 10.7 ms）仍会爆音**（约每秒 3~5 次），
     轨迹里 `FIFO_MIN` 在 137~259 帧之间摆动（1024 帧时稳定在 ~500），
     说明 10.7ms 余量还不够吸收主机包节奏 + 反馈环的过冲 → 最终定 8192；
   · FIFO_COUNT 反馈法的环增益是 `(max-nominal)/fifo_threshold`，缓冲越深
     增益越低，反馈环也更稳（见 TinyUSB audio_device.c 的 audiod_fb_params_prepare）。
   ⚠ 需与 usb_uac.c 里 `tud_audio_feedback_params_cb` 的 fifo_threshold 一致。 */
#define CFG_TUD_AUDIO_FUNC_1_EP_OUT_SW_BUF_SZ   8192

#define CFG_TUD_AUDIO_ENABLE_EP_OUT         1
#define CFG_TUD_AUDIO_ENABLE_FEEDBACK_EP    1
