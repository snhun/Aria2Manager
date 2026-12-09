#ifndef ARIA2_PROC_H
#define ARIA2_PROC_H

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

    /*
     * Snapshot of the RPC settings the *running* process was launched with.
     * aria2 only reads aria2.conf at start-up, so after a hot reload these can
     * differ from the cached values and must win when talking to the process.
     */
    bool            running_rpc_enabled;
    bool            running_rpc_secure;
    int             running_rpc_port;
    char            running_rpc_secret[ARIA2_CONF_SECRET_MAX];
    WCHAR           running_log_path[MAX_PATH];

    /* Bumped on every aria2.conf reload; compared with the value captured at
       launch to tell whether the running process predates the current config. */
    unsigned int    conf_generation;
    unsigned int    launch_conf_generation;

    /* Single-pass cached aria2.conf values with mtime + size validation */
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
} Aria2Proc;

void  aria2_set_process_ecoqos(HANDLE hproc, bool enable);
/* Cannot fail in a way the caller could act on: every sub-step degrades to a
   working-but-limited mode (no job object, no conf cache) on its own. */
void  aria2_proc_init(Aria2Proc *ctx, HWND notify_hwnd);
void  aria2_proc_refresh_conf_if_changed(Aria2Proc *ctx);
bool  aria2_proc_start(Aria2Proc *ctx);
bool  aria2_proc_restart(Aria2Proc *ctx);
bool  aria2_proc_conf_stale(const Aria2Proc *ctx);
bool  aria2_proc_rearm_if_gave_up(Aria2Proc *ctx);
void  aria2_proc_mark_conf_applied(Aria2Proc *ctx);
DWORD aria2_proc_on_exited(Aria2Proc *ctx, WPARAM run_gen, bool *out_gave_up);
DWORD aria2_proc_on_start_failed(Aria2Proc *ctx, bool *out_gave_up);
bool  aria2_proc_is_running(const Aria2Proc *ctx);
void  aria2_proc_get_download_dir(Aria2Proc *ctx, WCHAR *out_dir, size_t out_cap);
const WCHAR *aria2_proc_active_log_path(const Aria2Proc *ctx);
bool  aria2_rpc_update_trackers_cached(int rpc_port, const char *rpc_secret, const char *trackers_csv);
void  aria2_proc_cleanup(Aria2Proc *ctx);

/*
 * True when the exit of the running child is not covered by a registered wait
 * callback (RegisterWaitForSingleObject can fail under thread-pool pressure).
 * The caller then has to poll aria2_proc_is_running() instead, otherwise a dead
 * aria2 would go unnoticed and never be restarted.
 */
bool aria2_proc_needs_poll(const Aria2Proc *ctx);

/* Generation of the currently launched child; WM_APP_ARIA2_EXITED carries it. */
LONG aria2_proc_current_gen(const Aria2Proc *ctx);

#endif /* ARIA2_PROC_H */
