#include "ui/now_playing.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/fonts/np_icon_fonts.h"
#include "core/fonts/system_font.h"
#include "core/hardware/display.h"
#include "core/image/cover_jpeg.h"
#include "core/music/cover_art.h"
#include "core/utils/mem_trace.h"
#include "core/image/default_cover.h"
#include "core/music/song_meta.h"
#include "core/player/player_controller.h"
#include "core/storage/config_store.h"
#include "core/storage/playlist.h"
#include "core/ui/global_style.h"
#include "core/ui/lvgl_port.h"
#include "core/utils/power_service.h"
#include "core/utils/sleep_timer.h"
#include "core/utils/task_psram.h"
#include "ui/app.h"
#include "ui/list_common.h"
#include "ui/main_ui.h"
#include "ui/now_playing_lyrics.h"
#include "ui/playlist_page.h"
#include "ui/player_ticker.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

static const char *TAG = "now_playing";

/* 标题栏/控制栏高度（自拟） */
#define NP_TITLE_BAR_H    99   /* 标题栏：单行放大标题垂直居中 */
#define NP_CONTROL_BAR_H  144  /* 控制栏：按钮行 + 进度条行 */

/* 播放页标题字号放大 40%：NPF 全字库只有 24px，这里用 LVGL 图层缩放把标题放大
   到视觉 34px（256 = 100%，358 ≈ 140%）。逻辑宽度取 水平内宽 428 / 1.4 ≈ 305，
   缩放后视觉宽度正好等于原宽度，不会超出标题栏。 */
#define NP_TITLE_SCALE      358   /* 140%（LV_SCALE_NONE=256） */
#define NP_TITLE_LOGICAL_W  305   /* 428 / 1.4 */
#define NP_TITLE_Y          27    /* (99 - 32*1.4) / 2，视觉垂直居中 */

/* 控制栏内部布局 */
#define NP_BTN_W          81   /* 上一曲/播放/下一曲按钮宽（108 的 75%） */
#define NP_BTN_H          81   /* 按钮高（正方形，与宽一致） */
#define NP_BTN_GAP        8    /* 按钮间距 */
#define NP_SLIDER_Y       109  /* 进度条顶部 y（按钮底 89 + 20px 间距） */
#define NP_SLIDER_H       6    /* 进度条视觉高度：LVGL 的 bar/slider 粗细就是**对象高度**，
                                  不能再用 style height 单独压细（那会连对象一起变矮） */
/* 触控层顶部：比视觉条高 12px。lv_slider 自带 8px 扩展点击区（ext_click_area），
   只从视觉条顶部开始铺会留一条"滑块自己能接到事件"的窄缝——手指略高于细条时
   被滑块按绝对位置接走。这里直接铺到按钮行底部（≈88）再重叠 2px，彻底无缝；
   触控层先于按钮/滑块创建，位于它们**下层**：按钮照常响应，滑块已设为不可点
   （事件落到本层）。 */
#define NP_SLIDER_TOUCH_TOP 86
#define NP_SLIDER_TOUCH_H   (NP_CONTROL_BAR_H - NP_SLIDER_TOUCH_TOP)  /* 触控层：顶到屏幕底部 */
#define NP_SIDE_PAD       20   /* 时长文字/进度条左右边距 */

/* 第一行内容中心相对控制栏中心的 y 偏移（控制栏高 144 → 中心 72，按钮行中心 48） */
#define NP_ROW1_OFFSET    -24

/* 控制按钮图标字体（上一曲/下一曲 = 40px，为原 montserrat_28 的 1.4 倍） */
#define NP_ICON_FONT      (&np_icon_skip_font)
/* 播放按钮图标字体（58px，为原 montserrat_32 的 1.8 倍，突出播放键） */
#define NP_PLAY_ICON_FONT (&np_icon_play_font)

/* 页面数据刷新周期由共享 player_ticker 统一提供（见 player_ticker.h） */

/* 封面图渐显时长（ms）：滑动时立即隐藏，停在播放页时渐变显示 */
#define NP_COVER_FADE_MS  300

/* 播放页底色：深灰色（非纯黑），封面图渐隐时露出，与其它页面形成层次 */
#define NP_PAGE_BG_COLOR  0x1e1e1e

/* 标题栏/控制栏半透明黑背景透明度（75% ≈ 191/255）：封面隐约透出。
   LVGL 预定义透明度无 75% 档（70/80），直接用数值 */
#define NP_BARS_OPA       ((lv_opa_t)191)

/* 状态 */
static lv_obj_t *s_page         = NULL;  /* tab 页容器 */
static lv_obj_t *s_cover        = NULL;  /* 全屏封面图（本页子对象，滚动时隐藏、停止后渐显） */
static lv_obj_t *s_title_bar    = NULL;  /* 顶部标题栏 */
static lv_obj_t *s_control_bar  = NULL;  /* 底部控制栏 */
static lv_obj_t *s_title_label  = NULL;  /* 歌曲标题（放大字体，滚动） */
static lv_obj_t *s_cur_time     = NULL;  /* 当前播放时长 */
static lv_obj_t *s_total_time   = NULL;  /* 总时长 */
static lv_obj_t *s_play_icon    = NULL;  /* 播放/暂停按钮图标 */
static lv_obj_t *s_slider       = NULL;  /* 进度条（视觉条，高度 6px） */
static lv_obj_t *s_slider_touch = NULL;  /* 进度条触控层（透明，覆盖到屏幕底部） */

static uint32_t s_last_global   = 0xFFFFFFFFu; /* 上次显示的歌曲全局下标 */
static bool     s_ui_visible    = true;   /* 标题栏/控制栏可见性 */
static bool     s_slider_dragging = false; /* 进度条是否正在拖动 */
static int32_t  s_time_label_s   = -1;    /* 当前时间标签显示的秒数（-1=未知；
                                             拖动时每秒变化才重绘，避免每帧刷新） */

/* seek 之后的"显示保持"：松手 seek 是异步的（解码任务几十~一百 ms 后才真正
   生效），而本页每 500ms 才刷新一次。不保持的话，松手后第一帧可能先把滑块/
   时间弹回旧位置、下一帧再跳到目标（相对定位尤其明显）。
   >= 0 表示"等播放器位置追上该目标"，追上或超时后清除；切歌时立即清除。 */
static int32_t  s_seek_display_value = -1;
static int64_t  s_seek_display_us    = 0;
#define NP_SEEK_DISPLAY_HOLD_US  (1000 * 1000)   /* 最多保持 1s（防止卡在旧目标） */
#define NP_SEEK_DISPLAY_TOL_S    1               /* 位置差 ≤ 1s 视为已追上 */
#if NP_HIDE_COVER_ON_SCROLL
static bool     s_cover_visible = false;  /* 封面图当前可见状态（避免重复触发渐变） */
#endif
static bool     s_bars_opaque   = false;  /* 栏当前是否处于不透明纯黑状态（滚动中） */
static bool     s_scroll_anim_running = false; /* 松手后的吸附/惯性滚动动画是否在进行中 */

/* ------------------------------------------------------------------ */
/* 封面加载（后台任务，歌曲变化时异步读取 .npd + JPEG 解码）              */
/* ------------------------------------------------------------------ */

