/**
 * @file settings_page_sleep.c
 * @brief 「睡眠定时器」页片段（被 settings_main.c include，不单独编译）
 *
 * 三项：开机自动开启（三档循环）/ 时间段（滚轮弹窗，可跨零点）/ 清醒感知，
 * 底部说明清醒感知与休眠行为。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* 睡眠定时「开机自动开启」三档的显示文字（下标 = config_store_sleep_auto_t） */
static const char *const SLEEP_AUTO_TXT[] = {
    "总是关闭", "按时间段", "总是开启",
};

/* 本页三行的右侧状态文字 + 页面句柄 */
static lv_obj_t *s_sleep_auto_status  = NULL;   /* 睡眠定时器（自动开启模式） */
static lv_obj_t *s_sleep_range_status = NULL;   /* 睡眠定时器（时间段） */
static lv_obj_t *s_awake_status       = NULL;   /* 清醒感知 */
static lv_obj_t *s_sleep_page         = NULL;   /* 睡眠定时器页（懒加载） */

/* 时间段显示："22:00 - 06:00"（跨零点也照原样显示，不额外解释） */
static void sleep_range_format(char *buf, size_t size)
{
    snprintf(buf, size, "%02u:00 - %02u:00",
             (unsigned)config_store_get_sleep_range_start_hour(),
             (unsigned)config_store_get_sleep_range_end_hour());
}

/* 睡眠定时器「开机自动开启」：点击在 三档之间循环
   总是关闭 → 按时间段 → 总是开启 → 总是关闭…
   （只是下次开机的判定；不会立刻启动/关闭当前定时） */
static void sleep_auto_row_cb(lv_event_t *e)
{
    (void)e;
    uint8_t mode = (uint8_t)config_store_get_sleep_auto_mode();
    mode = (uint8_t)((mode + 1) % CONFIG_STORE_SLEEP_AUTO_COUNT);
    config_store_set_sleep_auto_mode((config_store_sleep_auto_t)mode);
    ESP_LOGI(TAG, "sleep auto mode -> %u", (unsigned)mode);
    menu_refresh_root();
}

/* 时间段选择回调（滚轮弹窗保存）：写配置并刷新本页状态文字 */
static void sleep_range_saved_cb(uint8_t start_hour, uint8_t end_hour)
{
    config_store_set_sleep_range_hours(start_hour, end_hour);
    ESP_LOGI(TAG, "sleep range -> %02u:00 - %02u:00", (unsigned)start_hour,
             (unsigned)end_hour);
    menu_refresh_root();
}

/* 睡眠定时器「时间段」：打开 开始/结束 小时滚轮弹窗 */
static void sleep_range_row_cb(lv_event_t *e)
{
    (void)e;
    time_date_popup_show_hour_range("睡眠时间段",
                                    config_store_get_sleep_range_start_hour(),
                                    config_store_get_sleep_range_end_hour(),
                                    sleep_range_saved_cb);
}

/* 清醒感知开关：点击切换并持久化 */
static void awake_row_cb(lv_event_t *e)
{
    (void)e;
    bool on = !config_store_get_sleep_awake();
    config_store_set_sleep_awake(on);
    ESP_LOGI(TAG, "sleep awake -> %d", (int)on);
    menu_refresh_root();
}

/* 睡眠定时器子页：开机默认开启 + 清醒感知开关，
   底部放清醒感知与休眠行为说明 */
static lv_obj_t *sleep_page_build(void)
{
    if (s_sleep_page != NULL) {
        return s_sleep_page;
    }
    lv_obj_t *sleep_page = lv_menu_page_create(s_menu, (char *)"睡眠定时器");
    page_style_apply(sleep_page);

    /* 开机自动开启：点击在 总是关闭 / 按时间段 / 总是开启 之间循环 */
    lv_obj_t *sleep_toggle = menu_row_create(sleep_page, NULL,
                                             "开机自动开启", &s_sleep_auto_status);
    lv_obj_add_flag(sleep_toggle, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(sleep_toggle, sleep_auto_row_cb, LV_EVENT_CLICKED, NULL);

    /* 时间段：开始/结束小时滚轮弹窗（仅「按时间段」模式生效，支持跨零点） */
    lv_obj_t *range_row = menu_row_create(sleep_page, NULL,
                                          "时间段", &s_sleep_range_status);
    lv_obj_add_flag(range_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(range_row, sleep_range_row_cb, LV_EVENT_CLICKED, NULL);

    /* 睡眠清醒感知：开关（睡眠定时器的子功能，一并收进本子菜单） */
    lv_obj_t *awake_toggle = menu_row_create(sleep_page, NULL,
                                             "清醒感知", &s_awake_status);
    lv_obj_add_flag(awake_toggle, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(awake_toggle, awake_row_cb, LV_EVENT_CLICKED, NULL);

    /* 底部说明：按**段落拆成多条**独立行卡片（每段一张卡）。
       ⚠ 性能原因（实测本页滚动卡顿）：原先整页说明写成**一个**超长
       `LV_LABEL_LONG_WRAP` 标签，标签高度数百像素；LVGL 的失效区域按
       **对象整体**计算，滚动时只要有一行文字在视口内，整个大标签都会被
       重绘（含视口外的部分），换行计算与字形渲染都在同一帧里做。
       拆成多张卡片后，每帧只有与失效区域相交的卡片重绘，滚动明显顺畅。
       ⚠ 后续给本菜单加说明文字时，请沿用"一段一卡"，不要写回单个长标签。 */
    menu_note_row_create(sleep_page,
        "开启清醒感知后，若在睡眠定时器期间进行操作，剩余时间会按照一定比例增加，"
        "让您在入梦前音乐不断；倒计时即将结束时，音量会逐渐减小，让音乐自然淡出。");
    menu_refresh_root();   /* 本页三行的状态文字 */
    s_sleep_page = sleep_page;
    ESP_LOGI(TAG, "sleep timer page built");
    return sleep_page;
}
