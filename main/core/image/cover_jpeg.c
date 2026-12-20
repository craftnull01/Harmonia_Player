#include "core/image/cover_jpeg.h"
#include "core/utils/mem_trace.h"

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "jpeg_decoder.h"          /* 软件解码（espressif/esp_jpeg，tjpgd） */
#include "sdkconfig.h"

/* 硬件 JPEG 解码器（ESP32-S31 内置 codec，esp_driver_jpeg）：
   用 CONFIG_UI_COVER_HW_JPEG 控制，见 main/Kconfig.projbuild。 */
#if CONFIG_UI_COVER_HW_JPEG && SOC_JPEG_DECODE_SUPPORTED
#include "driver/jpeg_decode.h"
#define COVER_JPEG_HW_ENABLED   1
#else
#define COVER_JPEG_HW_ENABLED   0
#endif

static const char *TAG = "cover_jpeg";

/* 像素缓冲分配：优先 PSRAM（8MB 充足，避免挤占内部 RAM），内部 RAM 兜底。
   ⚠⚠ 必须按 64B 对齐（与 LV_DRAW_BUF_ALIGN / LV_ATTRIBUTE_MEM_ALIGN_SIZE 一致）：
   封面会被 LVGL 当作 img->data 包成 draw_buf（lv_draw_buf_from_image），
   未对齐时 lv_draw_buf_init 每次都刷 "Data is not aligned, ignored" ——
   实测切歌后（真实封面出现在正在播放页）滑动时刷屏级日志，115200 波特下
   一条 ~5ms，直接把 UI 卡死。这里对齐后警告消失。 */
#define COVER_PIXEL_ALIGN  64

/* 封面解码耗时 > 这个值就打 WARN（460x460 软解 100~300ms 是正常的，只在
   异常慢时提示）。实际耗时无论快慢都会打一条 INFO（见 cover_jpeg_decode）。 */
#define COVER_DECODE_SLOW_MS   400

static uint8_t *cover_alloc(size_t size)
{
    uint8_t *buf = heap_caps_aligned_alloc(COVER_PIXEL_ALIGN, size,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        /* ⚠ 内存诊断（FUTURE_PLAN 第 34 点）：460x460 RGB565 = 423KB 绝不能落
           内部 RAM（内部 DRAM 总容量都不够），PSRAM 失败时回退几乎必然失败 */
        ESP_LOGW(TAG, "PSRAM alloc %u B failed, fallback to default heap",
                 (unsigned)size);
        buf = heap_caps_aligned_alloc(COVER_PIXEL_ALIGN, size, MALLOC_CAP_8BIT);
    }
    /* 打印落点（CONFIG_MEM_TRACE）：460x460 RGB565 = 423KB 绝不能落内部 RAM */
    mem_trace_ptr(TAG, "pixel", size, buf);
    return buf;
}

/* 把解码产物封装成 LVGL 图片描述符（两条解码路径共用的收尾）。
   ⚠ RGB565 字节序：输出必须是**本机小端**（LVGL 9 渲染缓冲的原生字节序），
     v9 已移除 v8 的 CONFIG_LV_COLOR_16_SWAP，改由移植层在 flush 回调里
     对整块缓冲调用 lv_draw_sw_rgb565_swap()（见 core/ui/lvgl_port.c）。 */
