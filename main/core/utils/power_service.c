// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-FileCopyrightText: 2026 sAkura-IO
// SPDX-License-Identifier: Unlicense

#include "core/utils/power_service.h"

#include "idfc_quickconfig.h"
#ifndef QCONF_POWER_OFF_ANY
#define QCONF_POWER_OFF_ANY 0
#endif
#ifndef QCONF_FAST_PAUSE_OFF
#define QCONF_FAST_PAUSE_OFF 0
#endif
#ifndef QCONF_POWER_TRACE
#define QCONF_POWER_TRACE 0
#endif

#include <assert.h>
#include <string.h>

#include "core/hardware/axp2101.h"
#include "core/hardware/battery.h"
#include "core/hardware/display.h"
#include "core/storage/config_store.h"
#include "core/ui/lvgl_port.h"
#include "core/utils/deep_worker.h"
#include "core/utils/fake_shutdown.h"
#include "core/utils/task_psram.h"

/* 播放器（表世界）专属：音频链路。合并固件里这些符号**总是**存在（两个世界编进
   同一个 app），但里世界分支从不调用它们——分支隔离由下面的运行时判断保证。 */
#include "core/hardware/audio/audio.h"
#include "core/hardware/audio/mp3_player.h"
#include "core/hardware/bt/bt_service.h"   /* bt_service_is_enabled()：BT 开启时不自动 light sleep */

#include "core/system/fw_switch.h"   /* fw_world_is_inner()：运行时世界判断 */

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "power_service";

/* 后台守护任务的基础心跳（ms）：按状态分档，关键状态变化另由任务通知立即
   唤醒；低电/暂停/自动息屏的截止时间会在下一次等待里提前对齐（见
   power_service_next_wait_ms）。不再每秒盲醒、每秒读一次 AXP2101。 */
#define POWER_SVC_TICK_SCREEN_ON_MS        5000
#define POWER_SVC_TICK_SCREEN_OFF_PLAY_MS  30000
#define POWER_SVC_TICK_SCREEN_OFF_IDLE_MS  60000

/* 守护任务参数：Core1 低优先级后台任务，按状态心跳醒来，空闲几乎不占 CPU。
   放 Core1（与 LVGL/按键分开），优先级最低，不影响解码/输出/UI。
   ⚠ 栈 3KB：息屏/亮屏的深调用链（esp_pm_configure + AMOLED 休眠/唤醒 +
   lv_refr_now 全屏重刷）已委托给 deep_worker 大栈任务（见下与
   core/utils/deep_worker.h），本任务自身只做超时检查与浅投递。实测自动
   息屏投递路径（power_svc → deep_worker_call 等待完成）栈峰值约
   1.9KB——曾缩到 2KB 实测仅剩 116B 余量（过紧），3KB 留约 1.1KB 余量。
   历史 2KB 栈爆栈是直接内跑 esp_pm_configure 深链所致，勿回到在任务内
   直接执行深链的写法。 */
#define POWER_SVC_TASK_STACK (3 * 1024)
#define POWER_SVC_TASK_PRIO  1
#define POWER_SVC_TASK_CORE  1

/* 状态互斥锁的等待上限（ms）：深链（deep_worker）最长 5s，旧写法用
   portMAX_DELAY，一旦上一个动作卡住，button_svc 会永久卡在 s_mux 上
   ——"按键全死"的直接来源（LVGL_SUSPEND_LOCK_DEADLOCK.md §3.4）。
   这里改成短超时：拿不到就丢弃本次请求，宁可少切一次屏也不冻结按键。 */
#define POWER_SVC_MUX_TIMEOUT_MS  300

/* 固定频率（MHz）：亮屏锁 320MHz（S31 CPLL 最高档）；息屏基础 80MHz。
   ⚠ 不用 DFS 动态调频（实测息屏释放频率锁后空闲期降频不明显），改为
   esp_pm_configure 把最大/最小频率都设成同一值强制固定。
   ⚠ S31 的 CPU 频点由 CPLL/BSPLL 分频得到，80MHz 若不被该芯片支持，
   esp_pm_configure 会返回错误（本模块只告警、保持原频率），息屏功能不受影响。 */
#define PM_CPU_FREQ_ON_MHZ  320
#define PM_CPU_FREQ_OFF_MHZ 80
/* 息屏性能提升档（2026-11 起）：满足任一条即从 80MHz 提到 160MHz：
    - 蓝牙音频（重采样 + EQ + SBC/AAC 编码）；
   - 高解析播放（采样率 > 48k）：96k FLAC + 10 段 EQ 在 80MHz 下 Core1
     接近满载，实测息屏后卡顿；44.1k/48k 及以下维持 80MHz。
   两条同时成立仍只 160MHz：实测 96k→SBC 44.1k + 息屏在 160MHz 下
   Core1 ≈54%，余量够；叠到 240MHz 只是白费电。 */
#define PM_CPU_FREQ_STEP_MHZ 80

/* 低电自动关机（S31，2026-11 接回）：电量 < 5% 且**未在充电**持续 60 秒 →
   与上键长按同一条 PMU 真关机流程。
   · 判据用 AXP2101 电量计百分比（battery_read_info 的融合值），与开机拒启
     （boot_flow 的 2%）同一数据源，运行中阈值更保守；
   · 充电中 / VBUS 在位时不累计，避免边充边用的低电量机器被误关机；
   · 读数不可用（percent == 0xFF）或 PMU 未就绪时不动作（宁可不关，不误关）。 */
#define LOW_BAT_SHUTDOWN_PERCENT  5
#define LOW_BAT_SHUTDOWN_SEC      60

/* 低电条件开始持续的时刻（esp_timer，us，0=当前不满足）：用时间戳累计，
   即使心跳间隔变成 30/60 秒也能保持"持续 60 秒"的语义；条件一旦断开立即清零。 */
