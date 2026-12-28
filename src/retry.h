#ifndef ARIA2_RETRY_H
#define ARIA2_RETRY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Aria2 子进程异常重启退避策略（纯可移植状态机，零 Win32 依赖）
 *
 * 第一性原理设计：
 * 为什么不能「一退出就立刻无限重启」？
 * 如果 aria2.conf 写错了参数，aria2c 会在 10 毫秒内闪退；无限秒重启会瞬间打满
 * CPU 和磁盘日志。因此重启策略由三条规则组成：
 *   1. 健康重置：只要进程连续存活 >= ARIA2_RETRY_STABLE_MS（60 秒），就视为上次
 *      运行正常，清零失败计数并恢复初始延迟；
 *   2. 指数退避：前 4 次短命闪退依次等待 1s -> 2s -> 4s -> 8s 后自动重试（上限受
 *      ARIA2_RETRY_MAX_DELAY_MS 保护；默认 MAX_FAILURES=5 时第 5 次即熔断，故 30s
 *      上限属于对外部调整 MAX_FAILURES 或手改 delay_ms 的防御性保护）；
 *   3. 单一事实源熔断：第 5 次（ARIA2_RETRY_MAX_FAILURES）连续失败时立即熔断、
 *      返回 0 且 *out_gave_up=true，同时 aria2_retry_gave_up() 变为 true——
 *      保证托盘文案、气泡提示与定时器调度三者严格一致，不再出现提前显示暂停或
 *      熔断后仍隐式发起第 6 次启动的矛盾。
 */

#define ARIA2_RETRY_STABLE_MS       (60U * 1000U)
#define ARIA2_RETRY_INITIAL_MS      1000U
#define ARIA2_RETRY_MAX_DELAY_MS    30000U
#define ARIA2_RETRY_MAX_FAILURES    5U

typedef struct Aria2Retry {
    uint32_t delay_ms;      /* 下一次重试前应等待的毫秒数 */
    uint32_t failures;      /* 自上次健康运行以来的连续失败次数 */
} Aria2Retry;

void aria2_retry_init(Aria2Retry *r);

/* 清零失败记录，下次尝试从初始延迟重新开始。 */
void aria2_retry_reset(Aria2Retry *r);

/*
 * 记录一次启动/运行失败（CreateProcess 失败或进程启动后过早退出）。
 * 前 ARIA2_RETRY_MAX_FAILURES - 1 次失败返回本次退避延时且 *out_gave_up=false；
 * 第 ARIA2_RETRY_MAX_FAILURES 次及后续失败直接返回 0 且 *out_gave_up=true。
 */
uint32_t aria2_retry_on_failure(Aria2Retry *r, bool *out_gave_up);

/*
 * 记录子进程本次存活时长 uptime_ms：
 *   - >= 60 秒：重置历史并返回初始延迟（1 秒后重启）；
 *   - <  60 秒：按一次失败计入指数退避。
 */
uint32_t aria2_retry_on_exit(Aria2Retry *r, uint64_t uptime_ms, bool *out_gave_up);

/* 是否已经触发熔断（与 on_failure 返回 0 严格同步）。 */
bool aria2_retry_gave_up(const Aria2Retry *r);

/* 是否正处于失败退避或已熔断状态（failures > 0）。 */
bool aria2_retry_has_failures(const Aria2Retry *r);

#ifdef __cplusplus
}
#endif

#endif /* ARIA2_RETRY_H */
