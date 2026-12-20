#pragma once

#include <stdbool.h>

#include "core/hardware/display.h"   /* EXAMPLE_LCD_H_RES / _V_RES */
#include "lvgl.h"
#include "ui/list_common.h"          /* UI_CARD_MARGIN_X / UI_STATUS_BAR_H */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file grid_common.h
 * @brief 3×3 九宫格公共构件（播放器「播放设置」页与「更多功能」页共用）
 *
 * 两处界面共用**完全相同的几何**：深灰圆角卡片 + 3×3 等宽格子 + 格内
 * 「48×48 图标区在上 + 一行文字在下」+ 按下黄底。
 * 2026-11 之前 ui/settings_page.c 与 ui/inner_world_ui.c 各抄了一份（常量名
 * 不同、数值相同），改一处必漏另一处；现统一到这里。
 *
 * 几何（460×460 屏幕）：
 *   卡片 y = 状态栏高 46 + 6 = 52，左右/下留 15px 黑边 → 430×393
 *   格子宽 = (430 - 24*2 - 16*2) / 3 = 116
 *   格子高 = (393 - 24*2 - 16*2) / 3 = 104
 *
 * ⚠ 调用方须持 LVGL 锁（LVGL 任务/事件回调/定时器回调内）。
 */

/** 卡片与状态栏下缘的间距（px） */
#define UI_GRID_CARD_GAP_TOP   6

/** 卡片左右/下黑边（px，与列表页同款留白） */
#define UI_GRID_CARD_GAP_SIDE  UI_CARD_MARGIN_X

/** 卡片圆角（px，与列表页一致） */
#define UI_GRID_CARD_RADIUS    30

/** 卡片位置与尺寸（由屏幕尺寸与状态栏高度推导，不要再手写数字） */
#define UI_GRID_CARD_X         UI_GRID_CARD_GAP_SIDE
#define UI_GRID_CARD_Y         (UI_STATUS_BAR_H + UI_GRID_CARD_GAP_TOP)
#define UI_GRID_CARD_W         (EXAMPLE_LCD_H_RES - 2 * UI_GRID_CARD_GAP_SIDE)
#define UI_GRID_CARD_H         (EXAMPLE_LCD_V_RES - UI_GRID_CARD_Y - \
                                UI_GRID_CARD_GAP_SIDE)

/** 网格内留白与格间距（px） */
#define UI_GRID_PAD_TOP        24
#define UI_GRID_PAD_BOT        24
#define UI_GRID_PAD_SIDE       24
#define UI_GRID_GAP            16

/** 格子尺寸（由卡片尺寸推导） */
#define UI_GRID_CELL_W         ((UI_GRID_CARD_W - 2 * UI_GRID_PAD_SIDE - \
                                  2 * UI_GRID_GAP) / 3)
#define UI_GRID_CELL_H         ((UI_GRID_CARD_H - UI_GRID_PAD_TOP - \
                                  UI_GRID_PAD_BOT - 2 * UI_GRID_GAP) / 3)

/** 图标区固定尺寸（px）：各格子图标/文字基线才能对得齐。
 *  ⚠ 只放单行图标。若要"两行文字当图标"，两行 24px NPF 要 64px，得同步改大；
 *    20px 内嵌小字（行高 23）两行 46 < 48 才放得下（见 settings_page.c 注释）。 */
#define UI_GRID_ICON_W         48
#define UI_GRID_ICON_H         48

/** 按下（pressed）时的黄色高亮（= 全局强调色） */
#define UI_GRID_PRESS_COLOR    lv_color_hex(0xFFC000)

/**
 * @brief 创建九宫格的深灰圆角卡片（周围黑色留边），返回卡片对象
 *
 * 卡片本身不可点、不可滚动，只作背景；格子放在 `ui_grid_create(card)` 里。
 */
lv_obj_t *ui_grid_card_create(lv_obj_t *parent);

/**
 * @brief 在卡片内创建 3 列 flex 换行容器（填满卡片，含内边距与格间距）
 */
lv_obj_t *ui_grid_create(lv_obj_t *card);

/**
 * @brief 创建一个格子：默认透明无边框，按下黄底，内容纵向居中排列
 * @return 格子对象（调用方自行挂 LV_EVENT_CLICKED 等事件）
 */
lv_obj_t *ui_grid_cell_create(lv_obj_t *grid);

/**
 * @brief 在格子里加图标（自动包一层固定 48×48 图标区，保证各格对齐）
 * @param icon 图标文字：LV_SYMBOL_*（配 Montserrat）或 NPF 的 ICON_* PUA 字形
 * @param font 图标字体（LV_SYMBOL_* 用 &lv_font_montserrat_24，ICON_* 用 UI_SYSTEM_FONT）
 * @return 图标 label 句柄（需要动态换图标时用，否则可忽略）
 */
lv_obj_t *ui_grid_cell_icon(lv_obj_t *cell, const char *icon,
                            const lv_font_t *font);

/**
 * @brief 在格子里加一行文字（系统字体 24px 中文）
 * @param text         文字内容（可后续用 lv_label_set_text 更新）
 * @param letter_space 字间距（px）：文字比格子宽时用负数收进去（0 = 默认）
 * @return 文字 label 句柄
 */
lv_obj_t *ui_grid_cell_text(lv_obj_t *cell, const char *text,
                            lv_coord_t letter_space);

/**
 * @brief 在格子里加一行"状态文字"（不设内容，由调用方填）
 * @param ascii true = 纯 ASCII/数字（用内置 Montserrat，紧凑）；
 *              false = 可能出现中文（必须用系统字体，内置字体没有中文字形）
 * @return 文字 label 句柄
 */
lv_obj_t *ui_grid_cell_status(lv_obj_t *cell, bool ascii);

/**
 * @brief 把整个格子置灰/恢复（禁用态视觉：50% 不透明度）
 *
 * 只改视觉，**不清 CLICKABLE**：调用方通常仍想收到点击并弹提示
 * （"已进入某模式，切换需要重启"）。
 */
void ui_grid_cell_set_dimmed(lv_obj_t *cell, bool dimmed);

#ifdef __cplusplus
}
#endif
