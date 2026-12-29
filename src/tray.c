#include "tray.h"
#include "i18n.h"
#include "resource.h"
#include "win_io.h"

#include <shellapi.h>
#include <stdio.h>
#include <string.h>

#define AUTOSTART_REG_KEY   L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define AUTOSTART_VAL_NAME  L"Aria2Manager"
#define TRAY_ICON_ID        1U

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

static TrayVisualState compute_visual_state(const Aria2Proc *proc) {
    if (!proc || !aria2_proc_is_running(proc)) {
        if (proc && aria2_proc_is_manual_stopped(proc)) {
            return TRAY_STATE_MANUAL_STOPPED;
        }
        if (proc && !win_file_exists(proc->aria2_exe)) {
            return TRAY_STATE_MISSING_EXE;
        }
        if (proc && proc->conf_exists && proc->conf_oversized) {
            return TRAY_STATE_CONF_OVERSIZED;
        }
        if (proc && aria2_proc_retry_gave_up(proc)) {
            return TRAY_STATE_GAVE_UP;
        }
        return TRAY_STATE_STOPPED;
    }
    if (!proc->running_rpc_enabled) {
        return TRAY_STATE_RUNNING_NO_RPC;
    }
    if (proc->running_rpc_secure) {
        return TRAY_STATE_RUNNING_RPC_SECURE;
    }
    if (proc->running_rpc_secret_overflow) {
        return TRAY_STATE_RUNNING_SECRET_OVERFLOW;
    }
    if (!proc->running_job_protected) {
        return TRAY_STATE_RUNNING_NO_JOB;
    }
    if (aria2_proc_conf_stale(proc)) {
        return TRAY_STATE_RUNNING_STALE;
    }
    return TRAY_STATE_RUNNING;
}

static bool state_is_running(TrayVisualState st) {
    return st == TRAY_STATE_RUNNING ||
           st == TRAY_STATE_RUNNING_NO_RPC ||
           st == TRAY_STATE_RUNNING_RPC_SECURE ||
           st == TRAY_STATE_RUNNING_SECRET_OVERFLOW ||
           st == TRAY_STATE_RUNNING_NO_JOB ||
           st == TRAY_STATE_RUNNING_STALE;
}

static HICON select_tray_icon(const TrayState *tray, TrayVisualState st) {
    if (state_is_running(st)) {
        return tray->icon_running;
    }
    return tray->icon_stopped ? tray->icon_stopped : tray->icon_running;
}

static const WCHAR *select_tray_tip(TrayVisualState st) {
    switch (st) {
    case TRAY_STATE_RUNNING:
        return i18n_tr(L"Aria2 管理器 - 运行中", L"Aria2 Manager - Running");
    case TRAY_STATE_RUNNING_NO_RPC:
        return i18n_tr(L"Aria2 管理器 - 运行中（未启用 RPC）",
                       L"Aria2 Manager - Running (RPC off)");
    case TRAY_STATE_RUNNING_RPC_SECURE:
        return i18n_tr(L"Aria2 管理器 - 运行中（rpc-secure 启用）",
                       L"Aria2 Manager - Running (rpc-secure on)");
    case TRAY_STATE_RUNNING_SECRET_OVERFLOW:
        return i18n_tr(L"Aria2 管理器 - 运行中（rpc-secret 超长）",
                       L"Aria2 Manager - Running (rpc-secret too long)");
    case TRAY_STATE_RUNNING_NO_JOB:
        return i18n_tr(L"Aria2 管理器 - 运行中（无 Job 隔离）",
                       L"Aria2 Manager - Running (no Job isolation)");
    case TRAY_STATE_RUNNING_STALE:
        return i18n_tr(L"Aria2 管理器 - 运行中（配置已变更，需重启）",
                       L"Aria2 Manager - Running (config changed)");
    case TRAY_STATE_MISSING_EXE:
        return i18n_tr(L"Aria2 管理器 - 未找到 aria2c.exe", L"Aria2 Manager - aria2c.exe Not Found");
    case TRAY_STATE_CONF_OVERSIZED:
        return i18n_tr(L"Aria2 管理器 - 配置超过 512KB 已拒启",
                       L"Aria2 Manager - Config >512KB (refused)");
    case TRAY_STATE_GAVE_UP:
        return i18n_tr(L"Aria2 管理器 - 已暂停自动重启", L"Aria2 Manager - Auto-restart paused");
    case TRAY_STATE_MANUAL_STOPPED:
        return i18n_tr(L"Aria2 管理器 - 已手动停止", L"Aria2 Manager - Stopped (manual)");
    default:
        return i18n_tr(L"Aria2 管理器 - 已停止", L"Aria2 Manager - Stopped");
    }
}

