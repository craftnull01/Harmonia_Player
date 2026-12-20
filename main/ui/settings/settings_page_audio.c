/**
 * @file settings_page_audio.c
 * @brief 「音频输出」页片段（被 settings_main.c include，不单独编译）
 *
 * 2026-12-13 起本页收纳**全部**输出相关设置（播放设置页原来的「输出设置」弹窗
 * 已删除，内容全部搬到这里）：
 *   1. 输出模式：子菜单 3 档（耳机 / 线路 1.73V / 直通 1.73V），单选并高亮当前档。
 *      ⚠ 选「直通」先弹确认框「使用直通音量过高，是否启用？」：
 *        点「是」才切过去；点「否」（或点遮罩）保持原设置不变。
 *        直通 = 线路档 + 数字音量锁 0 dB（QYOS 的「直通锁定 / 固定 0 dB」语义）。
 *   2. 耳机增益：直接一行、点按在 0.5V → 1.0V → 1.73V 轮换（QYOS 移植项，
 *      实质是输出满幅电压；线路/直通档下显示"不可用"，点击只弹提示）。
 *   3. DAC 滤波：子菜单 5 档，点击立即切换并持久化（配置键 dacfilter）。
 *   4. 解除音量限制：点开是警告弹窗，取消可点，确认按钮红色且 10 秒倒计时
 *      结束后才可点；确认后按 VOLUME_UNLOCK.md 的简化版语义开启。
 *
 * 滤波器档位映射（0x090000 原始值，见 core/hardware/audio/cs43131.h）：
 *   0x22 NOS（无过采样）/ 0xC2 Slow+PC（线性相位缓降）/
 *   0x42 Fast+PC（线性相位陡降）/ 0x82 Slow+LL（最小相位缓降）/
 *   0x02 Fast+LL（最小相位陡降，默认）。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* ------------------------------------------------------------------ */
/* 输出模式                                                            */
/* ------------------------------------------------------------------ */

/* 输出档值（config_store 的 outprof）↔ 模式：0~2 = 耳机（具体电压由 hpgain 决定）、
   3 = 线路、4 = 直通。文案与 QYOS 2.0.0 输出模式说明页一致：线路/直通都是 1.73V
   （0x1E/0x30 同一组寄存器，OUT_FS=11 满幅），耳机档电压由下面「耳机增益」决定。 */
#define OUT_MODE_HP      0
#define OUT_MODE_LINE    1
#define OUT_MODE_DIRECT  2
#define OUT_MODE_COUNT   3
static const char *const OUT_MODE_NAME[OUT_MODE_COUNT] = {
    "耳机", "线路 1.73V", "直通 1.73V",
};

/* 耳机增益三档满幅电压与阻抗档名（QYOS 2.0.0 文案，只用于 Toast 对照） */
#define HP_GAIN_COUNT  3
static const char *const HP_GAIN_NAME[HP_GAIN_COUNT] = { "0.5V", "1.0V", "1.73V" };
static const char *const HP_GAIN_IMP[HP_GAIN_COUNT]  = { "低阻 16Ω", "中阻 32Ω", "仅高阻 ≥600Ω" };

/* DAC 过采样滤波器：0x090000 原始值（详见 ideas_and_exps/CS43131_FILTER_OPTIONS.md）。
   显示顺序按产品要求：无过采样 → 线性相位缓降/陡降 → 最小相位缓降/陡降。 */
typedef struct {
    uint8_t     value;
    const char *name;
} audio_filter_option_t;

static const audio_filter_option_t AUDIO_FILTER_OPTIONS[] = {
    { 0x22, "无过采样" },
    { 0xC2, "线性相位缓降" },
    { 0x42, "线性相位陡降" },
    { 0x82, "最小相位缓降" },
    { 0x02, "最小相位陡降" },
};
#define AUDIO_FILTER_COUNT  (sizeof(AUDIO_FILTER_OPTIONS) / sizeof(AUDIO_FILTER_OPTIONS[0]))

