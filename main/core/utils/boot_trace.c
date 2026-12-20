// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/utils/boot_trace.h"

#if QCONF_BOOT_TRACE

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "BOOTT";

/* 最多记录 64 个阶段；超出直接丢弃（正常开机约 30 个） */
#define BOOT_TRACE_MAX 64

typedef struct {
    const char *name;
    int64_t     us;      /* esp_timer 绝对时间（us，≈ 应用启动后） */
} boot_trace_entry_t;

static boot_trace_entry_t s_entries[BOOT_TRACE_MAX];
static int  s_count = 0;
/* 复位后时钟与 esp_timer 的偏移（us）：esp_log_timestamp() 是复位后的毫秒数，
   用它减 esp_timer 得到"应用启动前已过去的时间"（bootloader + 系统初始化）。
   ⚠ 偏移只取一次，误差 <1ms，足够。 */
static int64_t s_reset_offset_us = 0;
static bool    s_offset_valid = false;

static void boot_trace_push(const char *name)
{
    const int64_t now = esp_timer_get_time();
    if (!s_offset_valid) {
        /* 第一次调用时建立复位时间基准（esp_log_timestamp 为复位后的 ms） */
        s_reset_offset_us = (int64_t)esp_log_timestamp() * 1000 - now;
        s_offset_valid = true;
    }
    if (s_count < BOOT_TRACE_MAX) {
        s_entries[s_count].name = name;
        s_entries[s_count].us = now;
        s_count++;
    }
}

/* 里程碑只记录，不打印（名字匹配含义见 boot_trace.h） */
void boot_trace_note(const char *name)
{
    if (name != NULL) {
        boot_trace_push(name);
    }
}

/* 标记只入队，**不在开机过程中打印**：115200 波特下一条 INFO 约 5~10ms，
   三十多条会把被测时间本身拉长 200ms 以上。统一在 summary 里一次性输出。 */
void boot_trace_mark(const char *name)
{
    boot_trace_push(name);
}

void boot_trace_summary(void)
{
    const int64_t now = esp_timer_get_time();
    if (!s_offset_valid) {
        s_reset_offset_us = (int64_t)esp_log_timestamp() * 1000 - now;
        s_offset_valid = true;
    }

    int64_t splash_us = -1;
    int64_t main_us = -1;
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_entries[i].name, "SPLASH_LIT") == 0) {
            splash_us = s_entries[i].us;
        } else if (strcmp(s_entries[i].name, "MAIN_UI_LIT") == 0) {
            main_us = s_entries[i].us;
        }
    }

    /* 逐条输出：t_reset = 复位后时间（ms），d = 与上一条的间隔（ms）。
       ⚠ 用 WARN 级：这样 BOOT_QUIET（日志压到 WARN）下也能看到分阶段明细，
       而这些行是在 App started 之后才统一打印的，不会影响被测时间线。 */
    int64_t prev = 0;
    for (int i = 0; i < s_count; i++) {
        const int64_t t_reset_ms = (s_entries[i].us + s_reset_offset_us) / 1000;
        const int64_t d_ms = (s_entries[i].us - prev) / 1000;
        ESP_LOGW(TAG, "t=%6lldms  d=%6lldms  %s",
                 (long long)t_reset_ms, (long long)d_ms, s_entries[i].name);
        prev = s_entries[i].us;
    }

    ESP_LOGW(TAG, "SUMMARY reset->splash=%lldms splash->main=%lldms total=%lldms "
                  "(bootloader+init=%lldms)",
             (long long)((splash_us >= 0) ? (splash_us + s_reset_offset_us) / 1000 : -1),
             (long long)((splash_us >= 0 && main_us >= 0)
                         ? (main_us - splash_us) / 1000 : -1),
             (long long)((main_us >= 0) ? (main_us + s_reset_offset_us) / 1000 : -1),
             (long long)(s_reset_offset_us / 1000));
}

#endif /* QCONF_BOOT_TRACE */
