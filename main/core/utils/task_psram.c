// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/utils/task_psram.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

static const char *TAG = "task_psram";

BaseType_t task_create_psram_stack(TaskFunction_t task_func,
                                   const char *name,
                                   uint32_t stack_bytes,
                                   void *arg,
                                   UBaseType_t priority,
                                   TaskHandle_t *out_handle,
                                   BaseType_t core_id)
{
    /* 1. 先试 PSRAM 栈（8MB 富余，不挤占内部 RAM）
       ⚠ 这条 API 内部是"静态创建 + 手工 malloc"，删除时必须走
         vTaskDeleteWithCaps()（本文件的 task_psram_delete_self/_delete），
         否则栈与 TCB 都不会被 idle 任务回收 —— 见 task_psram.h 的说明。 */
    BaseType_t ret = xTaskCreatePinnedToCoreWithCaps(task_func, name,
                                                     stack_bytes, arg,
                                                     priority, out_handle,
                                                     core_id,
                                                     MALLOC_CAP_SPIRAM);
    if (ret == pdPASS) {
        return ret;
    }

    /* 2. PSRAM 不可用/耗尽：回退**内部 RAM**，但仍然走 WithCaps 接口 ——
       这样"创建来源"对调用方是统一的（删除方式一致），不会出现
       "PSRAM 分配失败时任务变成动态任务，再用 vTaskDeleteWithCaps 删会
       configASSERT 失败"的坑。 */
    ESP_LOGW(TAG, "task %s: PSRAM stack alloc failed, fallback to internal RAM",
             name);
    return xTaskCreatePinnedToCoreWithCaps(task_func, name,
                                           stack_bytes, arg,
                                           priority, out_handle,
                                           core_id,
                                           MALLOC_CAP_INTERNAL);
}

void task_psram_delete_self(void)
{
    /* ⚠ 必须用 WithCaps 版本：栈（PSRAM）与 TCB（内部 RAM）是
       xTaskCreatePinnedToCoreWithCaps 手工分配的，普通 vTaskDelete 只做内核
       簿记，这两块内存永远收不回来。自删时 IDF 会建一个临时任务替我们删。 */
    vTaskDeleteWithCaps(NULL);
}

void task_psram_delete(TaskHandle_t handle)
{
    if (handle == NULL) {
        return;
    }
    vTaskDeleteWithCaps(handle);
}
