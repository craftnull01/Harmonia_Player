#include "ui/notification_panel.h"
#include "ui/battery_indicator.h"
#include "ui/bt_quick_panel.h"
#include "ui/clock_display.h"
#include "ui/list_common.h"
#include "ui/settings/settings_menu.h"
#include "ui/toast.h"

#include "core/fonts/font_icons.h"      /* ICON_*：assets/icons 烘进 NPF 的 PUA 图标字形 */
#include "core/fonts/system_font.h"
#include "core/fonts/system_smaller_font.h"
#include "core/hardware/audio/audio.h"
#include "core/hardware/bt/bt_service.h"
#include "core/hardware/rtc.h"
#include "core/hardware/audio/mp3_player.h"
#include "core/image/default_cover.h"
#include "core/hardware/display.h"
#include "core/player/player_controller.h"
#include "core/storage/bt_store.h"
#include "core/storage/config_store.h"
#include "core/storage/playlist.h"
#include "core/utils/sleep_timer.h"
#include "ui/now_playing.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "notification_panel";

#define NOTIF_BAR_HEIGHT   EXAMPLE_LCD_V_RES  /* 全屏下拉面板 */
#define NOTIF_TRIGGER_H    UI_STATUS_BAR_H    /* 顶部触发区域高度（= 状态栏高度） */
#define GRAB_BAR_H         69                 /* 底部上拉把手/判定区高度（视觉与手势区域一致） */
#define PANEL_OPEN_Y       0                  /* 面板展开时顶部 y（全屏） */
#define PANEL_CLOSED_Y     (-NOTIF_BAR_HEIGHT) /* 收起时完全隐藏于屏幕上方 */

/* 拖拽跟随与速度决策 */
#define VEL_SAMPLES  6
#define VEL_THRESH   400   /* px/s，超过则按速度方向决定 */

/* ------------------------------------------------------------------ */
/* 控制中心布局参数                                                     */
/* ------------------------------------------------------------------ */

/* 顶部信息区：左=时间/日期，右=电量数字 + 设置按钮（同一行，电量在左） */
#define NOTIF_HEADER_H     110

/* 卡片/内容布局（2026-12-15 按用户三次调整）
   从上到下：标题区 → 蓝牙卡片(左上，缩短) → 媒体卡(左下，与蓝牙卡同宽) + 亮度/音量竖条(右，向上加高) → 底部把手。
   两根竖条等宽等高（TRACK_W x TRACK_H，75×271），百分比数字放在滑块内部顶端。 */
#define CONTENT_PAD_X      20
#define CARD_RADIUS        7        /* 所有模块背景圆角再减小 5（12→7） */
#define CARD_BG_COLOR      lv_color_hex(0x2A2A2E)   /* 卡片深灰蓝底 */
#define CARD_GAP           10
#define BT_CARD_H          66
#define BT_CARD_W          240      /* 蓝牙卡片向左缩短（原为整行宽 420） */
#define BT_CARD_TOP        (NOTIF_HEADER_H + CARD_GAP)             /* 120 */
#define BOTTOM_TOP         (BT_CARD_TOP + BT_CARD_H + CARD_GAP)    /* 196 */
#define BOTTOM_H           (NOTIF_BAR_HEIGHT - GRAB_BAR_H - BOTTOM_TOP) /* 195 */
#define MEDIA_CARD_W       BT_CARD_W                               /* 与蓝牙卡片同宽 240 */
#define TRACK_GAP          13
#define TRACK_W            75       /* 原 100，缩窄 25% */
/* 竖条组顶部与蓝牙卡片上沿齐平，一直延伸到底部把手上沿 */
#define TRACK_GROUP_TOP    BT_CARD_TOP
#define TRACK_H            (NOTIF_BAR_HEIGHT - GRAB_BAR_H - TRACK_GROUP_TOP) /* 271 */
/* 两个竖条组右对齐到屏幕右边距 20px */
#define TRACK_X0           (EXAMPLE_LCD_H_RES - CONTENT_PAD_X - TRACK_W * 2 - TRACK_GAP) /* 277 */
#define TRACK_RADIUS       7        /* 与卡片一致的较小圆角 */
#define TRACK_FILL_RADIUS  4
#define TRACK_ICON_PAD_BOTTOM 14

/* 顶部信息区字号 */
#define NOTIF_TIME_FONT          (&lv_font_montserrat_48)
#define NOTIF_BATT_FONT          (&lv_font_montserrat_28)  /* 48 的 80%≈38，缩小 15% 后再缩小 10% → 28 */
#define NOTIF_SETTINGS_ICON_FONT (&lv_font_montserrat_38)
#define NOTIF_PCT_FONT           (&lv_font_montserrat_28)

/* 亮度滑动下限：引用 config_store 的全局下限（CONFIG_STORE_BRIGHTNESS_MIN，
   不允许滑到更低，防止屏幕完全看不清） */
#define BRIGHT_SLIDE_MIN  CONFIG_STORE_BRIGHTNESS_MIN

/* 亮度滑动灵敏度：每滑动 5px 调整 1%（亮度 0~255 = 100%，1% = 2.55 级） */
#define BRIGHT_PX_PER_PCT  5
/* 音量滑动灵敏度：每滑动 20px 调整 1 档（默认灵敏度 = 低段灵敏度） */
#define VOL_PX_PER_LEVEL   20
/* 高段灵敏度 = 默认灵敏度的 1/3（每 60px 调整 1 档）。
   只有按下时音量已到上限才进入高段，此时允许继续上调到 AUDIO_VOL_LEVEL_MAX；
   更慢的灵敏度避免一次手势就冲过安全档位（损伤耳朵）。 */
#define VOL_PX_PER_LEVEL_HIGH  (VOL_PX_PER_LEVEL * 3)
/* 滑动调音量的"低段上限"（受限 24 档 / 解锁 15 档，见 vol_slide_max_level），
   同时也是"本次手势进入高段"的阈值：
     - 按下时音量 <  该值 → 低段：默认灵敏度，本次只能在 0..该值 内调；
     - 按下时音量 >= 该值 → 高段：1/3 灵敏度，本次可调 0..AUDIO_VOL_LEVEL_MAX。
   想让音量越过该值，必须"先滑到该值 → 抬手 → 再按下"，避免一次手势误推爆音。 */
#define VOL_SLIDE_MAX_LEVEL  24

/* iOS 控制中心风格竖条配色 */
#define TRACK_BG_COLOR     lv_color_hex(0x3A3A3C)   /* 深灰圆角容器（圆形按钮同色） */
#define TRACK_FILL_COLOR   lv_color_hex(0xCFCFCF)   /* 填充条浅灰 */
#define TRACK_ICON_BRIGHT  lv_color_hex(0xFF9500)   /* 亮度图标橙色 */
#define TRACK_ICON_VOL     lv_color_hex(0x007AFF)   /* 喇叭图标蓝色 */

/* 按下高亮色（与设置页九宫格一致） */
#define NOTIF_PRESS_COLOR  lv_color_hex(0xFFC000)

/* 音量图标固定用"中音量"：界面只看数字档位（与顶部状态栏一致） */
#define NOTIF_VOL_ICON     LV_SYMBOL_VOLUME_MID

/* 顶部左侧内容距屏幕左边缘的边距（px） */
#define HEADER_LEFT_PAD_X     30

static lv_obj_t *notif_bar = NULL;

/* 调用方个性化配置（拷贝一份：调用方可能传栈上结构体）。
   默认（cfg==NULL）= 播放器行为：音量走配置槽位/蓝牙设备记忆，蓝牙与设置按钮可用。
   更多功能页传 dac_mode=true + volume_* 回调（见 ui/notification_panel.h）。 */
static notif_cfg_t s_cfg;

/* 当前音量档位：有 volume_get 回调时以它为准（更多功能页 = DAC 档位） */
static uint8_t notif_volume_level(void)
{
    return (s_cfg.volume_get != NULL) ? s_cfg.volume_get()
                                      : audio_get_volume_level();
}

/* 顶部状态信息区（左=时间（调音量时临时改显音量）/ 右=电量，与主状态栏数据同步） */
static lv_obj_t *header_left_label = NULL;
static lv_obj_t *header_batt_label = NULL;
static lv_obj_t *header_date_label = NULL;
static lv_obj_t *settings_btn = NULL;

