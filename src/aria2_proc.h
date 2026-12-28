#ifndef ARIA2_PROC_H
#define ARIA2_PROC_H

/*
 * Aria2 子进程生命周期、配置缓存与本机 JSON-RPC 传输管理
 *
 * 第一性原理设计：
 *   - 进程隔离与防残留：把 aria2c.exe 放入 Win32 Job Object（设置 KILL_ON_JOB_CLOSE），
 *     检查创建、限额设置与进程分配返回值；若系统限制导致隔离失效，持久暴露降级状态。
 *   - 零线程池监管：直接把 process_handle 交给主循环的 MsgWaitForMultipleObjectsEx 等待，
 *     避免 RegisterWaitForSingleObject 提前拉起 Windows 线程池并常驻额外线程与内存。
 *   - 退出保数据：配置未显式禁用 save-session 且未单独指定 input-file 时自动补齐
 *     aria2.session 读写闭环；正常退出或 Windows 关机时，在单一单调 deadline 预算内
 *     先调用 aria2.saveSession 同步落盘，再发 aria2.shutdown 并短等（上游 shutdown 本身
 *     延迟 3 秒才停机，不空等、不发无效的 forceShutdown），最后 TerminateProcess 兜底。
 *   - 运行期快照分离：aria2c 只在启动瞬间读取 aria2.conf；热重载后新配置和当前运行
 *     进程的配置可能不同，因此必须保留 running_* 快照供 RPC 通信和日志追踪使用。
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>

#include "conf_text.h"
#include "retry.h"

typedef struct Aria2Proc {
    HANDLE          job_handle;
    HANDLE          process_handle;
    ULONGLONG       last_start_tick;
    Aria2Retry      retry;
    bool            manual_stopped; /* 用户主动点击「停止 Aria2」，暂停自动拉起 */

    /*
     * 当前正在运行的 aria2c 启动时捕获的 RPC/日志/隔离快照。
     * 用户后续修改 aria2.conf 不会改变运行中进程的端口或密钥，
     * 因此优雅退出、热更新 Tracker 与日志路径必须以这组快照为准。
     */
    bool            running_rpc_enabled;
    bool            running_rpc_secure;
    bool            running_has_save_session;
    bool            running_job_protected;
    bool            running_rpc_secret_overflow; /* 配置 secret 超长被丢弃：不发空 token RPC */
    bool            running_rpc_secret_autogen;  /* 本次运行由管理器自动生成回环随机密钥 */
    int             running_rpc_port;
    char            running_rpc_secret[ARIA2_CONF_SECRET_MAX];
    WCHAR           running_log_path[MAX_PATH];

    /* 仅当配置存在性或内容哈希（超大文件为 size+mtime）真正变化时递增，避免 touch 误报需重启。 */
    unsigned int    conf_generation;
    unsigned int    launch_conf_generation;
    uint64_t        conf_content_hash;
    bool            conf_hash_valid;
    unsigned int    conf_missing_streak; /* 连续观测到 conf 不存在的次数（防抖原子替换间隙） */

    /* 单趟解析的 aria2.conf 缓存（按 mtime + size 增量校验，未变则零 I/O） */
    bool            conf_exists;
    bool            conf_readable;
    bool            conf_oversized;
    bool            conf_has_log_key;
    bool            conf_has_log_level;
    bool            conf_has_input_file_key;
    bool            conf_has_save_session_key;
    bool            conf_has_invalid_option;
    bool            rpc_enabled;
    bool            rpc_secure;
    bool            rpc_allow_origin_all;
    bool            rpc_secret_overflow;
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

void   aria2_set_process_ecoqos(HANDLE hproc, bool enable);
/* 初始化路径、配置缓存与 Job Object；任何子步骤失败均记录降级状态而不中断启动。 */
bool   aria2_proc_init(Aria2Proc *ctx);
/* 轻量刷新：size+mtime 未变且缓存可读时零 ReadFile/零锁等待快返回；供 UI 点击惰性刷新使用。 */
void   aria2_proc_refresh_conf_if_changed(Aria2Proc *ctx);
/* 强制刷新：始终按磁盘内容哈希全量核对；供 conf_watch 通知与启动前强读兜底 FAT32 同尺寸改写。 */
void   aria2_proc_refresh_conf_force(Aria2Proc *ctx);
bool   aria2_proc_start(Aria2Proc *ctx);
bool   aria2_proc_restart(Aria2Proc *ctx);
bool   aria2_proc_stop_manual(Aria2Proc *ctx);
bool   aria2_proc_is_manual_stopped(const Aria2Proc *ctx);
bool   aria2_proc_retry_gave_up(const Aria2Proc *ctx);
bool   aria2_proc_conf_stale(const Aria2Proc *ctx);
/* 若进程因失败退避或熔断而停机（非手动停止），重置退避计数并返回 true 以便立即重试。 */
bool   aria2_proc_should_retry_on_conf_change(Aria2Proc *ctx);
void   aria2_proc_mark_conf_applied(Aria2Proc *ctx);
/* 当 process_handle 被主循环检测到已触发退出时调用，回收句柄并返回退避重启延时。 */
DWORD  aria2_proc_on_exited(Aria2Proc *ctx, bool *out_gave_up);
DWORD  aria2_proc_on_start_failed(Aria2Proc *ctx, bool *out_gave_up);
bool   aria2_proc_is_running(const Aria2Proc *ctx);
/* 返回可供主循环直接等待的子进程句柄；未启动时返回 NULL。 */
HANDLE aria2_proc_wait_handle(const Aria2Proc *ctx);
void   aria2_proc_get_download_dir(Aria2Proc *ctx, WCHAR *out_dir, size_t out_cap);
const WCHAR *aria2_proc_active_log_path(const Aria2Proc *ctx);
bool   aria2_rpc_update_trackers_cached(int rpc_port, const char *rpc_secret, const char *trackers_csv);
void   aria2_proc_cleanup(Aria2Proc *ctx);

#endif /* ARIA2_PROC_H */
