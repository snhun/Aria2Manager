#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include <stdio.h>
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

#define IDLE_MEM_TRIM_DELAY_MS  5000UL
#define TRAY_RETRY_INTERVAL_MS  1500UL
#define TRAY_RETRY_MAX_ATTEMPTS 20U
/*
 * Fallback supervision cadence, used only when the registered exit wait could
 * not be armed. aria2 restarting has to stay timely, but this is a rare path,
 * so a one-second poll is cheap enough to be the safety net.
 */
#define CHILD_POLL_INTERVAL_MS  1000UL

static const WCHAR kWindowClass[] = L"Aria2ManagerHiddenWnd";
static const WCHAR kMutexName[]   = L"Local\\Aria2Manager_SingleInstance_Mutex";

typedef struct AppContext {
    HINSTANCE    hinst;
    Aria2Proc    proc;
    TrayState    tray;
    LogViewer    log_viewer;
    unsigned int tray_retry_count;
    bool         cleaned_up;
    bool         shutdown_reason_set;
    bool         startup_notice_shown;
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
    /* Trim resident pages only: HeapCompact() cannot return memory to the OS and
       costs a full heap walk, so it is deliberately not used here. */
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static void schedule_idle_mem_trim(HWND hwnd) {
    if (hwnd && !g_app.cleaned_up) {
        SetTimer(hwnd, IDT_IDLE_MEM_TRIM, IDLE_MEM_TRIM_DELAY_MS, NULL);
    }
}

/* Retry with backoff after a failed start; report once the budget is exhausted. */
static void schedule_start_retry_or_report(HWND hwnd) {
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

/*
 * RegisterWaitForSingleObject can fail (thread-pool pressure, handle limits).
 * When it does, nothing would ever notice aria2 exiting: the manager would sit
 * in the tray reporting "running" with no child, and the restart loop - the
 * whole point of this program - would never fire. Poll instead.
 */
static void ensure_child_supervision(HWND hwnd) {
    if (hwnd && !g_app.cleaned_up && aria2_proc_needs_poll(&g_app.proc)) {
        SetTimer(hwnd, IDT_CHILD_POLL, CHILD_POLL_INTERVAL_MS, NULL);
    }
}

/*
 * Every start site needs the same three follow-ups: keep the backoff loop alive
 * on failure, arm the poll fallback when no exit wait could be registered, and
 * make the icon match the real state. They used to be repeated at each site,
 * and one of them (the conf-change re-arm) was missing the poll fallback for a
 * while; routing every attempt through here makes that omission impossible.
 */
static void after_start_attempt(HWND hwnd, bool started) {
    if (started) {
        KillTimer(hwnd, IDT_RESTART_BACKOFF);
        if (!aria2_proc_needs_poll(&g_app.proc)) {
            KillTimer(hwnd, IDT_CHILD_POLL);
        }
    } else {
        schedule_start_retry_or_report(hwnd);
    }
    ensure_child_supervision(hwnd);
    tray_update_status(&g_app.tray, &g_app.proc);
    log_viewer_set_path(&g_app.log_viewer, aria2_proc_active_log_path(&g_app.proc));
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

    if (crash_handler_has_previous_dump()) {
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
    } else if (!aria2_proc_is_running(&g_app.proc) && !win_file_exists(g_app.proc.aria2_exe)) {
        /* 第一性原理：缺少核心可执行文件时立即告知用户，避免静默等待 31 秒退避耗尽。 */
        tray_show_balloon(&g_app.tray,
                          i18n_tr(L"未找到 aria2c.exe", L"aria2c.exe Not Found"),
                          i18n_tr(L"同目录下缺少 aria2c.exe，请放入程序目录后点击“重启 Aria2”。",
                                  L"aria2c.exe is missing from the app folder. Place it next to this program and click Restart Aria2."),
                          true);
    } else if (g_app.proc.conf_exists && !g_app.proc.rpc_enabled) {
        /* Without RPC the process can only be killed on exit, which may lose the
           unsaved part of aria2.session - worth saying once per run. */
        tray_show_balloon(&g_app.tray,
                          i18n_tr(L"aria2.conf 未启用 enable-rpc", L"enable-rpc Is Off in aria2.conf"),
                          i18n_tr(L"退出时将直接结束 aria2c，未刷盘的会话进度可能丢失。",
                                  L"aria2c will be terminated on exit; unsaved session progress may be lost."),
                          true);
    } else if (g_app.proc.conf_exists && g_app.proc.rpc_secure) {
        /*
         * RPC itself works, but this manager only speaks plain HTTP to loopback,
         * so rpc-secure=true silently disables graceful shutdown and tracker
         * hot-apply. That is the same kind of hidden degradation the tray status
         * was changed to surface, so say it once instead of failing quietly.
         */
        tray_show_balloon(&g_app.tray,
                          i18n_tr(L"aria2.conf 启用了 rpc-secure", L"rpc-secure Is On in aria2.conf"),
                          i18n_tr(L"管理器无法通过 HTTPS 连接本机 RPC：退出将直接结束 aria2c，"
                                  L"BT Tracker 也无法热生效。",
                                  L"The manager cannot reach a HTTPS RPC endpoint: aria2c will be "
                                  L"terminated on exit and tracker changes cannot apply live."),
                          true);
    }
}

static void set_efficiency_mode(bool enable) {
    HANDLE self = GetCurrentProcess();
    SetPriorityClass(self, enable ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);
    aria2_set_process_ecoqos(self, enable);
}

/*
 * Shutdown order matters. Windows only allows a few seconds between
 * WM_ENDSESSION and the kill (HungAppTimeout, 5 s by default), and
 * aria2_proc_stop alone can spend ~3 s waiting for the session flush. The
 * auxiliary threads must therefore never run before it: an earlier order
 * waited up to 4 s on the watcher and the tracker worker first, so a slow
 * aria2 could push the whole shutdown past the limit and get killed - losing
 * exactly the session data the graceful path exists to protect.
 *
 * The threads are told to stop *first* but not waited on: signalling is
 * instantaneous, and it lets them unwind while aria2 is being flushed instead
 * of adding their teardown time afterwards. Only the joins come after.
 */
static void cleanup_once(void) {
    if (g_app.cleaned_up) return;
    g_app.cleaned_up = true;

    set_efficiency_mode(false);
    tracker_updater_cancel_begin();
    conf_watch_request_stop();

    aria2_proc_cleanup(&g_app.proc);   /* critical: flush aria2.session */

    tracker_updater_cancel();          /* join whatever is still running */
    conf_watch_stop();
    log_viewer_close(&g_app.log_viewer);
    tray_cleanup(&g_app.tray);
}

/* Both shutdown paths (Exit/WM_CLOSE and WM_ENDSESSION) stop every timer. */
static void kill_all_timers(HWND hwnd) {
    KillTimer(hwnd, IDT_RESTART_BACKOFF);
    KillTimer(hwnd, IDT_IDLE_MEM_TRIM);
    KillTimer(hwnd, IDT_TRAY_RETRY);
    KillTimer(hwnd, IDT_CHILD_POLL);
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
            schedule_idle_mem_trim(hwnd);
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
            schedule_idle_mem_trim(hwnd);
        } else if (LOWORD(lparam) == WM_LBUTTONDBLCLK) {
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            log_viewer_toggle(&g_app.log_viewer, hwnd, g_app.hinst, aria2_proc_active_log_path(&g_app.proc));
        }
        return 0;

    case WM_APP_LOG_CLOSED:
        schedule_idle_mem_trim(hwnd);
        return 0;

    case WM_APP_ALREADY_RUNNING:
        if (g_app.cleaned_up) return 0;
        if (!g_app.tray.icon_added) {
            tray_add_or_restore(&g_app.tray, &g_app.proc);
        }
        tray_show_balloon(&g_app.tray,
                          i18n_tr(L"Aria2 管理器已在运行", L"Aria2 Manager Already Running"),
                          i18n_tr(L"程序已在系统托盘后台运行，右键托盘图标可打开菜单。",
                                  L"Already running in the system tray. Right-click the tray icon to open the menu."),
                          false);
        schedule_idle_mem_trim(hwnd);
        return 0;

    case WM_APP_CONF_CHANGED:
        if (g_app.cleaned_up) return 0;
        /* Re-stat only: the cache reloads itself when mtime/size actually moved. */
        aria2_proc_refresh_conf_if_changed(&g_app.proc);
        /*
         * A repaired config is exactly the case the give-up latch must not
         * block. After ARIA2_RETRY_MAX_FAILURES failed starts the manager
         * stops retrying until something re-arms it; editing aria2.conf is that
         * something. Without this the user fixes the file and aria2 stays dead
         * until they notice and click Restart - the retry loop was supposed to
         * cover this.
         */
        if (!aria2_proc_is_running(&g_app.proc) && aria2_proc_should_retry_on_conf_change(&g_app.proc)) {
            KillTimer(hwnd, IDT_RESTART_BACKOFF);
            KillTimer(hwnd, IDT_CHILD_POLL);
            after_start_attempt(hwnd, aria2_proc_start(&g_app.proc));
        } else {
            tray_update_status(&g_app.tray, &g_app.proc);
            log_viewer_set_path(&g_app.log_viewer, aria2_proc_active_log_path(&g_app.proc));
        }
        schedule_idle_mem_trim(hwnd);
        return 0;

    case WM_APP_ARIA2_EXITED: {
        if (g_app.cleaned_up) return 0;
        bool gave_up = false;
        DWORD delay_ms = aria2_proc_on_exited(&g_app.proc, wparam, &gave_up);
        tray_update_status(&g_app.tray, &g_app.proc);
        if (delay_ms > 0) {
            SetTimer(hwnd, IDT_RESTART_BACKOFF, delay_ms, NULL);
        } else if (gave_up) {
            tray_show_balloon(&g_app.tray,
                              i18n_tr(L"Aria2 异常退出", L"Aria2 Stopped Unexpectedly"),
                              i18n_tr(L"Aria2 连续启动失败，已暂停自动重启。请检查 aria2.conf 或运行日志。",
                                      L"Aria2 failed repeatedly; auto-restart paused. Check aria2.conf or the log."),
                              true);
            schedule_idle_mem_trim(hwnd);
        }
        return 0;
    }

    case WM_APP_TRACKERS_DONE: {
        if (g_app.cleaned_up) return 0;
        tracker_updater_reap_thread();
        unsigned long count = (unsigned long)(size_t)lparam;
        if (wparam == TRACKER_UPDATE_APPLIED ||
            wparam == TRACKER_UPDATE_APPLIED_STALE ||
            wparam == TRACKER_UPDATE_CONF_ONLY) {
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            bool applied = (wparam == TRACKER_UPDATE_APPLIED ||
                            wparam == TRACKER_UPDATE_APPLIED_STALE);
            WCHAR msg_buf[160];
            if (applied) {
                _snwprintf(msg_buf, sizeof(msg_buf) / sizeof(WCHAR),
                           i18n_tr(L"已写入 %lu 条 BT Tracker 到 aria2.conf 并热生效。",
                                   L"Updated %lu BT trackers in aria2.conf and applied live."),
                           count);
            } else {
                _snwprintf(msg_buf, sizeof(msg_buf) / sizeof(WCHAR),
                           i18n_tr(L"已写入 %lu 条 BT Tracker 到 aria2.conf（重启 Aria2 后生效）。",
                                   L"Updated %lu BT trackers in aria2.conf (restart Aria2 to apply)."),
                           count);
            }
            msg_buf[(sizeof(msg_buf) / sizeof(WCHAR)) - 1] = L'\0';
            if (wparam == TRACKER_UPDATE_APPLIED &&
                tracker_updater_matches_written_meta(&g_app.proc.conf_mtime,
                                                     g_app.proc.conf_size_low,
                                                     g_app.proc.conf_size_high)) {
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
        } else {
            tray_show_balloon(&g_app.tray,
                              i18n_tr(L"BT Tracker 更新失败", L"BT Tracker Update Failed"),
                              i18n_tr(L"请检查网络连接或确认同目录 aria2.conf 具有写入权限。",
                                      L"Check your network connection or write permission for aria2.conf."),
                              true);
        }
        schedule_idle_mem_trim(hwnd);
        return 0;
    }

    case WM_TIMER:
        if (wparam == IDT_RESTART_BACKOFF) {
            KillTimer(hwnd, IDT_RESTART_BACKOFF);
            if (!g_app.cleaned_up) {
                after_start_attempt(hwnd, aria2_proc_start(&g_app.proc));
                schedule_idle_mem_trim(hwnd);
            }
        } else if (wparam == IDT_IDLE_MEM_TRIM) {
            KillTimer(hwnd, IDT_IDLE_MEM_TRIM);
            if (!g_app.cleaned_up) {
                /* Reap any worker thread handle whose 50 ms join raced on WM_APP_TRACKERS_DONE. */
                tracker_updater_reap_thread();
                if (!log_viewer_is_active(&g_app.log_viewer)) {
                    reclaim_idle_memory();
                }
            }
        } else if (wparam == IDT_CHILD_POLL) {
            if (g_app.cleaned_up || !aria2_proc_needs_poll(&g_app.proc)) {
                /* Supervision is no longer needed (or we are going away). */
                KillTimer(hwnd, IDT_CHILD_POLL);
                return 0;
            }
            if (!aria2_proc_is_running(&g_app.proc)) {
                /*
                 * Same handling a registered callback would have produced, with
                 * the *current* generation: aria2_proc_on_exited() ignores a
                 * stale generation, so passing 0 here would silently drop the
                 * exit. Sent (not posted) so the restart decision happens while
                 * this frame is still valid.
                 */
                KillTimer(hwnd, IDT_CHILD_POLL);
                SendMessageW(hwnd, WM_APP_ARIA2_EXITED,
                             (WPARAM)aria2_proc_current_gen(&g_app.proc), 0);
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

    case WM_COMMAND:
        if (g_app.cleaned_up) return 0;
        switch (LOWORD(wparam)) {
        case IDM_OPEN_DOWNLOAD_DIR: {
            WCHAR dl_dir[MAX_PATH];
            aria2_proc_get_download_dir(&g_app.proc, dl_dir, MAX_PATH);
            shell_open_path(dl_dir);
            break;
        }
        case IDM_EDIT_CONFIG: {
            if (win_file_exists(g_app.proc.conf_path)) {
                shell_open_path(g_app.proc.conf_path);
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
            KillTimer(hwnd, IDT_CHILD_POLL);
            after_start_attempt(hwnd, aria2_proc_restart(&g_app.proc));
            break;

        case IDM_STOP_ARIA2:
            KillTimer(hwnd, IDT_RESTART_BACKOFF);
            KillTimer(hwnd, IDT_CHILD_POLL);
            aria2_proc_stop_manual(&g_app.proc);
            tray_update_status(&g_app.tray, &g_app.proc);
            break;

        case IDM_TOGGLE_LOG_VIEWER:
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            log_viewer_toggle(&g_app.log_viewer, hwnd, g_app.hinst, aria2_proc_active_log_path(&g_app.proc));
            break;

        case IDM_CLEAR_LOG:
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            if (log_viewer_clear_file(&g_app.log_viewer, aria2_proc_active_log_path(&g_app.proc))) {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"日志已清空", L"Log Cleared"),
                                  i18n_tr(L"aria2.log 已成功清空。", L"aria2.log has been cleared."),
                                  false);
            } else {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"无法清空日志", L"Could Not Clear Log"),
                                  i18n_tr(L"aria2.log 不存在、正被占用或没有写入权限。",
                                          L"aria2.log does not exist, is in use, or is not writable."),
                                  true);
            }
            break;

        case IDM_OPEN_APP_DIR:
            /* conf, log and crashdumps all live next to the executable */
            shell_open_path(g_app.proc.base_dir);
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
        schedule_idle_mem_trim(hwnd);
        return 0;

    case WM_CLOSE:
        shutdown_and_exit(hwnd);
        return 0;

    case WM_QUERYENDSESSION:
        /*
         * Only ask Windows to wait when we will actually block it. The reason
         * string must also be destroyed on the "session is not ending" path
         * (WM_ENDSESSION with FALSE), otherwise it stays registered on the
         * window and keeps blocking later logoffs with a stale message.
         */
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
            /*
             * The session really is over: aria2 is stopped, its session file is
             * flushed and every helper thread is joined, so there is nothing
             * left to do but leave. Without this the process stayed in the
             * message loop with no child, no icon and no timer until Windows
             * forcibly killed it.
             *
             * WM_QUIT rather than DestroyWindow: this handler can be running
             * inside the nested message loop TrackPopupMenuEx opened, and
             * destroying the window from under it is exactly what the
             * TPM_RETURNCMD handling was written to avoid.
             */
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

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE hprev, PWSTR cmdline, int show) {
    (void)hprev;
    (void)show;
    (void)cmdline;

    HANDLE mutex = CreateMutexW(NULL, TRUE, kMutexName);
    DWORD mutex_err = GetLastError();
    if ((mutex && mutex_err == ERROR_ALREADY_EXISTS) ||
        (!mutex && mutex_err == ERROR_ACCESS_DENIED)) {
        /* 通知已运行的实例弹出托盘提示，避免用户重复双击时毫无反馈。 */
        HWND existing = FindWindowW(kWindowClass, NULL);
        if (existing) {
            PostMessageW(existing, WM_APP_ALREADY_RUNNING, 0, 0);
        }
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    /* Process-wide hardening: fail fast on heap corruption and drop CWD from DLL search. */
    HeapSetInformation(NULL, HeapEnableTerminationOnCorruption, NULL, 0);
    SetDllDirectoryW(L"");
    SetProcessShutdownParameters(0x280, 0);

    g_app.hinst = hinst;

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) {
        if (mutex) {
            ReleaseMutex(mutex);
            CloseHandle(mutex);
        }
        return 1;
    }

    HWND hwnd = CreateWindowExW(0, kWindowClass,
                                i18n_tr(L"Aria2 管理器", L"Aria2 Manager"), 0,
                                0, 0, 0, 0, NULL, NULL, hinst, NULL);
    if (!hwnd) {
        if (mutex) {
            ReleaseMutex(mutex);
            CloseHandle(mutex);
        }
        return 1;
    }

    aria2_proc_init(&g_app.proc, hwnd);
    crash_handler_install(g_app.proc.base_dir);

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

    /*
     * Start aria2 before the icon so the icon reflects the real state, but do
     * not let a first failure be permanent: the retry timer is what keeps a
     * transient start-up problem (AV scan holding aria2c.exe, a slow network
     * share, a session file still locked by the previous instance) from
     * leaving the manager sitting in the tray with aria2 dead until the user
     * happens to click Restart.
     */
    after_start_attempt(hwnd, aria2_proc_start(&g_app.proc));

    /* Ask again rather than trusting the start result: aria2 may already have
       failed, and the icon should not claim more than the process handle does. */
    if (tray_add_or_restore(&g_app.tray, &g_app.proc)) {
        show_startup_notice_once();
    } else {
        SetTimer(hwnd, IDT_TRAY_RETRY, TRAY_RETRY_INTERVAL_MS, NULL);
    }

    conf_watch_start(hwnd, g_app.proc.base_dir, g_app.proc.conf_path);

    set_efficiency_mode(true);
    schedule_idle_mem_trim(hwnd);

    MSG msg = {0};
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (log_viewer_handle_message(&g_app.log_viewer, &msg)) {
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    cleanup_once();
    if (mutex) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
    return (int)msg.wParam;
}
