// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

/*******************************************************************************
 * font_npf.c
 * NPF1 外置全字库加载器：mmap font 分区 → 填 lv_font_fmt_txt_dsc_t → 交给 LVGL 官方回调。
 *
 * ── 为什么 LVGL 9.4 能直接吃"预烘焙"的镜像 ────────────────────────────────
 * 9.4 的 fmt_txt 运行期只依赖三样东西（见 managed_components/lvgl__lvgl/src/font/
 * lv_font_fmt_txt.h）：
 *   1. `lv_font_fmt_txt_glyph_dsc_t`：LARGE=1 时是 16B 定长
 *      (u32 bitmap_index, u32 adv_w, u16 box_w, u16 box_h, i16 ofs_x, i16 ofs_y)，
 *      与 8.4 逐字段相同 → 可以在构建期按 LE 直接写进镜像（下面的 _Static_assert 锁死）；
 *   2. `lv_font_fmt_txt_cmap_t`：含 2 个指针，必须在 RAM 里 —— 我们只拷贝这
 *      一百多个结构体（183 个子表 ≈ 4.4KB），指针指向 mmap 区；
 *   3. 字形位图：PLAIN 格式下 `lv_font_get_bitmap_fmt_txt()` 把 bpp 位图
 *      **展开成 A8** 写进调用方给的 draw_buf（9.x 新增 stride/raw bitmap 后不再
 *      直接返回原指针），开销与内嵌位图字库完全相同；镜像里的位图按
 *      "逐字形字节对齐、无压缩、stride=0" 存放即可。
 * 差别只在结构体细节：9.4 的 dsc 多了 `stride` 字段（镜像里 stride=0，运行时显式
 * 置 0）、`lv_font_t` 多了 release_glyph/kerning/static_bitmap/user_data（memset 0
 * 即为默认行为）；cmap 的 range/list 长度仍是 u16（每子表 ≤65535，全字库最大
 * 20,902，安全）。本文件的字段偏移与镜像格式一一对应。
 *
 * ── 内存账 ────────────────────────────────────────────────────────────────
 * 非 XIP 构建：常驻 RAM ≈ sizeof(lv_font_t) + sizeof(lv_font_fmt_txt_dsc_t)
 *   + 4.4KB cmap 数组；4.4MB 位图与 538KB glyph_dsc 全在 Flash（只占 72 个
 *   64KB MMU 页）。
 * XIP-from-PSRAM 构建（CONFIG_SPIRAM_XIP_FROM_PSRAM）：镜像整块拷到 PSRAM
 *   （4.65MB），mmap 立刻解除——原因是有 flash mmap 时每次 flash 写都要关外部
 *   cache，而 .text/.rodata 已在 PSRAM，会让另一核直接 fault。详见
 *   ideas_and_exps/S31_RANDOM_ACCESS_FAULT.md。
 ******************************************************************************/

#include "font_npf.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "lvgl.h"

static const char *TAG = "font_npf";

/* ── NPF1 镜像布局（与 tools/font/bin_font_prebake.py 严格一致，全部小端）────────
 * 头 64B： +0 magic "NPF1" | +4 version u16 | +6 face_count u16 | +8 flags u16
 *          +10 max_face u16 | +12 crc32 u32 | +16 total_size u32
 *          +20 map_off u32（0=无）| +24 map_size u32 | +28 map_magic "GMP1"
 *          +32..+63 保留
 * face 48B：+0 size_px u16 | +2 bpp u8 | +3 cmap_num u8 | +4 flags u16
 *          +6 kern_class u8 | +8 glyph_count u32 | +12 dsc_off | +16 cmap_off
 *          +20 lists_off | +24 bitmap_off | +28 bitmap_size | +32 kern_off
 *          +36 line_height i16 | +38 base_line i16 | +40 subpx u8
 *          +41 underline_position i8 | +42 underline_thickness u8 | +44 kern_scale u16
 * cmap 20B：+0 range_start u32 | +4 range_length u16 | +6 glyph_id_start u16
 *          +8 unicode_list_off u32 | +12 glyph_id_ofs_off u32 | +16 list_length u16
 *          +18 type u8 */
