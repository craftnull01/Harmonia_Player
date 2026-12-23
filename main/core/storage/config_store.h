// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/hardware/audio/eq.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file config_store.h
 * @brief 用户配置存储（NVS 封装）
 *
 * 把用户可调配置持久化到 NVS（partitions.csv 的 nvs 分区，24KB），开机
 * 自动恢复。当前管理的配置项：
 *   - 音量 volume（0~30 档：0=静音，1~30 线性映射 20%~80%，默认 15 = 50%）
 *   - 亮度 brightness（0~255，默认 0x80 = 50%）
 *   - 循环模式 loop_mode（uint8，取值对应 player_loop_mode_t，默认列表循环）
 *   - 随机播放开关 shuffle（默认关闭=顺序播放；UI 切换并持久化，
 *     随机算法已接入播放引擎，见 core/player/shuffle_player）
 *   - 随机播放位置 shuffle_pos（uint64，无限确定性随机序列的逻辑位置），
 *     由 player_controller 在切歌/暂停/关机时保存，开机恢复随机序列现场
 *   - 睡眠定时的默认时长 sleep_default_min（分钟，默认 45）：**只是"开启时用的
 *     档位"**，本身不代表定时已开启
 *   - 睡眠定时开机自动开启模式 sleep_auto（uint8 枚举，默认 0=总是关闭）：
 *     - 0 = 总是关闭：开机一律不自动开启定时；
 *     - 1 = 按时间段：开机时若当前时刻落在 sleep_range_start/end 小时内则开启；
 *     - 2 = 总是开启：每次开机都用默认时长开启定时。
 *     判定统一收敛在 `sleep_timer_boot_autostart_min()`（main.c 启动定时、
 *     boot_flow 弹"定时已开启"Toast 共用同一判定，见 FUTURE_PLAN 第 27 点）。
 *     ⚠ 睡眠定时的**时长/模式/时间段/清醒感知都与配置槽位互相独立**（2026-11）：
 *     全是全局键，切换 SAVE1~SAVE4 既不改变也不重新开表（定时只在用户主动
 *     操作或开机判定时才变）。
 *   - 睡眠定时时间段 sleep_range_start / sleep_range_end（小时 0~23，默认
 *     22 / 6）：仅在「按时间段」模式下生效，两者**不可相同**（相同视为非法，
 *     判定时不自动开启；UI 的滚轮弹窗在保存时就会拦下）。区间为左闭右开，
 *     支持跨零点：start < end 时是 [start, end)，start > end 时是
 *     [start, 24) ∪ [0, end)（例：22 → 6 表示 22:00~05:59）。
 *   - 睡眠定时清醒感知 sleep_awake（bool，默认开）：睡眠定时开启期间，切歌/
 *     播放控制/点歌等用户动作按 NightPlayer 算法折算加时（见 core/utils/
 *     sleep_timer；音量调节不再加时）
 *   - 自动息屏超时 screen_off_s（秒，默认 30）：亮屏状态无操作（按键/触摸）
 *     超过该时长后自动息屏（见 core/utils/power_service），设置页可调。
 *     ⚠ 全局键（screenoff），**不进配置槽位**：切换 SAVE1~SAVE4 不会改变它。
 *   - 歌词显示时的自动息屏超时 lyr_timeout（秒，默认 600 = 10 分钟）：
 *     播放页歌词层显示期间用它替代 screen_off_s（看歌词时 30 秒就黑屏太短）。
 *     全局键，不进配置槽位；显示设置 →「歌词显示屏幕超时」。
 *   - 时区 tzoff（UTC 偏移分钟数，默认 480 = UTC+8）：设置菜单 → 时间与日期
 *     → 时区设置 可改；网络对时用它把 NTP 的 UTC 换算成本地时间。全局键，
 *     不进配置槽位。
 *   - 时间制式 time24h（bool，默认 1 = 24 小时制）：设置菜单 → 时间与日期 →
 *     时间格式 可切换；状态栏/下拉栏的时钟按它格式化（12h 不显示上下午）。
 *   - 虚拟 ClickWheel click_wheel（bool，默认**开**）：长列表右下角速滑按钮
 *     是否启用（见 core/ui/click_wheel）。设置菜单 →「虚拟 ClickWheel」子页
 *     切换，三项均立即生效（无需重启）：
 *     - click_wheel     开关（默认开）
 *     - click_wheel_rev 滑动方向（bool，默认**关**=正常：顺时针向下滚；
 *                       开 = 反转：顺时针向上滚）
 *     - click_wheel_spd 速度档位（uint8 enum，默认**普通**）：把圈数模型算出
 *                       的圈数乘一个 ≤1 的系数（0.25 一档均匀变化）——
 *                       普通 ×1.00（不计算）/ 快速 ×0.75 / 极速 ×0.50；
 *                       设置菜单里点击循环切换
 *   - 开发者选项（设置菜单 → 关于 → 开发者选项，均为 NVS 运行时开关）：
 *     - 性能监视 perf_monitor（bool，默认关）：显示 LVGL 自带的 FPS/CPU
 *       占用信息（屏幕右下角），切换立即生效（调用方随后
 *       lvgl_port_set_perf_monitor()，见 core/ui/lvgl_port）
 *     - 触摸测试白点 touch_test（bool，默认关，见 core/ui/touch_test；
 *       开机读取决定是否创建调试对象，修改需重启生效）
 *     - 画面旋转 rotation（NVS 存"角度/90"的 u8 索引；0/90/180/270 顺时针，
 *       默认 0）：PPA 硬件旋转画面，触摸会跟随旋转，切换**立即生效**
 *     - 触屏校准 touch_left（bool，默认 false=右撇子）：决定 29/30 缩放的
 *       锚角——右撇子以**旋转后左上角**为原点，左撇子以**右上角**为原点
 *   - 回放增益总开关 replay_gain（bool，默认**开**）：关=所有歌曲按 0dB
 *     播放（.npd 元数据里的增益值不再应用），开=按元数据增益应用。
 *     ⚠ 2026-12-13 起播放设置页的开关入口已按用户要求删除，配置仍按存值生效
 *     （老固件/旧 NVS 里可能已经是关）；控制器轮询到变化后重新应用到音频链路
 *     （见 player_controller 的开关同步）
 *   - 歌词总开关 lyrics（bool，默认**开**）：播放设置页第 4 格切换并持久化。
 *     关闭后切歌不再读取 .lrc、播放页歌词层隐藏；开启时按歌词状态显示
 *     "歌词开启 / 无歌词 / 无效歌词"。全局键，不进配置槽位。
 *   - 电池健康保护 batt_care（bool，默认**关**）：设置菜单 →「电源选项」切换。
 *     开启时由 battery 模块在充到限充上限（`BATTERY_CARE_STOP_MV`）时软件停充
 *     （CV 仍 4.2V，约 80~90% 电量，减少满电存放对电芯的损耗），关闭则恢复充满。
 *     真正操作 PMU 由 battery_set_health_protection() 完成（本模块只存储）；
 *     PMU 每次上电都会回默认，故 main.c 开机时按本配置重新下发。全局键，
 *     不进配置槽位。
 *   - 自动重扫 auto_rescan（bool，默认**开**，2026-11-16 新增）：设置菜单 →
 *     「重新扫描」子页切换。开机时若卡上缓存文件有效（magic/版本/长度/CRC），
 *     开启则再**遍历曲库算指纹**判断有没有增删/改名/换歌单（5838 个文件实测
 *     ~1.3s），关闭则只认"缓存文件有效"直接进主界面、**跳过指针探针**（换卡
 *     也不额外检查——缓存文件跟着卡走，换卡就是没文件、自然重扫）。
 *     全局键，不进配置槽位。
 *   - DAC 过采样滤波器 dac_filter（u8 逻辑档位，默认 **0** = AUDIO_FILTER_FAST_MIN）：
 *     设置菜单 →「音频输出」→「过采样滤波」五档切换。档位定义见
 *     core/hardware/audio/audio.h 的 audio_dac_filter_t；本模块只存储，
 *     硬件切换与持久化入口统一为 audio_set_dac_filter()。全局键，不进槽位。
 *     旧固件把 0x090000 的原始寄存器值存在 dacfilter；首次加载会按旧值迁移到
 *     dacfilter2 的逻辑档位（旧键只读不动），避免 0x02 被误当作新档位 2。
 *   - 解除音量限制 volume_unlock（bool，默认**关**）：设置菜单 →「音频输出」→
 *     「解除音量限制」。开启后 DAC 有效档 = 用户档 + 9（1 档 = 原 10 档、
 *     30 档 = DAC 满音量），用户可见音量范围仍是 0~30。全局键，不进配置槽位
 *     （设备级听力安全策略）；开关与当前槽位音量由
 *     config_store_set_volume_unlock() 一次提交。详见
 *     ideas_and_exps/VOLUME_UNLOCK.md。
 *   - 关机前播放状态 was_playing（bool，默认 false）：关机（普通/A 键长按）
 *     前记录"当时是否在播放"，开机按记忆恢复——关机前在播放则自动续播，
 *     已暂停/停止则只恢复现场不自动播放（避免开机突然出声）。默认暂停，
 *     首次刷机/无 NVS 记录开机不会自动播放。**刷入不同固件镜像后的首次启动**
 *     由 config_store_check_firmware_changed() 检测，会清空最后歌曲/秒数/
 *     随机位置并强制第一首暂停（见 player_controller_init）。
 *   - EQ 预设选择 eq_name + eq_data（.eq 文件名 + 解析参数，无 EQ 时名字为空：
 *     用户在蓝牙设置页 / 安全飞地页的 EQ 入口选择 /sdcard/.musicfx 下的 EQ
 *     文件后，把解析
 *     得到的参数数据一并存入 NVS，开机直接恢复 DSP 状态，不依赖 SD 卡上
 *     的 .eq 文件仍存在，见 FUTURE_PLAN 第 10 点 / core/hardware/audio/eq）
 *   - 上次播放位置（歌曲全局下标 + 秒），由 player_controller 在暂停/切歌/
 *     关机时保存，开机读取跳转恢复
 *   - 记住播放位置 remember_pos（bool，默认**关**，2026-11 新增）：设置菜单 →
 *     「播放设置」切换。关时只恢复上次歌曲、从开头播（NightPlayer 原行为）；
 *     开时同时保存/恢复该曲的秒数位置（全局键 rememberpos，不进配置槽位）。
 *   - 进度条模式 seek_mode（u8，默认 0 = 绝对定位，2026-11 新增）：设置菜单 →
 *     「播放设置」→「进度条模式」切换。0 = 按点定位；1 = 相对定位（按手指
 *     位移改变位置，一屏 = 2 分钟）。全局键 seekmode，不进配置槽位。
 *   - 耳机拔出检测 hp_detect（bool，默认**关**，2026-12 新增）：设置菜单 →
 *     「播放设置」切换。开启后按 CS43131 的 HPDETECT 状态判断耳机是否插入：
 *     开机未插耳机不自动播放；播放中（未走蓝牙）拔出耳机自动暂停。
 *     关闭时**代码层视为耳机始终插入**（等于没有任何耳机检测逻辑）——默认关
 *     是因为部分机器插座的生产公差较大，检测可能不可靠。全局键 hpdetect，
 *     不进配置槽位。
 *
 * ⚠ NightPlayer 原版机制：只记忆"当前歌曲"，不记忆秒数位置——pos_s 恒为 0，
 * 开机从歌曲开头开始（避免恢复播放位置带来的复杂度/体验差异）。
 * 2026-11 起该行为由「记住播放位置」开关控制（默认仍关 = 原行为）。
 *
 * ---------- 活跃配置 blob（旧版「配置插槽」的兼容存储格式） ----------
 * 音量 / 循环模式 / 随机开关 + 随机位置 / EQ 预设 / 当前列表与歌曲这几类
 * 字段整体存在 NVS 的「活跃槽位」blob 中（历史上有 4 个槽位，界面上的
 * 「配置切换」入口和切换 API 已于 2026-12-20 清理）。应用侧仍只通过下面的
 * get_xxx / set_xxx 读写当前活跃配置，不需要了解底层格式。
 * ⚠ 睡眠定时（时长 + 开关）不属于配置 blob，全局只有一份（见上方说明）。
 *
 * 保存时机：
 *   1. 每次 set_xxx：增量存回当前活跃槽位（同一 blob 反复覆盖，NVS 分页复用，
 *      不会无限增长；这样"改完直接长按关机/断电"也不会丢）；
 *   2. 关机：player_controller 记完最后播放位置后存回当前槽位。
 * 非切换字段（亮度 / 息屏超时 / ClickWheel / 开发者选项 / 回放增益 / 睡眠
 * 定时时长与开关 / 睡眠清醒感知）**不进槽位**，全局共用一份。
 *
 * 兼容性：槽位机制**不删除**旧全局键。活跃槽位从未保存过时，音量/循环/随机/
 * 最后播放位置仍走旧键（首次升级上来的机器读到的就是既有配置）；
 * 第一次保存后全局键冻结、后续以槽位为准。
 * 睡眠定时时长（sleepdef）**始终**读写旧全局键，不随槽位冻结。
 *
 * 设计要点：
 *   - 所有 set_xxx 写 NVS，并**只置一个"待通知"标志**；真正的变更回调由
 *     LVGL 任务的定时器统一派发（config_store_notify_dispatch）——因此
 *     **任何任务都可以安全调用 set_xxx**，不会在非 LVGL 任务里碰 LVGL 对象
 *     （2026-11 事故：player_ctrl 任务里 set_shuffle 直接跑 UI 回调 → 卡死
 *     lv_inv_area → task_wdt）。UI 通过回调同步各页面的控件显示（例如通知栏
 *     亮度滑块与设置页共用配置源），延迟 ≤ 派发定时器周期（100ms）；
 *   - 本模块只负责"存储 + 通知"，不直接操作硬件（音量/亮度/循环模式的
 *     "立即生效"由调用方在 LVGL 上下文中执行，如 display_set_brightness
 *     必须在持锁时调用）；
 *   - NVS 读写失败不阻塞启动：内存值保持默认，仅打日志。
 */

