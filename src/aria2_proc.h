#ifndef ARIA2_PROC_H
#define ARIA2_PROC_H

/*
 * Aria2 子进程生命周期、配置缓存与本机 JSON-RPC 传输管理
 *
 * 第一性原理设计：
 *   - 进程隔离与防残留：把 aria2c.exe 放入 Win32 Job Object（设置 KILL_ON_JOB_CLOSE），
 *     即使管理器本身被任务管理器强杀，操作系统内核也会自动回收 aria2c，绝不留僵尸进程。
 *   - 退出保数据：正常退出或 Windows 关机时，先在 ~2 秒预算内发本机 JSON-RPC
 *     aria2.shutdown -> aria2.forceShutdown 让 aria2 把内存进度刷入 aria2.session，
 *     超时后再兜底强杀，确保总耗时稳稳落在 Windows 5 秒 HungAppTimeout 之内。
 *   - 运行期快照分离：aria2c 只在启动瞬间读取 aria2.conf；热重载后新配置和当前运行
 *     进程的配置可能不同，因此必须保留 running_* 快照供 RPC 通信和日志追踪使用。
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>

#include "conf_text.h"
#include "retry.h"

typedef struct Aria2Proc {
    HWND            notify_hwnd;
    HANDLE          job_handle;
    HANDLE          process_handle;
    HANDLE          wait_handle;
    ULONGLONG       last_start_tick;
    Aria2Retry      retry;
    volatile LONG   run_gen;
    volatile LONG   shutting_down;
    bool            manual_stopped; /* 用户主动点击「停止 Aria2」，暂停自动拉起 */

    /*
     * 当前正在运行的 aria2c 启动时捕获的 RPC/日志快照。
     * 用户后续修改 aria2.conf 不会改变运行中进程的端口或密钥，
     * 因此优雅退出、热更新 Tracker 与日志路径必须以这组快照为准。
     */
    bool            running_rpc_enabled;
    bool            running_rpc_secure;
    int             running_rpc_port;
    char            running_rpc_secret[ARIA2_CONF_SECRET_MAX];
    WCHAR           running_log_path[MAX_PATH];

    /* 每次 aria2.conf 重载递增；与启动时版本号对比，判断进程是否落后于磁盘配置。 */
    unsigned int    conf_generation;
    unsigned int    launch_conf_generation;

    /* 单趟解析的 aria2.conf 缓存（按 mtime + size 增量校验，未变则零 I/O） */
    bool            conf_exists;
    bool            conf_has_log;
    bool            rpc_enabled;
    bool            rpc_secure;
    FILETIME        conf_mtime;
    DWORD           conf_size_low;
    DWORD           conf_size_high;
    int             rpc_port;
    char            rpc_secret[ARIA2_CONF_SECRET_MAX];

    WCHAR           base_dir[MAX_PATH];
    WCHAR           aria2_exe[MAX_PATH];
    WCHAR           conf_path[MAX_PATH];
    WCHAR           log_path[MAX_PATH];
    WCHAR           download_dir[MAX_PATH];
    WCHAR           input_file[MAX_PATH];
    WCHAR           save_session[MAX_PATH];
} Aria2Proc;

void  aria2_set_process_ecoqos(HANDLE hproc, bool enable);
/* 初始化路径、配置缓存与 Job Object；任何子步骤失败均自动降级而不中断启动。 */
void  aria2_proc_init(Aria2Proc *ctx, HWND notify_hwnd);
void  aria2_proc_refresh_conf_if_changed(Aria2Proc *ctx);
bool  aria2_proc_start(Aria2Proc *ctx);
bool  aria2_proc_restart(Aria2Proc *ctx);
void  aria2_proc_stop_manual(Aria2Proc *ctx);
bool  aria2_proc_is_manual_stopped(const Aria2Proc *ctx);
bool  aria2_proc_retry_gave_up(const Aria2Proc *ctx);
bool  aria2_proc_conf_stale(const Aria2Proc *ctx);
/* 若进程因失败退避或熔断而停机（非手动停止），重置退避计数并返回 true 以便立即重试。 */
bool  aria2_proc_should_retry_on_conf_change(Aria2Proc *ctx);
void  aria2_proc_mark_conf_applied(Aria2Proc *ctx);
DWORD aria2_proc_on_exited(Aria2Proc *ctx, WPARAM run_gen, bool *out_gave_up);
DWORD aria2_proc_on_start_failed(Aria2Proc *ctx, bool *out_gave_up);
bool  aria2_proc_is_running(const Aria2Proc *ctx);
void  aria2_proc_get_download_dir(Aria2Proc *ctx, WCHAR *out_dir, size_t out_cap);
const WCHAR *aria2_proc_active_log_path(const Aria2Proc *ctx);
bool  aria2_rpc_update_trackers_cached(int rpc_port, const char *rpc_secret, const char *trackers_csv);
void  aria2_proc_cleanup(Aria2Proc *ctx);

/*
 * 当 RegisterWaitForSingleObject 因线程池压力失败时返回 true。
 * 此时调用方必须启动 IDT_CHILD_POLL 定时器做 1 秒保底轮询，否则子进程崩溃将无人察觉。
 */
bool aria2_proc_needs_poll(const Aria2Proc *ctx);

/* 当前已启动子进程的代际编号；WM_APP_ARIA2_EXITED 携带此编号以过滤过期退出通知。 */
LONG aria2_proc_current_gen(const Aria2Proc *ctx);

#endif /* ARIA2_PROC_H */