static void cover_fill_image(lv_image_dsc_t *out, uint8_t *buf,
                             uint32_t width, uint32_t height)
{
    /* 防御（2026-12 coredump 调查）：LVGL 的绘制路径按 header.stride/w/h 计算
       目标写入范围，描述符与真正缓冲不一致时会静默越界写相邻对象（曾出现
       一次 4 字节溢出覆盖 lv_draw_sw_unit->task_act）。这里把"紧凑布局"
       假设显式校验并挡住非法尺寸，避免以后某条路径给封面加 padding 后
       变成随机崩溃。 */
    const uint64_t bytes64 = (uint64_t)width * (uint64_t)height * 2u;
    if (buf == NULL || width == 0 || height == 0 || bytes64 > UINT32_MAX) {
        ESP_LOGE(TAG, "invalid cover descriptor: %ux%u buf=%p (bytes=%llu)",
                 (unsigned)width, (unsigned)height, (void *)buf,
                 (unsigned long long)bytes64);
        out->data = NULL;
        out->data_size = 0;
        return;
    }

    out->header.magic  = LV_IMAGE_HEADER_MAGIC;
    out->header.w      = width;
    out->header.h      = height;
    out->header.cf     = LV_COLOR_FORMAT_RGB565;
    out->header.flags  = 0;
    out->header.stride = width * 2;      /* RGB565 紧凑布局：必须是 w*2 */
    out->data_size     = (uint32_t)bytes64;
    out->data          = buf;
}

/* 解码结果签名：把图片稀疏采样后算 RGB 三通道均值并打印中心/左上角像素。
   用途：对比"硬件路径 vs 软件路径"的输出是否一致（颜色通道是否错位、行是否
   错切），换芯片/改解码配置时可直接对账。
   ⚠ 两条路径的 YUV→RGB 舍入不同，数值允许 ±3 的差别（2026-11 实测同一张
   460x460 封面：hw avgR/G/B = 28/55/25、sw = 27/52/24，中心像素 0xffff vs
   0xffdd，左上角 0xc638 vs 0xbdd7）；R/B 对调或行错位会差出几十以上。 */
static void cover_log_signature(const char *how, const lv_image_dsc_t *img)
{
    const uint16_t *px = (const uint16_t *)img->data;
    const uint32_t w = img->header.w;
    const uint32_t h = img->header.h;
    if (px == NULL || w == 0 || h == 0) {
        return;
    }
    uint32_t n = 0;
    uint64_t sum_r = 0, sum_g = 0, sum_b = 0;
    for (uint32_t y = 0; y < h; y += 29) {
        for (uint32_t x = 0; x < w; x += 29) {
            uint16_t v = px[(size_t)y * w + x];
            sum_r += (v >> 11) & 0x1F;
            sum_g += (v >> 5) & 0x3F;
            sum_b += v & 0x1F;
            n++;
        }
    }
    uint32_t c = px[(size_t)(h / 2) * w + (w / 2)];
    ESP_LOGD(TAG, "sig[%s] %ux%u samples=%u avgR=%u avgG=%u avgB=%u "
                  "center=0x%04x (r%u g%u b%u) tl=0x%04x",
             how, (unsigned)w, (unsigned)h, (unsigned)n,
             (unsigned)(sum_r / n), (unsigned)(sum_g / n), (unsigned)(sum_b / n),
             (unsigned)c, (unsigned)((c >> 11) & 0x1F),
             (unsigned)((c >> 5) & 0x3F), (unsigned)(c & 0x1F),
             (unsigned)px[0]);
}

/* ------------------------------------------------------------------ */
/* 封面适配：等比缩放到屏幕内（完整显示，不裁切）                        */
/* ------------------------------------------------------------------ */

