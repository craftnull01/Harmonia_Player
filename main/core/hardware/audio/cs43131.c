// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/hardware/audio/cs43131.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "cs43131";

/* ------------------------------------------------------------------ */
/* 引脚与 I2C 配置                                                      */
/* ------------------------------------------------------------------ */

/* ESP32-S31：DAC 独占 **I2C1**（SDA=GPIO55, SCL=GPIO54，地址 0x30），
   与触摸/PMU/RTC/IMU 所在的 I2C0 物理隔离（hardware_v1.md §3/§6）。
   因此本驱动自己建总线，不再依赖 touch_init() 的先后顺序。
   ⚠ IDF 6.1 新 I2C 驱动模型：i2c_new_master_bus() 建总线 →
   i2c_master_bus_add_device() 建设备句柄（地址绑在设备句柄上）。 */
#define CS43131_I2C_PORT       I2C_NUM_1
#define CS43131_I2C_SDA        GPIO_NUM_55
#define CS43131_I2C_SCL        GPIO_NUM_54
#define CS43131_I2C_SPEED_HZ   (400 * 1000)
#define CS43131_RST_PIN        GPIO_NUM_53    /* RESET，低有效 */

/* 单次 I2C 传输超时（旧驱动用 i2c_set_timeout 配硬件超时，新驱动按传输传参） */
#define CS43131_I2C_TIMEOUT_MS  200

/* ------------------------------------------------------------------ */
/* 寄存器地址（数据手册 DS1155，寄存器为 24 位地址）                      */
/* ------------------------------------------------------------------ */

#define REG_DEVID_AB       0x010000  /* 设备 ID A/B（只读，期望 0x43） */
#define REG_DEVID_CD       0x010001  /* 设备 ID C/D（只读，期望 0x13） */
#define REG_DEVID_E        0x010002  /* 设备 ID E（只读，期望 0x10） */
#define REG_MCLK_SRC       0x010006  /* 系统时钟源控制（MCLK_INT + MCLK_SRC_SEL） */
#define REG_SAMPLE_RATE    0x01000B  /* ASP 采样率（ASP_SPRATE） */
#define REG_SAMPLE_LEN     0x01000C  /* 串口样本位宽（XSP_SPSIZE + ASP_SPSIZE） */
#define REG_PAD_CFG        0x01000D  /* 引脚接口配置（从机模式下不影响） */
#define REG_POP_FREE       0x010010  /* pop-free 设置 */
#define REG_PWR_CTL        0x020000  /* 电源控制（各 PDN 位） */
#define REG_XTAL_CTL       0x020052  /* 晶振驱动电流（XTAL_IBIAS） */
#define REG_ASP_CLK_CFG    0x040018  /* ASP 时钟配置（主从、SCLK/LRCK 极性） */
#define REG_ASP_FRAME_CFG  0x040019  /* ASP 帧配置（起始相位、50/50、帧延迟） */
#define REG_ASP_CH_LOC_A   0x050000  /* ASP 通道 1 位置 */
#define REG_ASP_CH_LOC_B   0x050001  /* ASP 通道 2 位置 */
#define REG_ASP_CH1_SIZE   0x05000A  /* ASP 通道 1 尺寸与使能 */
#define REG_ASP_CH2_SIZE   0x05000B  /* ASP 通道 2 尺寸与使能 */
#define REG_HP_OUT_CTL1    0x080000  /* 耳机输出控制 1（OUT_FS 满幅电压） */
#define REG_HP_CTL         0x080032  /* 耳机控制（上电 pop-free 配套） */
#define REG_HP_PDN_CTL     0x080046  /* 耳机控制（**掉电** pop-free 配套，手册 Example 5-6） */
#define REG_PCM_FILTER     0x090000  /* PCM 滤波器选择 */
#define REG_PCM_VOL_B      0x090001  /* PCM 音量 B */
#define REG_PCM_VOL_A      0x090002  /* PCM 音量 A */
#define REG_PCM_MUTE_CTL   0x090003  /* PCM 静音/软斜坡/自动静音控制 */
#define REG_PCM_PATH_CTL   0x090004  /* PCM 路径信号控制 2（极性/复制/交换） */
#define REG_HV_MODE        0x0B0000  /* Class H 高压模式控制 */
#define REG_HP_DETECT      0x0D0000  /* 耳机检测控制（HPDETECT_CTRL + 去抖时间） */
#define REG_HP_STATUS      0x0D0001  /* 耳机状态（只读，bit6=已插入，bit5=未插入） */
#define REG_INT_STATUS1    0x0F0000  /* 中断状态 1（读一次清 sticky） */

/* 0x010006 系统时钟源：Direct XTAL + 24.576MHz（MCLK_SRC_SEL=00, MCLK_INT=0） */
#define MCLK_DIRECT_24576   0x00

/* PCM 静音控制 0x090003 的 MUTE_A/MUTE_B 位（置 1 = 该声道静音） */
#define PCM_MUTE_BOTH       0x03

/* ------------------------------------------------------------------ */
/* 耳机插入检测（HPDETECT，手册 §4.5.1 / §7.5.11 / §7.5.12）             */
/* ------------------------------------------------------------------ */

/* 0x0D0000 HP Detect 配置值：
     bit[7:6] HPDETECT_CTRL = 11  使能检测电路（00=关闭，默认）
     bit[5]   HPDETECT_INV  = 1   反相（**本板必须置 1**，见下）
     bit[4:3] RISE_DBC_TIME = 01  上升沿（反相后的拔出）去抖 250ms
     bit[2:1] FALL_DBC_TIME = 01  下降沿（反相后的插入）去抖 250ms
   手册默认 0x04（下降 500ms / 上升 0ms），这里对称取 250ms，
   两个方向都能在 ~250ms 内确认。 */