static int64_t s_low_bat_since_us = 0;

/* ------------------------------------------------------------------ */
/* 息屏且不在播放 → 超时自动关机（S3「暂停超时伪关机」在 S31 上的回归）   */
/* ------------------------------------------------------------------ */
/* S31 的关机是 AXP2101 PMU **真断电**（`fake_shutdown_enter()` 写
   0x10[0]=1），不是 S3 的 deepsleep 伪关机；关机后按电源键 / 插充电器开机。
   与 S3 的差异（均为 S31 实测/硬件条件决定）：
   · S3 原版只统计"暂停（PAUSED）"，这里把"停止（IDLE）"也算作**不在播放**；
   · **充电中不关机**（VBUS 在位 / 正在充电）：S3 时代没有充电检测；S31 关机后
     插电会自动开机，插着电自动关机只会变成"关机 → 跳充电界面"的打扰。
   分钟数由 CONFIG_PAUSE_AUTO_SHUTDOWN_MIN 配置（默认 10，0=关闭）。 */
#ifndef CONFIG_PAUSE_AUTO_SHUTDOWN_MIN
#define CONFIG_PAUSE_AUTO_SHUTDOWN_MIN 10
#endif
#if QCONF_FAST_PAUSE_OFF
/* 【调查：FAST_PAUSE_OFF】把 10 分钟临时缩到 60 秒，缩短"息屏 → 自动关机"
   死锁的复现等待。只影响本次构建。 */
#undef CONFIG_PAUSE_AUTO_SHUTDOWN_MIN
#define CONFIG_PAUSE_AUTO_SHUTDOWN_MIN 1
#endif
#define PAUSE_SHUTDOWN_MIN  CONFIG_PAUSE_AUTO_SHUTDOWN_MIN

/* 与 S3 的 power_service_check_pause_shutdown 同一套写法：
   s_prev_paused = 上一轮是否处于"息屏 + 不在播放"（进入时记开始时刻）；
   s_pause_start_us = 本次开始的 esp_timer 时刻（us）。 */
static bool s_prev_paused = false;
static int64_t s_pause_start_us = 0;

/* S31 平台说明：S3 的"暂停超时伪关机"依赖 deepsleep，2026-11 已按用户要求
   以"息屏且不在播放超时 → AXP2101 真关机"的形式恢复（函数见下方，常量
   PAUSE_SHUTDOWN_MIN）。低电策略按 AXP2101 的电量百分比（LOW_BAT_*），
   关机一律是 `fake_shutdown` 写 `0x10[0]=1` 的真断电。 */

/* 息屏状态与状态切换互斥锁：screen_off/screen_on 可能来自不同任务（按键
   任务/守护任务），用互斥锁保护状态机与"固定频率、挂起/恢复 LVGL、改亮度"
   的先后顺序，避免并发交错导致屏幕亮度与 LVGL 状态不一致。 */
static bool s_screen_off = false;
static SemaphoreHandle_t s_mux = NULL;
static TaskHandle_t s_task_handle = NULL;   /* 供各状态变更事件通知守护任务 */

/* 最近一次用户活动时刻（esp_timer，us）：按键/触摸时刷新；
   守护任务读取。volatile 保证跨任务可见性（单字节/64 位写原子）。 */
static volatile int64_t s_last_activity_us = 0;

/* "保持亮屏"抑制标志（网络对时等长流程）：true 时跳过无操作自动息屏检查。
   只影响自动息屏，手动/按键息屏照常。 */
static volatile bool s_hold_awake = false;

/* 歌词层是否正在显示（由 ui/now_playing_lyrics.c 的 30ms timer 维护）：
   true 时自动息屏用 config_store_get_lyrics_timeout_s()（默认 10 分钟），
   否则用 config_store_get_screen_off_s()（默认 30 秒）。状态切换时重置空闲计时。 */
static volatile bool s_lyrics_showing = false;

/* 时钟表盘（锁屏）联动状态（2026-12）：
   - s_clock_locked：表盘锁屏中（显示或自动熄屏后都保持 true）；期间跳过
     普通无操作息屏；自动关机仅在"暂停播放 + 锁屏黑屏"时按 10 分钟计时
     （非暂停的锁屏黑屏仍跳过）；
   - s_screen_off_request：表盘显示超时置位（非暂停 15 分钟 / 暂停 10 分钟），
     由本任务下一拍执行 power_service_screen_off()（在 LVGL 任务上下文调用
     会死锁/阻塞刷屏）；用户操作可通过 cancel API 撤销待执行请求；
   - s_auto_off_cb：无操作超时到点时的回调（注册为 watchface_request_lock），
     NULL 时保持原"直接息屏"行为。 */
static volatile bool s_clock_locked = false;
static volatile bool s_screen_off_request = false;
static power_service_auto_off_cb_t s_auto_off_cb = NULL;

/* 播放线程的性能需求位掩码（见 power_perf_req_t）：非 0 时熄屏频率 +80MHz。
   s_quiet=true 表示处于静音伪关机（安静模式）：强制 80MHz，且跳过低电/自动息屏策略。 */
static volatile uint32_t s_perf_mask = 0;
static volatile bool s_quiet = false;

/* 最近一次成功应用的息屏/亮屏目标频率（MHz）：状态变化由任务通知立即核对，
   心跳仅兜底；只有变化时才调 esp_pm_configure（切歌 44.1k↔96k、蓝牙流起停
   会改目标）。 */
static int s_applied_freq_mhz = 0;

/* 最近一次成功应用的自动 light sleep 开关：目标低功耗态进入 light sleep，
   其余状态（亮屏、播放、安静模式、蓝牙开启等）固定频率且禁用 light sleep。
   与 s_applied_freq_mhz 一起由 power_service_pm_needs_apply() 比较。 */
static bool s_applied_light_sleep = false;