/** 各配置项默认值 */
#define CONFIG_STORE_VOLUME_DEFAULT     15u  /* 音量档位默认 15/30 = 50%（NVS 无设置时） */
#define CONFIG_STORE_VOLUME_MIN         0u   /* 0 = 静音 */
#define CONFIG_STORE_VOLUME_MAX         30u  /* 上限：1~30 线性映射 35%~85% */
#define CONFIG_STORE_DAC_FILTER_DEFAULT 0u /* AUDIO_FILTER_FAST_MIN：陡峭/最小相位，对应旧 raw 0x02 */
#define CONFIG_STORE_DAC_FILTER_COUNT   5u /* 0~4，顺序与 audio_dac_filter_t 一致 */
#define CONFIG_STORE_VOLUME_UNLOCK_DEFAULT 0u  /* 解除音量限制默认关 */
/* 输出档默认「线路」= 3：等于移植前 CS43131 固定写的 0x1E/0x30，老用户升级后
   硬件状态不变（见 core/hardware/audio/cs43131.h 的 cs43131_out_profile_t）。 */
#define CONFIG_STORE_OUT_PROFILE_DEFAULT 3u
/* 耳机增益默认「低阻 16」（0）：老用户升级时若已有 outprof（0~2），load 会从它反推。 */
#define CONFIG_STORE_HP_GAIN_DEFAULT     0u
/* 内置音效方案默认「原声直出」= 0（直通，不做均衡）。 */
#define CONFIG_STORE_SOUND_PRESET_DEFAULT 0u
/* 显式「未选」：EQ 由 .eq 预设或"无 EQ"决定（与内置方案互斥时使用）。 */
#define CONFIG_STORE_SOUND_PRESET_NONE    0xFFu
#define CONFIG_STORE_BRIGHTNESS_DEFAULT 0x80u /* 50%（0~255） */
#define CONFIG_STORE_BRIGHTNESS_MIN     16u  /* 亮度下限（0~255 总量程）：防止屏幕完全看不清 */
#define CONFIG_STORE_WAS_PLAYING_DEFAULT 0u  /* 关机前播放状态缺省：暂停（开机不自动播放） */
#define CONFIG_STORE_LOOP_DEFAULT       2u   /* PLAYER_LOOP_LIST */
#define CONFIG_STORE_SLEEP_DEFAULT_MIN  45u
#define CONFIG_STORE_SLEEP_AUTO_OFF_DEFAULT 0u  /* 开机默认不自动开启睡眠定时 */
#define CONFIG_STORE_SLEEP_RANGE_START_DEFAULT 22u  /* 时间段默认 22:00 */
#define CONFIG_STORE_SLEEP_RANGE_END_DEFAULT    6u  /* 时间段默认到 06:00（跨零点） */
#define CONFIG_STORE_SLEEP_AWAKE_DEFAULT 1u   /* 睡眠清醒感知默认开启（NightPlayer 行为） */
#define CONFIG_STORE_SCREEN_OFF_DEFAULT 30u  /* 自动息屏超时默认 30 秒 */
#define CONFIG_STORE_LYRICS_TIMEOUT_DEFAULT 600u  /* 歌词显示时息屏超时默认 10 分钟 */
/* 时区（UTC 偏移，单位分钟）：默认 +480 = UTC+8（北京时间）。
   设置菜单 → 时间与日期 → 时区设置 可改（滚轮，15 分钟粒度）。
   ⚠ 全局键（tzoff），不进配置槽位；RTC 里存的是**本地墙钟时间**，
     网络对时按该偏移把 NTP 的 UTC 换算成本地时间后写入 RTC。 */
