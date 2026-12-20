/**
 * @file settings_page_about.c
 * @brief 「关于」页片段（被 settings_main.c include，不单独编译）
 *
 * 固件版本（Kconfig FIRMWARE_VERSION_STRING）+ 第三方组件弹窗入口。
 * 最下方追加"开发者选项"入口子页（同样懒加载，见本片段 dev_page_build），
 * 内含性能监视（FPS/CPU，立即生效）与触摸测试白点（重启生效）开关。
 *
 * ⚠ 2026-12-12 用户要求删掉两项：「FakePodNanoNightPlayer / 基于 NightPlayer
 *   的第三方固件」说明行、以及「贡献者列表」入口（settings_page_contributors.c
 *   已一并删除）。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* 关于页与开发者选项页句柄 */
static lv_obj_t *s_about_page = NULL;   /* 关于页（懒加载） */
static lv_obj_t *s_dev_page   = NULL;   /* 开发者选项（关于页的子页） */

/* 开发者选项子页行的右侧状态文字句柄 */
static lv_obj_t *s_dev_perf_status  = NULL;   /* 性能监视（FPS/CPU）：开/关 */
static lv_obj_t *s_dev_touch_status = NULL;   /* 触摸测试白点：开/关 */

static void dev_refresh_perf(void)
{
    if (s_dev_perf_status == NULL) {
        return;
    }
    lv_label_set_text(s_dev_perf_status,
                      config_store_get_perf_monitor() ? "开" : "关");
}

/* 性能监视开关：点击切换、持久化（NVS）并立即生效（无需重启） */
static void dev_perf_row_cb(lv_event_t *e)
{
    (void)e;
    config_store_set_perf_monitor(!config_store_get_perf_monitor());
    lvgl_port_set_perf_monitor(config_store_get_perf_monitor());
    dev_refresh_perf();
    ESP_LOGI(TAG, "perf monitor -> %d (applied immediately)",
             (int)config_store_get_perf_monitor());
}

static void dev_refresh_touch(void)
{
    if (s_dev_touch_status == NULL) {
        return;
    }
    lv_label_set_text(s_dev_touch_status,
                      config_store_get_touch_test() ? "开" : "关");
}

/* 触摸测试白点开关：点击切换并持久化（NVS），重启后生效 */
static void dev_touch_row_cb(lv_event_t *e)
{
    (void)e;
    config_store_set_touch_test(!config_store_get_touch_test());
    dev_refresh_touch();
    ESP_LOGI(TAG, "touch test -> %d (reboot to apply)",
             (int)config_store_get_touch_test());
}

/* 立即重启任务参数：只需短暂延时等点击反馈/日志刷出后重启，栈 2KB 足够 */
#define DEV_RESTART_TASK_STACK  (2 * 1024)
#define DEV_RESTART_TASK_PRIO   6
#define DEV_RESTART_TASK_CORE   1

/* 立即重启任务：延时后 esp_restart，让开发者选项的修改在本机生效。
   不需要走 rescan 那套停止播放/释放资源的流程——设置项已同步写 NVS，
   重启只重新读取，不涉及内存中的播放列表资源 */
static void dev_restart_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "restart now to apply developer options");
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    vTaskDelete(NULL);   /* 理论不可达 */
}

/* 立即重启生效行：点击创建重启任务 */
static void dev_restart_row_cb(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "developer options: restart requested");
    if (xTaskCreatePinnedToCore(dev_restart_task, "dev_restart",
                                DEV_RESTART_TASK_STACK, NULL,
                                DEV_RESTART_TASK_PRIO, NULL,
                                DEV_RESTART_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "create dev restart task failed");
    }
}

/* 构建开发者选项子页（**懒加载**：从关于页首次点进来时才构建）。
   2026-11 起「画面旋转」已移到「显示设置」，本页含性能监视（立即生效）与
   触摸测试白点（开机检查、重启生效，对应 lvgl_port_init 末尾是否创建圆点）。
   入口行由 about_page_build() 挂在关于页最下方。 */
static lv_obj_t *dev_page_build(void)
{
    if (s_dev_page != NULL) {
        return s_dev_page;
    }
    lv_obj_t *dev_page = lv_menu_page_create(s_menu, (char *)"开发者选项");
    page_style_apply(dev_page);

    /* 1. 性能监视（FPS/CPU）：开关，点击立即生效 */
    lv_obj_t *perf_row = menu_row_create(dev_page, NULL,
                                         "性能监视（FPS/CPU）", &s_dev_perf_status);
    lv_obj_add_flag(perf_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(perf_row, dev_perf_row_cb, LV_EVENT_CLICKED, NULL);

    /* 2. 触摸测试白点：开关（重启生效） */
    lv_obj_t *touch_row = menu_row_create(dev_page, NULL,
                                          "触摸测试白点", &s_dev_touch_status);
    lv_obj_add_flag(touch_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(touch_row, dev_touch_row_cb, LV_EVENT_CLICKED, NULL);

    /* 3. 功能说明（小字）：同样按段落拆成多张卡片（滚动性能，见睡眠定时器页注释） */
    menu_note_row_create(dev_page,
        "性能监视：在屏幕右下角显示帧率、CPU 占用与刷新耗时。");
    menu_note_row_create(dev_page,
        "触摸测试白点：白色圆点跟随手指，用于校准触摸区域。");
    menu_note_row_create(dev_page,
        "以上修改保存到设备（NVS）；性能监视立即生效，触摸测试白点重启后生效。");

    /* 4. 立即重启：一键生效 */
    lv_obj_t *restart_row = menu_row_create(dev_page, LV_SYMBOL_REFRESH,
                                            "立即重启生效", NULL);
    lv_obj_add_flag(restart_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(restart_row, dev_restart_row_cb, LV_EVENT_CLICKED, NULL);

    /* 初始刷新状态文字（打开页面时显示当前 NVS 值） */
    dev_refresh_perf();
    dev_refresh_touch();

    s_dev_page = dev_page;
    ESP_LOGI(TAG, "developer options page built (perf monitor, touch test)");
    return dev_page;
}

/* 「第三方组件」入口行：点击弹窗（不是跳页），内容硬编码在
   settings_page_license.c（项目清单 + 各许可证全文）。 */
static void about_license_row_cb(lv_event_t *e)
{
    (void)e;
    license_dialog_show();
}

/* 关于子页：固件版本 + 第三方组件弹窗入口。
   最下方追加"开发者选项"入口子页（懒加载，见 dev_page_build）。
   ⚠ 2026-12-12 起不再显示"基于 NightPlayer 的第三方固件"说明与贡献者列表。 */
static lv_obj_t *about_page_build(void)
{
    if (s_about_page != NULL) {
        return s_about_page;
    }
    lv_obj_t *about_page = lv_menu_page_create(s_menu, (char *)"关于");
    page_style_apply(about_page);
    menu_text_row_create(about_page, "固件版本：" CONFIG_FIRMWARE_VERSION_STRING);
    /* 第三方组件：弹窗（不跳页），列出固件用到的第三方组件与许可证全文 */
    lv_obj_t *license_row = menu_row_create(about_page, LV_SYMBOL_FILE,
                                            "第三方组件", NULL);
    lv_obj_add_flag(license_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(license_row, about_license_row_cb, LV_EVENT_CLICKED, NULL);
    /* 开发者选项：在关于页最下方挂入口行（本页最后一行），同样懒加载 */
    lazy_row_create(about_page, LV_SYMBOL_WARNING, "开发者选项",
                    NULL, dev_page_build);

    s_about_page = about_page;
    ESP_LOGI(TAG, "about page built");
    return about_page;
}