/* 息屏且不在播放 → 超时自动关机（S3「暂停超时伪关机」在 S31 上的回归）。
   写法与 S3 的 power_service_check_pause_shutdown 一致（独立检查函数 + 按状态
   心跳由守护任务调用 + s_prev_paused/s_pause_start_us 计时）；
   **调用侧按 S31 平台**：触发的是 `fake_shutdown_enter()`（AXP2101 真断电），
   不是 S3 的 deepsleep 伪关机。
   ⚠ 放在变量定义之后：需要读 s_screen_off / s_quiet。 */
/* 是否正在播放音频。
   ⚠ 里世界分支不初始化播放引擎：它永远"不在播放"，息屏后按超时关机的规则
   因此与表世界一致（表世界：息屏 + 不在播放 + 未充电 → 10 分钟关机）。
   ⚠ 合并固件后这必须是**运行时**判断（编译期已无法区分两个世界）。 */
static bool power_service_is_playing(void)
{
    if (fw_world_is_inner()) {
        return false;
    }
    return mp3_player_get_state() == MP3_STATE_PLAYING;
}

/* 是否处于暂停播放（PAUSED）。只用于"暂停 → 时钟显示10分钟 → 息屏 → 再10分钟
   自动关机"这条规则的门控；停止（IDLE）不算暂停。里世界不初始化播放引擎。 */
static bool power_service_is_paused(void)
{
    if (fw_world_is_inner()) {
        return false;
    }
    return mp3_player_get_state() == MP3_STATE_PAUSED;
}

/* 高解析播放（采样率 > 48k）在息屏时需要额外一档 CPU（见 PM_CPU_FREQ_STEP_MHZ）：
   audio_get_fs() 返回当前播放的源采样率（蓝牙路径也记录源采样率），切歌/暂停
   由 mp3_player 调用 power_service_refresh_freq() 立即核对（守护任务心跳兜底）。
   用 is_playing() 兜住"没在播时 audio_get_fs 仍是上次值"。 */
static bool power_service_needs_hires_clk(void)
{
    if (fw_world_is_inner()) {
        return false;
    }
    return power_service_is_playing() && audio_get_fs() > AUDIO_FS_48000;
}

/* 是否允许自动 light sleep（tickless idle）：
   仅「表世界 + 息屏且 LVGL 已挂起 + 未播放 + 非安静模式 + 无声卡/蓝牙性能
   需求 + 蓝牙未开启」时打开。蓝牙控制器未配置睡眠（CONFIG_BT_CTRL_SLEEP_ENABLE
   未开），BT 开启时保守保持常醒，避免影响连接/音频。上键靠按键任务 20ms
   轮询补偿，下键 GPIO61 低电平唤醒（见 power_service_init）。 */
static bool power_service_light_sleep_wanted(void)
{
    if (fw_world_is_inner()) {
        return false;
    }
    if (!s_screen_off || s_quiet) {
        return false;
    }
    if (power_service_is_playing()) {
        return false;
    }
    if (s_perf_mask != 0) {
        return false;
    }
    if (bt_service_is_enabled()) {
        return false;
    }
    return true;
}

static void power_service_check_pause_shutdown(const battery_info_t *binfo)
{
#if PAUSE_SHUTDOWN_MIN > 0
    /* 时钟锁屏：仅"暂停播放 + 黑屏"参与自动关机计时
       （暂停 → 进入时钟显示 10 分钟 → 息屏 → 再 10 分钟自动关机）。
       非暂停或仍亮屏时跳过，夜间时钟/床头锁屏不会被旧策略误关。 */
    if (s_clock_locked && !(s_screen_off && power_service_is_paused())) {
        s_prev_paused = false;
        return;
    }
    /* 充电状态由调用方本周期已读到的快照传入，避免这里再读一次 AXP2101。 */
    const bool charging = (binfo != NULL) && binfo->available
                          && (binfo->vbus_present || binfo->charging);
#if QCONF_POWER_OFF_ANY
    /* 【调查：POWER_OFF_ANY】忽略"充电中不关机"：设备插着 USB（串口）时也要能
       触发这条自动关机，否则插着线根本到不了关机链。 */
    const bool chg_gate = false;
#else
    const bool chg_gate = charging;
#endif

    /* 不满足条件（亮屏 / 播放中 / 安静模式 / 充电中）：清零，下次重新起算。
       ⚠ 充电中不关机是 S31 的新增条件（S3 时代没有充电检测）。 */
    if (!s_screen_off || s_quiet || chg_gate || power_service_is_playing()) {
        s_prev_paused = false;
        return;
    }
    if (!s_prev_paused) {
        /* 进入"息屏 + 不在播放"：记录开始时刻 */
        s_prev_paused = true;
        s_pause_start_us = esp_timer_get_time();
        ESP_LOGI(TAG, "screen off & not playing: auto shutdown in %d min",
                 PAUSE_SHUTDOWN_MIN);
        return;
    }
    /* 计时期间有任何操作（按键/触摸）都会刷新 s_last_activity_us：
       重置倒计时，而不是继续按旧起点关机。 */
    if (s_last_activity_us > s_pause_start_us) {
        s_pause_start_us = s_last_activity_us;
        ESP_LOGI(TAG, "screen off & not playing: activity, countdown reset");
    }
    if (esp_timer_get_time() - s_pause_start_us
            >= (int64_t)PAUSE_SHUTDOWN_MIN * 60 * 1000000LL) {
        ESP_LOGW(TAG, "screen off & not playing for %d min, PMU shutdown",
                 PAUSE_SHUTDOWN_MIN);
        s_prev_paused = false;
        fake_shutdown_enter();   /* S31 平台：AXP2101 真断电（息屏时先亮屏显示提示） */
    }
#endif
}

static esp_err_t power_service_set_cpu_freq(int mhz, bool light_sleep);