#define CONFIG_STORE_TZ_OFFSET_DEFAULT  480
#define CONFIG_STORE_TZ_OFFSET_MIN     (-720)   /* UTC-12:00 */
#define CONFIG_STORE_TZ_OFFSET_MAX      840     /* UTC+14:00 */
#define CONFIG_STORE_CLICK_WHEEL_DEFAULT 1u  /* 虚拟 ClickWheel 默认启用 */
#define CONFIG_STORE_CW_REVERSE_DEFAULT  0u  /* 滑动方向默认"正常"（顺时针向下滚） */
#define CONFIG_STORE_CW_SPEED_DEFAULT    0u  /* 速度档位默认"普通"（圈数不折减） */

/**
 * 虚拟 ClickWheel 速度档位（NVS 配置 clkwheel_spd）
 *
 * ⚠ 数值必须与 `core/ui/click_wheel.h` 的 `CLICK_WHEEL_SPEED_*` 一致
 *   （`ui/settings_menu.c` 里有 `_Static_assert` 兜底校验）：core/ui 不依赖
 *   config_store，两边各自定义同一组数值。
 */
typedef enum {
    CONFIG_STORE_CW_SPEED_NORMAL = 0,  /* 普通：圈数按模型原值（不计算） */
    CONFIG_STORE_CW_SPEED_FAST   = 1,  /* 快速：圈数 × 0.75 */
    CONFIG_STORE_CW_SPEED_TURBO  = 2,  /* 极速：圈数 × 0.50 */
    CONFIG_STORE_CW_SPEED_COUNT  = 3,
} config_store_cw_speed_t;

/**
 * 睡眠定时「开机自动开启」模式（NVS 键 sleepauto）
 *
 * 取代原来的布尔开关 sleep_def_on（旧键仍会在首次升级时读取一次做迁移：
 * 老值为 1 → 总是开启，0 → 总是关闭）。
 */
typedef enum {
    CONFIG_STORE_SLEEP_AUTO_OFF   = 0,  /* 总是关闭：开机不自动开启定时 */
    CONFIG_STORE_SLEEP_AUTO_RANGE = 1,  /* 按时间段：开机时在时间段内才开启 */
    CONFIG_STORE_SLEEP_AUTO_ALWAYS = 2, /* 总是开启：每次开机都开启 */
    CONFIG_STORE_SLEEP_AUTO_COUNT = 3,
} config_store_sleep_auto_t;

/**
 * 进度条拖动模式（NVS 键 seekmode，设置 → 播放设置 → 进度条模式）
 *
 * - 绝对定位（默认）：手指按在进度条哪个位置，就跳到那个位置；
 * - 相对定位：按下滑动时按**手指位移**改变位置（不回跳到按下点），
 *   整条进度条宽度的位移 = 2 分钟。适合长音频微调。
 * 全局键，不进配置槽位。
 */
typedef enum {
    CONFIG_STORE_SEEK_MODE_ABSOLUTE = 0,  /* 绝对定位（默认） */
    CONFIG_STORE_SEEK_MODE_RELATIVE = 1,  /* 相对定位（一屏 = 2 分钟） */
    CONFIG_STORE_SEEK_MODE_COUNT    = 2,
} config_store_seek_mode_t;
#define CONFIG_STORE_PERF_MONITOR_DEFAULT 0u  /* 性能监视（FPS/CPU）默认关（开发者选项开启） */
#define CONFIG_STORE_TOUCH_TEST_DEFAULT   0u  /* 触摸测试白点默认关（开发者选项开启） */
#define CONFIG_STORE_TOUCH_LEFT_DEFAULT   0u  /* 触屏校准默认右撇子（以旋转后左上角为缩放原点） */
#define CONFIG_STORE_ROTATION_DEFAULT     0u /* 画面旋转默认 0°（2026-11-16 起；XIP from PSRAM 后 0° 已够快，
                                               且 0° 不需要 PPA 每块旋转，省掉 s_tile 与 1.2ms/块开销；
                                               开发者选项可切 0/90/180/270） */
