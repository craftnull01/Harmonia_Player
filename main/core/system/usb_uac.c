// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/system/usb_uac.h"

#include <math.h>
#include <string.h>

#include "core/hardware/audio/audio.h"
#include "core/hardware/audio/eq.h"
#include "core/storage/config_store.h"
#include "core/system/uac_descriptors.h"
#include "core/system/usb_device.h"
#include "core/system/usb_trace.h"
#include "core/utils/task_psram.h"

#include "esp_heap_caps.h"
#include "esp_attr.h"        /* EXT_RAM_BSS_ATTR：把大块静态缓冲放进 PSRAM */
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tusb.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"

static const char *TAG = "usb_uac";

/* ------------------------------------------------------------------ */
/* 参数                                                                 */
/* ------------------------------------------------------------------ */

/* UAC 固定 48 kHz / 24 bit（32bit 子槽）/ 立体声（用户指定） */
#define UAC_SAMPLE_RATE       48000u
#define UAC_BYTES_PER_SAMPLE  4u        /* 24-bit in 32-bit slot */
#define UAC_FRAME_BYTES       (2u * UAC_BYTES_PER_SAMPLE)
#define UAC_COPY_FRAMES       480u      /* 10ms 一块，与 audio 内部分块对齐 */

/* 播放任务：PSRAM 栈（只做 PCM 转换 + I2S 写，不碰 flash） */
#define UAC_TASK_STACK        (8 * 1024)
#define UAC_TASK_PRIO         6
#define UAC_TASK_CORE         1

/* 端点号：OUT 数据 + IN feedback（UAC2 异步模式标准组合） */
#define EPNUM_AUDIO_OUT       0x01
#define EPNUM_AUDIO_FB        0x81

/* 接口编号（AC 控制接口 + AS 流接口） */
enum {
    ITF_NUM_AUDIO_CONTROL = 0,
    ITF_NUM_AUDIO_STREAMING,
    ITF_NUM_TOTAL,
};

/* 音量（Feature Unit）范围：-50 dB .. 0 dB，1/256 dB 步进 */
#define UAC_VOL_MIN_Q8        (-50 * 256)
#define UAC_VOL_MAX_Q8        (0 * 256)
#define UAC_VOL_RES_Q8        (256)

/* ------------------------------------------------------------------ */
/* 描述符                                                               */
/* ------------------------------------------------------------------ */

static const tusb_desc_device_t s_device_desc = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = TUSB_CLASS_MISC,
    .bDeviceSubClass    = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol    = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = 0x303A,   /* Espressif VID */
    /* PID 与 MSC(0x4002) 区分。2026-12-26：从 0x8003 升到 0x8004，
       让 Windows 为改名后的声卡建立新设备实例，不再沿用旧缓存名称。 */
    .idProduct          = 0x8004,
    .bcdDevice          = 0x0100,
    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,
    .bNumConfigurations = 0x01,
};

#define UAC_FS_CFG_LEN (TUD_CONFIG_DESC_LEN + TUD_AUDIO20_SPEAKER_STEREO_FB_DESC_LEN)
#define UAC_HS_CFG_LEN (TUD_CONFIG_DESC_LEN + TUD_AUDIO20_SPEAKER_STEREO_FB_DESC_LEN)

/* FS：每 1 ms 一个包（EP 392B）；HS：每 125 us 一个包（EP 56B）。
   两套描述符只有端点大小不同（bInterval 固定 1，按 USB 速度解释）。 */
static const uint8_t s_config_fs[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, UAC_FS_CFG_LEN, 0x00, 100),
    TUD_AUDIO20_SPEAKER_STEREO_FB_DESCRIPTOR(
        ITF_NUM_AUDIO_CONTROL, 4,
        CFG_TUD_AUDIO_FUNC_1_N_BYTES_PER_SAMPLE_RX,
        CFG_TUD_AUDIO_FUNC_1_RESOLUTION_RX,
        EPNUM_AUDIO_OUT, CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_FS,
        EPNUM_AUDIO_FB, 4),
};