static void fill_nid(const TrayState *tray, TrayVisualState st, NOTIFYICONDATAW *nid) {
    memset(nid, 0, sizeof(*nid));
    nid->cbSize = sizeof(*nid);
    nid->hWnd = tray->hwnd;
    nid->uID = TRAY_ICON_ID;
    nid->uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid->uCallbackMessage = WM_APP_TRAYICON;
    nid->hIcon = select_tray_icon(tray, st);
    wcsncpy(nid->szTip, select_tray_tip(st), (sizeof(nid->szTip) / sizeof(WCHAR)) - 1);
}

static void load_tray_icons_for_dpi(TrayState *tray, HINSTANCE hinst, UINT dpi) {
    int cx = 0;
    int cy = 0;
    if (dpi > 0) {
        typedef int (WINAPI *PFN_GetSystemMetricsForDpi)(int, UINT);
        HMODULE huser = GetModuleHandleW(L"user32.dll");
        if (huser) {
            PFN_GetSystemMetricsForDpi pfn =
                (PFN_GetSystemMetricsForDpi)(ULONG_PTR)GetProcAddress(huser, "GetSystemMetricsForDpi");
            if (pfn) {
                cx = pfn(SM_CXSMICON, dpi);
                cy = pfn(SM_CYSMICON, dpi);
            }
        }
    }
    if (cx <= 0 || cy <= 0) {
        cx = GetSystemMetrics(SM_CXSMICON);
        cy = GetSystemMetrics(SM_CYSMICON);
    }

    /* 使用 LR_SHARED 共享图标句柄：系统按尺寸自动复用，退出与重载时无需 DestroyIcon。 */
    tray->icon_running = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON),
                                           IMAGE_ICON, cx, cy, LR_SHARED);
    if (!tray->icon_running) {
        tray->icon_running = LoadIconW(NULL, IDI_APPLICATION);
    }

    tray->icon_stopped = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_STOPPED_ICON),
                                           IMAGE_ICON, cx, cy, LR_SHARED);
}

void tray_init(TrayState *tray, HWND hwnd, HINSTANCE hinst) {
    memset(tray, 0, sizeof(*tray));
    tray->hwnd = hwnd;
    tray->taskbar_created_msg = RegisterWindowMessageW(L"TaskbarCreated");
    load_tray_icons_for_dpi(tray, hinst, 0);
}

void tray_reload_icons(TrayState *tray, HINSTANCE hinst, UINT dpi, const Aria2Proc *proc) {
    if (!tray || !tray->hwnd) return;
    load_tray_icons_for_dpi(tray, hinst, dpi);
    if (tray->icon_added) {
        TrayVisualState st = compute_visual_state(proc);
        NOTIFYICONDATAW nid;
        fill_nid(tray, st, &nid);
        if (Shell_NotifyIconW(NIM_MODIFY, &nid)) {
            tray->last_state = st;
        }
    }
}