/* 封面任务栈 8KB：解码调用链较深（tjpgd JPEG 解码，460×460 帧缓冲落 PSRAM），
   并新增音频内嵌标签解析（ID3/FLAC/OGG 注释）和目录扫描（ca_folder_find
   自身有约 2KB 路径缓冲）。6KB 时代实测高水位约 3.8KB，8KB 留出标签解析余量。 */
#define COVER_TASK_STACK (8 * 1024)
#define COVER_TASK_PRIO  1      /* 低优先级：不抢音频解码（mp3 播放任务 6） */
#define COVER_TASK_CORE  1      /* 与音频同核但优先级低，空闲时才解码 */

static lv_img_dsc_t s_cover_img   = { 0 }; /* 当前显示的封面图（data 为分配内存） */
static bool         s_cover_owned = false; /* 当前封面是否由本模块分配（需释放） */
static now_playing_cover_cb_t s_cover_cb = NULL;    /* 封面变化通知（控制中心媒体卡用） */
static void        *s_cover_cb_ctx = NULL;
static volatile uint32_t s_pending_global = 0xFFFFFFFFu; /* 待加载封面的歌曲下标 */
static TaskHandle_t s_cover_task = NULL;   /* 封面加载任务句柄 */

/* 【封面首次加载延迟放行】now_playing_create() 建好任务后会立刻请求加载一次，
   而那次加载（song_meta_load + esp_jpeg）会与 app_ui_create 里 LVGL 对象的创建
   并行争抢内部 RAM，使"热点对象钉内部 RAM"的钉住量每次开机相差约 10KB、帧率
   随之抖动（见 ideas_and_exps/IRAM_AUDIT_LVGL9.md §13.3）。
   故首次加载先挂起，等 ui/app.c 的 app_ui_create() 跑完再放行
   （见 now_playing_enable_cover_load）；放行后切歌照常实时加载。 */
static volatile bool s_cover_load_enabled = false;

/* 请求加载指定歌曲的封面（LVGL 任务上下文调用；仅置标志 + 通知，不阻塞） */
static void cover_load_request(uint32_t global)
{
    s_pending_global = global;   /* 始终记录，放行时据此补发 */
    if (s_cover_task != NULL && s_cover_load_enabled) {
        xTaskNotifyGive(s_cover_task);
    }
}

/* 放行首次封面加载（由 ui/app.c 在 app_ui_create() 末尾调用；幂等） */
void now_playing_enable_cover_load(void)
{
    s_cover_load_enabled = true;
    /* 补发：创建任务时的首次请求（以及放行前的任何请求）都只记了 pending */
    if (s_cover_task != NULL && s_pending_global != 0xFFFFFFFFu) {
        xTaskNotifyGive(s_cover_task);
    }
}

const lv_image_dsc_t *now_playing_get_cover_dsc(void)
{
    return s_cover_owned ? &s_cover_img : default_cover_img();
}

void now_playing_set_cover_cb(now_playing_cover_cb_t cb, void *ctx)
{
    s_cover_cb = cb;
    s_cover_cb_ctx = ctx;
}

/* 封面加载任务：等待通知 → 读取 .npd / 内嵌封面 → JPEG 解码 → 持锁更新封面。
   路径在任务开头快照（player_controller 的路径缓冲会被后续切歌覆盖）；
   解码完成后校验"当前歌曲未变"才应用，避免快速切歌显示错封面。
   ⚠ Bug 20 修复：本任务自带完整的 .npd 解析结果（song_meta_t 含标题/
   副标题），在换封面的同一时机把标题/副标题标签纠正为元数据——UI 侧
   500ms 轮询（np_refresh_cb）切歌瞬间可能恰在 player_controller 读 .npd
   的阻塞窗口内，读到"新歌 + 空元数据"快照并把标题一次性写成 fallback
   （文件名/目录名）且之后不再刷新；封面由本任务独立加载不受该窗口影响，
   因此"封面解码完成"正好是"元数据必已就绪"的可靠时机，借此把标题收回
   正确值（无该字段时回退文件名/目录名）。 */
static void cover_load_task(void *arg)
{
    (void)arg;
    char path[512];
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint32_t target = s_pending_global;

        const char *cur = player_controller_get_current_path();
        if (cur == NULL || cur[0] == '\0') {
            continue;
        }
        snprintf(path, sizeof(path), "%s", cur);

        mem_trace_log("cover:req");
        song_meta_t meta;
        if (song_meta_load(path, &meta) != ESP_OK) {
            song_meta_free(&meta);   /* 保证 meta 全零，便于下面补封面 */
        }
        /* .npd 不存在或没带封面时，退回音频内嵌封面 / 同目录封面图片 */
        if (meta.jpeg_data == NULL || meta.jpeg_len == 0) {
            uint8_t *art = NULL;
            uint32_t art_len = 0;
            if (cover_art_find(path, &art, &art_len) == ESP_OK) {
                meta.jpeg_data = art;
                meta.jpeg_len = art_len;
            }
        }
        mem_trace_log("cover:meta_loaded");

        /* 解码前先校验歌曲未变（快速切歌时省掉无谓的解码） */
        player_controller_status_t st;
        player_controller_get_status(&st);
        if (st.cur_global != target) {
            song_meta_free(&meta);
            continue;
        }

        /* 解码封面：按屏幕尺寸等比缩放，保证整张图完整显示（不裁切）。
           .npd 无封面数据则跳过，走默认封面 */
        lv_img_dsc_t img = { 0 };
        bool have_cover = false;
        if (meta.jpeg_data != NULL && meta.jpeg_len > 0 &&
            cover_jpeg_decode_fit(meta.jpeg_data, meta.jpeg_len,
                                  EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES,
                                  &img) == ESP_OK) {
            have_cover = true;
        }
        mem_trace_log("cover:decoded");

        /* 解码完成：再确认一次还是这首歌才应用（解码 100~300ms 内可能又切歌） */
        player_controller_get_status(&st);
        if (st.cur_global != target) {
            if (have_cover) {
                cover_jpeg_free(&img);
            }
            song_meta_free(&meta);
            continue;
        }

        /* 标题：meta 优先，无则回退文件名（st 已校验为新歌）；显示时去除音频扩展名 */
        char title_buf[sizeof(st.song_name)];
        playlist_song_display_name((meta.title != NULL && meta.title[0] != '\0')
                                   ? meta.title : st.song_name,
                                   title_buf, sizeof(title_buf));
        const char *title = title_buf;

        lvgl_port_lock(-1);
        /* 换封面：成功用解码图（含释放上一首封面），无封面/解码失败回默认 */
        if (have_cover) {
            if (s_cover_owned) {
                cover_jpeg_free(&s_cover_img);
            }
            s_cover_img = img;
            s_cover_owned = true;
        } else {
            if (s_cover_owned) {
                cover_jpeg_free(&s_cover_img);
                s_cover_owned = false;
            }
        }
        if (s_cover != NULL) {
            if (have_cover) {
                lv_img_set_src(s_cover, &s_cover_img);
            } else {
                lv_img_set_src(s_cover, default_cover_img());
            }
        }
        /* Bug 20：换封面同一时机补写标题/副标题（见函数头注释）。
           用 global_style_marquee_set_text：内容与刚才写入的相同则不动，
           不会把已经起步的跑马灯又打回起点 */
        if (s_title_label != NULL) {
            global_style_marquee_set_text(s_title_label, title);
        }
        /* 通知外部（控制中心媒体卡）封面已更新；回调在持有 LVGL 锁时调用，
           回调内可直接操作 LVGL 对象，禁止再次 lvgl_port_lock */
        if (s_cover_cb != NULL) {
            s_cover_cb(s_cover_cb_ctx);
        }
        lvgl_port_unlock();
        mem_trace_log("cover:applied");

        song_meta_free(&meta);
    }
}

