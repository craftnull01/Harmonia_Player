// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-FileCopyrightText: 2026 sAkura-IO
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file power_service.h
 * @brief 电源服务（息屏/亮屏管理 + 无操作自动息屏）
 *
 * 本模块汇聚"电源相关状态机与后台守护"：
 * - 息屏 = 屏幕全黑（亮度 0）+ 挂起 LVGL（停止刷屏、触摸轮询与 LVGL 时间）
 *          + CPU 固定频率（esp_pm_configure 强制 max=min）：基础 80MHz，
 *            蓝牙音频或采样率 >48k 的播放提到 160MHz（两条同时成立仍 160）。
 *          仅当交互域、息屏、未播放、非安静模式、无性能需求且蓝牙关闭时，
 *          才额外打开自动 light sleep（tickless idle）；其余状态固定频率并禁用
 *          light sleep。下键 GPIO61 与上键 AXP2101 INT（GPIO49）都配低电平
 *          唤醒；按键任务空闲阻塞、活跃期才 20ms 轮询（见 button_service）。
 *   亮屏 = CPU 恢复 320MHz + 恢复 LVGL + 恢复用户配置亮度。
 *   ⚠ 不用 DFS 动态调频（实测释放频率锁后空闲期降频不明显），改为直接固定
 *   频率；高解析/蓝牙的提升档只在息屏时生效。
 * - 无操作（按键/触摸）超时自动息屏（config_store 的 screen_off_s，默认 30s）
 * - **息屏且不在播放（暂停 / 停止）持续 `CONFIG_PAUSE_AUTO_SHUTDOWN_MIN`
 *   分钟（默认 10）→ AXP2101 PMU 真关机**（2026-11 由 S3 的"暂停超时伪关机"
 *   恢复而来；充电中不触发，避免插着电自动关机）。计时期间任何按键/触摸
 *   都会重置倒计时；时钟锁屏下仅暂停播放 + 黑屏时启用该规则。
 * - 低电量持续 60 秒（<5% 且未充电）→ AXP2101 真关机
 *
 * ⚠ S31 的关机一律是 AXP2101 **真断电**（`fake_shutdown` 写 `0x10[0]=1`），
 *   不是 S3 的 deepsleep 伪关机；关机后按电源键 / 插充电器开机。
 *
 * 入口：
 * - 手动息屏/亮屏：双键同时按下（BUTTON_EVENT_BOTH），见 ui/key_handler；
 *   亮屏时双键进入时钟锁屏，息屏时双键亮屏（锁屏中见 key_handler 说明）
 * - 自动息屏：由本模块后台任务（power_svc，Core1 按状态心跳唤醒：亮屏 5 秒、
 *   息屏播放 30 秒、息屏待机 60 秒；状态变化会立即任务通知唤醒）检测
 *
 * 息屏期间的行为（见 ui/key_handler）：
 * - A 键短按 = 播放/暂停；B 键短按 = 下一曲；B 键长按 = 上一曲；
 * - A 键长按 = 先亮屏再关机（显示「正在关机...」，保存后由 PMU 断电）；
 * - 双键同时按下 = 亮屏。
 *
 * 依赖：lvgl_port（挂起/恢复）、display（亮度）、esp_pm（固定频率）、
 *       config_store（超时配置）、battery（电池健康保护 tick）、
 *       fake_shutdown（关机，S31 = AXP2101 软关机）。
 *       需在 lvgl_port_init 之后调用 power_service_init。
 */

/**
 * @brief 初始化电源服务：固定 CPU 频率 320MHz、订阅触摸活动、启动
 *        后台守护任务（无操作超时自动息屏）
 *
 * CONFIG_PM_ENABLE 未开启时降级：不调频，其余功能（全黑 + 挂起 LVGL）仍正常。
 * 同时登记 GPIO61（下键）与 GPIO49（上键 AXP IRQ）低电平唤醒源；
 * 自动 light sleep 由 power_service_light_sleep_wanted() 门控。
 * 可重复调用（幂等）。
 */
