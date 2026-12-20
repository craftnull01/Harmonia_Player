#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 下拉通知栏（控制中心，全屏面板）
 *
 * 布局（自上而下）：
 *   - 顶部 69px 状态信息区：左=时间（调音量时临时改显音量）、右=电量，
 *     与主状态栏（ui/status_bar.c）数据同步（不含中央页面名称）；
 *   - 中间内容区：左中右三列——
 *       左列：蓝牙开关（点击开/关，长按弹设备列表）+ 设置按钮（打开设置菜单）；
 *       中列：亮度竖条（iOS 风格深灰圆角容器 + 贴边浅灰填充条 + 橙色图标
 *             叠于条上；0~255 无上限可直接滑到最大，下限 16 防全黑看不清，
 *             每滑动 5px 调整 1%）；
 *       右列：音量竖条（同样式 + 蓝色喇叭图标；每滑动 20px 调整 1 档；
 *             上滑受 24 档上限保护，当前 ≥24 档时上滑不再增加、只有下滑减少）；
 *   - 底部 69px 上拉把手（手势区 + 视觉提示）。
 *
 * 顶部下拉/底部上拉的手势拖拽与展开/收起动画由 LVGL 触摸事件驱动
 * （复用 indev 触摸数据，无独立轮询任务）。
 *
 * 两处使用（2026-11 更多功能页复用同一份实现）：
 *   - 播放器（表世界）：音量作用于播放器音量（配置槽位 / 蓝牙设备记忆）；
 *   - 更多功能（里世界）：**蓝牙开关与设置按钮禁用**（没有 Source 蓝牙栈、也没有
 *     设置菜单），音量作用于**当前 DAC 档位**（蓝牙接收时同步 AVRCP 绝对音量）。
 *   差异全部由 notif_cfg_t 表达，代码只有一份。
 */

/**
 * @brief 控制中心的两处个性化配置（不传 = 播放器默认行为）
 */
typedef struct {
    /**
     * true = 更多功能页模式：
     *   · 蓝牙开关 / 设置按钮置灰，点击只弹 Toast；
     *   · 音量竖条改用下面的 volume_* 回调（DAC 档位）。
     */
    bool dac_mode;

    /** 读取当前音量档位（NULL = audio_get_volume_level()） */
    uint8_t (*volume_get)(void);

    /**
     * 应用音量（拖动中每跨一档调一次，**不要在这里写 NVS**）
     * NULL = 播放器默认（audio_set_volume_level + 配置槽位/蓝牙设备记忆）
     */
    void (*volume_set)(uint8_t level);

    /**
     * 松手/静默后落盘（NULL = 只做 config_store_flush_pending(true)）
     *
     * ⚠ 亮度落盘始终由 config_store_flush_pending 完成，本回调只负责
     *    "音量写哪个 NVS 键"。
     */
    void (*volume_flush)(void);
} notif_cfg_t;

/**
 * @brief 创建下拉控制中心
 * @param status_bar 顶部状态栏句柄（面板收起时在其上接收下拉手势）
 * @param cfg        个性化配置；NULL = 播放器默认
 */
void notification_panel_create(lv_obj_t *status_bar, const notif_cfg_t *cfg);

#ifdef __cplusplus
}
#endif
