// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/hardware/bt/bt_service.h"

#include <stdio.h>
#include <string.h>

#include "core/hardware/audio/audio.h"
#include "core/hardware/audio/bt_audio.h"
#include "core/hardware/audio/bt_a2dp_encoder.h"
#include "core/hardware/audio/bt_ldac_cie.h"
#include "core/hardware/audio/eq.h"
#include "core/hardware/bt/bt_stack.h"
#include "core/storage/bt_store.h"
#include "core/utils/power_service.h"

#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_sbc_def.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "bt_service";

#if defined(CONFIG_BT_A2DP_CODEC_AAC_ENABLED) && CONFIG_BT_A2DP_CODEC_AAC_ENABLED
#define BT_SVC_AAC_SUPPORTED 1
#else
#define BT_SVC_AAC_SUPPORTED 0
#endif

/* 临时调试开关：强制开机启动蓝牙并扫描（排查 BT 栈/内存问题用）。
 * 正常必须为 0：发布行为是"按 NVS 记忆的开关状态决定是否启动；
 * 主机不主动回连，但保持 page scan，已配对耳机可自己开机回连"。 */
#define BT_DEBUG_AUTOSTART_TEST 0

/* 广播名由 bt_stack 统一管理（交互域 Source）。这里保留宏只为兼容旧日志
   引用；实际设置见 bt_stack_set_device_name。 */
#define BT_LOCAL_DEVICE_NAME  BT_STACK_DEVICE_NAME

/* bt_svc 任务：内部 RAM 栈（会调用协议栈/NVS/音频，不能放 PSRAM）、Core1 */
#define BT_SVC_TASK_STACK   (6 * 1024)
#define BT_SVC_TASK_PRIO    5
#define BT_SVC_TASK_CORE    1

/* 扫描结果上限 */
#define BT_SCAN_MAX  16

/* 蓝牙开启后若持续这么久都没有连接到设备，自动关闭蓝牙（省电）。
   连接期间不计时；断开后重新开始计时。 */
#define BT_AUTO_OFF_NO_CONN_US  (3LL * 60LL * 1000LL * 1000LL)

/* AVRCP 事务标签 */
#define BT_AVRC_TL_GET_CAPS   0
#define BT_AVRC_TL_ABS_VOL    1
#define BT_AVRC_TL_VOL_NOTIFY 2

/* ------------------------------------------------------------------ */
/* 状态（UI 轮询，无需回调）                                            */
/* ------------------------------------------------------------------ */

static volatile bool          s_enabled = false;   /* 用户开关意图 */
static volatile bt_svc_power_t s_power = BT_SVC_POWER_OFF;
static bool                   s_stack_up = false;

static volatile bool     s_connected = false;
static volatile bool     s_streaming = false;
static volatile int      s_conn_index = -1;
/* 未连接计时起点（只由 bt_svc 任务读写）：0=未开始计时。
   蓝牙开启且未连接时计时，连接成功后清零，3 分钟内仍未连接则自动关闭。 */
static int64_t           s_no_conn_since_us = 0;
static volatile uint32_t s_out_fs = 0;
static volatile bool     s_codec_unsupported = false;

static esp_bd_addr_t s_peer_bda = {0};
static char          s_peer_name[BT_STORE_NAME_MAX] = "";

static esp_a2d_conn_hdl_t s_conn_hdl = 0;

/* 信号强度（仅用于 UI 的"信号好/中/差"）：连接期间由 bt_svc 任务每 ~3s
 * 发一次标准 HCI Read RSSI，结果在 GAP 回调里更新缓存。
 *
 * ⚠ 返回值是**相对 golden receive power range 的 delta**（0 = 落在理想窗口
 *   内，正数 = 高于上限，负数 = 低于下限），不是 dBm。S31 控制器只实现
 *   标准 Read RSSI（`libbredr_app.a` 里有 hci_rd_rssi_handler /
 *   olc_acl_rssi_diff_read），没有 Espressif 的 "ACL real RSSI" VS 命令，
 *   所以拿不到绝对 dBm，UI 只做三档提示。
 * -128 = 未知（未连接 / 还没读到）。 */
static volatile int  s_rssi_delta = -128;
static volatile bool s_rssi_pending = false;  /* 已发请求、等事件 */
static int64_t       s_rssi_last_us = 0;      /* 上次发请求的时刻（节流用） */

/* 流请求（audio_pcm_start/stop 驱动） */
static volatile bool s_want_stream = false;
static volatile bool s_stream_pending = false;

/* 设备切换：已连着 A 时用户点了 B → 先断开 A，等 link down 后再连 B。
 * 连接失败不回退 A（用户明确要求）。超时 5s 自动取消，避免 A 长时间
 * 不掉线时残留一个"以后突然连 B"的定时炸弹。 */
static volatile bool s_pending_valid = false;
static uint8_t       s_pending_bda[6] = {0};
static esp_timer_handle_t s_switch_timer = NULL;

/* AVRCP 状态 */
static volatile bool s_avrc_connected = false;
static esp_avrc_rn_evt_cap_mask_t s_rn_cap;

/* 扫描结果 */
typedef struct {
    uint8_t bda[6];
    char    name[BT_STORE_NAME_MAX];
    int     rssi;
} bt_scan_ent_t;

/* 扫描结果：16×~80B=1.3KB，放 PSRAM（内部 RAM 要留给蓝牙控制器），
   init 时分配；指针为空时所有扫描接口视为空表。 */
static bt_scan_ent_t *s_scan = NULL;
static int            s_scan_count = 0;
static portMUX_TYPE   s_scan_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool  s_scanning = false;

/* ------------------------------------------------------------------ */
/* 命令队列 / 任务                                                      */
/* ------------------------------------------------------------------ */

typedef enum {
    CMD_START = 0,
    CMD_STOP,
    CMD_CONNECT,
    CMD_DISCONNECT,
    CMD_SCAN_START,
    CMD_SCAN_STOP,
    CMD_PAIR,
    CMD_FORGET,
    CMD_STREAM_START,
    CMD_STREAM_STOP,
    CMD_LINK_UP,
    CMD_LINK_DOWN,
    CMD_SET_OUT_FS,
    CMD_RESTART_BT,
} bt_cmd_type_t;

typedef struct {
    bt_cmd_type_t type;
    int           idx;
    uint8_t       bda[6];
    uint8_t       vol;
    char          name[BT_STORE_NAME_MAX];
} bt_cmd_t;

static QueueHandle_t s_queue = NULL;
static TaskHandle_t  s_task = NULL;
static esp_timer_handle_t s_stream_timer = NULL;

/* GAP 扫描模式（定义在 GAP 回调一节，连接生命周期里会用到） */
static void bt_scan_mode_idle(void);
static void bt_scan_mode_connected(void);
static void bt_connect_bda(const uint8_t bda[6]);
static esp_err_t bt_source_stack_start(void);
static void bt_source_stack_stop(void);
/* Source 策略回调注册（bt_stack 在 profile init 前调用；定义在启动函数之后） */
static esp_err_t bt_source_register_callbacks(void);

static void bt_post(bt_cmd_type_t type, int idx, const uint8_t *bda,
                    const char *name, uint8_t vol)
{
    if (s_queue == NULL) {
        return;
    }
    bt_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = type;
    cmd.idx = idx;
    if (bda != NULL) {
        memcpy(cmd.bda, bda, 6);
    }
    if (name != NULL) {
        snprintf(cmd.name, sizeof(cmd.name), "%s", name);
    }
    cmd.vol = vol;
    /* 协议栈回调任务里不能阻塞：队列满就直接丢弃并记日志（状态可由定时器补发） */
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "cmd queue full, drop type %d", (int)type);
    }
}

/* ------------------------------------------------------------------ */
/* 工具                                                                 */
/* ------------------------------------------------------------------ */

/* 音量档位 ↔ AVRCP 绝对音量（0~127）：映射实现已收敛到 bt_stack（飞地
 * 蓝牙接收也要用同一套满范围映射）。这里的包装只保留调用点可读性。 */
static uint8_t level_to_absvol(uint8_t level)
{
    return bt_stack_level_to_absvol(level);
}

static uint8_t absvol_to_level(uint8_t vol127)
{
    return bt_stack_absvol_to_level(vol127);
}

/* 在能力位图里按偏好顺序选一个（返回位值，0 = 都不支持） */
static uint8_t pick_bit(uint8_t mask, const uint8_t *prefs, int n)
{
    for (int i = 0; i < n; i++) {
        if (mask & prefs[i]) {
            return prefs[i];
        }
    }
    return 0;
}