#define HP_DETECT_CFG       0xEA

/* 0x0D0001 HP Status（只读）：bit6 = HPDETECT_PLUG_DBC（1 = 已插入）。
   ⚠ 极性实测（2026-12-06，FakePodNano Pro 真机）：
   手册 §4.5.1.2 假设"插入后 HP_DETECT 短接到 HPOUTA → 低电平 = 已插入"，
   本板插座检测脚是相反接法（插入时引脚为高、空插时被拉低）。实测 INV=0
   时耳机插着读 0x20（PLUG_DBC=0）、拔出读 0x40，正好与手册相反；
   置 HPDETECT_INV=1 后芯片内部先把极性翻回来，PLUG_DBC=1 才表示"已插入"。
   详见 ideas_and_exps/CS43131_HP_DETECT.md。 */
#define HP_STATUS_PLUG_DBC  (1U << 6)

/* 检测电路使能后状态位要经过一个 250ms 去抖窗口才可靠：刚初始化后
   300ms 内的读请求返回"无法判断"，避免把上电默认 0 误报成"未插入"。
   （开机流程在音频初始化后约 400ms 才做"是否插着耳机"的一次性检查，
   已能落在窗口之外；万一更快，调用 cs43131_hp_detect_settle_left_ms()
   等待剩余时间即可。） */
#define CS43131_HP_SETTLE_US (300 * 1000)

/* 掉电序列各步等待（手册 Example 5-6：静音后 150ms 等软斜坡走完；
   PDN_HP 后等放大器掉电——手册是等 PDN_DONE 中断，但寄存器级掉电
   （晶振仍开）该中断永不触发，故用固定延时兜底；关晶振后留 2ms 稳定） */
#define CS43131_PDN_MUTE_WAIT_MS  150
#define CS43131_PDN_HP_WAIT_MS     20
#define CS43131_PDN_XTAL_WAIT_MS    2

/* 切换过采样滤波器前的软斜坡静音等待：手册 §5.9.1 的 NOS 流程要求 150ms，
   按 1dB/ms 软斜坡计算 -19.5dB 只需 20ms，但统一用 150ms 覆盖任何音量档，
   也保证播放中切换不会残留爆音。 */
#define CS43131_FILTER_MUTE_WAIT_MS  150

/* ASP 采样率编码（0x01000B，ASP_SPRATE；手册 DS1155F2 p.114 7.1.7） */
#define ASP_RATE_32000      0x00
#define ASP_RATE_44100      0x01
#define ASP_RATE_48000      0x02
#define ASP_RATE_88200      0x03   /* Double-Speed：88.2k（44.1k 家族） */
#define ASP_RATE_96000      0x04   /* Double-Speed：96k（48k 家族） */

/* 内部状态 */
static uint8_t  s_i2c_addr      = 0x30;  /* 探测后锁定的设备地址（仅作日志/展示） */
static i2c_master_bus_handle_t s_i2c_bus = NULL; /* DAC 专用的 I2C1 总线句柄 */
static i2c_master_dev_handle_t s_i2c_dev = NULL; /* 挂在该总线上的本设备句柄 */
static bool     s_ready         = false; /* 设备是否可用 */
static uint32_t s_cur_rate      = 48000; /* 当前采样率 */

/* PCM 过采样滤波器（0x090000，Bit[7:5]）：使用 audio.h 的统一档位枚举。
   默认 FAST_MIN = 陡峭滚降 + 最小相位，对应含高通的复位值 0x02。
   开机时 audio_init 按 NVS 预置，cs43131_init 的完整配置写入该档。 */
static audio_dac_filter_t s_filter = AUDIO_FILTER_FAST_MIN;

/* 档位 → 0x090000 Bit[7:5]。bit7=SLOW，bit6=线性相位，bit5=NOS；
   低 5 位由芯片配置（HIGH_PASS/DEEMP/保留位），写入时从寄存器读回保留。 */
static uint8_t cs43131_filter_bits(audio_dac_filter_t f)
{
    switch (f) {
    case AUDIO_FILTER_FAST_MIN: return 0x00;
    case AUDIO_FILTER_FAST_LIN: return 0x40;
    case AUDIO_FILTER_SLOW_MIN: return 0x80;
    case AUDIO_FILTER_SLOW_LIN: return 0xC0;
    case AUDIO_FILTER_NOS:      return 0x20;
    default:                    return 0x00;
    }
}
/* 切换进行中标志：防止重入，也提醒调用方这段时间不要并发改 0x090003 */
static volatile bool    s_filter_switching = false;
/* 耳机检测电路最近一次使能的时刻（esp_timer 微秒）：用于屏蔽去抖窗口内的
   读请求（见 CS43131_HP_SETTLE_US 注释）。0 = 尚未使能过。 */
static int64_t          s_hp_enable_us = 0;

/* 输出档寄存器取值（移植自 QYOS fw 1.6.4 的 cs43131 输出档表）：
   索引 = cs43131_out_profile_t。HV_MODE 0x1C = Class H 关、0x1E = 自适应使能；
   OUT_FS 00/10/30 = 0.5V / 1.0V / 满幅。
   ⚠ 「仅高阻」与「线路」取值相同（QYOS 同样如此），语义差别在软件层。 */
