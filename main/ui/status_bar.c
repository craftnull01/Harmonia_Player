#include "ui/status_bar.h"

#include "core/fonts/system_font.h"
#include "core/hardware/display.h"
#include "ui/list_common.h"

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "status_bar";

/* 背景渐变动画时长（ms）：与播放页封面渐显/栏恢复同步 */
#define STATUS_BAR_FADE_MS  300

/* ------------------------------------------------------------------ */
/* 状态                                                                */
/* ------------------------------------------------------------------ */

static lv_obj_t *s_status_bar = NULL;   /* 状态栏容器 */
static lv_obj_t *s_title_label = NULL;  /* 中间：页面名 */
static bool s_ui_visible = true;        /* 状态栏整体内容是否显示 */

/* ------------------------------------------------------------------ */
/* 内部实现                                                            */
/* ------------------------------------------------------------------ */

/* 状态栏背景不透明度动画回调 */
static void status_bg_opa_anim_cb(void *var, int32_t value)
{
    lv_obj_set_style_bg_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

lv_obj_t *ui_status_bar_create(lv_obj_t *parent, const char *initial_title)
{
    if (s_status_bar != NULL) {
        return s_status_bar;
    }

    lv_obj_t *status = lv_obj_create(parent != NULL ? parent : lv_scr_act());
    lv_obj_set_size(status, EXAMPLE_LCD_H_RES, UI_STATUS_BAR_H);
    lv_obj_set_pos(status, 0, 0);
    s_status_bar = status;

    /* 半透明黑背景（75%≈191/255）：下面主界面内容隐约透出。
       显式去圆角：默认主题的 lv_obj 带圆角，全宽条两端会显示圆角 */
    lv_obj_set_style_bg_color(status, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(status, UI_STATUS_BAR_BG_OPA, 0);
    lv_obj_set_style_border_width(status, 0, 0);
    lv_obj_set_style_radius(status, 0, 0);
    lv_obj_set_style_pad_all(status, 0, 0);

    /* 中：当前页面名（状态栏只保留页面名；时间和电量在控制中心顶部显示） */
    s_title_label = lv_label_create(status);
    lv_label_set_text(s_title_label,
                      (initial_title != NULL && initial_title[0] != '\0')
                          ? initial_title : "");
    lv_obj_set_style_text_font(s_title_label, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(s_title_label, lv_color_white(), 0);
    lv_obj_align(s_title_label, LV_ALIGN_CENTER, 0, 0);

    ESP_LOGI(TAG, "status bar created (title \"%s\")",
             initial_title != NULL ? initial_title : "");
    return status;
}

void ui_status_bar_set_title(const char *title)
{
    /* 状态栏由调用方晚于主界面创建，页面切换事件可能早于它触发，判空保护 */
    if (s_title_label == NULL || title == NULL) {
        return;
    }
    lv_label_set_text(s_title_label, title);
}

void ui_status_bar_set_ui_visible(bool visible)
{
    if (s_status_bar == NULL) {
        return;
    }
    s_ui_visible = visible;
    /* 立即设置前先删除进行中的背景渐变动画，避免动画回调覆盖新值 */
    lv_anim_del(s_status_bar, status_bg_opa_anim_cb);
    if (visible && s_ui_visible) {
        /* 恢复：半透明黑背景 + 显示页面名 label */
        lv_obj_set_style_bg_opa(s_status_bar, UI_STATUS_BAR_BG_OPA, 0);
        lv_obj_clear_flag(s_title_label, LV_OBJ_FLAG_HIDDEN);
    } else {
        /* 隐藏：背景完全透明 + 内容 label 隐藏。
           ⚠ 不删除状态栏对象、不清 CLICKABLE：通知栏下拉事件挂载在
           状态栏上，需保留事件接收（供全屏封面时下拉通知栏） */
        lv_obj_set_style_bg_opa(s_status_bar, LV_OPA_TRANSP, 0);
        lv_obj_add_flag(s_title_label, LV_OBJ_FLAG_HIDDEN);
    }
}

void ui_status_bar_set_bg_opa(lv_opa_t opa, bool animated)
{
    if (s_status_bar == NULL) {
        return;
    }
    if (!animated) {
        /* 立即设置（滚动开始时直接不透明纯黑，滚动期间省去 alpha 混合） */
        lv_anim_del(s_status_bar, status_bg_opa_anim_cb);
        lv_obj_set_style_bg_opa(s_status_bar, opa, 0);
        return;
    }
    /* 渐变设置（滚动停止后与播放页封面渐显同步恢复半透明） */
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_status_bar);
    lv_anim_set_exec_cb(&a, status_bg_opa_anim_cb);
    lv_anim_set_values(&a, (int32_t)lv_obj_get_style_bg_opa(s_status_bar, 0), opa);
    lv_anim_set_time(&a, STATUS_BAR_FADE_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_start(&a);
}
