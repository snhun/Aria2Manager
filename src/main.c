#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aria2_proc.h"
#include "conf_watch.h"
#include "crash.h"
#include "i18n.h"
#include "log_viewer.h"
#include "resource.h"
#include "shell_open.h"
#include "tracker_updater.h"
#include "tray.h"
#include "win_io.h"

#define IDLE_MEM_TRIM_DELAY_MS      5000UL
#define TRAY_RETRY_INTERVAL_MS      1500UL
#define TRAY_RETRY_MAX_ATTEMPTS     20U
#define CONF_UNREADABLE_MAX_RETRIES 3U
#define ALREADY_RUNNING_THROTTLE_MS 3000ULL

static const WCHAR kWindowClass[]      = L"Aria2ManagerHiddenWnd";
static const WCHAR kMutexNameGlobal[]  = L"Global\\Aria2Manager_SingleInstance_Mutex";
static const WCHAR kMutexNameLocal[]   = L"Local\\Aria2Manager_SingleInstance_Mutex";

typedef struct AppContext {
    HINSTANCE    hinst;
    Aria2Proc    proc;
    TrayState    tray;
    LogViewer    log_viewer;
    unsigned int tray_retry_count;
    unsigned int last_handled_conf_gen;
    unsigned int conf_unreadable_retries;
    bool         last_handled_oversized;
    bool         cleaned_up;
    bool         shutdown_reason_set;
    bool         startup_notice_shown;
    bool         warned_job_degraded;
    bool         warned_secret_overflow;
    ULONGLONG    last_already_running_tick;
} AppContext;

static AppContext g_app;

bool i18n_is_zh(void) {
    static int cached = -1;
    if (cached < 0) {
        LANGID lang = GetUserDefaultUILanguage();
        cached = (PRIMARYLANGID(lang) == LANG_CHINESE) ? 1 : 0;
    }
    return cached != 0;
}

static void reclaim_idle_memory(void) {
    /* 温和归还空闲工作集，不再调用 HeapCompact 避免遍历堆页与后续硬缺页卡顿。 */
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static void schedule_idle_mem_trim(HWND hwnd) {
    if (!hwnd || g_app.cleaned_up) return;
    SetTimer(hwnd, IDT_IDLE_MEM_TRIM, IDLE_MEM_TRIM_DELAY_MS, NULL);
}

static void show_conf_oversized_balloon(void) {
    tray_show_balloon(&g_app.tray,
                      i18n_tr(L"aria2.conf 超过 512KB 管理上限", L"aria2.conf Exceeds 512KB Limit"),
                      i18n_tr(L"aria2c 虽可读取该文件，但管理器无法确认真实 RPC 参数；为避免退出时误杀丢会话，已拒绝托管启动。请将 aria2.conf 精简到 512KB 以下。",
                              L"aria2c can read this file, but the manager cannot verify its real RPC settings, so managed start was refused to prevent session loss on exit. Reduce aria2.conf below 512KB."),
                      true);
}

/* Retry with backoff after a failed start; report once the budget is exhausted. */
static void schedule_start_retry_or_report(HWND hwnd, bool user_initiated) {
    if (g_app.proc.conf_oversized) {
        /* 超 512KB 在精简配置前重试毫无意义：不记失败退避、不挂退避定时器。 */
        KillTimer(hwnd, IDT_RESTART_BACKOFF);
        if (user_initiated) {
            show_conf_oversized_balloon();
        }
        return;
    }
    bool gave_up = false;
    DWORD retry_ms = aria2_proc_on_start_failed(&g_app.proc, &gave_up);
    if (retry_ms > 0) {
        SetTimer(hwnd, IDT_RESTART_BACKOFF, retry_ms, NULL);
    } else if (gave_up) {
        tray_show_balloon(&g_app.tray,
                          i18n_tr(L"Aria2 启动失败", L"Aria2 Failed to Start"),
                          i18n_tr(L"无法启动同目录 aria2c.exe，已暂停自动重启。请检查文件与配置。",
                                  L"Could not start aria2c.exe from the app folder; auto-restart paused. Check the file and config."),
                          true);
    }
}

static void after_start_attempt(HWND hwnd, bool started, bool user_initiated) {
    if (started) {
        KillTimer(hwnd, IDT_RESTART_BACKOFF);
        if (g_app.proc.running_job_protected) {
            g_app.warned_job_degraded = false;
        }
        if (!g_app.proc.running_rpc_secret_overflow) {
            g_app.warned_secret_overflow = false;
        }
        if (g_app.startup_notice_shown && g_app.tray.icon_added) {
            if (g_app.proc.running_rpc_secret_overflow && !g_app.warned_secret_overflow) {
                g_app.warned_secret_overflow = true;
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"rpc-secret 超出管理器长度上限", L"rpc-secret Too Long for Manager"),
                                  i18n_tr(L"密钥超过 255 字节，管理器无法携带完整 token；退出时将跳过 RPC 直接结束进程，下载进度可能丢失。请将 rpc-secret 缩短到 255 字节以内。",
                                          L"The secret exceeds 255 bytes, so the manager cannot send a complete token. Exit skips RPC and terminates aria2c directly, risking download progress. Shorten rpc-secret to 255 bytes or fewer."),
                                  true);
            } else if (!g_app.proc.running_job_protected && !g_app.warned_job_degraded) {
                g_app.warned_job_degraded = true;
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"进程隔离已降级", L"Process Isolation Degraded"),
                                  i18n_tr(L"无法将 aria2c 加入 Job Object，管理器被强杀时 aria2c 可能残留运行。",
                                          L"Could not assign aria2c to a Job Object; killing the manager may leave aria2c running."),
                                  true);
            }
        }
    } else {
        schedule_start_retry_or_report(hwnd, user_initiated);
    }
    tray_update_status(&g_app.tray, &g_app.proc);
    log_viewer_set_path(&g_app.log_viewer, aria2_proc_active_log_path(&g_app.proc));
    g_app.last_handled_conf_gen = g_app.proc.conf_generation;
    g_app.last_handled_oversized = g_app.proc.conf_oversized;
}

