#include "tray.h"
#include "i18n.h"
#include "resource.h"
#include "version.h"

#include <shellapi.h>
#include <stdio.h>
#include <string.h>

#define AUTOSTART_REG_KEY   L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define AUTOSTART_VAL_NAME  L"Aria2Manager"

static bool format_self_quoted_path(WCHAR *out_buf, size_t out_cap) {
    WCHAR exe_path[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exe_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return false;
    }
    int n = _snwprintf(out_buf, out_cap, L"\"%ls\"", exe_path);
    if (n < 0 || (size_t)n >= out_cap) {
        return false;
    }
    out_buf[out_cap - 1] = L'\0';
    return true;
}

static HICON select_tray_icon(const TrayState *tray, bool running) {
    if (running) {
        return tray->icon_running;
    }
    return tray->icon_stopped ? tray->icon_stopped : tray->icon_running;
}

static void fill_nid(const TrayState *tray, bool running, NOTIFYICONDATAW *nid) {
    memset(nid, 0, sizeof(*nid));
    nid->cbSize = sizeof(*nid);
    nid->hWnd = tray->hwnd;
    nid->uID = 1;
    nid->uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid->uCallbackMessage = WM_APP_TRAYICON;
    nid->hIcon = select_tray_icon(tray, running);
    wcsncpy(nid->szTip,
            running ? i18n_tr(L"Aria2 管理器 - 运行中", L"Aria2 Manager - Running")
                    : i18n_tr(L"Aria2 管理器 - 已停止", L"Aria2 Manager - Stopped"),
            (sizeof(nid->szTip) / sizeof(WCHAR)) - 1);
}

void tray_init(TrayState *tray, HWND hwnd, HINSTANCE hinst) {
    memset(tray, 0, sizeof(*tray));
    tray->hwnd = hwnd;
    tray->taskbar_created_msg = RegisterWindowMessageW(L"TaskbarCreated");

    int cx = GetSystemMetrics(SM_CXSMICON);
    int cy = GetSystemMetrics(SM_CYSMICON);

    tray->icon_running = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON),
                                           IMAGE_ICON, cx, cy, LR_SHARED);
    if (!tray->icon_running) {
        tray->icon_running = LoadIconW(NULL, IDI_APPLICATION);
    }

    tray->icon_stopped = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_STOPPED_ICON),
                                           IMAGE_ICON, cx, cy, LR_SHARED);
}