/* ------------------------------------------------------------------ */
/* 内部工具                                                             */
/* ------------------------------------------------------------------ */

/* 创建可滚动的跑马灯 label（超长文本滚动；非当前页时由外部关闭）。
   滚动节奏（起始延迟/轮数/轮间停顿）由 core/ui/global_style 统一管理：
   创建后挂一次，之后改文本一律走 global_style_marquee_set_text()
   （内容没变就不动，避免"封面补写标题"把刚起步的跑马灯又打回起点） */
static lv_obj_t *np_make_marquee_label(lv_obj_t *parent, const char *text,
                                       const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, color, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(lbl, LV_PCT(100));
    global_style_marquee_attach(lbl);
    return lbl;
}

/* 创建控制按钮（图标按钮）：无阴影、无背景色，仅按下时显示颜色反馈。
   label_out 可选：返回图标 label 句柄（用于播放/暂停图标切换），不需要传 NULL */
static lv_obj_t *np_make_icon_btn(lv_obj_t *parent, const char *icon,
                                  lv_event_cb_t cb, lv_obj_t **label_out)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_remove_style_all(btn);          /* 去掉默认样式（阴影/背景/边框） */
    lv_obj_set_size(btn, NP_BTN_W, NP_BTN_H);
    /* 默认透明；按下时灰色半透明反馈 */
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(btn, lv_palette_main(LV_PALETTE_GREY), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_40, LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, icon);
    lv_obj_set_style_text_font(lbl, NP_ICON_FONT, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_obj_center(lbl);

    if (label_out != NULL) {
        *label_out = lbl;
    }
    return btn;
}

/* 前向声明：设置栏背景不透明度（定义在后面的"栏背景不透明度"一节）。
   np_set_ui_visible 需要在切换显隐时同步设置背景不透明度 */
static void np_set_bars_bg_opa(lv_opa_t target, bool animated);

/* 设置标题栏/控制栏可见性（点击封面切换）；顶部状态栏同步透明/恢复
   （状态栏保留触摸事件，通知栏下拉不受影响）。
   ⚠ 显隐与背景不透明度必须**一起**变更：只改 HIDDEN 标志而留下"全透明"
   的背景，会让栏在下次复现时不可见（历史 bug：隐藏态下滑动页面再回到
   播放页，SCROLL_END 把栏背景改成全透明，之后点击封面使栏复现时
   控制栏就是全透明的，见 DONE_PLANS.md 第 15 点 / FUTURE_PLAN.md 第 37 点）。 */
static void np_set_ui_visible(bool visible)
{
    s_ui_visible = visible;
    if (visible) {
        lv_obj_clear_flag(s_title_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_control_bar, LV_OBJ_FLAG_HIDDEN);
        np_set_bars_bg_opa(NP_BARS_OPA, false);          /* 恢复半透明黑 */
    } else {
        lv_obj_add_flag(s_title_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_control_bar, LV_OBJ_FLAG_HIDDEN);
        np_set_bars_bg_opa(LV_OPA_TRANSP, false);        /* 隐藏时同步透明 */
    }
    app_status_set_ui_visible(visible);
    /* 歌词层只在控制器隐藏时出现；显隐变化同步给歌词模块（30ms 内执行淡入/淡出） */
    now_playing_lyrics_set_bars_visible(visible);
}

/* 强制恢复标题栏/控制栏显示（离开正在播放页时由 main_ui 调用；
   与 np_set_ui_visible 的区别：不联动状态栏，状态栏由调用方单独恢复） */
void now_playing_force_show_ui(void)
{
    bool was_hidden = !s_ui_visible;
    s_ui_visible = true;
    if (s_title_bar != NULL) {
        lv_obj_clear_flag(s_title_bar, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_control_bar != NULL) {
        lv_obj_clear_flag(s_control_bar, LV_OBJ_FLAG_HIDDEN);
    }
    /* 栏此前隐藏时背景已被同步置为全透明（见 np_set_ui_visible），
       这里一并恢复半透明黑，避免出现"已显示但看不见"的栏。
       ⚠ 栏此前已显示时**不动**背景：本函数由 main_tabs_sync 在
       VALUE_CHANGED 时调用，而该事件早于惯性滚动动画结束（见 main_ui.c），
       此时背景必须是滚动期间的不透明纯黑，否则惯性滚动中会退回 alpha 混合。 */
    if (was_hidden) {
        np_set_bars_bg_opa(NP_BARS_OPA, false);
    }
    /* 控制器已显示：歌词层应隐藏（若是被强制叫回来的） */
    now_playing_lyrics_set_bars_visible(true);
}

/* 播放页挂机自动隐藏标题栏/控制栏（秒）：用户无操作（按键/触摸）超过该
   时长，自动执行"点击封面隐藏"的同样效果。复用 power_service 的空闲计时
   （与自动息屏同一计时源），由本页自己的 lv_timer 每 1s 检查一次；
   LVGL 挂起（息屏）时 timer 不运行，恢复后继续，无副作用。 */
#define NP_AUTO_HIDE_IDLE_S  10

/* 挂机自动隐藏检查（LVGL 任务上下文，每 1s）：
   - 仅正在播放页（tab 2）且标题栏/控制栏当前可见时执行；
   - 拖动进度条中不算"挂机"（用户在操作），跳过；
   - 空闲达到 NP_AUTO_HIDE_IDLE_S 秒 → 隐藏（与点击封面效果一致）。 */
static void np_auto_hide_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_ui_visible) {
        return;                    /* 已隐藏（用户点击隐藏过），不重复处理 */
    }
    if (s_slider_dragging) {
        return;                    /* 正在拖进度条：不算挂机 */
    }
    if (main_ui_get_current_tab() != 2) {
        return;                    /* 不在正在播放页 */
    }
    if (power_service_get_idle_sec() >= NP_AUTO_HIDE_IDLE_S) {
        ESP_LOGI(TAG, "idle %d s on now playing, auto hide bars",
                 NP_AUTO_HIDE_IDLE_S);
        np_set_ui_visible(false);
    }
}

/* ------------------------------------------------------------------ */
/* 交互回调                                                             */
/* ------------------------------------------------------------------ */

/* 点击封面：切换标题栏/控制栏显示与隐藏 */
static void cover_click_cb(lv_event_t *e)
{
    (void)e;
    np_set_ui_visible(!s_ui_visible);
}

/* 点击标题栏：播放列表更新为正在播放的目录，并带动画跳转到播放列表页 */
static void title_bar_click_cb(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "title bar clicked, go to playlist");
    playlist_page_show_current();
    main_ui_switch_tab_anim(1);
}

/* 控制按钮 */
static void prev_btn_cb(lv_event_t *e)
{
    (void)e;
    player_controller_prev();
    sleep_timer_note_activity();   /* 切歌属于"用户动作"：清醒感知加时 */
}

static void play_btn_cb(lv_event_t *e)
{
    (void)e;
    player_controller_toggle();
    sleep_timer_note_activity();   /* 播放/暂停属于"用户动作"：清醒感知加时 */
}