static const uint8_t s_out_hv_mode[4] = { 0x1C, 0x1C, 0x1E, 0x1E };
static const uint8_t s_out_out_fs[4]  = { 0x00, 0x10, 0x30, 0x30 };

/* 当前输出档：默认「线路」（= 改动前的固定值 0x1E/0x30），保证老用户升级后
   硬件状态逐位不变。 */
static cs43131_out_profile_t s_out_profile = CS43131_OUT_LINE;

/* ------------------------------------------------------------------ */
/* I2C 读写（帧格式：3 字节 MAP 地址 + 1 字节控制 + 数据）                */
/* ------------------------------------------------------------------ */

/* 控制字节（数据手册 Table 4-13）：bit0=INCR(自动递增)，bit[2:1]=SIZE(访问宽度)。
   单字节访问无需自动递增，故控制字节 = 0x00（INCR=0, SIZE=00=8bit）。 */
#define CS43131_CTRL_BYTE  0x00

/* 建立 DAC 专用的 I2C1 总线（幂等） */
static esp_err_t cs43131_bus_ensure(void)
{
    if (s_i2c_bus != NULL) {
        return ESP_OK;
    }
    const i2c_master_bus_config_t bus_conf = {
        .i2c_port = CS43131_I2C_PORT,
        .sda_io_num = CS43131_I2C_SDA,
        .scl_io_num = CS43131_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {
            .enable_internal_pullup = 1,
        },
    };
    esp_err_t ret = i2c_new_master_bus(&bus_conf, &s_i2c_bus);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "create I2C%d bus failed: %s", CS43131_I2C_PORT,
                 esp_err_to_name(ret));
        s_i2c_bus = NULL;
    }
    return ret;
}

/* 把本设备挂到已建好的 I2C1 总线上（幂等：已在总线上则直接返回） */
static esp_err_t cs43131_bus_attach(uint8_t addr)
{
    if (s_i2c_dev != NULL) {
        return ESP_OK;
    }
    esp_err_t ret = cs43131_bus_ensure();
    if (ret != ESP_OK) {
        return ret;
    }
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = addr,
        .scl_speed_hz    = CS43131_I2C_SPEED_HZ,
    };
    return i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_i2c_dev);
}

