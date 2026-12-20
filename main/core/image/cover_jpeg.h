#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief JPEG 封面解码（ESP32-S31 硬件 JPEG 解码器 → 失败退回 esp_jpeg/tjpgd）
 *
 * 上位机 .npd 里存放的是 460x460 的 JPEG（黑底居中），本模块将其解码为
 * RGB565 像素缓冲并封装成 lv_image_dsc_t，可直接 lv_image_set_src 显示。
 * 也用于音频内嵌 / 目录封面（core/music/cover_art）：尺寸不固定（常见
 * 500x500 ~ 3000x3000）。这类图**必须等比缩到屏幕以内**再交给全屏封面控件，
 * 否则会被居中裁切（只看到中间一块）。缩放由 cover_jpeg_decode_fit() 完成：
 * 两轴同一系数、缩小走区域平均、放大走双线性，解码阶段还会先挑软件解码的
 * 1/2、1/4 档，既省 PSRAM 又避免"先解小再放大"的模糊。
 *
 * 两条解码路径（`CONFIG_UI_COVER_HW_JPEG` 控制，见 main/Kconfig.projbuild）：
 *   - **硬件（默认）**：esp_driver_jpeg，DMA2D 直写 PSRAM，460x460 实测
 *     10ms 量级；引擎懒创建一次后常驻（只占几 KB 内部 RAM）。
 *     详细设计与踩坑见 ideas_and_exps/COVER_JPEG_HW.md。
 *   - **软件（兜底）**：esp_jpeg/tjpgd，460x460 约 100~300ms。硬件路径创建
 *     失败或单次解码失败时自动走这条，封面不会因为硬件出问题而消失。
 * 两条路径的输出格式完全一致：RGB565 小端、**紧凑 stride**（= 宽 × 2B）。
 *
 * ⚠ 即使走硬件，解码也在毫秒级但仍需放到后台任务：调用点必须
 *   在 cover_load 任务（Core1）里，完成后持 LVGL 锁再更新 UI，
 *   禁止在 LVGL 任务/回调中直接调用。
 *
 * ⚠ RGB565 字节序（LVGL 9 迁移后）：输出为**本机小端** RGB565，
 *   即 LVGL 9 渲染缓冲的原生字节序。v8 时代这里输出"高字节在前"以匹配
 *   CONFIG_LV_COLOR_16_SWAP=y；v9 移除了该配置项，改由移植层在 flush 回调里
 *   对整块缓冲调用 lv_draw_sw_rgb565_swap()（见 core/ui/lvgl_port.c）。
 */

/**
 * @brief 解码 JPEG 数据为 LVGL RGB565 图片
 *
 * @param jpeg JPEG 数据（可位于 PSRAM）
 * @param len  JPEG 数据长度
 * @param out  输出图片描述符（成功时 data 指向新分配的像素缓冲，
 *             用完必须调 cover_jpeg_free 释放）
 * @return ESP_OK 成功；参数非法 / 解码失败 / 内存不足返回错误码
 */
esp_err_t cover_jpeg_decode(const uint8_t *jpeg, uint32_t len, lv_image_dsc_t *out);

/**
 * @brief 解码 JPEG 封面并等比缩放到"完整装进 max_w × max_h"
 *
 * 与 cover_jpeg_decode() 的唯一区别是解码后多一步适配缩放：
 *   - 两轴用**同一个**缩放系数（取先到边的那一轴），所以画面绝不变形；
 *   - 大于目标框：缩小（区域平均，避免细纹摩尔纹）；
 *   - 小于目标框：放大到贴合（双线性，避免小图只占屏幕中间一小块）；
 *   - 解码尺寸已与目标相同：不缩放、不额外分配/拷贝。
 *
 * 产物直接交给正在播放页的全屏图片控件 + lv_image_set_inner_align(CENTER)：
 * 图在 1:1 绘制下**完整显示**、居中、多余区域露出页面底色，不再裁切。
 * 缩放只在封面任务（Core1）里做一次，UI 绘制路径不需要 LVGL 的图像变换
 * （那会让每帧重绘都做软件缩放，滑动/渐显时掉帧）。
 *
 * @param jpeg  JPEG 数据（可位于 PSRAM）
 * @param len   JPEG 数据长度
 * @param max_w 目标框宽（像素，通常传 EXAMPLE_LCD_H_RES；0 = 不限制）
 * @param max_h 目标框高（像素，通常传 EXAMPLE_LCD_V_RES；0 = 不限制）
 * @param out   输出图片描述符（成功时 data 指向新分配的像素缓冲，
 *              用完必须调 cover_jpeg_free 释放）
 * @return ESP_OK 成功；参数非法 / 解码失败 / 内存不足返回错误码
 *         （缩放阶段内存不足时保留原尺寸图片并打 WARN，仍返回 ESP_OK）
 */
esp_err_t cover_jpeg_decode_fit(const uint8_t *jpeg, uint32_t len,
                                uint32_t max_w, uint32_t max_h,
                                lv_image_dsc_t *out);

/**
 * @brief 释放 cover_jpeg_decode / cover_jpeg_decode_fit 分配的图片
 *        （安全；img 可为 NULL 或全零）
 */
void cover_jpeg_free(lv_image_dsc_t *img);

#ifdef __cplusplus
}
#endif