static void next_btn_cb(lv_event_t *e)
{
    (void)e;
    player_controller_next();
    sleep_timer_note_activity();   /* 切歌属于"用户动作"：清醒感知加时 */
}

/* 时间标签更新：拖动事件里要**实时**调用（不等 500ms 的 player_ticker），
   定义在下方"周期刷新"段；这里先声明。 */
static void np_format_time(char *buf, size_t size, uint32_t sec);
static void np_time_label_set(int32_t sec);

/* 进度条交互（事件全部来自控制栏里的透明触控层；视觉滑块 s_slider 只负责显示）：
   - 绝对定位（默认）：手指 x → 时间线性映射，按下即把滑块移到该处，松手才 seek；
   - 相对定位：按下**不改变位置**，以当前播放位置为基准，按手指水平位移改变目标
     （滑过整条进度条 = NP_SLIDER_REL_SPAN_S = 2 分钟），松手才 seek。
     适合长音频微调：不会因为手指偏一点就跳到别处。

   历史（为什么不用 lv_slider 自己的拖动）：
   - LVGL 9 的 lv_slider 只在 PRESSING 里、且位移超过 scroll_limit（默认 10px）
     才重算控件值；松手帧还会按抬手坐标再算一次（触摸端口若上报 (0,0) 就会
     seek 到 0）。8.4 → 9.4 升级后本页 seek 曾因此完全失效。
   - lv_slider 的命中测试只认滑块圆点附近的扩展区，而视觉条只有 6px 高：让它
     直接接事件时触控区既窄又容易漏给 tabview（横向拖动变翻页）。现在把它设成
     CLICKABLE=false、由透明触控层接管，目标位置也完全由本文件计算，
     不再依赖控件内部状态。 */
static int32_t s_slider_drag_value = 0;   /* 交互过程中最后一次算出的目标位置（秒） */
static bool    s_slider_moved = false;    /* 本次交互手指是否已移出拖动判定阈值 */
static lv_point_t s_slider_press_point = { 0, 0 };  /* 本次交互的按下点（屏幕坐标） */
static int32_t s_slider_press_value = 0;  /* 相对定位：按下时的播放位置（秒，增量基准） */
static int32_t s_slider_press_duration = 0; /* 相对定位：按下时的总时长（秒，钳位用） */

/* "算不算拖动"的位移阈值（px）：与 LVGL 默认 scroll_limit 一致。
   相对定位在阈值内按"点击"处理（不改变位置），避免手指轻微抖动就改位置。 */
#define NP_SLIDER_DRAG_PX  10

/* 相对定位：滑过**整条进度条轨道宽度**对应的时间跨度（秒）。
   用户要求"一屏的距离是 2 分钟"——进度条左右各留 20px 边距、轨道几乎占满
   一屏，故按轨道全宽取 120 秒，从最左滑到最右正好 2 分钟。 */
#define NP_SLIDER_REL_SPAN_S  120

/* 取按下点对应的时间（秒）：与 LVGL 滑块内部同一套线性映射。
   坐标取控件绝对 coords + LV_PART_MAIN 的左右 padding（本页 padding 为 0，
   但按公式取用可保证换样式后依然对齐）；结果按歌曲总时长钳制，兜底
   "控件范围还没被 player_ticker 刷成 0..总时长"的极早期交互。 */
static int32_t slider_time_from_point(lv_obj_t *slider, int32_t px)
{
    player_controller_status_t st;
    player_controller_get_status(&st);

    lv_area_t coords;
    lv_obj_get_coords(slider, &coords);

    const int32_t bg_left = lv_obj_get_style_pad_left(slider, LV_PART_MAIN);
    const int32_t bg_right = lv_obj_get_style_pad_right(slider, LV_PART_MAIN);
    const int32_t indic_w = lv_obj_get_width(slider) - bg_left - bg_right;
    const int32_t range = lv_slider_get_max_value(slider) - lv_slider_get_min_value(slider);

    int32_t v;
    if (indic_w <= 0 || range <= 0) {
        v = 0;
    } else {
        /* 与 lv_slider.c 的 update_knob_pos() 完全一致：
           new = (p.x - (x1 + pad_left)) * range / indic_w + min（四舍五入） */
        v = (px - (coords.x1 + bg_left));
        v = (v * range + indic_w / 2) / indic_w + lv_slider_get_min_value(slider);
    }

    if (v < 0) {
        v = 0;
    }
    if (st.duration_s > 0 && v > (int32_t)st.duration_s) {
        v = (int32_t)st.duration_s;
    }
    return v;
}

/* 进度条轨道可用宽度（px）：与 LVGL 的 indic_w 同一算法。
   ⚠ 兜底返回 1，避免相对定位换算除零（正常宽度 400+）。 */
static int32_t slider_track_width(lv_obj_t *slider)
{
    const int32_t w = lv_obj_get_width(slider)
                    - lv_obj_get_style_pad_left(slider, LV_PART_MAIN)
                    - lv_obj_get_style_pad_right(slider, LV_PART_MAIN);
    return (w > 0) ? w : 1;
}

/* 相对定位：按下位置 + 手指水平位移 → 目标秒数。
   位移按"整条轨道 = NP_SLIDER_REL_SPAN_S 秒"线性换算（四舍五入），
   再按歌曲总时长钳制到 [0, duration]。
   ⚠ 时长由调用方传入（按下时取一次），拖动中不必每帧读播放器状态
   （get_status 要拷 ~1KB 快照并格式化 4 个字符串）。 */
static int32_t slider_time_from_delta(lv_obj_t *slider, int32_t dx,
                                      int32_t duration_s)
{
    const int32_t track = slider_track_width(slider);
    /* 四舍五入（负位移向负方向取整），避免整数除法累积偏小 */
    const int32_t half = track / 2;
    const int32_t delta = (dx * NP_SLIDER_REL_SPAN_S
                           + (dx >= 0 ? half : -half)) / track;
    int32_t v = s_slider_press_value + delta;

    if (v < 0) {
        v = 0;
    }
    if (duration_s > 0 && v > duration_s) {
        v = duration_s;
    }
    return v;
}