bool tray_add_or_restore(TrayState *tray, const Aria2Proc *proc) {
    if (!tray || !tray->hwnd) return false;
    TrayVisualState st = compute_visual_state(proc);
    NOTIFYICONDATAW nid;
    fill_nid(tray, st, &nid);
    BOOL ok = Shell_NotifyIconW(NIM_ADD, &nid);
    if (!ok) {
        ok = Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
    tray->icon_added = (ok != FALSE);
    if (tray->icon_added) {
        tray->last_state = st;
    }
    return tray->icon_added;
}

static const WCHAR *select_menu_status(TrayVisualState st) {
    switch (st) {
    case TRAY_STATE_RUNNING:
        return i18n_tr(L"状态：Aria2 运行中", L"Status: Aria2 Running");
    case TRAY_STATE_RUNNING_NO_RPC:
        return i18n_tr(L"状态：Aria2 运行中（未启用 RPC）", L"Status: Aria2 Running (RPC off)");
    case TRAY_STATE_RUNNING_RPC_SECURE:
        return i18n_tr(L"状态：Aria2 运行中（rpc-secure 启用，无法管理）",
                       L"Status: Aria2 Running (rpc-secure on, not manageable)");
    case TRAY_STATE_RUNNING_SECRET_OVERFLOW:
        return i18n_tr(L"状态：Aria2 运行中（rpc-secret 超 255B，跳过 RPC）",
                       L"Status: Aria2 Running (rpc-secret >255B, RPC skipped)");
    case TRAY_STATE_RUNNING_NO_JOB:
        return i18n_tr(L"状态：Aria2 运行中（无 Job 隔离，强杀可能残留）",
                       L"Status: Aria2 Running (no Job isolation)");
    case TRAY_STATE_RUNNING_STALE:
        return i18n_tr(L"状态：Aria2 运行中（配置已变更）", L"Status: Aria2 Running (config changed)");
    case TRAY_STATE_MISSING_EXE:
        return i18n_tr(L"状态：未找到同目录 aria2c.exe", L"Status: aria2c.exe Not Found");
    case TRAY_STATE_CONF_OVERSIZED:
        return i18n_tr(L"状态：aria2.conf 超 512KB，已拒绝启动",
                       L"Status: aria2.conf >512KB (start refused)");
    case TRAY_STATE_MANUAL_STOPPED:
        return i18n_tr(L"状态：Aria2 已手动停止", L"Status: Aria2 Stopped (manual)");
    case TRAY_STATE_GAVE_UP:
        return i18n_tr(L"状态：连续失败，已暂停自动重启", L"Status: Auto-restart paused (check config)");
    default:
        return i18n_tr(L"状态：Aria2 已停止", L"Status: Aria2 Stopped");
    }
}

static void tray_apply_visual_state(TrayState *tray, TrayVisualState st) {
    if (!tray || !tray->icon_added || tray->last_state == st) return;
    NOTIFYICONDATAW nid;
    fill_nid(tray, st, &nid);
    nid.uFlags = NIF_ICON | NIF_TIP;
    if (Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        tray->last_state = st;
    }
}

void tray_update_status(TrayState *tray, const Aria2Proc *proc) {
    if (!tray || !tray->icon_added) return;
    tray_apply_visual_state(tray, compute_visual_state(proc));
}

void tray_show_balloon(const TrayState *tray, const WCHAR *title, const WCHAR *msg, bool is_error) {
    if (!tray || !tray->icon_added) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = tray->hwnd;
    nid.uID = TRAY_ICON_ID;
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
    if (tray->menu_open) return;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    tray->menu_open = true;

    TrayVisualState st = compute_visual_state(proc);
    bool running = state_is_running(st);
    tray_apply_visual_state(tray, st);
    bool autostart = autostart_is_enabled();

    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, select_menu_status(st));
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

    if (running) {
        AppendMenuW(menu, MF_STRING, IDM_RESTART_ARIA2,
                    aria2_proc_conf_stale(proc)
                        ? i18n_tr(L"重启 Aria2（应用新配置）", L"Restart Aria2 (apply new config)")
                        : i18n_tr(L"重启 Aria2", L"Restart Aria2"));
        AppendMenuW(menu, MF_STRING, IDM_STOP_ARIA2,
                    i18n_tr(L"停止 Aria2", L"Stop Aria2"));
    } else {
        AppendMenuW(menu, MF_STRING, IDM_RESTART_ARIA2,
                    i18n_tr(L"启动 Aria2", L"Start Aria2"));
    }

    AppendMenuW(menu, MF_STRING, IDM_OPEN_APP_DIR,
                i18n_tr(L"打开程序目录", L"Open Program Folder"));

    const WCHAR *active_log = aria2_proc_active_log_path(proc);
    bool log_enabled = (active_log && active_log[0] != L'\0');
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu,
                MF_STRING | ((!log_open && !log_enabled) ? (MF_DISABLED | MF_GRAYED) : 0),
                IDM_TOGGLE_LOG_VIEWER,
                log_open
                    ? i18n_tr(L"关闭日志窗口", L"Close Log Window")
                    : (log_enabled
                           ? i18n_tr(L"查看运行日志", L"View Log")
                           : i18n_tr(L"查看运行日志（已关闭）", L"View Log (disabled)")));
    /* 避免对 UNC 日志路径在 UI 线程同步 SMB 探测（断网可能阻塞）；点击「清空日志」时再按需执行。 */
    bool log_is_unc = log_enabled && active_log[0] == L'\\' && active_log[1] == L'\\';
    bool log_exists = log_enabled && (log_is_unc || win_file_exists(active_log));
    AppendMenuW(menu, MF_STRING | (log_exists ? 0 : (MF_DISABLED | MF_GRAYED)),
                IDM_CLEAR_LOG,
                i18n_tr(L"清空日志", L"Clear Log"));

    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING | (autostart ? MF_CHECKED : MF_UNCHECKED),
                IDM_TOGGLE_AUTOSTART,
                i18n_tr(L"开机自启动", L"Start with Windows"));

    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, i18n_tr(L"退出", L"Exit"));

    POINT pt = {0, 0};
    GetCursorPos(&pt);
    SetForegroundWindow(tray->hwnd);

    UINT align_flags = TPM_BOTTOMALIGN | TPM_LEFTALIGN;
    APPBARDATA abd;
    memset(&abd, 0, sizeof(abd));
    abd.cbSize = sizeof(abd);
    if (SHAppBarMessage(ABM_GETTASKBARPOS, &abd)) {
        switch (abd.uEdge) {
        case ABE_TOP:    align_flags = TPM_TOPALIGN    | TPM_LEFTALIGN;  break;
        case ABE_LEFT:   align_flags = TPM_BOTTOMALIGN | TPM_LEFTALIGN;  break;
        case ABE_RIGHT:  align_flags = TPM_BOTTOMALIGN | TPM_RIGHTALIGN; break;
        default:         align_flags = TPM_BOTTOMALIGN | TPM_LEFTALIGN;  break;
        }
    }
    UINT cmd = TrackPopupMenuEx(menu,
                                TPM_RIGHTBUTTON | align_flags | TPM_RETURNCMD,
                                pt.x, pt.y, tray->hwnd, NULL);
    tray->menu_open = false;
    DestroyMenu(menu);

    if (IsWindow(tray->hwnd)) {
        PostMessageW(tray->hwnd, WM_NULL, 0, 0);
        if (cmd != 0) {
            PostMessageW(tray->hwnd, WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
        }
    }
}

void tray_cleanup(TrayState *tray) {
    if (!tray) return;
    if (tray->icon_added) {
        NOTIFYICONDATAW nid;
        memset(&nid, 0, sizeof(nid));
        nid.cbSize = sizeof(nid);
        nid.hWnd = tray->hwnd;
        nid.uID = TRAY_ICON_ID;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        tray->icon_added = false;
    }
    tray->last_state = TRAY_STATE_UNKNOWN;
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