/* 顶部左侧 label 同样归 ui/clock_display 管理（与主状态栏共用一份时间文本和
   "临时状态"机制），这里只负责识别"音量变了"并把文本交过去 */
static uint8_t s_header_last_volume = 0;        /* 上次已知音量（识别"音量变了"） */

/* 亮度竖条 + 百分比文字 */
static lv_obj_t *bright_fill = NULL;
static lv_obj_t *bright_pct_label = NULL;

/* 音量竖条 + 百分比文字 */
static lv_obj_t *vol_fill = NULL;
static lv_obj_t *vol_pct_label = NULL;

/* 左下方媒体卡 */
static lv_obj_t *s_media_cover = NULL;
static lv_obj_t *s_media_title = NULL;
static lv_obj_t *s_media_artist = NULL;
static lv_obj_t *s_media_bits = NULL;
static lv_obj_t *s_media_rate = NULL;

/* 蓝牙卡片（取代原来的圆形开关按钮；2026-12-15 按截图改版）。
   点击 = 开/关蓝牙；长按 = 弹出蓝牙快速面板（设备列表 + 设置入口，
   见 ui/bt_quick_panel.c）。
   颜色指示状态：关=深灰、开未连=蓝、已连接=黄（黑图标）。 */
static lv_obj_t *s_bt_card = NULL;
static lv_obj_t *s_bt_icon_bg = NULL;
static lv_obj_t *s_bt_btn_lbl = NULL;
static lv_obj_t *s_bt_status_label = NULL;
static int s_bt_btn_state = -1;      /* 0=关 1=开未连 2=已连接（上次刷新值） */
static bool s_bt_long_pressed = false;

/* 面板拖拽状态 */
static bool dragging = false;
static int32_t drag_press_y = 0;
static int32_t drag_panel_start_y = 0;
static int32_t v_t[VEL_SAMPLES];
static int32_t v_y[VEL_SAMPLES];
static uint8_t v_idx = 0;
static uint8_t v_cnt = 0;

/* 亮度滑动状态（起点值 + 起点 y + dy 下限）。
   dy 触下限钳制时起点锚点跟随手指漂移（见 bright_slide_event_cb），
   保证滑到下限后往回滑立即响应 */
static bool bright_dragging = false;
static int32_t bright_drag_start_y = 0;   /* 起点锚点（dy 钳制时会漂移） */
static int32_t bright_start_val = 0;      /* 按下时的亮度（整个按压期间不变） */
static int32_t bright_dy_min = 0;         /* dy 下限：亮度降到 BRIGHT_SLIDE_MIN 所需位移 */

/* 音量滑动状态（起点档位 + 起点 y，PRESSING 中按位移换算新档位）。
   ⚠ 本次手势可用到的上限与灵敏度在 PRESSED 时按"按下瞬间的音量"锁定，
   整个按压期间不变（见 vol_slide_event_cb）。 */
static bool vol_dragging = false;
static int32_t vol_drag_start_y = 0;
static int32_t vol_start_level = 0;
static int32_t vol_px_per_level = VOL_PX_PER_LEVEL;   /* 本次灵敏度（px/档） */
static int32_t vol_ceil_level = VOL_SLIDE_MAX_LEVEL;  /* 本次可上调到的上限 */
static bool vol_high_segment = false;                 /* 本次是否高段（1/3 灵敏度） */

/* ------------------------------------------------------------------ */
/* 面板拖拽（下拉/上拉展开收起，纯 LVGL 事件驱动）                       */
/* ------------------------------------------------------------------ */

/* 下拉通知栏位置动画回调 */
static void notif_anim_cb(void *var, int32_t value)
{
    lv_obj_set_y((lv_obj_t *)var, value);
}

/* 通知栏动画到指定位置 */
static void notif_animate_to(int32_t target)
{
    int32_t cur = lv_obj_get_y(notif_bar);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, notif_bar);
    lv_anim_set_exec_cb(&a, notif_anim_cb);
    lv_anim_set_values(&a, cur, target);
    lv_anim_set_time(&a, 200);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

/* 通知栏/状态栏触摸事件回调：由 LVGL 输入设备事件驱动（复用 indev 触摸数据，无额外轮询）。
   - PRESSED：在顶部触发区（状态栏）或底部把手区按下时开始拖拽；
   - PRESSING：面板跟随手指，并记录速度样本；
   - RELEASED：按速度矢量决定展开/收起。
   滑块等可点击子控件会自行消费事件（不冒泡），不会触发面板拖拽。 */
static void notif_panel_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_event_get_indev(e);
    if (indev == NULL) return;

    lv_point_t point;
    lv_indev_get_point(indev, &point);
    uint16_t ty = point.y;

    switch (code) {
    case LV_EVENT_PRESSED: {
        bool in_top_grab    = (ty < NOTIF_TRIGGER_H);
        bool in_bottom_grab = (ty >= EXAMPLE_LCD_V_RES - GRAB_BAR_H);
        if (!dragging && (in_top_grab || in_bottom_grab)) {
            dragging = true;
            drag_press_y = ty;
            drag_panel_start_y = lv_obj_get_y(notif_bar);
            v_idx = 0;
            v_cnt = 0;
            lv_anim_del(notif_bar, notif_anim_cb);  /* 停止进行中的动画，避免抢占 */
        }
        break;
    }
    case LV_EVENT_PRESSING: {
        if (!dragging) break;
        int32_t new_y = drag_panel_start_y + (int32_t)(ty - drag_press_y);
        if (new_y > PANEL_OPEN_Y) new_y = PANEL_OPEN_Y;
        if (new_y < PANEL_CLOSED_Y) new_y = PANEL_CLOSED_Y;
        lv_obj_set_y(notif_bar, new_y);

        v_t[v_idx] = lv_tick_get();
        v_y[v_idx] = ty;
        v_idx = (v_idx + 1) % VEL_SAMPLES;
        if (v_cnt < VEL_SAMPLES) v_cnt++;
        break;
    }
    case LV_EVENT_RELEASED: {
        if (!dragging) break;
        dragging = false;

        int32_t vel = 0;
        if (v_cnt >= 2) {
            uint8_t last = (v_idx - 1 + VEL_SAMPLES) % VEL_SAMPLES;
            uint8_t span = (v_cnt > VEL_SAMPLES) ? VEL_SAMPLES : v_cnt;
            uint8_t old  = (v_idx + VEL_SAMPLES - span) % VEL_SAMPLES;
            int32_t dt   = v_t[last] - v_t[old];
            if (dt > 0) {
                vel = (v_y[last] - v_y[old]) * 1000 / dt;   /* px/s，正值=向下 */
            }
        }

        int32_t cur_y = lv_obj_get_y(notif_bar);
        bool open;
        if (vel > VEL_THRESH)        open = true;                    /* 快速下滑 -> 展开 */
        else if (vel < -VEL_THRESH)  open = false;                   /* 快速上滑 -> 收起 */
        else                         open = (cur_y > PANEL_CLOSED_Y + NOTIF_BAR_HEIGHT / 2); /* 超过一半 -> 展开 */

        notif_animate_to(open ? PANEL_OPEN_Y : PANEL_CLOSED_Y);
        break;
    }
    default:
        break;
    }
}

