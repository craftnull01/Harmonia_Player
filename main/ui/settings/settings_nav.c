/**
 * @file settings_nav.c
 * @brief 设置菜单的导航片段（被 settings_main.c include，不单独编译）
 *
 * 内容：
 *   - 懒加载入口表：每个子页入口行把自己的构建器登记到表里，首次点击才构建；
 *   - 返回指定页面（menu_return_to：修正 lv_menu 的返回栈深度）；
 *   - 面板边缘点击（面板外 = 返回上一级 / 关闭菜单）；
 *   - header 返回按钮（根页面点击 = 关闭菜单）。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* ------------------------------------------------------------------ */
/* 子页懒加载                                                           */
/* ------------------------------------------------------------------ */

/* 懒加载入口表：行的事件 user_data 传**下标**（C 不允许函数指针与 void*
   互转，故不走"指针塞 user_data"那条路）。
   容量按全部页面的懒加载入口之和估算：根页面 10（睡眠/显示/音频输出/播放
   设置/ClickWheel/时间/电源/按键/关于/重新扫描）+ 显示设置 3 +
   音频输出 1（滤波器）+ 播放设置 1（进度条模式）+ 开发者选项 1 = 16，
   留余量取 24 给后续页面（「电脑版工具」入口已于 2026-12-12 删除） */
#define LAZY_ENTRY_MAX  24
static lv_obj_t *(*s_lazy_builders[LAZY_ENTRY_MAX])(void);
static uint8_t s_lazy_count = 0;

/* 子页入口行点击（懒加载）：首次点击才构建子页，随后按 lv_menu 的常规
   方式加载。等价于 LVGL 的 lv_menu_set_load_page_event（它内部也只是
   click → lv_menu_set_page），只多一步"按需构建"。 */
static void lazy_page_row_cb(lv_event_t *e)
{
    uint8_t idx = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    lv_obj_t *page = s_lazy_builders[idx]();
    if (page != NULL) {
        lv_menu_set_page(s_menu, page);
    }
}

/* 创建"子页入口行"（parent 内）：点击时才构建子页。
   行标记与 lv_menu_set_load_page_event 保持一致（可点击 + 不滚动 +
   聚焦时滚动），保证视觉与滚动行为不变。 */
static lv_obj_t *lazy_row_create(lv_obj_t *parent, const char *icon,
                                 const char *title, lv_obj_t **status_out,
                                 lv_obj_t *(*build)(void))
{
    lv_obj_t *row = menu_row_create(parent, icon, title, status_out);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_ON_FOCUS);

    if (s_lazy_count >= LAZY_ENTRY_MAX) {
        ESP_LOGW(TAG, "lazy entry table full, row '%s' cannot open page", title);
        return row;
    }
    s_lazy_builders[s_lazy_count] = build;
    lv_obj_add_event_cb(row, lazy_page_row_cb, LV_EVENT_CLICKED,
                        (void *)(uintptr_t)s_lazy_count);
    s_lazy_count++;
    return row;
}

/* ------------------------------------------------------------------ */
/* 返回与边缘点击                                                       */
/* ------------------------------------------------------------------ */

/* 从子页返回指定页面，并把根页面垫在返回栈底。
   ⚠ lv_menu 没有"回到某页"的 API：直接 clear_history + set_page(page) 会让
   cur_depth=1，返回按钮被判定为"根"（点击变成关闭菜单）。先压 root 再压目标
   页（depth=2）后，返回按钮才会正常回到 root。 */
static void menu_return_to(lv_obj_t *page)
{
    lv_menu_clear_history(s_menu);
    if (page != s_root_page) {
        lv_menu_set_page(s_menu, s_root_page);
    }
    lv_menu_set_page(s_menu, page);
}

/* 点击是否落在菜单面板内部（含面板区域）。边缘点击 = 面板外区域 */
static bool menu_point_in_panel(lv_coord_t x, lv_coord_t y)
{
    return x >= MENU_MARGIN_HOR && x < MENU_MARGIN_HOR + MENU_W
        && y >= MENU_MARGIN_VER && y < MENU_MARGIN_VER + MENU_H;
}

/* 全屏背景层按下：记录坐标（供 CLICKED 判断边缘/面板内） */
static void menu_bg_pressed_cb(lv_event_t *e)
{
    lv_indev_t *indev = lv_event_get_indev(e);
    if (indev != NULL) {
        lv_indev_get_point(indev, &s_bg_press_point);
    }
}

/* 全屏背景层点击（边缘区域）：模拟点击 header 返回按钮——
   子页面时返回上一级，根页面（最后一级）时关闭菜单。
   ⚠ 面板内控件（行/按钮）的事件会冒泡到背景层，必须按坐标过滤：
   落在面板内的点击交给面板自身处理，只有面板外（32px 边缘）才返回/关闭。 */
static void menu_bg_click_cb(lv_event_t *e)
{
    if (menu_point_in_panel(s_bg_press_point.x, s_bg_press_point.y)) {
        return;   /* 面板内：不处理（面板控件自行消费） */
    }
    ESP_LOGI(TAG, "edge click (%d,%d): back one level or close",
             (int)s_bg_press_point.x, (int)s_bg_press_point.y);
    /* 触发与 header 返回按钮相同的行为（复用 back_btn_cb 的关闭逻辑） */
    lv_obj_t *back = lv_menu_get_main_header_back_button(s_menu);   /* v9 改名 */
    /* ⚠ v9 的 lv_event_send() 已是底层接口（参数为事件链表、lv_event_t 与布尔量），
       向对象派发事件必须用 lv_obj_send_event()。v8 的 lv_event_send(obj, code, param)
       写法在 v9 里参数个数相同但含义完全不同，能编过却会跑飞 */
    lv_obj_send_event(back, LV_EVENT_CLICKED, NULL);
}

/* 返回按钮（header）：根页面时点击 = 关闭菜单；
   子页面时 lv_menu 内部已处理返回，本回调不拦截 */
static void back_btn_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    if (lv_menu_back_button_is_root(s_menu, btn)) {   /* v9: lv_menu_back_btn_is_root → ..._button_... */
        settings_menu_hide();
    }
}
