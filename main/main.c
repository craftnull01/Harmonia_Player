#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/i2c_master.h"
#include "esp_heap_caps.h"   /* quickconfig AUTO_SKIP 探针里读各内存池空闲量 */
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* 两个世界都要的（里世界分支只用得到这一批） */
#include "core/fonts/system_font.h"
#include "core/image/default_cover.h"
#include "core/hardware/display.h"
#include "core/hardware/rtc.h"
#include "core/hardware/sd_card.h"
#include "core/hardware/touch.h"
#include "core/storage/config_store.h"
#include "core/system/fw_switch.h"
#include "core/system/inner_world_app.h"
#include "core/system/usb_trace.h"
#include "core/ui/lvgl_port.h"
#include "core/utils/boot_trace.h"

/* idfc quickconfig（`idfc build -qc <名字>` 生成，见 idfc_buildconfig.json 的
   QuickConfigs）：临时调试开关走这里，**不走 Kconfig**，所以启用/关闭都不会
   触发 reconfigure 与全量重编（改 sdkconfig.defaults 会）。
   头文件只在声明过 QuickConfigs 的构建里生成，用 __has_include 兜住"没生成"
   的情况（例如直接用 idf.py 构建）。 */
#if defined(__has_include)
#  if __has_include("idfc_quickconfig.h")
#    include "idfc_quickconfig.h"
#  endif
#endif
/* 【调试】BOOT_TO_INNER：本次启动直接进「更多功能」（里世界）分支。
   在 app_main 的世界分派处生效（见下方），所以**不写 RTC、不重启**，
   用于只迭代里世界界面/功能（比"开机 2 秒后写请求位再重启"少一次重启）。 */
#ifndef QCONF_BOOT_TO_INNER
#define QCONF_BOOT_TO_INNER 0
#endif

/* 【救砖】RTC 初始化后立刻切里世界并重启（见下方使用处） */
#ifndef QCONF_SYNC_BOOT_NOW
#define QCONF_SYNC_BOOT_NOW 0
#endif

/* 【调试】开机后自动跑 monkey test（虚拟滑动/下拉通知栏，见 core/utils/monkey_test.h） */
#ifndef QCONF_MONKEY_TEST
#define QCONF_MONKEY_TEST 0
#endif

/* 【调试】自动切歌（内存泄漏排查）：每 4 秒切下一首并打印 PSRAM/内部 RAM 空闲量。
   用途：验证"每切一首歌是否漏掉 80KB PSRAM + TCB"这类按曲泄漏
   （2026-11-24 用它定位 task_psram.h 的 WithCaps 泄漏）。见下方 auto_skip_task。 */
#ifndef QCONF_AUTO_SKIP
#define QCONF_AUTO_SKIP 0
#endif

/* 播放器（表世界）那一整套：二合一后**全部编进同一个固件**，只在运行时
   由 fw_world_is_inner() 挡住调用（里世界分支不会执行到这些初始化）。 */
#include "core/hardware/audio/audio.h"
#include "core/hardware/audio/eq.h"
#include "core/hardware/audio/sound_preset.h"   /* 内置音效方案（QYOS 移植） */
#include "core/hardware/audio/mp3_player.h"   /* quickconfig AUTO_SKIP 探针用 */
#include "core/hardware/battery.h"
#include "core/hardware/boot_reason.h"
#include "core/hardware/bt/bt_service.h"
#include "core/hardware/button_service.h"
#include "core/hardware/imu.h"      /* QMI8658 加速度计（时钟表盘晃动波形） */
#include "core/hardware/pldata.h"
#include "core/player/player_controller.h"   /* 切里世界前保存播放现场 */
#include "core/utils/deep_worker.h"
#include "core/utils/mem_trace.h"
#include "core/utils/monkey_test.h"
#include "core/utils/performance_monitor.h"
#include "core/utils/power_service.h"
#include "core/utils/quiet_mode.h"
#include "core/utils/sleep_timer.h"
#include "core/utils/task_psram.h"   /* quickconfig AUTO_SKIP 探针建任务用 */
#include "ui/boot_flow.h"
#include "ui/app.h"
#include "ui/key_handler.h"

#include "idfc_quickconfig.h"
#ifndef QCONF_POWER_OFF_ANY
#define QCONF_POWER_OFF_ANY 0
#endif

static const char *TAG = "app_main";

/* 开机画面（TF 卡 JPG；无图片时黑屏）最短显示时长：用户要求开机图看满
   2 秒再进主界面。硬件初始化通常只要 0.7~1.3s，差额由 boot_splash_wait_min() 补。 */
#define BOOT_SPLASH_MIN_MS 2000u

