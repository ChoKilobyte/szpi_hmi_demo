#pragma once

/*
 * butler_service —— 时间环境卡的 HTTP 数据源（DSH-03）
 *
 * 只访问已核实的 GET /api/sensors；没有 /api/weather，不虚构室外天气。
 * 请求约束：5s 总超时、4KiB body 上限、HTTP 200、合法 JSON 对象、
 * 字段类型严格；失败保留上一份快照并 5/10/20/40/60s 退避。
 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 创建轮询任务（不阻塞）；host 为空或任务创建失败时静默降级。 */
bool butler_service_start(void);

#ifdef __cplusplus
}
#endif
