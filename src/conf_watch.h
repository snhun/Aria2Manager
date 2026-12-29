#ifndef ARIA2_CONF_WATCH_H
#define ARIA2_CONF_WATCH_H

/*
 * 单线程事件驱动的 aria2.conf 精确变更监听（零后台线程、零日志噪声唤醒）
 *
 * 第一性原理设计：
 *   - 采用 OVERLAPPED ReadDirectoryChangesW，将其手动重置事件句柄纳入主循环的
 *     MsgWaitForMultipleObjectsEx 等待集合：既保持零后台线程，又能按文件名精确
 *     过滤掉同目录 aria2.log / aria2.session 的高频写入噪声；
 *   - 仅当通知记录命中目标配置文件（或内核事件缓冲溢出）时才启动 250ms 防抖定时器，
 *     并在防抖到期前先重新投递 ReadDirectoryChangesW，随后由调用方强制按内容哈希
 *     校验配置，从而在 FAT32/exFAT 等 2 秒粗时间戳文件系统上同样零漏报；
 *   - 底层故障（ERROR_NOTIFY_ENUM_DIR、目录句柄失效、移动盘/SMB 瞬断或首次启动失败）
 *     不永久停监听：进入降级模式复用 IDT_CONF_DEBOUNCE 做周期探测恢复，并在纯周期
 *     探测到期时返回 false（绝不触发会重置退避熔断的 handle_conf_changed）。
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>

/*
 * 启动目录监听；失败返回 false 但会保留 dir/target 进入降级模式（s_degraded），
 * 由后续 conf_watch_on_idle_timer / 降级轮询自动尝试恢复，无需调用方重传路径。
 * 显式调用 start 也会解除先前的 conf_watch_stop() 最终停止状态。
 */
bool conf_watch_start(const WCHAR *dir, const WCHAR *conf_path);

/* 返回当前应加入 MsgWaitForMultipleObjectsEx 的事件句柄；防抖/降级/未启动时返回 NULL。 */
HANDLE conf_watch_wait_handle(void);

/* 当事件句柄被触发时由主循环调用：按文件名过滤，命中目标配置才启动 250ms 防抖定时器。 */
void conf_watch_on_signaled(HWND hwnd);

/*
 * 当 IDT_CONF_DEBOUNCE 触发时必须先调用本函数：
 *   - 命中防抖（TIMER_DEBOUNCE）或溢出补偿（TIMER_ERROR_RETRY）：内部先 KillTimer 并
 *     重投递/恢复监听（失败则转入降级轮询），返回 true —— 调用方应执行全量按内容哈希
 *     重读（handle_conf_changed）；
 *   - 降级模式纯周期探测（TIMER_DEGRADED_POLL）：内部尝试恢复事件监听并维持 3s 轮询
 *     直至恢复，返回 false —— 调用方绝不可据此调用 handle_conf_changed（避免盲目重置
 *     退避计数）；紧接着调用 conf_watch_take_degraded_poll() 判断是否需要按 generation
 *     变化做局部刷新。
 */
bool conf_watch_on_debounce_timer(HWND hwnd);

/*
 * 安排一次短延时（50ms）全量复核：供调用方在首次观测到配置缺失（等待第 2 次确认）
 * 或文件被独占锁暂不可读时触发单次补偿重检。
 * - 若已最终停止（conf_watch_stop）或无有效窗口句柄，为空操作；
 * - 若已有防抖（WATCH_TIMER_DEBOUNCE）或补偿重试（WATCH_TIMER_ERROR_RETRY）挂起，
 *   保持原定时器不动；
 * - 否则挂起 WATCH_TIMER_ERROR_RETRY（期间 conf_watch_wait_handle() 返回 NULL），
 *   到期由 conf_watch_on_debounce_timer() 返回 true 并恢复事件监听（或退回降级轮询）。
 */
void conf_watch_schedule_recheck(HWND hwnd);

/*
 * 最终停止：取消挂起 I/O（最多有界等待 1 秒；超时则隔离放弃旧会话内存与句柄，绝不产生
 * UAF）、KillTimer、释放状态并置位 s_final_stopped。此后 on_idle_timer / on_signaled /
 * handle_broken 均不会再重启监听，直到下次显式调用 conf_watch_start。
 * 用于 cleanup_once() 正常退出；非致命的运行期句柄失效请改用 conf_watch_handle_broken。
 */
void conf_watch_stop(void);

/*
 * 非致命底层故障恢复入口：用于 issue_read 失败、GetOverlappedResult 非 1022 错误、
 * 移动盘/SMB 瞬断以及主循环 MsgWaitForMultipleObjectsEx 返回 WAIT_FAILED 且目录事件
 * 句柄失效（原 main.c:755）时调用。内部安全回收旧会话并进入降级轮询。
 * 若调用前已有未完成的防抖/溢出全量核对债务，会先保留一次返回 true 的补偿回调再转降级轮询。
 */
void conf_watch_handle_broken(HWND hwnd);

/*
 * 取走并清零降级周期探测就绪标志（单次消费语义）。
 * 在 main.c 的 IDT_CONF_DEBOUNCE 分支中当 conf_watch_on_debounce_timer(hwnd) 返回 false 后
 * 紧接着调用；返回 true 时仅应按 conf_generation/内容变化做局部刷新与托盘更新，
 * 不得无条件重置启动退避或重启 aria2c。
 */
bool conf_watch_take_degraded_poll(void);

/*
 * 幂等空开销快路径：健康事件驱动或已最终停止（conf_watch_stop）时零 syscall 立即返回。
 * 仅在 s_degraded 且无挂起内部定时器时尝试重新打开目录并投递 ReadDirectoryChangesW，
 * 覆盖 conf_watch_start 首次即失败、尚未挂上任何定时器的场景。
 * 供 main.c 挂接到现有 5 秒维护定时器 IDT_IDLE_MEM_TRIM 分支（需确认 !g_app.cleaned_up）。
 */
void conf_watch_on_idle_timer(HWND hwnd);

#endif /* ARIA2_CONF_WATCH_H */