static void handle_aria2_exited(HWND hwnd) {
    if (g_app.cleaned_up) return;
    bool gave_up = false;
    DWORD delay_ms = aria2_proc_on_exited(&g_app.proc, &gave_up);
    tray_update_status(&g_app.tray, &g_app.proc);
    if (delay_ms > 0) {
        SetTimer(hwnd, IDT_RESTART_BACKOFF, delay_ms, NULL);
    } else {
        KillTimer(hwnd, IDT_RESTART_BACKOFF);
        if (gave_up) {
            tray_show_balloon(&g_app.tray,
                              i18n_tr(L"Aria2 异常退出", L"Aria2 Stopped Unexpectedly"),
                              i18n_tr(L"Aria2 连续启动失败，已暂停自动重启。请检查 aria2.conf 或运行日志。",
                                      L"Aria2 failed repeatedly; auto-restart paused. Check aria2.conf or the log."),
                              true);
        }
    }
}

static void refresh_conf_and_apply(HWND hwnd) {
    if (g_app.cleaned_up) return;
    /* 目录监听已确认 aria2.conf 发生写入，绕过 mtime+size 捷径直接按内容哈希核对。 */
    unsigned int prev_gen = g_app.last_handled_conf_gen;
    bool prev_oversized = g_app.last_handled_oversized;
    aria2_proc_refresh_conf_force(&g_app.proc);

    if (g_app.proc.conf_missing_streak > 0) {
        /* 首次观测缺失等待第 2 次确认：安排短延时复核，暂不落账 last_handled_*。 */
        conf_watch_schedule_recheck(hwnd);
        tray_update_status(&g_app.tray, &g_app.proc);
        log_viewer_set_path(&g_app.log_viewer, aria2_proc_active_log_path(&g_app.proc));
        return;
    }

    if (g_app.proc.conf_exists && !g_app.proc.conf_readable && !g_app.proc.conf_oversized) {
        /* 锁文件或暂不可读：最多 3 次短延时复核，避免持久 ACL 拒绝下无限轮询；暂不落账 last_handled_*。 */
        if (g_app.conf_unreadable_retries < CONF_UNREADABLE_MAX_RETRIES) {
            g_app.conf_unreadable_retries++;
            conf_watch_schedule_recheck(hwnd);
        }
        tray_update_status(&g_app.tray, &g_app.proc);
        log_viewer_set_path(&g_app.log_viewer, aria2_proc_active_log_path(&g_app.proc));
        return;
    }
    g_app.conf_unreadable_retries = 0;

    g_app.last_handled_conf_gen = g_app.proc.conf_generation;
    g_app.last_handled_oversized = g_app.proc.conf_oversized;

    /*
     * Only a real content/existence change (conf_generation bump) may re-arm
     * the retry backoff. A plain touch or a degraded-mode poll must never
     * clear the circuit-breaker failures and cause a restart loop. Oversized
     * refusal leaves failures==0, so shrinking below 512KB re-arms once too
     * (never when manually stopped, never while still oversized).
     */
    if (g_app.proc.conf_generation != prev_gen &&
        !g_app.proc.conf_oversized &&
        !aria2_proc_is_running(&g_app.proc) &&
        !aria2_proc_is_manual_stopped(&g_app.proc) &&
        (aria2_proc_should_retry_on_conf_change(&g_app.proc) || prev_oversized)) {
        KillTimer(hwnd, IDT_RESTART_BACKOFF);
        after_start_attempt(hwnd, aria2_proc_start(&g_app.proc), false);
    } else {
        tray_update_status(&g_app.tray, &g_app.proc);
        log_viewer_set_path(&g_app.log_viewer, aria2_proc_active_log_path(&g_app.proc));
    }
}

static void handle_conf_changed(HWND hwnd) {
    refresh_conf_and_apply(hwnd);
}

/*
 * Surface one-shot start-up diagnostics (previous crash dump or degraded RPC
 * mode) once the tray icon actually exists. At Windows logon Explorer may not
 * be ready yet, so showing the balloon directly in wWinMain silently drops it;
 * retrying here from IDT_TRAY_RETRY / TaskbarCreated guarantees delivery once.
 */