/* 给对象挂载通知栏拖拽事件（状态栏、通知栏共用） */
static void notif_attach_events(lv_obj_t *obj)
{
    lv_obj_add_event_cb(obj, notif_panel_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(obj, notif_panel_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(obj, notif_panel_event_cb, LV_EVENT_RELEASED, NULL);
}

/* ------------------------------------------------------------------ */
/* 亮度 / 音量应用                                                     */
/* ------------------------------------------------------------------ */

/* 前向声明：拖动时要"立即"刷新本面板的竖条/文字（定义在下方显示刷新一节） */
static void notif_refresh_volume_ui(uint8_t vol);
static void notif_refresh_brightness_ui(uint8_t brightness);
static void notif_show_volume_temp(uint8_t vol);
static void notif_refresh_date_ui(void);
static void notif_refresh_media_ui(void);
static void notif_cover_changed_cb(void *ctx);

/* label 文本没变时不调用 lv_label_set_text，避免每秒无谓重绘 */
static void notif_label_set_text(lv_obj_t *lbl, const char *text)
{
    if (lbl == NULL || text == NULL) {
        return;
    }
    const char *cur = lv_label_get_text(lbl);
    if (cur == NULL || strcmp(cur, text) != 0) {
        lv_label_set_text(lbl, text);
    }
}

/* 应用亮度：只改内存（不写 NVS），再写硬件。
   ⚠ 事件回调运行在 LVGL 任务上下文（已持锁），display_set_brightness 安全。
   ⚠⚠ 拖动中**绝不落盘**：一次拖动会有上百次值变化，而每次 nvs_commit 都要
   写一整页 flash（4KB）并把两颗核停住 5~20ms，会直接吃光 LVGL 的 33ms 帧
   预算 → 用户可见的剧烈卡顿（见 ideas_and_exps/NVS_WRITE_BUDGET.md）。
   落盘推迟到松手（notif_apply_pending_flush）或静默 500ms（ui/app.c 定时器）。 */
static void notif_apply_brightness(uint8_t brightness)
{
    if (brightness < BRIGHT_SLIDE_MIN) {
        brightness = BRIGHT_SLIDE_MIN;
    }
    if (brightness == config_store_get_brightness()) {
        return;
    }
    config_store_set_brightness_deferred(brightness);
    display_set_brightness(brightness);
    /* ⚠ 必须在这里**立即**刷新本面板的竖条填充：config_store 的变更通知是
       延迟派发的（100ms lv_timer），只靠它的话拖动时竖条只能以 10Hz 一格一格
       跳 —— 手指在 30Hz 移动、条在 10Hz 更新，观感就是"一顿一顿"（v0.9 时代
       set_xxx 同步回调所以没这个问题，v1.0.0.0 引入延迟派发后出现）。
       本函数运行在 LVGL 事件回调里（已持锁），直接改自己的控件是安全的；
       延迟派发那一路稍后仍会跑一次（值没变 → 不产生重绘，幂等）。 */
    notif_refresh_brightness_ui(brightness);
}

/* 应用音量：先写硬件（config_store 变更回调会读 audio 值，顺序不能反），
   再改内存（不写 NVS）。
   睡眠定时音量渐降期间手动调节 → 用户接管，静默取消渐降（保持新音量不再
   自动降低）。档位未变时直接跳过（滑动未跨格时避免频繁写 I2C）。
   ⚠ 落盘策略同亮度：拖动中不写 flash，松手/静默后由 flush 统一写一次。
   ⚠ 更多功能页（dac_mode）走 volume_set 回调：音量直接作用于 DAC 当前档位，
     是否同步给蓝牙对端（AVRCP 绝对音量）也由该回调决定。 */
static void notif_apply_volume(uint8_t level)
{
    if (level == notif_volume_level()) {
        return;
    }
    if (s_cfg.volume_set != NULL) {
        s_cfg.volume_set(level);
    } else {
        sleep_timer_fade_cancel();
        audio_set_volume_level(level);          /* 先写硬件（回调读到的即新值） */
        if (audio_bt_profile_active()) {
            /* 蓝牙设备配置优先：记到该设备，不污染配置槽位 */
            bt_service_note_volume(level);
        } else {
            config_store_set_volume_deferred(level);/* 后改内存 + 通知（持锁安全） */
        }
    }
    /* ⚠ 同亮度：立即刷新本面板音量竖条，别等 100ms 的延迟派发，否则拖动
       音量竖条也是 10Hz 的"一格一格"（见 notif_apply_brightness 的说明）。
       同时让顶部左侧临时显示音量数值（约 3 秒后回到时间）。 */
    notif_show_volume_temp(level);
    /* ⚠ 音量调节不触发睡眠定时清醒感知加时（只有切歌/播放控制/点歌等
       算"用户动作"，见 sleep_timer_note_activity 注释） */
}

/* 松手时把拖动期间累积的亮度/音量一次落盘（force：不等 500ms 静默）。
   写 flash 的 5~20ms 落在"手指刚抬起"这一刻，是用户可感知最小的位置。
   ⚠ 亮度与（播放器的）音量都在 config_store 里，一次 flush_pending 结算；
   更多功能页的 DAC 音量由 volume_flush 回调写它自己的 NVS 键。 */
static void notif_apply_pending_flush(void)
{
    config_store_flush_pending(true);
    if (s_cfg.volume_flush != NULL) {
        s_cfg.volume_flush();
    }
}

/* ------------------------------------------------------------------ */
/* 显示刷新                                                             */
/* ------------------------------------------------------------------ */

/* 百分比文字位于滑块内部顶端：填充条盖到文字所在区域时改为黑字，
   未被填充时保持白字，保证浅灰填充与深灰轨道上都能看清。 */
static void notif_update_pct_color(lv_obj_t *lbl, int32_t fill_h)
{
    if (lbl == NULL) {
        return;
    }
    lv_obj_set_style_text_color(lbl,
                                (fill_h >= TRACK_H - 38) ? lv_color_black() : lv_color_white(),
                                0);
}

/* 刷新音量竖条填充高度 + 滑块内的百分比数字。
   顶部左侧的音量数值不在这里写：它走 ui/clock_display 的"临时状态"机制 */
static void notif_refresh_volume_ui(uint8_t vol)
{
    int32_t h = TRACK_H * vol / AUDIO_VOL_LEVEL_MAX;
    if (vol_fill != NULL) {
        lv_obj_set_height(vol_fill, h);
    }
    if (vol_pct_label != NULL) {
        unsigned pct = ((unsigned)vol * 100u + (AUDIO_VOL_LEVEL_MAX / 2)) / AUDIO_VOL_LEVEL_MAX;
        char buf[8];
        snprintf(buf, sizeof(buf), "%u%%", pct);
        notif_label_set_text(vol_pct_label, buf);
    }
    notif_update_pct_color(vol_pct_label, h);
}

/* 音量变化时只刷新本面板的音量竖条与百分比，
   不再在左上角时间处临时显示音量（2026-12-15 按用户要求去掉）。 */
static void notif_show_volume_temp(uint8_t vol)
{
    s_header_last_volume = vol;
    notif_refresh_volume_ui(vol);
}

/* 刷新亮度显示：亮度条填充条高度 + 滑块内的百分比数字 */
static void notif_refresh_brightness_ui(uint8_t brightness)
{
    int32_t h = TRACK_H * brightness / 255;
    if (bright_fill != NULL) {
        lv_obj_set_height(bright_fill, h);
    }
    if (bright_pct_label != NULL) {
        unsigned pct = ((unsigned)brightness * 100u + 127u) / 255u;
        char buf[8];
        snprintf(buf, sizeof(buf), "%u%%", pct);
        notif_label_set_text(bright_pct_label, buf);
    }
    notif_update_pct_color(bright_pct_label, h);
}

/* 配置变更回调：其它入口（按键调音量、设置页改亮度/时间制式等）修改配置后，
   同步本面板亮度/音量竖条；音量变化时顶部左侧临时改显音量 */
static void notif_config_changed_cb(void *ctx)
{
    (void)ctx;
    /* 音量数据源 = 当前音量档位（播放器：audio 当前档；更多功能：DAC 档位） */
    uint8_t vol = notif_volume_level();
    if (vol != s_header_last_volume) {
        notif_show_volume_temp(vol);
    }
    notif_refresh_brightness_ui(config_store_get_brightness());
}

/* 刷新右侧电池百分比（与主状态栏同一套图标/配色规则）。
   ⚠ 会做 I²C 读取，由 5 秒 timer 驱动，不在每帧路径调用。 */
static void notif_refresh_battery_ui(void)
{
    if (header_batt_label == NULL) {
        return;
    }
    char buf[24];
    lv_color_t color = lv_color_white();
    battery_indicator_text(buf, sizeof(buf), &color);
    const char *cur = lv_label_get_text(header_batt_label);
    if (cur == NULL || strcmp(cur, buf) != 0) {
        lv_label_set_text(header_batt_label, buf);
    }
    lv_obj_set_style_text_color(header_batt_label, color, 0);
}

/* 顶部左侧第二行日期（"12月15日 周二"）。RTC 读失败时显示占位符。
   每 5 秒随电池一起刷新，跨天时最多延迟 5 秒。 */
static void notif_refresh_date_ui(void)
{
    if (header_date_label == NULL) {
        return;
    }
    static const char *const weekday_names[7] = {
        "周日", "周一", "周二", "周三", "周四", "周五", "周六"
    };
    char buf[32];
    rtc_time_t t;
    if (rtc_get_time(&t) == ESP_OK) {
        uint8_t wd = (t.weekday <= 6u) ? t.weekday : 0u;
        snprintf(buf, sizeof(buf), "%u月%u日 %s",
                 (unsigned)t.month, (unsigned)t.day, weekday_names[wd]);
    } else {
        snprintf(buf, sizeof(buf), "--月--日");
    }
    notif_label_set_text(header_date_label, buf);
}

/* 左下方媒体卡：当前歌曲封面/歌名 + 位深数值 + 采样率数值（不显示文字标签）。
   封面变化由 now_playing_set_cover_cb 回调实时推送；文字每秒随蓝牙状态
   timer 刷新（文字没变时不重绘）。dac_mode（更多功能页）里播放器未初始化，
   只显示占位文字，不去读 player_controller / mp3_player。 */
static void notif_refresh_media_ui(void)
{
    if (s_media_title == NULL) {
        return;
    }
    if (s_cfg.dac_mode) {
        notif_label_set_text(s_media_title, "未播放");
        notif_label_set_text(s_media_artist, "");
        notif_label_set_text(s_media_bits, "--");
        notif_label_set_text(s_media_rate, "--");
        return;
    }

    player_controller_status_t st;
    player_controller_get_status(&st);
    const char *title = "未播放";
    const char *artist = "";
    char title_buf[sizeof(st.song_name)];
    if (st.has_song) {
        playlist_song_display_name(st.title[0] ? st.title : st.song_name,
                                   title_buf, sizeof(title_buf));
        title = title_buf;
        /* 副标题没有 .npd 元数据时 player_controller 会回退成目录名；
           控制中心里不显示目录名，检测到与 dir_name 相同就留空 */
        artist = (st.subtitle[0] != '\0' && strcmp(st.subtitle, st.dir_name) != 0)
                 ? st.subtitle : "";
    }
    notif_label_set_text(s_media_title, title);
    notif_label_set_text(s_media_artist, artist);

    char buf[40];
    uint32_t bits = mp3_player_get_bits_per_sample();
    if (bits != 0u) {
        snprintf(buf, sizeof(buf), "%u bit", (unsigned)bits);
    } else {
        snprintf(buf, sizeof(buf), "--");
    }
    notif_label_set_text(s_media_bits, buf);

    uint32_t sr = mp3_player_get_sample_rate();
    if (sr != 0u) {
        snprintf(buf, sizeof(buf), "%.1f kHz", (double)sr / 1000.0);
    } else {
        snprintf(buf, sizeof(buf), "--");
    }
    notif_label_set_text(s_media_rate, buf);
}

/* 正在播放页封面任务在持 LVGL 锁时调用（回调内禁止再加锁） */
static void notif_cover_changed_cb(void *ctx)
{
    (void)ctx;
    if (s_media_cover == NULL) {
        return;
    }
    const lv_image_dsc_t *dsc = now_playing_get_cover_dsc();
    if (dsc != NULL) {
        lv_image_set_src(s_media_cover, dsc);
    }
}

/* 电池百分比周期刷新（5 秒）：下拉面板收起时也在跑，但 I²C 开销可忽略；
    只为保证展开瞬间显示的是最新值。 */
static void notif_battery_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    notif_refresh_battery_ui();
    notif_refresh_date_ui();
}

/* 顶部时钟不在这里刷新：时间文本由 ui/clock_display 的 1 秒定时器统一写，
   本面板只把 header_left_label 挂上去（见 header_create） */

/* S31：顶部状态区左=当前时间（调音量时临时改显音量）、右=电量
   （AXP2101 电量计 + 电压兜底）。 */

/* ------------------------------------------------------------------ */
/* 竖条滑动交互（亮度 / 音量，iOS 控制中心风格）                        */
/* ------------------------------------------------------------------ */

/* 左列第二个按钮（设置）：收起通知栏后打开全屏设置菜单（lv_menu）。
   点击设置按钮时通知栏保持展开状态，由菜单覆盖其上（菜单创建晚于
   通知栏，位于更上层），视觉上直接"进入设置"。
   ⚠ 更多功能页（dac_mode）没有设置菜单：那个按钮在 content_create 里
     已经清掉 CLICKABLE（点了完全无反应，连事件都不会派发）。 */
static void settings_btn_cb(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "open settings menu");
    notif_animate_to(PANEL_CLOSED_Y);   /* 收起通知栏（菜单覆盖其上） */
    settings_menu_show();
}

