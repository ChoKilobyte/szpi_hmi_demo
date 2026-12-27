#pragma once

/*
 * 内部 RAM 预算专用任务创建助手。
 *
 * 任务栈优先放 PSRAM（sdkconfig 已开 CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM），
 * 仍由内部 RAM 分配 TCB。PSRAM 栈分配失败时回退到内部 RAM（同样走 WithCaps
 * 路径，保证任务删除时释放栈/TCB）。
 *
 * 注意：会调用 NVS/Flash 擦写或 LittleFS 写盘的任务不能使用 PSRAM 栈，
 * 否则 Cache 关闭期间会触发 esp_task_stack_is_sane_cache_disabled() 断言。
 * 例如 ota_mgr（esp_ota_write/NVS/资源落盘）、LVGL、airplay_svc（HAP 首次
 * 写 NVS）必须留在内部 RAM。
 */

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

static inline BaseType_t hmi_task_create_psram(TaskFunction_t fn,
                                               const char *name,
                                               uint32_t stack_words,
                                               void *param,
                                               UBaseType_t prio,
                                               TaskHandle_t *handle,
                                               BaseType_t core)
{
#if CONFIG_SPIRAM
    if (xTaskCreatePinnedToCoreWithCaps(fn, name, stack_words, param, prio,
                                        handle, core,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        return pdPASS;
    }
#endif
    return xTaskCreatePinnedToCoreWithCaps(
        fn, name, stack_words, param, prio, handle, core,
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static inline BaseType_t hmi_task_create_psram_anycore(TaskFunction_t fn,
                                                       const char *name,
                                                       uint32_t stack_words,
                                                       void *param,
                                                       UBaseType_t prio,
                                                       TaskHandle_t *handle)
{
#if CONFIG_SPIRAM
    if (xTaskCreateWithCaps(fn, name, stack_words, param, prio, handle,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        return pdPASS;
    }
#endif
    return xTaskCreateWithCaps(fn, name, stack_words, param, prio, handle,
                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