static void show_startup_notice_once(void) {
    if (g_app.startup_notice_shown || g_app.cleaned_up || !g_app.tray.icon_added) return;
    g_app.startup_notice_shown = true;

    bool had_crash = crash_handler_has_previous_dump();

    const WCHAR *op_title = NULL;
    const WCHAR *op_msg = NULL;
    if (!aria2_proc_is_running(&g_app.proc) && !win_file_exists(g_app.proc.aria2_exe)) {
        op_title = i18n_tr(L"未找到 aria2c.exe", L"aria2c.exe Not Found");
        op_msg = i18n_tr(L"同目录下缺少 aria2c.exe，请放入程序目录后点击“启动 Aria2”。",
                         L"aria2c.exe is missing from the app folder. Place it next to this program and click Start Aria2.");
    } else if (g_app.proc.conf_exists && g_app.proc.conf_oversized) {
        op_title = i18n_tr(L"aria2.conf 超过 512KB 管理上限", L"aria2.conf Exceeds 512KB Limit");
        op_msg = i18n_tr(L"aria2c 虽可读取该文件，但管理器无法确认真实 RPC 参数；为避免退出时误杀丢会话，已拒绝托管启动。请将 aria2.conf 精简到 512KB 以下。",
                         L"aria2c can read this file, but the manager cannot verify its real RPC settings, so managed start was refused to prevent session loss on exit. Reduce aria2.conf below 512KB.");
    } else if (g_app.proc.conf_exists && g_app.proc.rpc_secret_overflow) {
        g_app.warned_secret_overflow = true;
        op_title = i18n_tr(L"rpc-secret 超出管理器长度上限", L"rpc-secret Too Long for Manager");
        op_msg = i18n_tr(L"密钥超过 255 字节，管理器无法携带完整 token；退出时将跳过 RPC 直接结束进程，下载进度可能丢失。请将 rpc-secret 缩短到 255 字节以内。",
                         L"The secret exceeds 255 bytes, so the manager cannot send a complete token. Exit skips RPC and terminates aria2c directly, risking download progress. Shorten rpc-secret to 255 bytes or fewer.");
    } else if (g_app.proc.conf_exists && g_app.proc.conf_has_invalid_option) {
        op_title = i18n_tr(L"aria2.conf 包含非法参数", L"Invalid Option in aria2.conf");
        op_msg = i18n_tr(L"检测到布尔值、RPC 端口或 rpc-secret 不符合 aria2 规范（布尔仅接受小写 true/false，rpc-secret 不能为空），请检查配置。",
                         L"An invalid boolean, RPC port or rpc-secret was found in aria2.conf (booleans must be lowercase true/false; rpc-secret cannot be empty).");
    } else if (g_app.proc.conf_exists && g_app.proc.conf_readable && !g_app.proc.rpc_enabled) {
        op_title = i18n_tr(L"aria2.conf 未启用 enable-rpc", L"enable-rpc Is Off in aria2.conf");
        op_msg = i18n_tr(L"退出时将直接结束 aria2c，未刷盘的会话进度可能丢失。",
                         L"aria2c will be terminated on exit; unsaved session progress may be lost.");
    } else if (g_app.proc.conf_exists && g_app.proc.rpc_secure) {
        op_title = i18n_tr(L"aria2.conf 启用了 rpc-secure", L"rpc-secure Is On in aria2.conf");
        op_msg = i18n_tr(L"管理器无法通过 HTTPS 连接本机 RPC：退出将直接结束 aria2c，BT Tracker 也无法热生效。",
                         L"The manager cannot reach a HTTPS RPC endpoint: aria2c will be terminated on exit and tracker changes cannot apply live.");
    } else if (aria2_proc_is_running(&g_app.proc) && !g_app.proc.running_job_protected) {
        g_app.warned_job_degraded = true;
        op_title = i18n_tr(L"进程隔离已降级", L"Process Isolation Degraded");
        op_msg = i18n_tr(L"无法将 aria2c 加入 Job Object，管理器被强杀时 aria2c 可能残留运行。",
                         L"Could not assign aria2c to a Job Object; killing the manager may leave aria2c running.");
    } else if (g_app.proc.conf_exists && g_app.proc.rpc_enabled && !g_app.proc.rpc_secure &&
               g_app.proc.rpc_allow_origin_all && g_app.proc.rpc_secret[0] == '\0') {
        op_title = i18n_tr(L"本机 RPC 未设置密钥", L"Local RPC Has No Secret");
        op_msg = i18n_tr(L"aria2.conf 已开启 rpc-allow-origin-all=true 且未设置 rpc-secret，建议设置密钥或关闭跨源访问。",
                         L"rpc-allow-origin-all=true is enabled without rpc-secret. Set a secret or disable CORS.");
    }

    if (had_crash && op_msg) {
        /* 同时存在新崩溃与当前运行/配置告警时合并展示，避免崩溃提示屏蔽更紧急的诊断告警。 */
        WCHAR combined[256];
        _snwprintf(combined, sizeof(combined) / sizeof(WCHAR),
                   i18n_tr(L"%ls\n（另：上次运行异常退出，已保存崩溃转储到 crashdumps。）",
                           L"%ls\n(Also: previous run crashed; dump saved in crashdumps.)"),
                   op_msg);
        combined[(sizeof(combined) / sizeof(WCHAR)) - 1] = L'\0';
        tray_show_balloon(&g_app.tray, op_title, combined, true);
    } else if (op_msg) {
        tray_show_balloon(&g_app.tray, op_title, op_msg, true);
    } else if (had_crash) {
        WCHAR dump_dir[MAX_PATH];
        WCHAR dump_msg[MAX_PATH + 64];
        crash_handler_get_dir(dump_dir, MAX_PATH);
        _snwprintf(dump_msg, sizeof(dump_msg) / sizeof(WCHAR),
                   i18n_tr(L"已保存崩溃转储到 %ls，可用于定位问题。",
                           L"A crash dump was saved to %ls for diagnosis."),
                   dump_dir);
        dump_msg[(sizeof(dump_msg) / sizeof(WCHAR)) - 1] = L'\0';
        tray_show_balloon(&g_app.tray,
                          i18n_tr(L"上次运行异常退出", L"Previous Run Crashed"),
                          dump_msg, true);
    }
}

