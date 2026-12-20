#include "ui/now_playing_lyrics.h"

#include "sdkconfig.h"

#if CONFIG_LYRICS

#include <string.h>

#include "core/fonts/system_font.h"
#include "core/hardware/audio/mp3_player.h"
#include "core/hardware/display.h"
#include "core/music/lyrics.h"
#include "core/storage/config_store.h"
#include "core/utils/power_service.h"
#include "ui/main_ui.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "np_lyrics";

/* ------------------------------------------------------------------ */
/* 动画参数（对齐参考项目 fantastic-music-player 的歌词层）              */
/* ------------------------------------------------------------------ */
/*
 * 参考实现每帧把 updateLyricCd 减 1，共 32 帧：
 *   - 前 16 帧：旧歌词淡出，背景矩形同时过渡到目标透明度；
 *   - 第 16 帧：换上新的歌词内容；
 *   - 后 16 帧：新歌词淡入。
 * 它跑在 60Hz 的渲染循环里，16 帧 ≈ 267ms，32 帧 ≈ 533ms。这里取
 * 260ms / 520ms，视觉节奏一致。显隐整层也复用同一组时间。
 */
#define NP_LYRIC_TRANS_MS      260
#define NP_LYRIC_FADE_MS       (NP_LYRIC_TRANS_MS * 2)   /* 520ms */

/* 长时间不换行自动淡出（对齐参考项目的 lyricAlpha 机制）：
   参考实现每次换行把 lyricAlpha 设为 `字符数 × 0.7`，每帧减 1/128，
   alpha = min(1, lyricAlpha)；即字符越多停留越久，最后 128 帧（约 2.1s）
   线性淡到全透明。换算成时间：
     - 每个字符约 0.7×128×16.7ms ≈ 1500ms 的透明度预算；
     - 其中最后约 2200ms 是淡出，之前保持完全不透明；
     - 超长行最多保持 60s，避免异常歌词一直不消失。
   本项目的“字符数”按 UTF-8 字节数 / 3 估算（中文 3 字节正好一字；英文会偏少），
   双行取两行中较长的一行。示例（中文）：10 字 ≈ 12.8s 后淡出、15s 全透明；
   20 字 ≈ 27.8s 后淡出、30s 全透明。 */
#define NP_LYRIC_AUTO_MS_PER_CHAR  1500
#define NP_LYRIC_AUTO_FADE_MS      2200
#define NP_LYRIC_AUTO_MAX_HOLD_MS  60000

/* 歌词层刷新周期：换行判断/滚动偏移的推进频率。渐变由 lv_anim 每帧驱动，
   与这个 timer 无关；30ms 足够让缓慢的横向滚动看起来连续。 */
#define NP_LYRIC_TIMER_MS      30

/* 矩形左右内边距：长句从这里开始显示，滚到末尾时右端留同样边距 */
#define NP_LYRIC_PAD_X         20

/* 矩形中心 y：屏幕高度的 82%（2026-12 按用户要求从 75% 下移）。
   高度变化时保持中心不动，向上下扩展。 */
#define NP_LYRIC_CENTER_Y      ((EXAMPLE_LCD_V_RES * 82) / 100)

/* 矩形上下内边距：单行矩形 = 2 行高 + 8；双行矩形 = 3 行高 + 8 */
#define NP_LYRIC_BOX_PAD       8

/* 背景色：black + alpha 0.75（与标题栏/控制栏的 NP_BARS_OPA 一致） */
#define NP_LYRIC_BG_OPA        ((lv_opa_t)191)

/* 三行歌词配色（2026-12 按用户要求）：
   - 当前行（中间那行，含翻译第二行）：青色 #00FFFF；
   - 上一行 / 下一行（上下文行）：灰白 #F8F8FF。 */
#define NP_LYRIC_COLOR_CUR     lv_color_hex(0x00FFFF)
#define NP_LYRIC_COLOR_CTX     lv_color_hex(0xF8F8FF)

/* 文本缓冲：与解析上限一致（单行最多 2048 字节）+ 1 字节 NUL。
   两块常驻 PSRAM，用于"旧歌词淡出期间先把新歌词复制好"，避免动画回调里
   再去碰歌词锁。 */
#define NP_LYRIC_TEXT_MAX      (LYRICS_LINE_MAX_BYTES + 1)

/* ------------------------------------------------------------------ */
/* 状态                                                                */
/* ------------------------------------------------------------------ */

