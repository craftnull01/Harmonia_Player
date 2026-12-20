// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-FileCopyrightText: 2026 sAkura-IO
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file task_psram.h
 * @brief PSRAM 栈任务创建助手（内部 RAM 紧张时的标准做法）
 *
 * 背景：开机末期内部 RAM 已接近耗尽（实测内部空闲约 4~5KB、堆内 DMA 空闲约
 * 2KB，最大连续块仅 ~8KB），新建任务时 3~8KB 的内部栈会分配失败——
 * 曾出现 `create power service task failed`（自动息屏/低电关机全失效）、
 * 重新扫描任务无法启动（提示无法分配栈内存）、performance_monitor 的
 * mem_monitor/cpu_coll 任务起不来。
 *
 * 方案：把**对实时性不敏感**的后台任务栈放到 PSRAM（8MB 富余），
 * 内部 RAM 留给真正需要的对象（LVGL 堆、驱动 DMA、音频/UI/按键任务栈）。
 * 本机 `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y`（见 sdkconfig.defaults），
 * 且 PSRAM 已开启 XIP（指令/只读数据都在 PSRAM），栈上取指命中缓存即可。
 *
 * ⚠ 适用判据（放 PSRAM 前先确认）：
 *   1. 任务不做微秒级硬实时（栈访问偶发缓存未命中会增加几十~几百 ns）；
 *   2. **任务绝不触发"关缓存"流程**（关键！）：SPI Flash 擦写、分区 mmap
 *      映射/解除映射都会先关外部内存缓存，此时 PSRAM 不可访问，栈在 PSRAM
 *      会命中 esp_mm 的断言
 *      `assert failed: esp_cache_freeze_caches_disable_interrupts ...
 *       (s_task_stack_is_sane_when_cache_frozen())` 并直接 panic。
 *      具体触发点：`esp_partition_munmap` / `esp_partition_mmap`、任何
 *      `esp_flash_*` 擦写。
 *      ⚠ 2026-11-16 起播放列表数据（pldata）搬到 SD 卡缓存文件，`pldata_write` /
 *      `pldata_erase_range` / `pldata_munmap` 都变成纯内存/文件操作，
 *      **不再关外部缓存**；`boot_scan` 的栈也已换成 PSRAM（写 SD 安全）。
 *      仍然留在内部 RAM 的是真的会碰 flash 擦写的任务（font/NVS/pldata 迁移读取
 *      等一次性路径，以及 deep_worker 这类串行执行"深链"的任务）。
 *      详见 ideas_and_exps/PLDATA_ON_SDCARD.md；
 *   3. 栈需求大、执行频率低的任务优先（监视/日志类）。
 *
 * ⚠ 不适用：LVGL（每帧刷屏）、button_svc（按键中断触发、要求低延迟）、
 *   player_ctrl/deep_worker（交互与深链主路径）。
 * ⚠ 例外：`mp3_play` 因多格式解码（Tremor codebook）需要 64KB 栈，现也使用本接口创建；
 *   其运行期不触发 flash 关缓存路径。
 */

/**
 * @brief 创建任务，栈优先从 PSRAM 分配（失败自动回退内部 RAM）
 *
 * 与 xTaskCreatePinnedToCore 参数完全一致，仅内存来源不同：
 * 先尝试 MALLOC_CAP_SPIRAM，失败（PSRAM 未启用/耗尽）再退回内部 RAM 的
 * **同一套 WithCaps 接口**，因此调用方无需处理"PSRAM 不可用"的分支。
 *
 * @return pdPASS 成功；否则失败（内部 RAM 也不够）
 */
BaseType_t task_create_psram_stack(TaskFunction_t task_func,
                                   const char *name,
                                   uint32_t stack_bytes,
                                   void *arg,
                                   UBaseType_t priority,
                                   TaskHandle_t *out_handle,
                                   BaseType_t core_id);

/**
 * @brief 自删当前任务（**替代 `vTaskDelete(NULL)`，不是可选优化**）
 *
 * ⚠⚠ 用 `task_create_psram_stack()` 创建的任务**必须**用它删除：
 *
 * ⚠ 反向不成立：`xTaskCreatePinnedToCore()` / `xTaskCreate()` 等**动态**创建的
 *   任务**绝不能**调本函数 —— `vTaskDeleteWithCaps()` 内部按"静态创建"回收，
 *   `xTaskGetStaticBuffers()` 对动态任务返回 pdFALSE，直接命中
 *   `assert failed: prvTaskDeleteWithCaps (xResult == pdTRUE)` 并 panic。
 *   动态任务照旧用 `vTaskDelete(NULL)` / `vTaskDelete(h)`（2026-11-24
 *   里世界「USB声卡」进不去就是踩了这条，见 INNER_WORLD_DAC.md §7）。
 *
 * IDF 的 `xTaskCreatePinnedToCoreWithCaps()` 不是普通动态创建 —— 它
 * `pvPortMalloc(sizeof(StaticTask_t))` 拿 TCB（内部 RAM）+ `heap_caps_malloc()`
 * 拿栈（我们传 PSRAM），再用 `xTaskCreateStaticPinnedToCore()` 注册。
 * 内核的 idle 任务只回收**动态**任务的内存，**静态任务的那两块不会回收**
 * （IDF `esp_additions/idf_additions.c` 里 `vTaskDeleteWithCaps()` 的注释原文：
 * "...the idle task will not free the task TCB and stack memories we created
 * statically ... Therefore, it will leak memory."）。
 *
 * 直接 `vTaskDelete()` 的实测后果（2026-11-24 定位）：
 *   · **PSRAM 栈整块泄漏**：`mp3_play`（80KB 栈）每切一首歌漏 80KB ——
 *     表世界连续播歌时 PSRAM 线性下降（约 36 首就吃掉 2.9MB）；
 *   · **TCB 泄漏**（内部 RAM，每任务 `sizeof(StaticTask_t)` ≈ 112B）——
 *     表现为 `MEM:` 的 `sram=` 每首歌掉 100 多字节；
 *   · 其余一次性任务（`boot_scan` 32KB / `touch_init` 4KB / `rescan` /
 *     `cdrom_tool` / `pmu_irq`）同样每跑一次漏一次。
 *
 * @note 自删路径由 IDF 的临时清理任务完成（`vTaskDeleteWithCaps(NULL)` 内部会
 *       建一个 `prvTaskDeleteWithCapsTask`，`configMINIMAL_STACK_SIZE` 内部栈），
 *       所以调用点不能处于"内部 RAM 已经枯竭"的状态。
 */
void task_psram_delete_self(void);

/**
 * @brief 删除**别人**（创建者侧）用 `task_create_psram_stack()` 建的任务
 *
 * 同样必须用本函数而不是 `vTaskDelete(handle)`：内存回收逻辑在
 * `vTaskDeleteWithCaps()` 里（见上）。`handle` 为 NULL 时无操作。
 */
void task_psram_delete(TaskHandle_t handle);

#ifdef __cplusplus
}
#endif
