/**
 * @file settings_page_display.c
 * @brief 「显示设置」及其子页片段（被 settings_main.c include，不单独编译）
 *
 * 页面树：
 *   - 显示设置（入口页）：屏幕超时 / 歌词显示屏幕超时 / 屏幕旋转方向 / 触屏校准；
 *   - 屏幕超时：7 档（10 秒 ~ 10 分钟），选完返回「显示设置」；
 *   - 歌词显示屏幕超时：档位与屏幕超时相同（10 秒 ~ 10 分钟，默认 10 分钟），
 *     只在播放页歌词层显示时生效；
 *   - 屏幕旋转方向：0/90/180/270 四档，点击立即生效（PPA 硬件旋转）；
 *   - 触屏校准：右撇子 / 左撇子，立即生效。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* ------------------------------------------------------------------ */
/* 档位表                                                               */
/* ------------------------------------------------------------------ */

/* 屏幕自动息屏档位（秒）：10秒/15秒/30秒/1分钟/2分钟/5分钟/10分钟 */
static const uint32_t SCREEN_OFF_STEPS[] = { 10, 15, 30, 60, 120, 300, 600 };
#define SCREEN_OFF_STEP_COUNT  (sizeof(SCREEN_OFF_STEPS) / sizeof(SCREEN_OFF_STEPS[0]))
static const char *const SCREEN_OFF_STEP_TXT[] = {
    "10 秒", "15 秒", "30 秒", "1 分钟", "2 分钟", "5 分钟", "10 分钟",
};

/* 画面旋转档位（顺时针，PPA 硬件旋转）与触屏校准档位。
   旋转作用于画面，触摸坐标会跟随旋转（见 core/ui/lvgl_port.c 的触摸变换）；
   左右手决定 29/30 缩放的锚角：右撇子=旋转后左上角，左撇子=旋转后右上角 */
#define ROTATION_STEP_COUNT  4
static const uint16_t ROTATION_STEPS[ROTATION_STEP_COUNT] = { 0, 90, 180, 270 };
static const char *const ROTATION_TXT[ROTATION_STEP_COUNT] = {
    "不旋转", "90°（顺时针）", "180°", "270°（顺时针）",
};
#define HAND_STEP_COUNT  2
static const char *const HAND_TXT[HAND_STEP_COUNT] = { "右撇子", "左撇子" };

/* ------------------------------------------------------------------ */
/* 页面与行句柄                                                         */
/* ------------------------------------------------------------------ */

static lv_obj_t *s_display_page    = NULL;   /* 显示设置（屏幕超时/歌词超时/旋转/触屏校准） */
static lv_obj_t *s_screen_off_page = NULL;   /* 屏幕超时（显示设置的子页） */
static lv_obj_t *s_lyrics_timeout_page = NULL; /* 歌词显示屏幕超时（显示设置的子页） */
static lv_obj_t *s_rotation_page   = NULL;   /* 屏幕旋转方向（显示设置的子页） */
static lv_obj_t *s_hand_page       = NULL;   /* 触屏校准（显示设置的子页） */

/* 显示设置各行的右侧状态文字 */
static lv_obj_t *s_screen_off_status = NULL;   /* 屏幕超时（当前档位） */
static lv_obj_t *s_lyrics_timeout_status = NULL; /* 歌词显示屏幕超时（当前档位） */
static lv_obj_t *s_rotation_status   = NULL;   /* 屏幕旋转方向 */
static lv_obj_t *s_hand_status       = NULL;   /* 触屏校准（右/左撇子） */

/* 档位子页的行对象（选中项高亮刷新用） */
static lv_obj_t *s_screen_off_rows[SCREEN_OFF_STEP_COUNT] = { NULL };
static lv_obj_t *s_lyrics_timeout_rows[SCREEN_OFF_STEP_COUNT] = { NULL };
static lv_obj_t *s_rotation_rows[ROTATION_STEP_COUNT] = { NULL };
static lv_obj_t *s_hand_rows[HAND_STEP_COUNT] = { NULL };

/* ------------------------------------------------------------------ */
/* 状态刷新                                                             */
/* ------------------------------------------------------------------ */