#define NPF_HDR_SIZE      64
#define NPF_FACE_SIZE     48
#define NPF_CMAP_SIZE     20
#define NPF_OFF_MAGIC     0
#define NPF_OFF_VERSION   4
#define NPF_OFF_FACES     6
#define NPF_OFF_TOTAL     16
#define NPF_NO_OFFSET     0xFFFFFFFFu
#define NPF_FACE_BASE     NPF_HDR_SIZE

/* ── GMP1 替换规则段（可选；由 tools/font/npf_set_map.py 按
 *    spiffs/font_replacement.csv 生成）──────────────────────────────────────
 * 头里 +20/+24/+28 指向段；老镜像（无段）与老固件（不读）都保持原行为。
 * 段布局（4B 对齐）：+0 "GMP1" | +4 version u16 | +6 flags u16
 *   +8 default_gid u16 | +10 zero_gid u16（保留，0xFFFF=无）
 *   +12 range_count u16 | +14 repl_count u16 | +16 zero_count u16 | +18 保留
 *   +20 range_fallback[]        {lo u32, hi u32, gid u16, pad u16} 12B（lo 升序）
 *   ... character_replacement[] {from u32, gid u16, pad u16} 8B（from 升序）
 *   ... zero_range[]            {lo u32, hi u32} 8B（lo 升序） */
#define NPF_OFF_MAP_OFF   20
#define NPF_OFF_MAP_SIZE  24
#define NPF_OFF_MAP_MAGIC 28
#define NPF_MAP_MAGIC     "GMP1"
#define NPF_MAP_HDR       20
#define NPF_MAP_RANGE_REC 12
#define NPF_MAP_REPL_REC  8
#define NPF_MAP_ZERO_REC  8
#define NPF_MAP_NO_GID    0xFFFFu

/* XIP 构建下 font 镜像的加载方式（2026-11-20 定稿）：
 *   1 = flash mmap 常驻（不拷贝 PSRAM，字形按需读 flash cache）
 *   0 = 旧方案：mmap → 拷贝 PSRAM → munmap（占 4.65MB PSRAM、开机多 167ms）
 * 选 1 的依据：
 *   - S31 的 MMU 有 512 个 64KB 页，XIP（约 38 页）+ font（72 页）远未用满；
 *   - 省 4.65MB PSRAM，开机少一次 4.65MB memcpy（实测约 167ms）；
 *   - 2026-11-20 真机：monkey test 3 轮 + 连续切歌（含缺字曲目）/滑动/设置页稳定；
 *   - 历史 "M1/M2a mmap 常驻必崩" 的根因是 esp_psram 把 XIP 段尾 gap 池加进
 *     heap，被 mmap/munmap 动过页表后失效（已由 components/esp_psram fork 跳过），
 *     不是 mmap 本身。
 * 注意：mmap 常驻时 flash 写会 flush/关外部 cache，XIP 下写 NVS 期间另一颗核
 * 访问 PSRAM 有理论风险；若将来出现"拖音量/切配置槽位时 Core1 崩"，改回 0。 */
#define FONT_NPF_MMAP_RESIDENT 1

/* 离线写的 glyph_dsc 必须与 LVGL 的 LARGE 布局逐字节一致，否则字形全乱。
   任何一条变了都说明 LVGL 版本/编译选项漂移，必须重新预烘焙镜像。
   （NPF 的 LARGE 布局在 8.4 / 9.4 上一致，这也是本镜像能在两条分支间复用的前提。） */
_Static_assert(sizeof(lv_font_fmt_txt_glyph_dsc_t) == 16,
               "glyph_dsc size mismatch (check LV_FONT_FMT_TXT_LARGE / LVGL version)");
_Static_assert(offsetof(lv_font_fmt_txt_glyph_dsc_t, bitmap_index) == 0, "glyph_dsc layout changed");
_Static_assert(offsetof(lv_font_fmt_txt_glyph_dsc_t, adv_w) == 4, "glyph_dsc layout changed");
_Static_assert(offsetof(lv_font_fmt_txt_glyph_dsc_t, box_w) == 8, "glyph_dsc layout changed");
_Static_assert(offsetof(lv_font_fmt_txt_glyph_dsc_t, ofs_x) == 12, "glyph_dsc layout changed");
/* 镜像里的 cmap 记录固定 20B（见上方布局注释），运行时逐字段读进结构体，
   所以**不依赖** sizeof(lv_font_fmt_txt_cmap_t)（9.4 的 enum 对齐可能让它变 24B）。
   下面只锁"镜像格式要用到的两个字段偏移"，它们 8.4 / 9.4 相同。 */
