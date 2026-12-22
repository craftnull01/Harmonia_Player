#include "ui/toast.h"

#include "core/fonts/system_font.h"

#include <stdio.h>

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "toast";

/* ------------------------------------------------------------------ */
/* 外观/行为参数                                                        */
/* ------------------------------------------------------------------ */

/* Harmonia 统一提示：黑底白字、小圆角、固定两秒后渐隐；不再带倒计时环。 */
#define TOAST_BG_COLOR       lv_color_black()
#define TOAST_RADIUS         8
#define TOAST_DURATION_MS    2000
#define TOAST_TICK_MS        50
#define TOAST_FADE_MS        220
#define TOAST_BOTTOM_MARGIN  28
#define TOAST_PAD_H          14
#define TOAST_PAD_V          8
#define TOAST_TEXT_MAX       128

/* ------------------------------------------------------------------ */
/* 模块状态                                                            */
/* ------------------------------------------------------------------ */

static lv_obj_t    *s_toast   = NULL;
static lv_obj_t    *s_label   = NULL;
static lv_timer_t  *s_timer   = NULL;
static char         s_text[TOAST_TEXT_MAX];
static int32_t      s_remain_ms = 0;

/* ------------------------------------------------------------------ */
/* 动画                                                                */
/* ------------------------------------------------------------------ */

static void toast_fade_exec_cb(void *var, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

/* 显示两秒后只做透明度渐隐，不再有位移或圆环；结束后隐藏等待复用。 */
static void toast_hide_ready_cb(lv_anim_t *a)
{
    (void)a;
    lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
}

static void toast_fade_out(void)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_toast);
    lv_anim_set_exec_cb(&a, toast_fade_exec_cb);
    lv_anim_set_ready_cb(&a, toast_hide_ready_cb);
    lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_time(&a, TOAST_FADE_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

static void toast_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_remain_ms <= 0) {
        return;
    }
    s_remain_ms -= TOAST_TICK_MS;
    if (s_remain_ms <= 0) {
        s_remain_ms = 0;
        toast_fade_out();
    }
}

/* ------------------------------------------------------------------ */
/* 创建                                                               */
/* ------------------------------------------------------------------ */

static void toast_create(void)
{
    lv_obj_t *top = lv_layer_top();

    s_toast = lv_obj_create(top);
    lv_obj_set_size(s_toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_toast, TOAST_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(s_toast, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_toast, TOAST_RADIUS, 0);
    lv_obj_set_style_border_width(s_toast, 0, 0);
    lv_obj_set_style_pad_left(s_toast, TOAST_PAD_H, 0);
    lv_obj_set_style_pad_right(s_toast, TOAST_PAD_H, 0);
    lv_obj_set_style_pad_top(s_toast, TOAST_PAD_V, 0);
    lv_obj_set_style_pad_bottom(s_toast, TOAST_PAD_V, 0);
    lv_obj_clear_flag(s_toast, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_scrollbar_mode(s_toast, LV_SCROLLBAR_MODE_OFF);

    s_label = lv_label_create(s_toast);
    lv_label_set_text(s_label, "");
    lv_obj_set_style_text_font(s_label, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(s_label, lv_color_white(), 0);
    lv_obj_set_style_text_line_space(s_label, 0, 0);
    lv_obj_set_style_opa(s_toast, LV_OPA_COVER, 0);
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -TOAST_BOTTOM_MARGIN);

    s_timer = lv_timer_create(toast_timer_cb, TOAST_TICK_MS, NULL);
    ESP_LOGI(TAG, "toast created on lv_layer_top");
}

/* ------------------------------------------------------------------ */
/* 公共 API                                                            */
/* ------------------------------------------------------------------ */

void ui_toast_show(const char *text)
{
    if (text == NULL) {
        return;
    }
    if (s_toast == NULL) {
        toast_create();
    }

    /* 保证 Toast 位于时间弹窗等后创建的覆盖层之上。 */
    lv_obj_move_foreground(s_toast);

    /* 新提示打断旧渐隐：取消动画并恢复完全不透明，重新计固定两秒。 */
    lv_anim_del(s_toast, NULL);
    lv_obj_set_style_opa(s_toast, LV_OPA_COVER, 0);

    snprintf(s_text, sizeof(s_text), "%s", text);
    lv_label_set_text(s_label, s_text);
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -TOAST_BOTTOM_MARGIN);

    s_remain_ms = TOAST_DURATION_MS;
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_HIDDEN);

    ESP_LOGI(TAG, "toast (2000 ms): %s", s_text);
}

void ui_toast_show_ms(const char *text, uint32_t duration_ms)
{
    /* 旧调用方仍可传时长，但产品要求所有 Toast 统一固定显示两秒。 */
    (void)duration_ms;
    ui_toast_show(text);
}
