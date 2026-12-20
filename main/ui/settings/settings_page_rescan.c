/**
 * @file settings_page_rescan.c
 * @brief 「重新扫描」页与确认页片段（被 settings_main.c include，不单独编译）
 *
 * 2026-11-16 起是子菜单：自动重扫开关 + 立即重新扫描 + 说明；
 * 「立即重新扫描」再进一个确认页（是 = 删卡上缓存文件并重启，开机重扫）。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* 本组页面句柄与行状态 */
static lv_obj_t *s_rescan_page         = NULL;   /* 重新扫描（子菜单：自动重扫/立即重扫） */
static lv_obj_t *s_rescan_confirm_page = NULL;   /* 立即重新扫描的确认页（子菜单的子页） */
static lv_obj_t *s_auto_rescan_status  = NULL;   /* 重新扫描子页 → 自动重扫 开/关 */

/* ------------------------------------------------------------------ */
/* 重新扫描：删除卡上缓存文件 `/sdcard/.ecov/pldata.bin` → 重启           */
/* ------------------------------------------------------------------ */

/* 重新扫描任务参数：流程含 mp3_player_stop 的等待（解码任务退出、释放
   文件句柄/I2S，最多 1s），放独立任务执行，避免阻塞 LVGL/按键任务。
   ⚠ 栈放 **PSRAM**（task_create_psram_stack）：触发时内部 RAM 已被 LVGL
   堆吃满（实测仅剩约 22KB，而**最大连续块只有 8180 B < 8KB 栈需求**，
   内部分配必然失败——历史症状"无法分配栈内存/点了没反应"）。 */
#define RESCAN_TASK_STACK  (4 * 1024)
#define RESCAN_TASK_PRIO   6
#define RESCAN_TASK_CORE   1

/* 释放"重扫前可丢"的任务：用户已确认重扫（马上 esp_restart），这些任务的
   职责不再有意义，顺带停掉它们避免重扫过程中被误触发（如睡眠定时到点渐降）：
   - cover_load（6KB，Core1，阻塞在通知上）：不再需要换封面；
   - sleep_timer（4KB，Core1，1s 轮询）：不再需要睡眠定时/音量渐降。
   两个模块内部都会把句柄置空，避免残留野句柄被后续唤醒/通知使用。 */
static void rescan_release_tasks(void)
{
    now_playing_release_cover_task();
    sleep_timer_release_task();
}

/* 重新扫描任务（PSRAM 栈）：挂起 LVGL → 停播放/清 playlist 指针 → **删除缓存文件**
   → 重启。重启后 boot_flow 发现卡上没有缓存，自动进入扫描界面并重建曲库
   （不需要用户再点按钮）。

   ⚠ 顺序不可颠倒：
   1. 先挂起 LVGL：player_ticker/列表刷新/正在播放页等都在 LVGL 任务上下文
      读 playlist 指针，不先挂起的话，playlist 指针被清空后它们会访问空指针；
   2. player_controller_deinit()：停解码 → 挂起 controller 任务 → playlist_deinit
      清空指针（`pldata_munmap` 现在是空操作，不再关外部缓存，PSRAM 栈安全）；
   3. playlist_store_invalidate() = **删除 `/sdcard/.ecov/pldata.bin`**，只删这一个
      文件，不碰卡上其它内容；
   4. 删除失败（写保护卡/文件系统异常）**不重启**：重启后缓存依然有效，用户会以为
      "点了没反应"。改为恢复界面 + Toast 提示。
   2026-11-16 起这条流程不再有任何关外部缓存的步骤，所以去掉了原来"必须委托
   deep_worker（内部栈）"的约束，直接在 PSRAM 栈任务里做。 */
static void rescan_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "=== rescan: delete playlist cache file, then restart ===");

    /* 1. 挂起 LVGL：停止 player_ticker/列表刷新/播放页刷新等所有读
          playlist 数据的 UI 活动（菜单画面定格，马上重启无影响） */
    lvgl_port_suspend();
    ESP_LOGI(TAG, "LVGL suspended");

    /* 2. 停播放 + 清空播放列表指针 */
    player_controller_deinit();

    /* 3. 删除卡上缓存文件 */
    esp_err_t ret = playlist_store_invalidate();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "delete cache file failed: %s (写保护卡/卡满?)",
                 esp_err_to_name(ret));
        /* 恢复界面并提示（Toast 需要 LVGL 锁） */
        lvgl_port_resume();
        if (lvgl_port_lock(1000)) {
            ui_toast_show_ms("删除缓存失败，请检查存储卡", 3000);
            lvgl_port_unlock();
        }
        /* PSRAM 栈任务：必须用 task_psram_delete_self（见 task_psram.h） */
        task_psram_delete_self();
        return;
    }

    /* 4. 等日志刷出后重启，由 boot_flow 重新扫描并生成新的缓存文件 */
    ESP_LOGI(TAG, "cache file deleted, restarting to rescan");
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
    task_psram_delete_self();   /* 理论不可达 */
}