/* 扫描缓存里按地址找名字；找不到返回空串 */
static void scan_lookup_name(const uint8_t bda[6], char *out, size_t out_size)
{
    out[0] = '\0';
    if (s_scan == NULL) {
        return;
    }
    taskENTER_CRITICAL(&s_scan_mux);
    for (int i = 0; i < s_scan_count; i++) {
        if (memcmp(s_scan[i].bda, bda, 6) == 0) {
            snprintf(out, out_size, "%s", s_scan[i].name);
            break;
        }
    }
    taskEXIT_CRITICAL(&s_scan_mux);
}

/* ------------------------------------------------------------------ */
/* 音频联动                                                             */
/* ------------------------------------------------------------------ */

/* 绝对音量发送（audio_set_volume_level → 这里 → AVRCP CT） */
static void bt_absvol_send(uint8_t level)
{
    if (!s_avrc_connected || !s_stack_up) {
        return;
    }
    uint8_t v = level_to_absvol(level);
    esp_avrc_ct_send_set_absolute_volume_cmd(BT_AVRC_TL_ABS_VOL, v);
}

/* 按需启停 1s 起流重试定时器：只有"栈已启动 + 已连接 + 想播放 + 还没起流"
   四个条件同时成立时才运行。之前无条件每秒醒一次，蓝牙关闭/未连接/暂停时
   也白白消耗唤醒；现在由状态迁移和播放请求显式同步。 */
static void bt_stream_timer_sync(void)
{
    if (s_stream_timer == NULL) {
        return;
    }
    bool need = s_stack_up && s_connected && s_want_stream && !s_streaming;
    bool active = esp_timer_is_active(s_stream_timer);
    if (need && !active) {
        esp_timer_start_periodic(s_stream_timer, 1000 * 1000);
    } else if (!need && active) {
        esp_timer_stop(s_stream_timer);
    }
}

/* 播放开始/暂停 → 请求 A2DP 起流/挂起（bt_audio 注册，任意任务调用） */
static void bt_audio_stream_request_cb(bool start)
{
    s_want_stream = start;
    bt_stream_timer_sync();
    if (!s_stack_up || !s_connected) {
        return;
    }
    bt_post(start ? CMD_STREAM_START : CMD_STREAM_STOP, -1, NULL, NULL, 0);
}

/* 1s 周期：连接后若还想播放但流没起来，重试（媒体通道 ACK 可能忙） */
static void bt_stream_timer_cb(void *arg)
{
    (void)arg;
    if (s_stack_up && s_connected && s_want_stream && !s_streaming &&
        !s_stream_pending) {
        bt_post(CMD_STREAM_START, -1, NULL, NULL, 0);
    }
}

/* 设备切换超时：5s 内旧设备一直没断开 → 取消这次切换，避免很久以后
 * 关掉 A 时突然去连 B。 */
static void bt_switch_timer_cb(void *arg)
{
    (void)arg;
    if (s_pending_valid) {
        s_pending_valid = false;
        ESP_LOGW(TAG, "switch: pending connect timed out, cancelled");
    }
}

/* 经典蓝牙同一控制器里，inquiry 会占用收发时隙。实测在搜索刚点选设备后
 * 立即连接并起流，inquiry 还会在后台持续约 10 秒，期间 A2DP 编码器发送
 * 队列连续溢出，最终 supervision timeout 断链。配对/链路建立和开始播放
 * 前必须先把 discovery 停下来，等控制器确认 STOPPED 后再继续。 */
static void bt_cancel_discovery_for_audio(const char *reason)
{
    if (!s_scanning) {
        return;
    }
    esp_err_t err = esp_bt_gap_cancel_discovery();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "cancel discovery before %s failed: %s",
                 reason, esp_err_to_name(err));
        return;
    }
    for (int i = 0; i < 100 && s_scanning; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_scanning) {
        ESP_LOGW(TAG, "discovery still active before %s", reason);
    } else {
        ESP_LOGI(TAG, "discovery stopped before %s", reason);
    }
}

/* 连接成功后的重活（bt_svc 任务上下文）：应用设备音量/EQ、切换输出、起流 */
static void bt_link_up(const uint8_t bda[6])
{
    /* CMD_LINK_UP 可能在队列里排队期间链路又断了/换设备了：过期事件不能
     * 再把输出切到蓝牙（否则会覆盖新链路或留下没有链路的 BT 输出） */
    if (!s_connected || memcmp(bda, s_peer_bda, 6) != 0) {
        ESP_LOGW(TAG, "stale link up ignored");
        return;
    }
    /* 已经连上（可能是目标耳机自己回连，也可能是旧耳机又连回来）：
     * 取消尚未完成的切换，避免稍后再把这条链路拆掉 */
    if (s_pending_valid) {
        s_pending_valid = false;
        if (s_switch_timer != NULL) {
            esp_timer_stop(s_switch_timer);
        }
        ESP_LOGI(TAG, "switch: cancelled, a link is already up");
    }
    bt_cancel_discovery_for_audio("link up");
    int idx = bt_store_find(bda);
    if (idx < 0) {
        char name[BT_STORE_NAME_MAX];
        scan_lookup_name(bda, name, sizeof(name));
        idx = bt_store_add(bda, name[0] ? name : "蓝牙耳机",
                           audio_get_volume_level());
    }
    if (idx < 0) {
        /* 设备表满：不应发生（配对入口已检查），兜底断开避免状态错乱 */
        ESP_LOGW(TAG, "device table full on link up, disconnect");
        esp_a2d_source_disconnect((uint8_t *)bda);
        return;
    }
    s_conn_index = idx;

    bt_device_t dev;
    memset(&dev, 0, sizeof(dev));
    bt_store_get(idx, &dev);
    if (dev.name[0] != '\0') {
        snprintf(s_peer_name, sizeof(s_peer_name), "%s", dev.name);
    }

    if (!s_out_fs) {
        s_out_fs = 44100;   /* 默认 44.1k（caps 事件会纠正） */
    }

    /* 设备配置优先：音量/EQ 用该设备记录（连接期间不写 config_store） */
    audio_bt_profile_enter(dev.volume, dev.eq_valid ? &dev.eq : NULL);
    audio_bt_output_enable(s_out_fs);

    ESP_LOGI(TAG, "linked: slot %d \"%s\", volume %u, EQ %s, fs %u",
             idx, s_peer_name, (unsigned)dev.volume, dev.eq_valid ? "on" : "off",
             (unsigned)s_out_fs);

    /* 单链路：已连着耳机时关掉 page scan。否则其它已配对耳机（尤其喜欢
     * 自动回连的）会不断 page 我们，Bluedroid 在"已有 AV SCB"时会报
     * av scb not available / BTA_AV_OPEN_EVT FAILED / Out of ccbs，
     * 既刷屏又可能制造过期的 AVRCP 状态。断开后恢复可连接。 */
    bt_scan_mode_connected();
}