/* RGB565 三通道打包（本机小端，与 LVGL 渲染缓冲一致） */
static inline uint16_t cover_pack_rgb565(uint32_t r, uint32_t g, uint32_t b)
{
    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* 计算"等比缩放到 max_w × max_h 以内"的目标尺寸。
   两轴共用一个缩放系数（取先到边的那一轴），所以画面绝不会变形。
   小于屏幕的封面也会放大到贴合：小图缩在屏幕中间一小块同样不算"自适应大小"。
   ⚠ 用 64 位中间量：4096×460 这类乘积在 32 位里会溢出。 */
static void cover_fit_size(uint32_t w, uint32_t h,
                           uint32_t max_w, uint32_t max_h,
                           uint32_t *out_w, uint32_t *out_h)
{
    const uint64_t by_w = (uint64_t)max_w * h;   /* 以宽为准时 高 = max_w*h/w */
    const uint64_t by_h = (uint64_t)max_h * w;   /* 以高为准时 宽 = max_h*w/h */
    uint32_t tw;
    uint32_t th;

    if (by_w <= by_h) {          /* 先碰到左右边：宽度取满 */
        tw = max_w;
        th = (uint32_t)(((uint64_t)h * max_w + w / 2) / w);   /* 四舍五入 */
    } else {                     /* 先碰到上下边：高度取满 */
        th = max_h;
        tw = (uint32_t)(((uint64_t)w * max_h + h / 2) / h);
    }
    *out_w = (tw != 0) ? tw : 1;
    *out_h = (th != 0) ? th : 1;
}

/* 软解缩小档位（tjpgd 只有 1/1、1/2、1/4）：选"解出来仍然 ≥ 目标尺寸"的最大档。
   好处：解码缓冲尽量小，又不会先解小再放大（放大必然糊）。 */
static uint32_t cover_sw_div_fit(uint32_t w, uint32_t h, uint32_t tw, uint32_t th)
{
    if (((w + 3) / 4) >= tw && ((h + 3) / 4) >= th) {
        return 4;
    }
    if (((w + 1) / 2) >= tw && ((h + 1) / 2) >= th) {
        return 2;
    }
    return 1;
}

/* 不指定目标框时的历史规则（cover_jpeg_decode 走这条）：
   最长边 >2048 用 1/4、>1024 用 1/2，把像素缓冲压在约 1024×1024 以内。 */
static uint32_t cover_sw_div_auto(uint32_t w, uint32_t h)
{
    const uint32_t max_dim = (w > h) ? w : h;
    if (max_dim > 2048) {
        return 4;
    }
    if (max_dim > 1024) {
        return 2;
    }
    return 1;
}

/* 缩小：区域平均（area box）。
   每个目标像素取源图上对应的一整块矩形求平均；矩形在行列方向都按 floor
   切分、互不重叠且刚好铺满源图 —— 等价于一次理想的低通 + 重采样，缩 2~3 倍
   也不会有最近邻那种断线/摩尔纹。
   ⚠ 目标尺寸只会 ≤ 源尺寸（等比缩放保证），所以每块至少 1 个源像素。 */
static void cover_scale_down(const uint16_t *src, uint32_t sw, uint32_t sh,
                             uint16_t *dst, uint32_t dw, uint32_t dh)
{
    for (uint32_t dy = 0; dy < dh; dy++) {
        const uint32_t sy0 = (uint32_t)(((uint64_t)dy * sh) / dh);
        uint32_t sy1 = (uint32_t)(((uint64_t)(dy + 1) * sh) / dh);
        if (sy1 <= sy0) {
            sy1 = sy0 + 1;
        }
        uint16_t *drow = dst + (size_t)dy * dw;
        for (uint32_t dx = 0; dx < dw; dx++) {
            const uint32_t sx0 = (uint32_t)(((uint64_t)dx * sw) / dw);
            uint32_t sx1 = (uint32_t)(((uint64_t)(dx + 1) * sw) / dw);
            if (sx1 <= sx0) {
                sx1 = sx0 + 1;
            }
            uint32_t r = 0;
            uint32_t g = 0;
            uint32_t b = 0;
            for (uint32_t y = sy0; y < sy1; y++) {
                const uint16_t *srow = src + (size_t)y * sw;
                for (uint32_t x = sx0; x < sx1; x++) {
                    const uint16_t c = srow[x];
                    r += (c >> 11) & 0x1Fu;
                    g += (c >> 5) & 0x3Fu;
                    b += c & 0x1Fu;
                }
            }
            const uint32_t n = (sy1 - sy0) * (sx1 - sx0);   /* 块内源像素数 */
            drow[dx] = cover_pack_rgb565((r + n / 2) / n,
                                         (g + n / 2) / n,
                                         (b + n / 2) / n);
        }
    }
}

/* 目标像素中心映射回源坐标（8.8 定点：0 = 源像素 0 的中心）。
   公式 (d + 0.5) * s / ds - 0.5；负值夹到 0（放大时最边上不会越界）。 */
static uint32_t cover_coord_fp(uint32_t d, uint32_t ds, uint32_t ss)
{
    int64_t v = (((int64_t)d * 2 + 1) * ss * 256) / ((int64_t)ds * 2) - 128;
    if (v < 0) {
        v = 0;
    }
    return (uint32_t)v;
}

/* 放大：双线性插值（等比缩放保证两轴同时放大）。
   权重和固定为 256×256，最后右移 16 位，全程整数。 */
static void cover_scale_up(const uint16_t *src, uint32_t sw, uint32_t sh,
                           uint16_t *dst, uint32_t dw, uint32_t dh)
{
    for (uint32_t dy = 0; dy < dh; dy++) {
        const uint32_t syf = cover_coord_fp(dy, dh, sh);
        const uint32_t y0 = syf >> 8;
        const uint32_t fy = syf & 0xFFu;
        const uint32_t y1 = (y0 + 1 < sh) ? (y0 + 1) : y0;
        const uint16_t *srow0 = src + (size_t)y0 * sw;
        const uint16_t *srow1 = src + (size_t)y1 * sw;
        uint16_t *drow = dst + (size_t)dy * dw;
        for (uint32_t dx = 0; dx < dw; dx++) {
            const uint32_t sxf = cover_coord_fp(dx, dw, sw);
            const uint32_t x0 = sxf >> 8;
            const uint32_t fx = sxf & 0xFFu;
            const uint32_t x1 = (x0 + 1 < sw) ? (x0 + 1) : x0;
            /* 四个邻点的权重（w00 对应 (x0,y0)，以此类推） */
            const uint32_t w00 = (256u - fx) * (256u - fy);
            const uint32_t w10 = fx * (256u - fy);
            const uint32_t w01 = (256u - fx) * fy;
            const uint32_t w11 = fx * fy;
            const uint16_t c00 = srow0[x0];
            const uint16_t c10 = srow0[x1];
            const uint16_t c01 = srow1[x0];
            const uint16_t c11 = srow1[x1];
            const uint32_t r = (((c00 >> 11) & 0x1Fu) * w00 +
                                ((c10 >> 11) & 0x1Fu) * w10 +
                                ((c01 >> 11) & 0x1Fu) * w01 +
                                ((c11 >> 11) & 0x1Fu) * w11) >> 16;
            const uint32_t g = (((c00 >> 5) & 0x3Fu) * w00 +
                                ((c10 >> 5) & 0x3Fu) * w10 +
                                ((c01 >> 5) & 0x3Fu) * w01 +
                                ((c11 >> 5) & 0x3Fu) * w11) >> 16;
            const uint32_t b = ((c00 & 0x1Fu) * w00 +
                                (c10 & 0x1Fu) * w10 +
                                (c01 & 0x1Fu) * w01 +
                                (c11 & 0x1Fu) * w11) >> 16;
            drow[dx] = cover_pack_rgb565(r, g, b);
        }
    }
}

/* 把解码结果适配到目标框内：必要时新建缓冲重采样，成功后释放旧缓冲。
   失败（PSRAM 不足/尺寸异常）时保持原样返回错误，由调用方决定是否继续用原图。 */
static esp_err_t cover_fit_image(lv_image_dsc_t *img, uint32_t max_w, uint32_t max_h)
{
    if (img == NULL || img->data == NULL || max_w == 0 || max_h == 0) {
        return ESP_OK;
    }
    const uint32_t sw = img->header.w;
    const uint32_t sh = img->header.h;
    if (sw == 0 || sh == 0) {
        return ESP_OK;
    }

    uint32_t dw = 0;
    uint32_t dh = 0;
    cover_fit_size(sw, sh, max_w, max_h, &dw, &dh);
    if (dw == sw && dh == sh) {
        return ESP_OK;      /* 刚好装满：不额外分配、不拷贝 */
    }

    const size_t bytes = (size_t)dw * dh * 2;
    uint8_t *buf = cover_alloc(bytes);
    if (buf == NULL) {
        ESP_LOGE(TAG, "fit alloc %u B failed", (unsigned)bytes);
        return ESP_ERR_NO_MEM;
    }
    const uint16_t *src = (const uint16_t *)img->data;
    uint16_t *dst = (uint16_t *)buf;

    if (dw <= sw && dh <= sh) {
        cover_scale_down(src, sw, sh, dst, dw, dh);
    } else if (dw >= sw && dh >= sh) {
        cover_scale_up(src, sw, sh, dst, dw, dh);
    } else {
        /* 等比缩放不可能一轴放大一轴缩小；真出现说明目标尺寸算错了，
           宁可按原尺寸显示，也不要写出一张错图。 */
        free(buf);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "cover fit: %ux%u -> %ux%u (%u B)",
             (unsigned)sw, (unsigned)sh, (unsigned)dw, (unsigned)dh,
             (unsigned)bytes);

    free((void *)img->data);
    cover_fill_image(img, buf, dw, dh);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 软件解码（espressif/esp_jpeg / tjpgd）—— 兜底路径                    */
/* ------------------------------------------------------------------ */

static esp_err_t cover_decode_sw(const uint8_t *jpeg, uint32_t len,
                                 uint32_t max_w, uint32_t max_h,
                                 lv_image_dsc_t *out)
{
    /* 先只解析头部拿尺寸（不分配大缓冲），确认图片信息合法 */
    esp_jpeg_image_cfg_t cfg = {
        .indata = (uint8_t *)jpeg,
        .indata_size = len,
        .out_format = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale = JPEG_IMAGE_SCALE_0,
        .flags = {
            /* ⚠ 必须 0：v9 由 flush 回调统一交换字节序，这里再交换会错乱 */
            .swap_color_bytes = 0,
        },
    };
    esp_jpeg_image_output_t info;
    esp_err_t r = esp_jpeg_get_image_info(&cfg, &info);
    if (r != ESP_OK || info.width == 0 || info.height == 0) {
        ESP_LOGE(TAG, "jpeg info failed: %s (w=%u h=%u)",
                 esp_err_to_name(r), (unsigned)info.width, (unsigned)info.height);
        return (r != ESP_OK) ? r : ESP_FAIL;
    }
    /* 防御异常尺寸：内嵌/目录封面常见 1000x1000，允许到 4096。
       缩小档位让解码缓冲尽量接近最终显示尺寸（见 cover_sw_div_fit），
       最终像素尺寸不超过 1024x1024，避免 PSRAM 峰值过大。 */
    if (info.width > 4096 || info.height > 4096) {
        ESP_LOGE(TAG, "jpeg size too large: %ux%u", (unsigned)info.width, (unsigned)info.height);
        return ESP_ERR_INVALID_SIZE;
    }

    /* 给了目标框（适配显示）就按"解码后仍然 ≥ 目标尺寸"挑最大档；
       没给（cover_jpeg_decode 的兼容路径）沿用最长边阈值的老规则。 */
    uint32_t div;
    if (max_w != 0 && max_h != 0) {
        uint32_t tw = 0;
        uint32_t th = 0;
        cover_fit_size(info.width, info.height, max_w, max_h, &tw, &th);
        div = cover_sw_div_fit(info.width, info.height, tw, th);
    } else {
        div = cover_sw_div_auto(info.width, info.height);
    }
    cfg.out_scale = (div == 4) ? JPEG_IMAGE_SCALE_1_4
                    : (div == 2) ? JPEG_IMAGE_SCALE_1_2
                                 : JPEG_IMAGE_SCALE_0;

    /* 缩放后尺寸按向上取整估算；额外留 16px 余量吸收 MCU 对齐差异 */
    uint32_t out_w = (info.width + div - 1) / div;
    uint32_t out_h = (info.height + div - 1) / div;
    size_t pixel_bytes = (size_t)(out_w + 16) * (out_h + 16) * 2;
    uint8_t *buf = cover_alloc(pixel_bytes);
    if (buf == NULL) {
        ESP_LOGE(TAG, "alloc %u B failed", (unsigned)pixel_bytes);
        return ESP_ERR_NO_MEM;
    }
    cfg.outbuf = buf;
    cfg.outbuf_size = pixel_bytes;

    esp_jpeg_image_output_t outimg;
    r = esp_jpeg_decode(&cfg, &outimg);
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "jpeg decode failed: %s", esp_err_to_name(r));
        free(buf);
        return r;
    }
    if (outimg.output_len < pixel_bytes) {
        /* 尺寸与解码不一致（理论上同 info）；置灰剩余区避免脏数据 */
        memset(buf + outimg.output_len, 0, pixel_bytes - outimg.output_len);
    }

    cover_fill_image(out, buf, outimg.width, outimg.height);
    ESP_LOGD(TAG, "sw decoded %ux%u (%u B)",
             (unsigned)outimg.width, (unsigned)outimg.height,
             (unsigned)outimg.output_len);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 硬件解码（ESP32-S31 内置 JPEG codec + DMA2D）                       */
/* ------------------------------------------------------------------ */

#if COVER_JPEG_HW_ENABLED

/* 解码引擎：进程内单实例，懒创建后常驻。
   ⚠ 只在 cover_load 任务（Core1）里调用，天然串行，不需要额外加锁；
     esp_driver_jpeg 内部还有 codec_mutex 兜底。
   ⚠ 创建失败只试一次（s_engine_tried），之后整机走软件解码，避免每首歌
     都重试一遍并刷日志。 */
static jpeg_decoder_handle_t s_engine       = NULL;
static bool                  s_engine_tried = false;

/* MCU 对齐尺寸：硬件按 MCU（最小编码单元）整块输出，YUV420/422 的宽度会被
   向上对齐到 16、YUV420 的高度也对齐到 16（见 IDF 的
   jpeg_parse_marker.c：mcux = hi[0]*8、mcuy = vi[0]*8）。
   ⚠ 这一步不能省：jpeg_decoder_process 会按**对齐后**的尺寸校验并写满输出
     缓冲（real_size = process_h * process_v * bpp/8），缓冲给小了会直接
     ESP_ERR_INVALID_ARG。 */
static void cover_hw_padded_size(jpeg_down_sampling_type_t sampling,
                                 uint32_t width, uint32_t height,
                                 uint32_t *padded_w, uint32_t *padded_h)
{
    uint32_t mcu_x = 8;
    uint32_t mcu_y = 8;
    if (sampling == JPEG_DOWN_SAMPLING_YUV422) {
        mcu_x = 16;     /* H=2 V=1 */
    } else if (sampling == JPEG_DOWN_SAMPLING_YUV420) {
        mcu_x = 16;     /* H=2 V=2 */
        mcu_y = 16;
    }
    *padded_w = (width + mcu_x - 1) / mcu_x * mcu_x;
    *padded_h = (height + mcu_y - 1) / mcu_y * mcu_y;
}

/* 懒创建解码引擎。返回 NULL 表示硬件路径不可用（此后一直走软件解码）。 */
static jpeg_decoder_handle_t cover_hw_engine(void)
{
    if (s_engine != NULL) {
        return s_engine;
    }
    if (s_engine_tried) {
        return NULL;
    }
    s_engine_tried = true;

    jpeg_decode_engine_cfg_t cfg = {
        .intr_priority = 0,     /* 0 = 驱动自选（JPEG 允许 LowMed） */
        .timeout_ms    = 500,   /* 460x460 实测 10ms 量级，500ms 足够宽松 */
        .flags = { .allow_pd = 0 },   /* 不进睡眠保持（本项目不做 deep sleep） */
    };
    esp_err_t r = jpeg_new_decoder_engine(&cfg, &s_engine);
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "hw jpeg engine create failed: %s，改用软件解码",
                 esp_err_to_name(r));
        s_engine = NULL;
        return NULL;
    }
    ESP_LOGI(TAG, "hw jpeg decoder ready (ESP32-S31 JPEG codec)");
    return s_engine;
}