static void slider_event_cb(lv_event_t *e)
{
    /* ⚠ 事件来自"触控层"（s_slider_touch，覆盖进度条到屏幕底部的透明对象），
       不是视觉滑块本身：几何取值 / 改值一律用 s_slider（视觉条），
       两者宽度和 x 相同（见 now_playing_create 的说明）。 */
    lv_obj_t *slider = s_slider;
    lv_event_code_t code = lv_event_get_code(e);
    /* 模式在每次交互开始时读取（设置页切换后下一次拖动即生效） */
    const bool relative =
        (config_store_get_seek_mode() == CONFIG_STORE_SEEK_MODE_RELATIVE);

    if (code == LV_EVENT_PRESSED) {
        s_slider_dragging = true;
        s_slider_moved = false;
        /* ⚠ 用绝对屏幕坐标（lv_indev_get_point 的原值），不要在控件上做
           transform：本文件按"控件绝对 coords + padding"换算，两者必须同一坐标系 */
        lv_indev_t *indev = lv_indev_get_act();
        if (indev != NULL) {
            lv_indev_get_point(indev, &s_slider_press_point);
        } else {
            s_slider_press_point.x = 0;
            s_slider_press_point.y = 0;
        }

        if (relative) {
            /* 相对定位：按下不改位置，记下当前播放位置作为增量基准 */
            player_controller_status_t st;
            player_controller_get_status(&st);
            s_slider_press_value = (int32_t)st.position_s;
            s_slider_press_duration = (int32_t)st.duration_s;
            s_slider_drag_value = s_slider_press_value;
        } else {
            /* 绝对定位：按下即把滑块移到按下的 x（点哪跳哪），松手才 seek */
            s_slider_drag_value = slider_time_from_point(slider, s_slider_press_point.x);
            lv_slider_set_value(slider, s_slider_drag_value, LV_ANIM_OFF);
            np_time_label_set(s_slider_drag_value);
        }
    } else if (code == LV_EVENT_PRESSING) {
        /* 触控层不经过 lv_slider 内部拖动逻辑，目标位置全部由这里计算并写回，
           所以绝对/相对两种模式都能每帧实时跟手（时间数字同步刷新）。 */
        lv_indev_t *indev = lv_indev_get_act();
        lv_point_t p = { 0, 0 };
        if (indev != NULL) {
            lv_indev_get_point(indev, &p);
        }
        const int32_t dx = p.x - s_slider_press_point.x;

        if (relative) {
            /* 相对定位只关心水平位移：竖直滑动（误触/想滚动页面）不算拖动，
               否则会拿"当前播放位置"做一次无意义的 seek */
            if (abs(dx) > NP_SLIDER_DRAG_PX) {
                s_slider_moved = true;
            }
            if (s_slider_moved) {
                s_slider_drag_value =
                    slider_time_from_delta(slider, dx, s_slider_press_duration);
                lv_slider_set_value(slider, s_slider_drag_value, LV_ANIM_OFF);
                np_time_label_set(s_slider_drag_value);
            }
        } else {
            /* 绝对定位：按当前手指 x 连续换算（拖动/点击都跟手） */
            s_slider_drag_value = slider_time_from_point(slider, p.x);
            lv_slider_set_value(slider, s_slider_drag_value, LV_ANIM_OFF);
            np_time_label_set(s_slider_drag_value);
        }
    } else if (code == LV_EVENT_RELEASED) {
        s_slider_dragging = false;
        if (relative) {
            if (s_slider_moved) {
                /* 把滑块钉在目标上再 seek；下一 tick 会刷回真实播放位置 */
                lv_slider_set_value(slider, s_slider_drag_value, LV_ANIM_OFF);
                s_seek_display_value = s_slider_drag_value;
                s_seek_display_us = esp_timer_get_time();
                player_controller_seek((uint32_t)s_slider_drag_value);
                ESP_LOGI(TAG, "seek (relative) to %d s", (int)s_slider_drag_value);
                sleep_timer_note_activity();   /* seek 属于"用户动作"：清醒感知加时 */
            } else {
                /* 纯点击：相对定位没有位移就没有变化，滑块回到当前位置 */
                lv_slider_set_value(slider, s_slider_press_value, LV_ANIM_OFF);
            }
        } else {
            /* ⚠ 不在这里读 lv_slider_get_value()：统一用交互过程中算好的目标值 */
            s_seek_display_value = s_slider_drag_value;
            s_seek_display_us = esp_timer_get_time();
            player_controller_seek((uint32_t)s_slider_drag_value);
            ESP_LOGI(TAG, "seek to %d s", (int)s_slider_drag_value);
            sleep_timer_note_activity();   /* seek 属于"用户动作"：清醒感知加时 */
        }
    } else if (code == LV_EVENT_PRESS_LOST) {
        /* 手势被别的滚动抢走（理论上触控层不会，兜底）：取消本次拖动、不 seek，
           把滑块与时间标签还给真实播放位置，避免 s_slider_dragging 卡在 true
           导致进度条再也不跟随播放。 */
        s_slider_dragging = false;
        player_controller_status_t st;
        player_controller_get_status(&st);
        lv_slider_set_value(slider, (int32_t)st.position_s, LV_ANIM_OFF);
        np_time_label_set((int32_t)st.position_s);
    }
}

/* ------------------------------------------------------------------ */
/* 周期刷新                                                             */
/* ------------------------------------------------------------------ */

/* 把秒数格式化为 m:ss */
static void np_format_time(char *buf, size_t size, uint32_t sec)
{
    snprintf(buf, size, "%u:%02u", (unsigned)(sec / 60), (unsigned)(sec % 60));
}

/* 更新"当前时间"标签（拖动时由 slider_event_cb 每帧调用，实现实时跟手；
   周期刷新也走这里）。秒数没变就直接返回，避免无意义的重绘。 */
static void np_time_label_set(int32_t sec)
{
    if (sec < 0) {
        sec = 0;
    }
    if (sec == s_time_label_s) {
        return;
    }
    s_time_label_s = sec;
    char buf[16];
    np_format_time(buf, sizeof(buf), (uint32_t)sec);
    lv_label_set_text(s_cur_time, buf);
}

/* 周期刷新：歌曲/时长/进度/播放状态（由共享 player_ticker 周期调用，
   进度/时长属连续变化每 tick 直接刷新；标题等离散变化对比旧值再刷） */
static void np_refresh_cb(const player_controller_status_t *st, void *ctx)
{
    (void)ctx;

    /* 歌曲变化时更新标题/副标题（跑马灯按全局节奏重新开始），
       并异步加载新歌曲的封面（后台任务读 .npd + JPEG 解码） */
    if (st->cur_global != s_last_global) {
        s_last_global = st->cur_global;
        s_seek_display_value = -1;   /* 切歌：seek 目标保持立即作废 */
        char title_buf[sizeof(st->song_name)];
        playlist_song_display_name(st->title, title_buf, sizeof(title_buf));
        global_style_marquee_set_text(s_title_label, title_buf);
        ESP_LOGI(TAG, "now playing: %s", title_buf);
        cover_load_request(st->cur_global);
    }

    /* 进度条与当前时间要显示的秒数：
       1. 拖动中 = 本次交互的目标（相对定位实时跟手）；
       2. seek 刚结束 = seek 目标（等解码任务追上，避免滑块弹回旧位置）；
       3. 其余 = 真实播放位置。 */
    int32_t shown_s = (int32_t)st->position_s;
    if (s_seek_display_value >= 0) {
        if (abs(shown_s - s_seek_display_value) <= NP_SEEK_DISPLAY_TOL_S ||
            (esp_timer_get_time() - s_seek_display_us) > NP_SEEK_DISPLAY_HOLD_US) {
            s_seek_display_value = -1;   /* 已追上或超时：恢复正常跟随 */
        } else {
            shown_s = s_seek_display_value;
        }
    }
    if (s_slider_dragging) {
        shown_s = s_slider_drag_value;
    }
    if (shown_s < 0) {
        shown_s = 0;
    }

    /* 时长 */
    char buf[16];
    np_time_label_set(shown_s);
    np_format_time(buf, sizeof(buf), st->duration_s);
    lv_label_set_text(s_total_time, buf);

    /* 进度条（非拖动时跟随显示位置：真实位置或 seek 目标） */
    if (!s_slider_dragging) {
        if (st->duration_s > 0) {
            lv_slider_set_range(s_slider, 0, (int32_t)st->duration_s);
            lv_slider_set_value(s_slider, shown_s, LV_ANIM_OFF);
        } else {
            lv_slider_set_value(s_slider, 0, LV_ANIM_OFF);
        }
    }

    /* 播放/暂停图标 */
    const char *icon = (st->playing == MP3_STATE_PLAYING)
                       ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
    if (strcmp(lv_label_get_text(s_play_icon), icon) != 0) {
        lv_label_set_text(s_play_icon, icon);
    }
}