/* 刷新睡眠定时开关按钮配色：开启 = 黄色高亮底 + 黑字（醒目"激活"），
   关闭 = 深灰底 + 白字（与其它圆形按钮一致）。 */
/* 蓝牙开关按钮：0=关闭、1=开启未连接、2=已连接（颜色区分）。
   ⚠ 更多功能页（dac_mode）里蓝牙是 Sink 角色、没有 Source 开关：恒为 0
     （深灰=禁用视觉），点击只弹 Toast。 */
static int notif_bt_btn_state_now(void)
{
    if (s_cfg.dac_mode) {
        return 0;
    }
    if (!bt_service_is_enabled()) {
        return 0;
    }
    return bt_service_is_connected() ? 2 : 1;
}

static void notif_refresh_bt_btn(void)
{
    if (s_bt_icon_bg == NULL || s_bt_btn_lbl == NULL) {
        return;
    }
    switch (notif_bt_btn_state_now()) {
    case 0:
        lv_obj_set_style_bg_color(s_bt_icon_bg, TRACK_BG_COLOR, 0);
        lv_obj_set_style_text_color(s_bt_btn_lbl, lv_color_white(), 0);
        notif_label_set_text(s_bt_status_label, "已关闭");
        break;
    case 1:
        lv_obj_set_style_bg_color(s_bt_icon_bg, lv_color_hex(0x007AFF), 0);
        lv_obj_set_style_text_color(s_bt_btn_lbl, lv_color_white(), 0);
        notif_label_set_text(s_bt_status_label, "已开启");
        break;
    default:
        lv_obj_set_style_bg_color(s_bt_icon_bg, NOTIF_PRESS_COLOR, 0);
        lv_obj_set_style_text_color(s_bt_btn_lbl, lv_color_black(), 0);
        notif_label_set_text(s_bt_status_label, "已连接");
        break;
    }
}

/* 蓝牙按钮：点击开/关蓝牙；长按弹出设备列表快速连接。
   长按后松开 LVGL 仍会发送 CLICKED，用 s_bt_long_pressed 忽略。
   ⚠ 更多功能页（dac_mode）：这里是蓝牙「接收」（A2DP Sink）角色，
     **没有** Source 开关可切 —— 按钮在 content_create 里已清掉 CLICKABLE，
     点了完全无反应（无 Toast、无按下高亮）。 */
static void bt_btn_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_PRESSED) {
        s_bt_long_pressed = false;
        return;
    }
    if (code == LV_EVENT_LONG_PRESSED) {
        s_bt_long_pressed = true;
        notif_animate_to(PANEL_CLOSED_Y);
        if (!bt_service_is_enabled()) {
            ui_toast_show("蓝牙已关闭，请先在设置中开启");
            return;
        }
        ESP_LOGI(TAG, "long press BT button: open quick panel");
        bt_quick_panel_show();
        return;
    }
    if (code == LV_EVENT_CLICKED) {
        if (s_bt_long_pressed) {
            s_bt_long_pressed = false;
            return;
        }
        bool on = !bt_service_is_enabled();
        bt_service_set_enabled(on);
        ui_toast_show(on ? "蓝牙已开启" : "蓝牙已关闭");
        notif_refresh_bt_btn();
        ESP_LOGI(TAG, "BT switch -> %s (control center)", on ? "on" : "off");
    }
}