/* 【实验】BOOT_FAST：开机并行化 + 显示提前上电（默认关，见 ideas_and_exps/BOOT_TIME_OPTIMIZATION.md）
   · display_power_on() 提前拉高 VCI_EN，把 130ms 纯等待与配置/字体初始化重叠；
   · 字体 / 默认封面在 display_init 之前准备（与面板上电的剩余等待重叠）；
   · battery/boot_reason/rtc 交给 Core1 的 boot_hw_worker；
    · SD 挂载已在开机画面之前完成（供读取 TF 卡开机图），pldata 读取交给
       Core1 的 boot_sd_worker，与主任务的音频/蓝牙/按键初始化重叠；
   · 首次封面加载推迟到主界面首帧提交之后（避免封面解码与首帧抢 CPU/PSRAM）。
   所有子项都不改变功能，只是把串行等待改成重叠执行；默认关闭以便 A/B 对比。 */
#ifndef QCONF_BOOT_FAST
#define QCONF_BOOT_FAST 0
#endif

/* 【实验】BOOT_QUIET：开机期间把日志级别压到 WARN，量化 115200 串口日志
   本身占掉的开机时间（每条 INFO 约 4~6ms，开机路径上约 80~100 条）。 */
#ifndef QCONF_BOOT_QUIET
#define QCONF_BOOT_QUIET 0
#endif

#if QCONF_BOOT_FAST
#include "freertos/semphr.h"

/* 并行开机的两个后台工人（Core1，内部 RAM 栈） */
static SemaphoreHandle_t s_hw_ready = NULL;   /* battery + boot_reason + rtc 完成 */
static SemaphoreHandle_t s_sd_ready = NULL;   /* SD 挂载 + pldata 读取完成 */

static void boot_hw_worker(void *arg)
{
    (void)arg;
    /* 这三个只依赖 I²C0（已在 app_main 最前面建好）与 config_store，和显示/LVGL 无关 */
    battery_init();
    boot_reason_init();
    (void)rtc_init();   /* 幂等：app_main 开头已初始化过，这里兜住失败情况 */
    battery_set_health_protection(config_store_get_batt_care());
    xSemaphoreGive(s_hw_ready);
    vTaskDelete(NULL);
}

static void boot_sd_worker(void *arg)
{
    (void)arg;
    /* SD 卡已在开机画面之前挂载（用于读取 TF 卡开机图）；这里只做整块读
       卡上缓存（pldata，约 30~150ms）。 */
    if (sd_card_is_mounted()) {
        (void)pldata_init();
    }
    xSemaphoreGive(s_sd_ready);
    vTaskDelete(NULL);
}

/* 等后台工人完成；超时返回 false（调用方继续走原有流程兜底） */
static bool boot_wait_worker(SemaphoreHandle_t sem, const char *name, uint32_t ms)
{
    if (sem == NULL) {
        return false;
    }
    if (xSemaphoreTake(sem, pdMS_TO_TICKS(ms)) != pdTRUE) {
        ESP_LOGE(TAG, "%s worker timeout (%u ms)", name, (unsigned)ms);
        return false;
    }
    return true;
}
#endif /* QCONF_BOOT_FAST */

/* ------------------------------------------------------------------ */
/* 触摸初始化完成回调（触摸异步初始化任务上下文）：                      */
/* 把就绪的触摸句柄交给 LVGL 输入设备，触摸输入即刻生效                  */
/* 两个世界的触摸处理完全一致，二合一后共用这一份。                      */
/* ------------------------------------------------------------------ */
static void on_touch_ready(esp_lcd_touch_handle_t tp, void *ctx)
{
    (void)ctx;
    lvgl_port_set_touch_handle(tp);
    ESP_LOGI(TAG, "Touch ready, LVGL touch input enabled");
}

/* ------------------------------------------------------------------ */
/* 表世界（播放器）分支：完整播放功能                                   */
/* 二合一后它与里世界分支编在同一个 app 里，由 app_main 按 RTC 字节分派，  */
/* 两条分支互斥：这里初始化音频/蓝牙，里世界分支绝不调用。                */
/* ------------------------------------------------------------------ */

#if QCONF_AUTO_SKIP
/* 【调试】按曲泄漏探针（quickconfig AUTO_SKIP）：
   每轮把当前曲 seek 到最后 2 秒，让它**自然播完** → 走控制器"自动下一首"的
   回调路径（这是真实使用中最常走的路径，也是最容易踩到"任务里再调 play"的
   路径）；6 秒后打印内存与当前曲名。
   ⚠ 相邻两行日志的差值就是"单曲净开销"：任务改为常驻后应当**完全持平**。
   ⚠ 同时调 power_service_note_activity()，防止 30 秒自动息屏把封面加载停掉
     （息屏后 cover_load 任务随 LVGL 挂起，量不到封面相关的变化）。 */