/* ------------------------------------------------------------------ */
/* 封面图隐藏/渐显 + 栏背景不透明度（滚动时省带宽优化）                   */
/* ------------------------------------------------------------------ */

#if NP_HIDE_COVER_ON_SCROLL
/* 封面图透明度动画回调（仅隐藏封面模式使用） */
static void cover_opa_anim_cb(void *var, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}
#endif

/* 栏（标题栏/控制栏）背景不透明度动画回调：var = 栏对象 */
static void bar_bg_opa_anim_cb(void *var, int32_t value)
{
    lv_obj_set_style_bg_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

/* 设置标题栏/控制栏背景不透明度：
   - animated=true：渐变到目标值（滚动停止后恢复半透明）；
   - animated=false：立即设置（滚动开始时直接不透明纯黑，
     滚动期间栏不参与 alpha 混合，减少渲染开销）。 */
static void np_set_bars_bg_opa(lv_opa_t target, bool animated)
{
    lv_obj_t *bars[] = { s_title_bar, s_control_bar };
    for (size_t i = 0; i < sizeof(bars) / sizeof(bars[0]); i++) {
        lv_obj_t *bar = bars[i];
        if (bar == NULL) {
            continue;
        }
        if (!animated) {
            lv_anim_del(bar, bar_bg_opa_anim_cb);
            lv_obj_set_style_bg_opa(bar, target, 0);
            continue;
        }
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, bar);
        lv_anim_set_exec_cb(&a, bar_bg_opa_anim_cb);
        lv_anim_set_values(&a, (int32_t)lv_obj_get_style_bg_opa(bar, 0), target);
        lv_anim_set_time(&a, NP_COVER_FADE_MS);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
        lv_anim_start(&a);
    }
}

/* 滚动开始：标题栏/控制栏/状态栏立即不透明纯黑（滚动期间不做 alpha 混合，
   省带宽；封面按 NP_HIDE_COVER_ON_SCROLL 决定是否同时立即隐藏）。
   ⚠ 先恢复显隐、再改透明度：栏被用户点击封面/挂机自动隐藏时处于
   "隐藏 + 全透明"状态，若此时只把透明度改成不透明，滚动结束后会停留在
   "已显示但全透明"的不一致状态（透明度在滑动开始时改、强制显示在页码
   变化时才发生，两者时机不一致 → 控制栏变全透明的 bug，见
   FUTURE_PLAN.md 第 37 点）。这里在滚动开始时就把栏显示出来，
   彻底避免"隐藏状态下滑动"这一触发场景。
   s_bars_opaque 防抖：SCROLL_BEGIN 可能多次到达，只在状态变化时执行。 */
static void np_on_scroll_begin(void)
{
    if (!s_ui_visible) {
        /* 恢复标题栏/控制栏 + 顶部状态栏显示（背景回到半透明，
           紧接着的 np_set_bars_bg_opa(COVER) 会覆盖为不透明纯黑） */
        np_set_ui_visible(true);
    }
    if (!s_bars_opaque) {
        s_bars_opaque = true;
        np_set_bars_bg_opa(LV_OPA_COVER, false);
        app_status_set_bg_opa(LV_OPA_COVER, false);
    }
#if NP_HIDE_COVER_ON_SCROLL
    if (s_cover_visible) {
        /* 封面立即隐藏（无动画） */
        s_cover_visible = false;
        lv_anim_del(s_cover, cover_opa_anim_cb);
        lv_obj_set_style_opa(s_cover, LV_OPA_TRANSP, 0);
    }
#endif
}

/* 滚动完全停止且停在播放页：封面渐显（可选）+ 栏渐变回半透明
   （栏被用户隐藏时则渐变回全透明）。同样带防抖。 */
static void np_on_scroll_end(void)
{
#if NP_HIDE_COVER_ON_SCROLL
    if (!s_cover_visible) {
        /* 封面 0.3s 渐变显示 */
        s_cover_visible = true;
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_cover);
        lv_anim_set_exec_cb(&a, cover_opa_anim_cb);
        lv_anim_set_values(&a, (int32_t)lv_obj_get_style_opa(s_cover, 0),
                           LV_OPA_COVER);
        lv_anim_set_time(&a, NP_COVER_FADE_MS);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
        lv_anim_start(&a);
    }
#endif
    if (s_bars_opaque) {
        s_bars_opaque = false;
        lv_opa_t bar_opa = s_ui_visible ? NP_BARS_OPA : LV_OPA_TRANSP;
        np_set_bars_bg_opa(bar_opa, true);
        app_status_set_bg_opa(bar_opa, true);
    }
}

/* tabview 内容容器滚动事件：
   - SCROLL_BEGIN：开始滑动 → 栏立即不透明纯黑（NP_HIDE_COVER_ON_SCROLL=1 时
     封面同时立即隐藏）；
   - SCROLL_END：滚动完全停止且停在正在播放页（tab 2）→ 栏渐变回半透明
     （NP_HIDE_COVER_ON_SCROLL=1 时封面同步渐显）。
   ⚠ 关键：松手时 lv_tabview 内部会先发出一次 SCROLL_END（事件参数=indev，
   此时吸附/惯性滚动动画才刚开始），随后动画真正完成时再发一次
   （事件参数=NULL）。因此：
   - SCROLL_BEGIN 参数非 NULL 表示滚动动画开始（置 s_scroll_anim_running）；
   - SCROLL_END 参数为 NULL 才代表滚动动画完成；
   - 仅在 s_scroll_anim_running==false 时执行恢复，保证渐变发生在滚动完全
     停止后，不在惯性滚动动画中开始（否则动画卡顿）；
   - 与 lv_tabview 内部一致地忽略"手指仍按下"的收尾 SCROLL_END。 */
static void np_scroll_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *cont = lv_event_get_target(e);

    if (code == LV_EVENT_SCROLL_BEGIN) {
        if (lv_event_get_param(e) != NULL) {
            /* 滚动动画（松手后的吸附/惯性）开始 */
            s_scroll_anim_running = true;
        }
        np_on_scroll_begin();
    } else if (code == LV_EVENT_SCROLL_END) {
        lv_indev_t *indev = lv_indev_get_act();
        /* v9 的 lv_indev_t 是不透明类型，按下状态要走 lv_indev_get_state()
           （v8 时代直接读 indev->proc.state） */
        if (indev != NULL && lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
            return;   /* 手指未抬起（新一轮拖拽中旧动画的收尾），忽略 */
        }
        if (lv_event_get_param(e) == NULL) {
            /* 滚动动画完成/程序化滚动结束：滚动已真正停止 */
            s_scroll_anim_running = false;
        }
        if (!s_scroll_anim_running &&
            lv_tabview_get_tab_act(lv_obj_get_parent(cont)) == 2) {
            np_on_scroll_end();
        }
    }
}

/* ------------------------------------------------------------------ */
/* 页面创建                                                             */
/* ------------------------------------------------------------------ */

