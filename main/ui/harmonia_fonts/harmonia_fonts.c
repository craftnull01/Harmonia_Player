#include "ui/harmonia_fonts/harmonia_fonts.h"

#include "core/fonts/system_font.h"

extern const lv_font_t font_grid_cjk_16;
extern const lv_font_t font_grid_num_48;

static lv_font_t s_cjk_font;
static lv_font_t s_num_font;
static bool s_fonts_ready;

/*
 * 复制公开字体描述符再挂 fallback，不修改转换产物原本的静态定义。
 * 系统 NPF 在 main_ui_create 之前已经完成 mmap，这里只保存指针。
 */
static void harmonia_fonts_init(void)
{
    if (s_fonts_ready) {
        return;
    }
    s_cjk_font = font_grid_cjk_16;
    const lv_font_t *system_full = system_font_get();
    if (system_full != NULL) {
        s_cjk_font.fallback = system_full;
    }
    s_num_font = font_grid_num_48;
    /* 12 小时制的“上午/下午”不在数字字体里，借 CJK 16 补字。 */
    s_num_font.fallback = &s_cjk_font;
    s_fonts_ready = true;
}

const lv_font_t *harmonia_font_cjk(void)
{
    harmonia_fonts_init();
    return &s_cjk_font;
}

const lv_font_t *harmonia_font_num(void)
{
    harmonia_fonts_init();
    return &s_num_font;
}

/*
 * 动态正文统一使用 24px NPF 全字库。
 * 16px 常用字表只能作为固定 UI 文案的兜底来源，不能和 NPF 24px 混在同一行。
 */
const lv_font_t *harmonia_font_content(void)
{
    const lv_font_t *full = system_font_get();
    return (full != NULL) ? full : harmonia_font_cjk();
}