/* 断开后的收尾：切回 DAC、恢复配置槽位音量/EQ */
static void bt_link_down(void)
{
    audio_bt_output_disable();
    audio_bt_profile_leave();
    bt_audio_notify_streaming(false);
    s_conn_index = -1;
    s_peer_name[0] = '\0';
    s_out_fs = 0;
    s_streaming = false;
    s_stream_pending = false;
    s_rssi_delta = -128;      /* 信号强度失效（详情页显示"已连接"但不带档位） */
    s_rssi_pending = false;
    bt_store_flush_pending(true);
    ESP_LOGI(TAG, "link down, output restored to DAC");
    /* 断开后重新允许已配对耳机主动回连 */
    bt_scan_mode_idle();

    /* 用户点了另一台设备：旧链路已收尾，稍等协议栈释放 AV SCB 后连目标。
     * ⚠ 不重启协议栈：实测重启后 Bluedroid 的 SDP/AVDTP 状态会残留，
     * 反而导致 host 主动连接全部失效（耳机自己回连仍可用）。 */
    if (s_pending_valid) {
        uint8_t bda[6];
        memcpy(bda, s_pending_bda, 6);
        s_pending_valid = false;
        if (s_switch_timer != NULL) {
            esp_timer_stop(s_switch_timer);
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        ESP_LOGI(TAG, "switch: link down, connecting pending device");
        bt_connect_bda(bda);
    }
}

/* ------------------------------------------------------------------ */
/* GAP 回调                                                             */
/* ------------------------------------------------------------------ */

/* 信号强度轮询（bt_svc 任务上下文）：连接期间每 ~3s 发一次标准 HCI Read RSSI。
 * 控制器直接回"最近一次收到包的 RSSI"，不需要空口交互，不会打断 sniff；
 * 结果在 gap_cb 的 ESP_BT_GAP_READ_RSSI_DELTA_EVT 里更新缓存。
 * 常驻轮询（而不是等 UI 请求）更简单：连接期间每 3s 一条 HCI 命令，
 * 开销可以忽略，详情页打开时永远是新鲜值。 */
static void bt_rssi_poll(void)
{
    if (!s_connected) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (s_rssi_pending) {
        if (now - s_rssi_last_us < 3000000) {
            return;          /* 等事件（正常几 ms 内到） */
        }
        s_rssi_pending = false;   /* 事件丢了（控制器异常）：解除挂起，下次重发 */
    }
    if (now - s_rssi_last_us < 2500000) {   /* 与 3s 轮询周期配合的节流 */
        return;
    }
    s_rssi_last_us = now;
    s_rssi_pending = true;
    if (esp_bt_gap_read_rssi_delta(s_peer_bda) != ESP_OK) {
        s_rssi_pending = false;
    }
}

/* 空闲态扫描模式：可连接、不可发现。
 *
 * 这是"耳机主动回连"的关键：BR/EDR 的 page scan 关闭时（NON_CONNECTABLE），
 * 已配对耳机开机后根本 page 不到我们；开着 page scan 且不开 inquiry scan，
 * 耳机能按自己记的地址直连，同时又不会出现在附近设备的搜索列表里。
 * 发现（配对）期间才临时改成 CONNECTABLE + GENERAL_DISCOVERABLE。 */
static void bt_scan_mode_idle(void)
{
    if (s_stack_up && s_power == BT_SVC_POWER_ON) {
        bt_stack_set_scan_mode(true, false);
    }
}

/* 已连接态：不 page scan、不可发现。单链路设计下避免其它耳机反复
 * page（Bluedroid 已有 AV SCB 时只会报错），也省一点待机功耗。 */
static void bt_scan_mode_connected(void)
{
    if (s_stack_up && s_power == BT_SVC_POWER_ON && !s_scanning) {
        bt_stack_set_scan_mode(false, false);
    }
}

static void scan_add(const uint8_t *bda, const char *name, int rssi)
{
    if (name == NULL || name[0] == '\0' || s_scan == NULL) {
        return;
    }
    taskENTER_CRITICAL(&s_scan_mux);
    for (int i = 0; i < s_scan_count; i++) {
        if (memcmp(s_scan[i].bda, bda, 6) == 0) {
            /* 已存在：更新名字/RSSI */
            snprintf(s_scan[i].name, sizeof(s_scan[i].name), "%s", name);
            s_scan[i].rssi = rssi;
            taskEXIT_CRITICAL(&s_scan_mux);
            return;
        }
    }
    if (s_scan_count < BT_SCAN_MAX) {
        memcpy(s_scan[s_scan_count].bda, bda, 6);
        snprintf(s_scan[s_scan_count].name, sizeof(s_scan[s_scan_count].name),
                 "%s", name);
        s_scan[s_scan_count].rssi = rssi;
        s_scan_count++;
    }
    taskEXIT_CRITICAL(&s_scan_mux);
}

/* GAP 事件（由 bt_stack 的公共 GAP 回调**转发**过来）：只处理 Source 策略
 * 关心的事件——扫描结果、扫描状态、配对完成、RSSI。
 * 配对确认（SSP）/ legacy PIN / ACL 断开日志等公共事件已在 bt_stack 里统一
 * 处理，这里不再重复（飞地 Sink 也复用同一套公共处理）。 */
static void bt_service_gap_event(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
        const uint8_t *bda = param->disc_res.bda;
        uint8_t *eir = NULL;
        int rssi = -128;
        char name[BT_STORE_NAME_MAX] = "";
        for (int i = 0; i < param->disc_res.num_prop; i++) {
            esp_bt_gap_dev_prop_t *p = &param->disc_res.prop[i];
            switch (p->type) {
            case ESP_BT_GAP_DEV_PROP_RSSI:
                rssi = *(int8_t *)p->val;
                break;
            case ESP_BT_GAP_DEV_PROP_EIR:
                eir = (uint8_t *)p->val;
                break;
            case ESP_BT_GAP_DEV_PROP_BDNAME:
                if (p->len > 0) {
                    size_t n = p->len < sizeof(name) - 1 ? p->len : sizeof(name) - 1;
                    memcpy(name, p->val, n);
                    name[n] = '\0';
                }
                break;
            default:
                break;
            }
        }
        if (eir != NULL) {
            uint8_t len = 0;
            uint8_t *nm = esp_bt_gap_resolve_eir_data(
                eir, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
            if (nm == NULL) {
                nm = esp_bt_gap_resolve_eir_data(
                    eir, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
            }
            if (nm != NULL && len > 0) {
                size_t n = len < sizeof(name) - 1 ? len : sizeof(name) - 1;
                memcpy(name, nm, n);
                name[n] = '\0';
            }
        }
        scan_add(bda, name, rssi);
        break;
    }
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        s_scanning = (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STARTED);
        if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            /* 扫描结束回到"可连接但不可发现"：已配对的耳机开机后能自己
             * 主动回连（page scan），但不会出现在别人的搜索结果里。
             * 若此时已连着耳机，则保持不可连接（单链路）。 */
            if (s_connected) {
                bt_scan_mode_connected();
            } else {
                bt_scan_mode_idle();
            }
            ESP_LOGI(TAG, "discovery finished (%d device(s))", bt_service_scan_count());
        }
        break;
    case ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT:
        /* 仅记录日志；切换改为重启协议栈，不再依赖 ACL 事件时序 */
        ESP_LOGD(TAG, "ACL disconnected (reason %d)",
                 (int)param->acl_disconn_cmpl_stat.reason);
        break;
    case ESP_BT_GAP_READ_RSSI_DELTA_EVT:
        /* 标准 HCI Read RSSI 的结果（相对 golden range 的 delta，不是 dBm）。
         * 只更新缓存；不打日志（2026-11 用户要求：串口保持干净）。 */
        s_rssi_pending = false;
        if (param->read_rssi_delta.stat == ESP_BT_STATUS_SUCCESS) {
            s_rssi_delta = param->read_rssi_delta.rssi_delta;
        } else {
            ESP_LOGD(TAG, "read rssi failed: stat=%d",
                     (int)param->read_rssi_delta.stat);
        }
        break;
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        ESP_LOGI(TAG, "auth complete: stat=%d name=%s", (int)param->auth_cmpl.stat,
                 (char *)param->auth_cmpl.device_name);
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            char nm[BT_STORE_NAME_MAX];
            scan_lookup_name(param->auth_cmpl.bda, nm, sizeof(nm));
            int idx = bt_store_find(param->auth_cmpl.bda);
            if (idx >= 0 && nm[0] != '\0') {
                bt_store_update_name(idx, nm);
            }
        }
        break;
    case ESP_BT_GAP_PIN_REQ_EVT:
    case ESP_BT_GAP_CFM_REQ_EVT:
    case ESP_BT_GAP_KEY_NOTIF_EVT:
    case ESP_BT_GAP_KEY_REQ_EVT:
        /* 公共配对流程：bt_stack 已处理，不会转发到这里（保留空分支防御） */
        break;
    case ESP_BT_GAP_GET_DEV_NAME_CMPL_EVT:
        ESP_LOGI(TAG, "local device name: %s", (char *)param->get_dev_name_cmpl.name);
        break;
    default:
        ESP_LOGD(TAG, "gap event %d", (int)event);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* A2DP 回调                                                            */
/* ------------------------------------------------------------------ */

/* 协商 SBC/AAC/LDAC 参数：
   LDAC（NON_A2DP 厂商 CIE）优先于 AAC/SBC——SEP 注册时 LDAC 的 seid 最小，
   最终选哪个以耳机上报的 caps 为准；用户可在设置里限制编码偏好。
   SBC 优先 44.1kHz（与 CD 音源一致、多数耳机原生支持，避免重采样），其次 48kHz，
   最后 32kHz；都不支持则标记不支持。
   AAC（M24）按对端 caps 选 44.1k → 48k → 32k，声道 stereo → mono，
   object type MPEG-4 LC → MPEG-2 LC；码率上限 256kbps。 */
static void a2d_choose_pref(esp_a2d_conn_hdl_t hdl, const esp_a2d_mcc_t *caps)
{
    if (caps == NULL) {
        ESP_LOGE(TAG, "sink codec caps is NULL");
        s_codec_unsupported = true;
        return;
    }
    const uint8_t codec_pref = bt_a2dp_encoder_get_pref();

    if (caps->type == ESP_A2D_MCT_NON_A2DP) {
        if (!bt_ldac_cie_valid(caps->cie.vendor_info, false)) {
            /* 其他厂商/未知 NON_A2DP 编码：跳过，不覆盖已确定的状态 */
            ESP_LOGI(TAG, "ignore non-A2DP vendor codec");
            return;
        }
        if (codec_pref != BT_CODEC_PREF_AUTO && codec_pref != BT_CODEC_PREF_LDAC) {
            ESP_LOGI(TAG, "sink reports LDAC, skipped by codec preference %u",
                     (unsigned)codec_pref);
            return;
        }
        uint8_t caps_rate = caps->cie.vendor_info[6] & BT_LDAC_RATES;
        if (caps_rate == 0) {
            ESP_LOGW(TAG, "sink LDAC caps no 44.1k/48k support (0x%02x)",
                     (unsigned)caps->cie.vendor_info[6]);
            return;
        }
        uint8_t rate = (caps_rate & BT_LDAC_RATE_44100)
                           ? BT_LDAC_RATE_44100 : BT_LDAC_RATE_48000;
        /* 协议栈不支持通过 set_pref_mcc 设置 NON_A2DP 偏好；LDAC 已在
           bt_a2dp_encoder_register_seps() 里作为 seid 0 优先注册，默认协商
           就会选 LDAC（本事件到达说明当前选中的已是 LDAC）。 */
        s_codec_unsupported = false;
        ESP_LOGI(TAG, "pref LDAC accepted: %u Hz stereo (seid order negotiation)",
                 rate == BT_LDAC_RATE_44100 ? 44100u : 48000u);
        return;
    }
    if (caps->type == ESP_A2D_MCT_M24) {
        if (codec_pref == BT_CODEC_PREF_SBC || codec_pref == BT_CODEC_PREF_LDAC) {
            ESP_LOGI(TAG, "sink reports AAC, skipped by codec preference %u",
                     (unsigned)codec_pref);
            return;
        }
#if BT_SVC_AAC_SUPPORTED
        const esp_a2d_cie_m24_t *a = &caps->cie.m24_info;
        uint8_t sf1 = 0;
        uint8_t sf2 = 0;
        if (a->samp_freq1 & ESP_A2D_M24_CIE_SF1_44K) {
            sf1 = ESP_A2D_M24_CIE_SF1_44K;
        } else if (a->samp_freq2 & ESP_A2D_M24_CIE_SF2_48K) {
            sf2 = ESP_A2D_M24_CIE_SF2_48K;
        } else if (a->samp_freq1 & ESP_A2D_M24_CIE_SF1_32K) {
            sf1 = ESP_A2D_M24_CIE_SF1_32K;
        }
        uint8_t ch = (a->ch & ESP_A2D_M24_CIE_CH_2) ? ESP_A2D_M24_CIE_CH_2 :
                     ((a->ch & ESP_A2D_M24_CIE_CH_1) ? ESP_A2D_M24_CIE_CH_1 : 0);
        uint8_t obj = (a->obj_type & ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC)
                          ? ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC
                          : ((a->obj_type & ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC)
                                 ? ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC
                                 : 0);
        if ((sf1 == 0 && sf2 == 0) || ch == 0 || obj == 0) {
            ESP_LOGE(TAG, "sink AAC caps unsupported (sf1=0x%x sf2=0x%x ch=0x%x obj=0x%x)",
                     (unsigned)a->samp_freq1, (unsigned)a->samp_freq2,
                     (unsigned)a->ch, (unsigned)a->obj_type);
            s_codec_unsupported = true;
            return;
        }
        uint32_t br = ((uint32_t)(a->br1 & ESP_A2D_M24_CIE_BR1_MSK) << 16) |
                      ((uint32_t)a->br2 << 8) | (uint32_t)a->br3;
        if (br == 0 || br > 256000u) {
            br = 256000u;
        }
        esp_a2d_mcc_t pref;
        memset(&pref, 0, sizeof(pref));
        pref.type = ESP_A2D_MCT_M24;
        pref.cie.m24_info.drc = ESP_A2D_M24_CIE_DRC_NS;
        pref.cie.m24_info.obj_type = obj;
        pref.cie.m24_info.samp_freq1 = sf1;
        pref.cie.m24_info.samp_freq2 = sf2;
        pref.cie.m24_info.ch = ch;
        pref.cie.m24_info.vbr = ESP_A2D_M24_CIE_VBR_NS;
        pref.cie.m24_info.br1 = (uint8_t)((br >> 16) & ESP_A2D_M24_CIE_BR1_MSK);
        pref.cie.m24_info.br2 = (uint8_t)((br >> 8) & ESP_A2D_M24_CIE_BR2_MSK);
        pref.cie.m24_info.br3 = (uint8_t)(br & ESP_A2D_M24_CIE_BR3_MSK);
        esp_err_t err = esp_a2d_source_set_pref_mcc(hdl, &pref);
        s_codec_unsupported = false;
        uint32_t fs = (sf2 != 0) ? 48000 :
                      (sf1 == ESP_A2D_M24_CIE_SF1_44K ? 44100 : 32000);
        ESP_LOGI(TAG, "pref AAC: %u Hz ch=0x%x obj=0x%x br=%u (%s)",
                 (unsigned)fs, (unsigned)ch, (unsigned)obj, (unsigned)br,
                 esp_err_to_name(err));
#else
        ESP_LOGW(TAG, "sink codec report is AAC (M24), but AAC encoder is disabled");
        s_codec_unsupported = true;
#endif
        return;
    }
    if (caps->type != ESP_A2D_MCT_SBC) {
        ESP_LOGE(TAG, "sink codec is not SBC (type=%d)", caps ? (int)caps->type : -1);
        s_codec_unsupported = true;
        return;
    }
    if (codec_pref == BT_CODEC_PREF_AAC || codec_pref == BT_CODEC_PREF_LDAC) {
        ESP_LOGI(TAG, "sink reports SBC, skipped by codec preference %u",
                 (unsigned)codec_pref);
        return;
    }
    const esp_a2d_cie_sbc_t *s = &caps->cie.sbc_info;

    static const uint8_t sf_pref[] = {
        ESP_A2D_SBC_CIE_SF_44K, ESP_A2D_SBC_CIE_SF_48K,
        ESP_A2D_SBC_CIE_SF_32K,
    };
    uint8_t sf = pick_bit(s->samp_freq, sf_pref, 3);
    if (sf == 0) {
        ESP_LOGE(TAG, "sink SBC does not support 44.1k/48k/32k (mask=0x%x)",
                 (unsigned)s->samp_freq);
        s_codec_unsupported = true;
        return;
    }
    s_codec_unsupported = false;

    static const uint8_t ch_pref[] = {
        ESP_A2D_SBC_CIE_CH_MODE_STEREO,
        ESP_A2D_SBC_CIE_CH_MODE_MONO,
    };
    static const uint8_t bl_pref[] = {
        ESP_A2D_SBC_CIE_BLOCK_LEN_16, ESP_A2D_SBC_CIE_BLOCK_LEN_12,
        ESP_A2D_SBC_CIE_BLOCK_LEN_8, ESP_A2D_SBC_CIE_BLOCK_LEN_4,
    };
    static const uint8_t sb_pref[] = {
        ESP_A2D_SBC_CIE_NUM_SUBBANDS_8, ESP_A2D_SBC_CIE_NUM_SUBBANDS_4,
    };
    static const uint8_t al_pref[] = {
        ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS, ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR,
    };

    esp_a2d_mcc_t pref;
    memset(&pref, 0, sizeof(pref));
    pref.type = ESP_A2D_MCT_SBC;
    pref.cie.sbc_info.samp_freq    = sf;
    pref.cie.sbc_info.ch_mode      = pick_bit(s->ch_mode, ch_pref, 2);
    pref.cie.sbc_info.block_len    = pick_bit(s->block_len, bl_pref, 4);
    pref.cie.sbc_info.num_subbands = pick_bit(s->num_subbands, sb_pref, 2);
    pref.cie.sbc_info.alloc_mthd   = pick_bit(s->alloc_mthd, al_pref, 2);
    if (pref.cie.sbc_info.ch_mode == 0 || pref.cie.sbc_info.block_len == 0 ||
        pref.cie.sbc_info.num_subbands == 0 || pref.cie.sbc_info.alloc_mthd == 0) {
        ESP_LOGE(TAG, "sink SBC caps incomplete, use defaults");
        pref.cie.sbc_info.ch_mode      = ESP_A2D_SBC_CIE_CH_MODE_STEREO;
        pref.cie.sbc_info.block_len    = ESP_A2D_SBC_CIE_BLOCK_LEN_16;
        pref.cie.sbc_info.num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_8;
        pref.cie.sbc_info.alloc_mthd   = ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS;
    }
    /* bitpool：在耳机能力范围内取尽量高（53 是 A2DP 高质量档，约 328kbps@48k） */
    uint8_t min_bp = s->min_bitpool < 2 ? 2 : s->min_bitpool;
    uint8_t max_bp = s->max_bitpool > 53 ? 53 : s->max_bitpool;
    if (max_bp < min_bp) {
        max_bp = min_bp;
    }
    pref.cie.sbc_info.min_bitpool = min_bp;
    pref.cie.sbc_info.max_bitpool = max_bp;

    esp_err_t err = esp_a2d_source_set_pref_mcc(hdl, &pref);
    uint32_t fs = (sf == ESP_A2D_SBC_CIE_SF_48K) ? 48000 :
                  (sf == ESP_A2D_SBC_CIE_SF_32K) ? 32000 : 44100;
    ESP_LOGI(TAG, "pref SBC: %u Hz ch=0x%x bl=0x%x sb=0x%x alloc=0x%x bp=%u..%u (%s)",
             (unsigned)fs, (unsigned)pref.cie.sbc_info.ch_mode,
             (unsigned)pref.cie.sbc_info.block_len,
             (unsigned)pref.cie.sbc_info.num_subbands,
             (unsigned)pref.cie.sbc_info.alloc_mthd, (unsigned)min_bp,
             (unsigned)max_bp, esp_err_to_name(err));
    (void)fs;
    /* ⚠ 这里**只表达偏好**，不写 s_out_fs：实际生效的采样率以协议栈的
       ESP_A2D_AUDIO_CFG_EVT 为准（真机实测过：首连时栈可能先用 44.1k 默认值，
       此时若按 48k 喂 PCM，播放速度会快约 8.8%）。 */
}

static void a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT:
        if (param->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            /* 单链路设计：已连着 A 时又收到 B 的 CONNECTED（理论上栈会拒绝，
             * 这里兜底）——保持当前 A，断开 B，避免 s_peer_bda/设备槽位被覆盖 */
            if (s_connected && memcmp(param->conn_stat.remote_bda, s_peer_bda, 6) != 0) {
                ESP_LOGW(TAG, "A2DP connect for another device while \"%s\" active, reject",
                         s_peer_name);
                esp_a2d_source_disconnect((uint8_t *)param->conn_stat.remote_bda);
                break;
            }
            s_connected = true;
            s_conn_hdl = param->conn_stat.conn_hdl;
            memcpy(s_peer_bda, param->conn_stat.remote_bda, 6);
            /* 外部编码器：记录连接句柄与对端 MTU（决定单包帧数） */
            bt_a2dp_encoder_set_link((uint16_t)s_conn_hdl,
                                     param->conn_stat.audio_mtu);
            ESP_LOGI(TAG, "A2DP connected %02X:%02X:%02X:%02X:%02X:%02X, conn_hdl=%u, mtu=%u",
                     param->conn_stat.remote_bda[0], param->conn_stat.remote_bda[1],
                     param->conn_stat.remote_bda[2], param->conn_stat.remote_bda[3],
                     param->conn_stat.remote_bda[4], param->conn_stat.remote_bda[5],
                     (unsigned)s_conn_hdl, (unsigned)param->conn_stat.audio_mtu);
            bt_post(CMD_LINK_UP, -1, s_peer_bda, NULL, 0);
            bt_stream_timer_sync();
        } else if (param->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            /* ⚠ 第二副耳机在 A 已连接时尝试回连，Bluedroid 会先报
             * BTA_AV_OPEN_EVT::FAILED，再给一个"从未连接成功"的
             * DISCONNECTED 事件；如果无条件走 link_down，会把正在放的 A
             * 一起拆掉。这里按 bda/当前状态过滤：
             *   - 从未连上（s_connected=false）→ 没有可收尾的链路，忽略；
             *   - 断开的不是当前对端 → 过期/别人的事件，忽略。 */
            if (!s_connected) {
                ESP_LOGI(TAG, "A2DP disconnect without active link (%02X:%02X:%02X:%02X:%02X:%02X, reason %d), ignore",
                         param->conn_stat.remote_bda[0], param->conn_stat.remote_bda[1],
                         param->conn_stat.remote_bda[2], param->conn_stat.remote_bda[3],
                         param->conn_stat.remote_bda[4], param->conn_stat.remote_bda[5],
                         (int)param->conn_stat.disc_rsn);
                break;
            }
            if (memcmp(param->conn_stat.remote_bda, s_peer_bda, 6) != 0) {
                ESP_LOGW(TAG, "ignore A2DP disconnect for a non-active device");
                break;
            }
            ESP_LOGI(TAG, "A2DP disconnected (reason %d)",
                     (int)param->conn_stat.disc_rsn);
            s_connected = false;
            s_streaming = false;
            s_want_stream = false;
            s_stream_pending = false;
            s_conn_hdl = 0;
            bt_a2dp_encoder_stop();
            bt_a2dp_encoder_set_link(0, 0);
            bt_audio_notify_streaming(false);
            bt_post(CMD_LINK_DOWN, -1, NULL, NULL, 0);
            bt_stream_timer_sync();
        }
        break;
    case ESP_A2D_AUDIO_STATE_EVT:
        if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
            s_streaming = true;
            s_stream_pending = false;
            bt_audio_notify_streaming(true);
            /* external codec：起流后由本机编码器主动按媒体时钟发包 */
            bt_a2dp_encoder_start();
        } else {
            s_streaming = false;
            bt_a2dp_encoder_stop();
            bt_audio_notify_streaming(false);
        }
        bt_stream_timer_sync();
        break;
    case ESP_A2D_REPORT_SNK_CODEC_CAPS_EVT:
        a2d_choose_pref(param->a2d_report_snk_codec_caps_stat.conn_hdl,
                        &param->a2d_report_snk_codec_caps_stat.mcc);
        break;
    case ESP_A2D_SEP_REG_STATE_EVT: {
        /* SEP 注册是异步结果：注册失败会导致协商/播不出声，必须留下明确日志 */
        esp_a2d_sep_reg_state_t st = param->a2d_sep_reg_stat.reg_state;
        ESP_LOGI(TAG, "SEP register seid=%u: %s",
                 (unsigned)param->a2d_sep_reg_stat.seid,
                 st == ESP_A2D_SEP_REG_SUCCESS ? "ok" : "failed");
        if (st != ESP_A2D_SEP_REG_SUCCESS) {
            ESP_LOGE(TAG, "SEP seid=%u register failed (state %d)",
                     (unsigned)param->a2d_sep_reg_stat.seid, (int)st);
        }
        break;
    }
    case ESP_A2D_MEDIA_CTRL_ACK_EVT: {
        esp_a2d_media_ctrl_t cmd = param->media_ctrl_stat.cmd;
        bool ok = (param->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS);
        if (cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY) {
            if (ok) {
                esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
            } else {
                s_stream_pending = false;
                ESP_LOGW(TAG, "check src ready failed");
            }
        } else if (cmd == ESP_A2D_MEDIA_CTRL_START) {
            s_stream_pending = false;
            ESP_LOGI(TAG, "media start ack: %s", ok ? "ok" : "fail");
        } else if (cmd == ESP_A2D_MEDIA_CTRL_SUSPEND) {
            ESP_LOGI(TAG, "media suspend ack: %s", ok ? "ok" : "fail");
        }
        break;
    }
    case ESP_A2D_PROF_STATE_EVT:
        ESP_LOGI(TAG, "A2DP profile state: %d",
                 (int)param->a2d_prof_stat.init_state);
        break;
    case ESP_A2D_REPORT_SNK_DELAY_VALUE_EVT: {
        /* 耳机上报的缓冲延迟（A2DP Delay Reporting，单位 1/10 ms）。
           长跑稳定性排查用：延迟持续上涨 = 我们送得比耳机快（协议栈/耳机缓冲
           在堆积），下跌 = 我们偏慢。转给 A2DP 编码器，进它的 2s 统计日志。
           ⚠ 很多耳机根本不支持这个报告（那就永远是 0，属正常）。 */
        const uint16_t d = param->a2d_report_delay_value_stat.delay_value;
        bt_a2dp_encoder_note_sink_delay(d);
        break;
    }
    case ESP_A2D_AUDIO_CFG_EVT: {
        /* 协议栈最终采用的 codec 配置（A2DP source 也会上报）：采样率以这里为准。
           bt_a2dp_encoder_set_codec() 同时解析 SBC / AAC-LC 并切换编码器参数。 */
        const esp_a2d_mcc_t *m = &param->audio_cfg.mcc;
        uint32_t fs = bt_a2dp_encoder_set_codec(m);
        if (fs == 0) {
            s_codec_unsupported = true;
            ESP_LOGW(TAG, "A2DP audio cfg: unsupported codec type %d",
                     (int)m->type);
            break;
        }
        s_codec_unsupported = false;
        if (fs != s_out_fs) {
            s_out_fs = fs;
            if (s_connected) {
                bt_post(CMD_SET_OUT_FS, -1, NULL, NULL, 0);
            }
        }
        break;
    }
    default:
        ESP_LOGD(TAG, "a2d event %d", (int)event);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* AVRCP CT 回调                                                        */
