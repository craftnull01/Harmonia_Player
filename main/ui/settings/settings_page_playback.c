/**
 * @file settings_page_playback.c
 * @brief 「播放设置」页片段（被 settings_main.c include，不单独编译）
 *
 * 根页面「音频输出」下方进入（2026-11 新增），全局设置：
 *   1. 记住播放位置（默认关）：点击切换。开启后 player_controller 在暂停 /
 *      关机保存现场时把当前曲的**秒数**一起存进配置槽位，下次开机恢复该曲
 *      时从该秒数继续；关闭时秒数清 0（只恢复歌曲、从开头播，NightPlayer
 *      原行为）。开关与秒数都是全局键，不进配置槽位切换范围之外的特殊处理。
 *   2. 进度条模式：子页两档单选——
 *        - 绝对定位（默认）：按在进度条哪个位置就跳到哪个位置；
 *        - 相对定位：按手指左右位移改变位置（不回跳到按下点），
 *          滑过整条进度条 = 2 分钟。拖动/seek 逻辑在 ui/now_playing.c。
 *   3. 耳机拔出检测（2026-12 新增，默认关）：点击切换。开启后采纳 CS43131 的
 *      HPDETECT 状态——开机未插耳机不自动播放、播放中（未走蓝牙）拔出耳机
 *      自动暂停（见 audio_has_valid_audio_output）。关闭时代码层视为耳机
 *      始终插入，并隐藏下面的「耳机状态」条目。
 *   4. 耳机状态（约 1 秒刷新一次）：显示"已插入 / 未插入"，仅功能开启时可见。
 *      轮询定时器在菜单隐藏时跳过 I²C 读（见 hp_status_timer_cb）。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* ------------------------------------------------------------------ */
/* 耳机状态条目：约 1s 刷新一次                                          */
/* ------------------------------------------------------------------ */

#define HP_STATUS_REFRESH_MS 1000

/* 本页状态句柄 */
static lv_obj_t *s_playback_page       = NULL;  /* 播放设置页（懒加载） */
static lv_obj_t *s_seek_mode_page      = NULL;  /* 进度条模式子页（懒加载） */
static lv_obj_t *s_remember_pos_status = NULL;  /* 播放设置页：记住播放位置 开/关 */
static lv_obj_t *s_seek_mode_status    = NULL;  /* 播放设置页：当前进度条模式 */
static lv_obj_t *s_seek_mode_rows[CONFIG_STORE_SEEK_MODE_COUNT] = { NULL };
static lv_obj_t *s_hp_detect_status    = NULL;  /* 播放设置页：耳机拔出检测 开/关 */
static lv_obj_t *s_hp_plug_row         = NULL;  /* 播放设置页：耳机状态整行（关闭时隐藏） */
static lv_obj_t *s_hp_plug_status      = NULL;  /* 播放设置页：耳机状态 已插入/未插入 */
static lv_timer_t *s_hp_status_timer   = NULL;  /* 耳机状态轮询定时器（1s） */

/* 档位显示名：顺序与 config_store_seek_mode_t 的数值一一对应
   （0 = 绝对定位，1 = 相对定位） */
static const char *const SEEK_MODE_TXT[CONFIG_STORE_SEEK_MODE_COUNT] = {
    "绝对定位",
    "相对定位",
};

/* 当前进度条模式（脏数据防御：越界按绝对定位显示） */
static uint8_t seek_mode_current(void)
{
    const uint8_t mode = config_store_get_seek_mode();
    return (mode < CONFIG_STORE_SEEK_MODE_COUNT) ? mode
                                                 : CONFIG_STORE_SEEK_MODE_ABSOLUTE;
}

/* 刷新「耳机状态」行：功能关闭时隐藏整行（代码层视为始终插入）；开启时
   更新"已插入/未插入"。菜单隐藏时调用方不应做 I²C 读（见定时器回调）。 */
