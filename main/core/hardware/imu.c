// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

/*******************************************************************************
 * imu.c
 * QMI8658 六轴 IMU 最小驱动（仅加速度计，I2C0 0x6B）。
 *
 * 寄存器（QMI8658A 数据手册）：
 *   0x00 WHO_AM_I     固定 0x05
 *   0x02 CTRL1        接口配置：bit6 ADDR_AI（连续读自动递增地址）
 *   0x03 CTRL2        加速度计：bit6:4 aFS、bit3:0 aODR
 *   0x08 CTRL7        bit0 aEN 使能加速度计
 *   0x0A CTRL9        命令：0xB0 软复位
 *   0x35..0x3A        加速度输出 AX_L/AX_H ... AZ_L/AZ_H（小端 int16）
 *
 * 量程选 ±8g（aFS=2）、输出速率 62.5Hz（aODR=7）：手晃加速度可以到
 * 三四个 g，±4g 容易削顶；±8g 的分辨率 4096 LSB/g 对晃动检测也足够。
 * 时钟表盘 50ms 读一次（20Hz），62.5Hz 有约 3 倍余量，比 250Hz 更省电。
 * 初始化后加速度计保持待机，表盘锁屏显示时才用 imu_set_active(true) 打开。
 ******************************************************************************/

#include "imu.h"

#include <string.h>

#include "core/hardware/touch.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define IMU_I2C_ADDR          0x6Bu
#define IMU_I2C_TIMEOUT_MS    50

#define IMU_REG_WHO_AM_I      0x00u
#define IMU_REG_CTRL1         0x02u
#define IMU_REG_CTRL2         0x03u
#define IMU_REG_CTRL7         0x08u
#define IMU_REG_CTRL9         0x0Au
#define IMU_REG_AX_L          0x35u

#define IMU_WHO_AM_I_VALUE    0x05u

/* CTRL1：ADDR_AI=1（连续读 6 字节时地址自动递增），小端 */
#define IMU_CTRL1_VALUE       0x40u
/* CTRL2：aFS=2（±8g，bit6:4=010）+ aODR=7（62.5Hz，bit3:0=0111）
   数据手册 aODR 编码：0..8 = 8000/4000/2000/1000/500/250/125/62.5/31.25Hz */
#define IMU_CTRL2_VALUE       0x27u
/* CTRL7：仅加速度计使能位（bit0 aEN） */
#define IMU_CTRL7_ENABLE      0x01u
#define IMU_CTRL7_DISABLE     0x00u
/* 软复位命令 */
#define IMU_CMD_SOFT_RESET    0xB0u

/* ±8g 下：1g = 32768 / 8 = 4096 LSB */
#define IMU_LSB_PER_G         4096.0f

static const char *TAG = "imu";

static i2c_master_dev_handle_t s_dev;
static bool s_tried;
static bool s_ready;
static bool s_active;

static esp_err_t imu_write_reg(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), IMU_I2C_TIMEOUT_MS);
}

static esp_err_t imu_read_regs(uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, len,
                                       IMU_I2C_TIMEOUT_MS);
}

esp_err_t imu_init(void)
{
    if (s_tried) {
        return s_ready ? ESP_OK : ESP_ERR_NOT_FOUND;
    }
    s_tried = true;

    i2c_master_bus_handle_t bus = touch_get_i2c_bus();
    if (bus == NULL) {
        ESP_LOGW(TAG, "I2C0 bus not ready, IMU disabled");
        return ESP_ERR_INVALID_STATE;
    }

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = IMU_I2C_ADDR,
        .scl_speed_hz    = 400 * 1000,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        s_dev = NULL;
        ESP_LOGW(TAG, "add device 0x%02x failed: %s", IMU_I2C_ADDR,
                 esp_err_to_name(err));
        return err;
    }

    /* 先探 WHO_AM_I：器件没焊/地址不对时直接放弃，后面的写寄存器也不做 */
    uint8_t who = 0;
    err = imu_read_regs(IMU_REG_WHO_AM_I, &who, 1);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "QMI8658 not responding at 0x%02x: %s", IMU_I2C_ADDR,
                 esp_err_to_name(err));
        return err;
    }
    if (who != IMU_WHO_AM_I_VALUE) {
        ESP_LOGW(TAG, "unexpected WHO_AM_I 0x%02x (expect 0x%02x), IMU disabled",
                 who, IMU_WHO_AM_I_VALUE);
        return ESP_ERR_NOT_FOUND;
    }

    /* 软复位 → 等待 20ms（数据手册要求 ≥15ms）→ 配置量程/速率/使能 */
    (void)imu_write_reg(IMU_REG_CTRL9, IMU_CMD_SOFT_RESET);
    vTaskDelay(pdMS_TO_TICKS(20));
    err = imu_write_reg(IMU_REG_CTRL1, IMU_CTRL1_VALUE);
    if (err == ESP_OK) {
        err = imu_write_reg(IMU_REG_CTRL2, IMU_CTRL2_VALUE);
    }
    if (err == ESP_OK) {
        /* 先保持待机（aEN=0）：只有表盘锁屏显示时才打开，避免息屏/播放时白耗电 */
        err = imu_write_reg(IMU_REG_CTRL7, IMU_CTRL7_DISABLE);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "QMI8658 config failed: %s", esp_err_to_name(err));
        return err;
    }

    s_ready = true;
    s_active = false;
    ESP_LOGI(TAG, "QMI8658 ready (who=0x%02x, ±8g @62.5Hz, standby)", who);
    return ESP_OK;
}

bool imu_set_active(bool on)
{
    if (!s_ready || s_dev == NULL) {
        return false;
    }
    if (s_active == on) {
        return true;
    }
    if (imu_write_reg(IMU_REG_CTRL7,
                      on ? IMU_CTRL7_ENABLE : IMU_CTRL7_DISABLE) != ESP_OK) {
        ESP_LOGW(TAG, "QMI8658 %s failed", on ? "enable" : "standby");
        return false;
    }
    s_active = on;
    return true;
}

bool imu_read_accel_g(float out_g[3])
{
    if (!s_ready || !s_active || out_g == NULL) {
        return false;
    }
    uint8_t raw[6];
    if (imu_read_regs(IMU_REG_AX_L, raw, sizeof(raw)) != ESP_OK) {
        return false;
    }
    /* 小端 int16 → g */
    const int16_t x = (int16_t)((uint16_t)raw[0] | ((uint16_t)raw[1] << 8));
    const int16_t y = (int16_t)((uint16_t)raw[2] | ((uint16_t)raw[3] << 8));
    const int16_t z = (int16_t)((uint16_t)raw[4] | ((uint16_t)raw[5] << 8));
    out_g[0] = (float)x / IMU_LSB_PER_G;
    out_g[1] = (float)y / IMU_LSB_PER_G;
    out_g[2] = (float)z / IMU_LSB_PER_G;
    return true;
}