static esp_err_t cover_decode_hw(const uint8_t *jpeg, uint32_t len,
                                 lv_image_dsc_t *out)
{
    jpeg_decoder_handle_t engine = cover_hw_engine();
    if (engine == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    /* 1. 先读头部（纯解析、不用硬件），拿尺寸与采样方式 */
    jpeg_decode_picture_info_t info;
    esp_err_t r = jpeg_decoder_get_info(jpeg, len, &info);
    if (r != ESP_OK || info.width == 0 || info.height == 0) {
        ESP_LOGW(TAG, "hw jpeg info failed: %s", esp_err_to_name(r));
        return (r != ESP_OK) ? r : ESP_FAIL;
    }
    /* 与软件路径一致的防御；另外硬件只支持"总像素数能被 8 整除"的图 */
    if (info.width > 512 || info.height > 512 ||
        (info.width * info.height) % 8 != 0) {
        ESP_LOGW(TAG, "hw jpeg unsupported size: %ux%u",
                 (unsigned)info.width, (unsigned)info.height);
        return ESP_ERR_NOT_SUPPORTED;
    }

    /* 2. 按 MCU 对齐尺寸分配输出缓冲。
       ⚠ 必须用 jpeg_alloc_decoder_mem：它同时满足"地址按 cache 行对齐"
         与"大小按 cache 行对齐"两条要求，jpeg_decoder_process 会校验；
         返回的 allocated_size 是向上对齐后的实际大小，必须原样传回去。
       ⚠ 该缓冲返回的是普通 heap 指针，用 free() 释放（与 cover_jpeg_free
         一致），所以它可以一直留作 LVGL 图片数据。 */
    uint32_t padded_w = 0;
    uint32_t padded_h = 0;
    cover_hw_padded_size(info.sample_method, info.width, info.height,
                         &padded_w, &padded_h);

    jpeg_decode_memory_alloc_cfg_t mem_cfg = {
        .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER,
    };
    size_t alloc_size = 0;
    uint8_t *buf = jpeg_alloc_decoder_mem((size_t)padded_w * padded_h * 2,
                                          &mem_cfg, &alloc_size);
    if (buf == NULL) {
        ESP_LOGE(TAG, "hw alloc %u B failed",
                 (unsigned)((size_t)padded_w * padded_h * 2));
        return ESP_ERR_NO_MEM;
    }
    mem_trace_ptr(TAG, "pixel(hw)", alloc_size, buf);

    /* 3. 解码：输出 RGB565。
       ⚠ rgb_order 取 BGR = 输出**小端** RGB565，正好是 LVGL 9 渲染缓冲的
         原生字节序（与软件路径 swap_color_bytes=0 等价）。取 RGB（大端）会让
         红蓝通道整体错位。
       ⚠ conv_std 取 BT601：JFIF/JPEG 的标准 YUV→RGB 矩阵就是 BT.601。 */
    jpeg_decode_cfg_t dec_cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order     = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std      = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t out_size = 0;
    r = jpeg_decoder_process(engine, &dec_cfg, jpeg, len, buf, alloc_size,
                             &out_size);
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "hw jpeg decode failed: %s，本次退回软件解码",
                 esp_err_to_name(r));
        free(buf);
        return r;
    }

    /* 4. 压实每行：硬件按 padded_w 宽输出（460 → 464），而 LVGL 的绘制路径
         要求**紧凑**布局——PPA 的图片绘制单元直接用 pic_w = 图片宽度读源
         缓冲（见 lv_draw_ppa_img.c，它根本不看 header.stride），所以带
         padding 的 stride 会画出斜切/错行的图。这里就地把每行往上挪成紧凑。
       ⚠ 顺序必须是**从第 1 行往后**：第 y 行的目的地 [y*row, (y+1)*row)
         与第 y+1 行的源 [（y+1)*pitch, …) 不相交（pitch > row），而 memmove
         自身能处理"目的 < 源"的重叠。反过来从后往前会踩掉未搬的源数据。 */
    if (padded_w != info.width) {
        const size_t row   = (size_t)info.width * 2;
        const size_t pitch = (size_t)padded_w * 2;
        for (uint32_t y = 1; y < info.height; y++) {
            memmove(buf + (size_t)y * row, buf + (size_t)y * pitch, row);
        }
    }

    cover_fill_image(out, buf, info.width, info.height);
    ESP_LOGD(TAG, "hw decoded %ux%u (padded %ux%u, %u B)",
             (unsigned)info.width, (unsigned)info.height,
             (unsigned)padded_w, (unsigned)padded_h, (unsigned)out_size);
    return ESP_OK;
}