/* 目标频率：安静模式 80；息屏 = 80 + 一档性能提升（蓝牙或高解析）= 160；亮屏 320 */
static int power_service_target_freq_mhz(void)
{
    if (s_quiet) {
        return PM_CPU_FREQ_OFF_MHZ;
    }
    if (s_screen_off) {
        /* 蓝牙与高解析任一成立只加一档：见 PM_CPU_FREQ_STEP_MHZ 注释 */
        if (s_perf_mask != 0 || power_service_needs_hires_clk()) {
            return PM_CPU_FREQ_OFF_MHZ + PM_CPU_FREQ_STEP_MHZ;
        }
        return PM_CPU_FREQ_OFF_MHZ;
    }
    return PM_CPU_FREQ_ON_MHZ;
}

/* 按当前状态应用固定频率与自动 light sleep 策略（失败只告警，保持原配置）。
   成功时记录实际配置，守护任务/refresh/perf 据此判断是否需要重新配置。 */
static void power_service_apply_freq(void)
{
    int mhz = power_service_target_freq_mhz();
    bool light_sleep = power_service_light_sleep_wanted();
    esp_err_t err = power_service_set_cpu_freq(mhz, light_sleep);
    if (err != ESP_OK && light_sleep) {
        /* 例如 tickless idle 未编译进固件：退回仅固定频率，不影响息屏功能 */
        ESP_LOGW(TAG, "auto light sleep config failed (%s), fallback fixed %d MHz",
                 esp_err_to_name(err), mhz);
        light_sleep = false;
        err = power_service_set_cpu_freq(mhz, false);
    }
    if (err == ESP_OK) {
        s_applied_freq_mhz = mhz;
        s_applied_light_sleep = light_sleep;
    } else {
        ESP_LOGW(TAG, "esp_pm_configure(%dMHz) failed, freq unchanged", mhz);
    }
}

/* 目标配置是否与最近一次成功配置不一致（频率或 light sleep 开关）。 */
static bool power_service_pm_needs_apply(void)
{
    return power_service_target_freq_mhz() != s_applied_freq_mhz
           || power_service_light_sleep_wanted() != s_applied_light_sleep;
}

/* 固定 CPU 频率（esp_pm_configure 强制 max=min=目标值）：
   返回 ESP_OK 成功；CONFIG_PM_ENABLE 未开启时返回 ESP_ERR_NOT_SUPPORTED，
    调用方降级（不调频，其余息屏功能正常）。 */
static esp_err_t power_service_set_cpu_freq(int mhz, bool light_sleep)
{
    const esp_pm_config_t pm_cfg = {
        .max_freq_mhz = mhz,
        .min_freq_mhz = mhz,
        .light_sleep_enable = light_sleep,
    };
    return esp_pm_configure(&pm_cfg);
}

/* 触摸活动回调（LVGL 任务上下文，已持锁）：按下即视为一次用户活动 */
static void power_service_touch_cb(bool pressed, uint16_t tx, uint16_t ty, void *user_ctx)
{
    (void)tx;
    (void)ty;
    (void)user_ctx;
    if (pressed) {
        power_service_note_activity();
    }
}

/* ------------------------------------------------------------------ */

/* 距 deadline_us 还有多少毫秒（已到期返回 0），上限取 UINT32_MAX。 */
static uint32_t power_service_deadline_remain_ms(int64_t deadline_us, int64_t now_us)
{
    if (deadline_us <= now_us) {
        return 0;
    }
    const int64_t delta_ms = (deadline_us - now_us + 999) / 1000;
    if (delta_ms > (int64_t)UINT32_MAX) {
        return UINT32_MAX;
    }
    return (uint32_t)delta_ms;
}

/* 本次等待时长：先按状态取基础心跳，再缩短到下一个自动息屏/暂停关机/低电
   关机截止点，做到"未到点不白醒、到点及时触发"。 */
static uint32_t power_service_next_wait_ms(void)
{
    uint32_t wait_ms = POWER_SVC_TICK_SCREEN_ON_MS;
    if (s_screen_off) {
        wait_ms = power_service_is_playing() ? POWER_SVC_TICK_SCREEN_OFF_PLAY_MS
                                             : POWER_SVC_TICK_SCREEN_OFF_IDLE_MS;
    }
    if (s_screen_off_request) {
        return 0;   /* 表盘超时请求：尽快执行息屏深链 */
    }

    const int64_t now_us = esp_timer_get_time();
    if (!s_screen_off && !s_hold_awake && !s_quiet && !s_clock_locked) {
        const uint32_t timeout_s = s_lyrics_showing
                                       ? config_store_get_lyrics_timeout_s()
                                       : config_store_get_screen_off_s();
        if (timeout_s != 0) {
            const int64_t deadline = s_last_activity_us
                                     + (int64_t)timeout_s * 1000000LL;
            const uint32_t rem = power_service_deadline_remain_ms(deadline, now_us);
            if (rem < wait_ms) {
                wait_ms = rem;
            }
        }
    }
#if PAUSE_SHUTDOWN_MIN > 0
    if (s_prev_paused && !s_quiet) {
        int64_t start_us = s_pause_start_us;
        if (s_last_activity_us > start_us) {
            start_us = s_last_activity_us;
        }
        const int64_t deadline = start_us
                                 + (int64_t)PAUSE_SHUTDOWN_MIN * 60 * 1000000LL;
        const uint32_t rem = power_service_deadline_remain_ms(deadline, now_us);
        if (rem < wait_ms) {
            wait_ms = rem;
        }
    }
#endif
    if (!s_quiet && s_low_bat_since_us != 0) {
        const int64_t deadline = s_low_bat_since_us
                                 + (int64_t)LOW_BAT_SHUTDOWN_SEC * 1000000LL;
        const uint32_t rem = power_service_deadline_remain_ms(deadline, now_us);
        if (rem < wait_ms) {
            wait_ms = rem;
        }
    }
    return wait_ms;
}

