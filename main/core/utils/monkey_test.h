// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file monkey_test.h
 * @brief 虚拟触摸输入模拟（monkey test）
 *
 * 开机后自动执行 3 轮手势：
 *   ① 左滑（手指左→右）→ 切到上一页 tab 1（歌曲列表，列表渲染压力最大）
 *   ② 右滑（手指右→左）→ 回 tab 2 正在播放
 *   ③ 下拉 → 展开通知栏
 *   ④ 上推 → 收回通知栏
 *
 * 用途：UI 压力测试 / 崩溃复现（例如默认封面 RGB565 调查里，带操作负载时
 * 更容易复现 XIP .rodata 的 access fault，见
 * ideas_and_exps/DEFAULT_COVER_RGB565_INVESTIGATION.md §7）。
 *
 * 由 quickconfig `MONKEY_TEST` 控制（默认关）：
 *   idfc build -qc MONKEY_TEST
 * ⚠ 只在带 LVGL 的播放器固件里调用，且必须在 LVGL 初始化之后（main.c 末尾）。
 */
void monkey_test_start(void);

#ifdef __cplusplus
}
#endif