#define CONFIG_STORE_REPLAY_GAIN_DEFAULT  1u  /* 回放增益总开关默认开（保持既有行为） */
#define CONFIG_STORE_LYRICS_DEFAULT       1u  /* 歌词总开关默认开（播放页歌词层 + 切歌解析） */
#define CONFIG_STORE_BATT_CARE_DEFAULT    0u  /* 电池健康保护默认关（标准 4.2V 满电） */
#define CONFIG_STORE_AUTO_RESCAN_DEFAULT  1u  /* 自动重扫默认开（开机遍历曲库判断增删） */
#define CONFIG_STORE_TIME_24H_DEFAULT     1u  /* 时间显示默认 24 小时制 */
#define CONFIG_STORE_REMEMBER_POS_DEFAULT 0u  /* 「记住播放位置」默认关（设置 → 播放设置） */
#define CONFIG_STORE_SEEK_MODE_DEFAULT    0u  /* 进度条模式默认 0 = 绝对定位 */
#define CONFIG_STORE_HP_DETECT_DEFAULT    0u  /* 「耳机拔出检测」默认关（部分机器插座公差大，
                                                 检测不可靠；关闭时代码层视为耳机始终插入） */

/* ------------------------------------------------------------------ */
/* 配置槽位（SAVE1~SAVE4）                                             */
/* ------------------------------------------------------------------ */

/**
 * 配置槽位数量（NightPlayer 原版功能「配置插槽」）
 *
 * 每个槽位独立保存一份"当前配置"：音量 / 循环模式 / 随机开关 / 随机位置 /
 * 睡眠定时时长 / EQ 预设（文件名 + 参数）/ 最后播放的歌曲全局下标。
 * 另有"当前活跃槽位"索引单独记忆（不属于任何槽位）。
 *
 * ⚠ 修改本值只需改这一处：NVS 键名按下标生成（slot0~slot3），UI 列表按
 *   config_store_slot_count() 生成，无其它硬编码。
 */
#define CONFIG_STORE_SLOT_COUNT  4u

/** 槽位里的播放列表名缓冲大小（UI 显示 SAVE1 <列表名> 用）。
 *  目录/歌单名上限 128（player_controller_status_t::dir_name 同款） */
#define CONFIG_STORE_SLOT_NAME_MAX  128

/** 配置变更回调（在调用 set_xxx 的线程上下文中同步执行） */
typedef void (*config_store_cb_t)(void *ctx);

/**
 * @brief 初始化配置存储：打开 NVS 并加载全部配置到内存
 *
 * 内部调用 nvs_flash_init()（首次自动格式化 nvs 分区），可在硬件初始化
 * 前调用。可重复调用，已初始化时直接返回。
 */
void config_store_init(void);

/* ---------- 读取（内存值，开机时已从 NVS 加载） ---------- */

/** @brief 当前音量档位（0~30，0=静音） */
uint8_t config_store_get_volume(void);

/** @brief 当前亮度（0~255） */
uint8_t config_store_get_brightness(void);

/** @brief 当前循环模式（uint8，取值对应 player_loop_mode_t） */
uint8_t config_store_get_loop_mode(void);

/** @brief 随机播放开关（true=随机播放，false=顺序播放） */
bool config_store_get_shuffle(void);

/**
 * @brief 读取保存的随机播放位置（无限随机序列的逻辑位置）
 *
 * @param[out] pos 随机位置（uint64）
 * @return true 有记录；false 无记录（首次开启随机 / 从未保存过）
 */
bool config_store_get_shuffle_pos(uint64_t *pos);

/** @brief 睡眠定时的默认时长（分钟，0=无默认）。全局一份，与配置槽位无关；是否自动开启由 sleep_auto 决定 */
uint32_t config_store_get_sleep_default_min(void);

/** @brief 睡眠定时「开机自动开启」模式（总是关闭 / 按时间段 / 总是开启） */
config_store_sleep_auto_t config_store_get_sleep_auto_mode(void);

/** @brief 睡眠定时时间段-开始小时（0~23；仅「按时间段」模式生效） */
uint8_t config_store_get_sleep_range_start_hour(void);

/** @brief 睡眠定时时间段-结束小时（0~23；左闭右开，可与开始小时构成跨零点区间） */
uint8_t config_store_get_sleep_range_end_hour(void);

/** @brief 睡眠定时清醒感知开关（true=切歌/调音量等动作按 NightPlayer 算法加时） */
bool config_store_get_sleep_awake(void);

/**
 * @brief 自动重扫开关（默认开）
 *
 * true  = 开机在缓存有效时仍遍历曲库算指纹，判断有没有增删/改名/换歌单；
 * false = 只校验缓存文件本身有效（magic/版本/长度/CRC）就进主界面，
 *         **跳过拓扑探针**（5838 文件约 1.3s，是开机最大单项）。缓存文件跟着
 *         卡走，所以换卡天然"没文件 → 重扫"，不需要额外的卡身份比对。
 */
bool config_store_get_auto_rescan(void);

/** @brief 自动息屏超时（秒，0=不自动息屏；默认 30） */
uint32_t config_store_get_screen_off_s(void);

/**
 * @brief 歌词显示时的自动息屏超时（秒，默认 600 = 10 分钟）
 *
 * 只在播放页歌词层实际显示时生效（由 power_service_set_lyrics_showing() 切换）；
 * 其它时候仍用 config_store_get_screen_off_s()。全局键 lyr_timeout，不进槽位。
 */
uint32_t config_store_get_lyrics_timeout_s(void);

/**
 * @brief 时区（UTC 偏移，单位分钟；默认 +480 = UTC+8）
 *
 * RTC 存的是本地墙钟时间，网络对时按 `UTC + 本偏移` 写入；手动修改时间/日期
 * 直接按用户看到的本地时间写 RTC。修改本值时由 UI 负责同步平移 RTC（保持
 * 绝对时刻不变），见 ui/time_date_popup.c。
 */
int config_store_get_tz_offset_min(void);

/** @brief 虚拟 ClickWheel 速滑按钮开关（true=长列表显示速滑按钮；默认开） */
bool config_store_get_click_wheel(void);

/** @brief 虚拟 ClickWheel 滑动方向（true=反转：顺时针向上滚；默认正常） */
bool config_store_get_click_wheel_reverse(void);

/** @brief 虚拟 ClickWheel 速度档位（取值见 config_store_cw_speed_t，默认普通） */
uint8_t config_store_get_click_wheel_speed(void);

/** @brief 性能监视开关（true=屏幕右下角显示 LVGL FPS/CPU 信息；默认关） */
bool config_store_get_perf_monitor(void);

/** @brief 触摸测试白点开关（true=开机创建跟随手指的白色圆点；默认关） */
bool config_store_get_touch_test(void);

