// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

/*******************************************************************************
 * boot_splash_img.c
 * 开机画面：读 TF 卡 /sdcard/pic/startup.jpg（或 pic 目录下首张 JPG/JPEG）
 * → JPEG 解码（复用 cover_jpeg 的硬件/软件 JPEG 解码）→ 等比缩放到 ≤460×460
 * RGB565。
 *
 * 开机图片必须使用 JPG 格式（.jpg / .jpeg）。为什么不用 LVGL 的
 * lv_image_set_src("S:/...")：开机画面只显示一次，自己读文件后交给现成的
 * cover_jpeg_decode_fit() 更直接，还能复用已经验证过的硬件 JPEG 解码器；
 * 失败时返回 NULL，由调用方保持黑屏并正常开机（固件内不再嵌入开机图片）。
 ******************************************************************************/

#include "core/image/boot_splash_img.h"

#include <dirent.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "core/hardware/sd_card.h"
#include "core/image/cover_jpeg.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "boot_splash_img";

#define BOOT_IMG_DIR       "/sdcard/pic"
#define BOOT_IMG_DEFAULT   "/sdcard/pic/startup.jpg"
#define BOOT_IMG_DEFAULT2  "/sdcard/pic/startup.jpeg"
#define BOOT_IMG_W         460
#define BOOT_IMG_H         460
#define BOOT_IMG_MAX_JPG   (16u * 1024u * 1024u)   /* 防呆上限：16MB */
#define BOOT_IMG_PATH_MAX  300

static lv_image_dsc_t s_dsc;
static bool s_tried;           /* 只尝试一次，失败不反复读卡 */
static const lv_image_dsc_t *s_result;

/* 文件名是否 JPG（.jpg / .jpeg，不区分大小写） */
static bool ends_with_jpg(const char *name)
{
    const size_t len = strlen(name);
    if (len >= 4) {
        const char *ext = name + len - 4;
        if (ext[0] == '.' &&
            (ext[1] == 'j' || ext[1] == 'J') &&
            (ext[2] == 'p' || ext[2] == 'P') &&
            (ext[3] == 'g' || ext[3] == 'G')) {
            return true;
        }
    }
    if (len >= 5) {
        const char *ext = name + len - 5;
        if (ext[0] == '.' &&
            (ext[1] == 'j' || ext[1] == 'J') &&
            (ext[2] == 'p' || ext[2] == 'P') &&
            (ext[3] == 'e' || ext[3] == 'E') &&
            (ext[4] == 'g' || ext[4] == 'G')) {
            return true;
        }
    }
    return false;
}

/* 选定开机画面路径：优先 startup.jpg / startup.jpeg，其次 pic 目录下按名字
   排序第一张 JPG/JPEG。开机画面必须使用 JPG 格式。 */
static bool pick_jpg_path(char *out, size_t out_len)
{
    const char *cands[2] = { BOOT_IMG_DEFAULT, BOOT_IMG_DEFAULT2 };
    for (int i = 0; i < 2; i++) {
        FILE *fp = fopen(cands[i], "rb");
        if (fp != NULL) {
            fclose(fp);
            snprintf(out, out_len, "%s", cands[i]);
            return true;
        }
    }

    DIR *dir = opendir(BOOT_IMG_DIR);
    if (dir == NULL) {
        return false;
    }

    char best[BOOT_IMG_PATH_MAX] = {0};
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.' || !ends_with_jpg(name)) {
            continue;
        }
        if (best[0] == '\0' || strcmp(name, best) < 0) {
            snprintf(best, sizeof(best), "%s", name);
        }
    }
    closedir(dir);

    if (best[0] == '\0') {
        return false;
    }
    snprintf(out, out_len, "%s/%s", BOOT_IMG_DIR, best);
    return true;
}

/* 读整个文件到 PSRAM（失败退回内部堆）；返回指针由 heap_caps_free 释放 */
static uint8_t *read_file(const char *path, size_t *out_size)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz <= 0 || (unsigned long)sz > BOOT_IMG_MAX_JPG) {
        fclose(fp);
        return NULL;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }

    uint8_t *buf = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc((size_t)sz, MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        fclose(fp);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) {
        heap_caps_free(buf);
        return NULL;
    }
    *out_size = (size_t)sz;
    return buf;
}

const lv_image_dsc_t *boot_splash_img_get(void)
{
    if (s_tried) {
        return s_result;
    }
    s_tried = true;

    if (!sd_card_is_mounted()) {
        ESP_LOGW(TAG, "SD 卡未挂载，跳过 TF 卡开机画面");
        return NULL;
    }

    char path[BOOT_IMG_PATH_MAX];
    if (!pick_jpg_path(path, sizeof(path))) {
        ESP_LOGW(TAG, "未找到开机画面（%s/startup.jpg 或任意 .jpg/.jpeg），保持黑屏", BOOT_IMG_DIR);
        return NULL;
    }

    size_t jpg_size = 0;
    uint8_t *jpg = read_file(path, &jpg_size);
    if (jpg == NULL) {
        ESP_LOGW(TAG, "读取开机画面失败：%s", path);
        return NULL;
    }

    /* 解码 JPEG（优先硬件，失败自动软件兜底）并等比缩放装进 460×460；
       非正方形图片缩放到 ≤460×460，由调用方居中显示（root 已是黑底）。 */
    lv_image_dsc_t img = {0};
    esp_err_t err = cover_jpeg_decode_fit(jpg, (uint32_t)jpg_size, BOOT_IMG_W, BOOT_IMG_H, &img);
    heap_caps_free(jpg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "JPEG 解码失败（%s）：%s", path, esp_err_to_name(err));
        if (img.data != NULL) {
            cover_jpeg_free(&img);
        }
        return NULL;
    }

    s_dsc = img;
    s_result = &s_dsc;
    ESP_LOGI(TAG, "开机画面已从 TF 卡加载：%s（%ux%u RGB565，%u KB）",
             path, (unsigned)s_dsc.header.w, (unsigned)s_dsc.header.h,
             (unsigned)(s_dsc.data_size / 1024));
    return s_result;
}