/* 本页状态句柄 */
static lv_obj_t *s_audio_page         = NULL;   /* 音频输出页（懒加载） */
static lv_obj_t *s_out_mode_status    = NULL;   /* 输出模式行右侧当前档位 */
static lv_obj_t *s_out_mode_page      = NULL;   /* 输出模式子页（懒加载） */
static lv_obj_t *s_out_mode_rows[OUT_MODE_COUNT] = { NULL };  /* 子页档位行（高亮刷新） */
static lv_obj_t *s_hp_gain_status     = NULL;   /* 耳机增益行右侧当前电压 */
static lv_obj_t *s_filter_status      = NULL;   /* DAC 滤波行右侧当前档位名 */
static lv_obj_t *s_filter_page        = NULL;   /* DAC 滤波子页（懒加载） */
static lv_obj_t *s_filter_rows[AUDIO_FILTER_COUNT] = { NULL }; /* 滤波档位行（高亮刷新） */
static lv_obj_t *s_vol_unlock_status  = NULL;   /* 解除限制行右侧 开/关 */

/* 输出档值（0~4）→ 模式序号 */
static uint8_t out_mode_of(uint8_t profile)
{
    if (profile <= 2) {
        return OUT_MODE_HP;
    }
    return (profile == 4) ? OUT_MODE_DIRECT : OUT_MODE_LINE;
}

/* 模式序号 → 要写入的输出档值（耳机用记住的电压档 hpgain） */
static uint8_t out_profile_for_mode(uint8_t mode)
{
    switch (mode) {
    case OUT_MODE_HP:
        return config_store_get_hp_gain();
    case OUT_MODE_DIRECT:
        return 4u;
    default:
        return 3u;
    }
}

/* 耳机增益行右侧状态：耳机档显示 0.5V/1.0V/1.73V；线路/直通档显示"不可用" */
static void hp_gain_refresh(void)
{
    if (s_hp_gain_status == NULL) {
        return;
    }
    const uint8_t gain = config_store_get_hp_gain();
    if (config_store_get_output_profile() > 2) {
        lv_label_set_text(s_hp_gain_status, "不可用");
        lv_obj_set_style_text_color(s_hp_gain_status, TEXT_DIM_COLOR, 0);
    } else {
        lv_label_set_text(s_hp_gain_status,
                          (gain < HP_GAIN_COUNT) ? HP_GAIN_NAME[gain] : "—");
        lv_obj_set_style_text_color(s_hp_gain_status, TEXT_COLOR, 0);
    }
}

/* 刷新输出模式行 + 子页高亮（档位行没有图标，标题是第 0 个子对象） */
static void out_mode_refresh(void)
{
    const uint8_t mode = out_mode_of(config_store_get_output_profile());

    if (s_out_mode_status != NULL) {
        lv_label_set_text(s_out_mode_status, OUT_MODE_NAME[mode]);
    }
    for (size_t i = 0; i < OUT_MODE_COUNT; i++) {
        if (s_out_mode_rows[i] == NULL) {
            continue;
        }
        lv_obj_t *lbl = lv_obj_get_child(s_out_mode_rows[i], 0);
        if (lbl != NULL) {
            lv_obj_set_style_text_color(lbl,
                (i == mode) ? TEXT_HL_COLOR : TEXT_COLOR, 0);
        }
    }
}

/* 刷新「音频输出」页四行的右侧状态（打开菜单/切换后调用） */
static void audio_settings_refresh(void);
static void dac_filter_refresh(void);

/* 真正切档：先让硬件生效（DAC 未就绪时 audio 只记录，audio_init 会应用），
   再落配置；失败弹 Toast 并返回 false。 */
static bool out_apply_profile(uint8_t profile)
{
    esp_err_t err = audio_set_output_profile(profile);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "apply output profile %u failed: %s", (unsigned)profile,
                 esp_err_to_name(err));
        ui_toast_show("输出档切换失败");
        return false;
    }
    config_store_set_output_profile(profile);
    out_mode_refresh();
    hp_gain_refresh();
    ESP_LOGI(TAG, "output profile -> %u", (unsigned)profile);
    return true;
}

/* 直通确认框的「是」：真正切到直通（线路 + 数字音量锁 0 dB） */
static void out_direct_confirm_cb(void *arg)
{
    (void)arg;
    if (out_apply_profile(4)) {
        ui_toast_show("直通：数字音量锁 0 dB\n请用外部设备调音量");
    }
}

