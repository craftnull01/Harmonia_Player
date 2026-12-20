// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/hardware/audio/eq.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "eq";

/* ------------------------------------------------------------------ */
/* 激活状态（临界区保护：UI Core0 更新 vs audio Core1 快照读取）         */
/* ------------------------------------------------------------------ */

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static eq_preset_t  s_preset;   /* 当前激活预设参数（band_count=0 = 关闭） */
static uint32_t     s_fs = 0;   /* s_rt 系数对应的采样率（0 = 尚未配置） */
static eq_runtime_t s_rt;       /* 参数模板（"干净"快照）：系数 + 恒 0 状态；
                                   consumer 侧快照的滤波器状态在块间延续演化，
                                   不写回这里（见 eq_snapshot 版本机制） */

/* 编译期确认 eq_preset_t 无隐式 padding 差异（结构天然 4 字节对齐）：
   NVS blob 直存依赖其固定布局 */
_Static_assert(sizeof(eq_preset_t) == offsetof(eq_preset_t, bands) +
                                       EQ_MAX_BANDS * sizeof(eq_band_param_t),
               "eq_preset_t layout changed");

/* ------------------------------------------------------------------ */
/* RBJ Peaking EQ 系数计算（double 中间量，float 结果）                  */
/* ------------------------------------------------------------------ */

/* 一段 PeakEQ 的归一化系数（a0 已除），写入 b0/b1/b2/a1/a2。
   RBJ Audio EQ Cookbook：A = 10^(dB/40)，w0 = 2πfc/fs，alpha = sin(w0)/(2Q)：
     b0 = 1 + alpha*A, b1 = -2cos(w0), b2 = 1 - alpha*A
     a0 = 1 + alpha/A, a1 = -2cos(w0), a2 = 1 - alpha/A
   系数仅与采样率/参数相关，在 EQ 应用与采样率切换点计算（低频操作）。 */
static void eq_calc_peaking_coeffs(uint32_t fs, const eq_band_param_t *bp,
                                   eq_biquad_t *out)
{
    double fc = (double)bp->center;
    double q  = 1.0 / (double)bp->inv_q;
    double w0 = 2.0 * M_PI * fc / (double)fs;
    double cw = cos(w0);
    double sw = sin(w0);
    double A = pow(10.0, (double)bp->gain_db / 40.0);
    double alpha = sw / (2.0 * q);

    double b0 = 1.0 + alpha * A;
    double b1 = -2.0 * cw;
    double b2 = 1.0 - alpha * A;
    double a0 = 1.0 + alpha / A;
    double a1 = -2.0 * cw;
    double a2 = 1.0 - alpha / A;

    out->b0 = (float)(b0 / a0);
    out->b1 = (float)(b1 / a0);
    out->b2 = (float)(b2 / a0);
    out->a1 = (float)(a1 / a0);
    out->a2 = (float)(a2 / a0);
    out->x1 = out->x2 = 0.0f;   /* 新系数必然伴随状态清零 */
    out->y1 = out->y2 = 0.0f;
}

/* 由预设参数 + 采样率构建完整运行时（状态全零；fs=0 或空预设 → 直通） */
static void eq_runtime_build(eq_runtime_t *rt, const eq_preset_t *p, uint32_t fs)
{
    memset(rt, 0, sizeof(*rt));
    if (p == NULL || p->band_count == 0 || fs == 0) {
        return;   /* band_count=0：直通（eq_process_sample 快速返回） */
    }
    uint8_t n = p->band_count;
    if (n > EQ_MAX_BANDS) {
        n = EQ_MAX_BANDS;
    }
    rt->band_count = n;
    rt->preamp = p->preamp;
    for (int ch = 0; ch < 2; ch++) {
        for (int i = 0; i < n; i++) {
            eq_calc_peaking_coeffs(fs, &p->bands[i], &rt->bands[ch][i]);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 对外接口（临界区保护，见 eq.h 线程安全说明）                          */
/* ------------------------------------------------------------------ */

void eq_apply(const eq_preset_t *preset)
{
    /* 锁外按当前采样率预计算系数（含 pow/cos/sin，勿进临界区）；
       s_fs 为 uint32，临界区外读取原子 */
    uint32_t fs;
    taskENTER_CRITICAL(&s_mux);
    fs = s_fs;
    taskEXIT_CRITICAL(&s_mux);

    eq_runtime_t cand;
    eq_runtime_build(&cand, preset, fs);

    taskENTER_CRITICAL(&s_mux);
    if (preset != NULL && preset->band_count > 0) {
        s_preset = *preset;
    } else {
        memset(&s_preset, 0, sizeof(s_preset));
    }
    cand.ver = s_rt.ver + 1;   /* 版本递增：consumer 下个块整体重载并清状态 */
    s_rt = cand;
    taskEXIT_CRITICAL(&s_mux);

    ESP_LOGI(TAG, "EQ %s (%u bands%s)", preset && preset->band_count > 0
             ? "enabled" : "disabled",
             preset ? (unsigned)preset->band_count : 0u,
             fs ? "": ", 系数待采样率配置");
}

void eq_notify_sample_rate(uint32_t fs)
{
    if (fs == 0) {
        return;
    }
    uint32_t old;
    taskENTER_CRITICAL(&s_mux);
    old = s_fs;
    taskEXIT_CRITICAL(&s_mux);
    if (fs == old) {
        return;   /* 采样率未变：系数仍有效，跳过重算 */
    }

    /* 锁外按当前参数重算系数（慢，勿进临界区；调用点处于输出静止期） */
    eq_preset_t p;
    eq_runtime_t cand;
    taskENTER_CRITICAL(&s_mux);
    p = s_preset;
    taskEXIT_CRITICAL(&s_mux);
    eq_runtime_build(&cand, &p, fs);

    taskENTER_CRITICAL(&s_mux);
    /* 极罕见：重算期间参数被 eq_apply 更新 → 以最新参数锁内补算一次 */
    if (memcmp(&p, &s_preset, sizeof(s_preset)) != 0) {
        eq_runtime_build(&cand, &s_preset, fs);
    }
    cand.ver = s_rt.ver + 1;
    s_rt = cand;
    s_fs = fs;
    taskEXIT_CRITICAL(&s_mux);
}

void eq_reset_state(void)
{
    taskENTER_CRITICAL(&s_mux);
    /* 模板状态保持全零 + 版本递增：consumer 检测到版本变化后，下一块
       从"零状态 + 相同参数"重载 → 滤波器记忆清零（切歌衔接），
       参数不变则系数无需重算 */
    if (s_rt.band_count > 0) {
        for (int ch = 0; ch < 2; ch++) {
            for (int i = 0; i < s_rt.band_count; i++) {
                eq_biquad_t *b = &s_rt.bands[ch][i];
                b->x1 = b->x2 = 0.0f;
                b->y1 = b->y2 = 0.0f;
            }
        }
    }
    s_rt.ver++;
    taskEXIT_CRITICAL(&s_mux);
}

void eq_snapshot(eq_runtime_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    /* 版本一致 → 什么都不做：consumer 的状态（滤波器记忆）在块间延续，
       每块只多一次 4B 比较，零拷贝；
       版本落后（参数/系数/清状态请求）→ 整体重载模板：新参数/系数 + 状态清零 */
    if (out->ver != s_rt.ver) {
        *out = s_rt;
    }
    taskEXIT_CRITICAL(&s_mux);
}
