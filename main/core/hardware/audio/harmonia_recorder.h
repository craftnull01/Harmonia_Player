#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 录音机存储后端（飞地独占功能）。
 *
 * 录音格式固定为单声道、16 kHz、16-bit IMA-ADPCM 的 WAV；
 * 文件全部保存在 SD 根目录的 record/ 下。录音采集和回放解码都在
 * PSRAM 栈后台任务中执行，本模块除 stop/wait 外不做阻塞等待。
 */

#define HARMONIA_RECORDER_DIR       "/sdcard/record"
#define HARMONIA_RECORDER_RATE_HZ   16000u
#define HARMONIA_RECORDER_MAX_FILES 64

typedef enum {
    HARMONIA_REC_MODE_IDLE = 0,
    HARMONIA_REC_MODE_RECORDING,
    HARMONIA_REC_MODE_REC_PAUSED,
    HARMONIA_REC_MODE_PLAYING,
    HARMONIA_REC_MODE_PLAY_PAUSED,
} harmonia_recorder_mode_t;

typedef struct {
    char name[48];
    uint32_t duration_ms;
    uint32_t file_bytes;
    uint32_t sample_rate;
} harmonia_recorder_item_t;

typedef struct {
    harmonia_recorder_mode_t mode;
    uint32_t position_ms;
    uint32_t total_ms;
    uint32_t sample_rate;
    uint8_t peak;               /* 最近一批采样的峰值，0..255 */
    char name[48];
} harmonia_recorder_status_t;

typedef struct {
    bool success;
    char name[48];
} harmonia_recorder_save_event_t;

/* 模块只保留静态状态，不需要单独的初始化任务。 */
bool harmonia_recorder_init(void);

/* 扫描 record/ 下本固件生成的 IMA-ADPCM WAV，按文件名倒序返回。 */
int harmonia_recorder_scan(harmonia_recorder_item_t *items, int max_items);

/* 生成新文件名、确保 record/ 存在并开始采集。 */
bool harmonia_recorder_start_recording(void);
void harmonia_recorder_stop_recording(void);
void harmonia_recorder_toggle_recording_pause(void);

/* 开始/停止回放。开始失败的具体原因由 last_error() 给出。 */
bool harmonia_recorder_start_playback(const char *path);
void harmonia_recorder_stop_playback(void);
void harmonia_recorder_toggle_playback_pause(void);
bool harmonia_recorder_seek_ms(uint32_t target_ms);

void harmonia_recorder_get_status(harmonia_recorder_status_t *out);
bool harmonia_recorder_take_save_event(harmonia_recorder_save_event_t *out);

/* 供 UI 返回时同步等待后台任务收尾；期间不得在 LVGL 持锁回调里做耗时渲染。 */
bool harmonia_recorder_wait_idle(uint32_t timeout_ms);
bool harmonia_recorder_last_saved_ok(void);
const char *harmonia_recorder_last_error(void);
bool harmonia_recorder_delete_file(const char *path);

#ifdef __cplusplus
}
#endif