static void bt_btn_status_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    int st = notif_bt_btn_state_now();
    if (st != s_bt_btn_state) {
        s_bt_btn_state = st;
        notif_refresh_bt_btn();
    }
    notif_refresh_media_ui();
    uint8_t vol = notif_volume_level();
    if (vol != s_header_last_volume) {
        notif_show_volume_temp(vol);
    }
}

/* 亮度竖条滑动：上滑变亮、下滑变暗，每滑动 5px 调整 1%（0~255 无上限限制，
   可直接滑到最大；下限钳制到 BRIGHT_SLIDE_MIN，防止屏幕完全看不清）。
   ⚠ 逻辑说明：
     - 按下时按当前亮度预算 dy 的下限 dy_min（降到 BRIGHT_SLIDE_MIN 所需
       位移，负值）。⚠ 计算必须全用 (int32_t) 强转：CONFIG_STORE_BRIGHTNESS_MIN
       定义为 16u（无符号），与有符号 start_val 混算会被整型提升转成无符号，
       产生巨大正数导致 dy_min 错乱、滑动时 val 溢出（曾出现"按下即拉最低 /
       上滑时 16↔255 闪烁"）；强转后为有符号运算，dy_min 正确。
     - 下滑时 dy 触及 dy_min → 钳住 dy，并把起点锚点 bright_drag_start_y
       跟随手指下移（保持 dy 恰在下限），亮度停在下限；此时往回（上）滑
       dy 立即脱离钳制、亮度马上响应，不会出现"要滑回一截才有效果"的粘滞感。
     - 上滑方向不做钳制：dy 最大 = 按下 y ≤ 屏幕高（460px），dy*255/500
       ≤ 234，val = start_val + dy*255/500 在 int32 内不会溢出，由
       val > 255 → 255 兜底。 */
static void bright_slide_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_event_get_indev(e);
    if (indev == NULL) return;

    lv_point_t point;
    lv_indev_get_point(indev, &point);

    switch (code) {
    case LV_EVENT_PRESSED:
        bright_dragging = true;
        bright_drag_start_y = point.y;
        bright_start_val = (int32_t)config_store_get_brightness();
        /* 按当前亮度预算 dy 下限（降到 BRIGHT_SLIDE_MIN 所需位移，负值）。
           ⚠ 全用 (int32_t) 强转：CONFIG_STORE_BRIGHTNESS_MIN 为 16u（无符号），
           与有符号 start_val 混算会被整型提升为无符号，dy_min 错乱曾引发
           val 溢出/闪烁（见函数头注释） */
        bright_dy_min = (int32_t)(((int32_t)BRIGHT_SLIDE_MIN - (int32_t)bright_start_val) * (int32_t)5 * (int32_t)100 / (int32_t)255);

        break;
    case LV_EVENT_PRESSING:
        if (!bright_dragging) break;
        {
            /* 上滑（y 减小）dy > 0 → 变亮 */
            int32_t dy = bright_drag_start_y - (int32_t)point.y;
            if (dy < bright_dy_min) {
                /* 滑到亮度下限：钳住 dy，锚点跟随手指下移，亮度停在下限 */
                dy = bright_dy_min;
                bright_drag_start_y = (int32_t)point.y + bright_dy_min;
            } 

            int32_t val = bright_start_val + dy * 255 / (BRIGHT_PX_PER_PCT * 100);
            if (val < BRIGHT_SLIDE_MIN) val = BRIGHT_SLIDE_MIN;
            if (val > 255) val = 255;
            notif_apply_brightness((uint8_t)val);
        }
        break;
    case LV_EVENT_RELEASED:
        bright_dragging = false;
        /* 松手：把拖动期间累积的亮度（以及同一次手势里调过的音量）一次落盘 */
        notif_apply_pending_flush();
        break;
    default:
        break;
    }
}

/* 低段滑动上限：受限模式 24；解除音量限制时 15。
   15 + 9 = 24：解锁档位的 15 档正好是受限模式的 24 档，物理响度相同，
   滑条仍停在同一条安全线上。该值同时是"高段阈值"（见 VOL_SLIDE_MAX_LEVEL
   的注释），每次按下时读一次开关并把结果锁定到本次手势。 */
static int32_t vol_slide_max_level(void)
{
    return config_store_get_volume_unlock()
               ? (int32_t)(VOL_SLIDE_MAX_LEVEL - AUDIO_VOL_UNLOCK_OFFSET)
               : (int32_t)VOL_SLIDE_MAX_LEVEL;
}

/* 音量竖条滑动：上滑增音量、下滑减音量。
   灵敏度与可调范围由**按下瞬间的音量**决定（整个按压期间锁定）：
     - 按下音量 < 上限（受限 24 / 解锁 15）：默认灵敏度（20px/档），
       范围 0..上限；上滑到上限即停住，不会越界；
     - 按下音量 >= 上限：1/3 灵敏度（60px/档），范围 0..AUDIO_VOL_LEVEL_MAX，
       可继续上调到 30 档。
   因此"触控调到更大音量"要分两次按压：先滑到上限 → 抬手 → 再按下继续上调
   （抬起时档位已停在上限，第二次按下的起点就 >= 阈值，自动进入高段）。 */
static void vol_slide_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_event_get_indev(e);
    if (indev == NULL) return;

    lv_point_t point;
    lv_indev_get_point(indev, &point);

    switch (code) {
    case LV_EVENT_PRESSED: {
        vol_dragging = true;
        vol_drag_start_y = point.y;
        vol_start_level = (int32_t)notif_volume_level();

        /* 按按下瞬间的档位选择本次手势的档位段：低于上限 = 低段（默认灵敏度，
           范围 0..上限）；已达到/超过上限 = 高段（1/3 灵敏度，范围 0..30）。 */
        const int32_t cap_level = vol_slide_max_level();
        vol_high_segment = (vol_start_level >= cap_level);
        vol_px_per_level = vol_high_segment ? VOL_PX_PER_LEVEL_HIGH
                                            : VOL_PX_PER_LEVEL;
        vol_ceil_level = vol_high_segment ? (int32_t)AUDIO_VOL_LEVEL_MAX
                                          : cap_level;
        break;
    }
    case LV_EVENT_PRESSING:
        if (!vol_dragging) break;
        {
            /* 上滑（y 减小）dy > 0 → 档位增加；每 vol_px_per_level px 一档 */
            int32_t dy = vol_drag_start_y - (int32_t)point.y;
            int32_t level = vol_start_level + dy / vol_px_per_level;
            if (level < 0) level = 0;
            if (level > vol_ceil_level) level = vol_ceil_level;
            if (level > AUDIO_VOL_LEVEL_MAX) level = AUDIO_VOL_LEVEL_MAX;
            notif_apply_volume((uint8_t)level);
        }
        break;
    case LV_EVENT_RELEASED:
        vol_dragging = false;
        /* 松手：把拖动期间累积的音量一次落盘（槽位 blob 写一次，而不是每档一次） */
        notif_apply_pending_flush();
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 控件构建                                                             */
/* ------------------------------------------------------------------ */

/* 事件穿透（v8 → v9 变更）：这些容器/把手只是视觉与布局载体，不参与命中测试。
   v8 时代是 "clear_flag(CLICKABLE) + LV_EVENT_HIT_TEST 回调把 res 置 false"
   双保险；LVGL 9 的 `lv_hit_test_info_t` 成了不透明类型（私有头
   lv_obj_event_private.h），且 lv_obj_hit_test() 在没有 LV_OBJ_FLAG_CLICKABLE
   时直接返回 false、根本不派发 HIT_TEST 事件（见 lv_obj_pos.c），
   故回调删除，各对象处的 clear_flag(CLICKABLE) 即为完整实现。 */

/* 取 UTF-8 字符串的首个码位（图标都是 3 字节 PUA 字形，这里也兼容 1~4 字节）。
   用途：查图标字形的 glyph_dsc，按行盒余量算图标的垂直位置（见 vertical_bar_create）。 */
static uint32_t utf8_first_cp(const char *s)
{
    const uint8_t *p = (const uint8_t *)s;
    if (p[0] < 0x80) {
        return p[0];
    }
    if ((p[0] & 0xE0) == 0xC0) {
        return ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
    }
    if ((p[0] & 0xF0) == 0xE0) {
        return ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) |
               (p[2] & 0x3F);
    }
    return ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
           ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
}