/* ------------------------------------------------------------------ */

static void avrc_register_volume_notify(void)
{
    if (s_avrc_connected) {
        esp_avrc_ct_send_register_notification_cmd(BT_AVRC_TL_VOL_NOTIFY,
                                                   ESP_AVRC_RN_VOLUME_CHANGE, 0);
    }
}

static void avrc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        /* 与 A2DP 一样按 bda 过滤：多副耳机轮流回连时，失败/过期的 AVRCP
         * 连接状态不能影响当前对端（否则会把当前设备的绝对音量支持清掉） */
        if (param->conn_stat.connected) {
            if (s_connected && memcmp(param->conn_stat.remote_bda, s_peer_bda, 6) != 0) {
                ESP_LOGW(TAG, "ignore AVRCP connect for a non-active device");
                break;
            }
            s_avrc_connected = true;
            ESP_LOGI(TAG, "AVRCP connected, query RN capabilities");
            esp_avrc_ct_send_get_rn_capabilities_cmd(BT_AVRC_TL_GET_CAPS);
        } else {
            if (s_connected && memcmp(param->conn_stat.remote_bda, s_peer_bda, 6) != 0) {
                ESP_LOGW(TAG, "ignore stale AVRCP disconnect");
                break;
            }
            s_avrc_connected = false;
            ESP_LOGI(TAG, "AVRCP disconnected");
            bt_audio_set_absvol_supported(false);
        }
        break;
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT: {
        s_rn_cap.bits = param->get_rn_caps_rsp.evt_set.bits;
        bool vol_cap = esp_avrc_rn_evt_bit_mask_operation(
            ESP_AVRC_BIT_MASK_OP_TEST, &s_rn_cap, ESP_AVRC_RN_VOLUME_CHANGE);
        ESP_LOGI(TAG, "peer RN caps=0x%x, volume-change=%d",
                 (unsigned)s_rn_cap.bits, (int)vol_cap);
        bt_audio_set_absvol_supported(vol_cap);
        if (vol_cap) {
            avrc_register_volume_notify();
            audio_bt_refresh_volume();
        } else {
            /* 能力表里没有音量变化通知：仍乐观地发一次 SetAbsoluteVolume，
               收到响应就认为支持绝对音量（不少耳机不报这个能力位） */
            esp_avrc_ct_send_set_absolute_volume_cmd(
                BT_AVRC_TL_ABS_VOL, level_to_absvol(audio_get_volume_level()));
        }
        break;
    }
    case ESP_AVRC_CT_SET_ABSOLUTE_VOLUME_RSP_EVT:
        ESP_LOGI(TAG, "SetAbsoluteVolume response: %u/127",
                 (unsigned)param->set_volume_rsp.volume);
        if (!bt_audio_absvol_supported()) {
            ESP_LOGI(TAG, "peer supports absolute volume (detected by response)");
            bt_audio_set_absvol_supported(true);
            avrc_register_volume_notify();
            audio_bt_refresh_volume();
        }
        break;
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
        if (param->change_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            uint8_t vol = param->change_ntf.event_parameter.volume;
            uint8_t level = absvol_to_level(vol);
            ESP_LOGI(TAG, "remote volume change: %u/127 -> level %u",
                     (unsigned)vol, (unsigned)level);
            /* 耳机侧改了音量：同步本机档位并写回该设备记忆（不回发命令） */
            audio_volume_from_remote(level);
            if (s_conn_index >= 0) {
                bt_store_set_volume(s_conn_index, level);
            }
            avrc_register_volume_notify();
        }
        break;
    case ESP_AVRC_CT_REMOTE_FEATURES_EVT:
        ESP_LOGI(TAG, "AVRCP remote features mask=0x%x tg_flag=0x%x",
                 (unsigned)param->rmt_feats.feat_mask,
                 (unsigned)param->rmt_feats.tg_feat_flag);
        break;
    case ESP_AVRC_CT_PROF_STATE_EVT:
        ESP_LOGI(TAG, "AVRCP CT state: %d", (int)param->avrc_ct_init_stat.state);
        break;
    default:
        ESP_LOGD(TAG, "avrc event %d", (int)event);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 协议栈启动/关闭                                                      */