static void auto_skip_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(10000));   /* 等首曲播起来、封面加载完 */
    for (unsigned n = 1;; n++) {
        const uint32_t dur = mp3_player_get_duration_s();
        if (dur > 4) {
            mp3_player_seek(dur - 2);   /* 跳到结尾，靠自然播完触发自动下一首 */
        } else {
            player_controller_next();   /* 时长未知（少见的坏标签）就直接切 */
        }
        vTaskDelay(pdMS_TO_TICKS(6000));   /* 等新曲解码 + 封面加载完 */
        power_service_note_activity();

        player_controller_status_t st;
        player_controller_get_status(&st);
        ESP_LOGW("AUTO_SKIP",
                 "#%u psram=%u int=%u int_largest=%u dma=%u | %s",
                 n,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                 st.song_name);
    }
}
#endif

static void player_app_main(void)
{
    /* S31 平台不再使用固件伪关机（deep sleep）：关机/唤醒由 AXP2101 负责，
       尚未适配。此处只保留冷启动日志。 */
    boot_trace_mark("player-main");
    ESP_LOGI(TAG, "boot: cold start (S31, no firmware deep-sleep shutdown)");
    ESP_LOGI(TAG, "running partition: %s (world=%s)",
             fw_running_partition_label(), fw_world_name());

    // 用户配置存储（NVS）：尽早初始化，开机恢复音量/亮度/循环模式等
    ESP_LOGI(TAG, "Initialize config store (NVS)");
    config_store_init();
    boot_trace_mark("cfg-nvs");
    /* 配置槽位（NightPlayer「配置插槽」）：把"当前活跃配置"整份载入内存。
       ⚠ 必须紧跟 config_store_init 且**早于任何读取可切换字段的动作**：
       player_controller_init 要按 last_song / loop / shuffle 恢复现场，
       下面还要按它应用音量与 EQ。空槽位/首次升级无槽位记录时保持旧全局键值
       （见 core/storage/config_store.h 与 ideas_and_exps/CONFIG_SLOTS.md）。 */
    config_store_load_active_slot();
    boot_trace_mark("cfg-slot");
    mem_trace_log("01-config_store");

#if QCONF_BOOT_FAST
    /* 面板上电是"拉低 10ms + 拉高后等 120ms"的纯等待，先启动它，下面读 NVS、
       建 deep_worker、挂字体都可以与这段时间重叠（display_init 只补剩余时间） */
    display_power_on();
#endif

    /* 深路径执行器（常驻大栈任务，Core0）：息屏/亮屏/伪关机的深调用链
       （esp_pm_configure + AMOLED 重初始化 + lv_refr_now 全屏重刷 + 停外设）
       与"重新扫描"的关缓存段集中到该任务执行，业务任务只做浅投递（见
       core/utils/deep_worker.h）。
       ⚠ 必须在**开机早期**创建：内部 RAM 在开机末期高度碎片化
       （最大连续块约 8.6KB），8KB 内部栈此时才稳；曾因把它放在 boot_flow
       之后且栈加到 12KB，导致任务创建静默失败 → 每次深调用等满 5s 超时
       （按键息屏/亮屏延迟 5 秒）。 */
    ESP_LOGI(TAG, "Initialize deep worker");
    deep_worker_init();
    boot_trace_mark("deep-worker");
    mem_trace_log("02-deep_worker");

#if QCONF_BOOT_FAST
    /* 电池 / 开机原因 / RTC 与显示、LVGL、字体完全无关：交给 Core1 后台做，
       与下面约 300ms 的显示初始化 + 90ms 的 LVGL 初始化重叠 */
    s_hw_ready = xSemaphoreCreateBinary();
    if (s_hw_ready == NULL ||
        xTaskCreatePinnedToCore(boot_hw_worker, "boot_hw", 4096, NULL, 5, NULL, 1) != pdPASS) {
        /* 建任务失败时退化为主任务同步做（并放行信号量，避免后面白等 5s） */
        ESP_LOGE(TAG, "create boot_hw worker failed, fallback to inline init");
        battery_init();
        boot_reason_init();
        (void)rtc_init();
        battery_set_health_protection(config_store_get_batt_care());
        if (s_hw_ready != NULL) {
            xSemaphoreGive(s_hw_ready);
        }
    }
#endif

    // 硬件初始化
    ESP_LOGI(TAG, "Initialize display");

    boot_trace_mark("display-in");
    esp_lcd_panel_handle_t panel_handle = display_init();
    boot_trace_mark("display");
    mem_trace_log("03-display");

    /* LVGL 移植层（显示驱动注册 + tick + LVGL 任务 + 触摸输入设备）
       ⚠ 提前到 display_init 之后**立刻**启动（不再等其他硬件）：它只依赖
       面板句柄（display_init 返回）与 config_store（读"触摸测试"开关），
       不依赖 touch/audio/pldata/SD——触摸本就是异步初始化，此处句柄传 NULL，
       就绪后由 on_touch_ready 经 lvgl_port_set_touch_handle 交付。
       提前启动的目的：随后立刻画一张默认封面（boot_splash_show）并点亮屏幕，
       把 touch/audio/pldata/button/SD 与主界面创建（app_ui_create 实测约
       700ms）的耗时全部藏到封面背后——实测首次点亮从约 1.9s 提前到约 0.7s，
       而"进入主界面"的时刻不变。 */
    ESP_LOGI(TAG, "Initialize LVGL port");
    lvgl_port_init(panel_handle, NULL);
    boot_trace_mark("lvgl");
    mem_trace_log("04-lvgl_port");

    /* 系统字体（必须早于任何 UI 创建，含开机封面上的提示文字）：
       先试 font 分区的 NPF1 全字库（mmap + 填指针，零解析），失败则回退内嵌
       精简字库（system_global_font_lite）。位图字体不像 FreeType 那样有"字形
       缓存占 PSRAM / 关缓存期间取不到字形"的问题，所以直接在这里挂载，不需要
       像 TTF 时代那样延迟到 boot_enter_normal。
       ⚠ 放在 LVGL 锁外调用：它只做分区查找 + mmap + 填结构体，不碰 LVGL 对象。 */
    ESP_LOGI(TAG, "Initialize system font");

    /* 默认封面 RGB565 预生成（在 font 分区 mmap 之前）：
       放在 system_font_init() 之前，避免生成期间与 font 的 flash mmap 交错。
       ⚠ 2026-12-05 实测：提前到 display_init 之前会引发 Core1 随机
       Store access fault，必须保持在这里，见 BOOT_TIME_OPTIMIZATION.md §11。 */
    (void)default_cover_img();
    boot_trace_mark("cover-gen");
    system_font_init();
    boot_trace_mark("font");
    mem_trace_log("04b-system_font");

    /* SD 卡必须在开机画面之前挂载：开机画面优先读取 TF 卡
       /sdcard/pic/startup.jpg（JPG 格式，可更换），找不到/解码失败时保持黑屏
       正常开机（固件内不再包含开机图片）。挂载失败不阻塞开机（后续仍会进无卡界面）；
       sd_card_init() 只读卡/建 VFS，不碰 LVGL 对象，放在 LVGL 锁外。 */
    ESP_LOGI(TAG, "Initialize SD card (SDMMC) for boot splash");
    sd_card_init();
    boot_trace_mark("sd");
    mem_trace_log("04c-sd");

    /* 开机画面（读 TF 卡 JPG，没有图片时黑屏）：此时面板亮度仍为 0，先把整屏写满再点亮——与原
       来"全黑启动防白屏"的顺序完全一致。
       ⚠ 亮度命令与 LVGL 刷屏共用 SPI 总线，必须与首帧渲染在同一个 LVGL 锁内
       连续执行；锁外执行会被更高优先级的 LVGL 任务抢占并发刷屏，导致画面
       定格/花屏。 */
    if (lvgl_port_lock(-1)) {
        boot_splash_show();
        lv_refr_now(NULL);

        uint8_t splash_brightness = config_store_get_brightness();
        ESP_LOGI(TAG, "Turn on display (boot splash, brightness %d)", splash_brightness);
        display_set_brightness(splash_brightness);
        lvgl_port_unlock();
    }
    boot_trace_mark("SPLASH_LIT");
    mem_trace_log("05-boot_splash");

    ESP_LOGI(TAG, "Initialize touch");
    /* 触摸异步初始化：立即返回（就绪前为 NULL）；就绪后经 ready 回调把句柄交给
       已在 lvgl_port_init 注册好的 LVGL 输入设备（就绪前触摸回调不给数据），
       故此处不需要返回值 */
    touch_init();
    /* 触摸就绪回调：把句柄交给 LVGL 输入设备（就绪前触摸回调不给数据） */
    touch_register_ready_cb(on_touch_ready, NULL);
    boot_trace_mark("touch");
    mem_trace_log("06-touch");

    /* 加速度计（时钟表盘波形）：touch_i2c_bus_init() 已在 app_main 最前面建好
       I2C0 总线；QMI8658 不在时 imu_init() 记录未就绪，表盘波形退化为平线/0%。 */
    imu_init();

#if QCONF_BOOT_FAST
    /* 等 Core1 把 battery / boot_reason / rtc 做完（它从 app_main 早期就在跑，
       正常情况下这里早已完成、不会真的等待） */
    boot_wait_worker(s_hw_ready, "boot_hw", 5000);
    boot_trace_mark("hw-join");
#else
    ESP_LOGI(TAG, "Initialize AXP2101 PMU (battery voltage / SOC / charge status)");
    battery_init();
    boot_trace_mark("battery");
    mem_trace_log("07-battery");

    /* 开机原因：主控复位/深度睡眠唤醒原因 + PMU 本次开机来源
       （按键开机 / 插电开机 / 电池插入…）。⚠ 必须在 battery_init 之后：
       要读 AXP2101 的 0x20/0x21。 */
    boot_reason_init();
    boot_trace_mark("boot-reason");

    /* 电池健康保护（NVS 配置 → 软件限充，见 BATTERY_CARE_STOP_MV）：PMU 每次
       上电都会把配置恢复成 EFUSE 默认，所以每次开机都要重新下发；关闭时也会
       恢复充电。
       ⚠ 不能把 CV 降到限充电压：电池高于 CV 时 PMU 会断开 BATFET，拔电会硬断电。 */
    battery_set_health_protection(config_store_get_batt_care());

    /* PCF85063A 实时时钟：**已在 app_main 最前面初始化过**（世界分派要读它的
       RAM_byte(0x03)），rtc_init() 幂等——这里再调一次只是兜住"早期那次失败过"
       的情况，成功时立刻返回。
       ⚠ 位置在充电界面判定**之前**：RTC 的 RAM_byte(0x03) 里放着跨复位的启动
          标志位（bit2 = 本次启动进充电界面，见 fw_switch.h），判定要用它。
       ⚠ 只在时间无效（OS=1/出厂默认/字段非法）时用"项目诞生日"校时，
         有效时不覆盖备用电源保住的走时。失败不致命（时间显示降级为 --:--）。 */
    ESP_LOGI(TAG, "Initialize PCF85063A RTC");
    if (rtc_init() != ESP_OK) {
        ESP_LOGW(TAG, "RTC unavailable (time display disabled)");
    }
    boot_trace_mark("rtc");
    mem_trace_log("07b-rtc");
#endif /* QCONF_BOOT_FAST */

    /* 启动标志：表世界"插着充电器关机"时不是 PMU 断电（断电后固件消失，
       软件限充与电量计检测都会失效），而是保存现场后置 bit2 再重启。
       这里读出并**立刻清零**（一次性），然后兜底清掉陈旧标志。
       ⚠ 世界请求位（bit1:0）在 app_main 开头就已被消费，这里清不到也不影响
          本次启动（运行世界已缓存）。 */
    const bool charge_flag = fw_switch_charge_ui_requested();
    if (charge_flag) {
        ESP_LOGW(TAG, "boot flag: charge-ui requested by previous shutdown");
        fw_switch_clear_charge_ui_request();
    }
    fw_switch_clear_boot_flags();

#if QCONF_SYNC_BOOT_NOW
    /* 【救砖 quickconfig】RTC 初始化后**立刻**请求里世界并重启：
       正常播放器分支会启动音频/封面任务，若这些任务触发崩溃循环，本版
       用于把设备带回里世界（不再进入播放器初始化）。刷回不带 -qc 的普通
       固件即可恢复。 */
    {
        esp_err_t sw = fw_switch_to_inner();
        ESP_LOGW(TAG, "SYNC_BOOT_NOW: request inner world -> %s", esp_err_to_name(sw));
        if (sw == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(50));
            esp_restart();
        }
    }