/**
 * @brief 画面旋转角度（顺时针 0/90/180/270；默认 0）
 *
 * 实验性功能（PPA 硬件旋转，见 ideas_and_exps/PPA_ROTATE.md）：
 * 只旋转画面，**不旋转触摸**。由开发者选项切换，立即生效并持久化；
 * 开机时由 lvgl_port_init 读取后交给 PPA 旋转模块。
 * 无 NVS 记录（首次烧录/升级）时返回 CONFIG_STORE_ROTATION_DEFAULT。
 */
uint16_t config_store_get_display_rotation(void);

/**
 * @brief 触屏校准：是否左手握持（左撇子模式；默认 false = 右撇子）
 *
 * 触摸坐标的变换顺序是「先按画面旋转做逆变换，再按本项决定 29/30 缩放的
 * 锚角」：右撇子以**旋转后的左上角**为原点，左撇子以**旋转后的右上角**
 * 为原点（纵向都以顶部为原点）。由「显示设置 → 触屏校准」切换，立即生效。
 */
bool config_store_get_touch_left_handed(void);

/** @brief 回放增益总开关（true=按 .npd 元数据增益应用；false=全部按 0dB 播放。
 *          默认开。⚠ 2026-12-13 起播放设置页无入口，配置仍生效） */
bool config_store_get_replay_gain(void);

/**
 * @brief 歌词总开关（全局键 lyrics，默认开，不进配置槽位）
 *
 * 关闭后切歌不再读取 .lrc、播放页歌词层隐藏（第四页「播放设置」第 4 格切换）。
 * 歌词数据本身仍由 core/music/lyrics 管理，本开关只在加载/显示入口判断。
 */
bool config_store_get_lyrics(void);

/**
 * @brief 电池健康保护开关（true=充到限充上限后软件停充，约 80~90% 电量；默认关）
 *
 * 读取后由 main.c 在开机时调用 battery_set_health_protection() 下发到 PMU；
 * 设置菜单切换时也由页面回调立即下发。PMU 每次上电都会回 4.2V，故不能只
 * 依赖"上次写过"。
 */
bool config_store_get_batt_care(void);

/** Harmonia 界面主题（全局键 uitheme）：0=暖纸（默认），1=夜墨。 */
uint8_t config_store_get_ui_theme(void);

/** 确定性随机（全局键 shufdet）：默认开；关闭后用每次启动生成的会话盐洗牌。 */
bool config_store_get_shuffle_deterministic(void);

/** 旧版待机表盘兼容接口：false=标准作战，true=初号机觉醒。 */
bool config_store_get_clock_style(void);

/** 待机表盘风格（全局键 clkstyle2）：0=黑胶唱机（默认），1=标准作战，2=初号机觉醒。 */
uint8_t config_store_get_clock_style_v2(void);

/**
 * @brief DAC 过采样滤波器当前逻辑档位（0~4，对应 audio_dac_filter_t；默认 0）
 *
 * 0 陡峭/最小相位（默认）、1 陡峭/线性相位、2 缓慢/最小相位、
 * 3 缓慢/线性相位、4 无过采样 (NOS)。
 * ⚠ 本模块只存储；正常切换请调用 audio_set_dac_filter()。
 */
uint8_t config_store_get_dac_filter(void);

/**
 * @brief 是否已解除 DAC 音量限制（全局键 volunlock，不进配置槽位）
 *
 * true 时 DAC 有效档 = 用户档 + 9（1..30 → 10..39，30 档 = DAC 满音量）；
 * UI/按键/配置里的用户档仍是 0~30。
 */
bool config_store_get_volume_unlock(void);

/**
 * @brief 输出档（全局键 outprof，移植自 QYOS「输出设置」，不进配置槽位）
 *
 * 0~2 = 耳机 低阻16Ω / 中阻32Ω / 仅高阻，3 = 线路（默认），
 * 4 = 直通（线路 + 数字音量锁 0 dB）。
 * ⚠ 本模块只存储；实际切换由 audio_set_output_profile() 完成。
 */
uint8_t config_store_get_output_profile(void);

/**
 * @brief 耳机增益档（全局键 hpgain，不进配置槽位）
 *
 * 0 = 低阻 16 / 1 = 中阻 32 / 2 = 仅高阻（QYOS「输出设置」的耳机增益）。
 * 2026-12-13 起从「输出设置」弹窗独立成播放设置页的一格：切到线路/直通后
 * 仍记住该档，输出档回到「耳机」时用它恢复（耳机档下 outprof == hpgain）。
 * ⚠ 本模块只存储；实际切换由 audio_set_output_profile() 完成。
 */
uint8_t config_store_get_hp_gain(void);

/**
 * @brief 内置音效方案（全局键 sndpres，不进配置槽位）
 *
 * 0 = 原声直出（默认） / 1 = 润泽人声 / 2 = 古典交响 / 0xFF = 未选（用 .eq 或无 EQ）。
 * ⚠ 本模块只存储；实际应用由 sound_preset_apply() 完成。
 */
uint8_t config_store_get_sound_preset(void);

/**
 * @brief 「记住播放位置」开关（全局键 rememberpos，默认关，不进配置槽位）
 *
 * true 时 player_controller 在暂停/关机保存现场时会把当前曲的**秒数**一并
 * 记下（槽位 blob 里的 last_pos_s + 旧兼容键 last_pos），下次开机恢复上次
 * 歌曲时从该秒数继续；false 时只恢复歌曲、从开头播（NightPlayer 原行为）。
 */
bool config_store_get_remember_position(void);

/**
 * @brief 进度条拖动模式（全局键 seekmode，默认绝对定位，不进配置槽位）
 *
 * 取值见 config_store_seek_mode_t；仅影响播放页进度条的交互方式，
 * 由 ui/now_playing.c 在拖动事件里实时读取。
 */
uint8_t config_store_get_seek_mode(void);

/**
 * @brief 「耳机拔出检测」开关（全局键 hpdetect，默认关，不进配置槽位）
 *
 * true = 采纳 CS43131 HPDETECT 的耳机插入状态（开机/播放中做输出有效性检查）；
 * false = 代码层视为耳机始终插入（audio_hp_is_plugged /
 * audio_has_valid_audio_output 恒为 true），设置页同时隐藏耳机状态条目。
 */
bool config_store_get_hp_detect(void);

/** @brief 时间显示是否 24 小时制（true=24h，默认；false=12h，不显示上下午） */
bool config_store_get_time_24h(void);

/** @brief 关机前是否在播放（true=播放中，开机自动续播；false=已暂停/停止，
 *          开机只恢复现场不自动播放）。无 NVS 记录时默认 false（开机暂停）。 */
bool config_store_get_was_playing(void);

/**
 * @brief 读取上次播放歌曲（只记歌曲；秒数看 config_store_get_last_position）
 *
 * ⚠ NightPlayer 原版机制只记忆"当前歌曲"，开机从歌曲开头开始。本项目
 *   2026-11 起新增「记住播放位置」开关（默认关）：开关打开时秒数会与歌曲
 *   一起保存/恢复，开关关闭时秒数恒为 0（等于从开头播）。
 *
 * @param[out] global 上次播放歌曲全局下标（可 NULL）
 * @return true 有记录（NVS 中存在有效的上次播放记录）；false 无记录
 */