/* 守护任务：亮屏且距最近活动超过配置时长 → 自动息屏；
   另有两条自动关机策略（低电、息屏且不在播放超时），见下方常量与检查函数。 */
static void power_service_task(void *arg)
{
    (void)arg;
    battery_info_t binfo;
    s_task_handle = xTaskGetCurrentTaskHandle();
    while (true) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(power_service_next_wait_ms()));

        /* 时钟表盘显示满 15 分钟请求熄屏：在这里执行深链（挂起 LVGL 等），
           保持锁屏状态不变（s_clock_locked 仍为 true）。 */
        if (s_screen_off_request) {
            s_screen_off_request = false;
            ESP_LOGI(TAG, "clock display timeout, screen off (stay locked)");
            power_service_screen_off();
        }

        /* 每个周期只读一次 AXP2101 快照，下面低电判断、电池健康保护、
           暂停自动关机共用它，避免一秒内重复访问 I²C。 */
        memset(&binfo, 0, sizeof(binfo));
        const bool read_ok = (battery_read_info(&binfo) == ESP_OK) && binfo.available;

        /* 电池健康保护（限充）：传入本周期快照，**保持保护生效**（阈值在
           battery.h，本处不复述）；保护关闭时快速返回。 */
        battery_health_protection_tick(read_ok ? &binfo : NULL);

        /* 低电自动关机：电量 < 5% 且未充电**持续** 60s → PMU 真关机。
           条件一旦断开（插上充电器/电量回升/读数不可用）立即清零，
           保证是"持续低电"才关，不被瞬时抖动误触发。
           ⚠ 息屏播放中同样生效：电池过放比"夜里被关机"更不可接受。 */
        const bool low = !s_quiet && read_ok
                         && binfo.percent != 0xFF
                         && binfo.percent < LOW_BAT_SHUTDOWN_PERCENT
                         && !binfo.vbus_present && !binfo.charging;
        const int64_t now_us = esp_timer_get_time();
        if (low) {
            if (s_low_bat_since_us == 0) {
                s_low_bat_since_us = now_us;
            } else if (now_us - s_low_bat_since_us
                       >= (int64_t)LOW_BAT_SHUTDOWN_SEC * 1000000LL) {
                ESP_LOGW(TAG, "battery %u%% and not charging for %d s, shutting down",
                         (unsigned)binfo.percent, LOW_BAT_SHUTDOWN_SEC);
                s_low_bat_since_us = 0;
                fake_shutdown_enter();
            }
        } else {
            s_low_bat_since_us = 0;
        }

        /* 息屏且不在播放超时自动关机（S3 的"暂停超时伪关机"在 S31 上回归，
           写法同 S3，触发按 S31：AXP2101 PMU 真关机；充电中不触发） */
        power_service_check_pause_shutdown(read_ok ? &binfo : NULL);

        /* 兜底核对目标频率与 light sleep 策略；正常状态变化已由通知立刻
           处理，心跳主要覆盖低电/定时/异常遗漏。 */
        if (s_screen_off && power_service_pm_needs_apply()) {
            power_service_apply_freq();
        }

        /* 息屏超时：仅亮屏时检查（息屏期间只允许按键唤醒）；被 hold_awake
           抑制时（网络对时/长流程）跳过，避免进度界面中途黑屏。
           歌词层显示期间改用歌词专用超时（默认 10 分钟），避免看歌词时
           30 秒就黑屏；其它情况仍用普通屏幕超时。 */
        if (!s_screen_off && !s_hold_awake && !s_quiet && !s_clock_locked) {
            uint32_t timeout_s = s_lyrics_showing
                                     ? config_store_get_lyrics_timeout_s()
                                     : config_store_get_screen_off_s();
            if (timeout_s != 0
                    && now_us - s_last_activity_us
                       >= (int64_t)timeout_s * 1000000LL) {
                power_service_auto_off_cb_t cb = s_auto_off_cb;
                if (cb != NULL) {
                    /* 普通无操作超时：不直接息屏，先进入时钟表盘（锁屏）。
                       回调只设标志，由表盘定时器在 LVGL 任务里显示。 */
                    ESP_LOGI(TAG, "no activity for %u s, enter clock face",
                             (unsigned)timeout_s);
                    s_last_activity_us = esp_timer_get_time();
                    cb();
                } else {
                    ESP_LOGI(TAG, "no activity for %u s, auto screen off%s",
                             (unsigned)timeout_s,
                             s_lyrics_showing ? " (lyrics showing)" : "");
                    power_service_screen_off();
                }
            }
        }
    }
}