void power_service_init(void);

/** @brief 息屏（全黑 + 挂起 LVGL + CPU 固定 80MHz，满足条件时自动 light sleep）。
 *         已息屏时直接返回。
 *         线程安全：内部持状态互斥锁，可从按键任务/守护任务调用。 */
void power_service_screen_off(void);

/** @brief 亮屏（恢复亮度 + 恢复 LVGL + CPU 恢复 320MHz）。未息屏时直接返回。
 *         线程安全。亮屏后重置"最近活动时间"，避免立刻再次自动息屏。 */
void power_service_screen_on(void);

/** @brief 息屏/亮屏切换（双键同时按下调用） */
void power_service_screen_toggle(void);

/** @brief 当前是否处于息屏状态 */
bool power_service_is_screen_off(void);

/**
 * @brief 记录一次用户活动（按键/触摸），刷新自动息屏的计时基准
 *
 * 任意线程可调用（内部只写一个 int64 时间戳）。息屏状态下调用也会刷新
 * 计时，但息屏时守护任务跳过息屏检查，无副作用；亮屏时会自动重置。
 */
void power_service_note_activity(void);

/**
 * @brief 歌词层当前是否正在显示（决定自动息屏使用哪一档超时）
 *
 * 由 `ui/now_playing_lyrics.c` 在可见性状态变化时调用；内部只在 true/false
 * 真正切换时动作：
 *   - 切换时把空闲计时从 0 重新开始（进入歌词显示、退出到无歌词界面都重置）；
 *   - true  → 自动息屏用 `config_store_get_lyrics_timeout_s()`（默认 10 分钟）；
 *   - false → 自动息屏用 `config_store_get_screen_off_s()`（默认 30 秒）。
 *
 * 任意任务可调用（只写一个 volatile bool + 时间戳）。重复调用同一值无副作用，
 * 因此 UI 可以每个 timer tick 调用。
 */
void power_service_set_lyrics_showing(bool on);

/**
 * @brief 距最近一次用户活动的空闲秒数（无操作已持续多久）
 *
 * 供 UI 复用"空闲计时"实现挂机行为（如正在播放页挂机 10 秒自动隐藏
 * 标题栏/控制栏）。任意线程可调用。
 */
uint32_t power_service_get_idle_sec(void);

/**
 * @brief 暂时禁止"无操作自动息屏"（按住唤醒），用于 USB 传歌等长流程
 *
 * true = 保持亮屏（内部同时刷新活动时间，避免刚置位就超时），直到调用方
 * 置回 false。仅影响自动息屏，手动息屏/双键锁屏不受影响。
 *
 * ⚠ 这是"抑制"而不是"重置计时"：长流程期间没有触摸活动，单靠
 *   note_activity() 只能撑过一个超时周期。
 */
void power_service_set_hold_awake(bool hold);

/**
 * @brief 播放线程的"性能需求"（2026-11，蓝牙音频用）
 *
 * 熄屏时基础频率 80MHz；蓝牙 A2DP 输出要做**重采样 + EQ + SBC/AAC 编码**，
 * 80MHz 实测会卡顿/掉音。播放线程（bt_audio）在流开始时声明
 * POWER_PERF_BT_AUDIO，熄屏频率 +80MHz（160MHz）；流挂起/停止时撤销。
 * 高解析播放（采样率 >48k）由 power_service 自己按 audio_get_fs() 叠加，
 * 不需要外部声明。
 *
 * 说明：这是"多路需求取并集"的简化实现——任何一个请求处于 on 状态就 +80MHz；
 * 亮屏始终 320MHz，不受影响。任意任务可调用，内部线程安全。
 */
typedef enum {
    POWER_PERF_BT_AUDIO = 0,   /* 蓝牙音频（重采样 + SBC/AAC 编码 / 接收解码） */
    POWER_PERF_USB_AUDIO,      /* USB 声卡（UAC 接收 + EQ + I2S，2026-11） */
    POWER_PERF_COUNT
} power_perf_req_t;