static lv_obj_t *s_box;    /* 半透明黑矩形 */
static lv_obj_t *s_prev;   /* 上一行（上下文，灰白） */
static lv_obj_t *s_l1;     /* 当前行第一行（青色） */
static lv_obj_t *s_l2;     /* 当前行第二行：翻译/同时间戳第二行（青色） */
static lv_obj_t *s_next;   /* 下一行（上下文，灰白） */
static lv_timer_t *s_timer;

static int32_t s_line_h;   /* UI_SYSTEM_FONT 行高（24px 字体约 32） */

static bool s_created;
static bool s_bars_visible = true;  /* 标题栏/控制栏当前是否可见（初始可见） */
static bool s_on;                   /* 歌词层目标状态：显示 */

/* 正在显示的条目（label 上真实内容） */
static int32_t  s_active_idx = -1;
static uint32_t s_active_gen;
static bool     s_active_has2;
static int32_t  s_active_prev_w;
static int32_t  s_active_l1_w;
static int32_t  s_active_l2_w;
static int32_t  s_active_next_w;
static uint32_t s_active_start_ms;
static uint32_t s_active_end_ms;

/* 动画目标（条目在动画第 260ms 才真正换到 label 上） */
static int32_t  s_pending_idx = -2;  /* -2 = 从未设置过；-1 = 空 */
static uint32_t s_pending_gen;
static bool     s_pending_has2;
static uint32_t s_pending_start_ms;
static uint32_t s_pending_end_ms;
static char    *s_pending_prev;
static char    *s_pending_l1;
static char    *s_pending_l2;
static char    *s_pending_next;

/* 渐变动画状态 */
static bool    s_anim_running;
static bool    s_anim_switched;   /* 是否已到第 260ms、换上新内容 */
static bool    s_anim_new_empty;  /* 本次动画目标是空 */
static int32_t s_anim_text_from;  /* 起始文字透明度 */
static int32_t s_anim_bg_from;    /* 起始背景透明度 */
static int32_t s_anim_bg_to;      /* 目标背景透明度 */

/* 自动淡出：当前行长时间等不到下一行时，整层（背景 + 文字）逐渐透明。
   计时用"活动时间"累加而不是绝对时钟：息屏恢复/长卡顿的单拍增量钳到 200ms，
   避免亮屏后立刻把歌词判成"很久没动"而瞬间消失。 */
static uint32_t s_auto_hold_ms;     /* 保持完全不透明的时长 */
static uint32_t s_auto_active_ms;   /* 当前行已累计的显示时间 */
static uint32_t s_auto_last_tick;   /* 上次累加时的 LVGL tick */
static bool     s_auto_clock_valid;
static bool     s_auto_faded;       /* 已完全透明，不再重复设置 */

#if CONFIG_LYRICS_SERIAL_LIVE
static bool s_auto_logged;
#endif

/* 上次设置的 label x（避免每 30ms 无谓重绘） */
static int32_t s_last_x1 = INT32_MIN;
static int32_t s_last_x2 = INT32_MIN;

#if CONFIG_LYRICS_SERIAL_LIVE
static int s_last_want = -1;   /* 上次"应显示"状态：仅调试固件打印切换日志 */
#endif

/* ------------------------------------------------------------------ */
/* 布局辅助                                                             */
/* ------------------------------------------------------------------ */

/* 矩形目标高度：三行歌词（上一行 / 当前行 / 下一行），当前行有第二行时
   变成四行。各加 8px 上下留白 */
static int32_t np_lyric_box_height(bool two_lines)
{
    return (two_lines ? 4 : 3) * s_line_h + NP_LYRIC_BOX_PAD;
}

/* 三/四行文字在矩形内垂直居中排列：
     prev
     cur  (l1)
     [cur2 (l2)]  ← 仅当当前行有翻译/第二行
     next
   ⚠ 当前行始终是**第二行**（用户要求"当前歌词显示为第二行"）。 */
static void np_lyric_layout_labels(void)
{
    if (s_box == NULL) {
        return;
    }
    const int32_t h = lv_obj_get_height(s_box);
    const int32_t rows = s_active_has2 ? 4 : 3;
    const int32_t y0 = (h - rows * s_line_h) / 2;

    lv_obj_set_y(s_prev, y0);
    lv_obj_set_y(s_l1, y0 + s_line_h);
    if (s_active_has2) {
        lv_obj_set_y(s_l2, y0 + 2 * s_line_h);
        lv_obj_set_y(s_next, y0 + 3 * s_line_h);
    } else {
        lv_obj_set_y(s_next, y0 + 2 * s_line_h);
    }
}

