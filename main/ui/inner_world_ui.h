#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file inner_world_ui.h
 * @brief 「更多功能」界面（开发期称"里世界"）：两页左右滑动
 *
 * 2026-11 新增，2026-11 重构为两页（FUTURE_PLAN 第 59 点）：
 *   - **第 1 页（功能页）**：播放器同款状态栏 + 3×3 九宫格 ——
 *       2 USB传歌 / 4 USB声卡 / 9 回到播放器
 *   - **第 2 页（播放页）**：默认封面 + 顶部标题栏 + 底部控制栏
 *       （见 ui/inner_world_play.h），供 USB 声卡模式使用。
 *
 * 进入 USB 声卡后：切到第 2 页，第 1 页除「回到播放器」以外的格子全部置灰，
 * 点它们只弹 Toast（"已进入X，切换需要重启回到播放器"）—— 因为 DAC 模式
 * 要独占外设，切换只能靠重启。
 *
 * 2026-11-24 起表里世界二合一（同一个 app，开机按 RTC 字节选分支，见
 * ideas_and_exps/MERGED_FIRMWARE.md）：播放器在第 4 页「更多功能」里确认后重启
 * 进本分支；点「回到播放器」确认后重启回去（世界请求位在开机分派时就被清 0，
 * 任何重启都回播放器；见 core/system/fw_switch.h）。
 *
 * ⚠ 界面文字里不出现"里世界/表世界"（那是开发期叫法）：顶部标题是
 *   「更多功能」，返回按钮是「回到播放器」。
 * ⚠ 全部接口须在 LVGL 任务/持锁上下文调用。
 */

/** 当前占用的"模式"（决定第 1 页哪些格子可用） */
typedef enum {
    IW_MODE_NONE = 0,   /**< 未进入任何模式（只偶尔用 USB传歌） */
    IW_MODE_UAC,        /**< USB 声卡（UAC2）已启动 */
    IW_MODE_MSC,        /**< USB 传歌（MSC）已启动：有自己的全屏界面，不切第 2 页 */
} iw_mode_t;

/** @brief 创建「更多功能」界面（只建一次；重复调用无操作） */
void inner_world_ui_create(void);

/** @brief 回到第 1 页（功能页）并置于最前：USB 传歌失败/退出时用 */
void inner_world_ui_show(void);

/** @brief 界面是否正在显示 */

/**
 * @brief 切换当前模式（进入/退出 DAC 模式）
 *
 * 进入 IW_MODE_UAC 时：禁用第 1 页其它格子并切到第 2 页；
 * 回到 IW_MODE_NONE 时：恢复格子并切回第 1 页（启动失败时用）。
 * 重复设置同一模式为空操作。
 */
void inner_world_ui_set_mode(iw_mode_t mode);

/** @brief 当前模式 */

/** @brief 弹「回到播放器」确认框（九宫格第 9 格与播放页按钮共用） */
void inner_world_ui_request_restart(void);

#ifdef __cplusplus
}
#endif