_Static_assert(offsetof(lv_font_fmt_txt_cmap_t, unicode_list) == 8, "cmap layout changed");
_Static_assert(offsetof(lv_font_fmt_txt_cmap_t, list_length) == 16, "cmap layout changed");

/* 挂载结果（全部静态，常驻 RAM 只有这几百字节 + cmaps 数组） */
static lv_font_t s_font;
static lv_font_fmt_txt_dsc_t s_dsc;
static lv_font_fmt_txt_cmap_t *s_cmaps;
static const esp_partition_t *s_part;
static esp_partition_mmap_handle_t s_mmap_handle;
static const uint8_t *s_base;
#if CONFIG_SPIRAM_XIP_FROM_PSRAM
static uint8_t *s_copy;            /* XIP 构建：镜像的 PSRAM 副本（mmap 已解除） */
#endif
static uint32_t s_glyph_count;
static bool s_ready;
static esp_err_t s_last_err = ESP_ERR_INVALID_STATE;

/* ── 替换规则段（GMP1）的运行时视图 ───────────────────────────────────────── */
static const uint8_t *s_map_base;      /* 段起点（s_base + map_off） */
static const uint8_t *s_map_range;     /* range_fallback 表 */
static const uint8_t *s_map_repl;      /* character_replacement 表 */
static const uint8_t *s_map_zero;      /* 零宽区间表 */
static uint16_t s_map_range_count;
static uint16_t s_map_repl_count;
static uint16_t s_map_zero_count;
static uint16_t s_map_default_gid = NPF_MAP_NO_GID;
static lv_font_t s_repl_font;          /* 链尾哑字体：按规则返回替代字形 */
static lv_font_t s_mont_shim;          /* montserrat_24 的可写副本（链中间层） */

/* 小端读取（镜像与架构同序，但显式拼装可避免对齐假设，Xtensa 上也更快） */
static inline uint16_t npf_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t npf_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline int16_t npf_i16(const uint8_t *p)
{
    return (int16_t)npf_u16(p);
}

/* ── 替换规则执行器 ────────────────────────────────────────────────────────
 * 返回：-1 = 无规则；0 = 零宽（不占位）；>0 = 目标字形 gid。
 * 优先级与 generator（npf_set_map.py）一致：zero > repl > range > default。 */