/* 子页某一档被点：直通先弹确认框（「否」= 不动任何设置），其余立即生效 */
static void out_mode_select(uint8_t mode)
{
    if (mode == OUT_MODE_DIRECT) {
        const ui_confirm_cfg_t cfg = {
            .title       = "直通模式",
            .body        = "直通档把 PCM 原样送到线路口。\n"
                           "固定 0 dB，完全不受音量控制。\n"
                           "线路口电平固定 1.73V。\n"
                           "不经耳机放大，也没有爆音保护，\n"
                           "耳机接上去可能瞬间很响。\n"
                           "确认接的是音箱或外置 DAC 再继续。",
            .ok_text     = "是",
            .cancel_text = "否",
            .ok_cb       = out_direct_confirm_cb,
            .arg         = NULL,
        };
        ui_confirm_show(&cfg);
        return;
    }

    const uint8_t next = out_profile_for_mode(mode);
    if (!out_apply_profile(next)) {
        return;
    }
    if (next <= 2) {
        char buf[32];
        snprintf(buf, sizeof(buf), "耳机：%s", HP_GAIN_NAME[next]);
        ui_toast_show(buf);
    } else {
        ui_toast_show("已切到线路输出 1.73V");
    }
}

static void out_mode_row_cb(lv_event_t *e)
{
    const uint32_t idx = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= OUT_MODE_COUNT) {
        return;
    }
    out_mode_select((uint8_t)idx);
}

/* 输出模式子页：3 个单选项（耳机 / 线路 1.73V / 直通 1.73V），无说明文字 */
static lv_obj_t *out_mode_page_build(void)
{
    if (s_out_mode_page != NULL) {
        return s_out_mode_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"输出模式");
    page_style_apply(page);
    for (size_t i = 0; i < OUT_MODE_COUNT; i++) {
        lv_obj_t *row = menu_row_create(page, NULL, OUT_MODE_NAME[i], NULL);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, out_mode_row_cb, LV_EVENT_CLICKED,
                            (void *)(uintptr_t)i);
        s_out_mode_rows[i] = row;
    }
    out_mode_refresh();
    s_out_mode_page = page;
    ESP_LOGI(TAG, "output mode page built (hp/line/direct)");
    return page;
}

/* 耳机增益行点击：按 0.5V → 1.0V → 1.73V 轮换，立即生效并持久化。
   ⚠ 只对耳机输出有效（线路/直通档下点一下只弹提示）。 */
static void hp_gain_row_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    if (config_store_get_output_profile() > 2) {
        ui_toast_show("线路/直通档下不适用耳机增益");
        return;
    }
    const uint8_t next = (uint8_t)((config_store_get_hp_gain() + 1) % HP_GAIN_COUNT);
    esp_err_t err = audio_set_output_profile(next);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "apply hp gain %u failed: %s", (unsigned)next,
                 esp_err_to_name(err));
        ui_toast_show("耳机增益切换失败");
        return;
    }
    config_store_set_hp_gain(next);
    config_store_set_output_profile(next);   /* 耳机档下 outprof == hpgain */
    hp_gain_refresh();
    out_mode_refresh();                      /* 耳机档不变，但状态文字保持一致 */
    {
        char buf[48];
        snprintf(buf, sizeof(buf), "%s（%s）", HP_GAIN_NAME[next], HP_GAIN_IMP[next]);
        ui_toast_show(buf);
    }
    ESP_LOGI(TAG, "hp gain -> %u (%s)", (unsigned)next, HP_GAIN_NAME[next]);
}

/* ------------------------------------------------------------------ */
/* DAC 滤波                                                            */
/* ------------------------------------------------------------------ */

/* 档位对应的显示名（未知值返回“未知”，不显示非法档位给人看） */
static const char *audio_filter_name(uint8_t value)
{
    for (size_t i = 0; i < AUDIO_FILTER_COUNT; i++) {
        if (AUDIO_FILTER_OPTIONS[i].value == value) {
            return AUDIO_FILTER_OPTIONS[i].name;
        }
    }
    return "未知";
}

/* 刷新滤波行右侧状态 + 子页选中高亮 */
static void dac_filter_refresh(void)
{
    const uint8_t cur = config_store_get_dac_filter();
    if (s_filter_status != NULL) {
        lv_label_set_text(s_filter_status, audio_filter_name(cur));
    }
    for (size_t i = 0; i < AUDIO_FILTER_COUNT; i++) {
        if (s_filter_rows[i] == NULL) {
            continue;
        }
        lv_obj_t *lbl = lv_obj_get_child(s_filter_rows[i], 0);
        if (lbl != NULL) {
            lv_obj_set_style_text_color(lbl,
                (AUDIO_FILTER_OPTIONS[i].value == cur) ? TEXT_HL_COLOR : TEXT_COLOR, 0);
        }
    }
}