static void set_efficiency_mode(bool enable) {
    HANDLE self = GetCurrentProcess();
    SetPriorityClass(self, enable ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);
    aria2_set_process_ecoqos(self, enable);
}

/*
 * Shutdown order matters. Windows only allows a few seconds between
 * WM_ENDSESSION and the kill (HungAppTimeout, 5 s by default).
 * aria2_proc_cleanup bounds process stop under one monotonic budget
 * (<= 2600 ms on shutdown, <= 1450 ms on manual exit). Signal the tracker
 * worker first (non-blocking), cancel the directory watch with a bounded
 * wait, flush aria2.session, then join the worker (<= 300 ms wait) and tear
 * down local handles, leaving ample margin inside the 5 s window.
 */
static void cleanup_once(void) {
    if (g_app.cleaned_up) return;
    g_app.cleaned_up = true;

    set_efficiency_mode(false);
    tracker_updater_cancel_begin();
    conf_watch_stop();                 /* bounded cancel: non-blocking normally, <= 1 s worst case */

    aria2_proc_cleanup(&g_app.proc);   /* critical: flush aria2.session */

    tracker_updater_cancel();          /* short join (<= 300 ms) of any still-running worker */
    log_viewer_close(&g_app.log_viewer);
    /* 仅在本次运行已展示启动提示且正常退出清理完成后，才抑制下次启动的崩溃提醒；进程再次崩溃退出则仍会提醒。 */
    if (g_app.startup_notice_shown) {
        crash_handler_mark_notified();
    }
    tray_cleanup(&g_app.tray);
}

/* Both shutdown paths (Exit/WM_CLOSE and WM_ENDSESSION) stop every timer. */
static void kill_all_timers(HWND hwnd) {
    KillTimer(hwnd, IDT_RESTART_BACKOFF);
    KillTimer(hwnd, IDT_IDLE_MEM_TRIM);
    KillTimer(hwnd, IDT_TRAY_RETRY);
    KillTimer(hwnd, IDT_CONF_DEBOUNCE);
}