/* 把自动息屏秒数格式化为档位文字（匹配档位表则用档位名，否则秒/分钟） */
static void screen_off_format(uint32_t sec, char *buf, size_t size)
{
    for (size_t i = 0; i < SCREEN_OFF_STEP_COUNT; i++) {
        if (SCREEN_OFF_STEPS[i] == sec) {
            snprintf(buf, size, "%s", SCREEN_OFF_STEP_TXT[i]);
            return;
        }
    }
    if (sec >= 60 && sec % 60 == 0) {
        snprintf(buf, size, "%u 分钟", (unsigned)(sec / 60));
    } else {
        snprintf(buf, size, "%u 秒", (unsigned)sec);
    }
}

/* 刷新息屏档位子页的选中高亮（进入子页/切换档位后调用）。
   档位行没有图标，标题 label 是行内第 0 个子对象 */
static void menu_refresh_screen_off_sel(void)
{
    uint32_t cur = config_store_get_screen_off_s();
    for (size_t i = 0; i < SCREEN_OFF_STEP_COUNT; i++) {
        if (s_screen_off_rows[i] == NULL) {
            continue;
        }
        lv_obj_t *lbl = lv_obj_get_child(s_screen_off_rows[i], 0);
        if (lbl != NULL) {
            lv_obj_set_style_text_color(lbl,
                (SCREEN_OFF_STEPS[i] == cur) ? TEXT_HL_COLOR : TEXT_COLOR, 0);
        }
    }
}

/* 刷新歌词超时档位子页的选中高亮（档位与屏幕超时相同） */
static void menu_refresh_lyrics_timeout_sel(void)
{
    uint32_t cur = config_store_get_lyrics_timeout_s();
    for (size_t i = 0; i < SCREEN_OFF_STEP_COUNT; i++) {
        if (s_lyrics_timeout_rows[i] == NULL) {
            continue;
        }
        lv_obj_t *lbl = lv_obj_get_child(s_lyrics_timeout_rows[i], 0);
        if (lbl != NULL) {
            lv_obj_set_style_text_color(lbl,
                (SCREEN_OFF_STEPS[i] == cur) ? TEXT_HL_COLOR : TEXT_COLOR, 0);
        }
    }
}

/* 刷新「显示设置」页各行的右侧状态（屏幕超时 / 歌词超时 / 旋转 / 触屏校准）。
   屏幕超时行的句柄与 menu_refresh_root 共用（根页面不再显示它，但刷新无害）。 */
static void menu_refresh_display(void)
{
    if (s_screen_off_status != NULL) {
        char buf[16];
        screen_off_format(config_store_get_screen_off_s(), buf, sizeof(buf));
        lv_label_set_text(s_screen_off_status, buf);
    }
    if (s_lyrics_timeout_status != NULL) {
        char buf[16];
        screen_off_format(config_store_get_lyrics_timeout_s(), buf, sizeof(buf));
        lv_label_set_text(s_lyrics_timeout_status, buf);
    }
    if (s_rotation_status != NULL) {
        const uint16_t deg = config_store_get_display_rotation();
        if (deg == 0) {
            lv_label_set_text(s_rotation_status, "不旋转");
        } else {
            char buf[12];
            snprintf(buf, sizeof(buf), "%u°", (unsigned)deg);
            lv_label_set_text(s_rotation_status, buf);
        }
    }
    if (s_hand_status != NULL) {
        lv_label_set_text(s_hand_status,
                          config_store_get_touch_left_handed() ? "左撇子" : "右撇子");
    }
}

/* 刷新旋转档位子页的选中高亮（进入子页/切换档位后调用）。
   档位行没有图标，标题 label 是行内第 0 个子对象 */
static void menu_refresh_rotation_sel(void)
{
    const uint16_t cur = config_store_get_display_rotation();
    for (size_t i = 0; i < ROTATION_STEP_COUNT; i++) {
        if (s_rotation_rows[i] == NULL) {
            continue;
        }
        lv_obj_t *lbl = lv_obj_get_child(s_rotation_rows[i], 0);
        if (lbl != NULL) {
            lv_obj_set_style_text_color(lbl,
                (ROTATION_STEPS[i] == cur) ? TEXT_HL_COLOR : TEXT_COLOR, 0);
        }
    }
}