bool tray_add_or_restore(TrayState *tray, bool running) {
    if (!tray || !tray->hwnd) return false;
    NOTIFYICONDATAW nid;
    fill_nid(tray, running, &nid);
    BOOL ok = Shell_NotifyIconW(NIM_ADD, &nid);
    if (!ok) {
        ok = Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
    tray->icon_added = (ok != FALSE);
    if (tray->icon_added) {
        tray->last_running = running;
    }
    return tray->icon_added;
}

void tray_update_status(TrayState *tray, bool running) {
    if (!tray || !tray->icon_added) return;
    if (tray->last_running == running) return;
    NOTIFYICONDATAW nid;
    fill_nid(tray, running, &nid);
    nid.uFlags = NIF_ICON | NIF_TIP;
    if (Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        tray->last_running = running;
    }
}

void tray_show_balloon(TrayState *tray, const WCHAR *title, const WCHAR *msg, bool is_error) {
    if (!tray || !tray->icon_added) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = tray->hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = is_error ? NIIF_ERROR : NIIF_INFO;
    wcsncpy(nid.szInfoTitle,
            title ? title : i18n_tr(L"Aria2 管理器", L"Aria2 Manager"),
            (sizeof(nid.szInfoTitle) / sizeof(WCHAR)) - 1);
    wcsncpy(nid.szInfo, msg ? msg : L"",
            (sizeof(nid.szInfo) / sizeof(WCHAR)) - 1);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void tray_show_menu(TrayState *tray, const Aria2Proc *proc, bool log_open, bool tracker_busy) {
    if (!tray || !tray->hwnd || !proc) return;
    /*
     * TrackPopupMenuEx runs a nested modal loop, so this window keeps receiving
     * messages while the menu is displayed - including further tray clicks.
     * Without this guard a second click opens a second menu on top of the first,
     * and the two frames then both post WM_COMMAND, so a single "Exit" can be
     * handled twice against a window that is already being destroyed.
     */
    if (tray->menu_open) return;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    tray->menu_open = true;

    bool running = aria2_proc_is_running(proc);
    tray_update_status(tray, running);
    bool autostart = autostart_is_enabled();
    DWORD exe_attr = (proc->aria2_exe[0] != L'\0')
                         ? GetFileAttributesW(proc->aria2_exe)
                         : INVALID_FILE_ATTRIBUTES;
    bool exe_exists = (exe_attr != INVALID_FILE_ATTRIBUTES &&
                       !(exe_attr & FILE_ATTRIBUTE_DIRECTORY));

    const WCHAR *status_text;
    if (!running) {
        status_text = exe_exists
            ? i18n_tr(L"状态：Aria2 已停止", L"Status: Aria2 Stopped")
            : i18n_tr(L"状态：未找到同目录 aria2c.exe", L"Status: aria2c.exe Not Found");
    } else if (!proc->running_rpc_enabled) {
        /* Degraded mode: no graceful shutdown, no tracker hot-apply. */
        status_text = i18n_tr(L"状态：Aria2 运行中（未启用 RPC）", L"Status: Aria2 Running (RPC off)");
    } else if (proc->running_rpc_secure) {
        /* RPC is up but only over HTTPS, which this manager cannot speak to:
           same two capabilities are lost, so the tray must say so too. */
        status_text = i18n_tr(L"状态：Aria2 运行中（rpc-secure 启用，无法管理）",
                              L"Status: Aria2 Running (rpc-secure on, not manageable)");
    } else {
        status_text = i18n_tr(L"状态：Aria2 运行中", L"Status: Aria2 Running");
    }
    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, status_text);
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);

    AppendMenuW(menu, MF_STRING, IDM_OPEN_DOWNLOAD_DIR,
                i18n_tr(L"打开下载目录", L"Open Download Folder"));
    AppendMenuW(menu, MF_STRING, IDM_EDIT_CONFIG,
                i18n_tr(L"编辑配置 (aria2.conf)", L"Edit Config (aria2.conf)"));
    AppendMenuW(menu, MF_STRING | (tracker_busy ? (MF_DISABLED | MF_GRAYED) : 0),
                IDM_UPDATE_TRACKERS,
                tracker_busy
                    ? i18n_tr(L"正在更新 BT Tracker...", L"Updating BT Trackers...")
                    : i18n_tr(L"更新 BT Tracker", L"Update BT Trackers"));
    AppendMenuW(menu, MF_STRING, IDM_RESTART_ARIA2,
                aria2_proc_conf_stale(proc)
                    ? i18n_tr(L"重启 Aria2（应用新配置）", L"Restart Aria2 (apply new config)")
                    : i18n_tr(L"重启 Aria2", L"Restart Aria2"));

    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_TOGGLE_LOG_VIEWER,
                log_open
                    ? i18n_tr(L"关闭日志窗口", L"Close Log Window")
                    : i18n_tr(L"查看运行日志 (aria2.log)", L"View Log (aria2.log)"));
    AppendMenuW(menu, MF_STRING, IDM_CLEAR_LOG,
                i18n_tr(L"清空日志 (aria2.log)", L"Clear Log (aria2.log)"));
    AppendMenuW(menu, MF_STRING, IDM_OPEN_APP_DIR,
                i18n_tr(L"打开程序目录", L"Open Program Folder"));

    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING | (autostart ? MF_CHECKED : MF_UNCHECKED),
                IDM_TOGGLE_AUTOSTART,
                i18n_tr(L"开机自启动", L"Start with Windows"));

    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"Aria2Manager v" APP_VERSION_WSTR);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, i18n_tr(L"退出", L"Exit"));

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(tray->hwnd);

    /*
     * TPM_RETURNCMD keeps the selection synchronous instead of letting Windows
     * dispatch WM_COMMAND from inside this call. Without it, choosing "Exit"
     * runs shutdown_and_exit() -> DestroyWindow() while this frame is still
     * alive, and the PostMessageW below would then target a destroyed window.
     * Returning the command here means the caller's message loop runs it only
     * after the menu is gone and this function has returned.
     */
    UINT cmd = TrackPopupMenuEx(menu,
                                TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN | TPM_RETURNCMD,
                                pt.x, pt.y, tray->hwnd, NULL);
    tray->menu_open = false;

    /* Required by the shell so the menu closes when the user clicks elsewhere. */
    PostMessageW(tray->hwnd, WM_NULL, 0, 0);

    DestroyMenu(menu);

    if (cmd != 0 && IsWindow(tray->hwnd)) {
        PostMessageW(tray->hwnd, WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
    }
}

void tray_cleanup(TrayState *tray) {
    if (!tray) return;
    if (tray->icon_added) {
        NOTIFYICONDATAW nid;
        memset(&nid, 0, sizeof(nid));
        nid.cbSize = sizeof(nid);
        nid.hWnd = tray->hwnd;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        tray->icon_added = false;
    }
    tray->icon_running = NULL;
    tray->icon_stopped = NULL;
}

bool autostart_is_enabled(void) {
    WCHAR expected[MAX_PATH + 16];
    if (!format_self_quoted_path(expected, sizeof(expected) / sizeof(WCHAR))) {
        return false;
    }

    WCHAR actual[MAX_PATH + 64] = {0};
    DWORD cb = sizeof(actual);
    if (RegGetValueW(HKEY_CURRENT_USER, AUTOSTART_REG_KEY, AUTOSTART_VAL_NAME,
                     RRF_RT_REG_SZ, NULL, actual, &cb) != ERROR_SUCCESS) {
        return false;
    }
    return _wcsicmp(actual, expected) == 0;
}

bool autostart_set_enabled(bool enable) {
    HKEY hkey = NULL;
    if (!enable) {
        LSTATUS open_st = RegOpenKeyExW(HKEY_CURRENT_USER, AUTOSTART_REG_KEY, 0, KEY_SET_VALUE, &hkey);
        if (open_st != ERROR_SUCCESS) {
            return open_st == ERROR_FILE_NOT_FOUND;
        }
        LSTATUS st = RegDeleteValueW(hkey, AUTOSTART_VAL_NAME);
        RegCloseKey(hkey);
        return st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND;
    }

    WCHAR cmd[MAX_PATH + 16];
    if (!format_self_quoted_path(cmd, sizeof(cmd) / sizeof(WCHAR))) {
        return false;
    }

    if (RegCreateKeyExW(HKEY_CURRENT_USER, AUTOSTART_REG_KEY, 0, NULL,
                        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, NULL, &hkey, NULL) != ERROR_SUCCESS) {
        return false;
    }
    LSTATUS st = RegSetValueExW(hkey, AUTOSTART_VAL_NAME, 0, REG_SZ, (const BYTE *)cmd,
                                (DWORD)((wcslen(cmd) + 1) * sizeof(WCHAR)));
    RegCloseKey(hkey);
    return st == ERROR_SUCCESS;
}