/* 档位行点击：切换硬件 + 持久化。DAC 未初始化时 cs43131 只记录档位并返回
   ESP_ERR_NOT_FOUND，此时仍保存配置（重启后 audio_init 会应用），不算失败。 */
static void dac_filter_row_cb(lv_event_t *e)
{
    const uint32_t idx = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= AUDIO_FILTER_COUNT) {
        return;
    }
    const uint8_t value = AUDIO_FILTER_OPTIONS[idx].value;
    esp_err_t err = cs43131_set_pcm_filter((cs43131_filter_t)value);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "apply dac filter 0x%02x failed: %s", value,
                 esp_err_to_name(err));
    }
    config_store_set_dac_filter(value);
    dac_filter_refresh();
    ESP_LOGI(TAG, "dac filter -> %s (0x%02x)", AUDIO_FILTER_OPTIONS[idx].name, value);
}

/* DAC 滤波子页：5 个单选项，无说明文字 */
static lv_obj_t *dac_filter_page_build(void)
{
    if (s_filter_page != NULL) {
        return s_filter_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"DAC 滤波");
    page_style_apply(page);
    for (size_t i = 0; i < AUDIO_FILTER_COUNT; i++) {
        lv_obj_t *row = menu_row_create(page, NULL, AUDIO_FILTER_OPTIONS[i].name, NULL);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, dac_filter_row_cb, LV_EVENT_CLICKED,
                            (void *)(uintptr_t)i);
        s_filter_rows[i] = row;
    }
    dac_filter_refresh();
    s_filter_page = page;
    ESP_LOGI(TAG, "dac filter page built (5 options)");
    return page;
}

/* 刷新「音频输出」页四行的右侧状态（打开菜单/切换后调用） */
static void audio_settings_refresh(void)
{
    out_mode_refresh();
    hp_gain_refresh();
    dac_filter_refresh();
    if (s_vol_unlock_status != NULL) {
        lv_label_set_text(s_vol_unlock_status,
                          config_store_get_volume_unlock() ? "开" : "关");
    }
}

/* ------------------------------------------------------------------ */
/* 解除音量限制（警告弹窗 + 10 秒倒计时）                                */
/* ------------------------------------------------------------------ */

/* 弹窗状态（10 秒倒计时） */
#define VOL_UNLOCK_COUNTDOWN_S   10
#define VOL_UNLOCK_BTN_W         150
#define VOL_UNLOCK_BTN_H         48
#define VOL_UNLOCK_BTN_GAP       82    /* 两个按钮相对中线的偏移 */

static lv_obj_t *s_vol_unlock_mask    = NULL;   /* 遮罩根；NULL = 未显示 */
static lv_obj_t *s_vol_unlock_text_cont = NULL; /* 警告正文滚动容器 */
static lv_obj_t *s_vol_unlock_ok_btn  = NULL;   /* 确认按钮（读完并倒计时结束才可点） */
static lv_obj_t *s_vol_unlock_ok_lbl  = NULL;   /* 确认按钮文字（含倒计时） */
static lv_timer_t *s_vol_unlock_timer = NULL;   /* 倒计时定时器 */
static uint8_t  s_vol_unlock_remain   = 0;      /* 剩余秒数（0 = 未开始/已结束） */
static bool     s_vol_unlock_ready    = false;  /* 倒计时结束、确认按钮已就绪 */

/* 执行开关（按 VOLUME_UNLOCK.md §4.1/§4.2）：
   - 开启：先静音（DAC 0xFF / 耳机 0）→ 再落开关，最后弹 Toast；
   - 关闭：只关开关，音量数字保持，不恢复、不 +9、不重置为 0。 */
