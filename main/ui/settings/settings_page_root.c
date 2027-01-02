/**
 * @file settings_page_root.c
 * @brief 设置菜单根页面片段（被 settings_main.c include，不单独编译）
 *
 * 根页面承载 11 个入口行：蓝牙（独立全屏页）/ 睡眠定时器 / 显示设置 /
 * 音频输出 / 播放设置 / 虚拟 ClickWheel 选项 / 时间与日期 / 电源选项 /
 * 按键帮助 / 关于 / 重新扫描。
 * 除蓝牙外都是懒加载子页入口（见 settings_nav.c）。
 *
 * ⚠ 「USB传歌」行已删除（2026-11 用户要求）：飞地功能（USB 传歌 / USB 声卡）
 * 入口统一收进 Harmonia 设置界面的「飞地」页
 * （ui/harmonia_settings.c 的 hs_build_enclave / hs_enter_enclave）。
 * ⚠ 「电脑版工具」行已删除（2026-12-12 用户要求）：cdrom 分区与
 * core/storage/cdrom_tool.c 仍在（老设备/工具链可继续用），只是设置菜单
 * 不再提供入口。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* ------------------------------------------------------------------ */
/* 根页面行的右侧状态文字                                               */
/* ------------------------------------------------------------------ */

static lv_obj_t *s_bt_status = NULL;             /* 蓝牙：关 / 开 / 已连接设备名 */
static lv_obj_t *s_rescan_count_status = NULL;   /* 重新扫描（当前歌曲总数，
                                                    不含 .pl 歌单目录；进入菜单时统计一次） */

/* 刷新"重新扫描"行右侧的当前歌曲总数（**不含 .pl 歌单目录**的重复计数）。
   ⚠ 必须在**菜单显示时**统计：播放列表（playlist mmap）由 boot_flow 初始化，
   而根页面在 settings_menu_show() 里也是懒加载创建的——首次打开设置菜单时
   播放列表理论上已就绪，但仍用 s_rescan_count_done 保证"整个会话只统计
   一次"（曲库变化发生在重启时的自动重扫，本会话内不会变）。 */
static bool s_rescan_count_done = false;

static void rescan_count_refresh_once(void)
{
    if (s_rescan_count_status == NULL || s_rescan_count_done) {
        return;
    }
    uint32_t n = playlist_song_count_excluding_pl();
    char buf[16];
    snprintf(buf, sizeof(buf), "当前 %u 首", (unsigned)n);
    lv_label_set_text(s_rescan_count_status, buf);
    s_rescan_count_done = true;
    ESP_LOGI(TAG, "rescan row song count (excluding .pl playlists): %u",
             (unsigned)n);
}

/* 蓝牙入口行：打开独立的全屏蓝牙设置页（ui/bt_settings）。
   ⚠ 该页与设置菜单**同处屏幕层**（lv_scr_act），打开时把本菜单与主界面
   一起隐藏、关闭时恢复（从本菜单进来就回本菜单）：若让蓝牙页挂
   lv_layer_top() 并保留菜单在下层，LVGL 的覆盖判定会失效，下层整屏每帧
   重绘 → 蓝牙页滚动只有十几 fps（DONE_PLANS.md 第 38 点同类事故）。 */
static void bt_row_cb(lv_event_t *e)
{
    (void)e;
    bt_settings_show();
}

/* 根页面：11 个功能行（蓝牙 / 睡眠定时器 / 显示设置 / 音频输出 / 播放设置 /
   虚拟 ClickWheel / 时间与日期 / 电源选项 / 按键帮助 / 关于 / 重新扫描），
   除蓝牙外全部为子页入口（子页懒加载，见 settings_nav.c）。
   ⚠ 行数增加后根页面内容高度超过可视区（实测 6 行需 426px、可视 357px），
   页面会出现滚动条——这是预期行为，不再压缩行距。 */
static void root_page_build(void)
{
    /* ⚠ lv_menu_page_create 的 title 是 char*（非 const），内部会拷贝，
       字符串字面量需强转（LVGL 8.4 的 API 签名如此） */
    s_root_page = lv_menu_page_create(s_menu, (char *)"设置");
    page_style_apply(s_root_page);

    /* 入口行：点击时才构建对应子页 */
    /* 蓝牙（2026-11）：独立全屏页（开关 / 已保存设备 / 配对 / 设备详情），
       右侧状态显示 关 / 开 / 已连接设备名 */
    lv_obj_t *bt_row = menu_row_create(s_root_page, ICON_BLUETOOTH,
                                       "蓝牙", &s_bt_status);
    lv_obj_add_flag(bt_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(bt_row, bt_row_cb, LV_EVENT_CLICKED, NULL);
    lazy_row_create(s_root_page, ICON_SLEEPTIMER_SETTING, "睡眠定时器",
                    NULL, sleep_page_build);
    /* 2026-11：原「屏幕自动息屏」独立入口收进「显示设置」，同页还放
       屏幕旋转方向与触屏校准（见 display_page_build） */
    lazy_row_create(s_root_page, ICON_BRIGHTNESS, "显示设置",
                    NULL, display_page_build);
    /* 2026-11：音频输出放在显示设置下方（2026-12-13 起：耳机增益 + 解除音量限制） */
    lazy_row_create(s_root_page, LV_SYMBOL_VOLUME_MAX, "音频输出",
                    NULL, audio_page_build);
    /* 2026-11：播放设置放在音频输出下方（记住播放位置 / 进度条模式） */
    lazy_row_create(s_root_page, ICON_PLAYBACK_SETTING, "播放设置",
                    NULL, playback_page_build);
    /* 入口行：**不显示右侧状态**（开关状态在子页第一行「开启」里看），
       标题直接点明是"选项"页——2026-09-11 用户要求 */
    lazy_row_create(s_root_page, ICON_CLICKWHEEL_FILL, "虚拟 ClickWheel 选项",
                    NULL, cw_page_build);
    /* 时间与日期 / 电源选项：按要求插在「按键帮助」之前 */
    lazy_row_create(s_root_page, ICON_CALENDAR, "时间与日期",
                    NULL, time_date_page_build);
    lazy_row_create(s_root_page, LV_SYMBOL_BATTERY_FULL, "电源选项",
                    NULL, power_page_build);
    lazy_row_create(s_root_page, LV_SYMBOL_KEYBOARD, "按键帮助",
                    NULL, help_page_build);
    lazy_row_create(s_root_page, ICON_ABOUT, "关于",
                    NULL, about_page_build);
    /* 右侧状态 = 当前歌曲总数（不含 .pl 歌单目录），显示菜单时统计一次 */
    lazy_row_create(s_root_page, LV_SYMBOL_REFRESH, "重新扫描",
                    &s_rescan_count_status, rescan_page_build);

    menu_refresh_root();
}