static int32_t npf_map_lookup(uint32_t cp)
{
    if (s_map_base == NULL) {
        return -1;
    }

    /* 1. 零宽区间（条数少，线性即可） */
    for (uint16_t i = 0; i < s_map_zero_count; i++) {
        const uint8_t *p = s_map_zero + (uint32_t)i * NPF_MAP_ZERO_REC;
        uint32_t lo = npf_u32(p);
        uint32_t hi = npf_u32(p + 4);
        if (cp >= lo && cp <= hi) {
            return 0;
        }
    }

    /* 2. character_replacement：from 升序，标准二分 */
    if (s_map_repl_count > 0) {
        int32_t lo = 0;
        int32_t hi = (int32_t)s_map_repl_count - 1;
        while (lo <= hi) {
            int32_t mid = (lo + hi) / 2;
            const uint8_t *p = s_map_repl + (uint32_t)mid * NPF_MAP_REPL_REC;
            uint32_t from = npf_u32(p);
            if (cp < from) {
                hi = mid - 1;
            } else if (cp > from) {
                lo = mid + 1;
            } else {
                return (int32_t)npf_u16(p + 4);
            }
        }
    }

    /* 3. range_fallback：按 lo 升序二分，找最后一个 lo <= cp 的条目 */
    if (s_map_range_count > 0) {
        int32_t lo = 0;
        int32_t hi = (int32_t)s_map_range_count - 1;
        int32_t best = -1;
        while (lo <= hi) {
            int32_t mid = (lo + hi) / 2;
            const uint8_t *p = s_map_range + (uint32_t)mid * NPF_MAP_RANGE_REC;
            if (npf_u32(p) <= cp) {
                best = mid;
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
        if (best >= 0) {
            const uint8_t *p = s_map_range + (uint32_t)best * NPF_MAP_RANGE_REC;
            uint32_t rlo = npf_u32(p);
            uint32_t rhi = npf_u32(p + 4);
            if (cp >= rlo && cp <= rhi) {
                return (int32_t)npf_u16(p + 8);
            }
        }
    }

    /* 4. 默认替身 */
    return (s_map_default_gid == NPF_MAP_NO_GID) ? -1 : (int32_t)s_map_default_gid;
}

/* 链尾哑字体：把规则查到的 gid 描述成 LVGL 能消费的字形。
 * 位图仍由 lv_font_get_bitmap_fmt_txt 从 NPF 的 dsc 里取（resolved_font 会
 * 指向本字体，而本字体的 dsc 就是 &s_dsc），所以替代字形与正文完全同源。 */
static bool npf_repl_get_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc,
                                   uint32_t letter, uint32_t letter_next)
{
    (void)font;
    (void)letter_next;

    /* LV_SYMBOL_* 等 PUA 图标不参与替换（正常会先被 montserrat 接住，
       这里再拦一次，避免缺图标被画成「囗」）。 */
    if (letter >= 0xE000u && letter <= 0xF8FFu) {
        return false;
    }

    int32_t gid = npf_map_lookup(letter);
    if (gid < 0) {
        return false;
    }

    lv_memzero(dsc, sizeof(*dsc));
    dsc->is_placeholder = false;
    dsc->stride = 0;

    if (gid == 0) {
        /* 零宽：adv=0 且 box=0，绘制层会直接跳过（lv_draw_label.c 的
           "Don't draw anything if the character is empty" 分支）。 */
        dsc->format = LV_FONT_GLYPH_FORMAT_A1;
        return true;
    }

    const lv_font_fmt_txt_glyph_dsc_t *gd = &s_dsc.glyph_dsc[gid];
    /* adv_w 是 4 位定点（与 lv_font_get_glyph_dsc_fmt_txt 的换算一致） */
    dsc->adv_w = (uint16_t)((gd->adv_w + (1u << 3)) >> 4);
    dsc->box_w = gd->box_w;
    dsc->box_h = gd->box_h;
    dsc->ofs_x = gd->ofs_x;
    dsc->ofs_y = gd->ofs_y;
    dsc->format = LV_FONT_GLYPH_FORMAT_A2;   /* 镜像固定 bpp=2 */
    dsc->gid.index = (uint32_t)gid;
    return true;
}

esp_err_t font_npf_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    if (s_part != NULL) {
        /* 已经尝试过并失败：不要每次调用都重试（避免反复刷日志） */
        return s_last_err;
    }

    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x41, "font");
    if (s_part == NULL) {
        ESP_LOGW(TAG, "没有 font 分区（检查 partitions.csv），回退内嵌字库");
        s_last_err = ESP_ERR_NOT_FOUND;
        return s_last_err;
    }

    uint8_t hdr[NPF_HDR_SIZE];
    esp_err_t err = esp_partition_read(s_part, 0, hdr, sizeof(hdr));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "读 font 分区头失败: %s", esp_err_to_name(err));
        s_last_err = err;
        return err;
    }
    if (memcmp(hdr + NPF_OFF_MAGIC, "NPF1", 4) != 0) {
        ESP_LOGW(TAG, "font 分区里不是 NPF1 镜像（多半是旧 TTF 或没刷字体），回退内嵌字库");
        s_last_err = ESP_ERR_INVALID_STATE;
        return s_last_err;
    }

    uint16_t version = npf_u16(hdr + NPF_OFF_VERSION);
    uint16_t faces = npf_u16(hdr + NPF_OFF_FACES);
    uint32_t total = npf_u32(hdr + NPF_OFF_TOTAL);
    if (version != FONT_NPF_VERSION || faces < 1 || total < NPF_HDR_SIZE + NPF_FACE_SIZE ||
        total > s_part->size) {
        ESP_LOGW(TAG, "NPF1 头非法（version=%u faces=%u total=%" PRIu32 " 分区=%" PRIu32 "），回退内嵌字库",
                 version, faces, total, (uint32_t)s_part->size);
        s_last_err = ESP_ERR_INVALID_STATE;
        return s_last_err;
    }

    /* 【2026-11-16，XIP-from-PSRAM 适配】不能长期保留 font 分区的 flash mmap：
       1) 只要还有 flash mmap，每次 flash 写都要关掉外部 cache
          （spi_flash_os_func_app.c 的 flash_mmap_remain() 分支）。XIP 模式下
          .text/.rodata 已经在 PSRAM，一关 cache，另一颗核的 MP3 解码就会
          access fault（2026-11-16 实测：开机几秒内 Core1 随机崩溃）；
       2) 4.65MB 的 mmap 还要占 72 个 MMU 页，和 XIP 映射、PSRAM 堆抢页表。
       做法：先用 mmap 快速读（走 cache，比逐块 esp_partition_read 快），
       整块 memcpy 到 PSRAM，再 munmap 把页表还回去。运行时字形直接从 PSRAM
       读——既不受 flash 写窗口影响，也比 cache 映射的 flash 读更快。
       代价：PSRAM 多占 total 字节（约 4.4MB），开机多一次 memcpy（~20ms 量级）。
       非 XIP 构建保持 mmap（省 4.4MB PSRAM，且没有上述问题）。
       注：mmap/munmap 会动 MMU 页表与外部 cache，因此**任何遍历全部堆池的代码
       （tlsf_walk_pool，如 heap_caps_get_info）都不能在它之后跑**——XIP 段尾的
       alignment gap 池可能因此不可读。mem_trace.c / lvgl_mem.c 已改为不 walk 的
       API；不要在那里改回 heap_caps_get_info（见 S31_RANDOM_ACCESS_FAULT.md §7.2）。 */
    const uint8_t *mapped = NULL;
    err = esp_partition_mmap(s_part, 0, total, ESP_PARTITION_MMAP_DATA,
                             (const void **)&mapped, &s_mmap_handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "font 分区 mmap 失败: %s", esp_err_to_name(err));
        s_last_err = err;
        return err;
    }