/* 重新扫描确认（"是"）：释放可丢任务 → 创建 PSRAM 栈重扫任务 */
static void rescan_confirm_cb(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "rescan confirmed, delete cache file then restart");
    rescan_release_tasks();

    /* ⚠ 栈放 PSRAM（内部 RAM 最大连续块不足 8KB，见 RESCAN_TASK_STACK 注释） */
    if (task_create_psram_stack(rescan_task, "rescan",
                                RESCAN_TASK_STACK, NULL,
                                RESCAN_TASK_PRIO, NULL,
                                RESCAN_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "create rescan task failed (internal free=%u, largest=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
}

/* 重新扫描取消（"否"）：返回上一级（"重新扫描"子菜单） */
static void rescan_cancel_cb(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "rescan cancelled");
    if (s_rescan_page != NULL) {
        lv_menu_set_page(s_menu, s_rescan_page);
    } else {
        lv_menu_clear_history(s_menu);
        lv_menu_set_page(s_menu, s_root_page);
    }
}

/* "自动重扫"行：点击切换开/关（默认开）。关闭后开机只校验缓存文件有效，
   跳过曲库指纹探针（省 ~1.3s）；需要发现增删时用下一行的「立即重新扫描」。 */
static void auto_rescan_row_cb(lv_event_t *e)
{
    (void)e;
    bool on = !config_store_get_auto_rescan();
    config_store_set_auto_rescan(on);
    if (s_auto_rescan_status != NULL) {
        lv_label_set_text(s_auto_rescan_status, on ? "开" : "关");
    }
    ESP_LOGI(TAG, "auto rescan -> %s (开机%s遍历曲库)", on ? "开" : "关",
             on ? "会" : "不再");
}

/* "立即重新扫描"行：进入确认页（确认后删缓存文件并重启，由 boot_flow 重扫） */
static void rescan_now_row_cb(lv_event_t *e)
{
    (void)e;
    if (s_rescan_confirm_page != NULL) {
        lv_menu_set_page(s_menu, s_rescan_confirm_page);
    }
}

/* 重新扫描（子菜单，2026-11-16 起）：自动重扫开关 + 立即重新扫描 + 说明。
   原来这一项点进去就是一个"是/否"确认页；现在改成子菜单，确认页降级成
   「立即重新扫描」的子页（见 rescan_confirm_page_build）。 */
static lv_obj_t *rescan_page_build(void)
{
    if (s_rescan_page != NULL) {
        return s_rescan_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"重新扫描");
    page_style_apply(page);

    /* 1) 自动重扫开关（默认开）：开机时是否遍历曲库算指纹 */
    lv_obj_t *auto_row = menu_row_create(page, NULL, "自动重扫",
                                         &s_auto_rescan_status);
    lv_obj_set_style_text_color(s_auto_rescan_status, TEXT_DIM_COLOR, 0);
    lv_label_set_text(s_auto_rescan_status,
                      config_store_get_auto_rescan() ? "开" : "关");
    lv_obj_add_flag(auto_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(auto_row, auto_rescan_row_cb, LV_EVENT_CLICKED, NULL);

    /* 2) 立即重新扫描：删除卡上缓存文件并重启，开机重新扫描 */
    lv_obj_t *now_row = menu_row_create(page, LV_SYMBOL_REFRESH,
                                        "立即重新扫描", NULL);
    lv_obj_add_flag(now_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(now_row, rescan_now_row_cb, LV_EVENT_CLICKED, NULL);

    /* 3) 说明（一段一卡，见 sleep_page_build 的性能注释） */
    menu_note_row_create(page,
        "开启自动重扫可能会减慢开机速度。");

    /* 确认页也一并建好（同页的隐藏子页，避免每次点击再创建）；
       ⚠ 不在这里 set_page，只有用户点「立即重新扫描」才进入 */
    rescan_confirm_page_build();

    s_rescan_page = page;
    ESP_LOGI(TAG, "rescan page built (auto=%d)", (int)config_store_get_auto_rescan());
    return page;
}

/* 「立即重新扫描」确认页：是 = 删缓存文件 + 重启重扫；否 = 回子菜单 */
static lv_obj_t *rescan_confirm_page_build(void)
{
    if (s_rescan_confirm_page != NULL) {
        return s_rescan_confirm_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"立即重新扫描");
    page_style_apply(page);
    menu_note_row_create(page,
        "将重新扫描 SD 卡中的音乐：停止播放、"
        "删除已存的播放列表缓存文件并重启，"
        "开机后会自动重新扫描。是否继续？");
    lv_obj_t *yes = menu_row_create(page, LV_SYMBOL_OK, "是，重新扫描", NULL);
    lv_obj_add_flag(yes, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(yes, rescan_confirm_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *no = menu_row_create(page, LV_SYMBOL_CLOSE, "否，取消", NULL);
    lv_obj_add_flag(no, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(no, rescan_cancel_cb, LV_EVENT_CLICKED, NULL);
    s_rescan_confirm_page = page;
    ESP_LOGI(TAG, "rescan confirm page built");
    return page;
}