#endif

    /* 插充电器自动开机（PMU 0x20 bit2 置位 + 主控"上电类"复位），或上次"插电
       关机"留下的充电界面标志 → 只进"正在充电"专用界面：不初始化音频 / 播放
       列表 / 按键 / 电源服务，既省电也不会在充电时放歌（SD 卡已在前面为读取
       开机画面而挂载）。app_main 到此返回，LVGL 任务与充电监控任务继续
       工作（拔电 → PMU 关机；按住上键 0.6s → esp_restart 进系统）。 */
    const bool charger_boot = boot_reason_is_charger_boot();
    /* 【调查：POWER_OFF_ANY】插着 USB 也强制按普通开机进播放器：
       否则设备一复位就进充电界面（VBUS + 上电类复位），永远测不到
       "息屏 → 自动关机"这条链。 */
#if QCONF_POWER_OFF_ANY
    const bool force_normal_boot = true;
#else
    const bool force_normal_boot = false;
#endif
    if (!force_normal_boot && (charger_boot || charge_flag)) {
        ESP_LOGW(TAG, "enter charge-only UI (reason: %s)",
                 charger_boot ? "charger power-on boot" : "shutdown reboot flag");
        /* 开机画面至少显示 2 秒（用户要求），再切充电界面；
           必须在拿 LVGL 锁之前等，否则会阻塞渲染任务 */
        boot_splash_wait_min(BOOT_SPLASH_MIN_MS);
        if (lvgl_port_lock(-1)) {
            boot_flow_run_charger_mode();
            lv_refr_now(NULL);

            /* 充电界面至少半亮：配置亮度太低（16~127）时看起来像没开机 */
            uint8_t chg_brightness = config_store_get_brightness();
            if (chg_brightness < 128) {
                chg_brightness = 128;
            }
            ESP_LOGI(TAG, "Turn on display (charging UI, brightness %d)",
                     chg_brightness);
            display_set_brightness(chg_brightness);
            lvgl_port_unlock();
        }
        mem_trace_log("07c-charging_ui");
        return;
    }

    /* RTC 已在充电界面判定之前初始化（启动标志位要用），这里不再重复。 */