static void hp_status_row_refresh(void)
{
    if (s_hp_plug_row == NULL || s_hp_plug_status == NULL) {
        return;
    }

    if (!config_store_get_hp_detect()) {
        lv_obj_add_flag(s_hp_plug_row, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    lv_obj_clear_flag(s_hp_plug_row, LV_OBJ_FLAG_HIDDEN);
    const bool plugged = audio_hp_is_plugged();
    lv_label_set_text(s_hp_plug_status, plugged ? "已插入" : "未插入");
    /* 已插入用黄色强调；未插入用灰色（与其它行的次要文字一致） */
    lv_obj_set_style_text_color(s_hp_plug_status,
                                plugged ? TEXT_HL_COLOR : TEXT_DIM_COLOR, 0);
}

/* 耳机状态轮询（约 1s）：只在设置菜单显示且当前正停在本页时读芯片，
   其它时候直接跳过，避免关闭菜单后还每秒产生一次无用 I²C 流量。 */
static void hp_status_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_visible || s_playback_page == NULL) {
        return;
    }
    if (lv_menu_get_cur_main_page(s_menu) != s_playback_page) {
        return;
    }
    hp_status_row_refresh();
}

/* 菜单显示/隐藏时暂停或恢复耳机状态轮询（settings_menu_show/hide 调用）。
   设置菜单是常驻单例（只 hidden、不销毁），所以定时器**不需要**按打开次数
   重复创建；这里只在隐藏期间暂停，避免每秒空转，重新打开时立即刷新一次。 */
static void playback_status_timer_set_active(bool active)
{
    if (s_hp_status_timer == NULL) {
        return;
    }
    if (active) {
        lv_timer_resume(s_hp_status_timer);
        lv_timer_ready(s_hp_status_timer);   /* 打开菜单立即取一次状态 */
    } else {
        lv_timer_pause(s_hp_status_timer);
    }
}

/* 页面被销毁时的兜底回收：定时器不在对象树里，必须显式删除，否则会留下
   指向已删 label 的悬垂回调。当前设置菜单从不销毁页面（只 hidden），本回调
   实际不会触发；保留它使"以后支持销毁菜单"时不会漏回收。 */
static void playback_page_delete_cb(lv_event_t *e)
{
    (void)e;
    if (s_hp_status_timer != NULL) {
        lv_timer_delete(s_hp_status_timer);
        s_hp_status_timer = NULL;
    }
    s_playback_page    = NULL;
    s_remember_pos_status = NULL;
    s_seek_mode_status = NULL;
    s_hp_detect_status = NULL;
    s_hp_plug_row      = NULL;
    s_hp_plug_status   = NULL;
}

/* 刷新本页两行的右侧状态 + 子页选中高亮（打开菜单/切换后调用） */
static void playback_settings_refresh(void)
{
    if (s_remember_pos_status != NULL) {
        lv_label_set_text(s_remember_pos_status,
                          config_store_get_remember_position() ? "开" : "关");
    }
    if (s_hp_detect_status != NULL) {
        lv_label_set_text(s_hp_detect_status,
                          config_store_get_hp_detect() ? "开" : "关");
    }

    const uint8_t mode = seek_mode_current();
    if (s_seek_mode_status != NULL) {
        lv_label_set_text(s_seek_mode_status, SEEK_MODE_TXT[mode]);
    }
    /* 子页档位行：标题是第 0 个子对象（无图标），选中项黄色 */
    for (uint8_t i = 0; i < CONFIG_STORE_SEEK_MODE_COUNT; i++) {
        if (s_seek_mode_rows[i] == NULL) {
            continue;
        }
        lv_obj_t *lbl = lv_obj_get_child(s_seek_mode_rows[i], 0);
        if (lbl != NULL) {
            lv_obj_set_style_text_color(lbl,
                (i == mode) ? TEXT_HL_COLOR : TEXT_COLOR, 0);
        }
    }

    hp_status_row_refresh();
}

/* 记住播放位置：点击直接切换（无确认弹窗），立即持久化 */
static void remember_pos_row_cb(lv_event_t *e)
{
    (void)e;
    const bool on = !config_store_get_remember_position();
    config_store_set_remember_position(on);
    playback_settings_refresh();
    ESP_LOGI(TAG, "remember position -> %s", on ? "on" : "off");
}

/* 耳机拔出检测：点击直接切换（无确认弹窗），立即持久化并刷新状态条目。
   关闭后 audio_hp_is_plugged()/audio_has_valid_audio_output() 恒 true
   （代码层视为耳机始终插入），状态条目同时隐藏。 */
