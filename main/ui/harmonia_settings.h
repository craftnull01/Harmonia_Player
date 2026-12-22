#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Harmonia 系统设置浮层：九宫格与八个功能子页。
 * parent 是 main_ui 的 s_overlay；调用方负责在销毁浮层前调用 cleanup。 */
void harmonia_settings_open(lv_obj_t *parent, void (*on_close)(void));
void harmonia_settings_tick(void);
void harmonia_settings_cleanup(void);

/* Harmonia 全局配色（主界面、浮层、设置共用）：角色 0 纸底、1 次底、2 墨色、
 * 3 信号橙、4 弱文字、5 中间灰、6 近墨。主题切换后写入 uitheme，重启由
 * main_ui_create 重读并整屏重建，确保画布直绘与 LVGL 对象配色一致。 */
uint32_t harmonia_theme_color(uint8_t role);
void harmonia_theme_reload(void);

#ifdef __cplusplus
}
#endif