#if QCONF_BOOT_FAST
    /* 充电界面判定已过（充电模式在上面就 return 了，不会白读 pldata）：
       现在把 pldata 读卡交给 Core1，与下面的音频/蓝牙/按键初始化重叠。
       等待点放在 button_service_init() 之后。 */
    s_sd_ready = xSemaphoreCreateBinary();
    if (s_sd_ready == NULL ||
        xTaskCreatePinnedToCore(boot_sd_worker, "boot_sd", 6144, NULL, 5, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "create boot_sd worker failed");
    }
#endif

    ESP_LOGI(TAG, "Initialize audio (I2S + CS43131)");
    /* 输出档（QYOS「输出设置」移植）：必须在 audio_init 之前设进去——
       DAC 未初始化时 audio 只记录档位，audio_init → cs43131_init 的上电
       配置会把 HV_MODE/OUT_FS 写成用户选择的值（默认「线路」= 移植前状态） */
    audio_set_output_profile(config_store_get_output_profile());
    audio_init();
    boot_trace_mark("audio");
    mem_trace_log("08-audio");

    /* 应用用户音量配置（NVS 持久化，档位 0~30；audio_init 内部先按默认档初始化 DAC） */
    audio_set_volume_level(config_store_get_volume());

    /* 恢复用户 EQ 预设（NVS 持久化，FUTURE_PLAN 第 10 点）：参数数据已随
       文件名存入 NVS，直接应用 DSP 状态（未配置采样率时只保存参数，
       首次播放 audio_pcm_start → audio_configure_fs 时生成滤波器系数）；
       无记录则 EQ 保持默认关闭 */
    {
        char eq_name[EQ_FILE_NAME_MAX];
        eq_preset_t eq_preset;
        if (config_store_get_eq(eq_name, sizeof(eq_name), &eq_preset)) {
            eq_apply(&eq_preset);
            ESP_LOGI(TAG, "Restore EQ preset: %s (%u bands)", eq_name,
                     (unsigned)eq_preset.band_count);
        }
    }

    /* 内置音效方案（QYOS「音效方案」移植）：与 .eq 预设互斥，选了内置方案时
       以它为准（它会覆盖上面刚应用的 .eq 参数） */
    sound_preset_restore();

    /* 经典蓝牙音频服务（A2DP Source / SBC/AAC + AVRCP CT）：
       - 只创建命令队列 + bt_svc 任务，协议栈在任务里**异步**启动（不阻塞开机）；
       - 按 NVS 记忆的开关状态决定是否开栈；
       - 主机不主动回连，但空闲态保持 page scan（可连接、不可发现），
         已配对耳机开机后可自己连回来。 */
    ESP_LOGI(TAG, "Initialize bluetooth service");
    bt_service_init();
    boot_trace_mark("bt");
    mem_trace_log("08b-bt_service");

    ESP_LOGI(TAG, "Initialize button service (single key=GPIO61)");
    button_service_init();
    boot_trace_mark("button");
    mem_trace_log("10-button");
    /* 按键分发（亮屏/息屏两套映射）在 LVGL 初始化后统一注册（见下） */

