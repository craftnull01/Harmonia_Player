#include "core/image/default_cover.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "default_cover";

/* 默认封面运行时 RGB565 版（见 ideas_and_exps/DEFAULT_COVER_RGB565_INVESTIGATION.md）：
   把 default_cover.c 里的 2bit 索引色素材（约 52KB）展开成 460×460 RGB565
   放进 PSRAM，避免 release 额外编入 423KB 的 RGB565 素材。
   用途：2bit 索引色在 LVGL 里要逐像素查表、渲染慢，所以"正在播放"页的默认
   封面用这里生成的 RGB565（快速路径）；开机屏仍用索引色素材。

   ⚠ 生成时机（2026-11-20 定稿）：**main.c 在 `system_font_init()` 之前**
   预生成（font 分区 mmap 尚未建立）；生成时**直接读 .rodata 索引素材**展开，
   不再先 memcpy 副本。2026-11-17 的"font mmap 干扰 XIP / 必须拷副本 /
   128KB 垫片"都是 XIP 段尾 gap 池根因未坐实时期的 workaround；gap 池修掉后
   垫片与 memcpy 一并移除（8/8 次开机 + monkey 3 轮稳定，见
   XIP_FROM_PSRAM.md §4.3）。分配方式沿用普通 malloc + 手动 64B 对齐。 */

#define DEFAULT_COVER_W             460
#define DEFAULT_COVER_H             460
#define DEFAULT_COVER_STRIDE        (DEFAULT_COVER_W * 2)
#define DEFAULT_COVER_BYTES         (DEFAULT_COVER_STRIDE * DEFAULT_COVER_H)
#define DEFAULT_COVER_ALIGN         64
/* 分配长度按 64B（L1 cache line）向上取整：PPA 混合对 PSRAM 源图做 cache
   同步时长度取 ALIGN_UP(pic_w × pic_h × 2)，460×460×2 = 423200 → 423232。
   缓冲若只分配 423200，msync 会越过尾部 32B。 */
#define DEFAULT_COVER_ALLOC         ((DEFAULT_COVER_BYTES + DEFAULT_COVER_ALIGN - 1) \
                                     & ~(DEFAULT_COVER_ALIGN - 1))
#define DEFAULT_COVER_PALETTE_N     4   /* 2bit 索引色 = 4 个颜色索引 */
#define DEFAULT_COVER_PALETTE_BYTES (DEFAULT_COVER_PALETTE_N * 4)  /* 每项 lv_color32_t */

static lv_image_dsc_t s_rgb_dsc;
static uint8_t *s_raw;   /* 普通 malloc 返回的原始指针（手动 64B 对齐前） */
static int s_state;   /* 0 = 未生成；1 = 已生成；-1 = 生成失败（用索引图兜底） */

/* lv_color32_t 在内存里的布局是 b, g, r, a（见 LVGL 9 lv_color.h），
   这里转成 LVGL 渲染用的本机字节序 RGB565。 */
static uint16_t palette_entry_to_rgb565(const uint8_t *entry)
{
    return lv_color_to_u16(lv_color_make(entry[2], entry[1], entry[0]));
}