/* 刷新触屏校准子页的选中高亮（0=右撇子，1=左撇子） */
static void menu_refresh_hand_sel(void)
{
    const uint8_t cur = config_store_get_touch_left_handed() ? 1 : 0;
    for (size_t i = 0; i < HAND_STEP_COUNT; i++) {
        if (s_hand_rows[i] == NULL) {
            continue;
        }
        lv_obj_t *lbl = lv_obj_get_child(s_hand_rows[i], 0);
        if (lbl != NULL) {
            lv_obj_set_style_text_color(lbl,
                (i == cur) ? TEXT_HL_COLOR : TEXT_COLOR, 0);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 交互事件                                                             */
/* ------------------------------------------------------------------ */

/* 屏幕超时档位行：点击设置并返回「显示设置」页（2026-11 起本页挂在
   显示设置下，不再直接回根页面）。 */
static void screen_off_row_cb(lv_event_t *e)
{
    uint32_t idx = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    uint32_t sec = SCREEN_OFF_STEPS[idx];
    config_store_set_screen_off_s(sec);
    ESP_LOGI(TAG, "screen off -> %u s", (unsigned)sec);
    menu_refresh_screen_off_sel();
    menu_refresh_display();
    menu_return_to(s_display_page);
}

/* 歌词显示屏幕超时档位行：档位与屏幕超时相同，点击设置并返回「显示设置」 */
static void lyrics_timeout_row_cb(lv_event_t *e)
{
    uint32_t idx = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    uint32_t sec = SCREEN_OFF_STEPS[idx];
    config_store_set_lyrics_timeout_s(sec);
    ESP_LOGI(TAG, "lyrics screen timeout -> %u s", (unsigned)sec);
    menu_refresh_lyrics_timeout_sel();
    menu_refresh_display();
    menu_return_to(s_display_page);
}

/* 旋转档位：点击后**立即生效**（PPA 硬件旋转），触摸坐标同时跟随旋转。
   ⚠ 先 lvgl_port_set_display_rotation（失败=PPA 不可用，则不写 NVS、保持原角），
   成功后再持久化；整屏重绘由 lvgl_port_set_display_rotation 内部完成。 */
static void rotation_row_cb(lv_event_t *e)
{
    const uint32_t idx = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    const uint16_t deg = ROTATION_STEPS[idx];
    if (!lvgl_port_set_display_rotation(deg)) {
        ESP_LOGW(TAG, "display rotation -> %u deg failed (PPA unavailable)",
                 (unsigned)deg);
        return;
    }
    config_store_set_display_rotation(deg);
    ESP_LOGI(TAG, "display rotation -> %u deg (touch follows)", (unsigned)deg);
    menu_refresh_rotation_sel();
    menu_refresh_display();
    menu_return_to(s_display_page);
}

/* 触屏校准：右撇子（0）/左撇子（1），立即生效（触摸 read_cb 每次轮询都读配置） */
static void hand_row_cb(lv_event_t *e)
{
    const uint32_t idx = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    const bool left = (idx == 1);
    config_store_set_touch_left_handed(left);
    menu_refresh_hand_sel();
    menu_refresh_display();
    ESP_LOGI(TAG, "touch calibration -> %s", left ? "left-handed" : "right-handed");
    menu_return_to(s_display_page);
}

/* ------------------------------------------------------------------ */
/* 页面构建                                                             */
/* ------------------------------------------------------------------ */

/* 1. 屏幕超时（原「屏幕自动息屏」，2026-11 起是「显示设置」的第一项）：
   选择档位。 */
static lv_obj_t *screen_off_page_build(void)
{
    if (s_screen_off_page != NULL) {
        return s_screen_off_page;
    }
    lv_obj_t *screen_off_page = lv_menu_page_create(s_menu, (char *)"屏幕超时");
    page_style_apply(screen_off_page);
    for (size_t i = 0; i < SCREEN_OFF_STEP_COUNT; i++) {
        lv_obj_t *opt = menu_row_create(screen_off_page, NULL,
                                        SCREEN_OFF_STEP_TXT[i], NULL);
        lv_obj_add_flag(opt, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(opt, screen_off_row_cb, LV_EVENT_CLICKED,
                            (void *)(uintptr_t)i);
        s_screen_off_rows[i] = opt;
    }
    menu_refresh_screen_off_sel();
    s_screen_off_page = screen_off_page;
    ESP_LOGI(TAG, "screen off page built");
    return screen_off_page;
}

/* 2. 歌词显示屏幕超时：档位与屏幕超时相同（10 秒 ~ 10 分钟），默认 10 分钟。
   只在播放页歌词层显示时替代普通屏幕超时。 */
static lv_obj_t *lyrics_timeout_page_build(void)
{
    if (s_lyrics_timeout_page != NULL) {
        return s_lyrics_timeout_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"歌词显示屏幕超时");
    page_style_apply(page);
    for (size_t i = 0; i < SCREEN_OFF_STEP_COUNT; i++) {
        lv_obj_t *opt = menu_row_create(page, NULL, SCREEN_OFF_STEP_TXT[i], NULL);
        lv_obj_add_flag(opt, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(opt, lyrics_timeout_row_cb, LV_EVENT_CLICKED,
                            (void *)(uintptr_t)i);
        s_lyrics_timeout_rows[i] = opt;
    }
    menu_note_row_create(page,
        "仅在播放页显示歌词时生效；切换到其它界面或没有歌词时，仍按「屏幕超时」计时。");
    menu_refresh_lyrics_timeout_sel();
    s_lyrics_timeout_page = page;
    ESP_LOGI(TAG, "lyrics screen timeout page built");
    return page;
}

/* 3. 显示设置子页（2026-11 新页）：屏幕超时 / 歌词显示屏幕超时 /
   屏幕旋转方向 / 触屏校准。四个入口都是懒加载子页。
   ⚠ 屏幕超时页原本直接挂在根页面，现按用户要求收进本页；它选完档位后
   返回的是本页（见 screen_off_row_cb 的 menu_return_to）。 */
static lv_obj_t *display_page_build(void)
{
    if (s_display_page != NULL) {
        return s_display_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"显示设置");
    page_style_apply(page);

    lazy_row_create(page, NULL, "屏幕超时", &s_screen_off_status,
                    screen_off_page_build);
    lazy_row_create(page, NULL, "歌词显示屏幕超时", &s_lyrics_timeout_status,
                    lyrics_timeout_page_build);
    lazy_row_create(page, NULL, "屏幕旋转方向", &s_rotation_status,
                    rotation_page_build);
    lazy_row_create(page, NULL, "触屏校准", &s_hand_status,
                    hand_page_build);

    menu_refresh_display();
    s_display_page = page;
    ESP_LOGI(TAG, "display page built");
    return page;
}

/* 4. 屏幕旋转方向子页：0/90/180/270 四档，点击立即生效（PPA 硬件旋转） */
static lv_obj_t *rotation_page_build(void)
{
    if (s_rotation_page != NULL) {
        return s_rotation_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"屏幕旋转方向");
    page_style_apply(page);
    for (size_t i = 0; i < ROTATION_STEP_COUNT; i++) {
        lv_obj_t *opt = menu_row_create(page, NULL, ROTATION_TXT[i], NULL);
        lv_obj_add_flag(opt, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(opt, rotation_row_cb, LV_EVENT_CLICKED,
                            (void *)(uintptr_t)i);
        s_rotation_rows[i] = opt;
    }
    menu_note_row_create(page,
        "旋转立即生效，触摸坐标会跟随画面一起旋转（无需重启）。");
    menu_refresh_rotation_sel();
    s_rotation_page = page;
    ESP_LOGI(TAG, "rotation page built");
    return page;
}

/* 5. 触屏校准子页：右撇子（默认）/ 左撇子，切换立即生效。
   只影响 29/30 缩放的锚角，不改变触摸与画面的旋转关系。 */
static lv_obj_t *hand_page_build(void)
{
    if (s_hand_page != NULL) {
        return s_hand_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"触屏校准");
    page_style_apply(page);
    for (size_t i = 0; i < HAND_STEP_COUNT; i++) {
        lv_obj_t *opt = menu_row_create(page, NULL, HAND_TXT[i], NULL);
        lv_obj_add_flag(opt, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(opt, hand_row_cb, LV_EVENT_CLICKED,
                            (void *)(uintptr_t)i);
        s_hand_rows[i] = opt;
    }
    menu_note_row_create(page,
        "使用不同的手握持时，建议选择对应的触屏校准逻辑。");
    menu_refresh_hand_sel();
    s_hand_page = page;
    ESP_LOGI(TAG, "touch calibration page built");
    return page;
}