/* ------------------------------------------------------------------ */

static esp_err_t bt_source_stack_start(void)
{
    if (s_stack_up) {
        s_power = BT_SVC_POWER_ON;
        return ESP_OK;
    }

    s_power = BT_SVC_POWER_STARTING;

    /* 协议栈生命周期、GAP 公共处理、AVRCP CT 初始化都收敛在 bt_stack；
       本函数只负责 Source 策略的回调注册与 A2DP Source profile。 */
    static const bt_stack_hooks_t hooks = {
        .register_callbacks = bt_source_register_callbacks,
        .on_gap_event = bt_service_gap_event,
    };
    esp_err_t err = bt_stack_start(&hooks);
    if (err != ESP_OK) {
        s_power = BT_SVC_POWER_OFF;
        return err;
    }

    /* 空闲态保持可连接（page scan 开、不可发现），让已配对耳机开机后能
     * 主动回连；需要配对时再临时加 inquiry scan。 */
    s_stack_up = true;
    s_power = BT_SVC_POWER_ON;
    bt_stream_timer_sync();
    /* 蓝牙开关状态影响自动 light sleep 门控：状态一变立即通知电源任务。 */
    power_service_notify_state_changed();

    /* external codec：A2DP Source 的 SEP 必须在 profile init 之后、连接建立
       之前注册（btc_av_reg_sep 要求 AV 状态机处于 IDLE）。 */
    bt_a2dp_encoder_register_seps();

    bt_scan_mode_idle();

#if BT_DEBUG_AUTOSTART_TEST
    ESP_LOGW(TAG, "DEBUG: auto scan after stack up");
    bt_post(CMD_SCAN_START, -1, NULL, NULL, 0);
#endif
    return ESP_OK;
}

