/**
 * @file settings_page_help.c
 * @brief 「按键帮助」页片段（被 settings_main.c include，不单独编译）
 *
 * 静态说明：亮屏/息屏两套按键映射。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

static lv_obj_t *s_help_page = NULL;   /* 按键帮助页（懒加载） */

/* 按键帮助子页：静态说明。
   按键命名用社区通用说法：上键 = A 键（电源键），下键 = B 键；
   "关机"指长按上键进入关机流程（约 3 秒彻底断电）。 */
static lv_obj_t *help_page_build(void)
{
    if (s_help_page != NULL) {
        return s_help_page;
    }
    lv_obj_t *help_page = lv_menu_page_create(s_menu, (char *)"按键帮助");
    page_style_apply(help_page);
    menu_text_row_create(help_page,
        "亮屏状态：\n上键 短按 音量+\n下键 短按 音量-\n"
        "上键 长按 关机\n下键 长按 音量-10\n两个按键一起按下 息屏");
    menu_text_row_create(help_page,
        "息屏状态：\n上键 短按 播放/暂停\n下键 短按 下一曲\n"
        "下键 长按 上一曲\n两个按键一起按下 亮屏");
    s_help_page = help_page;
    ESP_LOGI(TAG, "key help page built");
    return help_page;
}
