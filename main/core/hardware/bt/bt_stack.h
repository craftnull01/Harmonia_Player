// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_gap_bt_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file bt_stack.h
 * @brief 经典蓝牙协议栈底座（控制器 + Bluedroid + GAP + A2DP Source profile 初始化）
 *
 * 2026-12 删除飞地蓝牙接收（A2DP Sink）后，本工程只保留交互域的
 * A2DP Source + AVRCP CT 角色：播放器把音频发给蓝牙耳机。
 *
 * 这里只做**底座**（栈生命周期 + GAP 公共处理：配对确认 / legacy PIN /
 * 扫描模式），A2DP/AVRCP 的业务回调、状态机、命令队列由 `bt_service.c` 负责。
 *
 * ⚠ 关闭顺序纪律（踩坑记录）：AVRCP CT 必须先于 A2DP profile deinit，
 *   且必须等到 A2DP 的 DEINIT_SUCCESS（资源真正释放）后才能关闭 Bluedroid。
 *   否则残留的 deinit 标志会让下次注册回调/profile init 返回
 *   ESP_ERR_INVALID_STATE，表现为"关一次蓝牙就再也连不上"或开关失效
 *   （详见 bt_stack_stop 注释）。
 */

/** 蓝牙广播名（交互域耳机列表显示同名） */
#define BT_STACK_DEVICE_NAME "Harmonia_Player"

/** 钩子：协议栈公共事件由 bt_stack 处理，下面的额外事件转发给业务策略 */
typedef struct {
    /**
     * 在 A2DP profile init **之前**调用：策略在这里注册
     * `esp_a2d_register_callback` / `esp_a2d_source_register_data_callback` /
     * `esp_avrc_ct_register_callback`。顺序与拆分前完全一致（先注册回调、
     * 再 init profile）。
     */
    esp_err_t (*register_callbacks)(void);

    /**
     * GAP 事件（只转发策略关心的：DISC_RES / DISC_STATE_CHANGED / AUTH_CMPL /
     * READ_RSSI_DELTA）。可以为 NULL。
     */
    void (*on_gap_event)(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);
} bt_stack_hooks_t;

/**
 * @brief 启动协议栈并初始化 A2DP Source 的 profile（同步，阻塞数百 ms）
 *
 * 已启动时直接返回 ESP_OK（幂等）。
 *
 * @param hooks 事件钩子（可 NULL；内部只保存指针，须指向静态生命周期对象）
 * @return ESP_OK 成功；其它为控制器/Bluedroid/回调/profile 初始化失败
 */
esp_err_t bt_stack_start(const bt_stack_hooks_t *hooks);

/**
 * @brief 关闭协议栈（先 deinit 角色 profile 并等其真正完成，再关 Bluedroid/控制器）
 *
 * 幂等。调用前调用方应断开 A2DP 链路（本函数不主动断，避免误拆别人的连接）。
 */
void bt_stack_stop(void);

/** @brief 协议栈是否已就绪 */

/** @brief 设置本地蓝牙名（默认 BT_STACK_DEVICE_NAME） */
void bt_stack_set_device_name(const char *name);

/**
 * @brief 设置扫描模式（可连接 / 可被发现）
 *
 * 内部会检查栈是否就绪；未就绪时静默忽略。语义与 esp_bt_gap_set_scan_mode
 * 一致：conn = 允许别人 page 我们（已配对设备回连），disc = 能被搜索到。
 */
void bt_stack_set_scan_mode(bool connectable, bool discoverable);

/**
 * @brief 音量档（0~30）→ AVRCP 绝对音量（0~127）
 *
 * 满范围映射（1 档 = 1/127、30 档 = 127/127）。Source 用它告诉耳机音量。
 */
uint8_t bt_stack_level_to_absvol(uint8_t level);

/** @brief AVRCP 绝对音量（0~127）→ 音量档（0~30），反向映射 */
uint8_t bt_stack_absvol_to_level(uint8_t vol127);

#ifdef __cplusplus
}
#endif