void power_service_init(void)
{
    static bool inited = false;
    if (inited) {
        return;
    }

    /* 1. 初始固定 320MHz（亮屏状态）。
          ⚠ esp_pm_configure 依赖 CONFIG_PM_ENABLE=y（见 sdkconfig.defaults）；
未开启时返回 ESP_ERR_NOT_SUPPORTED，此处降级：不调频，其余功能正常。 */
    power_service_apply_freq();
    ESP_LOGI(TAG, "esp_pm ready: screen on=%d MHz, screen off=%d MHz "
                  "(+%d MHz per BT audio / hi-res playback), fixed, "
                  "auto light sleep only in idle screen-off state",
             PM_CPU_FREQ_ON_MHZ, PM_CPU_FREQ_OFF_MHZ, PM_CPU_FREQ_STEP_MHZ);

    /* 低功耗态唤醒源：下键 GPIO61 与上键 AXP2101 INT（GPIO49）都用低电平唤醒
       （参考 G:\bug.txt，IDF 自动 light sleep 支持）。GPIO49 的中断现在是低电平
       触发：ISR 入口先关中断，AXP 事件任务清完 IRQ 状态且线变高后重开，避免
       按住期间反复中断；按键任务在活跃期仍会调用 axp2101_poll_key_irq() 补读。 */
    esp_err_t wake_err = gpio_wakeup_enable(GPIO_NUM_61, GPIO_INTR_LOW_LEVEL);
    if (wake_err == ESP_OK) {
        wake_err = gpio_wakeup_enable(AXP2101_INT_GPIO, GPIO_INTR_LOW_LEVEL);
    }
    if (wake_err == ESP_OK) {
        wake_err = esp_sleep_enable_gpio_wakeup();
    }
    if (wake_err != ESP_OK) {
        ESP_LOGW(TAG, "light sleep GPIO wake config failed: %s",
                 esp_err_to_name(wake_err));
    }

    /* 2. 状态互斥锁 */
    s_mux = xSemaphoreCreateMutex();
    assert(s_mux);

    /* 3. 活动计时基准：从初始化时刻起算（开机后无操作超时从此刻开始） */
    s_last_activity_us = esp_timer_get_time();

    /* 4. 订阅触摸活动：按下算一次活动（复用 LVGL indev 轮询，无额外轮询） */
    lvgl_port_register_touch_cb(power_service_touch_cb, NULL);

    /* 5. 守护任务（自动息屏）
       ⚠ 栈放 **PSRAM**（task_create_psram_stack，失败自动回退内部 RAM）：
       开机末期内部 RAM 已接近耗尽（实测内部空闲仅约 4.5KB、DMA 约 2KB），
       3KB 栈的内部 RAM 分配会失败（"create power service task failed"），
       导致自动息屏/自动关机全部失效。本任务按状态心跳唤醒、只做超时判断与
       浅投递（深链已交给 deep_worker），PSRAM 栈的性能影响可忽略。 */
    if (task_create_psram_stack(power_service_task, "power_svc",
                                POWER_SVC_TASK_STACK, NULL,
                                POWER_SVC_TASK_PRIO, &s_task_handle,
                                POWER_SVC_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "create power service task failed (internal free=%u, "
                      "spiram free=%u, stack=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)POWER_SVC_TASK_STACK);
    }

    inited = true;
    ESP_LOGI(TAG, "power service ready (auto screen off after %u s)",
             (unsigned)config_store_get_screen_off_s());
}

/* ============ 息屏/亮屏"重活"（由 deep_worker 大栈任务执行） ============
   原 screen_off/screen_on 的执行体：esp_pm_configure（跨核 CCOMPARE
   同步，历史 2KB 栈实测爆栈）、AMOLED 休眠/唤醒（display_sleep_exit 含
   120ms 等待 + esp_lcd_panel_init 重初始化深链）、lv_refr_now 全屏同步重刷、
   lvgl_port_suspend/resume 等，调用链很深。集中到 deep_worker 任务（8KB 栈）
   执行后，任何调用方（守护任务/按键任务）只需浅投递 + 等待完成；
   deep_worker_call 失败（未初始化/卡死超时）时由调用方就地兜底执行，
   保证屏幕与 LVGL 状态始终一致。 */

/* 息屏重活：AMOLED 休眠 → 挂起 LVGL → 固定 80MHz（蓝牙/高解析时 160MHz） */
static void power_service_do_screen_off(void *arg)
{
    /* 0. 息屏前把"延迟落盘"的亮度/音量写进 NVS：LVGL 任务马上要被挂起，
          而拖动亮度的落盘正是挂在 LVGL 的定时器上（松手也会 flush，但手势
          被中断时会漏）。arg != NULL 表示"经 deep_worker（内部 RAM 栈）执行"，
          只有这个上下文才能写 flash——deep_worker 不可用时调用方会就地兜底
          （power_svc 的栈在 PSRAM，写 flash 会命中 IDF 的关缓存断言），
          故兜底路径传 NULL、跳过本步。 */
    if (arg != NULL) {
        config_store_flush_pending(true);
    }

    /* 1. AMOLED 休眠（DISPOFF + SLEEP IN）：驱动 IC 停止 DC/DC/振荡器/扫描，
           显示 RAM 保留——这是息屏真正的低功耗态（仅亮度 0 时驱动 IC 仍
           满负荷运行，曾是息屏电流大头）。⚠ 命令与 LVGL 刷屏共用 SPI 总线，
           必须持 LVGL 锁。 */
    if (lvgl_port_lock(-1)) {
        display_sleep_enter();
        lvgl_port_unlock();
    }

    /* 2. 挂起 LVGL：停止 tick（LVGL 时间冻结）+ 挂起任务（停止刷屏与触摸轮询）。
          AMOLED 为存储型显示，休眠后屏幕全黑且保持最后帧（RAM 保留），
          唤醒时重新初始化并全屏重刷。 */
#if QCONF_POWER_TRACE
    /* 诊断：这里若 mux=0，说明刚解锁后 LVGL（其它核/低优先级）抢到了锁；
       紧接着的 suspend 会连锁一起冻住 → 下一次 screen_on 永久死等。 */
    ESP_LOGW(TAG, "TRACE screen_off: before suspend, mux=%u (0=LVGL holds)",
             (unsigned)lvgl_port_mux_count());
#endif
    lvgl_port_suspend();
#if QCONF_POWER_TRACE
    ESP_LOGW(TAG, "TRACE screen_off: after suspend, mux=%u (0=held/frozen)",
             (unsigned)lvgl_port_mux_count());
#endif

    /* 3. 固定 CPU 频率：80MHz（蓝牙音频/高解析播放时 160MHz）；满足目标
          低功耗态时同时打开自动 light sleep（见 power_service_light_sleep_wanted） */
    power_service_apply_freq();

    ESP_LOGI(TAG, "screen off: AMOLED sleep in, LVGL suspended, CPU fixed %d MHz%s",
             power_service_target_freq_mhz(),
             s_applied_light_sleep ? " + auto light sleep" : "");
}

/* 亮屏重活：320MHz → 持锁唤醒 AMOLED + 全屏重刷 + 恢复亮度 → resume LVGL */
static void power_service_do_screen_on(void *arg)
{
    (void)arg;
#if QCONF_POWER_TRACE
    ESP_LOGW(TAG, "TRACE screen_on: enter (mux=%u)  ← 若这里永远不返回，就是死锁",
             (unsigned)lvgl_port_mux_count());
#endif
    /* 1. 恢复 CPU 频率 320MHz（先升频再恢复显示，避免显示恢复瞬间系统还在低频） */
    power_service_apply_freq();

    /* 2. 唤醒 AMOLED（SLEEP OUT + 重发完整初始化）并恢复显示：
          ⚠ 必须先于 LVGL resume——休眠中/刚唤醒的面板不能接收刷屏数据；
          ⚠ 实测该面板 SLEEP OUT 后需重新初始化（仅 0x11+DISPON 不亮屏），
          重初始化会重置显示 RAM → 全屏重刷（invalidate + 同步 lv_refr_now，
          此时亮度仍 0 全黑、无闪烁窗口），刷完再恢复用户亮度（与开机
          "全黑启动防白屏"的点亮顺序一致）。全程持 LVGL 锁。 */
    if (lvgl_port_lock(-1)) {
        display_sleep_exit();
        /* 防御：整屏重刷是 LVGL 分配临时图层最多、也最容易暴露越界写的一条
           路径（2026-12 coredump 就发生在这里的 lv_draw_sw_image 之后）。
           screen 为空说明显示对象已异常，跳过重刷而不是解引用空指针。 */
        lv_obj_t *scr = lv_scr_act();
        if (scr != NULL) {
            lv_obj_invalidate(scr);        /* 面板 RAM 已重置：整屏标记脏区 */
            lv_refr_now(NULL);             /* 同步刷出整屏（黑屏中完成） */
        } else {
            ESP_LOGE(TAG, "screen_on: no active screen, skip full refresh");
        }
        display_set_brightness(config_store_get_brightness());  /* 刷完再点亮 */
        lvgl_port_unlock();
    }
#if CONFIG_MEM_TRACE
    /* 重刷后做一次堆完整性自检：越界写若破坏了堆元数据，这里立刻报错，
       而不是等到后面某次毫不相关的分配才炸。只在打开 MEM_TRACE 的 debug
       构建里执行（全堆遍历，耗时几十 ms，不影响正常固件）。 */
    if (!heap_caps_check_integrity_all(true)) {
        ESP_LOGE(TAG, "heap integrity check FAILED after screen-on full refresh");
    }
#endif
#if QCONF_POWER_TRACE
    ESP_LOGW(TAG, "TRACE screen_on: lock released, resuming LVGL (mux=%u)",
             (unsigned)lvgl_port_mux_count());
#endif

    /* 3. 恢复 LVGL 任务与 tick（LVGL 时间从挂起时刻继续，无跳变） */
    lvgl_port_resume();

    ESP_LOGI(TAG, "screen on: LVGL resumed, brightness %u restored, CPU fixed %d MHz",
             (unsigned)config_store_get_brightness(), PM_CPU_FREQ_ON_MHZ);
}

/* 兜底：小栈安全的最小息屏（deep_worker 不可用时）。
   ⚠ 绝不能在这里跑 esp_pm_configure（跨核 CCOMPARE 同步，历史 2KB 栈爆栈），
   也不要写 flash（调用方栈可能在本就紧张的 PSRAM 栈上，写 flash 会命中 IDF
   的关缓存断言）。只做"面板睡眠 + 挂 LVGL"，CPU 维持 320MHz —— 异常路径
   优先保证不崩，功耗让位给安全。 */
static void power_service_do_screen_off_minimal(void)
{
    if (lvgl_port_lock(-1)) {
        display_sleep_enter();
        lvgl_port_suspend();
        lvgl_port_unlock();
    }
}

void power_service_screen_off(void)
{
    /* 短超时取锁：上一个深链卡住时丢弃本次请求，绝不冻结调用方（按键任务） */
    if (s_mux == NULL ||
        xSemaphoreTake(s_mux, pdMS_TO_TICKS(POWER_SVC_MUX_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "screen_off: state mux busy, drop request");
        return;
    }
    if (s_screen_off) {
        xSemaphoreGive(s_mux);
        return;
    }
    s_screen_off = true;

    /* 状态机翻转后，把深链投递给 deep_worker 大栈任务执行并等待完成
       （本调用方只做浅投递，不扛深调用链）；失败（executor 未初始化/
       卡死超时）时走最小兜底，绝不在小栈上跑完整深链。
       ⚠ s_mux 的持有上限：取锁用短超时（POWER_SVC_MUX_TIMEOUT_MS），
       深链期间仍持有以串行化切换（见 SCREEN_SLEEP_AMOLED_OPTIMIZATION.md
       第 5 节时序），但**不会让第二个调用者无限等待**——上一个动作是深链时
       最多等 300ms 就丢弃，避免按键任务被永久冻结。 */
    if (!deep_worker_call(power_service_do_screen_off, (void *)1)) {
        /* ⚠ 兜底不要跑完整深链：esp_pm_configure（跨核 CCOMPARE 同步）在小栈上
           历史实测爆栈，lv_refr_now 更要 12KB。只做最小动作，频率维持 320MHz，
           下一次正常息屏会补上调频（异常路径，概率极低）。 */
        ESP_LOGW(TAG, "deep_worker unavailable, minimal screen off (freq unchanged)");
        power_service_do_screen_off_minimal();
    }
    xSemaphoreGive(s_mux);
    power_service_notify_state_changed();
}

void power_service_screen_on(void)
{
    /* 短超时取锁，理由同 screen_off：宁可丢弃一次切换，也不冻结调用方 */
    if (s_mux == NULL ||
        xSemaphoreTake(s_mux, pdMS_TO_TICKS(POWER_SVC_MUX_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "screen_on: state mux busy, drop request");
        return;
    }
    if (!s_screen_off) {
        xSemaphoreGive(s_mux);
        return;
    }
    s_screen_off = false;

    /* 深链交给 deep_worker 执行（面板重初始化 + 全屏重刷） */
    if (!deep_worker_call(power_service_do_screen_on, NULL)) {
        /* ⚠ 兜底绝不能跑深链：display_sleep_exit 会重初始化面板（深链需 12KB），
           紧接着的 lv_refr_now 全屏重刷正是 2026-12 coredump 的现场
           （deep_worker 在 dispatch 里写坏 task_act）。调用方栈可能只有 3~4KB，
           在 PSRAM 栈上跑必然溢出。这里保持"息屏"状态，让下一次按键在
           deep_worker 恢复后重新走完整亮屏流程。 */
        ESP_LOGE(TAG, "deep_worker unavailable, cannot wake display; keep off, retry later");
        s_screen_off = true;
        xSemaphoreGive(s_mux);
        return;
    }

    /* 重置活动计时：刚亮屏，避免立刻再次自动息屏 */
    s_last_activity_us = esp_timer_get_time();

    xSemaphoreGive(s_mux);
    power_service_notify_state_changed();
}

void power_service_screen_toggle(void)
{
    if (s_screen_off) {
        power_service_screen_on();
    } else {
        power_service_screen_off();
    }
}

bool power_service_is_screen_off(void)
{
    return s_screen_off;
}

void power_service_note_activity(void)
{
    s_last_activity_us = esp_timer_get_time();
}

void power_service_notify_state_changed(void)
{
    TaskHandle_t task = s_task_handle;
    if (task != NULL) {
        xTaskNotifyGive(task);
    }
}

void power_service_set_lyrics_showing(bool on)
{
    if (on == s_lyrics_showing) {
        return;
    }
    /* 先刷新空闲基准，再切状态：守护任务即使恰好在这一拍读，也不会用
       旧时间配新超时。 */
    s_last_activity_us = esp_timer_get_time();
    s_lyrics_showing = on;
    /* 进入/退出歌词显示都从 0 开始计算空闲时间：
       - 进入：完整享受歌词专用超时（默认 10 分钟）；
       - 退出（切页/控制器显示/无歌词曲目）：普通屏幕超时也从 0 开始，
         不会因为之前看歌词积累了很久而立刻黑屏。 */
    ESP_LOGI(TAG, "lyrics display %s (screen timeout %u s)",
             on ? "on" : "off",
             (unsigned)(on ? config_store_get_lyrics_timeout_s()
                           : config_store_get_screen_off_s()));
    power_service_notify_state_changed();
}

void power_service_set_hold_awake(bool hold)
{
    if (hold) {
        /* 置位时同时刷新计时基准：否则守护任务下次醒来仍按旧时间判超时 */
        s_last_activity_us = esp_timer_get_time();
    }
    s_hold_awake = hold;
    power_service_notify_state_changed();
}

uint32_t power_service_get_idle_sec(void)
{
    int64_t idle_us = esp_timer_get_time() - s_last_activity_us;
    if (idle_us < 0) {
        idle_us = 0;
    }
    return (uint32_t)(idle_us / 1000000);
}

void power_service_perf_set(power_perf_req_t req, bool on)
{
    if (req < 0 || req >= POWER_PERF_COUNT) {
        return;
    }
    static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    const uint32_t bit = 1u << (unsigned)req;
    uint32_t before;
    taskENTER_CRITICAL(&mux);
    before = s_perf_mask;
    if (on) {
        s_perf_mask |= bit;
    } else {
        s_perf_mask &= ~bit;
    }
    uint32_t after = s_perf_mask;
    taskEXIT_CRITICAL(&mux);

    if (before != after) {
        if (s_screen_off) {
            /* 熄屏播放中流开始/结束：立即调频（80/160MHz） */
            power_service_apply_freq();
            ESP_LOGI(TAG, "perf req %d -> %d, screen-off freq now %d MHz",
                     (int)req, (int)on, power_service_target_freq_mhz());
        }
        power_service_notify_state_changed();
    }
}

void power_service_refresh_freq(void)
{
    /* 不论当前是否需要改配置，先叫醒守护任务重算心跳/事件 */
    power_service_notify_state_changed();
    if (!s_screen_off || s_quiet) {
        return;   /* 亮屏固定 320MHz；安静模式固定 80MHz */
    }
    if (power_service_pm_needs_apply()) {
        power_service_apply_freq();
    }
}

void power_service_set_quiet_mode(bool on)
{
    if (s_quiet == on) {
        return;
    }
    s_quiet = on;
    if (on) {
        s_low_bat_since_us = 0;
        s_prev_paused = false;
    }
    power_service_apply_freq();
    ESP_LOGI(TAG, "quiet mode %s (freq fixed %d MHz)", on ? "on" : "off",
             power_service_target_freq_mhz());
    power_service_notify_state_changed();
}

void power_service_set_auto_off_cb(power_service_auto_off_cb_t cb)
{
    s_auto_off_cb = cb;
}

void power_service_set_clock_locked(bool locked)
{
    if (s_clock_locked == locked) {
        return;
    }
    s_clock_locked = locked;
    /* 进入/退出锁屏都重置计时与挂起中的自动关机状态，避免刚解锁就立刻
       再次超时/关机。 */
    s_prev_paused = false;
    s_screen_off_request = false;
    s_last_activity_us = esp_timer_get_time();
    ESP_LOGI(TAG, "clock lock %s", locked ? "on" : "off");
    power_service_notify_state_changed();
}

void power_service_request_screen_off(void)
{
    s_screen_off_request = true;
    power_service_notify_state_changed();
}

void power_service_cancel_screen_off_request(void)
{
    s_screen_off_request = false;
    power_service_notify_state_changed();
}