static const uint8_t s_config_hs[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, UAC_HS_CFG_LEN, 0x00, 100),
    TUD_AUDIO20_SPEAKER_STEREO_FB_DESCRIPTOR(
        ITF_NUM_AUDIO_CONTROL, 4,
        CFG_TUD_AUDIO_FUNC_1_N_BYTES_PER_SAMPLE_RX,
        CFG_TUD_AUDIO_FUNC_1_RESOLUTION_RX,
        EPNUM_AUDIO_OUT, CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_HS,
        EPNUM_AUDIO_FB, 4),
};

/* 描述符数组长度必须与 wTotalLength 完全一致，否则主机会按错误长度读
   （枚举阶段越界 → TinyUSB 断言/崩溃）。示例工程也有同样的静态断言。 */
TU_VERIFY_STATIC(sizeof(s_config_fs) == UAC_FS_CFG_LEN,
                 "UAC FS configuration descriptor length mismatch");
TU_VERIFY_STATIC(sizeof(s_config_hs) == UAC_HS_CFG_LEN,
                 "UAC HS configuration descriptor length mismatch");

static const tusb_desc_device_qualifier_t s_device_qualifier = {
    .bLength            = sizeof(tusb_desc_device_qualifier_t),
    .bDescriptorType    = TUSB_DESC_DEVICE_QUALIFIER,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = TUSB_CLASS_MISC,
    .bDeviceSubClass    = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol    = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .bNumConfigurations = 0x01,
    .bReserved          = 0,
};

/* 产品名：**设备描述符的 iProduct 与音频接口字符串必须完全一致**。
   Windows 的 USB Audio 2.0 驱动把「声音设置里那个播放设备名」取自
   AC 控制接口的 iInterface（不是 iProduct）；两者不同就会出现"设备管理器
   是一个名字、声音设置里是另一个名字"的现象。oto-clock 的 UAC 也是这么做的：
   产品名 / UAC 控制接口 / 扬声器接口三个字符串用同一个常量。 */
#define UAC_PRODUCT_NAME "Harmonia Player External"

/* 制造商和序列号一并去掉旧品牌；序列号变化也会让 Windows 生成新的
   USB 设备实例，避免它按原来的 VID/PID/序列号继续显示缓存的旧名称。 */
#define UAC_MANUFACTURER_NAME "Harmonia Player"
#define UAC_SERIAL_NUMBER     "HARMONIA_EXT_0001"

/* 字符串：0=语言、1=厂商、2=产品名、3=序列号、4=AC 控制接口名（Windows 音频
   端点名取这里）、5=扬声器（AS）接口名（当前描述符模板不引用，留着备用）。 */
static char const *s_string_desc[] = {
    (const char[]){ 0x09, 0x04 },
    UAC_MANUFACTURER_NAME,
    UAC_PRODUCT_NAME,
    UAC_SERIAL_NUMBER,
    UAC_PRODUCT_NAME,
    UAC_PRODUCT_NAME,
};

/* ------------------------------------------------------------------ */
/* 状态                                                                 */
/* ------------------------------------------------------------------ */

static bool s_active = false;
static volatile bool s_mounted = false;
static volatile bool s_streaming = false;
static volatile bool s_muted = false;
static volatile uint8_t s_volume = CONFIG_STORE_DAC_VOLUME_DEFAULT;
static volatile bool s_vol_dirty = false;
static TaskHandle_t s_play_task = NULL;

/* 播放任务是否处在"未激活 → 空转"分支（usb_uac_stop 靠它确认任务已经
   不再往 I2S 写数据，之后才能安全地关 DAC）。 */
static volatile bool s_play_idle = false;

/* 24-bit 数据在 32-bit 子槽里的格式：-1 = 还没判定（见播放任务里的注释）。
   判定依据是真实 PCM 数据，不是猜测——不同主机的对齐方式不同。 */
typedef enum {
    UAC_PCM_UNDECIDED = -1,
    UAC_PCM_LEFT24    = 0,   /* 24 位有效值在 bit31..8 */
    UAC_PCM_RIGHT24   = 1,   /* 有效值在 bit23..0，高 8 位符号扩展 */
    UAC_PCM_FULL32    = 2,   /* 主机直接发满 32 位 */
} uac_pcm_mode_t;