static bool build_rgb565(void)
{
    /* 分配方式沿用 2026-11-17 A/B 对照结论（见 DEFAULT_COVER_RGB565_INVESTIGATION.md §7）：
       用普通 malloc + 手动 64B 对齐（aligned_alloc 路径在当时不稳定；gap 池
       修复后未再回头对照，保留现状即可）。
       s_raw 保存普通 malloc 的原始指针（释放必须 free s_raw，不能 free 对齐后的像素指针）。 */
    const uint32_t alloc_bytes = DEFAULT_COVER_ALLOC + DEFAULT_COVER_ALIGN - 1;
    uint8_t *raw = heap_caps_malloc(alloc_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw == NULL) {
        ESP_LOGW(TAG, "PSRAM alloc %u B failed, fallback to indexed cover",
                 (unsigned)alloc_bytes);
        return false;
    }
    uint8_t *pixels = (uint8_t *)(((uintptr_t)raw + (DEFAULT_COVER_ALIGN - 1))
                                  & ~(uintptr_t)(DEFAULT_COVER_ALIGN - 1));
    s_raw = raw;

    /* 素材直接从 .rodata 读：
       2026-11-17 曾要求"先把索引素材整块 memcpy 到 PSRAM 副本再展开"，
       因为当时"读 52KB .rodata + 写 PSRAM"的高强度交替会随机 access fault；
       2026-11-20 根因（XIP 段尾 gap 池）修掉后，直接读 .rodata 已验证稳定
       （8/8 次开机 + monkey 3 轮），副本与 128KB 垫片一并移除。 */
    const uint32_t stride = default_cover.header.stride;
    const uint8_t *src = default_cover.data;

    /* 调色板在素材数据最前面（4 项，每项 4 字节），之后是打包的 2bit 索引 */
    uint16_t palette[DEFAULT_COVER_PALETTE_N];
    for (int i = 0; i < DEFAULT_COVER_PALETTE_N; i++) {
        palette[i] = palette_entry_to_rgb565(src + i * 4);
    }

    const uint8_t *indexed = src + DEFAULT_COVER_PALETTE_BYTES;
    uint16_t *out = (uint16_t *)pixels;

    for (uint32_t y = 0; y < DEFAULT_COVER_H; y++) {
        const uint8_t *row = indexed + y * stride;
        for (uint32_t x = 0; x < DEFAULT_COVER_W; x++) {
            /* I2 的字节内布局：每字节 4 像素，MSB 在前
               （与 LVGL bin_decoder 的 decode_indexed_line 一致） */
            uint8_t idx = (uint8_t)((row[x >> 2] >> (6 - 2 * (x & 3))) & 0x03);
            out[y * DEFAULT_COVER_W + x] = palette[idx];
        }
    }

    memset(&s_rgb_dsc, 0, sizeof(s_rgb_dsc));
    s_rgb_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_rgb_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_rgb_dsc.header.flags = 0;
    s_rgb_dsc.header.w = DEFAULT_COVER_W;
    s_rgb_dsc.header.h = DEFAULT_COVER_H;
    s_rgb_dsc.header.stride = DEFAULT_COVER_STRIDE;
    s_rgb_dsc.data_size = DEFAULT_COVER_BYTES;
    s_rgb_dsc.data = pixels;
    return true;
}

const lv_image_dsc_t *default_cover_img(void)
{
    /* ⚠ 2026-12-05 真机结论：本函数**必须在 lv_init()（lvgl_port_init）之后**调用。
       提前调用（例如挪到 display_init 之前）会引发 Core1 随机 Store/Load access
       fault，崩溃点每次不同（memset 封面像素 / 写任务栈 / mp3 解码……）。
       根因指向 S31 双核分支预测/cache 竞态：UI 创建读 flash 映射字形 + 另一核
       在 PSRAM 解码时，投机取指跨到不可访问/变化的映射。详见
       ideas_and_exps/BOOT_TIME_OPTIMIZATION.md §11。
       用断言把顺序钉死：以后有人再挪动会立刻在调用点失败，而不是几秒后随机崩溃。 */
    assert(lv_is_initialized() &&
           "default_cover_img() must be called after lv_init()");

    if (s_state == 0) {
        const int64_t t0 = esp_timer_get_time();
        if (build_rgb565()) {
            s_state = 1;
            ESP_LOGI(TAG, "default cover: %dx%d RGB565 generated in PSRAM "
                     "(%u B pixels / %u B alloc, %lld us)",
                     DEFAULT_COVER_W, DEFAULT_COVER_H, (unsigned)DEFAULT_COVER_BYTES,
                     (unsigned)DEFAULT_COVER_ALLOC, esp_timer_get_time() - t0);
        } else {
            s_state = -1;
        }
    }
    return (s_state > 0) ? &s_rgb_dsc : &default_cover;
}
