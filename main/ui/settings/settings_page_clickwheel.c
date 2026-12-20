/**
 * @file settings_page_clickwheel.c
 * @brief 「虚拟 ClickWheel」页片段（被 settings_main.c include，不单独编译）
 *
 * 三项：开启 / 滑动方向 / 速度（普通/快速/极速，点击循环）。
 * 三项都点击立即生效（写 NVS + 直接驱动 click_wheel，无需重启）。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* 本页三行的右侧状态文字 + 页面句柄 */
static lv_obj_t *s_cw_enable_status = NULL;
static lv_obj_t *s_cw_dir_status    = NULL;
static lv_obj_t *s_cw_speed_status  = NULL;
static lv_obj_t *s_cw_page          = NULL;   /* 虚拟 ClickWheel 页（懒加载） */

/* 速度档位显示文字（下标 = CONFIG_STORE_CW_SPEED_*）：
   普通 = 圈数不计算；快速 = ×0.75；极速 = ×0.50（0.25 一档均匀变化） */
static const char *const CW_SPEED_TXT[] = { "普通", "快速", "极速" };

/* 速度档位取值必须两边一致（core/ui 与 config_store 各自定义，防漂移）： */
_Static_assert(CONFIG_STORE_CW_SPEED_COUNT == CLICK_WHEEL_SPEED_COUNT,
               "ClickWheel speed level count mismatch");
_Static_assert(CONFIG_STORE_CW_SPEED_NORMAL == CLICK_WHEEL_SPEED_NORMAL &&
               CONFIG_STORE_CW_SPEED_FAST == CLICK_WHEEL_SPEED_FAST &&
               CONFIG_STORE_CW_SPEED_TURBO == CLICK_WHEEL_SPEED_TURBO,
               "ClickWheel speed level value mismatch");

/* 虚拟 ClickWheel 子页三项：点击切换并持久化（NVS），**立即生效**——
   config_store 写完后直接驱动 click_wheel 的开关/方向/速度，不需要像
   开发者选项那样重启（见 core/ui/click_wheel.h） */

/* 1. 开启/关闭 */
static void cw_enable_row_cb(lv_event_t *e)
{
    (void)e;
    bool on = !config_store_get_click_wheel();
    config_store_set_click_wheel(on);
    click_wheel_set_enabled(on);
    menu_refresh_root();
    ESP_LOGI(TAG, "virtual click wheel -> %d", (int)on);
}

/* 2. 滑动方向：正常（顺时针向下滚）/ 反转（顺时针向上滚） */
static void cw_dir_row_cb(lv_event_t *e)
{
    (void)e;
    bool reverse = !config_store_get_click_wheel_reverse();
    config_store_set_click_wheel_reverse(reverse);
    click_wheel_set_reverse(reverse);
    menu_refresh_root();
    ESP_LOGI(TAG, "virtual click wheel direction -> %s",
             reverse ? "reverse" : "normal");
}

/* 3. 速度：点击**循环**切换三档（普通 ×1.00 / 快速 ×0.75 / 极速 ×0.50），
      0.25 一档均匀变化；系数越小越灵敏 */
static void cw_speed_row_cb(lv_event_t *e)
{
    (void)e;
    uint8_t next = (uint8_t)((config_store_get_click_wheel_speed() + 1u) %
                             CONFIG_STORE_CW_SPEED_COUNT);
    config_store_set_click_wheel_speed(next);
    click_wheel_set_speed(next);
    menu_refresh_root();
    ESP_LOGI(TAG, "virtual click wheel speed -> %s (level %u)",
             CW_SPEED_TXT[next], (unsigned)next);
}

/* 虚拟 ClickWheel 子页（长列表右下角速滑按钮）。
   原先是一行"点击即开关"，现改为**子页入口**（本页三项）：
     开启/关闭、滑动方向（正常/反转）、速度（普通/快速/极速，点击循环）；
   三项均点击立即生效（写 NVS + 直接驱动 click_wheel，无需重启）。
   图标与按钮本身一致（LV_SYMBOL_REFRESH） */
static lv_obj_t *cw_page_build(void)
{
    if (s_cw_page != NULL) {
        return s_cw_page;
    }
    lv_obj_t *cw_page = lv_menu_page_create(s_menu, (char *)"虚拟 ClickWheel");
    page_style_apply(cw_page);

    lv_obj_t *cw_enable = menu_row_create(cw_page, NULL,
                                          "开启", &s_cw_enable_status);
    lv_obj_add_flag(cw_enable, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(cw_enable, cw_enable_row_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *cw_dir = menu_row_create(cw_page, NULL,
                                       "滑动方向", &s_cw_dir_status);
    lv_obj_add_flag(cw_dir, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(cw_dir, cw_dir_row_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *cw_speed = menu_row_create(cw_page, NULL,
                                         "速度", &s_cw_speed_status);
    lv_obj_add_flag(cw_speed, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(cw_speed, cw_speed_row_cb, LV_EVENT_CLICKED, NULL);

    /* 说明：**只保留一条"这个功能是什么"**（沿用"一段一卡"写法，滚动性能
       见睡眠定时器页注释）。⚠ 方向/速度的细节**刻意不写**（2026-09-11 用户
       要求）：那属于手感差异，交给用户自己试；文字里也不提转向，避免暗示
       只有一种转法。 */
    menu_note_row_create(cw_page,
        "开启后，目录/歌曲列表超过 10 页（72 条）时右下角出现黄色圆钮："
        "按住并在屏幕上画圈即可快速翻页。");
    menu_refresh_root();   /* 本页三行状态（开关 / 方向 / 速度） */
    s_cw_page = cw_page;
    ESP_LOGI(TAG, "click wheel page built");
    return cw_page;
}