bool config_store_get_last_song(uint32_t *global);

/**
 * @brief 读取上次播放歌曲的秒数位置
 *
 * 只在「记住播放位置」开关打开时由 player_controller 写入；0 表示无位置
 * 记录（从开头播）。与 config_store_get_last_song 的歌曲成对有效。
 *
 * @param[out] pos_s 上次播放位置（秒，可 NULL）
 * @return true 有非零位置记录；false 无记录/位置为 0
 */
bool config_store_get_last_position(uint32_t *pos_s);

/**
 * @brief 读取当前 EQ 预设选择（.eq 文件名 + 解析参数，NVS 持久化）
 *
 * 无 EQ 记录时返回 false，name 置空串。对应 FUTURE_PLAN 第 10 点：
 * 参数数据随文件名一并入 NVS，开机恢复 DSP 无需再读 SD 卡。
 *
 * @param[out] name        .eq 文件名缓冲（EQ_FILE_NAME_MAX 字节；可 NULL）
 * @param[in]  name_size   name 缓冲大小
 * @param[out] preset_out  解析参数（可 NULL）；有记录时填充
 * @return true 当前选择了 EQ；false 无 EQ（name 置空）
 */
bool config_store_get_eq(char *name, size_t name_size, eq_preset_t *preset_out);

/**
 * @brief 设置当前 EQ 预设选择并持久化（触发变更回调，设置页 EQ 格同步）
 *
 * @param name   .eq 文件名（不含路径，长度须 < EQ_FILE_NAME_MAX）
 * @param preset 解析参数（band_count 有效）；name 或 preset 为 NULL 时清除
 *               （无 EQ）
 */
void config_store_set_eq(const char *name, const eq_preset_t *preset);

/* ------------------------------------------------------------------ */
/* 飞地 DAC 模式设置（USB 声卡，2026-11）                              */
/* ------------------------------------------------------------------ */
/*
 * 需求（2026-11）：飞地的 USB 声卡模式
 *   - 使用**一套独立的 DAC EQ**（与播放器的 EQ 互不影响）；
 *   - 音量单独记忆一套（下次进入恢复）。
 *
 * 存储：NVS 独立全局键 dac_uacvol / dac_eqname / dac_eqdata。
 * 不进配置槽位、不写旧全局键，开机在 config_store_init() 里加载。
 * ⚠ NVS 写入口仍只有本模块（cfg_set_* + cfg_commit），不要在别处直接调
 *   nvs_set_*（见 ideas_and_exps/NVS_WRITE_BUDGET.md）。
 */

/** 飞地 DAC 模式（音量的存储维度） */
typedef enum {
    CONFIG_STORE_DAC_MODE_UAC = 0,  /**< USB 声卡（UAC2） */
    CONFIG_STORE_DAC_MODE_COUNT,
} config_store_dac_mode_t;

/** DAC 模式默认音量档（0~30；16 档 ≈ DAC 59%，与播放器默认档一致） */
#define CONFIG_STORE_DAC_VOLUME_DEFAULT 16u

/** @brief 读取某个 DAC 模式的记忆音量（0~30；非法模式返回默认档） */
uint8_t config_store_get_dac_volume(config_store_dac_mode_t mode);

/** @brief 设置某个 DAC 模式的音量并落盘（越界钳位；值未变不写 NVS） */
void config_store_set_dac_volume(config_store_dac_mode_t mode, uint8_t vol);

/**
 * @brief 读取飞地 DAC EQ（USB 声卡使用）
 *
 * @param[out] name        .eq 文件名缓冲（可 NULL）
 * @param[in]  name_size   name 缓冲大小
 * @param[out] preset_out  解析参数（可 NULL）
 * @return true 有 EQ；false 无 EQ（name 置空、preset 全零）
 */
bool config_store_get_dac_eq(char *name, size_t name_size, eq_preset_t *preset_out);

/* ---------- 写入（更新内存 + 写 NVS + 通知变更回调） ---------- */

/** @brief 设置音量档位并持久化（0~30，0=静音，越界自动钳位） */
void config_store_set_volume(uint8_t vol);

/** @brief 设置亮度并持久化（0~255） */
void config_store_set_brightness(uint8_t brightness);

/* ---------- 延迟落盘（高频 UI 调节专用，见 NVS_WRITE_BUDGET.md） ----------
 *
 * 背景：一次 nvs_commit() 要写一整页 flash（4KB）并关掉两颗核的外部缓存
 * 5~20ms。亮度/音量竖条拖动时值每帧都在变（亮度约 30 次/秒），若每次 set
 * 都落盘，LVGL 的 33ms 帧预算会被反复吃光 → 用户可见的剧烈卡顿，且 NVS
 * 只 6 页、会被“追加写 + 页满 GC/擦除”反复磨损。
 *
 * 做法：拖动期间只调 *_deferred 版本（只更新内存 + 置脏标志），落盘统一由
 * config_store_flush_pending() 在“松手 / 静默 500ms / 息屏 / 关机 / 切槽位”
 * 时做一次。硬件（DAC 音量、屏幕亮度）仍由调用方每帧实时写，不受影响。
 */

/**
 * @brief 设置亮度：**只改内存 + 通知，不写 NVS**（高频拖动专用）
 *
 * 仅供亮度竖条的 LV_EVENT_PRESSING 使用；需要“立即落盘”的场景（开机的
 * 无卡亮度拉满等）继续用 config_store_set_brightness()。
 * 落盘由 config_store_flush_pending() 完成。
 *
 * @param brightness 0~255，低于 CONFIG_STORE_BRIGHTNESS_MIN 自动钳位
 */
void config_store_set_brightness_deferred(uint8_t brightness);

/**
 * @brief 设置音量：**只改内存 + 通知，不写 NVS**（高频拖动专用）
 *
 * 语义与 config_store_set_volume() 相同（0~30，越界钳位），但把“写槽位
 * blob”推迟到 config_store_flush_pending()。仅供音量竖条 PRESSING 使用。
 *
 * ⚠ 调用方仍须**先** audio_set_volume_level() 再调本函数：变更回调读的是
 *   audio 的当前值，顺序反了状态栏显示会滞后一档。
 */
void config_store_set_volume_deferred(uint8_t vol);

/**
 * @brief 把“延迟落盘”的字段写入 NVS（亮度和音量）
 *
 * - force = false：距最后一次修改已静默 ≥ 500ms 才写（保底，由 ui/app.c 的
 *   100ms 定时器周期调用）；
 * - force = true：立刻写（松手 / 息屏 / 关机 / 切槽位等必须落盘的时刻）。
 *
 * 无脏字段时立即返回，不产生任何 flash 操作。
 *
 * ⚠ 发起任务必须**栈在内部 RAM**（写 flash 会关外部缓存）：LVGL 任务、
 *   deep_worker 可以；power_svc 等 PSRAM 栈任务不行，见
 *   FLASH_WRITE_VS_PSRAM.md §五。
 */
void config_store_flush_pending(bool force);

/** @brief 设置循环模式并持久化（uint8，对应 player_loop_mode_t） */
void config_store_set_loop_mode(uint8_t mode);

/** @brief 设置随机播放开关并持久化 */
void config_store_set_shuffle(bool on);

