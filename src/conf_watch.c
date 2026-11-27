#include "conf_watch.h"
#include "resource.h"

#include <string.h>

static HWND    s_notify_hwnd = NULL;
static HANDLE  s_change = NULL;   /* FindFirstChangeNotification handle */
static HANDLE  s_abort = NULL;    /* manual-reset event, set on stop */
static HANDLE  s_thread = NULL;

/* Last seen aria2.conf metadata, owned by the watcher thread. */
static WCHAR    s_conf_path[MAX_PATH];
static bool     s_conf_existed = false;
static FILETIME s_conf_write;
static DWORD    s_conf_size_lo = 0;
static DWORD    s_conf_size_hi = 0;

/*
 * The folder watch fires for *any* file in the app folder - including aria2.log,
 * which aria2 rewrites while downloading. Reporting all of them would flood the
 * message queue (PostMessage stops at 10 000 pending messages and would then drop
 * unrelated messages too), so a wake-up is only forwarded when aria2.conf itself
 * actually changed.
 */
static bool conf_metadata_changed(void) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(s_conf_path, GetFileExInfoStandard, &fad)) {
        bool was_present = s_conf_existed;
        s_conf_existed = false;
        return was_present; /* report the disappearance exactly once */
    }

    bool changed = !s_conf_existed ||
                   fad.ftLastWriteTime.dwLowDateTime != s_conf_write.dwLowDateTime ||
                   fad.ftLastWriteTime.dwHighDateTime != s_conf_write.dwHighDateTime ||
                   fad.nFileSizeLow != s_conf_size_lo ||
                   fad.nFileSizeHigh != s_conf_size_hi;

    s_conf_existed = true;
    s_conf_write = fad.ftLastWriteTime;
    s_conf_size_lo = fad.nFileSizeLow;
    s_conf_size_hi = fad.nFileSizeHigh;
    return changed;
}

/*
 * One blocking wait per change event: no polling, no timer. Everything that is
 * expensive (parsing aria2.conf) still happens on the UI thread.
 */
static DWORD WINAPI watch_proc(LPVOID param) {
    (void)param;
    HANDLE handles[2];
    handles[0] = s_change;
    handles[1] = s_abort;

    for (;;) {
        DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (wait != WAIT_OBJECT_0) {
            break; /* abort signalled (or the handle was closed) */
        }
        if (conf_metadata_changed() && s_notify_hwnd && IsWindow(s_notify_hwnd)) {
            PostMessageW(s_notify_hwnd, WM_APP_CONF_CHANGED, 0, 0);
        }
        if (!FindNextChangeNotification(s_change)) {
            break;
        }
    }
    return 0;
}

bool conf_watch_start(HWND notify_hwnd, const WCHAR *dir, const WCHAR *conf_path) {
    if (s_thread) return true;
    if (!notify_hwnd || !dir || !*dir || !conf_path || !*conf_path) return false;
    if (wcslen(conf_path) >= MAX_PATH) return false;

    memcpy(s_conf_path, conf_path, (wcslen(conf_path) + 1) * sizeof(WCHAR));
    (void)conf_metadata_changed(); /* baseline: only later changes are reported */

    s_change = FindFirstChangeNotificationW(
        dir, FALSE,
        FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_FILE_NAME);
    if (s_change == INVALID_HANDLE_VALUE) {
        s_change = NULL;
        return false;
    }

    s_abort = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!s_abort) {
        FindCloseChangeNotification(s_change);
        s_change = NULL;
        return false;
    }

    s_notify_hwnd = notify_hwnd;
    s_thread = CreateThread(NULL, 0, watch_proc, NULL, 0, NULL);
    if (!s_thread) {
        CloseHandle(s_abort);
        s_abort = NULL;
        FindCloseChangeNotification(s_change);
        s_change = NULL;
        s_notify_hwnd = NULL;
        return false;
    }
    return true;
}

void conf_watch_stop(void) {
    if (s_abort) {
        SetEvent(s_abort);
    }
    if (s_thread) {
        WaitForSingleObject(s_thread, 2000);
        CloseHandle(s_thread);
        s_thread = NULL;
    }
    if (s_change) {
        FindCloseChangeNotification(s_change);
        s_change = NULL;
    }
    if (s_abort) {
        CloseHandle(s_abort);
        s_abort = NULL;
    }
    s_notify_hwnd = NULL;
}