#if QCONF_BOOT_FAST
    /* SD 工人从音频初始化之前就开始跑，正常情况下这里只剩少量等待 */
    boot_wait_worker(s_sd_ready, "boot_sd", 10000);
    boot_trace_mark("sd-join");
    mem_trace_log("11b-pldata");
#else
    /* 播放列表数据（pldata）现在存在 **SD 卡上的缓存文件** `/sdcard/.ecov/pldata.bin`，
       SD 卡已在开机画面之前挂载，这里必须在下面 lvgl_port_lock() 之前载入：
       整块读约 30~150ms，卡在 LVGL 锁里会冻住 UI 任务。
       没有缓存文件（首次开机/刚换卡）是正常情况，boot_flow 会扫描后生成。 */
    ESP_LOGI(TAG, "Initialize pldata (SD card cache file)");
    esp_err_t pldata_ret = pldata_init();
    if (pldata_ret != ESP_OK && pldata_ret != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "pldata unavailable: %s", esp_err_to_name(pldata_ret));
    }
    boot_trace_mark("pldata");
    mem_trace_log("11b-pldata");
#endif /* QCONF_BOOT_FAST */

    // 开机流程：电池电压 / SD 卡 / 播放列表数据检查，决定进入哪个界面。
    // （LVGL API 非线程安全，需持锁操作；本函数只创建首屏并启动后台任务，不阻塞；
    //   任一分支都会经 boot_root_create() 删除开机封面，替换为对应界面）
    /* 开机画面至少显示 2 秒（用户要求）：硬件初始化一般 0.7~1.3s，
       这里只补差额；超时则立即返回、不拖延开机 */
    boot_splash_wait_min(BOOT_SPLASH_MIN_MS);

    ESP_LOGI(TAG, "Run boot flow");
    boot_trace_mark("bootflow");
    if (lvgl_port_lock(-1)) {
        boot_flow_run();
        // 强制同步渲染：把"封面 → 目标界面"的切换在同一个锁内一次提交，避免
        // 中间出现半成品帧（全程持锁，LVGL 任务无法插入渲染）
        lv_refr_now(NULL);

        // 复核亮度（用户配置值；无卡界面会在 boot_flow 内把它拉满到 255 并写回
        // NVS，低电警告屏则依赖此处点亮）：与上面渲染在同一个 LVGL 锁内连续执行。
        // ⚠ 亮度命令与 LVGL 刷屏共用 SPI 总线，必须在持锁时调用；锁外执行会被
        // 更高优先级的 LVGL 任务抢占并发刷屏，导致画面定格/花屏。
        uint8_t boot_brightness = config_store_get_brightness();
        ESP_LOGI(TAG, "Turn on display (restore brightness %d)", boot_brightness);
        display_set_brightness(boot_brightness);
        lvgl_port_unlock();
    }
    boot_trace_mark("MAIN_UI_LIT");