/**
 * @brief 保存随机播放位置并持久化（由 player_controller 调用）
 *
 * ⚠ 值（且 valid 标志）未变时**直接返回、不写 NVS**：切槽位/暂停/关机会反复
 *   调本接口，整块重写槽位 blob 没必要（见 CONFIG_SLOTS.md §七.3）。
 */
void config_store_set_shuffle_pos(uint64_t pos);

/**
 * @brief 设置睡眠定时的默认时长并持久化（分钟，0=关闭）
 *
 * ⚠ 全局键（sleepdef），**不进配置槽位**：切换 SAVE1~SAVE4 不会改变它，
 *   也不会把定时重新开表（睡眠定时与配置槽位互相独立）。
 */
void config_store_set_sleep_default_min(uint32_t minutes);

/** @brief 设置睡眠定时「开机自动开启」模式并持久化（全局键，同样不进槽位） */
void config_store_set_sleep_auto_mode(config_store_sleep_auto_t mode);

/**
 * @brief 设置睡眠定时时间段的开始/结束小时并持久化
 *
 * 自动收敛：参数钳到 0~23；两者相等时把结束小时改为 (start + 1) % 24
 * （时间段不可为空，与 UI 弹窗的"不可相同"校验一致）。
 */
void config_store_set_sleep_range_hours(uint8_t start_hour, uint8_t end_hour);

/** @brief 设置睡眠清醒感知开关并持久化 */
void config_store_set_sleep_awake(bool on);

/** @brief 设置自动重扫开关并持久化（下次开机生效） */
void config_store_set_auto_rescan(bool on);

/** @brief 设置自动息屏超时并持久化（秒，自动收敛到 5~3600，0=不自动息屏） */
void config_store_set_screen_off_s(uint32_t seconds);

/** @brief 设置歌词显示时的自动息屏超时并持久化（秒，收敛到 10~3600，
 *          档位与屏幕超时相同；默认 600 = 10 分钟）。
 *          显示设置 →「歌词显示屏幕超时」。 */
void config_store_set_lyrics_timeout_s(uint32_t seconds);

/**
 * @brief 设置时区偏移并持久化（分钟，自动收敛到 -720~840，按 15 分钟取整）
 *
 * ⚠ 本函数只改配置，不移动 RTC：需要"改时区后钟面跟着变"的调用方
 *   （ui/time_date_popup.c）负责把 RTC 平移 (new - old) 分钟。
 */
void config_store_set_tz_offset_min(int minutes);

/** @brief 设置虚拟 ClickWheel 开关并持久化（设置菜单 → 虚拟 ClickWheel 子页）。
 *          与"重启生效"的开发者选项不同，本项立即生效：调用方随后
 *          click_wheel_set_enabled() 隐藏/显示速滑按钮；同时通知变更回调 */
void config_store_set_click_wheel(bool on);

/** @brief 设置虚拟 ClickWheel 滑动方向并持久化（true=反转）。
 *          立即生效：调用方随后 click_wheel_set_reverse()；同时通知变更回调 */
void config_store_set_click_wheel_reverse(bool reverse);

/** @brief 设置虚拟 ClickWheel 速度档位并持久化（取值见 config_store_cw_speed_t，
 *          越界钳到"普通"）。立即生效：调用方随后
 *          click_wheel_set_speed()；同时通知变更回调 */
void config_store_set_click_wheel_speed(uint8_t speed);

/** @brief 设置性能监视开关并持久化（开发者选项；立即生效，调用方随后
 *          lvgl_port_set_perf_monitor()，仅持久化不通知回调） */
void config_store_set_perf_monitor(bool on);

/** @brief 设置触摸测试白点开关并持久化（开发者选项；开机检查，重启生效，
 *          仅持久化不通知回调） */
void config_store_set_touch_test(bool on);

/** @brief 设置画面旋转角度并持久化（显示设置；0/90/180/270，越界忽略）。
 *          ⚠ 只存 NVS：实际生效由调用方随后调用
 *            lvgl_port_set_display_rotation()（立即重绘）完成 */
void config_store_set_display_rotation(uint16_t cw_deg);

/** @brief 设置触屏校准的左右手（true=左撇子，false=右撇子；默认右撇子）。
 *          立即生效（触摸 read_cb 每次轮询都读本配置），仅持久化不通知回调 */
void config_store_set_touch_left_handed(bool left);

/** @brief 设置回放增益总开关并持久化（2026-12-13 起设置页无入口，配置仍生效）。
 *          立即生效：音频链路由控制器轮询到变化后重新应用增益；同时通知
 *          变更回调，让设置页底部文字立即显示"关闭"/增益值 */

/**
 * @brief 设置歌词总开关并持久化（播放设置页第 4 格，全局键 lyrics）
 *
 * 只写配置 + 通知变更回调：真正的加载/释放由调用方随后通过
 * player_controller_reload_lyrics() 投递给播放控制器完成
 * （切歌路径也会按本开关决定是否解析 .lrc）。
 */
void config_store_set_lyrics(bool on);

/** @brief 设置电池健康保护开关并持久化（设置菜单「电源选项」）。
 *          ⚠ 只存 NVS：PMU 的 CV 写入由调用方随后调用
 *            battery_set_health_protection()（或开机时 main.c）完成 */
void config_store_set_batt_care(bool on);

void config_store_set_ui_theme(uint8_t theme);
void config_store_set_shuffle_deterministic(bool on);
void config_store_set_clock_style(bool armed);
void config_store_set_clock_style_v2(uint8_t style);

/**
 * @brief 设置 DAC 过采样滤波器逻辑档位并持久化（全局键 dacfilter2，不进槽位）
 *
 * @param filter audio_dac_filter_t 的整数值 0~4；越界值忽略
 * ⚠ 本模块只存储；正常切换请统一调用 audio_set_dac_filter()，由它控制
 *   静音时序并在成功后调用本接口。旧键 dacfilter 仅用于首次迁移。
 */
void config_store_set_dac_filter(uint8_t filter);

/**
 * @brief 保存输出档（全局键 outprof）并通知变更回调
 *
 * 越界值钳到「线路」（3）。⚠ 本模块只存储；调用方随后需调
 * audio_set_output_profile() 让硬件立即生效。
 */
void config_store_set_output_profile(uint8_t profile);

/**
 * @brief 保存耳机增益档（全局键 hpgain，0~2）并通知变更回调
 *
 * 越界值忽略（不写 NVS）。⚠ 本模块只存储；调用方随后需调
 * audio_set_output_profile(gain) 让硬件立即生效（耳机档下二者相同）。
 */
void config_store_set_hp_gain(uint8_t gain);

/**
 * @brief 保存内置音效方案选择（全局键 sndpres）并通知变更回调
 *
 * 0~2 合法；0xFF = 未选（用 .eq 或无 EQ）。其它越界值按默认 0（原声直出）处理。
 * ⚠ 本模块只存储；调用方随后需调 sound_preset_apply()。
 */
void config_store_set_sound_preset(uint8_t preset);