static void vol_unlock_apply(bool on)
{
    /* 用户手动接管音量：与按键调音量一致，取消睡眠渐降 */
    sleep_timer_fade_cancel();

    if (on) {
        audio_set_volume_level(0);
        bt_service_note_volume(0);   /* 未连接时 no-op；连接时把耳机也记成 0 */
        config_store_set_volume_unlock(true, 0);
        ui_toast_show("已解除音量限制，音量已静音\n请手动调大音量");
    } else {
        const uint8_t cur = config_store_get_volume();
        config_store_set_volume_unlock(false, cur);
        if (!audio_bt_profile_active()) {
            /* 受限映射重新写 DAC；数字不变，物理音量可能变轻 */
            audio_set_volume_level(cur);
        }
    }

    audio_settings_refresh();
    ESP_LOGI(TAG, "volume unlock %s (bt=%d, level=%u)", on ? "on" : "off",
             (int)audio_bt_profile_active(), (unsigned)config_store_get_volume());
}

/* 关闭弹窗：删定时器与遮罩，清空句柄（滚动/倒计时中途取消也走这里） */
static void vol_unlock_dialog_close(void)
{
    if (s_vol_unlock_timer != NULL) {
        lv_timer_del(s_vol_unlock_timer);
        s_vol_unlock_timer = NULL;
    }
    if (s_vol_unlock_mask != NULL) {
        lv_obj_del(s_vol_unlock_mask);
        s_vol_unlock_mask = NULL;
    }
    s_vol_unlock_text_cont = NULL;
    s_vol_unlock_ok_btn = NULL;
    s_vol_unlock_ok_lbl = NULL;
    s_vol_unlock_remain = 0;
    s_vol_unlock_ready = false;
}

static void vol_unlock_cancel_cb(lv_event_t *e)
{
    (void)e;
    vol_unlock_dialog_close();
}

/* 点遮罩空白处 = 取消 */
static void vol_unlock_mask_cb(lv_event_t *e)
{
    (void)e;
    vol_unlock_dialog_close();
}

/* 确认：必须先把警告正文滚到底、并等倒计时结束（按钮 disabled + 这里判 ready，双保险） */
static void vol_unlock_ok_cb(lv_event_t *e)
{
    (void)e;
    if (!s_vol_unlock_ready) {
        return;
    }
    vol_unlock_dialog_close();
    vol_unlock_apply(true);
}

/* 倒计时每秒一次：更新按钮文字；到 0 时按钮变红并解除 disabled */
static void vol_unlock_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_vol_unlock_remain == 0) {
        return;
    }
    s_vol_unlock_remain--;
    if (s_vol_unlock_remain == 0) {
        if (s_vol_unlock_ok_btn != NULL) {
            lv_obj_clear_state(s_vol_unlock_ok_btn, LV_STATE_DISABLED);
            lv_obj_set_style_bg_color(s_vol_unlock_ok_btn, lv_color_hex(0xD32F2F), 0);
            lv_obj_set_style_bg_color(s_vol_unlock_ok_btn,
                                      lv_palette_darken(LV_PALETTE_RED, 2),
                                      LV_STATE_PRESSED);
        }
        if (s_vol_unlock_ok_lbl != NULL) {
            lv_label_set_text(s_vol_unlock_ok_lbl, "确认");
        }
        s_vol_unlock_ready = true;
        lv_timer_del(s_vol_unlock_timer);
        s_vol_unlock_timer = NULL;
        ESP_LOGI(TAG, "volume unlock confirm enabled after countdown");
    } else if (s_vol_unlock_ok_lbl != NULL) {
        char buf[24];
        snprintf(buf, sizeof(buf), "确认（%u）", (unsigned)s_vol_unlock_remain);
        lv_label_set_text(s_vol_unlock_ok_lbl, buf);
    }
}

/* 滚动到底（或正文不足一屏）后开始 10 秒倒计时：只启动一次 */
static void vol_unlock_start_countdown(void)
{
    if (s_vol_unlock_ready || s_vol_unlock_timer != NULL || s_vol_unlock_ok_lbl == NULL) {
        return;
    }
    s_vol_unlock_remain = VOL_UNLOCK_COUNTDOWN_S;
    char buf[24];
    snprintf(buf, sizeof(buf), "确认（%u）", (unsigned)s_vol_unlock_remain);
    lv_label_set_text(s_vol_unlock_ok_lbl, buf);
    s_vol_unlock_timer = lv_timer_create(vol_unlock_timer_cb, 1000, NULL);
    ESP_LOGI(TAG, "volume unlock countdown started (%u s)",
             (unsigned)VOL_UNLOCK_COUNTDOWN_S);
}

