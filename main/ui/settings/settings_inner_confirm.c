/**
 * @file settings_inner_confirm.c
 * @brief 「进入飞地」确认弹窗片段（被 settings_main.c include，不单独编译）
 *
 * 交互域是播放器；「USB传歌 / USB声卡」都放进**飞地分支**（2026-11-24 起
 * 两个运行域编在同一个固件里，见 MERGED_FIRMWARE.md），进入后的界面叫
 * 「安全飞地」：
 *
 *   播放设置页「进入飞地」→ 确认弹窗（两行「正在重构边界\n设备即将重启」）
 *   → 保存播放现场 → 关 DAC → 写 RTC 运行域请求位 → 全屏「正在进入安全飞地」
 *   → 刷一帧 → 重启
 *   → 安全飞地（状态栏 + 九宫格 / 播放页）→「返回交互域」→ 确认
 *     （两行「正在销毁飞地\n设备即将返回」）与加载「正在恢复日常模式」
 *     （请求位在开机分派时就被清掉了，重启即回交互域）
 *
 * 2026-11 用户明确要求：① 弹窗**不再列功能清单**，只说切换需要重启与停止播放；
 * ② 点按钮**不再立刻重启**，要二次确认；③ 重启前显示全屏加载提示并刷一帧
 * （AMOLED 在复位期间不清屏，这一帧会一直留到另一个运行域画出第一帧为止）。
 * 弹窗与加载层的实现在 ui/confirm_dialog.c（飞地共用同一套）。
 *
 * 为什么还要分两个运行域：WiFi 协议栈常驻约 27KB 内部 RAM（静态）+ 65KB
 * 运行时峰值，USB MSC / UAC 也要常驻缓冲并独占外设，都会挤占播放器的 UI
 * 帧率与 DMA 余量；而这些东西都只是"偶尔用一次"。分支互斥后交互域运行时
 * 一个字节都不给它们（静态量靠 ext BSS 搬进 PSRAM，见
 * EXT_BSS_XIP_LINKER_CONFLICT.md）。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* 「进入飞地」弹窗正文（两行显示）。
   ⚠ 正文宽 348px、NPF 24px 行高 32px：换行只能手写 "\n"（LVGL 只认 \n），
     且每行必须 ≤348px（14 个汉字），否则自动折行会把正文压到按钮上。 */
#define INNER_MORE_BODY \
    "正在重构边界\n" \
    "设备即将重启"

/* 确认：保存播放现场 → 关 DAC → 写 RTC 运行域请求位 → 刷加载帧 → 重启 */
static void inner_more_ok_cb(void *arg)
{
    (void)arg;

    /* ⚠ 顺序：先把"播到哪 + 当前配置"落盘，再关音频，最后写 RTC 请求位。
       中途断在这里最多是"没切成"，不会丢播放现场（与关机保存同一条路径）。 */
    player_controller_save_last_position();
    config_store_flush_pending(true);

    /* 切运行域前把音频彻底关掉：只重启不关 DAC 的话，I2S 停止后 CS43131 会
       一直输出最后一块解码内容（切进安全飞地后余音不断）。 */
    player_controller_shutdown_audio_for_switch();

    esp_err_t err = fw_switch_to_inner();
    if (err != ESP_OK) {
        /* 合并固件里唯一的失败原因是 RTC 写不进去（没有第二个镜像要校验了）。
           音频已经关掉，必须拉回来，否则留在交互域却一直没声音。 */
        audio_recover_after_failed_shutdown();
        ESP_LOGW(TAG, "request inner world failed: %s", esp_err_to_name(err));
        ui_toast_show("无法进入飞地（RTC 访问失败）");
        return;
    }

    /* 全屏加载层：先刷一帧（AMOLED 复位时不清屏，这帧会留到飞地画出第一帧），
       再等 400ms 让用户看清提示，然后重启。 */
    ui_busy_show("正在进入安全飞地");
    lv_refr_now(NULL);
    ESP_LOGI(TAG, "switching to inner world, restarting...");
    vTaskDelay(pdMS_TO_TICKS(400));
    esp_restart();
}

/* 「进入飞地」确认弹窗（播放设置页第 9 格，固定右下角）。
   由 ui/settings_page.c 通过 settings_menu.h 的声明调用。 */
void settings_menu_show_more_features(void)
{
    ui_confirm_cfg_t cfg = {
        .title = "进入飞地",
        .body = INNER_MORE_BODY,
        .ok_text = "重启",
        .ok_cb = inner_more_ok_cb,
    };
    ui_confirm_show(&cfg);
}
