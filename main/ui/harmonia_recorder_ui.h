#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 安全飞地「录音机」界面。
 *
 * 界面和音频任务分开：这里只负责 LVGL 对象、交互和定时取状态；
 * 采集/回放的后台任务全部在 core/hardware/audio/harmonia_recorder.c。
 */
void harmonia_recorder_ui_open(void);
bool harmonia_recorder_ui_is_open(void);

/* 立即停止当前任务并关闭界面（切模式/重启前调用）。 */
void harmonia_recorder_ui_shutdown(void);

#ifdef __cplusplus
}
#endif
