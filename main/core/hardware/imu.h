// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file imu.h
 * @brief QMI8658 六轴 IMU 驱动（I2C0 0x6B）
 *
 * 目前只用到加速度计：时钟表盘的「同步率波形」读取三轴合加速度，
 * 做一阶高通后得到晃动变化量（重力静态分量被滤掉）。初始化后加速度计
 * 处于待机（aEN=0），仅表盘锁屏显示期间打开；不用时由调用方关闭以省电。
 *
 * 总线由 touch_i2c_bus_init()/touch_get_i2c_bus() 提供（与触摸、AXP2101、
 * PCF85063 共用 I2C0）。器件不存在（老批次未焊 / 总线异常）时
 * imu_init() 返回错误，调用方以平直波形降级。
 */

/** @brief 初始化 QMI8658（幂等；失败后重复调用直接返回上次结果） */
esp_err_t imu_init(void);

/**
 * @brief 打开/关闭加速度计（初始化后默认关闭）
 *
 * 仅表盘锁屏显示（含刚锁屏尚未熄屏时）需要开；解锁/息屏关闭。
 * 关闭期间 imu_read_accel_g() 直接返回 false（不产生 I2C 访问）。
 *
 * @param on true=使能加速度计，false=进入待机
 * @return true 成功；false 未就绪或 I2C 写失败
 */
bool imu_set_active(bool on);

/**
 * @brief 读取三轴加速度（单位 g，±8g 量程，4096 LSB/g）
 *
 * @param out_g 长度 3 的数组，顺序 X/Y/Z
 * @return true 读取成功；false 未就绪或 I2C 失败
 */
bool imu_read_accel_g(float out_g[3]);

#ifdef __cplusplus
}
#endif