static int s_pcm_mode = UAC_PCM_UNDECIDED;

/* ------------------------------------------------------------------ */
/* 音量映射                                                             */
/* ------------------------------------------------------------------ */

/* 音量档（0~30）→ Feature Unit 的 1/256 dB 值（-50..0 dB） */
static int16_t uac_level_to_dbq8(uint8_t level)
{
    if (level > AUDIO_VOL_LEVEL_MAX) {
        level = AUDIO_VOL_LEVEL_MAX;
    }
    /* 0 档 = -50dB（主机侧显示为 0%）；30 档 = 0dB（100%） */
    const int32_t q8 = (int32_t)UAC_VOL_MIN_Q8 +
                       ((int32_t)level * (UAC_VOL_MAX_Q8 - UAC_VOL_MIN_Q8)
                        / (int32_t)AUDIO_VOL_LEVEL_MAX);
    return (int16_t)q8;
}

/* Feature Unit 的 1/256 dB 值 → 音量档（0~30） */
static uint8_t uac_dbq8_to_level(int16_t dbq8)
{
    int32_t q8 = dbq8;
    if (q8 <= UAC_VOL_MIN_Q8) {
        return 0;
    }
    if (q8 >= UAC_VOL_MAX_Q8) {
        return AUDIO_VOL_LEVEL_MAX;
    }
    return (uint8_t)((q8 - UAC_VOL_MIN_Q8) * (int32_t)AUDIO_VOL_LEVEL_MAX
                     / (UAC_VOL_MAX_Q8 - UAC_VOL_MIN_Q8));
}

/* 把"当前音量 + 静音"写进 DAC（I2C 写约 1ms；可在 TinyUSB 任务里调用） */
static void uac_apply_volume(void)
{
    audio_set_volume_level(s_muted ? 0 : s_volume);
}

/* ------------------------------------------------------------------ */
/* USB 事件（esp_tinyusb 的统一回调，tud_mount/umount 由它自己接管）     */
/* ------------------------------------------------------------------ */