/* 创建 iOS 控制中心风格的竖条：深灰圆角容器，内部为浅灰填充条（左/右/底
   三边紧贴容器边，从底部向上生长）与底部彩色图标（叠在填充条上方）。
   容器开启圆角裁剪（clip_corner）：填充条的小圆角超出容器圆角边界时被裁掉，
   呈现"填充条贴合轨道圆角"的 iOS 效果。
   @param parent     父容器
   @param[out] fill_out  返回填充条句柄（高度=比例，由调用方刷新）
   @param icon       底部图标文字（LV_SYMBOL_* 或 NPF 的 ICON_* PUA 字形）
   @param icon_font  图标字体：LV_SYMBOL_* 用 Montserrat，ICON_* 用 UI_SYSTEM_FONT
   @param icon_color 底部图标颜色
   @param icon_pad_bottom 图标**墨迹**底边到容器底边的距离（内部按 glyph_dsc 自动补偿行盒余量）
   @return 深灰容器句柄（其上挂滑动事件） */
static lv_obj_t *vertical_bar_create(lv_obj_t *parent, lv_obj_t **fill_out,
                                     const char *icon, const lv_font_t *icon_font,
                                     lv_color_t icon_color, int32_t icon_pad_bottom)
{
    lv_obj_t *track = lv_obj_create(parent);
    lv_obj_set_size(track, TRACK_W, TRACK_H);
    lv_obj_set_style_bg_color(track, TRACK_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(track, TRACK_RADIUS, 0);
    lv_obj_set_style_border_width(track, 0, 0);
    lv_obj_set_style_pad_all(track, 0, 0);
    lv_obj_clear_flag(track, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(track, LV_SCROLLBAR_MODE_OFF);
    /* 子对象超出容器圆角边界部分被裁剪（填充条上下边缘贴合轨道圆角） */
    lv_obj_set_style_clip_corner(track, true, 0);

    /* 浅灰填充条：先创建（在下层），左/右/底三边紧贴容器，高度由调用方设置，
       小圆角，超出容器圆角的部分被 clip_corner 裁掉 */
    lv_obj_t *fill = lv_obj_create(track);
    lv_obj_set_width(fill, TRACK_W);          /* 左右贴容器边 */
    lv_obj_set_height(fill, 0);
    lv_obj_align(fill, LV_ALIGN_BOTTOM_MID, 0, 0);  /* 底边贴容器边 */
    lv_obj_set_style_bg_color(fill, TRACK_FILL_COLOR, 0);
    lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(fill, TRACK_FILL_RADIUS, 0);
    lv_obj_set_style_border_width(fill, 0, 0);
    lv_obj_clear_flag(fill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(fill, LV_SCROLLBAR_MODE_OFF);

    /* 底部彩色图标（后创建叠加在填充条上方，容器内底部居中）。
       字体由调用方给：LV_SYMBOL_* 用 Montserrat，自绘图标（ICON_*）必须用
       UI_SYSTEM_FONT（字形在 NPF 的 PUA 段）。
       垂直位置按**墨迹**底边对齐：标签盒底边到墨迹底边还有 (base_line + ofs_y)
       的余量（24px 图标是 5px、28px 是 2px、Montserrat 的 28px 图标是 4px），
       不补偿的话不同字体/不同图标尺寸会高低不一。 */
    lv_obj_t *icon_lbl = lv_label_create(track);
    lv_label_set_text(icon_lbl, icon);
    lv_obj_set_style_text_font(icon_lbl, icon_font, 0);
    lv_obj_set_style_text_color(icon_lbl, icon_color, 0);
    int32_t pad = icon_pad_bottom;
    lv_font_glyph_dsc_t gd;
    if (lv_font_get_glyph_dsc(icon_font, &gd, utf8_first_cp(icon), 0)) {
        pad -= icon_font->base_line + gd.ofs_y;
    }
    lv_obj_align(icon_lbl, LV_ALIGN_BOTTOM_MID, 0, -pad);

    if (fill_out != NULL) {
        *fill_out = fill;
    }
    return track;
}

/* 滑块内百分比标签：作为 track 的子对象创建（晚于填充条和图标，保证在最上层），
   位于滑块内部顶端居中；不拦截点击，拖动事件仍落到轨道上。 */
static lv_obj_t *track_pct_create(lv_obj_t *track)
{
    lv_obj_t *lbl = lv_label_create(track);
    lv_label_set_text(lbl, "0%");
    lv_obj_set_style_text_font(lbl, NOTIF_PCT_FONT, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(lbl, TRACK_W);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 8);
    lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    return lbl;
}

/* 圆角卡片容器：统一深灰卡片底色 + 按下高亮（clickable=false 时不参与命中测试，
   触摸穿透到 notif_bar 仍可拖拽面板）。 */
static lv_obj_t *card_create(lv_obj_t *parent, int32_t x, int32_t y,
                             int32_t w, int32_t h, bool clickable)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, w, h);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_style_bg_color(card, CARD_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, CARD_RADIUS, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_set_style_bg_color(card, NOTIF_PRESS_COLOR, LV_STATE_PRESSED);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(card, LV_SCROLLBAR_MODE_OFF);
    if (!clickable) {
        lv_obj_clear_flag(card, LV_OBJ_FLAG_CLICKABLE);
    }
    return card;
}

/* 小标签：默认清掉 CLICKABLE，保证点击穿透到父卡片 */
static lv_obj_t *label_create(lv_obj_t *parent, const char *text,
                              const lv_font_t *font, lv_color_t color,
                              int32_t x, int32_t y)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, color, 0);
    lv_obj_set_pos(lbl, x, y);
    lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    return lbl;
}

/* 顶部信息区：左=大号时间 + 日期，右=大号电量 + 第二行设置按钮（放大图标）。
   时间文本由 ui/clock_display 的 1 秒定时器统一刷新；日期与电量走周期刷新。
   不含主状态栏中央的当前页面名称。整个区域事件穿透，不干扰面板拖拽。 */
