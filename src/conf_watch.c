#include "conf_watch.h"
#include "resource.h"

static HWND    s_notify_hwnd = NULL;
static HANDLE  s_change = NULL;   /* FindFirstChangeNotification handle */
static HANDLE  s_abort = NULL;    /* manual-reset event, set on stop */
static HANDLE  s_thread = NULL;

/*
 * One blocking wait per change event: no polling, no timer. The thread only
 * forwards a wake-up; all conf parsing stays on the UI thread.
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
        if (s_notify_hwnd && IsWindow(s_notify_hwnd)) {
            PostMessageW(s_notify_hwnd, WM_APP_CONF_CHANGED, 0, 0);
        }
        if (!FindNextChangeNotification(s_change)) {
            break;
        }
    }
    return 0;
}

bool conf_watch_start(HWND notify_hwnd, const WCHAR *dir) {
    if (s_thread) return true;
    if (!notify_hwnd || !dir || !*dir) return false;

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