/**
 * @brief 置位/清除一个性能需求
 *
 * @param req 需求类别（见 power_perf_req_t）
 * @param on  true = 需要更高性能；false = 撤销
 */
void power_service_perf_set(power_perf_req_t req, bool on);

/**
 * @brief 播放采样率/播放状态/蓝牙等变化后立即刷新息屏频率与 light sleep 策略
 *
 * 「低采样率 → 高采样率」切歌或开始/暂停时，本函数立即按当前状态重算并
 * 切换，同时任务通知唤醒守护任务（重新计算下一次心跳）。息屏下立即应用；
 * 亮屏（固定 320MHz）/ 安静模式（固定 80MHz）仍会通知但不会改配置。
 * 任意任务可调用，内部线程安全。
 */
void power_service_refresh_freq(void);

/**
 * @brief 通知电源守护任务：电源相关状态已变化，立即重新评估
 *
 * 用于 VBUS 插拔 / 电量低告警中断、蓝牙开关、息屏/亮屏请求等事件；只做
 * xTaskNotifyGive，不阻塞也不读 I²C。任意任务/中断后回调可调用（任务上下文）。
 */
void power_service_notify_state_changed(void);

/**
 * @brief 进入/退出"安静模式"（蓝牙不断电的伪关机）
 *
 * 进入后：CPU 固定 80MHz、不再执行低电自动关机与自动息屏检查（低电/超时
 * 由 quiet_mode 自己的监控任务按 15%/12h 规则处理），避免与 fake_shutdown
 * 的亮屏提示流程冲突。
 */
void power_service_set_quiet_mode(bool on);

/* ------------------------------------------------------------------ */
/* 时钟表盘（锁屏）联动                                               */
/* ------------------------------------------------------------------ */

/**
 * @brief 屏幕超时到达时自动调入时钟表盘的回调（而非直接息屏）
 *
 * 由 ui/app.c 在创建完表盘后注册为 watchface_request_lock。回调在
 * power_service 守护任务上下文执行，只应设置线程安全标志（请求锁屏），
 * 不得直接做 LVGL 操作或深链调用。
 */
typedef void (*power_service_auto_off_cb_t)(void);

/** @brief 注册屏幕超时回调；传 NULL 恢复原来的"直接息屏"行为 */
void power_service_set_auto_off_cb(power_service_auto_off_cb_t cb);

/**
 * @brief 通知是否处于时钟锁屏状态（显示或自动熄屏后都算锁屏）
 *
 * 锁屏期间：
 * - 无操作超时检查跳过（表盘自己管理显示计时：正常 15 分钟 / 暂停 10 分钟后熄屏）；
 * - 息屏自动关机只在**暂停播放 + 黑屏**时按正常规则计时（暂停进入时钟显示
 *   10 分钟 → 息屏 → 再 10 分钟自动关机）；非暂停的锁屏黑屏跳过；
 * - 双键由 key_handler 拦截用于进/出锁屏（息屏锁屏时双键先亮屏）。
 */
void power_service_set_clock_locked(bool locked);

/**
 * @brief 请求熄屏（只置标志，由守护任务下一拍执行深链，任意线程可调用）
 *
 * 供时钟表盘显示超时使用（正常 15 分钟 / 暂停 10 分钟）：不能从 LVGL 任务直接调
 * power_service_screen_off()（会等待 deep_worker 且期间持锁）。
 */
void power_service_request_screen_off(void);

/**
 * @brief 撤销尚未执行的熄屏请求（表盘显示超时后又有用户操作时调用）
 *
 * 只清除 s_screen_off_request 标志；若守护任务已经实际熄屏，则由调用方
 * 通过 power_service_screen_on() 亮屏。任意线程可调用。
 */
void power_service_cancel_screen_off_request(void);

#ifdef __cplusplus
}
#endif