/* 三行文字统一透明度（切换动画/自动淡出都整层一起变） */
static void np_lyric_set_text_opa(lv_opa_t opa)
{
    lv_obj_set_style_opa(s_prev, opa, 0);
    lv_obj_set_style_opa(s_l1, opa, 0);
    if (!lv_obj_has_flag(s_l2, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_set_style_opa(s_l2, opa, 0);
    }
    lv_obj_set_style_opa(s_next, opa, 0);
}

/* 宽度 w 的单行文字，滚动偏移 off 对应的 x：
   - 不超过可视宽度：水平居中（"矩形上居中绘制文字"）；
   - 超过：从左边距开始，向左移动 off，最终右端对齐右边距。 */
static int32_t np_lyric_x_for(int32_t w, int32_t off)
{
    const int32_t avail = EXAMPLE_LCD_H_RES - 2 * NP_LYRIC_PAD_X;
    if (w <= avail) {
        return (EXAMPLE_LCD_H_RES - w) / 2;
    }
    return NP_LYRIC_PAD_X - off;
}

/* 只在真正变化时设置 x（滚动时每 30ms 可能只有 1~2px 变化） */
static void np_lyric_set_x(lv_obj_t *label, int32_t x, int32_t *last)
{
    if (x == *last) {
        return;
    }
    *last = x;
    lv_obj_set_x(label, x);
}

/* 设置一行文本并返回它的像素宽度。label 用 CLIP（不换行），宽度设成
   完整文本宽；超出矩形的部分由父对象自然裁剪。 */
static int32_t np_lyric_set_line(lv_obj_t *label, const char *text)
{
    if (text == NULL) {
        text = "";
    }
    lv_label_set_text(label, text);
    lv_point_t size;
    lv_text_get_size(&size, text, UI_SYSTEM_FONT, 0, 0,
                     LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_obj_set_width(label, size.x);
    lv_obj_set_height(label, s_line_h);
    return size.x;
}

/* 自动淡出用的“字符数”估算：按 UTF-8 字节数 / 3。
   中文常用字 3 字节，正好一个字符；英文按 3 字节一字符会偏少，这是需求指定
   的算法（比逐码点统计更简单，且不用关心 UTF-8 宽度）。不足 3 字节的非空行
   至少按 1 个字符算，避免英文短句算成 0。双行由调用方取两行中较长的一行。 */
static uint32_t np_lyric_auto_chars(const char *s)
{
    if (s == NULL) {
        return 0;
    }
    const size_t bytes = strlen(s);
    if (bytes == 0) {
        return 0;
    }
    const uint32_t chars = (uint32_t)(bytes / 3);
    return chars > 0 ? chars : 1;
}

/* 换上新歌词时重置自动淡出计时：字符越多，保持完全不透明的时长越长，
   之后再用 NP_LYRIC_AUTO_FADE_MS 线性淡出。
   双行只看两行中**较长**的那一行：短翻译行不应让原文提前淡出。 */
static void np_lyric_auto_reset(const char *l1, const char *l2)
{
    const uint32_t chars1 = np_lyric_auto_chars(l1);
    const uint32_t chars2 = np_lyric_auto_chars(l2);
    const uint32_t chars = chars1 > chars2 ? chars1 : chars2;

    const uint32_t total = chars * NP_LYRIC_AUTO_MS_PER_CHAR;
    s_auto_hold_ms = (total > NP_LYRIC_AUTO_FADE_MS)
                         ? total - NP_LYRIC_AUTO_FADE_MS
                         : 0;
    if (s_auto_hold_ms > NP_LYRIC_AUTO_MAX_HOLD_MS) {
        s_auto_hold_ms = NP_LYRIC_AUTO_MAX_HOLD_MS;
    }
    s_auto_active_ms = 0;
    s_auto_last_tick = lv_tick_get();
    s_auto_clock_valid = true;
    s_auto_faded = false;
#if CONFIG_LYRICS_SERIAL_LIVE
    s_auto_logged = false;
#endif
}

/* 每个 timer tick 推进一次自动淡出。用"活动时间"累加：
   - 切换动画期间只更新时钟、不累计（新内容还没完全出现）；
   - 单拍增量钳到 200ms，息屏恢复/长卡顿时不会一次把时间加满；
   - 到 hold 之后，背景和文字按同一比例线性淡出（参考项目也是整层一起淡）。 */
static void np_lyric_update_auto_fade(void)
{
    const uint32_t now = lv_tick_get();
    if (!s_auto_clock_valid) {
        s_auto_last_tick = now;
        s_auto_clock_valid = true;
        return;
    }
    uint32_t delta = lv_tick_elaps(s_auto_last_tick);
    s_auto_last_tick = now;
    if (delta > 200) {
        delta = 200;
    }

    if (!s_on || s_active_idx < 0 || s_anim_running || s_auto_faded) {
        return;
    }
    s_auto_active_ms += delta;
    if (s_auto_active_ms <= s_auto_hold_ms) {
        return;
    }

    const uint32_t t = s_auto_active_ms - s_auto_hold_ms;
    if (t >= NP_LYRIC_AUTO_FADE_MS) {
        np_lyric_set_text_opa(LV_OPA_TRANSP);
        lv_obj_set_style_bg_opa(s_box, LV_OPA_TRANSP, 0);
        s_auto_faded = true;
#if CONFIG_LYRICS_SERIAL_LIVE
        ESP_LOGI(TAG, "lyric auto fade done (%u ms active)",
                 (unsigned)s_auto_active_ms);
#endif
        return;
    }

#if CONFIG_LYRICS_SERIAL_LIVE
    if (!s_auto_logged) {
        s_auto_logged = true;
        ESP_LOGI(TAG, "lyric auto fade start (hold=%u ms)",
                 (unsigned)s_auto_hold_ms);
    }
#endif

    const uint32_t remain = NP_LYRIC_AUTO_FADE_MS - t;
    const lv_opa_t text_opa =
        (lv_opa_t)((255u * remain) / NP_LYRIC_AUTO_FADE_MS);
    const lv_opa_t bg_opa =
        (lv_opa_t)(((uint32_t)NP_LYRIC_BG_OPA * remain) / NP_LYRIC_AUTO_FADE_MS);
    np_lyric_set_text_opa(text_opa);
    lv_obj_set_style_bg_opa(s_box, bg_opa, 0);
}

/* 高度动画：矩形上下边同时伸缩，中心固定在屏幕 82% 处 */
static void np_lyric_height_cb(void *var, int32_t h)
{
    (void)var;
    lv_obj_set_height(s_box, h);
    lv_obj_set_y(s_box, NP_LYRIC_CENTER_Y - h / 2);
    np_lyric_layout_labels();
}

/* 过渡到单行/双行高度（行数不变时只重排标签） */
static void np_lyric_height_to(bool two_lines)
{
    const int32_t target = np_lyric_box_height(two_lines);
    const int32_t current = lv_obj_get_height(s_box);

    lv_anim_del(s_box, np_lyric_height_cb);
    if (current == target) {
        np_lyric_layout_labels();
        return;
    }

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_box);
    lv_anim_set_exec_cb(&a, np_lyric_height_cb);
    lv_anim_set_values(&a, current, target);
    lv_anim_set_time(&a, NP_LYRIC_TRANS_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_start(&a);
}

/* ------------------------------------------------------------------ */
/* 渐变动画                                                             */
/* ------------------------------------------------------------------ */

static void np_lyric_apply_pending(void)
{
    s_active_idx = s_pending_idx;
    s_active_gen = s_pending_gen;
    s_active_has2 = s_pending_has2;
    s_active_start_ms = s_pending_start_ms;
    s_active_end_ms = s_pending_end_ms;

    /* 上下文两行（上一行 / 下一行）：只显示第一行文本，不参与横向滚动 */
    s_active_prev_w = np_lyric_set_line(s_prev, s_pending_prev);
    s_active_next_w = np_lyric_set_line(s_next, s_pending_next);
    lv_obj_set_x(s_prev, np_lyric_x_for(s_active_prev_w, 0));
    lv_obj_set_x(s_next, np_lyric_x_for(s_active_next_w, 0));

    s_active_l1_w = np_lyric_set_line(s_l1, s_pending_l1);
    if (s_active_has2) {
        lv_obj_clear_flag(s_l2, LV_OBJ_FLAG_HIDDEN);
        s_active_l2_w = np_lyric_set_line(s_l2, s_pending_l2);
    } else {
        s_active_l2_w = 0;
        lv_obj_add_flag(s_l2, LV_OBJ_FLAG_HIDDEN);
    }

    /* 换上新内容时从全透明开始，后面 260ms 由动画淡入 */
    np_lyric_set_text_opa(LV_OPA_TRANSP);

    /* 新内容先按"偏移 0"摆好（居中或左对齐），滚动由 timer 下一拍接管 */
    s_last_x1 = INT32_MIN;
    s_last_x2 = INT32_MIN;
    np_lyric_set_x(s_l1, np_lyric_x_for(s_active_l1_w, 0), &s_last_x1);
    if (s_active_has2) {
        np_lyric_set_x(s_l2, np_lyric_x_for(s_active_l2_w, 0), &s_last_x2);
    }

    np_lyric_height_to(s_active_has2);
    np_lyric_layout_labels();

    /* 换上新歌词：重新开始"很久不动就淡出"的计时 */
    np_lyric_auto_reset(s_pending_l1, s_pending_l2);
}

/* 动画结束（自然完成或被取消前调用 finish 均可，s_anim_running 防重） */
static void np_lyric_finish_anim(void)
{
    if (!s_anim_running) {
        return;
    }
    s_anim_running = false;

    if (s_anim_new_empty) {
        np_lyric_set_text_opa(LV_OPA_TRANSP);
        lv_obj_set_style_bg_opa(s_box, LV_OPA_TRANSP, 0);
        s_active_idx = -1;
        s_active_gen = 0;
        s_pending_idx = -1;
        s_pending_gen = 0;
    } else {
        np_lyric_set_text_opa(LV_OPA_COVER);
        lv_obj_set_style_bg_opa(s_box, (lv_opa_t)s_anim_bg_to, 0);
        s_active_idx = s_pending_idx;
        s_active_gen = s_pending_gen;
    }
}

static void np_lyric_anim_done(lv_anim_t *a)
{
    (void)a;
    np_lyric_finish_anim();
}

/* 0..520 的线性动画，前 260ms 淡出/背景过渡，后 260ms 淡入。
   背景与文字用各自独立的透明度：进入有歌词时背景先出现，文字后半段才出现。 */
static void np_lyric_anim_cb(void *var, int32_t v)
{
    lv_obj_t *box = (lv_obj_t *)var;

    int32_t text_opa;
    int32_t bg_opa;
    if (v <= NP_LYRIC_TRANS_MS) {
        text_opa = s_anim_text_from -
                   (s_anim_text_from * v) / NP_LYRIC_TRANS_MS;
        bg_opa = s_anim_bg_from +
                 ((s_anim_bg_to - s_anim_bg_from) * v) / NP_LYRIC_TRANS_MS;
    } else {
        if (!s_anim_switched) {
            s_anim_switched = true;
            np_lyric_apply_pending();
        }
        text_opa = s_anim_new_empty
                       ? 0
                       : (255 * (v - NP_LYRIC_TRANS_MS)) / NP_LYRIC_TRANS_MS;
        bg_opa = s_anim_bg_to;
    }

    np_lyric_set_text_opa((lv_opa_t)text_opa);
    lv_obj_set_style_bg_opa(box, (lv_opa_t)bg_opa, 0);

    /* 正常路径由 completed_cb 收尾；这里兜底处理最后一帧 */
    if (v >= (s_anim_new_empty ? NP_LYRIC_TRANS_MS : NP_LYRIC_FADE_MS)) {
        np_lyric_finish_anim();
    }
}

/* 启动一次"旧内容 → 新内容/空"的过渡。
   idx = -1 表示目标为空（隐藏歌词层 / 间奏空行）。 */
static void np_lyric_start_transition(int32_t idx, uint32_t gen, bool empty)
{
    if (s_anim_running) {
        if (idx == s_pending_idx && gen == s_pending_gen) {
            return;   /* 已经在往同一目标过渡 */
        }
        /* 目标变了：从当前透明度重新开始，旧动画立刻停止 */
        lv_anim_del(s_box, np_lyric_anim_cb);
        s_anim_running = false;
    }

    if (empty) {
        s_pending_idx = -1;
        s_pending_gen = 0;
        s_pending_has2 = false;
    } else {
        s_pending_idx = idx;
        s_pending_gen = gen;
    }

    const int32_t text_from = lv_obj_get_style_opa(s_l1, 0);
    const int32_t bg_from = lv_obj_get_style_bg_opa(s_box, 0);
    const int32_t bg_to = empty ? 0 : (int32_t)NP_LYRIC_BG_OPA;

    /* 已经完全是目标状态：不做动画（内容相同且透明度已到位） */
    if (!s_anim_running) {
        if (empty && text_from == LV_OPA_TRANSP && bg_from == LV_OPA_TRANSP) {
            return;
        }
        if (!empty && idx == s_active_idx && gen == s_active_gen &&
            text_from == LV_OPA_COVER && bg_from == bg_to) {
            return;
        }
    }

    s_anim_running = true;
    s_anim_switched = false;
    s_anim_new_empty = empty;
    s_anim_text_from = text_from;
    s_anim_bg_from = bg_from;
    s_anim_bg_to = bg_to;

    const int32_t total = empty ? NP_LYRIC_TRANS_MS : NP_LYRIC_FADE_MS;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_box);
    lv_anim_set_exec_cb(&a, np_lyric_anim_cb);
    lv_anim_set_values(&a, 0, total);
    lv_anim_set_time(&a, total);
    lv_anim_set_path_cb(&a, lv_anim_path_linear);
    lv_anim_set_completed_cb(&a, np_lyric_anim_done);
    lv_anim_start(&a);
}

/* ------------------------------------------------------------------ */
/* 滚动                                                                 */
/* ------------------------------------------------------------------ */

/* 当前行结束时间：下一行时间；最后一行用歌曲总时长，时长未知时给 8 秒窗口。
   时长由调用方在锁外取好传入，避免在歌词锁内调用播放器接口。 */
static uint32_t np_lyric_song_end_ms(uint32_t start_ms, uint32_t song_dur_ms)
{
    if (song_dur_ms > start_ms + 1000u) {
        return song_dur_ms;
    }
    return start_ms + 8000u;
}

/* 按播放进度更新横向滚动偏移：
   时间线从"本行开始 + 渐变动画 520ms"算起（新内容在 260ms 才出现，
   520ms 完全淡入），剩余时间再按 25% 静止 / 50% 滚到末尾 / 25% 停在末尾。
   这样开头不会还没看清就滚走，句末之前一定能看到最后几个字。 */
static void np_lyric_update_scroll(uint32_t pos_ms)
{
    if (!s_on || s_active_idx < 0 || s_auto_faded) {
        /* 已自动淡出：文字不可见，再改 x 只会触发无谓重绘 */
        return;
    }

    const int32_t avail = EXAMPLE_LCD_H_RES - 2 * NP_LYRIC_PAD_X;
    const int32_t max1 = s_active_l1_w > avail ? s_active_l1_w - avail : 0;
    const int32_t max2 = s_active_l2_w > avail ? s_active_l2_w - avail : 0;

    int32_t off1 = 0;
    int32_t off2 = 0;
    if (max1 > 0 || max2 > 0) {
        const uint32_t start = s_active_start_ms + NP_LYRIC_FADE_MS;
        const uint32_t end = s_active_end_ms;
        if (end <= start) {
            /* 行太短，来不及滚：直接显示末尾（保证"结束前到最后"） */
            off1 = max1;
            off2 = max2;
        } else {
            const uint32_t span = end - start;
            const uint32_t q1 = start + span / 4;
            const uint32_t q3 = start + span - span / 4;
            if (pos_ms > q1 && q3 > q1) {
                if (pos_ms >= q3) {
                    off1 = max1;
                    off2 = max2;
                } else {
                    const uint32_t d = pos_ms - q1;
                    const uint32_t den = q3 - q1;
                    off1 = (int32_t)((uint64_t)max1 * d / den);
                    off2 = (int32_t)((uint64_t)max2 * d / den);
                }
            }
        }
    }

    np_lyric_set_x(s_l1, np_lyric_x_for(s_active_l1_w, off1), &s_last_x1);
    if (s_active_has2) {
        np_lyric_set_x(s_l2, np_lyric_x_for(s_active_l2_w, off2), &s_last_x2);
    }
}

/* ------------------------------------------------------------------ */
/* 定时拉取                                                             */
/* ------------------------------------------------------------------ */

/* 歌词文本复制（锁内，lyr 仍然有效） */
static void np_lyric_copy_line(char *dst, const lyrics_t *lyr,
                               const lyrics_line_t *l, bool second)
{
    uint32_t off = second ? l->off_line2 : l->off_line1;
    uint16_t len = second ? l->len_line2 : l->len_line1;
    if (len >= NP_LYRIC_TEXT_MAX) {
        len = NP_LYRIC_TEXT_MAX - 1;
    }
    if (len > 0) {
        memcpy(dst, lyr->text + off, len);
    }
    dst[len] = '\0';
}

/* 每 30ms：判断是否应显示 → 拉取当前条目 → 换行动画 → 滚动。
   ⚠ 控制器显示或息屏时直接隐藏并 return，不读取播放位置/歌词（"不更新"）。 */
static void np_lyric_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_created) {
        return;
    }

    const bool want = !s_bars_visible
                   && !power_service_is_screen_off()
                   && main_ui_get_current_tab() == 2
                   && config_store_get_lyrics()
                   && lyrics_get_state() == LYRICS_STATE_OK;

    /* 歌词显示时改用更长的自动息屏超时（默认 10 分钟），进入/退出都从 0 计时。
       只在值变化时动作，30ms 调用无副作用。 */
    power_service_set_lyrics_showing(want);

