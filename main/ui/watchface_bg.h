#pragma once

#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* EVA 时钟表盘三张 460×460 背景（JPEG 压缩，运行时用 cover_jpeg 解码为 RGB565） */
typedef struct {
    const uint8_t *data;   /* JPEG 数据（flash .rodata） */
    uint32_t size;         /* JPEG 字节数 */
} watchface_bg_asset_t;

extern const watchface_bg_asset_t watchface_bg_normal;
extern const watchface_bg_asset_t watchface_bg_emergency;
extern const watchface_bg_asset_t watchface_bg_awakening;

#ifdef __cplusplus
}
#endif
