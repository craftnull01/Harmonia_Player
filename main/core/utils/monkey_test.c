// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/utils/monkey_test.h"

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "monkey_test";

/* 手势节奏：每帧 60ms，一个手势 10 帧移动 ≈ 0.6s，抬手后停 4 帧再下一个 */
#define MONKEY_GESTURE_FRAMES 10   /* 每个手势的移动帧数 */
#define MONKEY_GESTURE_GAP    4    /* 手势之间的空闲帧数 */
#define MONKEY_ROUNDS         3    /* 重复轮数（3 轮后自动停止，避免长期占用触摸） */

static lv_point_t s_pt;            /* 当前模拟触点 */
static lv_indev_state_t s_state;   /* 当前按下/抬起状态 */
static int s_gesture;              /* 当前手势 0..3 */
static int s_frame;                /* 手势内帧号 */
static int s_rounds;               /* 已完成轮数 */

/* 四个手势的起止点（460×460 屏；状态栏高 46、底部把手 69）。
   ⚠ 用户约定：左滑 = 手指从左到右（切到上一页），右滑 = 从右到左。 */
static const lv_point_t k_gestures[4][2] = {
    { { 100, 230 }, { 400, 230 } },   /* 左滑（左→右）：tab 2 → tab 1 歌曲列表 */
    { { 400, 230 }, { 100, 230 } },   /* 右滑（右→左）：tab 1 → tab 2 正在播放 */
    { { 230, 20 },  { 230, 420 } },   /* 下拉：展开通知栏（起点在顶部状态栏触发区） */
    { { 230, 420 }, { 230, 40 } },    /* 上推：收回通知栏（起点在底部把手区） */
};

/* 虚拟 indev 的读回调：把状态机里的坐标/状态交给 LVGL */
static void monkey_indev_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point = s_pt;
    data->state = s_state;
}

/* 60ms 定时器（在 LVGL 任务里跑）：推进手势状态机 */
static void monkey_timer_cb(lv_timer_t *t)
{
    if (s_gesture >= 4) {
        s_rounds++;
        if (s_rounds >= MONKEY_ROUNDS) {
            s_state = LV_INDEV_STATE_RELEASED;
            lv_timer_del(t);
            ESP_LOGW(TAG, "%d rounds done", s_rounds);
            return;
        }
        s_gesture = 0;
        s_frame = 0;
    }

    const lv_point_t *from = &k_gestures[s_gesture][0];
    const lv_point_t *to = &k_gestures[s_gesture][1];

    if (s_frame == 0) {
        /* 按下：落在手势起点 */
        s_pt = *from;
        s_state = LV_INDEV_STATE_PRESSED;
        s_frame = 1;
        return;
    }
    if (s_frame <= MONKEY_GESTURE_FRAMES) {
        /* 移动：线性插值到终点（LVGL 按帧读取，形成拖拽手势） */
        s_pt.x = from->x + (to->x - from->x) * s_frame / MONKEY_GESTURE_FRAMES;
        s_pt.y = from->y + (to->y - from->y) * s_frame / MONKEY_GESTURE_FRAMES;
        s_state = LV_INDEV_STATE_PRESSED;
        s_frame++;
        return;
    }
    /* 抬手 + 间隔帧 */
    s_state = LV_INDEV_STATE_RELEASED;
    if (++s_frame >= MONKEY_GESTURE_FRAMES + MONKEY_GESTURE_GAP + 2) {
        s_gesture++;
        s_frame = 0;
    }
}

void monkey_test_start(void)
{
    s_pt.x = 230;
    s_pt.y = 230;
    s_state = LV_INDEV_STATE_RELEASED;

    lv_indev_t *indev = lv_indev_create();
    if (indev == NULL) {
        ESP_LOGW(TAG, "indev create failed");
        return;
    }
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, monkey_indev_read_cb);
    lv_timer_create(monkey_timer_cb, 60, NULL);

    ESP_LOGW(TAG, "gesture simulation started (%d rounds)", MONKEY_ROUNDS);
}
