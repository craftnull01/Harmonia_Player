#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file default_cover.h
 * @brief 默认封面：Flash 里只存 2bit 索引色素材（约 52KB）
 *
 * 2026-11-17 起不再编入 423KB 的 RGB565 素材（原 default_cover_flash.c 已删除）：
 *   - Flash 里只有 `default_cover`（2bit 索引色，约 52KB，**始终编译**）；
 *   - **开机屏（boot_splash）用索引色**（`DEFAULT_COVER_IMG`）；
 *   - **"正在播放"页的默认封面用 RGB565**（`default_cover_img()`）：2bit 索引色
 *     在 LVGL 里要逐像素查表，渲染慢；RGB565 走快速路径。
 *   - RGB565 图由 main.c 在 `system_font_init()` **之前**预生成
 *     （`default_cover_img()` 首次调用）——font 分区的 flash mmap 会干扰
 *     XIP-from-PSRAM 的 `.rodata` 映射，之后再在开机早期大量写 PSRAM 会触发
 *     access fault；mmap 之前生成则稳定。详见
 *     ideas_and_exps/S31_RANDOM_ACCESS_FAULT.md §6。
 */

/** 2bit 索引色版默认封面素材（始终编译，约 52KB；开机屏用） */
extern const lv_image_dsc_t default_cover;

/**
 * @brief 默认封面（RGB565，PSRAM，首次调用时生成；失败回退索引色原图）
 * @return 可直接用于 lv_image_set_src 的图片描述符（静态生命周期）
 *
 * ⚠ 首次调用会分配 423KB PSRAM 并展开（约 15ms）。**只能在 main.c 的
 *   `system_font_init()` 之前提前生成**；生成后其他调用点 O(1) 返回。
 *   不要在开机屏路径直接触发首次生成（那会把生成时刻拖到 font mmap 之后）。
 */
const lv_image_dsc_t *default_cover_img(void);

/** 开机屏用的索引色默认封面（boot_splash 专用；播放页请用 default_cover_img()） */
#define DEFAULT_COVER_IMG (&default_cover)

#ifdef __cplusplus
}
#endif