#if CONFIG_SPIRAM_XIP_FROM_PSRAM
#if FONT_NPF_MMAP_RESIDENT
    /* 实验：mmap 常驻，不拷贝 */
    (void)s_copy;
    s_base = mapped;
    ESP_LOGI(TAG, "font 镜像使用 flash mmap 常驻：%u B（不占 PSRAM；字形按需读 flash cache）",
             (unsigned)total);
#else
    uint8_t *copy = heap_caps_aligned_alloc(64, total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy != NULL) {
        const int64_t t0 = esp_timer_get_time();
        memcpy(copy, mapped, total);
        /* esp_partition_munmap 无返回值：无论成败都以释放为准，
           失败也只会在极端情况下多留几页 MMU（不影响功能）。 */
        esp_partition_munmap(s_mmap_handle);
        s_copy = copy;
        s_base = copy;
        ESP_LOGI(TAG, "font 镜像已拷入 PSRAM：%u B，%lld ms，释放 %u 个 64KB MMU 页",
                 (unsigned)total, (long long)((esp_timer_get_time() - t0) / 1000),
                 (unsigned)((total + CONFIG_MMU_PAGE_SIZE - 1) / CONFIG_MMU_PAGE_SIZE));
    } else {
        s_base = mapped;
        ESP_LOGW(TAG, "PSRAM 分配 %u B 失败，继续使用 flash 映射（flash 写会关 cache）",
                 (unsigned)total);
    }
#endif
#else
    s_base = mapped;