static void shutdown_and_exit(HWND hwnd) {
    kill_all_timers(hwnd);
    cleanup_once();
    DestroyWindow(hwnd);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (g_app.tray.taskbar_created_msg != 0 && msg == g_app.tray.taskbar_created_msg) {
        if (!g_app.cleaned_up) {
            KillTimer(hwnd, IDT_TRAY_RETRY);
            g_app.tray_retry_count = 0;
            if (tray_add_or_restore(&g_app.tray, &g_app.proc)) {
                show_startup_notice_once();
            } else {
                SetTimer(hwnd, IDT_TRAY_RETRY, TRAY_RETRY_INTERVAL_MS, NULL);
            }
        }
        return 0;
    }

    switch (msg) {
    case WM_APP_TRAYICON:
        if (g_app.cleaned_up) return 0;
        if (LOWORD(lparam) == WM_RBUTTONUP || LOWORD(lparam) == WM_CONTEXTMENU) {
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            tray_show_menu(&g_app.tray, &g_app.proc,
                           log_viewer_is_open(&g_app.log_viewer),
                           tracker_updater_is_busy());
        } else if (LOWORD(lparam) == WM_LBUTTONDBLCLK) {
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            log_viewer_restore_or_toggle(&g_app.log_viewer, hwnd, g_app.hinst, aria2_proc_active_log_path(&g_app.proc));
        }
        return 0;

    case WM_APP_LOG_CLOSED:
        schedule_idle_mem_trim(hwnd);
        return 0;

    case WM_APP_ALREADY_RUNNING: {
        if (g_app.cleaned_up) return 0;
        ULONGLONG now = GetTickCount64();
        if (g_app.last_already_running_tick != 0 &&
            now - g_app.last_already_running_tick < ALREADY_RUNNING_THROTTLE_MS) {
            return 0;
        }
        g_app.last_already_running_tick = now;
        if (!g_app.tray.icon_added) {
            tray_add_or_restore(&g_app.tray, &g_app.proc);
        }
        tray_show_balloon(&g_app.tray,
                          i18n_tr(L"Aria2 管理器已在运行", L"Aria2 Manager Already Running"),
                          i18n_tr(L"程序已在系统托盘后台运行，右键托盘图标可打开菜单。",
                                  L"Already running in the system tray. Right-click the tray icon to open the menu."),
                          false);
        return 0;
    }

    case WM_APP_TRACKERS_DONE: {
        if (g_app.cleaned_up || tracker_updater_is_busy()) return 0;
        tracker_updater_reap_thread();
        unsigned long count = (unsigned long)(size_t)lparam;
        if (wparam == TRACKER_UPDATE_WRITTEN) {
            aria2_proc_refresh_conf_force(&g_app.proc);
            bool written_matches = tracker_updater_matches_written_meta(
                &g_app.proc.conf_mtime, g_app.proc.conf_size_low, g_app.proc.conf_size_high);
            if (written_matches) {
                /* 仅由我们写入 Tracker 引起的改动不视为用户修复配置，避免误触发已熔断重启。 */
                g_app.last_handled_conf_gen = g_app.proc.conf_generation;
                g_app.last_handled_oversized = g_app.proc.conf_oversized;
            }
            bool conf_clean = false;
            char *clean_csv = tracker_updater_take_pending_trackers(&conf_clean);
            bool running = aria2_proc_is_running(&g_app.proc);
            bool applied = false;
            if (clean_csv && running && g_app.proc.running_rpc_enabled && !g_app.proc.running_rpc_secure &&
                !g_app.proc.running_rpc_secret_overflow) {
                applied = aria2_rpc_update_trackers_cached(
                    g_app.proc.running_rpc_port, g_app.proc.running_rpc_secret, clean_csv);
            }
            free(clean_csv);

            WCHAR msg_buf[160];
            if (applied) {
                _snwprintf(msg_buf, sizeof(msg_buf) / sizeof(WCHAR),
                           i18n_tr(L"已写入 %lu 条 BT Tracker 到 aria2.conf 并热生效。",
                                   L"Updated %lu BT trackers in aria2.conf and applied live."),
                           count);
            } else if (running) {
                _snwprintf(msg_buf, sizeof(msg_buf) / sizeof(WCHAR),
                           i18n_tr(L"已写入 %lu 条 BT Tracker 到 aria2.conf（重启 Aria2 后生效）。",
                                   L"Updated %lu BT trackers in aria2.conf (restart Aria2 to apply)."),
                           count);
            } else {
                _snwprintf(msg_buf, sizeof(msg_buf) / sizeof(WCHAR),
                           i18n_tr(L"已写入 %lu 条 BT Tracker 到 aria2.conf（下次启动 Aria2 时生效）。",
                                   L"Updated %lu BT trackers in aria2.conf (takes effect on next start)."),
                           count);
            }
            msg_buf[(sizeof(msg_buf) / sizeof(WCHAR)) - 1] = L'\0';
            if (applied && conf_clean && written_matches) {
                /* Only clear stale flag if the file on disk still matches what we wrote. */
                aria2_proc_mark_conf_applied(&g_app.proc);
            }
            tray_update_status(&g_app.tray, &g_app.proc);
            tray_show_balloon(&g_app.tray,
                              i18n_tr(L"BT Tracker 更新成功", L"BT Trackers Updated"),
                              msg_buf, false);
        } else if (wparam == TRACKER_UPDATE_NO_CONF) {
            tray_show_balloon(&g_app.tray,
                              i18n_tr(L"未找到配置文件", L"Config File Not Found"),
                              i18n_tr(L"同目录下不存在 aria2.conf，BT Tracker 列表未写入。",
                                      L"aria2.conf was not found in the app folder; the tracker list was not written."),
                              true);
        } else if (wparam == TRACKER_UPDATE_WRITE_FAILED) {
            tray_show_balloon(&g_app.tray,
                              i18n_tr(L"BT Tracker 写入失败", L"BT Tracker Write Failed"),
                              i18n_tr(L"无法写入 aria2.conf：请检查文件权限、大小（上限 512 KB），并确认其为 UTF-8/ANSI 纯文本（不支持 UTF-16 或含 NUL 字节）。",
                                      L"Could not write aria2.conf: check permissions and 512 KB size limit, and verify it is UTF-8/ANSI plain text (UTF-16 or NUL bytes unsupported)."),
                              true);
        } else {
            tray_show_balloon(&g_app.tray,
                              i18n_tr(L"BT Tracker 获取失败", L"BT Tracker Fetch Failed"),
                              i18n_tr(L"无法从在线镜像获取 BT Tracker 列表，请检查网络连接后重试。",
                                      L"Could not fetch the BT tracker list from online mirrors; check your network connection and retry."),
                              true);
        }
        schedule_idle_mem_trim(hwnd);
        return 0;
    }

    case WM_TIMER:
        if (wparam == IDT_RESTART_BACKOFF) {
            KillTimer(hwnd, IDT_RESTART_BACKOFF);
            if (!g_app.cleaned_up &&
                !aria2_proc_is_manual_stopped(&g_app.proc) &&
                !aria2_proc_retry_gave_up(&g_app.proc)) {
                after_start_attempt(hwnd, aria2_proc_start(&g_app.proc), false);
            }
        } else if (wparam == IDT_IDLE_MEM_TRIM) {
            KillTimer(hwnd, wparam);
            if (!g_app.cleaned_up) {
                conf_watch_on_idle_timer(hwnd);
                if (conf_watch_take_degraded_poll()) {
                    refresh_conf_and_apply(hwnd);
                }
                /* Non-blocking 0 ms reap; a handle not yet exited is left to later maintenance or the next start. */
                tracker_updater_reap_thread();
                if (!g_app.tray.menu_open &&
                    !log_viewer_is_active(&g_app.log_viewer) &&
                    !tracker_updater_is_busy()) {
                    reclaim_idle_memory();
                }
            }
        } else if (wparam == IDT_CONF_DEBOUNCE) {
            if (!g_app.cleaned_up) {
                if (conf_watch_on_debounce_timer(hwnd)) {
                    handle_conf_changed(hwnd);
                } else if (conf_watch_take_degraded_poll()) {
                    refresh_conf_and_apply(hwnd);
                }
            }
        } else if (wparam == IDT_TRAY_RETRY) {
            if (g_app.cleaned_up) {
                KillTimer(hwnd, IDT_TRAY_RETRY);
                g_app.tray_retry_count = 0;
            } else if (tray_add_or_restore(&g_app.tray, &g_app.proc)) {
                KillTimer(hwnd, IDT_TRAY_RETRY);
                g_app.tray_retry_count = 0;
                show_startup_notice_once();
            } else if (++g_app.tray_retry_count >= TRAY_RETRY_MAX_ATTEMPTS) {
                KillTimer(hwnd, IDT_TRAY_RETRY);
                g_app.tray_retry_count = 0;
            }
        }
        return 0;

    /* 仅在启动、关闭日志窗口、完成 Tracker 更新等重内存事件后裁剪工作集，
       避免常规菜单操作或系统广播后强行逐出代码页造成交互卡顿。 */

    case 0x02E0 /* WM_DPICHANGED */:
        if (!g_app.cleaned_up) {
            tray_reload_icons(&g_app.tray, g_app.hinst, (UINT)HIWORD(wparam), &g_app.proc);
        }
        return 0;

    case WM_COMMAND:
        if (g_app.cleaned_up) return 0;
        switch (LOWORD(wparam)) {
        case IDM_OPEN_DOWNLOAD_DIR: {
            WCHAR dl_dir[MAX_PATH];
            aria2_proc_get_download_dir(&g_app.proc, dl_dir, MAX_PATH);
            if (!shell_open_path(dl_dir)) {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"无法打开目录", L"Could Not Open Folder"),
                                  i18n_tr(L"启动资源管理器失败，请检查目录路径是否有效。",
                                          L"Failed to launch Explorer; check that the folder path is valid."),
                                  true);
            }
            break;
        }
        case IDM_EDIT_CONFIG: {
            if (win_file_exists(g_app.proc.conf_path)) {
                if (!shell_open_text_file(g_app.proc.conf_path)) {
                    tray_show_balloon(&g_app.tray,
                                      i18n_tr(L"无法打开配置文件", L"Could Not Open Config"),
                                      i18n_tr(L"启动系统记事本失败，请手动打开 aria2.conf。",
                                              L"Failed to launch Notepad; please open aria2.conf manually."),
                                      true);
                }
            } else {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"未找到配置文件", L"Config File Not Found"),
                                  i18n_tr(L"同目录下不存在 aria2.conf，请先创建或复制配置模板。",
                                          L"aria2.conf was not found in the app folder. Create or copy one first."),
                                  true);
            }
            break;
        }

        case IDM_UPDATE_TRACKERS:
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            if (!g_app.proc.conf_exists) {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"未找到配置文件", L"Config File Not Found"),
                                  i18n_tr(L"同目录下不存在 aria2.conf，无法写入 BT Tracker 列表。",
                                          L"aria2.conf was not found in the app folder, so the tracker list cannot be written."),
                                  true);
                break;
            }
            if (tracker_updater_is_busy()) {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"BT Tracker 更新", L"Updating BT Trackers"),
                                  i18n_tr(L"上一次更新尚未完成，请稍候。",
                                          L"The previous update is still running, please wait."),
                                  false);
                break;
            }
            if (tracker_updater_start_async(hwnd, &g_app.proc)) {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"BT Tracker 更新", L"Updating BT Trackers"),
                                  i18n_tr(L"正在后台获取最新 Tracker 列表...",
                                          L"Fetching the latest tracker list in the background..."),
                                  false);
            } else {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"BT Tracker 更新失败", L"BT Tracker Update Failed"),
                                  i18n_tr(L"无法启动后台更新线程，请稍后重试。",
                                          L"Could not start the background update thread; please try again."),
                                  true);
            }
            break;

        case IDM_RESTART_ARIA2:
            KillTimer(hwnd, IDT_RESTART_BACKOFF);
            if (!aria2_proc_restart(&g_app.proc)) {
                if (aria2_proc_is_running(&g_app.proc) || aria2_proc_is_manual_stopped(&g_app.proc)) {
                    tray_show_balloon(&g_app.tray,
                                      i18n_tr(L"重启 Aria2 失败", L"Could Not Restart Aria2"),
                                      i18n_tr(L"旧的 aria2c 进程未能在超时内退出，已取消重启以防双实例冲突。",
                                              L"The previous aria2c process did not exit in time; restart cancelled to prevent duplicate instances."),
                                      true);
                    tray_update_status(&g_app.tray, &g_app.proc);
                } else {
                    after_start_attempt(hwnd, false, true);
                }
            } else {
                after_start_attempt(hwnd, true, true);
            }
            break;

        case IDM_STOP_ARIA2:
            KillTimer(hwnd, IDT_RESTART_BACKOFF);
            if (!aria2_proc_stop_manual(&g_app.proc)) {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"停止 Aria2 失败", L"Could Not Stop Aria2"),
                                  i18n_tr(L"aria2c 进程未能在超时内退出，请稍后重试或通过任务管理器检查。",
                                          L"aria2c did not exit within the timeout; try again or check Task Manager."),
                                  true);
            }
            tray_update_status(&g_app.tray, &g_app.proc);
            break;

        case IDM_TOGGLE_LOG_VIEWER:
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            log_viewer_toggle(&g_app.log_viewer, hwnd, g_app.hinst, aria2_proc_active_log_path(&g_app.proc));
            break;

        case IDM_CLEAR_LOG:
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            if (log_viewer_clear_file(&g_app.log_viewer, aria2_proc_active_log_path(&g_app.proc))) {
                bool still_running = aria2_proc_is_running(&g_app.proc);
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"日志已清空", L"Log Cleared"),
                                  still_running
                                      ? i18n_tr(L"已截断日志文件（aria2c 运行中下次写入仍延续原偏移，重启后可彻底归零）。",
                                                L"Log truncated (while aria2c is running, its next write keeps the old file offset until restarted).")
                                      : i18n_tr(L"日志文件已成功清空。", L"The log file has been cleared."),
                                  false);
            } else {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"无法清空日志", L"Could Not Clear Log"),
                                  i18n_tr(L"日志文件不存在、已关闭、正被占用或没有写入权限。",
                                          L"The log file does not exist, is disabled, is in use, or is not writable."),
                                  true);
            }
            break;

        case IDM_OPEN_APP_DIR:
            /* conf, log and crashdumps all live next to the executable */
            if (!shell_open_path(g_app.proc.base_dir)) {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"无法打开目录", L"Could Not Open Folder"),
                                  i18n_tr(L"启动资源管理器失败。", L"Failed to launch Explorer."),
                                  true);
            }
            break;

        case IDM_TOGGLE_AUTOSTART: {
            bool enable = !autostart_is_enabled();
            if (!autostart_set_enabled(enable)) {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"开机自启动设置失败", L"Auto-Start Could Not Be Changed"),
                                  i18n_tr(L"无法写入当前用户的注册表启动项（HKCU\\...\\Run）。",
                                          L"Could not write the per-user Run registry value (HKCU\\...\\Run)."),
                                  true);
            }
            break;
        }

        case IDM_EXIT:
            shutdown_and_exit(hwnd);
            return 0;
        }
        return 0;

    case WM_CLOSE:
        shutdown_and_exit(hwnd);
        return 0;

    case WM_QUERYENDSESSION:
        if (!g_app.cleaned_up && !g_app.shutdown_reason_set &&
            aria2_proc_is_running(&g_app.proc) &&
            ShutdownBlockReasonCreate(hwnd, i18n_tr(L"正在保存 Aria2 下载会话...",
                                                    L"Saving Aria2 download session..."))) {
            g_app.shutdown_reason_set = true;
        }
        return TRUE;

    case WM_ENDSESSION:
        if (wparam) {
            kill_all_timers(hwnd);
            cleanup_once();
            PostQuitMessage(0);
        }
        if (g_app.shutdown_reason_set) {
            ShutdownBlockReasonDestroy(hwnd);
            g_app.shutdown_reason_set = false;
        }
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

