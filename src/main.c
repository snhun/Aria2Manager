#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "aria2_proc.h"
#include "i18n.h"
#include "log_viewer.h"
#include "resource.h"
#include "tracker_updater.h"
#include "tray.h"
#include "url_scheme.h"

#define IDLE_MEM_TRIM_DELAY_MS          5000UL
#define LOCAL_PROCESS_POWER_THROTTLING  4
#define LOCAL_POWER_THROTTLING_VER      1UL
#define LOCAL_POWER_THROTTLING_ECOQOS   1UL

static const WCHAR kWindowClass[] = L"Aria2ManagerHiddenWnd";
static const WCHAR kMutexName[]   = L"Local\\Aria2Manager_SingleInstance_Mutex";

typedef struct AppContext {
    HINSTANCE   hinst;
    Aria2Proc   proc;
    TrayState   tray;
    LogViewer   log_viewer;
    bool        cleaned_up;
} AppContext;

static AppContext g_app;

static void reclaim_idle_memory(void) {
    HeapCompact(GetProcessHeap(), 0);
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static void schedule_idle_mem_trim(HWND hwnd) {
    if (hwnd && !g_app.cleaned_up) {
        SetTimer(hwnd, IDT_IDLE_MEM_TRIM, IDLE_MEM_TRIM_DELAY_MS, NULL);
    }
}

static void set_efficiency_mode(bool enable) {
    SetPriorityClass(GetCurrentProcess(),
                     enable ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);

    typedef struct LocalPowerThrottling {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    } LocalPowerThrottling;

    typedef BOOL (WINAPI *PFN_SetProcessInformation)(HANDLE, int, LPVOID, DWORD);

    HMODULE hkernel = GetModuleHandleW(L"kernel32.dll");
    if (!hkernel) return;

    PFN_SetProcessInformation pSetProcInfo =
        (PFN_SetProcessInformation)GetProcAddress(hkernel, "SetProcessInformation");
    if (pSetProcInfo) {
        LocalPowerThrottling pt;
        pt.Version = LOCAL_POWER_THROTTLING_VER;
        pt.ControlMask = LOCAL_POWER_THROTTLING_ECOQOS;
        pt.StateMask = enable ? LOCAL_POWER_THROTTLING_ECOQOS : 0;
        pSetProcInfo(GetCurrentProcess(), LOCAL_PROCESS_POWER_THROTTLING, &pt, sizeof(pt));
    }
}

static void cleanup_once(void) {
    if (g_app.cleaned_up) return;
    g_app.cleaned_up = true;

    set_efficiency_mode(false);
    tracker_updater_cancel();
    log_viewer_close(&g_app.log_viewer);
    tray_cleanup(&g_app.tray);
    aria2_proc_cleanup(&g_app.proc);
}

static void shutdown_and_exit(HWND hwnd) {
    KillTimer(hwnd, IDT_RESTART_BACKOFF);
    KillTimer(hwnd, IDT_IDLE_MEM_TRIM);
    cleanup_once();
    DestroyWindow(hwnd);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (g_app.tray.taskbar_created_msg != 0 && msg == g_app.tray.taskbar_created_msg) {
        if (!g_app.cleaned_up) {
            tray_add_or_restore(&g_app.tray, aria2_proc_is_running(&g_app.proc));
            schedule_idle_mem_trim(hwnd);
        }
        return 0;
    }

    switch (msg) {
    case WM_APP_TRAYICON:
        if (g_app.cleaned_up) return 0;
        if (LOWORD(lparam) == WM_RBUTTONUP || LOWORD(lparam) == WM_CONTEXTMENU) {
            tray_show_menu(&g_app.tray, &g_app.proc,
                           log_viewer_is_open(&g_app.log_viewer),
                           tracker_updater_is_busy());
            schedule_idle_mem_trim(hwnd);
        } else if (LOWORD(lparam) == WM_LBUTTONDBLCLK) {
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            log_viewer_toggle(&g_app.log_viewer, hwnd, g_app.hinst, g_app.proc.log_path);
        }
        return 0;

    case WM_APP_LOG_CLOSED:
        schedule_idle_mem_trim(hwnd);
        return 0;

    case WM_APP_ARIA2_EXITED: {
        if (g_app.cleaned_up) return 0;
        DWORD delay_ms = aria2_proc_on_exited(&g_app.proc);
        tray_update_status(&g_app.tray, aria2_proc_is_running(&g_app.proc));
        if (delay_ms > 0) {
            SetTimer(hwnd, IDT_RESTART_BACKOFF, delay_ms, NULL);
        }
        return 0;
    }

    case WM_APP_ENSURE_RUNNING:
        if (g_app.cleaned_up) return 0;
        KillTimer(hwnd, IDT_RESTART_BACKOFF);
        if (!aria2_proc_is_running(&g_app.proc)) {
            aria2_proc_start(&g_app.proc);
        }
        tray_update_status(&g_app.tray, aria2_proc_is_running(&g_app.proc));
        schedule_idle_mem_trim(hwnd);
        return 0;

    case WM_APP_TRACKERS_DONE: {
        if (g_app.cleaned_up) return 0;
        size_t count = (size_t)lparam;
        if (wparam == TRACKER_UPDATE_APPLIED || wparam == TRACKER_UPDATE_CONF_ONLY) {
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            WCHAR msg_buf[160];
            if (wparam == TRACKER_UPDATE_APPLIED) {
                _snwprintf(msg_buf, sizeof(msg_buf) / sizeof(WCHAR),
                           i18n_tr(L"已写入 %zu 条 BT Tracker 到 aria2.conf 并热生效。",
                                   L"Updated %zu BT trackers in aria2.conf and applied live."),
                           count);
            } else {
                _snwprintf(msg_buf, sizeof(msg_buf) / sizeof(WCHAR),
                           i18n_tr(L"已写入 %zu 条 BT Tracker 到 aria2.conf（重启 Aria2 后生效）。",
                                   L"Updated %zu BT trackers in aria2.conf (restart Aria2 to apply)."),
                           count);
            }
            msg_buf[(sizeof(msg_buf) / sizeof(WCHAR)) - 1] = L'\0';
            tray_show_balloon(&g_app.tray,
                              i18n_tr(L"BT Tracker 更新成功", L"BT Trackers Updated"),
                              msg_buf, false);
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
                aria2_proc_start(&g_app.proc);
                tray_update_status(&g_app.tray, aria2_proc_is_running(&g_app.proc));
                schedule_idle_mem_trim(hwnd);
            }
        } else if (wparam == IDT_IDLE_MEM_TRIM) {
            KillTimer(hwnd, IDT_IDLE_MEM_TRIM);
            if (!g_app.cleaned_up && !log_viewer_is_open(&g_app.log_viewer)) {
                reclaim_idle_memory();
            }
        }
        return 0;

    case WM_COMMAND:
        if (g_app.cleaned_up) return 0;
        switch (LOWORD(wparam)) {
        case IDM_OPEN_DOWNLOAD_DIR: {
            WCHAR dl_dir[MAX_PATH];
            aria2_proc_get_download_dir(&g_app.proc, dl_dir, MAX_PATH);
            url_scheme_open_path(dl_dir);
            break;
        }
        case IDM_EDIT_CONFIG:
            if (GetFileAttributesW(g_app.proc.conf_path) != INVALID_FILE_ATTRIBUTES) {
                url_scheme_open_path(g_app.proc.conf_path);
            } else {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"未找到配置文件", L"Config File Not Found"),
                                  i18n_tr(L"同目录下不存在 aria2.conf，请先创建或复制配置模板。",
                                          L"aria2.conf was not found in the app folder. Create or copy one first."),
                                  true);
            }
            break;

        case IDM_UPDATE_TRACKERS:
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            if (tracker_updater_start_async(hwnd, &g_app.proc)) {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"BT Tracker 更新", L"Updating BT Trackers"),
                                  i18n_tr(L"正在后台获取最新 Tracker 列表...",
                                          L"Fetching the latest tracker list in the background..."),
                                  false);
            }
            break;

        case IDM_RESTART_ARIA2:
            KillTimer(hwnd, IDT_RESTART_BACKOFF);
            aria2_proc_restart(&g_app.proc);
            tray_update_status(&g_app.tray, aria2_proc_is_running(&g_app.proc));
            break;

        case IDM_TOGGLE_LOG_VIEWER:
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            log_viewer_toggle(&g_app.log_viewer, hwnd, g_app.hinst, g_app.proc.log_path);
            break;

        case IDM_CLEAR_LOG:
            aria2_proc_refresh_conf_if_changed(&g_app.proc);
            if (log_viewer_clear_file(&g_app.log_viewer, g_app.proc.log_path)) {
                tray_show_balloon(&g_app.tray,
                                  i18n_tr(L"日志已清空", L"Log Cleared"),
                                  i18n_tr(L"aria2.log 已成功清空。", L"aria2.log has been cleared."),
                                  false);
            }
            break;

        case IDM_TOGGLE_AUTOSTART:
            autostart_set_enabled(!autostart_is_enabled());
            break;

        case IDM_REGISTER_SCHEME:
            if (url_scheme_is_registered()) {
                url_scheme_unregister();
            } else {
                url_scheme_register();
            }
            break;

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
        if (aria2_proc_is_running(&g_app.proc)) {
            ShutdownBlockReasonCreate(hwnd, i18n_tr(L"正在保存 Aria2 下载会话...",
                                                    L"Saving Aria2 download session..."));
        }
        return TRUE;

    case WM_ENDSESSION:
        if (wparam) {
            KillTimer(hwnd, IDT_RESTART_BACKOFF);
            KillTimer(hwnd, IDT_IDLE_MEM_TRIM);
            cleanup_once();
        }
        ShutdownBlockReasonDestroy(hwnd);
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

    bool launched_by_start_url = false;

    if (cmdline && cmdline[0] != L'\0') {
        int argc = 0;
        LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv) {
            for (int i = 1; i < argc; ++i) {
                if (_wcsicmp(argv[i], L"--register") == 0) {
                    bool ok = url_scheme_register();
                    LocalFree(argv);
                    return ok ? 0 : 1;
                } else if (_wcsicmp(argv[i], L"--unregister") == 0) {
                    bool ok = url_scheme_unregister();
                    LocalFree(argv);
                    return ok ? 0 : 1;
                } else if (_wcsnicmp(argv[i], L"aria2://", 8) == 0) {
                    bool is_start = false;
                    if (url_scheme_handle_cmdline(argv[i], &is_start)) {
                        LocalFree(argv);
                        return 0;
                    }
                    if (is_start) {
                        launched_by_start_url = true;
                    } else {
                        LocalFree(argv);
                        return 1;
                    }
                }
            }
            LocalFree(argv);
        }
    }

    HANDLE mutex = CreateMutexW(NULL, TRUE, kMutexName);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (launched_by_start_url) {
            HWND existing = FindWindowW(kWindowClass, NULL);
            if (existing) {
                PostMessageW(existing, WM_APP_ENSURE_RUNNING, 0, 0);
            }
        }
        CloseHandle(mutex);
        return 0;
    }

    SetProcessShutdownParameters(0x280, 0);

    g_app.hinst = hinst;

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.hIcon = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON),
                                 LR_SHARED);
    wc.hIconSm = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                                   LR_SHARED);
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
    bool started = aria2_proc_start(&g_app.proc);

    tray_init(&g_app.tray, hwnd, hinst);
    tray_add_or_restore(&g_app.tray, started);

    set_efficiency_mode(true);
    reclaim_idle_memory();
    schedule_idle_mem_trim(hwnd);

    MSG msg = {0};
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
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