#if CONFIG_LYRICS_SERIAL_LIVE
    /* 只在切换时打印一行，便于串口确认可见性条件（release 不编译） */
    if ((int)want != s_last_want) {
        s_last_want = (int)want;
        ESP_LOGI(TAG, "layer %s (bars=%d screen_off=%d tab=%d lyrics=%d state=%d)",
                 want ? "show" : "hide", (int)s_bars_visible,
                 (int)power_service_is_screen_off(), main_ui_get_current_tab(),
                 (int)config_store_get_lyrics(), (int)lyrics_get_state());
    }
#endif

    if (!want) {
        if (s_on) {
            s_on = false;
            np_lyric_start_transition(-1, 0, true);
        }
        return;
    }

    s_on = true;

    const uint32_t pos_ms = mp3_player_get_position_ms();
    const uint32_t song_dur_ms = (uint32_t)((uint64_t)mp3_player_get_duration_s() * 1000u);
    int32_t idx = -1;
    uint32_t gen = 0;
    bool has2 = false;
    bool empty = true;
    uint32_t start = 0;
    uint32_t end = 0;

    const uint32_t view_gen = lyrics_view_lock();
    const lyrics_t *lyr = lyrics_get_current();
    if (lyr != NULL && lyr->count > 0) {
        idx = lyrics_find_at(lyr, pos_ms);
        if (idx >= 0) {
            gen = view_gen;
            const lyrics_line_t *l = &lyr->lines[idx];
            has2 = (l->len_line2 != 0);
            empty = (l->len_line1 == 0 && l->len_line2 == 0);
            start = l->time;
            end = (idx + 1 < (int32_t)lyr->count)
                      ? lyr->lines[idx + 1].time
                      : np_lyric_song_end_ms(l->time, song_dur_ms);

            if (idx != s_pending_idx || gen != s_pending_gen) {
                np_lyric_copy_line(s_pending_l1, lyr, l, false);
                if (has2) {
                    np_lyric_copy_line(s_pending_l2, lyr, l, true);
                } else {
                    s_pending_l2[0] = '\0';
                }
                s_pending_has2 = has2;
                s_pending_start_ms = start;
                s_pending_end_ms = end;

                /* 上下文两行：上一行 / 下一行的第一行文本（没有就留空） */
                if (idx > 0) {
                    np_lyric_copy_line(s_pending_prev, lyr, &lyr->lines[idx - 1], false);
                } else {
                    s_pending_prev[0] = '\0';
                }
                if (idx + 1 < (int32_t)lyr->count) {
                    np_lyric_copy_line(s_pending_next, lyr, &lyr->lines[idx + 1], false);
                } else {
                    s_pending_next[0] = '\0';
                }
            }
        }
    }
    lyrics_view_unlock();

    if (idx < 0 || empty) {
        /* 空行条目（间奏）与"还没到第一句"统一成同一个空目标：都只让背景/
           文字淡出。否则空行有实际 idx，pending 却记为 -1，下一拍会被误判
           成"目标又变了"而反复重启 260ms 淡出动画，永远完不成。 */
        idx = -1;
        gen = 0;
        empty = true;
    }

    if (idx != s_pending_idx || gen != s_pending_gen) {
        np_lyric_start_transition(idx, gen, empty);
    }

    np_lyric_update_scroll(pos_ms);
    /* 长时间等不到下一行时整层逐渐淡出（参考项目 lyricAlpha 机制） */
    np_lyric_update_auto_fade();
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                             */
/* ------------------------------------------------------------------ */

