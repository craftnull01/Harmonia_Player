#include "ui/app.h"

#include "ui/main_ui.h"
#include "ui/notification_panel.h"
#include "ui/now_playing.h"
#include "ui/status_bar.h"
#include "ui/watchface.h"

#include "core/storage/bt_store.h"
#include "core/storage/config_store.h"
#include "core/utils/boot_trace.h"
#include "core/utils/power_service.h"

#include <stdint.h>

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "app";

/* 配置变更通知派发周期（ms）：config_store 的 set_xxx 只置"待通知"标志，
    由本文件创建的 lv_timer 在 LVGL 任务里统一派发（原因见 config_store.h
    的变更回调说明与 app_ui_create 注释）。100ms 足够"按下即见"，又不会因为
    高频改配置（拖音量）反复重绘。 */
#define CONFIG_NOTIFY_POLL_MS      100

/* 当前页面名称（与 main_ui 的四页滑动 tab 下标一一对应） */
static const char *const PAGE_NAMES[] = {
    "目录 / 歌单",   /* tab 0 */
    "播放列表",      /* tab 1 */
    "正在播放",      /* tab 2 */
    "播放设置",      /* tab 3 */
};

/* 配置变更通知派发定时器（LVGL 任务上下文）：把 config_store 里累积的
   "待通知"标志兑现成一次 UI 刷新（通知栏滑块 / 设置页文字），
   并做一次"延迟落盘"保底：亮度/音量拖动期间只改内存，正常由松手事件立即
   flush；若没收到松手（手势被中断等），这里在静默 500ms 后补写一次。
   ⚠ 本回调在 LVGL 任务（栈在内部 RAM），可以安全写 flash。 */
static void config_notify_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    config_store_notify_dispatch();
    config_store_flush_pending(false);
    /* 蓝牙设备音量是"延迟落盘"的，与全局音量共用这个 100ms 定时器 */
    bt_store_flush_pending(false);
}

void app_ui_create(void)
{
    /* 配置变更通知派发定时器（100ms）：config_store 的所有 set_xxx 只置"待通知"
       标志，回调（状态栏音量/通知栏滑块/设置页文字）统一在这里、在 LVGL 任务
       上下文里执行。
       ⚠ 不能改成"在 set_xxx 里同步回调"：set_xxx 会被播放控制器任务
       （player_ctrl）调用，回调里 lv_label_set_text 会在非 LVGL 任务里改对象
       树 → 2026-11 实测卡死在 lv_inv_area 并触发 task_wdt。
       延迟 100ms 只影响"数值标签刷新"，硬件（音量/EQ/亮度）仍由调用方立即应用。 */
    lv_timer_create(config_notify_timer_cb, CONFIG_NOTIFY_POLL_MS, NULL);

    /* 【路径B】"热点对象优先内部 RAM"的窗口已下移到 ui/main_ui.c，只覆盖两个
       滚动列表页（目录 / 播放列表）；状态栏与下拉控制中心照旧走 PSRAM。
       依据（钉更多并不会更快，只是白吃内存余量）：IRAM_AUDIT_LVGL9.md §13。 */
    ESP_LOGI(TAG, "Create main UI");
    main_ui_create();
    boot_trace_mark("ui-main");

    ESP_LOGI(TAG, "Create status bar");
    /* 状态栏实现见 ui/status_bar.c（更多功能页共用同一份） */
    lv_obj_t *status_bar = ui_status_bar_create(lv_scr_act(), PAGE_NAMES[0]);
    boot_trace_mark("ui-status");
    /* 状态栏创建晚于主界面：开机可能已切到非第 0 页（如默认停在正在播放页），
       需同步一次当前页名称（此前 main_ui_switch_tab 时的同步因状态栏未建被忽略） */
    app_status_set_page(main_ui_get_current_tab());

    ESP_LOGI(TAG, "Create notification panel");
    /* cfg = NULL：播放器默认行为（音量走配置槽位/蓝牙设备记忆，蓝牙与设置按钮可用） */
    notification_panel_create(status_bar, NULL);
    boot_trace_mark("ui-notif");

    /* 时钟表盘（锁屏）：挂在 lv_scr_act() 的最上层覆盖层（初始隐藏）。
       屏幕无操作超时不再直接息屏，而是先进入时钟表盘（见 power_service
       的 auto_off 回调）；表盘自身正常 15 分钟 / 暂停播放时 10 分钟后
       请求息屏并保持锁屏，期间按键操作重置倒计时（单击屏幕只切换主题，
       不重置倒计时）。 */
    ESP_LOGI(TAG, "Create watchface");
    watchface_create();
    power_service_set_auto_off_cb(watchface_request_lock);
    boot_trace_mark("ui-watchface");

    /* 整段 UI 创建完毕，至此才放行首次封面加载：封面解码（song_meta_load +
       esp_jpeg）同样要占内部 RAM，若与上面的"热点对象钉内部 RAM"窗口并行跑，
       钉住量每次开机会抖动约 10KB、帧率随之波动（见
       ideas_and_exps/IRAM_AUDIT_LVGL9.md §13.3）。放行后切歌照常实时加载。
       【BOOT_FAST】改由主任务在主界面首帧提交之后调用
       app_ui_enable_cover_load()：封面解码不再和"首帧渲染"抢 Core1/PSRAM，
       首帧能更早出现（封面本身晚几十毫秒加载，用户不可见）。 */
#if !QCONF_BOOT_FAST
    now_playing_enable_cover_load();
    boot_trace_mark("ui-cover-enable");
#endif

    /* ⚠ 全屏设置菜单**不在开机时创建**（懒加载，见 ui/settings/settings_menu.h）：
       它常驻实测约 29KB 内部 RAM、构建约 310ms，改为首次点开设置时创建，
       开机主界面因此提前约 305ms 出现、并多出约 29KB 内部 RAM 与 DMA 余量。
       其层级（屏幕层最上）依然成立——首次打开必定晚于本函数创建的一切。 */
}

void app_ui_enable_cover_load(void)
{
    now_playing_enable_cover_load();
    boot_trace_mark("ui-cover-enable");
}

void app_status_set_page(uint8_t tab_index)
{
    uint8_t count = (uint8_t)(sizeof(PAGE_NAMES) / sizeof(PAGE_NAMES[0]));
    if (tab_index >= count) {
        return;
    }
    ui_status_bar_set_title(PAGE_NAMES[tab_index]);
}

void app_status_set_ui_visible(bool visible)
{
    ui_status_bar_set_ui_visible(visible);
}

void app_status_set_bg_opa(lv_opa_t opa, bool animated)
{
    ui_status_bar_set_bg_opa(opa, animated);
}