#if QCONF_BOOT_FAST
    /* 首帧已经提交：现在才放行封面加载（见 app_ui_enable_cover_load 注释） */
    app_ui_enable_cover_load();
#endif
    mem_trace_log("12-boot_flow+first_frame");

    ESP_LOGI(TAG, "App started");
    boot_trace_mark("app-started");
    boot_trace_summary();

    // 深路径执行器已在 app_main 早期初始化（见上：内部 RAM 碎片化前创建）

    // 睡眠定时器（默认关闭，由播放设置页开启；到点音量渐降后交给
    // fake_shutdown 走 AXP2101 软关机，与上键长按同一条真关机流程）
    sleep_timer_init();
    quiet_mode_init();
    mem_trace_log("13-sleep_timer");

    // 开机自动开启睡眠定时（config_store 的 sleep_auto，默认"总是关闭"）：
    // 三档 —— 总是关闭 / 按时间段（当前时刻落在时间段内才开）/ 总是开启。
    // 判定收敛到 sleep_timer_boot_autostart_min（与 boot_flow 的"定时已开启"
    // Toast 提醒共用同一判定，见 FUTURE_PLAN 第 27 点）。
    // ⚠ 模式为"总是关闭"或"按时间段但当前不在区间内"时，开机一律不启动定时——
    //   全局记忆的定时时长（sleep_default_min）只是"下次开启时用的默认档位"，
    //   不是开机就要生效的指令。历史 bug：这里曾在 else 分支按记忆时长恢复定时，
    //   导致关掉开关后每次开机定时器照样自动开启。
    //   睡眠定时与配置槽位互相独立（时长/模式/时间段都是全局键，切槽位不重开表）。
    uint32_t boot_sleep_min = sleep_timer_boot_autostart_min();
    if (boot_sleep_min > 0) {
        sleep_timer_set(boot_sleep_min);
        ESP_LOGI(TAG, "boot: sleep timer auto started (%u min)",
                 (unsigned)boot_sleep_min);
    } else {
        ESP_LOGI(TAG, "boot: sleep timer off (auto mode=%d, range=%02u-%02u)",
                 (int)config_store_get_sleep_auto_mode(),
                 (unsigned)config_store_get_sleep_range_start_hour(),
                 (unsigned)config_store_get_sleep_range_end_hour());
    }

    // 按键分发（S31 单键：亮屏=音量-；息屏=亮屏+切歌）。
    // 放在 LVGL 初始化之后，注册 button_service 事件回调。
    key_handler_init();
    mem_trace_log("14-key_handler");

    // 电源服务（power_service）：esp_pm 策略（亮屏 320MHz/息屏 80MHz+按需160MHz，
    // 低功耗态自动 light sleep）+ 触摸活动订阅 + 无操作超时自动息屏
    // （默认 30 秒，设置页可调）。需在 LVGL 之后。
    power_service_init();
    mem_trace_log("15-power_service");

    // 启动性能监视（内存 + 双核 CPU 使用率），Kconfig CONFIG_PERFORMANCE_MONITOR 控制