/* Source 策略的回调注册（bt_stack 在 profile init 之前调用一次）：
   AVRCP CT 回调 + A2DP 事件回调。
   ⚠ external codec 模式**不再**注册 esp_a2d_source_register_data_callback
   （那是内置编码器"拉 PCM"的口，此模式下会被静默忽略）：本机自己用
   bt_a2dp_encoder 编码，SEP 在 profile init 之后单独注册（见
   bt_a2dp_encoder_register_seps）。 */
static esp_err_t bt_source_register_callbacks(void)
{
    esp_err_t err = esp_avrc_ct_register_callback(avrc_ct_cb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "avrc register callback failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_a2d_register_callback(a2d_cb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "a2d register callback failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

static void bt_source_stack_stop(void)
{
    if (!s_stack_up) {
        s_power = BT_SVC_POWER_OFF;
        return;
    }
    s_power = BT_SVC_POWER_STOPPING;

    s_want_stream = false;
    if (s_connected) {
        esp_a2d_source_disconnect(s_peer_bda);
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    /* profile deinit + host 关闭的顺序纪律已在 bt_stack_stop 内实现
       （AVRCP CT 先于 A2DP，并等待 A2DP Source 真正清理完成再关 host）。 */
    bt_stack_stop();
    bt_a2dp_encoder_stop();
    bt_a2dp_encoder_set_link(0, 0);

    s_stack_up = false;
    s_connected = false;
    s_streaming = false;
    s_scanning = false;
    s_rssi_delta = -128;
    s_rssi_pending = false;
    s_power = BT_SVC_POWER_OFF;
    bt_audio_set_absvol_supported(false);
    bt_audio_notify_streaming(false);
    bt_stream_timer_sync();
    power_service_notify_state_changed();
}

/* ------------------------------------------------------------------ */
/* 命令处理                                                             */
/* ------------------------------------------------------------------ */

static void bt_connect_bda(const uint8_t bda[6])
{
    if (!s_stack_up) {
        return;
    }
    if (s_connected) {
        if (memcmp(bda, s_peer_bda, 6) == 0) {
            return;   /* 已连接同一设备 */
        }
        ESP_LOGW(TAG, "already connected to another device, disconnect first");
        return;
    }
    s_codec_unsupported = false;
    esp_err_t err = esp_a2d_source_connect((uint8_t *)bda);
    ESP_LOGI(TAG, "connect request %02X:%02X:%02X:%02X:%02X:%02X: %s",
             bda[0], bda[1], bda[2], bda[3], bda[4], bda[5],
             esp_err_to_name(err));
}

/* 用户点了某台设备：已连着别的设备时**先断开当前设备**，等 link down
 * 收尾后再连目标；目标连接失败就保持断开，不回退旧设备（用户要求）。
 * 只能在 bt_svc 任务上下文调用（bt_link_down 里会消费 pending）。 */
static void bt_request_connect_bda(const uint8_t bda[6])
{
    if (!s_stack_up) {
        return;
    }
    if (s_connected) {
        if (memcmp(bda, s_peer_bda, 6) == 0) {
            return;   /* 点的就是当前设备 */
        }
        memcpy(s_pending_bda, bda, 6);
        s_pending_valid = true;
        if (s_switch_timer != NULL) {
            esp_timer_stop(s_switch_timer);
            esp_timer_start_once(s_switch_timer, 5 * 1000 * 1000);
        }
        ESP_LOGI(TAG, "switch: disconnect current device first");
        esp_a2d_source_disconnect(s_peer_bda);
        return;
    }

    /* 没有活动连接：清掉可能残留的切换请求，直接连 */
    s_pending_valid = false;
    if (s_switch_timer != NULL) {
        esp_timer_stop(s_switch_timer);
    }
    bt_connect_bda(bda);
}

/* 取消尚未完成的设备切换（用户主动断开/关蓝牙/删除目标设备时） */
static void bt_pending_cancel(void)
{
    s_pending_valid = false;
    if (s_switch_timer != NULL) {
        esp_timer_stop(s_switch_timer);
    }
}

static void bt_handle_cmd(const bt_cmd_t *cmd)
{
    switch (cmd->type) {
    case CMD_START:
        /* 用户可能在启动过程中又把开关拨回去了（s_enabled=false）：
           此时仍要把协议栈完整起来再交给排队的 CMD_STOP 关闭，
           但绝不能在这里把 s_enabled 改回 true 覆盖用户意图。 */
        if (bt_source_stack_start() == ESP_OK) {
            s_no_conn_since_us = 0;   /* 由任务循环按新开启状态重新开始 3 分钟计时 */
        } else {
            s_enabled = false;
            s_no_conn_since_us = 0;
            bt_store_set_enabled(false);
        }
        break;

    case CMD_STOP:
        s_no_conn_since_us = 0;
        bt_pending_cancel();
        if (s_connected) {
            bt_link_down();
        }
        bt_source_stack_stop();
        break;

    case CMD_CONNECT:
        if (cmd->idx >= 0) {
            bt_device_t d;
            if (bt_store_get(cmd->idx, &d)) {
                bt_request_connect_bda(d.bda);
            }
        }
        break;

    case CMD_DISCONNECT:
        bt_pending_cancel();
        if (s_connected) {
            esp_a2d_source_disconnect(s_peer_bda);
        }
        break;

    case CMD_SCAN_START:
        if (!s_stack_up) {
            break;
        }
        {
            taskENTER_CRITICAL(&s_scan_mux);
            s_scan_count = 0;
            taskEXIT_CRITICAL(&s_scan_mux);
            s_scanning = true;
            bt_stack_set_scan_mode(true, true);
            esp_err_t err = esp_bt_gap_start_discovery(
                ESP_BT_INQ_MODE_GENERAL_INQUIRY, 10, 0);
            ESP_LOGI(TAG, "start discovery: %s", esp_err_to_name(err));
        }
        break;

    case CMD_SCAN_STOP:
        if (s_stack_up) {
            esp_bt_gap_cancel_discovery();
        }
        break;

    case CMD_PAIR: {
        if (!s_stack_up) {
            break;
        }
        bt_cancel_discovery_for_audio("pair");
        int idx = bt_store_find(cmd->bda);
        if (idx < 0) {
            if (bt_store_count() >= BT_STORE_MAX_DEVICES) {
                ESP_LOGW(TAG, "device table full (%d), refuse pairing",
                         BT_STORE_MAX_DEVICES);
                break;
            }
            idx = bt_store_add(cmd->bda, cmd->name[0] ? cmd->name : "蓝牙耳机",
                               audio_get_volume_level());
        } else if (cmd->name[0] != '\0') {
            bt_store_update_name(idx, cmd->name);
        }
        if (idx >= 0) {
            bt_request_connect_bda(cmd->bda);
        }
        break;
    }

    case CMD_FORGET: {
        bt_device_t d;
        if (!bt_store_get(cmd->idx, &d)) {
            break;
        }
        /* 正在切换到这个设备时又把它删了 → 取消切换 */
        if (s_pending_valid && memcmp(d.bda, s_pending_bda, 6) == 0) {
            bt_pending_cancel();
        }
        if (s_connected && memcmp(d.bda, s_peer_bda, 6) == 0) {
            esp_a2d_source_disconnect(s_peer_bda);
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        if (s_stack_up) {
            esp_bt_gap_remove_bond_device(d.bda);
        }
        bt_store_remove(cmd->idx);
        break;
    }

    case CMD_STREAM_START:
        if (!s_connected || s_streaming || s_stream_pending) {
            break;
        }
        bt_cancel_discovery_for_audio("stream start");
        s_stream_pending = true;
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        break;

    case CMD_STREAM_STOP:
        s_stream_pending = false;
        if (s_streaming) {
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
        }
        break;

    case CMD_LINK_UP:
        bt_link_up(cmd->bda);
        s_no_conn_since_us = s_connected ? 0 : esp_timer_get_time();
        break;

    case CMD_LINK_DOWN:
        /* 断开事件排队期间已经连上了新设备：这是旧链路的收尾，忽略，
         * 不能把新链路的输出/设备状态清掉 */
        if (s_connected) {
            ESP_LOGW(TAG, "stale link down ignored (new link active)");
            break;
        }
        bt_link_down();
        s_no_conn_since_us = esp_timer_get_time();
        break;

    case CMD_SET_OUT_FS:
        if (s_connected && s_out_fs != 0) {
            audio_bt_set_out_fs(s_out_fs);
        }
        break;

    case CMD_RESTART_BT: {
        /* 编码偏好 / LDAC 音质变化：重启协议栈让 SEP 按新偏好重新注册，
           并尝试回连之前已连接的耳机。 */
        if (!s_stack_up) {
            break;
        }
        bool was_conn = s_connected;
        uint8_t bda[6];
        memcpy(bda, s_peer_bda, 6);
        ESP_LOGI(TAG, "restart stack for codec pref %u, ldac quality %u (was_conn=%d)",
                 (unsigned)bt_a2dp_encoder_get_pref(),
                 (unsigned)bt_store_get_ldac_quality(), (int)was_conn);
        bt_pending_cancel();
        if (s_connected) {
            esp_a2d_source_disconnect(s_peer_bda);
            for (int i = 0; i < 150 && s_connected; i++) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            if (s_connected) {
                /* 协议栈没回报断开：强制收尾，避免重启后残留旧链路状态 */
                s_connected = false;
                s_conn_hdl = 0;
                bt_link_down();
            }
        }
        bt_source_stack_stop();
        if (bt_source_stack_start() == ESP_OK) {
            s_no_conn_since_us = esp_timer_get_time();
            if (was_conn) {
                vTaskDelay(pdMS_TO_TICKS(600));
                bt_connect_bda(bda);
            }
        }
        break;
    }

    default:
        break;
    }
}

static void bt_svc_task(void *arg)
{
    (void)arg;
    bt_cmd_t cmd;
    /* 已连接时 3s 超时用于 RSSI 轮询（详情页"信号好/中/差"）；蓝牙开启但
       未连接时按 3 分钟自动关闭的剩余时间等待；蓝牙关闭时无限等待。
       这样既不增加周期唤醒，又能在无设备连接 3 分钟后自动关闭蓝牙。 */
    while (true) {
        const int64_t now_us = esp_timer_get_time();
        if (!s_enabled || s_connected) {
            s_no_conn_since_us = 0;
        } else if (s_no_conn_since_us == 0) {
            s_no_conn_since_us = now_us;
        }

        TickType_t wait = portMAX_DELAY;
        if (s_enabled && !s_connected) {
            const int64_t elapsed_us = now_us - s_no_conn_since_us;
            if (elapsed_us >= BT_AUTO_OFF_NO_CONN_US) {
                ESP_LOGI(TAG, "auto power off: no device connected for 3 min");
                bt_service_set_enabled(false);
                s_no_conn_since_us = 0;
                continue;
            }
            int64_t remain_ms = (BT_AUTO_OFF_NO_CONN_US - elapsed_us + 999) / 1000;
            wait = pdMS_TO_TICKS((uint32_t)remain_ms);
            if (wait == 0) {
                wait = 1;
            }
        } else if (s_stack_up && s_connected) {
            wait = pdMS_TO_TICKS(3000);
        }

        if (xQueueReceive(s_queue, &cmd, wait) == pdTRUE) {
            bt_handle_cmd(&cmd);
            continue;
        }

        /* 超时醒来：连接状态可能在等待期间被回调改变，按当前状态重新判断 */
        if (s_enabled && !s_connected) {
            if (s_no_conn_since_us > 0 &&
                esp_timer_get_time() - s_no_conn_since_us >= BT_AUTO_OFF_NO_CONN_US) {
                ESP_LOGI(TAG, "auto power off: no device connected for 3 min");
                bt_service_set_enabled(false);
                s_no_conn_since_us = 0;
            }
        } else if (s_stack_up && s_connected) {
            bt_rssi_poll();
        }
    }
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                             */
/* ------------------------------------------------------------------ */

void bt_service_init(void)
{
    static bool inited = false;
    if (inited) {
        return;
    }
    inited = true;

    bt_store_init();

    /* 音频侧的联动回调 */
    bt_audio_set_stream_handler(bt_audio_stream_request_cb);
    bt_audio_set_absvol_handler(bt_absvol_send);
    /* A2DP Source 应用层编码器（external codec；SBC + AAC-LC，常驻编码任务） */
    bt_a2dp_encoder_init();

    s_queue = xQueueCreateWithCaps(8, sizeof(bt_cmd_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_queue == NULL) {
        s_queue = xQueueCreate(8, sizeof(bt_cmd_t));
    }
    if (s_queue == NULL) {
        ESP_LOGE(TAG, "create cmd queue failed");
        return;
    }

    s_scan = heap_caps_calloc(BT_SCAN_MAX, sizeof(bt_scan_ent_t),
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_scan == NULL) {
        s_scan = heap_caps_calloc(BT_SCAN_MAX, sizeof(bt_scan_ent_t),
                                  MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (s_scan == NULL) {
        ESP_LOGW(TAG, "alloc scan table failed, scan results disabled");
    }
    BaseType_t ok = xTaskCreatePinnedToCore(bt_svc_task, "bt_svc",
                                            BT_SVC_TASK_STACK, NULL,
                                            BT_SVC_TASK_PRIO, &s_task,
                                            BT_SVC_TASK_CORE);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "create bt_svc task failed");
        return;
    }

    esp_timer_create_args_t targs = {
        .callback = bt_stream_timer_cb,
        .arg = NULL,
        .name = "bt_stream",
    };
    esp_timer_create(&targs, &s_stream_timer);
    /* 起流重试定时器默认不启动，由 bt_stream_timer_sync() 按状态按需启停 */

    /* 设备切换超时（一次性；需要时 start_once） */
    esp_timer_create_args_t targs2 = {
        .callback = bt_switch_timer_cb,
        .arg = NULL,
        .name = "bt_switch",
    };
    esp_timer_create(&targs2, &s_switch_timer);

    /* 按上次开关记忆决定是否启动（用户要求：记忆状态、不自动回连） */
#if BT_DEBUG_AUTOSTART_TEST
    s_enabled = true;
#else
    s_enabled = bt_store_get_enabled();
#endif
    if (s_enabled) {
        bt_post(CMD_START, -1, NULL, NULL, 0);
    } else {
        s_power = BT_SVC_POWER_OFF;
    }
    ESP_LOGI(TAG, "service ready (remembered bt_enabled=%d)", (int)s_enabled);
}

bool bt_service_is_enabled(void)
{
    return s_enabled;
}

void bt_service_set_enabled(bool on)
{
    if (s_enabled == on) {
        return;
    }
    s_enabled = on;
    bt_store_set_enabled(on);
    bt_post(on ? CMD_START : CMD_STOP, -1, NULL, NULL, 0);
    power_service_notify_state_changed();
    ESP_LOGI(TAG, "bt switch -> %s", on ? "on" : "off");
}

bt_svc_power_t bt_service_power_state(void)
{
    return s_power;
}

bool bt_service_is_connected(void)
{
    return s_connected;
}

bool bt_service_is_streaming(void)
{
    return s_streaming;
}

int bt_service_connected_index(void)
{
    return s_connected ? s_conn_index : -1;
}

const char *bt_service_connected_name(void)
{
    return s_connected ? s_peer_name : "";
}

int bt_service_connected_rssi_delta(void)
{
    return s_connected ? s_rssi_delta : -128;
}

bool bt_service_codec_unsupported(void)
{
    return s_codec_unsupported;
}

uint8_t bt_service_get_codec_pref(void)
{
    return bt_a2dp_encoder_get_pref();
}

void bt_service_set_codec_pref(uint8_t pref)
{
    if (pref > BT_CODEC_PREF_MAX) {
        pref = BT_CODEC_PREF_AUTO;
    }
    bt_store_set_codec_pref(pref);
    bt_a2dp_encoder_set_pref(pref);
    if (s_enabled) {
        bt_post(CMD_RESTART_BT, -1, NULL, NULL, 0);
    }
    ESP_LOGI(TAG, "codec preference -> %u", (unsigned)pref);
}

uint8_t bt_service_get_ldac_quality(void)
{
    return bt_store_get_ldac_quality();
}

void bt_service_set_ldac_quality(uint8_t quality)
{
    if (quality > BT_LDAC_QUALITY_MAX) {
        quality = BT_LDAC_QUALITY_SQ;
    }
    bt_store_set_ldac_quality(quality);
    bt_a2dp_encoder_set_ldac_quality(quality);
    if (s_enabled) {
        bt_post(CMD_RESTART_BT, -1, NULL, NULL, 0);
    }
    ESP_LOGI(TAG, "LDAC quality -> %u", (unsigned)quality);
}

bool bt_service_codec_info(bt_a2dp_codec_info_t *out)
{
    return bt_a2dp_encoder_get_info(out);
}

void bt_service_connect_index(int idx)
{
    bt_post(CMD_CONNECT, idx, NULL, NULL, 0);
}

void bt_service_disconnect(void)
{
    bt_post(CMD_DISCONNECT, -1, NULL, NULL, 0);
}

void bt_service_forget(int idx)
{
    bt_post(CMD_FORGET, idx, NULL, NULL, 0);
}

void bt_service_scan_start(void)
{
    bt_post(CMD_SCAN_START, -1, NULL, NULL, 0);
}

bool bt_service_scan_active(void)
{
    return s_scanning;
}

int bt_service_scan_count(void)
{
    int n;
    if (s_scan == NULL) {
        return 0;
    }
    taskENTER_CRITICAL(&s_scan_mux);
    n = s_scan_count;
    taskEXIT_CRITICAL(&s_scan_mux);
    return n;
}

bool bt_service_scan_get(int i, bt_scan_result_t *out)
{
    if (i < 0 || out == NULL || s_scan == NULL) {
        return false;
    }
    bool ok = false;
    taskENTER_CRITICAL(&s_scan_mux);
    if (i < s_scan_count) {
        memcpy(out->bda, s_scan[i].bda, 6);
        snprintf(out->name, sizeof(out->name), "%s", s_scan[i].name);
        out->rssi = s_scan[i].rssi;
        ok = true;
    }
    taskEXIT_CRITICAL(&s_scan_mux);
    return ok;
}

void bt_service_scan_connect(int i)
{
    bt_scan_result_t r;
    if (!bt_service_scan_get(i, &r)) {
        return;
    }
    bt_post(CMD_PAIR, -1, r.bda, r.name, 0);
}

void bt_service_note_volume(uint8_t level)
{
    if (s_connected && s_conn_index >= 0) {
        bt_store_set_volume(s_conn_index, level);
    }
}

bool bt_service_connected_quiet_mode(void)
{
    if (!s_connected || s_conn_index < 0) {
        return false;
    }
    bt_device_t d;
    return bt_store_get(s_conn_index, &d) && d.quiet_mode;
}