/* 警告正文滚动：滚到底部才允许开始倒计时。
   ⚠ 正文不足一屏时不会产生滚动事件，由 vol_unlock_dialog_show() 布局后兜底调用。 */
static void vol_unlock_scroll_cb(lv_event_t *e)
{
    lv_obj_t *cont = lv_event_get_target(e);
    if (lv_obj_get_scroll_bottom(cont) <= 0) {
        vol_unlock_start_countdown();
    }
}

/* 弹窗按钮（150x48，底部对齐；bg 为底色，text_black = 黑字） */
static lv_obj_t *vol_unlock_dialog_btn(lv_obj_t *parent, const char *text,
                                       int32_t x_ofs, lv_color_t bg, bool text_black)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_set_size(btn, VOL_UNLOCK_BTN_W, VOL_UNLOCK_BTN_H);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, x_ofs, -22);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_color(btn, lv_palette_darken(LV_PALETTE_GREY, 2),
                              LV_STATE_PRESSED);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(btn, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(lbl, text_black ? lv_color_black() : lv_color_white(), 0);
    lv_obj_center(lbl);
    return btn;
}

/* 警告弹窗：挂 lv_layer_top（覆盖菜单与状态栏），点遮罩取消。
   确认按钮初始灰色 + disabled，10 秒后变红可点。 */
