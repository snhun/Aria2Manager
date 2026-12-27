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
 *   2. 指数退避：短命闪退时，每次等待时间翻倍（1s -> 2s -> 4s -> 8s -> 16s），
 *      上限为 ARIA2_RETRY_MAX_DELAY_MS（30 秒）；
 *   3. 熔断停机：连续失败达到 ARIA2_RETRY_MAX_FAILURES（5 次）后自动停手，避免
 *      无意义空转，直到用户修复 aria2.conf 或手动点击启动/重启。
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
 * 返回下一次重试前的等待毫秒数；若重试预算已耗尽，返回 0 并将 *out_gave_up 置 true。
 *
 * 设计要点：第 5 次失败仍会返回最后一次退避延迟（给它最后一次机会），
 * 只有当这次尝试也失败后，*下一次*调用才会返回 0 并触发「已暂停自动重启」提示，
 * 确保提示只在真正停止重试的那一刻弹出一次。
 */
uint32_t aria2_retry_on_failure(Aria2Retry *r, bool *out_gave_up);

/*
 * 记录子进程本次存活时长 uptime_ms：
 *   - >= 60 秒：重置历史并返回初始延迟（1 秒后重启）；
 *   - <  60 秒：按一次失败计入指数退避。
 */
uint32_t aria2_retry_on_exit(Aria2Retry *r, uint64_t uptime_ms, bool *out_gave_up);

/* 是否已经触发熔断（达到最大连续失败次数）。 */
bool aria2_retry_gave_up(const Aria2Retry *r);

/* 是否正处于失败退避或已熔断状态（failures > 0）。 */
bool aria2_retry_has_failures(const Aria2Retry *r);

#ifdef __cplusplus
}
#endif

#endif /* ARIA2_RETRY_H */
