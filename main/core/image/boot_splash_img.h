// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

/*******************************************************************************
 * boot_splash_img.h
 * 开机画面：从 TF 卡读取 /sdcard/pic/startup.jpg（或 pic 目录下第一张 JPG/JPEG）。
 *
 * ⚠ 开机图片**必须使用 JPG 格式**（.jpg / .jpeg）。优先 startup.jpg，其次
 * startup.jpeg，再其次 pic 目录下按名字排序第一张 JPG。
 *
 * 解码后交给 cover_jpeg_decode_fit()（优先硬件 JPEG 解码器，失败退回软件），
 * 并等比缩放到 ≤460×460 RGB565。每次开机只加载一次，更换 TF 卡上的图片后
 * 重启即可生效。
 ******************************************************************************/
#ifndef BOOT_SPLASH_IMG_H
#define BOOT_SPLASH_IMG_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 取开机画面图片描述符（首次调用时读卡 + 解码，之后 O(1) 返回）
 *
 * @return 成功返回静态描述符（像素缓冲常驻 PSRAM）；卡未挂载 / 文件不存在 /
 *         解码失败返回 NULL（调用方保持黑屏并正常开机）
 *
 * 只支持 JPG/JPEG。图片不要求正好 460×460：会等比缩小到 ≤460×460 后居中显示。
 * 开机图片不是 460×460 时，等比缩放到能完整放进 460×460 并居中。
 *
 * ⚠ 必须在 sd_card_init() 与 lv_init() 之后调用（boot_flow 在持有 LVGL 锁时
 *   调用）；常驻占用约 423KB PSRAM（JPEG 解码缓冲另按 MCU 对齐分配）。
 */
const lv_image_dsc_t *boot_splash_img_get(void);

#ifdef __cplusplus
}
#endif

#endif /* BOOT_SPLASH_IMG_H */
