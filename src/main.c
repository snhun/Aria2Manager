#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "aria2_proc.h"
#include "log_viewer.h"
#include "resource.h"
#include "tracker_updater.h"
#include "tray.h"
#include "url_scheme.h"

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

static void trim_working_set(void) {
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static void enable_efficiency_mode(void) {
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);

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
        LocalPowerThrottling pt = { 1, 1, 1 };
        pSetProcInfo(GetCurrentProcess(), 4, &pt, sizeof(pt));
    }
}

static void cleanup_once(void) {
    if (g_app.cleaned_up) return;
    g_app.cleaned_up = true;
    log_viewer_close(&g_app.log_viewer);
    tray_cleanup(&g_app.tray);
    aria2_proc_cleanup(&g_app.proc);
}

static void shutdown_and_exit(HWND hwnd) {
    KillTimer(hwnd, IDT_RESTART_BACKOFF);
    cleanup_once();
    DestroyWindow(hwnd);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (g_app.tray.taskbar_created_msg != 0 && msg == g_app.tray.taskbar_created_msg) {
        tray_add_or_restore(&g_app.tray, aria2_proc_is_running(&g_app.proc));
        trim_working_set();
        return 0;
    }

    switch (msg) {
    case WM_APP_TRAYICON:
        if (LOWORD(lparam) == WM_RBUTTONUP || LOWORD(lparam) == WM_CONTEXTMENU) {
            tray_show_menu(&g_app.tray, &g_app.proc,
                           log_viewer_is_open(&g_app.log_viewer),
                           tracker_updater_is_busy());
            trim_working_set();
        } else if (LOWORD(lparam) == WM_LBUTTONDBLCLK) {
            log_viewer_toggle(&g_app.log_viewer, g_app.hinst, g_app.proc.log_path);
        }
        return 0;

    case WM_APP_ARIA2_EXITED: {
        DWORD delay_ms = aria2_proc_on_exited(&g_app.proc);
        tray_update_status(&g_app.tray, false);
        if (delay_ms > 0) {
            SetTimer(hwnd, IDT_RESTART_BACKOFF, delay_ms, NULL);
        }
        return 0;
    }

    case WM_APP_ENSURE_RUNNING:
        KillTimer(hwnd, IDT_RESTART_BACKOFF);
        if (!aria2_proc_is_running(&g_app.proc)) {
            aria2_proc_start(&g_app.proc);
        }
        tray_update_status(&g_app.tray, aria2_proc_is_running(&g_app.proc));
        return 0;

    case WM_APP_TRACKERS_DONE: {
        bool ok = (wparam != 0);
        size_t count = (size_t)lparam;
        if (ok) {
            WCHAR msg_buf[160];
            _snwprintf(msg_buf, sizeof(msg_buf) / sizeof(WCHAR),
                       L"已写入 %zu 条 BT Tracker 到 aria2.conf 并热生效。", count);
            msg_buf[(sizeof(msg_buf) / sizeof(WCHAR)) - 1] = L'\0';
            tray_show_balloon(&g_app.tray, L"BT Tracker 更新成功", msg_buf, false);
        } else {
            tray_show_balloon(&g_app.tray, L"BT Tracker 更新失败",
                              L"请检查网络连接或确认同目录 aria2.conf 具有写入权限。", true);
        }
        trim_working_set();
        return 0;
    }

    case WM_TIMER:
        if (wparam == IDT_RESTART_BACKOFF) {
            KillTimer(hwnd, IDT_RESTART_BACKOFF);
            aria2_proc_start(&g_app.proc);
            tray_update_status(&g_app.tray, aria2_proc_is_running(&g_app.proc));
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wparam)) {
        case IDM_OPEN_DOWNLOAD_DIR: {
            WCHAR dl_dir[MAX_PATH];
            aria2_proc_get_download_dir(&g_app.proc, dl_dir, MAX_PATH);
            ShellExecuteW(NULL, L"open", dl_dir, NULL, NULL, SW_SHOWNORMAL);
            break;
        }
        case IDM_EDIT_CONFIG:
            if (GetFileAttributesW(g_app.proc.conf_path) != INVALID_FILE_ATTRIBUTES) {
                ShellExecuteW(NULL, L"open", g_app.proc.conf_path, NULL, NULL, SW_SHOWNORMAL);
            } else {
                tray_show_balloon(&g_app.tray, L"未找到配置文件",
                                  L"同目录下不存在 aria2.conf，请先创建或复制配置模板。", true);
            }
            break;

        case IDM_UPDATE_TRACKERS:
            if (tracker_updater_start_async(hwnd, &g_app.proc)) {
                tray_show_balloon(&g_app.tray, L"BT Tracker 更新",
                                  L"正在后台获取最新 Tracker 列表...", false);
            }
            break;

        case IDM_RESTART_ARIA2:
            KillTimer(hwnd, IDT_RESTART_BACKOFF);
            aria2_proc_restart(&g_app.proc);
            tray_update_status(&g_app.tray, aria2_proc_is_running(&g_app.proc));
            break;

        case IDM_TOGGLE_LOG_VIEWER:
            log_viewer_toggle(&g_app.log_viewer, g_app.hinst, g_app.proc.log_path);
            break;

        case IDM_CLEAR_LOG:
            if (log_viewer_clear_file(&g_app.log_viewer, g_app.proc.log_path)) {
                tray_show_balloon(&g_app.tray, L"日志已清空", L"aria2.log 已成功清空。", false);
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
        trim_working_set();
        return 0;

    case WM_CLOSE:
        shutdown_and_exit(hwnd);
        return 0;

    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        if (wparam) {
            cleanup_once();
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
    (void)cmdline;
    (void)show;

    bool launched_by_start_url = false;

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
                }
            }
        }
        LocalFree(argv);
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

    enable_efficiency_mode();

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
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    HWND hwnd = CreateWindowExW(0, kWindowClass, L"Aria2 管理器", 0,
                                0, 0, 0, 0, NULL, NULL, hinst, NULL);
    if (!hwnd) {
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    aria2_proc_init(&g_app.proc, hwnd);
    tray_init(&g_app.tray, hwnd, hinst);

    bool started = aria2_proc_start(&g_app.proc);
    tray_add_or_restore(&g_app.tray, started);

    trim_working_set();

    MSG msg;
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