#endif /* COVER_JPEG_HW_ENABLED */

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

esp_err_t cover_jpeg_decode_fit(const uint8_t *jpeg, uint32_t len,
                                uint32_t max_w, uint32_t max_h,
                                lv_image_dsc_t *out)
{
    if (jpeg == NULL || len == 0 || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    int64_t t0 = esp_timer_get_time();
    esp_err_t r = ESP_ERR_NOT_SUPPORTED;
    const char *how = "sw";

#if COVER_JPEG_HW_ENABLED
    /* 硬件优先；任何失败都退回软件解码（封面不能因为硬件路径出问题而消失） */
    r = cover_decode_hw(jpeg, len, out);
    if (r == ESP_OK) {
        how = "hw";
    } else {
        memset(out, 0, sizeof(*out));
        r = cover_decode_sw(jpeg, len, max_w, max_h, out);
    }
#else
    r = cover_decode_sw(jpeg, len, max_w, max_h, out);
#endif

    if (r == ESP_OK) {
        /* 适配缩放：硬件路径解的是原尺寸（≤512），软件路径也可能比目标大一点
           （档位为保证清晰度只缩到"≥ 目标"），统一在这里落到目标框内。 */
        esp_err_t fit_r = cover_fit_image(out, max_w, max_h);
        if (fit_r != ESP_OK) {
            /* 缩放失败（PSRAM 不足/尺寸异常）：保留原尺寸继续显示——
               最多是又回到"居中裁切"，总比没有封面好 */
            ESP_LOGW(TAG, "cover fit %ux%u -> <=%ux%u failed: %s，按原尺寸显示",
                     (unsigned)out->header.w, (unsigned)out->header.h,
                     (unsigned)max_w, (unsigned)max_h, esp_err_to_name(fit_r));
        }
        int32_t ms = (int32_t)((esp_timer_get_time() - t0) / 1000);
        ESP_LOGI(TAG, "decoded %ux%u (%u B) in %d ms [%s]",
                 (unsigned)out->header.w, (unsigned)out->header.h,
                 (unsigned)out->data_size, (int)ms, how);
        if (ms > COVER_DECODE_SLOW_MS) {
            ESP_LOGW(TAG, "cover decode slow: %d ms（软解 100~300ms 属正常）", (int)ms);
        }
        cover_log_signature(how, out);
    }
    return r;
}

/* 兼容入口：不限制目标尺寸（历史行为：原尺寸解码，交调用方裁切） */
esp_err_t cover_jpeg_decode(const uint8_t *jpeg, uint32_t len, lv_image_dsc_t *out)
{
    return cover_jpeg_decode_fit(jpeg, len, 0, 0, out);
}

void cover_jpeg_free(lv_image_dsc_t *img)
{
    if (img == NULL) {
        return;
    }
    if (img->data != NULL) {
        free((void *)img->data);
    }
    memset(img, 0, sizeof(*img));
}