static esp_err_t cs43131_write_reg(uint32_t addr, uint8_t dat)
{
    uint8_t buf[5];
    buf[0] = (uint8_t)((addr >> 16) & 0xff);
    buf[1] = (uint8_t)((addr >> 8) & 0xff);
    buf[2] = (uint8_t)(addr & 0xff);
    buf[3] = CS43131_CTRL_BYTE;
    buf[4] = dat;

    if (s_i2c_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = i2c_master_transmit(s_i2c_dev, buf, sizeof(buf),
                                        CS43131_I2C_TIMEOUT_MS);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "write 0x%06lx = 0x%02x failed: %s",
                 (unsigned long)addr, dat, esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t cs43131_read_reg(uint32_t addr, uint8_t *dst)
{
    uint8_t wbuf[4];
    wbuf[0] = (uint8_t)((addr >> 16) & 0xff);
    wbuf[1] = (uint8_t)((addr >> 8) & 0xff);
    wbuf[2] = (uint8_t)(addr & 0xff);
    wbuf[3] = CS43131_CTRL_BYTE;

    if (s_i2c_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(s_i2c_dev, wbuf, sizeof(wbuf), dst, 1,
                                       CS43131_I2C_TIMEOUT_MS);
}

/* ------------------------------------------------------------------ */
/* 电源域控制（读-改-写，清除对应 PDN 位 = 上电指定电源域）               */
/* ------------------------------------------------------------------ */

static esp_err_t cs43131_power_up_domain(uint8_t pdn_bits)
{
    uint8_t reg = 0;
    esp_err_t ret = cs43131_read_reg(REG_PWR_CTL, &reg);
    if (ret != ESP_OK) {
        return ret;
    }
    reg = (uint8_t)(reg & ~pdn_bits);
    return cs43131_write_reg(REG_PWR_CTL, reg);
}

/* 掉电指定电源域（读-改-写，置对应 PDN 位 = 该域掉电） */
static esp_err_t cs43131_power_down_domain(uint8_t pdn_bits)
{
    uint8_t reg = 0;
    esp_err_t ret = cs43131_read_reg(REG_PWR_CTL, &reg);
    if (ret != ESP_OK) {
        return ret;
    }
    reg = (uint8_t)(reg | pdn_bits);
    return cs43131_write_reg(REG_PWR_CTL, reg);
}

/* ------------------------------------------------------------------ */
/* 设备探测：在 CS43131 可能的地址上做 ACK + 设备 ID 双重校验             */
/* ------------------------------------------------------------------ */

static bool cs43131_probe_addr(uint8_t addr, uint8_t *id_ab, uint8_t *id_cd, uint8_t *id_e)
{
    if (cs43131_bus_ensure() != ESP_OK) {
        return false;
    }

    /* 只发设备地址 + STOP，验证 ACK。
       旧驱动是手搓 i2c_cmd_link(start/write_byte/stop) + i2c_master_cmd_begin；
       新驱动直接用 i2c_master_probe(bus, addr, timeout)，语义相同。 */
    if (i2c_master_probe(s_i2c_bus, addr, CS43131_I2C_TIMEOUT_MS) != ESP_OK) {
        return false;
    }

    /* 读设备 ID 需要设备句柄：把本次候选地址挂上总线再读三个 ID 寄存器，
       读不通过就立刻摘掉（避免把错误地址留在总线上）。 */
    if (cs43131_bus_attach(addr) != ESP_OK) {
        return false;
    }
    s_i2c_addr = addr;

    uint8_t a = 0, b = 0, c = 0;
    if (cs43131_read_reg(REG_DEVID_AB, &a) != ESP_OK ||
        cs43131_read_reg(REG_DEVID_CD, &b) != ESP_OK ||
        cs43131_read_reg(REG_DEVID_E, &c) != ESP_OK) {
        i2c_master_bus_rm_device(s_i2c_dev);
        s_i2c_dev = NULL;
        return false;
    }

    if (a == 0x43 && b == 0x13 && c == 0x10) {
        *id_ab = a;
        *id_cd = b;
        *id_e = c;
        return true;
    }

    /* 地址应答了但不是 CS43131：摘掉句柄，继续试下一个候选 */
    i2c_master_bus_rm_device(s_i2c_dev);
    s_i2c_dev = NULL;
    return false;
}

static bool cs43131_detect(void)
{
    /* CS43131 的 7 位地址 = 5 位基址 + 2 位 ADR。基址实测为 0b01100（0x30），
       兼容 0b01000（0x20）与全部 4 种 ADR 组合，避免因 ADR 电阻差异漏检。 */
    static const uint8_t cand[] = { 0x30, 0x20, 0x31, 0x21, 0x32, 0x22, 0x33, 0x23 };
    for (size_t i = 0; i < sizeof(cand); i++) {
        uint8_t id_ab = 0, id_cd = 0, id_e = 0;
        if (cs43131_probe_addr(cand[i], &id_ab, &id_cd, &id_e)) {
            s_i2c_addr = cand[i];
            ESP_LOGI(TAG, "CS43131 found at I2C addr 0x%02x, ID = %02x %02x %02x",
                     s_i2c_addr, id_ab, id_cd, id_e);
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* 完整配置序列（init 与 power_up 共用）                                 */
/* ------------------------------------------------------------------ */

/* 应用 CS43131 完整寄存器配置（晶振 → 直通 MCLK → ASP 从机 → HP/pop-free →
   PCM 路径）。前置条件：设备已探测到，电源域处于默认（全掉电）状态。
   PCM 音量寄存器（0x090001/0x090002）不在此写——音量由 audio 层
   audio_set_volume_level 统一管理，避免开机恢复配置时把用户音量重置回 0dB。 */
static esp_err_t cs43131_apply_full_config(void)
{
    uint8_t scratch = 0;

    /* 晶振驱动电流：0x04 = 12.5µA（默认值，本板 24.576MHz 晶振实测可用） */
    esp_err_t ret = cs43131_write_reg(REG_XTAL_CTL, 0x04);
    if (ret != ESP_OK) {
        return ret;
    }

    /* 清中断 sticky 位（读 Interrupt Status 1） */
    cs43131_read_reg(REG_INT_STATUS1, &scratch);

    /* 上电晶振并等待起振（tXTAL_pup 约 6.5ms，留足裕量） */
    ret = cs43131_power_up_domain(CS43131_PWR_XTAL);
    if (ret != ESP_OK) {
        return ret;
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    /* 切到直通 MCLK（24.576MHz 晶振），并等 150µs（手册要求切换后等待） */
    ret = cs43131_write_reg(REG_MCLK_SRC, MCLK_DIRECT_24576);
    if (ret != ESP_OK) {
        return ret;
    }
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ASP 从机接口配置（标准 I2S，32bit/sample）：
        - 0x040018 = 0x0C：Slave（bit4=0）| SCPOL_IN=1（SCLK 下降沿采样，
          与 ESP32 主机 bclk_inv=false 输出匹配，手册 I2S 从机推荐极性）
        - 0x040019 = 0x0A：LRCK 50/50 | 帧起始延迟 1 个 SCLK（匹配 I2S Philips）
        - 0x05000A/B = 0x07/0x0F：通道 1/2 使能，各 32bit，通道 1 低相位、通道 2 高相位 */
    ret = cs43131_write_reg(REG_SAMPLE_RATE, ASP_RATE_48000); /* 默认 48kHz */
    if (ret != ESP_OK) {
        return ret;
    }
    cs43131_write_reg(REG_SAMPLE_LEN, 0x04);            /* XSP=24bit(忽略)，ASP=32bit */
    cs43131_write_reg(REG_PAD_CFG, 0x00);               /* 从机模式下时钟为输入，不受影响 */
    ret = cs43131_write_reg(REG_ASP_CLK_CFG, 0x0C);     /* 从机 + SCPOL_IN=1（手册 I2S 从机推荐：SCLK 下降沿采样） */
    if (ret != ESP_OK) {
        return ret;
    }
    cs43131_write_reg(REG_ASP_FRAME_CFG, 0x0A);         /* I2S 输入：50/50 + 帧延迟 1 */
    cs43131_write_reg(REG_ASP_CH_LOC_A, 0x00);          /* 左声道从 SCLK0 开始（关键！） */
    cs43131_write_reg(REG_ASP_CH_LOC_B, 0x00);          /* 右声道从 SCLK0 开始 */
    ret = cs43131_write_reg(REG_ASP_CH1_SIZE, 0x07);    /* CH1 32bit，使能，LRCK 低相位 */
    if (ret != ESP_OK) {
        return ret;
    }
    cs43131_write_reg(REG_ASP_CH2_SIZE, 0x0F);          /* CH2 32bit，使能，LRCK 高相位 */

    /* 耳机输出：按当前输出档写 Class H 与满幅电压（默认「线路」= 0x1E/0x30，
       与移植前硬编码的取值一致）。 */
    cs43131_write_reg(REG_HV_MODE, s_out_hv_mode[s_out_profile]);      /* ADPT_PWR/HV_EN */
    cs43131_write_reg(REG_HP_OUT_CTL1, s_out_out_fs[s_out_profile]); /* OUT_FS 满幅电压 */

    /* 上电 ASP 数据路径 */
    ret = cs43131_power_up_domain(CS43131_PWR_ASP);
    if (ret != ESP_OK) {
        return ret;
    }

    /* 上电耳机放大器：先写 pop-free 设置，再上电，等 12ms 后恢复 */
    cs43131_write_reg(REG_POP_FREE, 0x99);
    cs43131_write_reg(REG_HP_CTL, 0x20);
    ret = cs43131_power_up_domain(CS43131_PWR_HP);
    if (ret != ESP_OK) {
        return ret;
    }
    vTaskDelay(pdMS_TO_TICKS(12));
    cs43131_write_reg(REG_HP_CTL, 0x00);
    cs43131_write_reg(REG_POP_FREE, 0x00);

    /* PCM 数据路径：
        - 0x090000 = 当前过采样滤波器档位（Bit[7:5]），低 5 位保留芯片
          复位默认值（含 bit1 HIGH_PASS 高通）；默认档为 0x02
        - 0x090003 = 0xEC：软斜坡 | 音量 A 同时控制两声道 | 自动静音 | 两声道未静音
        （PCM 音量 0x090001/0x090002 由 audio 层管理，这里不写，见函数头注释） */
    cs43131_write_reg(REG_PCM_FILTER, (uint8_t)(0x02u | cs43131_filter_bits(s_filter)));
    ret = cs43131_write_reg(REG_PCM_MUTE_CTL, 0xEC);    /* 软斜坡 + 音量A控双声道 + 未静音 */
    if (ret != ESP_OK) {
        return ret;
    }
    cs43131_write_reg(REG_PCM_PATH_CTL, 0x00);          /* 不反相/不交换/不复制 */

    /* 耳机插入检测（手册 §4.5.1 / Example 5-17）：
       0x0D0001 的 bit6 是插拔状态，但检测电路默认关闭（0x0D0000 默认 0x04
       只配了去抖时间、HPDETECT_CTRL=00），必须把 CTRL 置 11 才会更新状态位。
       按手册步骤先读一次 HP Status 清掉可能残留的状态，再写配置打开检测。
       ⚠ 芯片侧检测始终使能（浮空脚约 2.91µA，可忽略），与设置里的
       「耳机拔出检测」开关无关——开关只在软件层决定是否采纳这个状态。 */
    cs43131_read_reg(REG_HP_STATUS, &scratch);
    ret = cs43131_write_reg(REG_HP_DETECT, HP_DETECT_CFG);
    if (ret != ESP_OK) {
        return ret;
    }
    s_hp_enable_us = esp_timer_get_time();

    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

esp_err_t cs43131_init(void)
{
    /* 0. 建立 DAC 专用的 I2C1 总线（S31 上与触摸总线分离） */
    esp_err_t ret = cs43131_bus_ensure();
    if (ret != ESP_OK) {
        return ret;
    }

    /* 1. 硬件复位：RESET 拉低 ≥1ms 后拉高，等待 tPUD（1.5ms）+ 余量 */
    gpio_reset_pin(CS43131_RST_PIN);
    gpio_set_direction(CS43131_RST_PIN, GPIO_MODE_OUTPUT);
    gpio_set_level(CS43131_RST_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(5));
    gpio_set_level(CS43131_RST_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    /* RESET 低有效、经 U5 电平转换直连 GPIO53，板上没有上拉电阻。
       打开 tickless idle 后 CONFIG_PM_SLP_DISABLE_GPIO 会在 light sleep
       期间隔离全部 GPIO（包括 GPIO53），电平转换器输入悬空会把 RESET
       拉低，CS43131 被复位回“全部电源域掉电”态；唤醒后音频通路只做
       静音/时钟重配、不会重新 cs43131_init()，于是播放无声直到重启。
       关闭 RESET 引脚的 sleep 自动切换，轻睡眠期间保持正常输出高电平。 */
    esp_err_t sleep_err = gpio_sleep_sel_dis(CS43131_RST_PIN);
    if (sleep_err != ESP_OK) {
        ESP_LOGW(TAG, "gpio_sleep_sel_dis(GPIO%d) failed: %s",
                 (int)CS43131_RST_PIN, esp_err_to_name(sleep_err));
    }

    /* 2. 探测设备（ACK + 设备 ID 双重校验） */
    if (!cs43131_detect()) {
        ESP_LOGE(TAG, "CS43131 not found on I2C bus, audio unavailable");
        s_ready = false;
        return ESP_ERR_NOT_FOUND;
    }
    s_ready = true;

    /* 3. 完整配置序列（晶振 → MCLK → ASP → HP → PCM） */
    ret = cs43131_apply_full_config();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "apply full config failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* 4. 读回关键寄存器做校验 */
    uint8_t v = 0;
    cs43131_read_reg(REG_PWR_CTL, &v);
    ESP_LOGI(TAG, "reg 0x020000 (pwr)  = 0x%02x", v);
    cs43131_read_reg(REG_MCLK_SRC, &v);
    ESP_LOGI(TAG, "reg 0x010006 (mclk) = 0x%02x", v);
    cs43131_read_reg(REG_ASP_CLK_CFG, &v);
    ESP_LOGI(TAG, "reg 0x040018 (asp)  = 0x%02x", v);
    cs43131_read_reg(REG_ASP_CH_LOC_A, &v);
    ESP_LOGI(TAG, "reg 0x050000 (ch1loc)= 0x%02x", v);
    cs43131_read_reg(REG_HP_DETECT, &v);
    ESP_LOGI(TAG, "reg 0x0D0000 (hpdet) = 0x%02x", v);

    s_cur_rate = 48000;
    ESP_LOGI(TAG, "CS43131 init OK (48kHz, direct XTAL 24.576MHz)");
    return ESP_OK;
}

esp_err_t cs43131_set_sample_rate(uint32_t sample_rate)
{
    uint8_t rate_reg;

    if (sample_rate == 32000) {
        rate_reg = ASP_RATE_32000;
    } else if (sample_rate == 44100) {
        rate_reg = ASP_RATE_44100;
    } else if (sample_rate == 48000) {
        rate_reg = ASP_RATE_48000;
    } else if (sample_rate == 88200) {
        rate_reg = ASP_RATE_88200;
    } else if (sample_rate == 96000) {
        rate_reg = ASP_RATE_96000;
    } else {
        ESP_LOGE(TAG, "unsupported sample rate %lu", (unsigned long)sample_rate);
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_ready) {
        s_cur_rate = sample_rate;
        return ESP_ERR_NOT_FOUND;
    }

    /* 只改 ASP 采样率，不切换 MCLK（始终 24.576MHz 直通），避免切换失响应 */
    esp_err_t ret = cs43131_write_reg(REG_SAMPLE_RATE, rate_reg);
    if (ret != ESP_OK) {
        return ret;
    }
    s_cur_rate = sample_rate;
    ESP_LOGI(TAG, "sample rate -> %lu Hz", (unsigned long)sample_rate);
    return ESP_OK;
}

esp_err_t cs43131_set_volume(uint8_t vol)
{
    if (!s_ready) {
        return ESP_ERR_NOT_FOUND;
    }
    /* 音量 A 控制两声道（PCM_VOL_BEQA=1），但双寄存器同写保持一致性 */
    esp_err_t ret = cs43131_write_reg(REG_PCM_VOL_A, vol);
    if (ret == ESP_OK) {
        ret = cs43131_write_reg(REG_PCM_VOL_B, vol);
    }
    return ret;
}

esp_err_t cs43131_set_mute(bool mute)
{
    if (!s_ready) {
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t tmp = 0;
    esp_err_t ret = cs43131_read_reg(REG_PCM_MUTE_CTL, &tmp);
    if (ret != ESP_OK) {
        return ret;
    }
    if (mute) {
        tmp |= 0x03;           /* bit[1:0]=0b11 = PCM_MUTE_A/B 均静音 */
    } else {
        tmp &= (uint8_t)~0x03; /* bit[1:0]=0b00 = 两声道取消静音 */
    }
    return cs43131_write_reg(REG_PCM_MUTE_CTL, tmp);
}

esp_err_t cs43131_set_pcm_filter(audio_dac_filter_t f)
{
    if ((unsigned)f >= (unsigned)AUDIO_FILTER_MAX) {
        ESP_LOGE(TAG, "invalid pcm filter 0x%02x", (unsigned)f);
        return ESP_ERR_INVALID_ARG;
    }

    /* DAC 未初始化：只记录档位，不产生 I2C 流量。
       audio_init 在 cs43131_init 之前就是走这条路径，随后上电配置写 0x090000。 */
    if (!s_ready) {
        s_filter = f;
        return ESP_ERR_NOT_FOUND;
    }
    if (f == s_filter) {
        return ESP_OK;
    }
    if (s_filter_switching) {
        ESP_LOGW(TAG, "pcm filter switch already in progress");
        return ESP_ERR_INVALID_STATE;
    }
    s_filter_switching = true;

    /* 手册 §5.2 / §5.9.1：先软斜坡静音，等 150ms，再写滤波寄存器，
       最后恢复常驻 PCM 控制值。保留切换前的低两位静音状态：播放中切换
       会正常取消静音；暂停/停止中切换则保持静音，不会突然出声。 */
    uint8_t mute_ctl = 0;
    esp_err_t ret = cs43131_read_reg(REG_PCM_MUTE_CTL, &mute_ctl);
    if (ret != ESP_OK) {
        s_filter_switching = false;
        return ret;
    }
    const uint8_t mute_bits = (uint8_t)(mute_ctl & PCM_MUTE_BOTH);
    /* RAMP_DOWN=0 + SZC=10（软斜坡），再置双声道静音 */
    uint8_t ctl = (uint8_t)((mute_ctl & 0xEF) | 0x20);
    ret = cs43131_write_reg(REG_PCM_MUTE_CTL, (uint8_t)(ctl | PCM_MUTE_BOTH));
    if (ret == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(CS43131_FILTER_MUTE_WAIT_MS));
        /* 手册 §5.9.1：固定低 5 位，只更新 Bit[7:5] 的滤波器选择。 */
        uint8_t filter_opt = 0;
        ret = cs43131_read_reg(REG_PCM_FILTER, &filter_opt);
        if (ret == ESP_OK) {
            filter_opt = (uint8_t)((filter_opt & 0x1Fu) | cs43131_filter_bits(f));
            ret = cs43131_write_reg(REG_PCM_FILTER, filter_opt);
            if (ret == ESP_OK) {
                s_filter = f;
            }
        }
    }

    /* 恢复 0xEC（软斜坡 + 音量A控双声道）与切换前的静音位；0xEC 低两位为 0，
       恢复它等价于手册步骤 5/6 的“写回 SZC + 取消静音”合并 */
    uint8_t restore = (uint8_t)((0xEC & ~PCM_MUTE_BOTH) | mute_bits);
    esp_err_t restore_ret = cs43131_write_reg(REG_PCM_MUTE_CTL, restore);
    if (ret == ESP_OK) {
        ret = restore_ret;
    }
    s_filter_switching = false;
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "pcm filter -> %s (idx=%u, mute_bits=%u)",
                 f == AUDIO_FILTER_FAST_MIN ? "fast/min" :
                 f == AUDIO_FILTER_FAST_LIN ? "fast/lin" :
                 f == AUDIO_FILTER_SLOW_MIN ? "slow/min" :
                 f == AUDIO_FILTER_SLOW_LIN ? "slow/lin" : "nos",
                 (unsigned)f, (unsigned)mute_bits);
    }
    return ret;
}

audio_dac_filter_t cs43131_get_pcm_filter(void)
{
    return s_filter;
}

/* ------------------------------------------------------------------ */
/* 输出档切换（耳机增益 / 线路输出）                                      */
/* ------------------------------------------------------------------ */

/* 切档时序（移植自 QYOS fw 1.6.4 的 CS43131 输出档实现）：
     1. 读电源控制寄存器，判断耳放当前是否上电（PDN_HP = 1 表示已关）；
     2. 若已上电：按 pop-free 掉电设置关掉耳放，等放大器真正掉电
        （QYOS 轮询 PDN_DONE 中断；本项目实测寄存器级掉电时该中断不触发，
        与 cs43131_power_off 的注释同因，故用固定 20ms 延时兜底）；
     3. 写 HV_MODE（Class H）与 HP_OUT_CTL1（OUT_FS 满幅电压）；
     4. 按 pop-free 上电时序重新打开耳放（与 cs43131_apply_full_config 的
        HP 上电段完全一致），等 12ms 后复原 pop-free 寄存器。
   耳放未上电（音量 0 静音、刚初始化前）时第 2/4 步跳过，只改档位寄存器，
   避免无谓地把耳放打开。 */
esp_err_t cs43131_set_output_profile(cs43131_out_profile_t profile)
{
    if ((unsigned)profile > (unsigned)CS43131_OUT_LINE) {
        ESP_LOGE(TAG, "invalid output profile %u", (unsigned)profile);
        return ESP_ERR_INVALID_ARG;
    }
    if (profile == s_out_profile) {
        return ESP_OK;
    }

    /* DAC 未初始化：只记录档位，cs43131_init 的上电配置会写进寄存器 */
    if (!s_ready) {
        s_out_profile = profile;
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t pwr = 0;
    esp_err_t ret = cs43131_read_reg(REG_PWR_CTL, &pwr);
    if (ret != ESP_OK) {
        return ret;
    }
    const bool hp_on = (pwr & CS43131_PWR_HP) == 0;   /* PDN_HP 位为 0 = 耳放已上电 */

    if (hp_on) {
        /* pop-free 掉电（手册 Example 5-6 的前两步） + 关耳放 */
        cs43131_write_reg(REG_POP_FREE, 0x99);
        cs43131_write_reg(REG_HP_PDN_CTL, 0x21);
        ret = cs43131_power_down_domain(CS43131_PWR_HP);
        if (ret != ESP_OK) {
            return ret;
        }
        vTaskDelay(pdMS_TO_TICKS(CS43131_PDN_HP_WAIT_MS));
    }

    /* 改档位（此时耳放已关，改电压不会出声） */
    ret = cs43131_write_reg(REG_HV_MODE, s_out_hv_mode[profile]);
    if (ret == ESP_OK) {
        ret = cs43131_write_reg(REG_HP_OUT_CTL1, s_out_out_fs[profile]);
    }
    if (ret != ESP_OK) {
        return ret;
    }

    if (hp_on) {
        /* pop-free 上电（手册 Example 5-5 / 与 apply_full_config 一致） */
        cs43131_write_reg(REG_POP_FREE, 0x99);
        cs43131_write_reg(REG_HP_CTL, 0x20);
        ret = cs43131_power_up_domain(CS43131_PWR_HP);
        if (ret != ESP_OK) {
            return ret;
        }
        vTaskDelay(pdMS_TO_TICKS(12));
        cs43131_write_reg(REG_HP_CTL, 0x00);
        cs43131_write_reg(REG_POP_FREE, 0x00);
    } else {
        /* 耳放本来关着：复原掉电时写过的 pop-free 寄存器，保持出厂值 */
        cs43131_write_reg(REG_HP_PDN_CTL, 0x20);
        cs43131_write_reg(REG_POP_FREE, 0x00);
    }

    s_out_profile = profile;
    ESP_LOGI(TAG, "output profile -> %u (classH=0x%02x, out_fs=0x%02x, hp_on=%d)",
             (unsigned)profile, s_out_hv_mode[profile], s_out_out_fs[profile],
             (int)hp_on);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 耳机插入检测（HPDETECT）                                             */
/*                                                                     */
/* 寄存器结论：                                                        */
/*   0x0D0000 HP Detect（R/W）  配置检测电路（CTRL/INV/去抖时间）；      */
/*   0x0D0001 HP Status（R/O）  **插入状态**：bit6 = 1 表示已插入；      */
/*   0x0F0000 Interrupt Status 1（R/O）是插拔事件的 sticky 位，但本板    */
/*                              INT 未接主控 GPIO，故只轮询 0x0D0001。   */
/* ------------------------------------------------------------------ */

esp_err_t cs43131_hp_detect_read(bool *plugged)
{
    if (plugged == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready) {
        return ESP_ERR_NOT_FOUND;
    }
    /* 刚使能检测电路时状态位还在 250ms 去抖窗口里（读到默认 0 会误判为
       "未插入"）：窗口内一律报"无法判断"，由上层按已插入/保持原状处理。 */
    if (s_hp_enable_us != 0 &&
        esp_timer_get_time() - s_hp_enable_us < CS43131_HP_SETTLE_US) {
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t status = 0;
    esp_err_t ret = cs43131_read_reg(REG_HP_STATUS, &status);
    if (ret == ESP_OK) {
        *plugged = (status & HP_STATUS_PLUG_DBC) != 0;
    }
    return ret;
}

uint32_t cs43131_hp_detect_settle_left_ms(void)
{
    if (!s_ready || s_hp_enable_us == 0) {
        return 0;
    }
    const int64_t elapsed_us = esp_timer_get_time() - s_hp_enable_us;
    if (elapsed_us >= CS43131_HP_SETTLE_US) {
        return 0;
    }
    /* 向上取整到毫秒，调用方多等 1ms 比少等更安全 */
    return (uint32_t)((CS43131_HP_SETTLE_US - elapsed_us + 999) / 1000);
}

/* ------------------------------------------------------------------ */
/* 优雅掉电（关机路径专用）                                              */
/*                                                                     */
/* 背景：S31 走 AXP2101 软关机（真断电），PMU 是"一刀切"关掉所有电源轨。   */
/* 若 DAC/耳放此时仍在工作（耳机放大器带偏置、输出电平非零），电源轨塌陷  */
/* 会在耳机里炸出一声爆音——关机越快越明显。                              */
/* 本函数按手册 Example 5-6（PCM Pop-Free Power-Down Sequence，External    */
/* VCPFILT 模式）把芯片"轻轻"关掉，与上电用的 Example 5-5 成对。           */
/* ⚠ 时序要求：第 2~3 步的软斜坡静音需要 MCLK/ASP 时钟在跑，**不能先停  */
/*   I2S**（调用方见 audio_shutdown()）。                                */
/* ------------------------------------------------------------------ */

esp_err_t cs43131_power_off(void)
{
    if (!s_ready) {
        return ESP_ERR_NOT_FOUND;   /* audio 未初始化 / 初始化失败：无需掉电 */
    }
    ESP_LOGI(TAG, "pop-free power down: mute -> HP -> ASP -> XTAL -> RESET");

    /* 1. pop-free 掉电设置（手册 Example 5-6 step 1） */
    cs43131_write_reg(REG_POP_FREE, 0x99);
    cs43131_write_reg(REG_HP_PDN_CTL, 0x21);

    /* 2. PCM 双声道静音：0x090003 已配 0xEC（含 PCM_RAMP_DOWN 软斜坡），
          置 MUTE_A/B 后音量是渐降到底的，不会产生阶跃 */
    uint8_t mute_ctl = 0;
    if (cs43131_read_reg(REG_PCM_MUTE_CTL, &mute_ctl) == ESP_OK) {
        cs43131_write_reg(REG_PCM_MUTE_CTL, (uint8_t)(mute_ctl | PCM_MUTE_BOTH));
    }

    /* 3. 等软斜坡走完（手册 150ms） */
    vTaskDelay(pdMS_TO_TICKS(CS43131_PDN_MUTE_WAIT_MS));

    /* 4. 关耳机放大器，等它真正掉电 */
    cs43131_power_down_domain(CS43131_PWR_HP);
    vTaskDelay(pdMS_TO_TICKS(CS43131_PDN_HP_WAIT_MS));

    /* 5. 关 ASP 数据路径 */
    cs43131_power_down_domain(CS43131_PWR_ASP);

    /* 6. 恢复手册要求的默认值：此时 HP 已关，取消静音位不会出声 */
    if (cs43131_read_reg(REG_PCM_MUTE_CTL, &mute_ctl) == ESP_OK) {
        cs43131_write_reg(REG_PCM_MUTE_CTL, (uint8_t)(mute_ctl & ~PCM_MUTE_BOTH));
    }
    cs43131_write_reg(REG_HP_PDN_CTL, 0x20);
    cs43131_write_reg(REG_POP_FREE, 0x00);

    /* 7. 关晶振，最后拉低 RESET#：芯片回到出厂"全部电源域掉电"态
          （0x020000=0xFE），PMU 随后断电时已没有带偏置的模拟电路 */
    cs43131_power_down_domain(CS43131_PWR_XTAL);
    vTaskDelay(pdMS_TO_TICKS(CS43131_PDN_XTAL_WAIT_MS));
    gpio_reset_pin(CS43131_RST_PIN);
    gpio_set_direction(CS43131_RST_PIN, GPIO_MODE_OUTPUT);
    gpio_set_level(CS43131_RST_PIN, 0);

    /* 8. 标记不可用：之后的音量/静音接口直接返回 NOT_FOUND。真正断电前
          若关机流程失败，必须重新 cs43131_init() 才能再用（见 audio 层
          audio_recover_after_failed_shutdown()） */
    s_ready = false;
    ESP_LOGI(TAG, "CS43131 powered off (all power domains off, RESET held low)");
    return ESP_OK;
}