static void hp_detect_row_cb(lv_event_t *e)
{
    (void)e;
    const bool on = !config_store_get_hp_detect();
    config_store_set_hp_detect(on);
    playback_settings_refresh();
    ESP_LOGI(TAG, "hp detect -> %s", on ? "on" : "off");
}

/* 进度条模式档位行：点击切换并持久化，播放页下一次拖动即生效 */
static void seek_mode_row_cb(lv_event_t *e)
{
    const uint32_t idx = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= CONFIG_STORE_SEEK_MODE_COUNT) {
        return;
    }
    config_store_set_seek_mode((uint8_t)idx);
    playback_settings_refresh();
    ESP_LOGI(TAG, "seek mode -> %s", SEEK_MODE_TXT[idx]);
}

/* 进度条模式子页：两档单选 + 一行灰色说明 */
static lv_obj_t *seek_mode_page_build(void)
{
    if (s_seek_mode_page != NULL) {
        return s_seek_mode_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"进度条模式");
    page_style_apply(page);

    for (uint8_t i = 0; i < CONFIG_STORE_SEEK_MODE_COUNT; i++) {
        lv_obj_t *row = menu_row_create(page, NULL, SEEK_MODE_TXT[i], NULL);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, seek_mode_row_cb, LV_EVENT_CLICKED,
                            (void *)(uintptr_t)i);
        s_seek_mode_rows[i] = row;
    }
    /* 说明相对定位的含义（"一屏 = 2 分钟"是交互常量，用户需要知道） */
    menu_note_row_create(page,
        "相对定位：在进度条上左右滑动时，按手指移动的距离改变播放位置，"
        "滑过整条进度条约 2 分钟。绝对定位则是按在哪里就跳到哪里。");

    playback_settings_refresh();
    s_seek_mode_page = page;
    ESP_LOGI(TAG, "seek mode page built (%u options)",
             (unsigned)CONFIG_STORE_SEEK_MODE_COUNT);
    return page;
}

/* ------------------------------------------------------------------ */
/* 页面构建                                                             */
/* ------------------------------------------------------------------ */

/* 播放设置页（懒加载）：记住播放位置 / 进度条模式 / 耳机拔出检测 + 耳机状态 */
static lv_obj_t *playback_page_build(void)
{
    if (s_playback_page != NULL) {
        return s_playback_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"播放设置");
    page_style_apply(page);

    /* 1. 记住播放位置：点击切换，右侧显示 开/关 */
    lv_obj_t *remember_row = menu_row_create(page, NULL, "记住播放位置",
                                             &s_remember_pos_status);
    lv_obj_add_flag(remember_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(remember_row, remember_pos_row_cb, LV_EVENT_CLICKED, NULL);

    /* 2. 进度条模式：子页两档，右侧显示当前档位 */
    lazy_row_create(page, NULL, "进度条模式", &s_seek_mode_status,
                    seek_mode_page_build);

    /* 3. 耳机拔出检测：点击切换（默认关），右侧显示 开/关 */
    lv_obj_t *hp_row = menu_row_create(page, NULL, "耳机拔出检测",
                                       &s_hp_detect_status);
    lv_obj_add_flag(hp_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(hp_row, hp_detect_row_cb, LV_EVENT_CLICKED, NULL);

    /* 4. 耳机状态：约 1s 刷新一次；功能关闭时整行隐藏（见 hp_status_row_refresh） */
    s_hp_plug_row = menu_row_create(page, NULL, "耳机状态", &s_hp_plug_status);

    playback_settings_refresh();

    /* 耳机状态轮询定时器：本页只构建一次，定时器也只建一次；
       菜单隐藏时由 settings_menu_hide 暂停，页面销毁时由 DELETE 事件回收 */
    if (s_hp_status_timer == NULL) {
        s_hp_status_timer = lv_timer_create(hp_status_timer_cb,
                                            HP_STATUS_REFRESH_MS, NULL);
    }
    /* 页面销毁兜底回收（当前菜单常驻不销毁，见 playback_page_delete_cb） */
    lv_obj_add_event_cb(page, playback_page_delete_cb, LV_EVENT_DELETE, NULL);

    s_playback_page = page;
    ESP_LOGI(TAG, "playback settings page built");
    return page;
}