lv_obj_t *now_playing_create(lv_obj_t *tv)
{
    s_page = lv_tabview_add_tab(tv, "");
    ui_page_style(s_page);
    /* 播放页底色：深灰色而非纯黑（封面图渐隐时露出，增加层次感） */
    lv_obj_set_style_bg_color(s_page, lv_color_hex(NP_PAGE_BG_COLOR), 0);

    /* 封面图：全屏 460x460，点击切换标题栏/控制栏显示。
       NP_HIDE_COVER_ON_SCROLL=1 时初始透明度 0（隐藏），首次停在播放页时
       渐显、滑动时立即隐藏；=0 时始终显示 */
    s_cover = lv_img_create(s_page);
    lv_img_set_src(s_cover, default_cover_img());
    /* 内嵌/目录封面在解码阶段已等比缩放到屏幕以内（cover_jpeg_decode_fit），
       这里只需居中：图正好装满时铺满全屏，比例不同时短边方向留出页面底色，
       不再像以前那样把大于屏幕的图居中裁掉一部分 */
    lv_image_set_inner_align(s_cover, LV_IMAGE_ALIGN_CENTER);
    lv_obj_set_size(s_cover, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES);
    lv_obj_set_pos(s_cover, 0, 0);
#if NP_HIDE_COVER_ON_SCROLL
    lv_obj_set_style_opa(s_cover, LV_OPA_TRANSP, 0);
#endif
    lv_obj_add_flag(s_cover, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_cover, cover_click_cb, LV_EVENT_CLICKED, NULL);

    /* 歌词层：位于封面之上、标题栏/控制栏之下。初始全透明；控制器隐藏且
       亮屏时由模块自己的 30ms timer 淡入。不可点击（点击穿透到封面）。 */
    now_playing_lyrics_create(s_page);

    /* 监听 tabview 内容容器滚动：滚动开始隐藏封面+栏纯黑，停在播放页恢复 */
    lv_obj_t *cont = lv_tabview_get_content(tv);
    lv_obj_add_event_cb(cont, np_scroll_event_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(cont, np_scroll_event_cb, LV_EVENT_SCROLL_END, NULL);

    /* 顶部标题栏：25% 半透明黑，位于状态栏下方；点击跳转到播放列表 */
    s_title_bar = lv_obj_create(s_page);
    lv_obj_set_size(s_title_bar, EXAMPLE_LCD_H_RES, NP_TITLE_BAR_H);
    lv_obj_set_pos(s_title_bar, 0, UI_STATUS_BAR_H);
    lv_obj_set_style_bg_color(s_title_bar, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_title_bar, NP_BARS_OPA, 0);
    lv_obj_set_style_border_width(s_title_bar, 0, 0);
    lv_obj_set_style_radius(s_title_bar, 0, 0);   /* 无圆角 */
    lv_obj_set_style_pad_left(s_title_bar, 16, 0);
    lv_obj_set_style_pad_right(s_title_bar, 16, 0);
    lv_obj_set_style_pad_top(s_title_bar, 0, 0);
    lv_obj_set_style_pad_bottom(s_title_bar, 0, 0);
    lv_obj_clear_flag(s_title_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_title_bar, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(s_title_bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_title_bar, title_bar_click_cb, LV_EVENT_CLICKED, NULL);

    /* 歌曲标题：系统字体放大 40%，滚动；不显示目录名和扩展名 */
    player_controller_status_t st;
    player_controller_get_status(&st);
    char title_buf[sizeof(st.song_name)];
    playlist_song_display_name(st.title[0] ? st.title : st.song_name,
                               title_buf, sizeof(title_buf));
    s_title_label = np_make_marquee_label(s_title_bar, title_buf,
                                          UI_SYSTEM_FONT, lv_color_white());
    lv_obj_set_width(s_title_label, NP_TITLE_LOGICAL_W);
    lv_obj_set_style_transform_scale_x(s_title_label, NP_TITLE_SCALE, 0);
    lv_obj_set_style_transform_scale_y(s_title_label, NP_TITLE_SCALE, 0);
    lv_obj_set_style_transform_pivot_x(s_title_label, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_title_label, 0, 0);
    lv_obj_set_pos(s_title_label, 0, NP_TITLE_Y);

    /* 底部控制栏：25% 半透明黑 */
    s_control_bar = lv_obj_create(s_page);
    lv_obj_set_size(s_control_bar, EXAMPLE_LCD_H_RES, NP_CONTROL_BAR_H);
    lv_obj_set_pos(s_control_bar, 0,
                   EXAMPLE_LCD_V_RES - NP_CONTROL_BAR_H);
    lv_obj_set_style_bg_color(s_control_bar, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_control_bar, NP_BARS_OPA, 0);
    lv_obj_set_style_border_width(s_control_bar, 0, 0);
    lv_obj_set_style_radius(s_control_bar, 0, 0);   /* 无圆角 */
    lv_obj_set_style_pad_all(s_control_bar, 0, 0);
    lv_obj_clear_flag(s_control_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_control_bar, LV_SCROLLBAR_MODE_OFF);

    /* 进度条触控层（**先创建 = 位于按钮/滑块下层**）：
       透明一块，横向铺满屏幕、纵向从按钮行底部（NP_SLIDER_TOUCH_TOP）一直铺到
       屏幕最底部。所有拖动/点击事件都挂在它上面：
       - 视觉滑块只有 6px 高，直接当触控区太难按（lv_slider 的命中测试还只认
         滑块圆点附近，点轨道无效）；
       - 覆盖到屏幕底部后，手指下滑也不会脱离控件（旧实现只覆盖 6px，手指稍偏
         就被 tabview 当成横向翻页）；
       - 视觉滑块随后创建、位于本层之上，但已 `CLICKABLE=false`，事件会落到本层；
         按钮同样随后创建、位于本层之上，照常响应。
       - ⚠ 必须清掉 SCROLL_CHAIN_HOR（与 lv_slider 自身一致）：否则横向拖动
         会被 LVGL 的滚动链交给 tabview，变成翻页。
       位置计算与视觉条共用 slider_event_cb 里的 s_slider 几何。 */
    s_slider_touch = lv_obj_create(s_control_bar);
    lv_obj_set_size(s_slider_touch, EXAMPLE_LCD_H_RES, NP_SLIDER_TOUCH_H);
    lv_obj_set_pos(s_slider_touch, 0, NP_SLIDER_TOUCH_TOP);
    lv_obj_set_style_bg_opa(s_slider_touch, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_slider_touch, 0, 0);
    lv_obj_set_style_pad_all(s_slider_touch, 0, 0);
    lv_obj_set_style_radius(s_slider_touch, 0, 0);
    lv_obj_clear_flag(s_slider_touch, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_slider_touch, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_set_scrollbar_mode(s_slider_touch, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(s_slider_touch, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_slider_touch, slider_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_slider_touch, slider_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_slider_touch, slider_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_slider_touch, slider_event_cb, LV_EVENT_PRESS_LOST, NULL);

    /* 第一行：当前时长（左）+ 上一曲/播放/下一曲（居中）+ 总时长（右）。
       时长用 UI_SMALL_FONT（20px 内嵌位图小字体；纯数字/冒号，不涉及生僻字） */
    s_cur_time = lv_label_create(s_control_bar);
    lv_label_set_text(s_cur_time, "0:00");
    lv_obj_set_style_text_font(s_cur_time, UI_SMALL_FONT, 0);
    lv_obj_set_style_text_color(s_cur_time, lv_color_white(), 0);
    lv_obj_align(s_cur_time, LV_ALIGN_LEFT_MID, NP_SIDE_PAD, NP_ROW1_OFFSET);

    s_total_time = lv_label_create(s_control_bar);
    lv_label_set_text(s_total_time, "0:00");
    lv_obj_set_style_text_font(s_total_time, UI_SMALL_FONT, 0);
    lv_obj_set_style_text_color(s_total_time, lv_color_white(), 0);
    lv_obj_align(s_total_time, LV_ALIGN_RIGHT_MID, -NP_SIDE_PAD, NP_ROW1_OFFSET);

    /* 三个控制按钮：居中排列（相对控制栏水平中心）。
       播放按钮的图标 label 由 s_play_icon 持有，用于播放/暂停图标切换 */
    lv_obj_t *prev_btn = np_make_icon_btn(s_control_bar, LV_SYMBOL_PREV,
                                          prev_btn_cb, NULL);
    lv_obj_align(prev_btn, LV_ALIGN_CENTER, -NP_BTN_W - NP_BTN_GAP, NP_ROW1_OFFSET);

    lv_obj_t *play_btn = np_make_icon_btn(s_control_bar, LV_SYMBOL_PLAY,
                                          play_btn_cb, &s_play_icon);
    lv_obj_align(play_btn, LV_ALIGN_CENTER, 0, NP_ROW1_OFFSET);
    /* 播放按钮图标为 58px 专用字体（原 montserrat_32 的 1.8 倍），突出播放键 */
    lv_obj_set_style_text_font(s_play_icon, NP_PLAY_ICON_FONT, 0);

    lv_obj_t *next_btn = np_make_icon_btn(s_control_bar, LV_SYMBOL_NEXT,
                                          next_btn_cb, NULL);
    lv_obj_align(next_btn, LV_ALIGN_CENTER, NP_BTN_W + NP_BTN_GAP, NP_ROW1_OFFSET);

    /* 第二行：进度条。
       ⚠ 视觉条只有 6px 高（LVGL 的 bar/slider 粗细由**对象高度**决定，没有
       "对象 32px + 视觉 6px"的独立粗细样式）；触摸不挂在它上面，而是控制栏里
       另做了一层透明触控层（见上面控制栏创建处），从按钮下方一直覆盖到屏幕底部。
       旧实现用 `lv_obj_set_style_height(...,6,LV_PART_MAIN)` 把对象也压成 6px，
       触控区只有一条细线，手指稍偏就会落到 tabview 上、把横向拖动识别成翻页。 */
    s_slider = lv_slider_create(s_control_bar);
    lv_obj_set_size(s_slider, EXAMPLE_LCD_H_RES - 2 * NP_SIDE_PAD, NP_SLIDER_H);
    lv_obj_set_pos(s_slider, NP_SIDE_PAD, NP_SLIDER_Y);
    /* 主轨与指示器：细条、圆角；颜色 深灰轨 + 白色进度（粗细 = 对象高度） */
    lv_obj_set_style_bg_color(s_slider, lv_color_hex(0x555555), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_slider, lv_color_white(), LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_radius(s_slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    /* 滑块：小圆点（v9 的 lv_obj_set_style_size 需要宽、高两个参数） */
    lv_obj_set_style_size(s_slider, 16, 16, LV_PART_KNOB);
    lv_obj_set_style_bg_color(s_slider, lv_color_white(), LV_PART_KNOB);
    lv_slider_set_range(s_slider, 0, 1);
    lv_slider_set_value(s_slider, 0, LV_ANIM_OFF);
    /* 视觉滑块**不接任何事件**：命中测试、拖动计算全部交给透明触控层（见
       控制栏创建处）。否则 lv_slider 自带的 8px 扩展点击区会在进度条上方留
       一条缝：按下被滑块按绝对位置接走，相对定位模式就变成"跳到你按的地方"。 */
    lv_obj_clear_flag(s_slider, LV_OBJ_FLAG_CLICKABLE);

    /* 立即填充一次 + 周期刷新（复用共享 player_ticker，不再自建 timer） */
    {
        player_controller_status_t st_now;
        player_controller_get_status(&st_now);
        np_refresh_cb(&st_now, NULL);
    }
    player_ticker_subscribe(np_refresh_cb, NULL);

    /* 创建封面加载任务（歌曲变化时后台读 .npd + 解码 JPEG，完成后持锁换图）。
       首次 np_refresh_cb 发生在任务创建前，当时的加载请求因句柄为空被丢弃，
       创建成功后需主动补发一次，加载当前歌曲封面。
       ⚠ 栈放 PSRAM：6KB 内部栈在开机末期内部 RAM 耗尽时创建失败（封面
       永远不更新）；本任务后台解码、无实时性要求（见 task_psram.h） */
    BaseType_t created = task_create_psram_stack(cover_load_task, "cover_load",
                                                 COVER_TASK_STACK, NULL,
                                                 COVER_TASK_PRIO, &s_cover_task,
                                                 COVER_TASK_CORE);
    if (created == pdPASS) {
        player_controller_status_t st_init;
        player_controller_get_status(&st_init);
        cover_load_request(st_init.cur_global);
    } else {
        s_cover_task = NULL;
        ESP_LOGE(TAG, "create cover load task failed");
    }

    /* 挂机自动隐藏标题栏/控制栏：每 1s 检查空闲时长（复用自动息屏的空闲
       计时），达到 NP_AUTO_HIDE_IDLE_S 秒且停在播放页时自动隐藏 */
    lv_timer_create(np_auto_hide_timer_cb, 1000, NULL);

    ESP_LOGI(TAG, "now playing page created");
    return s_page;
}

void now_playing_set_marquee(bool enable)
{
    lv_label_long_mode_t mode = enable
        ? LV_LABEL_LONG_SCROLL_CIRCULAR : LV_LABEL_LONG_CLIP;
    if (s_title_label != NULL) {
        lv_label_set_long_mode(s_title_label, mode);
        /* 登记"这一页不该滚"：否则 SCROLL_END 的自动恢复会把它当成
           "被滚动暂停过"而重开（离开播放页后跑马灯自己跑起来，见
           core/ui/global_style.h 的 set_suppressed 说明） */
        global_style_marquee_set_suppressed(s_title_label, !enable);
        if (enable) {
            global_style_marquee_attach(s_title_label);   /* 按全局节奏重跑 */
        }
    }
}

/* 释放封面加载任务（仅重扫/重启前腾内部 RAM 用，见头文件说明）：
   删除任务并清空句柄。任务通常阻塞在 ulTaskNotifyTake 上，删除安全；
   封面图片缓冲（PSRAM）随重启一并回收，无需在此释放。
   ⚠ 本任务由 task_create_psram_stack() 创建，"删除别人"也必须走
     task_psram_delete()（内部是 vTaskDeleteWithCaps）：普通 vTaskDelete(h)
     不会回收 PSRAM 栈与 TCB（见 task_psram.h）。 */
void now_playing_release_cover_task(void)
{
    if (s_cover_task == NULL) {
        return;
    }
    TaskHandle_t h = s_cover_task;
    s_cover_task = NULL;
    task_psram_delete(h);
    ESP_LOGI(TAG, "cover load task released (freeing internal RAM for rescan)");
}