#ifdef CONFIG_PERFORMANCE_MONITOR
    startPerformanceMonitor();
    mem_trace_log("17-perf_monitor");
#endif

    /* ===== DIAG-M11（临时）：垫片写入实验 =====
       开机完成后从垫片尾部往前逐 4KB 写入（10ms 间隔），观察是否在靠近
       XIP 段尾的某个偏移崩。 */
    /* monkey test（quickconfig MONKEY_TEST，默认关）：开机后自动左滑/右滑/
       下拉通知栏/上推收回，用于 UI 压力测试与崩溃复现。见 core/utils/monkey_test.h。 */
#if QCONF_MONKEY_TEST
    monkey_test_start();
#endif

#if QCONF_AUTO_SKIP
    /* 自动切歌（quickconfig AUTO_SKIP，默认关）：每 4 秒切下一首并打印内存。
       只看**两次打印之间的差值**：稳定运行的固件应该完全不变（PSRAM 与内部 RAM
       都 ±0）；若每首少 80KB PSRAM + 100 多字节内部 RAM，说明 mp3_play 任务的
       PSRAM 栈与 TCB 没被回收（见 core/utils/task_psram.h）。 */
    ESP_LOGW(TAG, "AUTO_SKIP: 每 4 秒切一首，用于按曲泄漏排查（debug only）");
    if (task_create_psram_stack(auto_skip_task, "auto_skip", 3072, NULL, 3,
                                NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "create auto_skip task failed");
    }
#endif
}

/* ================================================================== */
/* 入口：先判定本次启动进哪个世界，再分派到对应分支                      */
/* ------------------------------------------------------------------ */
/* 单固件双世界（见 ideas_and_exps/MERGED_FIRMWARE.md，2026-11-24 起）：
     · 表世界（默认）：完整播放功能（LVGL + 播放 + 蓝牙），不初始化 USB；
     · 里世界：USB传歌 + USB声卡，点「回到播放器」确认后重启回播放器。
   两个世界编在**同一个 app**（factory @0x10000），开机按 PCF85063A
   RAM_byte(0x03) 的 bit1:0 选择分支——用户流程与双固件时代完全一致。 */
void app_main(void)
{
#if QCONF_BOOT_QUIET
    /* 【测量】只保留 WARN 及以上：开机路径上的 INFO 日志全部不打印 */
    esp_log_level_set("*", ESP_LOG_WARN);
#endif
    boot_trace_mark("app_main");
    /* ⓪ 上一次运行（可能是 USB 声卡模式——那时串口被 USB 抢走，日志全丢了）
       留在 RTC 内存里的 USB 事件轨迹，先补打到串口。
       quickconfig `USB_TRACE` 编译期开关；普通构建里是空函数。 */
    usb_trace_dump();

    /* ① 世界分派准备：I²C0 总线 + PCF85063A。
       ⚠ 顺序是硬要求：RTC 的 RAM_byte(0x03) 里放着"本次进里世界"的请求位，
          必须在**任何分支初始化之前**读出来；而它是 I²C0 上的器件，所以先建
          总线（原来由 touch_init() 顺手建，现在提前且幂等，约 1ms）。
       ⚠ rtc_init() 幂等：两个分支里各自还会调一次（兜住这里失败的情况），
          这里成功的话后面直接返回。 */
    touch_i2c_bus_init();
    if (rtc_init() != ESP_OK) {
        ESP_LOGW(TAG, "RTC unavailable: boot as player world, time display disabled");
    }
    boot_trace_mark("rtc-early");

    /* ② 读一次请求位 → 缓存本次世界 → **立刻清零**（一次性请求）。
       请求被消费后，里世界内任何崩溃/看门狗复位都会自动回表世界。 */
    bool want_inner = (fw_world_boot_request_consume() == FW_WORLD_INNER);

    /* 【调试】quickconfig BOOT_TO_INNER：无视 RTC 请求位，本次启动直接进
       里世界分支。放在**分派点**而不是"进表世界 2 秒后再写请求位重启"，
       因为这里什么都还没初始化：不必保存播放现场、不必关 DAC，也不多花
       一次重启（早期版本 SYNC_AUTOSTART 就是这么绕的）。
       ⚠ 纯调试开关，正常固件绝不能开（开了就永远进不了播放器）。 */
#if QCONF_BOOT_TO_INNER
    ESP_LOGW(TAG, "BOOT_TO_INNER: 本次启动直接进更多功能（忽略 RTC 请求位）");
    want_inner = true;
#endif

    if (want_inner) {
        /* 里世界：最小初始化 + 更多功能界面；返回后 LVGL 任务继续跑（不在这里重启） */
        inner_world_app_run();
    } else {
        player_app_main();
    }
}