void now_playing_lyrics_create(lv_obj_t *parent)
{
    if (s_created || parent == NULL) {
        return;
    }

    s_line_h = lv_font_get_line_height(UI_SYSTEM_FONT);

    /* 四块文本缓冲（上一行 / 当前行 / 当前行第二行 / 下一行）常驻 PSRAM */
    s_pending_prev = heap_caps_malloc(NP_LYRIC_TEXT_MAX,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_pending_l1   = heap_caps_malloc(NP_LYRIC_TEXT_MAX,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_pending_l2   = heap_caps_malloc(NP_LYRIC_TEXT_MAX,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_pending_next = heap_caps_malloc(NP_LYRIC_TEXT_MAX,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_pending_prev == NULL || s_pending_l1 == NULL ||
        s_pending_l2 == NULL || s_pending_next == NULL) {
        ESP_LOGE(TAG, "alloc lyric text buffers failed");
        free(s_pending_prev);
        free(s_pending_l1);
        free(s_pending_l2);
        free(s_pending_next);
        s_pending_prev = NULL;
        s_pending_l1 = NULL;
        s_pending_l2 = NULL;
        s_pending_next = NULL;
        return;
    }
    s_pending_prev[0] = '\0';
    s_pending_l1[0] = '\0';
    s_pending_l2[0] = '\0';
    s_pending_next[0] = '\0';

    /* 半透明黑矩形：初始全透明（无歌词）。不可点击，点击穿透到封面上，
       这样隐藏控制器后仍能点封面把控制器叫回来。 */
    s_box = lv_obj_create(parent);
    lv_obj_set_size(s_box, EXAMPLE_LCD_H_RES, np_lyric_box_height(false));
    lv_obj_set_pos(s_box, 0,
                   NP_LYRIC_CENTER_Y - np_lyric_box_height(false) / 2);
    lv_obj_set_style_bg_color(s_box, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_box, 0, 0);
    lv_obj_set_style_radius(s_box, 0, 0);
    lv_obj_set_style_pad_all(s_box, 0, 0);
    lv_obj_clear_flag(s_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_scrollbar_mode(s_box, LV_SCROLLBAR_MODE_OFF);

    /* 三行文字（系统 24px 全字库）：
         prev  = 上一行，灰白 #F8F8FF
         l1    = 当前行（中间那行），青色 #00FFFF
         l2    = 当前行的第二行（翻译），青色，单行歌词时隐藏
         next  = 下一行，灰白 #F8F8FF */
    for (int i = 0; i < 4; i++) {
        lv_obj_t *label = lv_label_create(s_box);
        lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
        lv_label_set_text(label, "");
        lv_obj_set_style_text_font(label, UI_SYSTEM_FONT, 0);
        const bool cur = (i == 1 || i == 2);
        lv_obj_set_style_text_color(label,
                                    cur ? NP_LYRIC_COLOR_CUR : NP_LYRIC_COLOR_CTX, 0);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_opa(label, LV_OPA_TRANSP, 0);
        lv_obj_set_size(label, 0, s_line_h);
        lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_scrollbar_mode(label, LV_SCROLLBAR_MODE_OFF);
        switch (i) {
        case 0: s_prev = label; break;
        case 1: s_l1 = label; break;
        case 2: s_l2 = label;
                lv_obj_add_flag(s_l2, LV_OBJ_FLAG_HIDDEN);
                break;
        default: s_next = label; break;
        }
    }
    np_lyric_layout_labels();

    s_timer = lv_timer_create(np_lyric_timer_cb, NP_LYRIC_TIMER_MS, NULL);
    s_created = true;
    ESP_LOGI(TAG, "lyric layer created (h=%d/%d, center y=%d)",
             (int)np_lyric_box_height(false), (int)np_lyric_box_height(true),
             NP_LYRIC_CENTER_Y);
}

void now_playing_lyrics_set_bars_visible(bool visible)
{
    s_bars_visible = visible;
}

#else /* !CONFIG_LYRICS */

/* 歌词功能未编译：保留空实现，播放页不需要加条件编译 */
void now_playing_lyrics_create(lv_obj_t *parent)
{
    (void)parent;
}

void now_playing_lyrics_set_bars_visible(bool visible)
{
    (void)visible;
}

#endif /* CONFIG_LYRICS */
