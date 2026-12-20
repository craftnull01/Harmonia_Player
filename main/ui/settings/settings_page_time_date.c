/**
 * @file settings_page_time_date.c
 * @brief 「时间与日期」页片段（被 settings_main.c include，不单独编译）
 *
 * 四项：设置日期 / 时间设置 / 时区设置 / 时间格式，右侧显示当前值。
 * 日期/时间/时区点击后弹出滚轮弹窗（ui/time_date_popup.c）。
 *
 * ⚠ 「WiFi对时」行已删除（2026-11 用户要求）：它需要切到「里世界」分支完成
 * （连 AP + SNTP 写 RTC），入口统一收进第 4 页「播放设置」九宫格的
 * 「更多功能」（见 ui/settings_page.c 与 settings_inner_confirm.c）。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* 本页四行的右侧状态文字 + 页面句柄 */
static lv_obj_t *s_time_page       = NULL;   /* 时间与日期页（懒加载） */
static lv_obj_t *s_date_status     = NULL;
static lv_obj_t *s_time_status     = NULL;
static lv_obj_t *s_tz_status       = NULL;
static lv_obj_t *s_time_fmt_status = NULL;

/* 刷新「时间与日期」页右侧的日期/时间/时区文字。
   RTC 不可用（未就绪/读失败/时间非法）时日期与时间显示 "--:--:--"；
   时区来自 config_store，始终可显示。 */
static void menu_refresh_time_date(void)
{
    rtc_time_t t;
    bool ok = rtc_is_ready() && (rtc_get_time(&t) == ESP_OK)
           && rtc_time_is_sane(&t);
    char buf[20];

    if (s_date_status != NULL) {
        if (ok) {
            time_date_format_date(&t, buf, sizeof(buf));
        } else {
            snprintf(buf, sizeof(buf), "---- -- --");
        }
        lv_label_set_text(s_date_status, buf);
    }
    if (s_time_status != NULL) {
        if (ok) {
            time_date_format_time(&t, buf, sizeof(buf));
        } else {
            snprintf(buf, sizeof(buf), "--:--:--");
        }
        lv_label_set_text(s_time_status, buf);
    }
    if (s_tz_status != NULL) {
        time_date_format_tz(config_store_get_tz_offset_min(), buf, sizeof(buf));
        lv_label_set_text(s_tz_status, buf);
    }
    if (s_time_fmt_status != NULL) {
        lv_label_set_text(s_time_fmt_status,
                          config_store_get_time_24h() ? "24 小时制" : "12 小时制");
    }
}

/* 「时间与日期」页每秒刷新一次（只在该页可见时读 RTC，I²C 读取 ~1ms）。
   ⚠ 定时器常驻，但 LVGL 在息屏时被挂起，不会在息屏期间读总线。 */
static void time_date_tick_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_time_page == NULL || !lv_obj_is_visible(s_time_page)) {
        return;
    }
    menu_refresh_time_date();
}

/* 时间与日期页的点击回调：设置日期/时间/时区打开滚轮弹窗。
   滚轮弹窗是"半透明遮罩 + 卡片"，挂 lv_layer_top() 覆盖菜单与状态栏。 */
static void time_date_date_row_cb(lv_event_t *e)
{
    (void)e;
    time_date_popup_show_date();
}

static void time_date_time_row_cb(lv_event_t *e)
{
    (void)e;
    time_date_popup_show_time();
}

static void time_date_tz_row_cb(lv_event_t *e)
{
    (void)e;
    time_date_popup_show_tz();
}

/* 时间格式：点击在 24h / 12h 之间切换（12h 不显示上下午），立即写 NVS，
   状态栏/下拉栏的时钟由 config_store 变更回调即时刷新 */
static void time_date_fmt_row_cb(lv_event_t *e)
{
    (void)e;
    bool on = !config_store_get_time_24h();
    config_store_set_time_24h(on);
    menu_refresh_time_date();
    ESP_LOGI(TAG, "time format -> %s", on ? "24h" : "12h");
}

/* 时间与日期子页（2026-11 新增）：
     设置日期 / 时间设置 / 时区设置 / 时间格式 四项，右侧显示当前值。
     RTC 里存的是本地墙钟时间，时区只影响网络对时的 UTC 换算；
     改时区时由弹窗把 RTC 平移，保持绝对时刻不变。
     ⚠ WiFi对时入口已移到播放设置页「更多功能」（见文件头注释）。 */
static lv_obj_t *time_date_page_build(void)
{
    if (s_time_page != NULL) {
        return s_time_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"时间与日期");
    page_style_apply(page);

    lv_obj_t *date_row = menu_row_create(page, NULL, "设置日期",
                                         &s_date_status);
    lv_obj_add_flag(date_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(date_row, time_date_date_row_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *time_row = menu_row_create(page, NULL, "时间设置",
                                         &s_time_status);
    lv_obj_add_flag(time_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(time_row, time_date_time_row_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *tz_row = menu_row_create(page, NULL, "时区设置", &s_tz_status);
    lv_obj_add_flag(tz_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(tz_row, time_date_tz_row_cb, LV_EVENT_CLICKED, NULL);

    /* 时间格式：24 小时制 / 12 小时制（12h 不显示上下午） */
    lv_obj_t *fmt_row = menu_row_create(page, NULL, "时间格式",
                                        &s_time_fmt_status);
    lv_obj_add_flag(fmt_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(fmt_row, time_date_fmt_row_cb, LV_EVENT_CLICKED, NULL);

    /* 弹窗保存/对时成功后刷新本页右侧状态 */
    time_date_popup_set_refresh_cb(menu_refresh_time_date);
    menu_refresh_time_date();

    /* 每秒刷新"时间设置"右侧的秒数（仅本页可见时才真正读 RTC） */
    lv_timer_create(time_date_tick_cb, 1000, NULL);

    s_time_page = page;
    ESP_LOGI(TAG, "time & date page built");
    return page;
}