static void uac_event_cb(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    switch (event->id) {
    case TINYUSB_EVENT_ATTACHED:
        s_mounted = true;
        usb_trace_add(USB_TRACE_MOUNT, (tud_speed_get() == TUSB_SPEED_HIGH) ? 1 : 0);
        ESP_LOGI(TAG, "host mounted, device ready as \"%s\"",
                 UAC_PRODUCT_NAME);
        break;
    case TINYUSB_EVENT_DETACHED:
        s_mounted = false;
        s_streaming = false;
        usb_trace_add(USB_TRACE_UMOUNT, 0);
        ESP_LOGI(TAG, "host detached");
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* UAC2 类回调（TinyUSB audio class）                                   */
/* ------------------------------------------------------------------ */

/* 主机打开/关闭流（alt=1/0）。控制请求上下文：只更新状态，不做重活。 */
bool tud_audio_set_itf_cb(uint8_t rhport, tusb_control_request_t const *p_request)
{
    (void)rhport;
    const uint8_t itf = tu_u16_low(p_request->wIndex);
    const uint8_t alt = tu_u16_low(p_request->wValue);
    if (itf == ITF_NUM_AUDIO_STREAMING) {
        s_streaming = (alt != 0);
        usb_trace_add(USB_TRACE_SET_ITF, (uint16_t)alt);
        ESP_LOGI(TAG, "stream %s (alt=%u)", s_streaming ? "start" : "stop",
                 (unsigned)alt);
    }
    return true;
}

bool tud_audio_set_itf_close_ep_cb(uint8_t rhport,
                                   tusb_control_request_t const *p_request)
{
    (void)rhport;
    (void)p_request;
    s_streaming = false;
    usb_trace_add(USB_TRACE_CLOSE_EP, 0);
    return true;
}

/* ---- 控制请求轨迹去重：音量拖动时 Windows 一秒发几十条 SET_CUR VOLUME，
        不去重会把 RTC 轨迹环整个冲掉，看不到别的信息。同一 (实体,选择子)
        只记第一次，够证明"主机来问过什么"。 ---- */
static uint64_t s_traced_req_mask = 0;

static void uac_trace_req(uint8_t code, uint8_t entity, uint8_t ctrl_sel)
{
    const uint8_t bit = (uint8_t)(((entity & 0x07u) << 3) | (ctrl_sel & 0x07u));
    const uint64_t mask = 1ULL << bit;
    if (s_traced_req_mask & mask) {
        return;
    }
    s_traced_req_mask |= mask;
    usb_trace_add(code, (uint16_t)(((uint16_t)entity << 8) | ctrl_sel));
}

/* 主机发出的类设置请求（Feature Unit 音量/静音、Clock Source 采样率）。
   ⚠⚠ UAC2 的控制选择子在不同实体上**数值重叠**（TinyUSB audio.h）：
       FU(0x02)   : MUTE = 0x01, VOLUME = 0x02
       Clock(0x04): SAM_FREQ = 0x01, CLK_VALID = 0x02
   所以必须**先按实体 ID（wIndex 高字节）分派**，再按选择子处理。
   曾经只按选择子判断 → 主机来查时钟频率（SAM_FREQ=0x01）被当成"静音"
   （MUTE=0x01）回复 1 字节、来设采样率被当成静音把 DAC 静音，
   Windows 的 usbaudio2 校验不过 → 设备根本不出现在声音列表里，
   只在设备管理器留一个"未知 USB 设备（设备描述符请求失败）"。
   实体 ID 与 uac_descriptors.h 里 UAC2_ENTITY_* 一致。 */
bool tud_audio_set_req_entity_cb(uint8_t rhport,
                                 tusb_control_request_t const *p_request,
                                 uint8_t *buf)
{
    (void)rhport;
    const uint8_t entity = tu_u16_high(p_request->wIndex);
    const uint8_t ctrl_sel = tu_u16_high(p_request->wValue);
    uac_trace_req(USB_TRACE_SET_CUR, entity, ctrl_sel);

    if (entity == UAC2_ENTITY_FEATURE_UNIT) {
        if (ctrl_sel == AUDIO20_FU_CTRL_MUTE) {
            s_muted = (buf[0] != 0);
            uac_apply_volume();
            ESP_LOGI(TAG, "host %s", s_muted ? "mute" : "unmute");
            return true;
        }
        if (ctrl_sel == AUDIO20_FU_CTRL_VOLUME) {
            /* UAC2：16bit 有符号 1/256 dB */
            const int16_t dbq8 = (int16_t)((uint16_t)buf[0] | ((uint16_t)buf[1] << 8));
            uint8_t level = uac_dbq8_to_level(dbq8);
            if (level != s_volume) {
                s_volume = level;
                s_vol_dirty = true;
                uac_apply_volume();
                ESP_LOGI(TAG, "host volume %d/256 dB -> DAC level %u",
                         (int)dbq8, (unsigned)level);
            }
            return true;
        }
    } else if (entity == UAC2_ENTITY_CLOCK) {
        if (ctrl_sel == AUDIO20_CS_CTRL_SAM_FREQ) {
            /* 采样率固定 48k：接受主机的设置（不需要真正切换时钟） */
            return true;
        }
    }
    uac_trace_req(USB_TRACE_SET_UNKNOWN, entity, ctrl_sel);
    return false;
}

/* 主机的类 GET 请求：音量范围/当前值、静音、时钟频率/有效位。
   ⚠ 同样必须先按实体 ID 分派（选择子重叠，见上一个函数的注释）。 */
bool tud_audio_get_req_entity_cb(uint8_t rhport,
                                 tusb_control_request_t const *p_request)
{
    const uint8_t entity = tu_u16_high(p_request->wIndex);
    const uint8_t ctrl_sel = tu_u16_high(p_request->wValue);
    uac_trace_req(USB_TRACE_GET_CUR, entity, ctrl_sel);

    if (entity == UAC2_ENTITY_FEATURE_UNIT) {
        if (ctrl_sel == AUDIO20_FU_CTRL_MUTE) {
            uint8_t muted = s_muted ? 1 : 0;
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, p_request, &muted, sizeof(muted));
        }
        if (ctrl_sel == AUDIO20_FU_CTRL_VOLUME) {
            if (p_request->bRequest == AUDIO20_CS_REQ_RANGE) {
                audio20_control_range_2_n_t(1) range = {
                    .wNumSubRanges = tu_htole16(1),
                };
                range.subrange[0].bMin = tu_htole16(UAC_VOL_MIN_Q8);
                range.subrange[0].bMax = tu_htole16(UAC_VOL_MAX_Q8);
                range.subrange[0].bRes = tu_htole16(UAC_VOL_RES_Q8);
                return tud_audio_buffer_and_schedule_control_xfer(
                    rhport, p_request, &range, sizeof(range));
            }
            audio20_control_cur_2_t cur = {
                .bCur = tu_htole16(uac_level_to_dbq8(s_volume)),
            };
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, p_request, &cur, sizeof(cur));
        }
    } else if (entity == UAC2_ENTITY_CLOCK) {
        if (ctrl_sel == AUDIO20_CS_CTRL_SAM_FREQ) {
            if (p_request->bRequest == AUDIO20_CS_REQ_RANGE) {
                audio20_control_range_4_n_t(1) range = {
                    .wNumSubRanges = tu_htole16(1),
                };
                range.subrange[0].bMin = tu_htole32(UAC_SAMPLE_RATE);
                range.subrange[0].bMax = tu_htole32(UAC_SAMPLE_RATE);
                range.subrange[0].bRes = tu_htole32(0);
                return tud_audio_buffer_and_schedule_control_xfer(
                    rhport, p_request, &range, sizeof(range));
            }
            audio20_control_cur_4_t cur = {
                .bCur = (int32_t)tu_htole32(UAC_SAMPLE_RATE),
            };
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, p_request, &cur, sizeof(cur));
        }
        if (ctrl_sel == AUDIO20_CS_CTRL_CLK_VALID) {
            audio20_control_cur_1_t valid = { .bCur = 1 };
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, p_request, &valid, sizeof(valid));
        }
    }
    uac_trace_req(USB_TRACE_GET_UNKNOWN, entity, ctrl_sel);
    return false;
}