/* win_resolve_exe_dir 由 win_io.h 统一提供，避免与 aria2_proc.c 重复维护。 */

static void notify_existing_instance(void) {
    /* 极快双击时首实例窗口可能仍在创建，有限重试 10x50ms 以确保提示送达。 */
    for (int i = 0; i < 10; ++i) {
        HWND existing = FindWindowW(kWindowClass, NULL);
        if (existing) {
            PostMessageW(existing, WM_APP_ALREADY_RUNNING, 0, 0);
            return;
        }
        Sleep(50);
    }
}

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE hprev, PWSTR cmdline, int show) {
    (void)hprev;
    (void)show;
    (void)cmdline;

    /* 优先使用 Global\ 互斥锁防止多会话（RDP/快速切换）并发拉起两个 aria2c 争抢 6800 端口。 */
    HANDLE mutex = CreateMutexW(NULL, TRUE, kMutexNameGlobal);
    DWORD mutex_err = GetLastError();
    if (!mutex && mutex_err == ERROR_ACCESS_DENIED) {
        /* 区分“他会话已有实例（OpenMutex 同样 ACCESS_DENIED）”与“无 Global 命名空间权限（FILE_NOT_FOUND）”。 */
        HANDLE probe = OpenMutexW(SYNCHRONIZE, FALSE, kMutexNameGlobal);
        DWORD probe_err = GetLastError();
        if (probe) {
            CloseHandle(probe);
            notify_existing_instance();
            return 0;
        }
        if (probe_err == ERROR_ACCESS_DENIED) {
            notify_existing_instance();
            return 0;
        }
        mutex = CreateMutexW(NULL, TRUE, kMutexNameLocal);
        mutex_err = GetLastError();
    }
    if ((mutex && mutex_err == ERROR_ALREADY_EXISTS) ||
        (!mutex && mutex_err == ERROR_ACCESS_DENIED)) {
        notify_existing_instance();
        if (mutex) CloseHandle(mutex);
        return 0;
    }
    if (!mutex) {
        return 1;
    }
    /* 互斥锁确认获得后、窗口/子进程创建前预热语言缓存，避免 static 懒加载竞争。 */
    (void)i18n_is_zh();

    /* Process-wide hardening: fail fast on heap corruption and drop CWD from DLL search. */
    HeapSetInformation(NULL, HeapEnableTerminationOnCorruption, NULL, 0);
    SetDllDirectoryW(L"");
    SetProcessShutdownParameters(0x280, 0);

    /* 在配置解析与窗口创建之前尽早安装崩溃过滤器并预加载 dbghelp.dll。 */
    WCHAR early_dir[MAX_PATH];
    if (win_resolve_exe_dir(early_dir, MAX_PATH)) {
        crash_handler_install(early_dir);
    }

    g_app.hinst = hinst;

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }

    HWND hwnd = CreateWindowExW(0, kWindowClass,
                                i18n_tr(L"Aria2 管理器", L"Aria2 Manager"), 0,
                                0, 0, 0, 0, NULL, NULL, hinst, NULL);
    if (!hwnd) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }

    if (!aria2_proc_init(&g_app.proc)) {
        DestroyWindow(hwnd);
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }

    tray_init(&g_app.tray, hwnd, hinst);
    /*
     * 当用户以管理员权限运行本程序时，UIPI 默认拦截来自普通权限 Explorer（重启后
     * 广播 TaskbarCreated）或非提权第二实例（WM_APP_ALREADY_RUNNING）的消息；
     * 显式放行这两条无害通知可确保提权场景下托盘恢复与重复启动提醒同样可靠。
     */
    ChangeWindowMessageFilterEx(hwnd, WM_APP_ALREADY_RUNNING, MSGFLT_ALLOW, NULL);
    if (g_app.tray.taskbar_created_msg != 0) {
        ChangeWindowMessageFilterEx(hwnd, g_app.tray.taskbar_created_msg, MSGFLT_ALLOW, NULL);
    }

    after_start_attempt(hwnd, aria2_proc_start(&g_app.proc), false);

    if (tray_add_or_restore(&g_app.tray, &g_app.proc)) {
        show_startup_notice_once();
    } else {
        SetTimer(hwnd, IDT_TRAY_RETRY, TRAY_RETRY_INTERVAL_MS, NULL);
    }

    conf_watch_start(g_app.proc.base_dir, g_app.proc.conf_path);

    set_efficiency_mode(true);
    schedule_idle_mem_trim(hwnd);

    /*
     * 单线程统一事件循环（第一性原理）：
     * 主线程同时监听窗口消息、aria2c 子进程句柄与目录变更通知句柄，
     * 彻底消除后台监听线程和 RegisterWaitForSingleObject 引入的系统线程池常驻开销。
     */
    MSG msg = {0};
    bool quit = false;
    while (!quit) {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                quit = true;
                break;
            }
            if (log_viewer_handle_message(&g_app.log_viewer, &msg)) {
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (quit) break;

        HANDLE handles[2];
        DWORD count = 0;
        DWORD proc_idx = (DWORD)-1;
        DWORD conf_idx = (DWORD)-1;

        if (!g_app.cleaned_up) {
            HANDLE hproc = aria2_proc_wait_handle(&g_app.proc);
            if (hproc) {
                proc_idx = count;
                handles[count++] = hproc;
            }
            HANDLE hconf = conf_watch_wait_handle();
            if (hconf) {
                conf_idx = count;
                handles[count++] = hconf;
            }
        }

        if (count == 0) {
            if (!WaitMessage()) {
                break;
            }
            continue;
        }

        static unsigned int proc_wait_fail_streak = 0;
        DWORD wait_rc = MsgWaitForMultipleObjectsEx(
            count, handles, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait_rc == WAIT_FAILED) {
            /*
             * 若目录变更句柄因可移动介质拔出或网络共享断开而失效，交给 conf_watch
             * 做非致命降级重连并继续循环；若仍有子进程在监管中，绝不退入
             * WaitMessage() 以免漏掉退出事件。
             */
            if (conf_idx != (DWORD)-1 && WaitForSingleObject(handles[conf_idx], 0) == WAIT_FAILED) {
                conf_watch_handle_broken(hwnd);
                continue;
            }
            if (proc_idx != (DWORD)-1) {
                DWORD pst = WaitForSingleObject(handles[proc_idx], 0);
                if (pst == WAIT_OBJECT_0) {
                    proc_wait_fail_streak = 0;
                    handle_aria2_exited(hwnd);
                } else if (pst == WAIT_FAILED) {
                    /* 进程句柄持续失效时退避并在连续失败后收割，避免 20Hz 空转唤醒。 */
                    if (++proc_wait_fail_streak >= 10) {
                        proc_wait_fail_streak = 0;
                        handle_aria2_exited(hwnd);
                    } else {
                        Sleep(200);
                    }
                } else {
                    proc_wait_fail_streak = 0;
                    Sleep(50);
                }
                continue;
            }
            if (!WaitMessage()) {
                break;
            }
        } else if (proc_idx != (DWORD)-1 && wait_rc == WAIT_OBJECT_0 + proc_idx) {
            proc_wait_fail_streak = 0;
            handle_aria2_exited(hwnd);
        } else if (conf_idx != (DWORD)-1 && wait_rc == WAIT_OBJECT_0 + conf_idx) {
            conf_watch_on_signaled(hwnd);
        }
    }

    cleanup_once();
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return (int)msg.wParam;
}