#endif

    const uint8_t *face = s_base + NPF_FACE_BASE;
    uint16_t size_px = npf_u16(face + 0);
    uint8_t bpp = face[2];
    uint8_t cmap_num = face[3];
    uint32_t glyph_count = npf_u32(face + 8);
    uint32_t dsc_off = npf_u32(face + 12);
    uint32_t cmap_off = npf_u32(face + 16);
    uint32_t bitmap_off = npf_u32(face + 24);
    uint32_t bitmap_size = npf_u32(face + 28);
    int16_t line_height = npf_i16(face + 36);
    int16_t base_line = npf_i16(face + 38);
    uint8_t subpx = face[40];
    int8_t ul_pos = (int8_t)face[41];
    uint8_t ul_thk = face[42];
    uint16_t kern_scale = npf_u16(face + 44);

    /* 偏移合法性（截断/刷写不全都表现为这里失败，比后面花屏好定位） */
    bool bad = (bpp != 2) || (cmap_num == 0) || (glyph_count == 0) || (line_height <= 0) ||
               (dsc_off + glyph_count * 16u > total) ||
               (cmap_off + (uint32_t)cmap_num * NPF_CMAP_SIZE > total) ||
               (bitmap_off + bitmap_size > total);
    if (bad) {
        ESP_LOGW(TAG, "NPF1 face 记录非法（bpp=%u cmap=%u glyphs=%" PRIu32 "），回退内嵌字库",
                 bpp, cmap_num, glyph_count);
        s_last_err = ESP_ERR_INVALID_STATE;
        return s_last_err;
    }

    /* cmap 结构体含指针，必须在 RAM：优先内部 RAM（4.4KB，越小越好；失败再退默认堆） */
    size_t cmaps_bytes = (size_t)cmap_num * sizeof(lv_font_fmt_txt_cmap_t);
    s_cmaps = heap_caps_malloc(cmaps_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_cmaps == NULL) {
        s_cmaps = malloc(cmaps_bytes);
    }
    if (s_cmaps == NULL) {
        ESP_LOGW(TAG, "分配 cmap 表（%u B）失败，回退内嵌字库", (unsigned)cmaps_bytes);
        s_last_err = ESP_ERR_NO_MEM;
        return s_last_err;
    }

    for (uint32_t i = 0; i < cmap_num; i++) {
        const uint8_t *rec = s_base + cmap_off + i * NPF_CMAP_SIZE;
        lv_font_fmt_txt_cmap_t *c = &s_cmaps[i];
        uint32_t uni_off = npf_u32(rec + 8);
        uint32_t ofs_off = npf_u32(rec + 12);
        c->range_start = npf_u32(rec + 0);
        c->range_length = npf_u16(rec + 4);
        c->glyph_id_start = npf_u16(rec + 6);
        c->unicode_list = (uni_off == NPF_NO_OFFSET) ? NULL
                                                     : (const uint16_t *)(s_base + uni_off);
        c->glyph_id_ofs_list = (ofs_off == NPF_NO_OFFSET) ? NULL : (const void *)(s_base + ofs_off);
        c->list_length = npf_u16(rec + 16);
        c->type = rec[18];
    }

    /* dsc：位图与 glyph_dsc 直接指向 mmap 区；kern 丢弃（镜像里也没生成） */
    memset(&s_dsc, 0, sizeof(s_dsc));
    s_dsc.glyph_bitmap = s_base + bitmap_off;
    s_dsc.glyph_dsc = (const lv_font_fmt_txt_glyph_dsc_t *)(const void *)(s_base + dsc_off);
    s_dsc.cmaps = s_cmaps;
    s_dsc.kern_dsc = NULL;
    s_dsc.kern_scale = kern_scale;
    s_dsc.cmap_num = cmap_num;
    s_dsc.bpp = bpp;
    s_dsc.kern_classes = 0;
    s_dsc.bitmap_format = LV_FONT_FMT_TXT_PLAIN;
    /* 9.4 新增：每行位图的字节对齐（0 = 不对齐、无 padding）。镜像里的位图是
       按字形紧排的 bpp2 数据，必须显式置 0；否则 9.4 的取位图路径会按
       LV_ROUND_UP 算行宽、把位图读歪。 */
    s_dsc.stride = 0;

    /* 字体描述符：fallback 指向内置 montserrat_24，补 LV_SYMBOL_*（PUA 图标）
       ⚠ 9.4 的 lv_font_t 多了 release_glyph / kerning / static_bitmap / user_data：
         memset 0 后 release_glyph=NULL（LVGL 的 lv_font_glyph_release_draw_data 会
         先判空）、kerning=LV_FONT_KERNING_NORMAL、static_bitmap=0，均为我们要的行为。 */
    memset(&s_font, 0, sizeof(s_font));
    s_font.get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt;
    s_font.get_glyph_bitmap = lv_font_get_bitmap_fmt_txt;
    s_font.line_height = line_height;
    s_font.base_line = base_line;
    s_font.subpx = (lv_font_subpx_t)subpx;
    s_font.underline_position = ul_pos;
    s_font.underline_thickness = ul_thk;
    s_font.dsc = &s_dsc;
    s_font.fallback = &lv_font_montserrat_24;

    /* ── 替换规则段（GMP1，可选）────────────────────────────────────────────
       没有段（老镜像）时保持原来的“细方框”行为；有段时挂三级链：
       NPF 本体 → montserrat_24（图标/° /•）→ 哑字体（按规则替换）。
       montserrat 必须在我们前面，否则它独有的字符（PUA 图标、•）会被替换。 */
    s_map_base = NULL;
    uint32_t map_off = npf_u32(hdr + NPF_OFF_MAP_OFF);
    uint32_t map_size = npf_u32(hdr + NPF_OFF_MAP_SIZE);
    if (map_off != 0 && map_size >= NPF_MAP_HDR && map_off <= total &&
        map_size <= total - map_off &&
        memcmp(hdr + NPF_OFF_MAP_MAGIC, NPF_MAP_MAGIC, 4) == 0 &&
        memcmp(s_base + map_off, NPF_MAP_MAGIC, 4) == 0) {
        const uint8_t *m = s_base + map_off;
        uint16_t ver = npf_u16(m + 4);
        uint16_t rcnt = npf_u16(m + 12);
        uint16_t pcnt = npf_u16(m + 14);
        uint16_t zcnt = npf_u16(m + 16);
        uint32_t need = NPF_MAP_HDR + (uint32_t)rcnt * NPF_MAP_RANGE_REC +
                        (uint32_t)pcnt * NPF_MAP_REPL_REC +
                        (uint32_t)zcnt * NPF_MAP_ZERO_REC;
        if (ver == 1 && need <= map_size) {
            s_map_base = m;
            s_map_default_gid = npf_u16(m + 8);
            s_map_range = m + NPF_MAP_HDR;
            s_map_repl = s_map_range + (uint32_t)rcnt * NPF_MAP_RANGE_REC;
            s_map_zero = s_map_repl + (uint32_t)pcnt * NPF_MAP_REPL_REC;
            s_map_range_count = rcnt;
            s_map_repl_count = pcnt;
            s_map_zero_count = zcnt;
        } else {
            ESP_LOGW(TAG, "GMP1 段版本/长度非法（ver=%u need=%u size=%u），忽略替换规则",
                     (unsigned)ver, (unsigned)need, (unsigned)map_size);
        }
    }

    if (s_map_base != NULL) {
        memset(&s_repl_font, 0, sizeof(s_repl_font));
        s_repl_font.get_glyph_dsc = npf_repl_get_glyph_dsc;
        s_repl_font.get_glyph_bitmap = lv_font_get_bitmap_fmt_txt;
        s_repl_font.line_height = line_height;
        s_repl_font.base_line = base_line;
        s_repl_font.subpx = (lv_font_subpx_t)subpx;
        s_repl_font.underline_position = ul_pos;
        s_repl_font.underline_thickness = ul_thk;
        s_repl_font.dsc = &s_dsc;

        memcpy(&s_mont_shim, &lv_font_montserrat_24, sizeof(s_mont_shim));
        s_mont_shim.fallback = &s_repl_font;
        s_font.fallback = &s_mont_shim;
    }

    s_glyph_count = glyph_count;
    s_ready = true;
    s_last_err = ESP_OK;

    ESP_LOGI(TAG, "NPF1 全字库已挂载: %" PRIu32 "px bpp%u, %" PRIu32 " 个字形, %u 个 cmap, "
             "镜像 %" PRIu32 "B @0x%" PRIX32 ", 行高 %d",
             (uint32_t)size_px, bpp, glyph_count, cmap_num, total, (uint32_t)s_part->address,
             (int)line_height);
    if (s_map_base != NULL) {
        ESP_LOGI(TAG, "替换规则段已加载: range %u / repl %u / zero %u, 默认 gid %u",
                 (unsigned)s_map_range_count, (unsigned)s_map_repl_count,
                 (unsigned)s_map_zero_count, (unsigned)s_map_default_gid);
    }
    return ESP_OK;
}

const lv_font_t *font_npf_get(void)
{
    return s_ready ? &s_font : NULL;
}

uint32_t font_npf_glyph_count(void)
{
    return s_glyph_count;
}