static void header_create(void)
{
    lv_obj_t *header = lv_obj_create(notif_bar);
    lv_obj_set_size(header, EXAMPLE_LCD_H_RES, NOTIF_HEADER_H);
    lv_obj_set_pos(header, 0, 0);
    lv_obj_set_style_bg_color(header, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(header, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(header, LV_SCROLLBAR_MODE_OFF);

    /* 左：当前时间（48px；调音量时临时改显音量数值，3 秒后自动切回时间） */
    header_left_label = lv_label_create(header);
    lv_label_set_text(header_left_label, "--:--");
    lv_obj_set_style_text_font(header_left_label, NOTIF_TIME_FONT, 0);
    lv_obj_set_style_text_color(header_left_label, lv_color_white(), 0);
    lv_obj_align(header_left_label, LV_ALIGN_TOP_LEFT, HEADER_LEFT_PAD_X, 8);
    /* 交给时钟显示模块：每秒刷新时间 + 临时状态（音量）约 3 秒回退 */
    clock_display_attach(header_left_label);

    /* 左第二行：日期（用 NPF 全字库，含"周"等小字库没有的汉字） */
    header_date_label = label_create(header, "--月--日", UI_SYSTEM_FONT,
                                     lv_color_hex(0xD0D0D5),
                                     HEADER_LEFT_PAD_X + 2, 60);

    /* 设置按钮（右上角，50×50，图标放大） */
    settings_btn = lv_obj_create(header);
    lv_obj_set_size(settings_btn, 50, 50);
    lv_obj_align(settings_btn, LV_ALIGN_TOP_RIGHT, -20, 8);
    lv_obj_set_style_radius(settings_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(settings_btn, TRACK_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(settings_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(settings_btn, 0, 0);
    lv_obj_set_style_bg_color(settings_btn, NOTIF_PRESS_COLOR, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(settings_btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_clear_flag(settings_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(settings_btn, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *gear = lv_label_create(settings_btn);
    lv_label_set_text(gear, LV_SYMBOL_SETTINGS);
    lv_obj_set_style_text_font(gear, NOTIF_SETTINGS_ICON_FONT, 0);
    lv_obj_set_style_text_color(gear, lv_color_white(), 0);
    lv_obj_center(gear);

    lv_obj_add_event_cb(settings_btn, settings_btn_cb, LV_EVENT_CLICKED, NULL);

    /* 右上：电量数字放在设置按钮左侧并与其垂直居中。
       直接挂在 header 上（不再套 LV_SIZE_CONTENT 的 flex 容器），
       避免电量文本变长时被容器裁剪（此前 3 位数字末尾被切掉）。 */
    header_batt_label = lv_label_create(header);
    lv_label_set_text(header_batt_label, LV_SYMBOL_BATTERY_EMPTY " --%");
    lv_obj_set_style_text_font(header_batt_label, NOTIF_BATT_FONT, 0);
    lv_obj_set_style_text_color(header_batt_label, lv_color_white(), 0);
    lv_obj_clear_flag(header_batt_label, LV_OBJ_FLAG_CLICKABLE);
    /* 固定宽度 + 右对齐：文本从 "--%" 变为 "100%" 时只向左扩展，
       右边缘始终固定在设置按钮左侧（避免文字变长后压到齿轮上）。 */
    lv_obj_set_width(header_batt_label, 170);
    lv_obj_set_style_text_align(header_batt_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align_to(header_batt_label, settings_btn, LV_ALIGN_OUT_LEFT_MID, -16, 0);

    /* 更多功能页没有设置菜单：置灰并清掉 CLICKABLE（点了无反应） */
    if (s_cfg.dac_mode) {
        lv_obj_set_style_opa(settings_btn, LV_OPA_50, 0);
        lv_obj_clear_flag(settings_btn, LV_OBJ_FLAG_CLICKABLE);
    }
}

/* 下部内容（2026-12-15 按截图改版）：
   - 上方横贯全宽的蓝牙卡片：圆形蓝牙图标 + "蓝牙" + 状态文字 + 右箭头；
   - 下方左：媒体卡（封面 + 歌名/艺术家 + 位深数值 + 采样率数值，195×195 正方形）；
    - 右侧：亮度/音量竖条（各 75×271，向上与蓝牙卡片上沿齐平，百分比数字放在滑块内顶端）；
    - 左下媒体卡与蓝牙卡片同宽（240）。 */
static void content_create(void)
{
    const int32_t track_x = TRACK_X0;
    const int32_t track_right_x = track_x + TRACK_W + TRACK_GAP;
    const int32_t track_y = TRACK_GROUP_TOP;

    /* ---- 蓝牙卡片（整卡可点击/长按） ---- */
    s_bt_card = card_create(notif_bar, CONTENT_PAD_X, BT_CARD_TOP,
                            BT_CARD_W, BT_CARD_H, true);
    lv_obj_add_event_cb(s_bt_card, bt_btn_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_bt_card, bt_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_bt_card, bt_btn_cb, LV_EVENT_LONG_PRESSED, NULL);

    s_bt_icon_bg = lv_obj_create(s_bt_card);
    lv_obj_set_size(s_bt_icon_bg, 46, 46);
    lv_obj_set_pos(s_bt_icon_bg, 12, (BT_CARD_H - 46) / 2);
    lv_obj_set_style_radius(s_bt_icon_bg, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_bt_icon_bg, TRACK_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(s_bt_icon_bg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_bt_icon_bg, 0, 0);
    lv_obj_set_style_pad_all(s_bt_icon_bg, 0, 0);
    lv_obj_clear_flag(s_bt_icon_bg, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_bt_btn_lbl = lv_label_create(s_bt_icon_bg);
    lv_label_set_text(s_bt_btn_lbl, ICON_BLUETOOTH);
    lv_obj_set_style_text_font(s_bt_btn_lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(s_bt_btn_lbl, lv_color_white(), 0);
    lv_obj_center(s_bt_btn_lbl);

    /* "蓝牙"两字在小字库里缺失（蓝/牙），必须用 NPF 全字库 */
    label_create(s_bt_card, "蓝牙", UI_SYSTEM_FONT, lv_color_white(), 70, 5);
    /* 状态文字（已关闭/已开启/已连接）用 20px 小字库 */
    s_bt_status_label = label_create(s_bt_card, "已关闭", UI_SMALL_FONT,
                                     lv_color_hex(0xB0B0B5), 70, 36);

    lv_obj_t *chev = lv_label_create(s_bt_card);
    lv_label_set_text(chev, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_font(chev, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(chev, lv_color_hex(0xB0B0B5), 0);
    lv_obj_align(chev, LV_ALIGN_RIGHT_MID, -16, 0);
    lv_obj_clear_flag(chev, LV_OBJ_FLAG_CLICKABLE);

    /* 更多功能页：蓝牙卡片置灰并清掉 CLICKABLE（点了无反应） */
    if (s_cfg.dac_mode) {
        lv_obj_set_style_opa(s_bt_card, LV_OPA_50, 0);
        lv_obj_clear_flag(s_bt_card, LV_OBJ_FLAG_CLICKABLE);
    }

    /* ---- 左下方媒体卡（240×195，与蓝牙卡片同宽）：封面 + 歌名/艺术家 + 位深/采样率 ---- */
    lv_obj_t *media = card_create(notif_bar, CONTENT_PAD_X, BOTTOM_TOP,
                                  MEDIA_CARD_W, BOTTOM_H, false);

    lv_obj_t *cover_wrap = lv_obj_create(media);
    lv_obj_set_size(cover_wrap, 72, 72);
    lv_obj_set_pos(cover_wrap, 10, 10);
    lv_obj_set_style_bg_opa(cover_wrap, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(cover_wrap, 0, 0);
    lv_obj_set_style_pad_all(cover_wrap, 0, 0);
    lv_obj_set_style_radius(cover_wrap, 5, 0);
    lv_obj_set_style_clip_corner(cover_wrap, true, 0);
    lv_obj_clear_flag(cover_wrap, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(cover_wrap, LV_SCROLLBAR_MODE_OFF);

    s_media_cover = lv_image_create(cover_wrap);
    lv_obj_set_size(s_media_cover, 72, 72);
    lv_image_set_inner_align(s_media_cover, LV_IMAGE_ALIGN_COVER);
    lv_obj_center(s_media_cover);
    lv_obj_clear_flag(s_media_cover, LV_OBJ_FLAG_CLICKABLE);
    const lv_image_dsc_t *dsc0 = now_playing_get_cover_dsc();
    if (dsc0 != NULL) {
        lv_image_set_src(s_media_cover, dsc0);
    }

    /* 标题/艺术家：NPF 全字库，超长用 DOT 省略；标题最多两行高 */
    s_media_title = lv_label_create(media);
    lv_label_set_text(s_media_title, "未播放");
    lv_obj_set_style_text_font(s_media_title, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(s_media_title, lv_color_white(), 0);
    lv_label_set_long_mode(s_media_title, LV_LABEL_LONG_DOT);
    lv_obj_set_size(s_media_title, 142, 64);
    lv_obj_set_pos(s_media_title, 88, 4);
    lv_obj_clear_flag(s_media_title, LV_OBJ_FLAG_CLICKABLE);

    s_media_artist = lv_label_create(media);
    lv_label_set_text(s_media_artist, "");
    lv_obj_set_style_text_font(s_media_artist, UI_SMALL_FONT, 0);
    lv_obj_set_style_text_color(s_media_artist, lv_color_hex(0xB0B0B5), 0);
    lv_label_set_long_mode(s_media_artist, LV_LABEL_LONG_DOT);
    lv_obj_set_size(s_media_artist, 142, 24);
    lv_obj_set_pos(s_media_artist, 88, 72);
    lv_obj_clear_flag(s_media_artist, LV_OBJ_FLAG_CLICKABLE);

    /* 位深/采样率数值两行（不显示文字标签）：在媒体卡内水平居中，
       字号用 Montserrat 34（比 28px 再大 20%，笔画更粗更醒目）。 */
    s_media_bits = label_create(media, "--", &lv_font_montserrat_34,
                                lv_color_hex(0xD0D0D5), 0, 102);
    lv_obj_set_width(s_media_bits, MEDIA_CARD_W);
    lv_obj_set_style_text_align(s_media_bits, LV_TEXT_ALIGN_CENTER, 0);
    s_media_rate = label_create(media, "--", &lv_font_montserrat_34,
                                lv_color_hex(0xD0D0D5), 0, 142);
    lv_obj_set_width(s_media_rate, MEDIA_CARD_W);
    lv_obj_set_style_text_align(s_media_rate, LV_TEXT_ALIGN_CENTER, 0);

    /* ---- 右侧：亮度竖条（百分比数字在滑块内顶端） ---- */
    lv_obj_t *bright_track = vertical_bar_create(notif_bar, &bright_fill,
                                                 ICON_BRIGHTNESS, UI_SYSTEM_FONT,
                                                 TRACK_ICON_BRIGHT,
                                                 TRACK_ICON_PAD_BOTTOM);
    lv_obj_set_pos(bright_track, track_x, track_y);
    bright_pct_label = track_pct_create(bright_track);
    lv_obj_add_event_cb(bright_track, bright_slide_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(bright_track, bright_slide_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(bright_track, bright_slide_event_cb, LV_EVENT_RELEASED, NULL);

    /* ---- 右侧：音量竖条（百分比数字在滑块内顶端） ---- */
    lv_obj_t *vol_track = vertical_bar_create(notif_bar, &vol_fill,
                                              NOTIF_VOL_ICON, &lv_font_montserrat_28,
                                              TRACK_ICON_VOL, TRACK_ICON_PAD_BOTTOM);
    lv_obj_set_pos(vol_track, track_right_x, track_y);
    vol_pct_label = track_pct_create(vol_track);
    lv_obj_add_event_cb(vol_track, vol_slide_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(vol_track, vol_slide_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(vol_track, vol_slide_event_cb, LV_EVENT_RELEASED, NULL);
}

void notification_panel_create(lv_obj_t *status_bar, const notif_cfg_t *cfg)
{
    /* 先存个性化配置：下面 content_create() 会按 dac_mode 决定按钮是否禁用，
       音量竖条与落盘也全都读 s_cfg（传 NULL = 播放器默认行为）。 */
    memset(&s_cfg, 0, sizeof(s_cfg));
    if (cfg != NULL) {
        s_cfg = *cfg;      /* 拷贝：允许调用方传栈上结构体 */
    }

    /* ⚠ 父对象 = lv_scr_act()（当前屏幕），**不能**挂 lv_layer_top()：
       LVGL 8 每帧按绘制缓冲高度分块刷新，每块先用 lv_refr_get_top_obj()
       在**当前屏幕的子对象树里**寻找"完全覆盖该块的不透明对象"，命中则
       跳过它下面的所有内容。面板一旦离开屏幕树（挂到顶层），被它遮住的
       页面内容（正在播放页的 460×460 封面大图、中文文本、半透明状态栏）
       就会**每帧被重绘一遍**，再叠加顶层无条件重绘的面板 → 绘制量约 2~3
       倍；下拉越深无效行越多，越过半屏（5→6 个绘制块）后单帧时间越过
       33ms 刷新周期，帧率直接腰斩（"下拉控制中心拉到一半后严重掉帧"，
       详见 DONE_PLANS.md 第 38 点）。
       Z 序改由**创建顺序**保证：本函数由 app_ui_create 在
       main_ui_create()（内含 click_wheel_create()，按钮同样建在屏幕层）
       之后调用 → 面板在屏幕子对象中更年轻 → 依旧绘制在按钮之上并接管
       其区域的触摸（ClickWheel 按钮不会浮在控制中心之上）。
       ⚠ 顺序敏感：本函数仍必须在 click_wheel_create() 之后调用。
       Toast 在 lv_layer_top()（懒创建），始终位于面板之上，面板展开时
       提示仍然可见。 */
    lv_obj_t *scr = lv_scr_act();

    /* 下拉通知栏（全屏，最后创建=绘制在状态栏与 ClickWheel 之上，
       默认隐藏在屏幕上方） */
    notif_bar = lv_obj_create(scr);
    lv_obj_set_size(notif_bar, EXAMPLE_LCD_H_RES, NOTIF_BAR_HEIGHT);
    lv_obj_set_pos(notif_bar, 0, PANEL_CLOSED_Y);
    lv_obj_set_style_bg_color(notif_bar, lv_color_black(), 0);
    lv_obj_set_style_border_width(notif_bar, 0, 0);
    lv_obj_set_style_radius(notif_bar, 0, 0);
    /* 内容区铺满全屏：清除默认 padding，禁止滚动与滚动条，避免子对象宽度超出出现左右滚动条 */
    lv_obj_set_style_pad_all(notif_bar, 0, 0);
    lv_obj_clear_flag(notif_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(notif_bar, LV_SCROLLBAR_MODE_OFF);

    /* 顶部状态信息区（69px：左时间+音量 / 右电量） */
    header_create();

    /* 中间控制中心内容（左中右三列） */
    content_create();

    /* 底部上拉把手：全宽、GRAB_BAR_H 高，接收上拉收起手势（判定区同高）。
       作为 notif_bar 的子对象，随面板一起移动/隐藏。
       宽度自适应父容器内容区，不参与命中测试，只作为手势区与视觉提示。 */
    lv_obj_t *grab_bar = lv_obj_create(notif_bar);
    lv_obj_set_width(grab_bar, lv_pct(100));
    lv_obj_set_height(grab_bar, GRAB_BAR_H);
    lv_obj_align(grab_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(grab_bar, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(grab_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(grab_bar, 0, 0);   /* 无边框（曾有一条蓝色顶边线，已移除） */
    lv_obj_set_style_radius(grab_bar, 0, 0);
    lv_obj_clear_flag(grab_bar, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *grab_label = lv_label_create(grab_bar);
    /* 图标+文字混排：必须用内嵌位图字体（UI_ICON_TEXT_FONT）——它缺字时回退到
       montserrat_24（有 LV_SYMBOL），图标与中文都能画。注意 NPF 与 20px
       内嵌字体都没有 PUA 区图标字形，直接用会变成方块 */
    lv_label_set_text(grab_label, LV_SYMBOL_UP " 向上滑动关闭");
    lv_obj_set_style_text_font(grab_label, UI_ICON_TEXT_FONT, 0);
    lv_obj_set_style_text_color(grab_label, lv_palette_main(LV_PALETTE_GREY), 0);
    lv_obj_center(grab_label);

    /* 初始填充：电池 + 亮度/音量竖条（时间文本已由 clock_display_attach
      在 header_create 里填好；音量只显示在滑块内，不再临时改显到时间处） */
    notif_refresh_battery_ui();
    notif_refresh_date_ui();
    notif_refresh_media_ui();
    s_header_last_volume = notif_volume_level();
    notif_refresh_volume_ui(s_header_last_volume);
    notif_refresh_brightness_ui(config_store_get_brightness());
    notif_refresh_bt_btn();
    s_bt_btn_state = notif_bt_btn_state_now();

    /* 歌曲封面变化实时推送到媒体卡（回调发生时 LVGL 锁已持有） */
    now_playing_set_cover_cb(notif_cover_changed_cb, NULL);

    /* 电池百分比周期刷新（5 秒）：电量变化慢，没必要跟随 1s 定时器。
       时钟的 1 秒刷新由 ui/clock_display 统一负责，这里不再另建 */
    lv_timer_create(notif_battery_timer_cb, 5000, NULL);

    /* 订阅配置变更：按键调音量、设置页改亮度等修改后同步本面板显示 */
    config_store_register_cb(notif_config_changed_cb, NULL);

    /* 睡眠定时开关按钮状态周期同步（1s）：睡眠定时可能被设置页长按/开机
       默认开启等入口修改，按钮颜色跟随（状态未变时不重绘） */
    lv_timer_create(bt_btn_status_timer_cb, 1000, NULL);

    /* 触摸事件：状态栏（面板收起时下拉）与通知栏（展开时上拉/下拉）共用拖拽事件。
       亮度/音量竖条、圆形按钮等可点击子控件会消费自身事件（不冒泡），
       不会触发面板拖拽。 */
    notif_attach_events(status_bar);
    notif_attach_events(notif_bar);

    ESP_LOGI(TAG, "Notification panel created (control center: header + cards + tracks)");
}
