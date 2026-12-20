#include "ui/clock_display.h"

#include "ui/clock_text.h"

#include <stddef.h>
#include <string.h>

#include "lvgl.h"

/* 最多同时挂多少个 label：状态栏 + 下拉通知栏，留两个余量 */
#define CLOCK_DISPLAY_MAX_LABELS  4

/* 时间刷新周期（ms）：只显示时/分，1 秒轮询足以在分钟跳变时及时更新 */
#define CLOCK_DISPLAY_TICK_MS     1000

static lv_obj_t *s_labels[CLOCK_DISPLAY_MAX_LABELS];  /* 已挂 label（NULL=空槽） */
static lv_timer_t *s_tick_timer = NULL;               /* 1 秒刷新定时器（常驻） */

/* 把文本写给所有已挂 label（内容相同不重复设，避免多余重绘） */
static void labels_set_text(const char *text)
{
    for (size_t i = 0; i < CLOCK_DISPLAY_MAX_LABELS; i++) {
        lv_obj_t *label = s_labels[i];
        if (label == NULL) {
            continue;
        }
        const char *cur = lv_label_get_text(label);
        if (cur == NULL || strcmp(cur, text) != 0) {
            lv_label_set_text(label, text);
        }
    }
}

/* label 被删除时自动摘除登记（本项目里两者都常驻，这里只是防御悬垂指针） */
static void label_deleted_cb(lv_event_t *e)
{
    lv_obj_t *label = (lv_obj_t *)lv_event_get_target(e);
    for (size_t i = 0; i < CLOCK_DISPLAY_MAX_LABELS; i++) {
        if (s_labels[i] == label) {
            s_labels[i] = NULL;
        }
    }
}

/* 按当前时制把时间写给所有 label（RTC 不可用时是 --:--） */
static void render_time(void)
{
    char buf[8];
    ui_clock_text(buf, sizeof(buf));
    labels_set_text(buf);
}

/* 1 秒定时器：把当前时间写给所有已挂 label。 */
static void tick_cb(lv_timer_t *timer)
{
    (void)timer;
    render_time();
}

/* 惰性创建 1 秒定时器（第一个 label 挂上时） */
static void ensure_timer(void)
{
    if (s_tick_timer != NULL) {
        return;
    }
    s_tick_timer = lv_timer_create(tick_cb, CLOCK_DISPLAY_TICK_MS, NULL);
}

void clock_display_attach(lv_obj_t *label)
{
    if (label == NULL) {
        return;
    }
    for (size_t i = 0; i < CLOCK_DISPLAY_MAX_LABELS; i++) {
        if (s_labels[i] == label) {
            return;   /* 已挂过 */
        }
    }
    for (size_t i = 0; i < CLOCK_DISPLAY_MAX_LABELS; i++) {
        if (s_labels[i] == NULL) {
            s_labels[i] = label;
            lv_obj_add_event_cb(label, label_deleted_cb, LV_EVENT_DELETE, NULL);
            break;
        }
    }
    ensure_timer();
    /* 立即填充一次，避免 label 停在创建时的占位文本 */
    render_time();
}