static void vol_unlock_dialog_show(void)
{
    if (s_vol_unlock_mask != NULL) {
        return;
    }

    lv_obj_t *mask = lv_obj_create(lv_layer_top());
    s_vol_unlock_mask = mask;
    lv_obj_set_size(mask, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES);
    lv_obj_set_pos(mask, 0, 0);
    lv_obj_set_style_bg_color(mask, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(mask, LV_OPA_60, 0);
    lv_obj_set_style_border_width(mask, 0, 0);
    lv_obj_set_style_radius(mask, 0, 0);
    lv_obj_set_style_pad_all(mask, 0, 0);
    lv_obj_clear_flag(mask, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(mask, vol_unlock_mask_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *panel = lv_obj_create(mask);
    lv_obj_set_size(panel, 400, 380);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x1E1E1E), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 16, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);   /* 吞掉点击，不传给遮罩 */

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, "解除音量限制");
    lv_obj_set_style_text_font(title, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 22);

    /* 警告正文：固定高度的滚动容器，必须滚动到底部才开启倒计时。
       ⚠ 正文较长，不要直接铺在面板上（会超出屏幕/与按钮重叠）。
       高度取到接近底部按钮（仅留 18px 呼吸位），让正文一屏尽量多显示。 */
    lv_obj_t *body_cont = lv_obj_create(panel);
    s_vol_unlock_text_cont = body_cont;
    lv_obj_set_size(body_cont, 340, 230);
    lv_obj_align(body_cont, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_set_style_bg_color(body_cont, lv_color_hex(0x252525), 0);
    lv_obj_set_style_bg_opa(body_cont, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(body_cont, 10, 0);
    lv_obj_set_style_border_width(body_cont, 0, 0);
    lv_obj_set_style_pad_all(body_cont, 10, 0);
    lv_obj_set_scroll_dir(body_cont, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body_cont, LV_SCROLLBAR_MODE_ON);
    lv_obj_add_event_cb(body_cont, vol_unlock_scroll_cb, LV_EVENT_SCROLL, NULL);

    lv_obj_t *body = lv_label_create(body_cont);
    lv_obj_set_style_text_font(body, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(body, lv_palette_main(LV_PALETTE_GREY), 0);
    lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(body, 310);
    lv_label_set_text(body,
        "请向下滚动阅读全部内容，滚动到底部后开始倒计时。\n\n"
        "开启后音量上限将提升到 DAC 满音量（0 dB）。\n\n"
        "音量仍显示 0~30 档，但每档比现在响约 9 档："
        "1 档 = 原 10 档，30 档 = DAC 满音量。\n\n"
        "开启会立即静音，需要手动调大音量。下拉控制中心的音量滑条上限"
        "会从 24 档变为 15 档（两者是同一物理音量安全线）。\n\n"
        "关闭不会恢复开启前的音量，音量数字保持不变。\n\n"
        "满音量输出可能损伤听力，请勿长时间大音量使用。");
    lv_obj_set_pos(body, 0, 0);

    lv_obj_t *cancel = vol_unlock_dialog_btn(panel, "取消", -VOL_UNLOCK_BTN_GAP,
                                             lv_color_hex(0x333333), false);
    lv_obj_add_event_cb(cancel, vol_unlock_cancel_cb, LV_EVENT_CLICKED, NULL);

    /* 确认按钮初始灰色不可点；滚动到底后开始倒计时，倒计时结束变红可点 */
    s_vol_unlock_ok_btn = vol_unlock_dialog_btn(panel, "请先阅读",
                                                VOL_UNLOCK_BTN_GAP,
                                                lv_color_hex(0x555555), false);
    lv_obj_set_style_bg_color(s_vol_unlock_ok_btn, lv_color_hex(0x555555),
                              LV_STATE_DISABLED);
    lv_obj_add_state(s_vol_unlock_ok_btn, LV_STATE_DISABLED);
    s_vol_unlock_ok_lbl = lv_obj_get_child(s_vol_unlock_ok_btn, 0);
    lv_obj_add_event_cb(s_vol_unlock_ok_btn, vol_unlock_ok_cb, LV_EVENT_CLICKED, NULL);

    s_vol_unlock_remain = 0;
    s_vol_unlock_ready = false;

    /* 布局完成后兜底：正文不足一屏时不会产生滚动事件，直接开始倒计时，
       避免用户无法触发确认。 */
    lv_obj_update_layout(panel);
    if (lv_obj_get_scroll_bottom(s_vol_unlock_text_cont) <= 0) {
        vol_unlock_start_countdown();
    }

    ESP_LOGI(TAG, "volume unlock warning shown (scroll to bottom to start countdown)");
}

/* 行点击：已开启 → 直接关闭（不弹窗）；未开启 → 弹警告窗，倒计时后确认 */
static void vol_unlock_row_cb(lv_event_t *e)
{
    (void)e;
    if (config_store_get_volume_unlock()) {
        vol_unlock_apply(false);
    } else {
        vol_unlock_dialog_show();
    }
}

/* ------------------------------------------------------------------ */
/* 页面构建                                                             */
/* ------------------------------------------------------------------ */

/* 音频输出页（懒加载）：输出模式（子页 3 档）/ 耳机增益（行内轮换）/
   DAC 滤波（子页 5 档）/ 解除音量限制（弹窗）
   —— 2026-12-13 起播放设置页的「输出设置」弹窗已删除，内容全部并到本页。 */
static lv_obj_t *audio_page_build(void)
{
    if (s_audio_page != NULL) {
        return s_audio_page;
    }
    lv_obj_t *page = lv_menu_page_create(s_menu, (char *)"音频输出");
    page_style_apply(page);

    /* 1. 输出模式：子页 3 档（耳机 / 线路 1.73V / 直通 1.73V）。
          选「直通」会先弹确认框，点「否」保持原设置。 */
    lazy_row_create(page, NULL, "输出模式", &s_out_mode_status, out_mode_page_build);

    /* 2. 耳机增益：点一下在 0.5V → 1.0V → 1.73V 轮换，右侧显示当前电压
          （线路/直通档下显示"不可用"） */
    lv_obj_t *hp_row = menu_row_create(page, NULL, "耳机增益", &s_hp_gain_status);
    lv_obj_add_flag(hp_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(hp_row, hp_gain_row_cb, LV_EVENT_CLICKED, NULL);

    /* 3. DAC 滤波：子页 5 档，点击立即切换并持久化 */
    lazy_row_create(page, NULL, "DAC 滤波", &s_filter_status, dac_filter_page_build);

    /* 4. 解除音量限制：点击弹警告窗（不是跳页），右侧显示 开/关 */
    lv_obj_t *unlock_row = menu_row_create(page, NULL, "解除音量限制",
                                           &s_vol_unlock_status);
    lv_obj_add_flag(unlock_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(unlock_row, vol_unlock_row_cb, LV_EVENT_CLICKED, NULL);

    audio_settings_refresh();
    s_audio_page = page;
    ESP_LOGI(TAG, "audio output page built (mode / hp gain / dac filter / unlock)");
    return page;
}
