#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file inner_world_app.h
 * @brief 「飞地」分支的启动流程（单固件双域，2026-11-24 起）
 *
 * 原来的"WiFi 对时固件"升级成飞地：除了对时还提供 **USB 传歌**（把 SD 卡当
 * U 盘连电脑）。交互域（播放器）里需要网络或需要独占 SD 卡的功能，统一弹
 * 「该功能需要前往「飞地」完成…」，确认后写 RTC `RAM_byte(0x03)` 的
 * bit1:0 = 0b01 并重启，`app_main` 读到这一位就进本分支。
 *
 * 关键机制：
 *   · 请求位是**一次性**的：`app_main` 分派前已清 0，所以飞地内任何意外
 *     复位/断电都回交互域，绝不会卡在飞地反复重启；
 *   · 合并固件后两个运行域在同一个 app 里（`factory`），"切运行域"只是写 RTC 一位
 *     （0 次 flash 擦写），重启即生效。
 *
 * 2026-11-16 起飞地也有完整的电源行为：deep_worker + power_service +
 * button_service（自动息屏 / 息屏未充电超时关机 / 上键长按关机 / 限充 tick）。
 *
 * 完整方案见 ideas_and_exps/MERGED_FIRMWARE.md（合并后）与 INNER_WORLD.md（历史）。
 */

/**
 * @brief 飞地分支入口（由 main.c 的 app_main 在读到运行域请求位时调用）
 *
 * 初始化顺序：config_store → deep_worker → display → LVGL → 字体 → 触摸 →
 * PMU/RTC(清启动标志)/SD → 创建飞地界面 → 点亮屏幕 → 按键 + 电源服务。
 * 返回后 LVGL 任务继续渲染，功能由用户点击驱动。
 */
void inner_world_app_run(void);

#ifdef __cplusplus
}
#endif