/* 异步反馈端点：用 FIFO 水位法（主机按本机 FIFO 半满目标调整发送速率）。
   ⚠ 不要在音频任务里手动设置 feedback，否则与 FIFO 法冲突。
   阈值显式给半满：TinyUSB 默认也是 depth/2，但 depth 是**字节**，
   这里必须与 CFG_TUD_AUDIO_FUNC_1_EP_OUT_SW_BUF_SZ 保持一致（改了缓冲要一起改）。 */
void tud_audio_feedback_params_cb(uint8_t func_id, uint8_t alt_itf,
                                  audio_feedback_params_t *feedback_param)
{
    (void)func_id;
    (void)alt_itf;
    feedback_param->method = AUDIO_FEEDBACK_METHOD_FIFO_COUNT;
    feedback_param->sample_freq = UAC_SAMPLE_RATE;
    feedback_param->fifo_count.fifo_threshold =
        (uint16_t)(CFG_TUD_AUDIO_FUNC_1_EP_OUT_SW_BUF_SZ / 2);
}

/* ------------------------------------------------------------------ */
/* 播放任务（PSRAM 栈）：UAC FIFO → audio_pcm_write（EQ + DAC）          */
/* ------------------------------------------------------------------ */

static void uac_play_task(void *arg)
{
    (void)arg;
    /* 交织 int32 原始块 + 归一化 float 块：**放 PSRAM**（`EXT_RAM_BSS_ATTR` →
       `.ext_ram.bss`，CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y 时由链接脚本
       放进 PSRAM）。
       · 这两块原来静态占内部 RAM 7,698 B，而内部 RAM 已经紧张到把 LVGL 绘制缓冲
         逼降档（见 ideas_and_exps/IRAM_DMA_AUDIT.md §9）；
       · 只被本任务（任务上下文）读写：tud_audio_n_read() 拷进来、audio_pcm_write()
         读出去，**没有 DMA/ISR 访问**，所以放 PSRAM 安全（缓存被 flash 操作冻结时
         本任务会被 stall，不会有人碰它们）。 */
    static EXT_RAM_BSS_ATTR int32_t ibuf[UAC_COPY_FRAMES * 2];
    static EXT_RAM_BSS_ATTR float   fbuf[UAC_COPY_FRAMES * 2];
    uint32_t dropped = 0;
    bool traced_stream = false;
    bool traced_pcm = false;

    /* 每秒统计一次，供"爆音排查"用（串口在 USB 模式下是死的，靠 RTC 轨迹带出去）：
         PCM_LEVEL = 这一秒内 fbuf 峰值（0..65535 满幅）
         FIFO_MIN  = 这一秒内主机 OUT FIFO 的最低水位（帧）
         SHORT_SEC = 这一秒内 I2S 短写/超时次数增量（DAC 欠载的直接证据） */
    uint32_t win_start_ms = 0;
    uint32_t win_short_base = audio_pcm_short_writes();
    uint16_t win_fifo_min = 0xFFFF;
    uint16_t win_peak = 0;

    usb_trace_add(USB_TRACE_PLAY_TASK, 0);

    while (true) {
        if (!s_active) {
            s_play_idle = true;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        s_play_idle = false;
        if (!s_streaming) {
            /* 未开流：丢掉残留，等主机打开 alt=1 */
            if (tud_audio_n_available(0) != 0) {
                tud_audio_n_clear_ep_out_ff(0);
            }
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        if (!traced_stream) {
            traced_stream = true;
            usb_trace_add(USB_TRACE_STREAM_ON, 1);
        }

        const uint16_t avail = tud_audio_n_available(0);

        /* ---- 每秒打一次统计（爆音排查用；串口在 USB 模式下收不到，靠轨迹带出去） ---- */
        const uint16_t lvl_frames = (uint16_t)(avail / UAC_FRAME_BYTES);
        if (lvl_frames < win_fifo_min) {
            win_fifo_min = lvl_frames;
        }
        const uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        if (now_ms - win_start_ms >= 1000u) {
            const uint32_t shorts = audio_pcm_short_writes();
            usb_trace_add(USB_TRACE_PCM_LEVEL, win_peak);
            usb_trace_add(USB_TRACE_FIFO_MIN, win_fifo_min);
            usb_trace_add(USB_TRACE_SHORT_SEC,
                          (uint16_t)((shorts - win_short_base) & 0xFFFFu));
            win_start_ms = now_ms;
            win_short_base = shorts;
            win_fifo_min = 0xFFFF;
            win_peak = 0;
        }

        if (avail < UAC_FRAME_BYTES) {
            vTaskDelay(1);
            continue;
        }
        uint32_t frames = avail / UAC_FRAME_BYTES;
        if (frames > UAC_COPY_FRAMES) {
            /* FIFO 积压：只取一块，剩下的留给反馈端点去调节主机速率 */
            frames = UAC_COPY_FRAMES;
        }
        const uint16_t got = tud_audio_n_read(0, ibuf, (uint16_t)(frames * UAC_FRAME_BYTES));
        if (got < UAC_FRAME_BYTES) {
            vTaskDelay(1);
            continue;
        }
        const uint32_t n = got / UAC_FRAME_BYTES;
        if (!traced_pcm) {
            traced_pcm = true;
            usb_trace_add(USB_TRACE_FIRST_PCM, (uint16_t)n);
        }

        /* 24-bit 数据装在 32-bit 子槽里有几种可能，差一个量级就是 48dB
           （过响→全程削波 / 过轻→几乎听不见），不能写死：
             · LEFT24 ：左对齐，24 位有效值在 bit31..8，**低 8 位恒为 0**
                        （Windows usbaudio2 实测就是这种）；
             · RIGHT24：右对齐，有效值在 bit23..0，bit31..24 是符号扩展；
             · FULL32 ：主机直接发满 32 位（高位不是 bit23 的符号扩展）。
           首个**非静音**块按这三条特征判定一次后锁定（静音块全 0，怎么算都对）。
           ⚠ 上一版写死 RIGHT24，真机表现就是"能出声但全程削波"。 */
        if (s_pcm_mode < 0) {
            uint32_t peak = 0;
            bool low_byte_zero = true;
            bool sign_extended = true;
            for (uint32_t i = 0; i < n * 2u; i++) {
                const int32_t v = ibuf[i];
                const uint32_t mag = (v < 0) ? (uint32_t)(-(int64_t)v) : (uint32_t)v;
                if (mag > peak) {
                    peak = mag;
                }
                if ((v & 0xFF) != 0) {
                    low_byte_zero = false;
                }
                /* 右对齐 24bit 时 v>>23 只能是 0（正）或 -1（负） */
                const int32_t hi = v >> 23;
                if (hi != 0 && hi != -1) {
                    sign_extended = false;
                }
            }
            if (peak != 0) {
                if (low_byte_zero) {
                    s_pcm_mode = UAC_PCM_LEFT24;
                } else if (sign_extended) {
                    s_pcm_mode = UAC_PCM_RIGHT24;
                } else {
                    s_pcm_mode = UAC_PCM_FULL32;
                }
                usb_trace_add(USB_TRACE_PCM_PEAK, (uint16_t)(peak >> 16));
                usb_trace_add(USB_TRACE_PCM_ALIGN, (uint16_t)s_pcm_mode);
                ESP_LOGI(TAG, "PCM 24-in-32 mode=%s (first block peak=0x%08x)",
                         (s_pcm_mode == UAC_PCM_LEFT24)  ? "left24"
                         : (s_pcm_mode == UAC_PCM_RIGHT24) ? "right24"
                                                            : "full32",
                         (unsigned)peak);
            }
        }
        if (s_pcm_mode == UAC_PCM_LEFT24) {
            for (uint32_t i = 0; i < n * 2u; i++) {
                fbuf[i] = (float)(ibuf[i] >> 8) * (1.0f / 8388608.0f);
            }
        } else if (s_pcm_mode == UAC_PCM_FULL32) {
            for (uint32_t i = 0; i < n * 2u; i++) {
                fbuf[i] = (float)ibuf[i] * (1.0f / 2147483648.0f);
            }
        } else {
            /* 未判定（还没遇到非静音块，值都是 0）或 RIGHT24 */
            for (uint32_t i = 0; i < n * 2u; i++) {
                fbuf[i] = (float)ibuf[i] * (1.0f / 8388608.0f);
            }
        }
        /* 本块峰值（0..65535 满幅），每秒取最大，用于判断"是不是一直在满幅" */
        {
            float pk = 0.0f;
            for (uint32_t i = 0; i < n * 2u; i++) {
                const float a = (fbuf[i] < 0.0f) ? -fbuf[i] : fbuf[i];
                if (a > pk) {
                    pk = a;
                }
            }
            const uint16_t pk16 = (pk >= 1.0f) ? 0xFFFFu : (uint16_t)(pk * 65535.0f);
            if (pk16 > win_peak) {
                win_peak = pk16;
            }
        }
        audio_pcm_write(fbuf, n);

        if (dropped == 0 && tud_audio_n_available(0) > CFG_TUD_AUDIO_FUNC_1_EP_OUT_SW_BUF_SZ) {
            dropped++;
            ESP_LOGW(TAG, "UAC FIFO overrun hint (host rate higher than DAC)");
        }
    }
}

/* ------------------------------------------------------------------ */
/* 启动                                                                 */
/* ------------------------------------------------------------------ */

static esp_err_t uac_audio_prepare(void)
{
    if (!audio_is_initialized()) {
        esp_err_t err = audio_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "audio init failed: %s", esp_err_to_name(err));
            return err;
        }
    }

    /* 飞地 DAC EQ（与蓝牙接收共用一套），与播放器 EQ 互不影响 */
    char eq_name[EQ_FILE_NAME_MAX];
    eq_preset_t preset;
    if (config_store_get_dac_eq(eq_name, sizeof(eq_name), &preset)) {
        eq_apply(&preset);
        ESP_LOGI(TAG, "DAC EQ: %s (%u bands)", eq_name,
                 (unsigned)preset.band_count);
    } else {
        eq_apply(NULL);
    }

    s_volume = config_store_get_dac_volume(CONFIG_STORE_DAC_MODE_UAC);
    s_muted = false;
    uac_apply_volume();
    audio_set_replay_gain(AUDIO_REPLAY_GAIN_UNITY);

    esp_err_t err = audio_pcm_start(AUDIO_FS_48000);
    usb_trace_add(USB_TRACE_AUDIO_START, (uint16_t)(uint8_t)err);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "audio_pcm_start(48k) failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

usb_uac_result_t usb_uac_start(void)
{
    if (s_active || usb_device_installed()) {
        return USB_UAC_ERR_STATE;
    }

    if (uac_audio_prepare() != ESP_OK) {
        return USB_UAC_ERR_AUDIO;
    }

    if (s_play_task == NULL) {
        BaseType_t ok = task_create_psram_stack(uac_play_task, "usb_uac_play",
                                                UAC_TASK_STACK, NULL,
                                                UAC_TASK_PRIO, &s_play_task,
                                                UAC_TASK_CORE);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "create play task failed");
            return USB_UAC_ERR_NO_MEM;
        }
    }

    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    /* UAC 类的控制请求处理（音量/时钟/反馈）比 MSC 深，默认 4KB 栈在
       枚举/音量调节时偏紧；这里给 8KB（TinyUSB 任务栈，内部 RAM）。 */
    tusb_cfg.task.size = 8192;
    tusb_cfg.descriptor.device = &s_device_desc;
    tusb_cfg.descriptor.full_speed_config = s_config_fs;
    tusb_cfg.descriptor.high_speed_config = s_config_hs;
    tusb_cfg.descriptor.qualifier = &s_device_qualifier;
    tusb_cfg.descriptor.string = s_string_desc;
    tusb_cfg.descriptor.string_count =
        sizeof(s_string_desc) / sizeof(s_string_desc[0]);
    tusb_cfg.event_cb = uac_event_cb;
    tusb_cfg.event_arg = NULL;

    esp_err_t err = usb_device_install(USB_DEVICE_MODE_UAC, &tusb_cfg);
    if (err != ESP_OK) {
        return USB_UAC_ERR_USB;
    }

    s_active = true;
    ESP_LOGI(TAG, "USB audio ready: %u Hz / 24-bit / 2ch (UAC2), product \"%s\"",
             (unsigned)UAC_SAMPLE_RATE, s_string_desc[2]);
    return USB_UAC_OK;
}