/**
 * @brief 一次性切换“解除音量限制”开关与当前槽位音量
 *
 * @param unlock true=解除限制（DAC 有效档 = 用户档 + 9）
 * @param volume 切换后的用户音量档（0~30，越界钳位）
 *               开启时调用方传 0；关闭时传当前音量（保持不变）
 *
 * ⚠ 内部把槽位音量与开关放在同一次 nvs_commit 里，避免出现
 *   “开关已开、音量还是高的”的中间状态。
 * ⚠ 本函数只负责存储 + 通知，不操作 DAC；开启时的静音由调用方先做。
 * ⚠ 会写 flash：调用任务栈必须在内部 RAM（设置菜单的 LVGL 任务满足）。
 */
void config_store_set_volume_unlock(bool unlock, uint8_t volume);

/** @brief 设置「记住播放位置」开关并持久化（全局键 rememberpos，不进槽位）。
 *          立即生效：下一次暂停/关机保存现场时开始记秒数；关闭后保存的秒数
 *          会被清 0（不会拿旧歌的秒数配到别的歌上）。 */
void config_store_set_remember_position(bool on);

/** @brief 设置进度条拖动模式并持久化（全局键 seekmode，不进槽位；越界钳到
 *          绝对定位）。立即生效：播放页每次拖动事件都重新读取。 */
void config_store_set_seek_mode(uint8_t mode);

/** @brief 设置「耳机拔出检测」开关并持久化（全局键 hpdetect，不进槽位）。
 *          立即生效：开机/播放中的输出有效性检查与设置页状态条目都实时读取。 */
void config_store_set_hp_detect(bool on);

/** @brief 设置时间显示制式并持久化（true=24h，false=12h；状态栏/下拉栏立即刷新） */
void config_store_set_time_24h(bool on);

/** @brief 设置关机前播放状态并持久化（由 player_controller 在关机保存
 *          播放位置时一并调用；UI 无展示，不通知回调） */
void config_store_set_was_playing(bool playing);

/**
 * @brief 保存上次播放歌曲的秒数位置：**只改内存，不写 NVS**（返回是否变化）
 *
 * 与 config_store_set_last_song_ram 同属"合并写"接口：调用方改完歌曲 +
 * 秒数（+ 随机位置）后显式调一次 config_store_save_active_slot() 落盘。
 * pos_s = 0 表示清空位置记录（「记住播放位置」关闭时用）。
 *
 * ⚠ 秒数随槽位 blob 一起存（每个槽位各记一份，与槽位里的歌曲配对）；
 *   槽位从未保存过的兼容态还会写旧全局键 last_pos。
 */
bool config_store_set_last_pos_ram(uint32_t pos_s);

/**
 * @brief 保存上次播放歌曲：**只改内存，不写 NVS**（返回内存值是否变化）
 *
 * 用于把“同一逻辑操作里的多次槽位写”合并成一次：调用方在改完所有字段后
 * 显式调用一次 config_store_save_active_slot() 即可（见 player_controller
 * 的 player_sync_config / player_persist_position）。
 * ⚠ 单独调用本函数而不跟 save_active_slot，位置变化只在本次会话内有效。
 */
bool config_store_set_last_song_ram(uint32_t global);

/**
 * @brief 保存随机播放位置：**只改内存，不写 NVS**（返回内存值是否变化）
 *
 * 语义同 config_store_set_last_song_ram（合并写用）。
 */
bool config_store_set_shuffle_pos_ram(uint64_t pos);

/** @brief 清除"上次播放位置"与"随机播放位置"记录（failsafe 界面"重置歌曲位置"
 *          按钮用）：内存标志置无效并写回 NVS（valid 标志=0），下次开机视为
 *          无位置记录 → 从第一首顺序播放 / 随机模式重新生成随机起点。
 *          秒数位置（last_pos_s）一并清 0。不清除音量/循环模式等其它用户配置。 */
void config_store_reset_position(void);

/**
 * @brief 检查当前启动是否为“刷入新固件后的首次启动”
 *
 * 比较当前 app 描述符里的 app_elf_sha256 与 NVS 中保存的上次固件指纹：
 * 不一致或没有记录时返回 true，并把当前指纹写入 NVS（持久化，供后续
 * 启动判断）；相同返回 false。仅固件内容变化（重新构建/烧写新镜像）会
 * 触发；重复烧写完全相同镜像不算新固件。
 *
 * @note 必须在 config_store_init() 成功之后调用。
 * @return true 新固件首次启动；false 同镜像已启动过（或 NVS 不可用）
 */
bool config_store_check_firmware_changed(void);

/* ------------------------------------------------------------------ */
/* 活跃配置槽位的加载与保存                                              */
/* ------------------------------------------------------------------ */

/**
 * @brief 开机加载活跃槽位（app_main 中 config_store_init 之后立刻调用）
 *
 * 读取"当前活跃槽位"索引（无记录 = 槽位 1），若该槽位已保存过数据，则把它整份
 * 载入内存（此后 get_xxx 返回的就是该槽位的值）。槽位为空时保持 config_store_init
 * 读到的旧全局键值（升级兼容）。
 *
 * ⚠ 必须在**任何读取槽位内字段的动作之前**调用：player_controller_init 要按
 *   last_song/loop/shuffle 恢复现场，main.c 要按它应用音量/EQ。
 */
void config_store_load_active_slot(void);

/**
 * @brief 把当前内存中的配置存回**当前活跃槽位**（写 NVS）
 *
 * 调用点：切换槽位前、关机时（player_controller 保存播放位置之后）。
 */
void config_store_save_active_slot(void);

/**
 * @brief 记录"当前列表名"快照（UI 显示 SAVE1 <列表名> 用，由 UI/播放侧调用）
 *
 * 存进**当前活跃槽位**的内存配置（与 last_global 同属一个槽位，下次
 * config_store_save_active_slot 时随 blob 一起落盘；本函数**不写 NVS**）。
 * config_store 不认识 playlist，故名字由调用方提供。
 *
 * @param name 目录/歌单名（NULL 或空串忽略）
 */
void config_store_set_slot_list_name(const char *name);

/**
 * @brief 派发待处理的配置变更通知（**必须在 LVGL 任务上下文调用**）
 *
 * 由 ui/app.c 的一个 100ms lv_timer 周期调用。所有已注册回调（设置页/状态栏/
 * 通知栏）都在这里、在 LVGL 任务里执行，因此可以安全操作 LVGL 控件。
 *
 * 无待通知时立即返回；派发期间若有新的 set_xxx 发生，会在下一轮再派发一次
 * （不丢通知、不递归）。
 */
void config_store_notify_dispatch(void);

/**
 * @brief 注册配置变更回调（最多 4 个，重复注册会覆盖同名项）
 *
 * ⚠ **回调不在 set_xxx 里同步执行**：set_xxx 只置"待通知"标志，回调统一由
 *   config_store_notify_dispatch() 在 **LVGL 任务上下文**里派发（ui/app.c 的
 *   100ms 定时器），因此回调内可以安全操作 LVGL 控件，且任何任务都可以调用
 *   set_xxx（不会在非 LVGL 任务里碰 UI 对象树）。
 *
 * @param cb  回调函数（NULL 忽略）
 * @param ctx 透传给回调的用户上下文
 */
void config_store_register_cb(config_store_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif
