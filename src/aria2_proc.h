#ifndef ARIA2_PROC_H
#define ARIA2_PROC_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>

typedef struct Aria2Proc {
    HWND        notify_hwnd;
    HANDLE      job_handle;
    HANDLE      process_handle;
    HANDLE      wait_handle;
    DWORD       process_id;
    ULONGLONG   last_start_tick;
    DWORD       backoff_ms;
    bool        shutting_down;

    /* Single-pass cached aria2.conf values to avoid repeated disk I/O */
    bool        conf_exists;
    bool        conf_has_log;
    int         rpc_port;
    char        rpc_secret[256];

    WCHAR       base_dir[MAX_PATH];
    WCHAR       aria2_exe[MAX_PATH];
    WCHAR       conf_path[MAX_PATH];
    WCHAR       log_path[MAX_PATH];
    WCHAR       download_dir[MAX_PATH];
    WCHAR       input_file[MAX_PATH];
} Aria2Proc;

/* Initialize process supervisor, Job Object, and single-pass config cache */
bool aria2_proc_init(Aria2Proc *ctx, HWND notify_hwnd);

/* Refresh cached fields from aria2.conf in a single file read */
void aria2_proc_reload_conf_cache(Aria2Proc *ctx);

/* Launch aria2c.exe using CREATE_NO_WINDOW and writing logs to aria2.log */
bool aria2_proc_start(Aria2Proc *ctx);

/* Fast graceful stop of aria2c.exe (flushes session via cached RPC), bounded fallback */
void aria2_proc_stop(Aria2Proc *ctx);

/* Restart aria2c.exe immediately (reloads conf cache and resets backoff) */
bool aria2_proc_restart(Aria2Proc *ctx);

/* Called from UI thread on WM_APP_ARIA2_EXITED; returns delay_ms for backoff timer (0 = do not restart) */
DWORD aria2_proc_on_exited(Aria2Proc *ctx);

/* Check if aria2c.exe is currently alive */
bool aria2_proc_is_running(const Aria2Proc *ctx);

/* Copy cached download directory into out_dir (falls back to base_dir) */
void aria2_proc_get_download_dir(const Aria2Proc *ctx, WCHAR *out_dir, size_t out_cap);

/* Hot-apply updated bt-tracker list using cached RPC port & secret (zero disk read) */
bool aria2_rpc_update_trackers_cached(int rpc_port, const char *rpc_secret, const char *trackers_csv);

/* Clean up handles and terminate child process via Job Object */
void aria2_proc_cleanup(Aria2Proc *ctx);

#endif /* ARIA2_PROC_H */