bool usb_uac_is_active(void)
{
    return s_active;
}

void usb_uac_stop(void)
{
    if (!s_active) {
        return;
    }
    /* 先清 active：播放任务下次回到循环顶部就停止往 I2S 写。它可能正卡在
       audio_pcm_write 的 i2s 写里（带 200ms 超时），所以等待上限给 300ms。 */
    s_active = false;
    s_streaming = false;
    for (int waited = 0; waited < 300 && !s_play_idle; waited += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGI(TAG, "USB audio stopped (play task %s)",
             s_play_idle ? "idle" : "still busy");
}

bool usb_uac_host_mounted(void)
{
    return s_active && s_mounted;
}

bool usb_uac_is_streaming(void)
{
    return s_active && s_streaming;
}

void usb_uac_poll(void)
{
    if (!s_vol_dirty) {
        return;
    }
    s_vol_dirty = false;
    /* ⚠ 必须在内部 RAM 栈的任务上下文里落盘（这里由 LVGL/UI 定时器调用），
       不能放在播放任务（PSRAM 栈）或 TinyUSB 任务里：NVS commit 会关缓存。 */
    config_store_set_dac_volume(CONFIG_STORE_DAC_MODE_UAC, s_volume);
}

const char *usb_uac_result_text(usb_uac_result_t result)
{
    switch (result) {
    case USB_UAC_OK:
        return "USB 声卡已就绪";
    case USB_UAC_ERR_STATE:
        return "USB 已被其它模式占用";
    case USB_UAC_ERR_AUDIO:
        return "音频初始化失败";
    case USB_UAC_ERR_USB:
        return "USB 设备栈启动失败";
    case USB_UAC_ERR_NO_MEM:
        return "内存不足，无法启动 USB 声卡";
    default:
        return "USB 声卡启动失败";
    }
}
