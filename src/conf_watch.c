#include "conf_watch.h"
#include "resource.h"

#include <string.h>

/* The watcher blocks in WaitForMultipleObjects, so it reacts to the abort event
   immediately; this budget only guards against a pathologically slow teardown. */
#define CONF_WATCH_STOP_WAIT_MS 500UL
/*
 * The folder watch also fires for aria2.log and aria2.session, which aria2
 * rewrites continuously while downloading (several times a second at higher
 * log levels). Pausing briefly after each wake-up lets a burst collapse into a
 * single check, capping the watcher at a few wake-ups per second instead of
 * one per log flush. Changes made during the pause are recorded by the system
 * and satisfy the next wait, so none is lost; the pause waits on the abort
 * event, so shutdown stays immediate.
 */
#define CONF_WATCH_DEBOUNCE_MS  250UL
/* Bounded retries after a transient stat failure (e.g. AV/editor lock); zero
   polling during normal idle waits. */
#define CONF_WATCH_STAT_RETRIES 4U
/* The watcher only stats one file and posts a message: a small stack
   reservation is plenty and keeps the address-space footprint minimal. */
#define CONF_WATCH_STACK_BYTES  (64U * 1024U)
#ifndef STACK_SIZE_PARAM_IS_A_RESERVATION
#define STACK_SIZE_PARAM_IS_A_RESERVATION 0x00010000UL
#endif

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
/* Returns 1 if aria2.conf changed, 0 if unchanged, -1 on transient stat error. */
static int conf_metadata_changed(void) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(s_conf_path, GetFileExInfoStandard, &fad)) {
        DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
            return -1; /* transient stat error: do not report disappearance */
        }
        bool was_present = s_conf_existed;
        s_conf_existed = false;
        return was_present ? 1 : 0; /* report the disappearance exactly once */
    }
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        bool was_present = s_conf_existed;
        s_conf_existed = false;
        return was_present ? 1 : 0;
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
    return changed ? 1 : 0;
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
    unsigned int retry_left = 0;

    for (;;) {
        DWORD timeout = (retry_left > 0) ? CONF_WATCH_DEBOUNCE_MS : INFINITE;
        DWORD wait = WaitForMultipleObjects(2, handles, FALSE, timeout);
        if (wait == WAIT_OBJECT_0) {
            if (WaitForSingleObject(s_abort, CONF_WATCH_DEBOUNCE_MS) != WAIT_TIMEOUT) {
                break; /* abort signalled during the debounce pause */
            }
            /*
             * Re-arm BEFORE reading metadata: if aria2.conf is edited while or
             * right after we stat it, the handle becomes signalled again and the
             * next iteration catches it. Calling FindNextChangeNotification after
             * the stat would reset a change that landed in the gap and lose it.
             */
            if (!FindNextChangeNotification(s_change)) {
                break;
            }
        } else if (wait == WAIT_TIMEOUT && retry_left > 0) {
            retry_left--;
        } else {
            break; /* abort signalled (or the handle was closed) */
        }

        int st = conf_metadata_changed();
        if (st < 0) {
            if (wait == WAIT_OBJECT_0) {
                retry_left = CONF_WATCH_STAT_RETRIES;
            }
        } else {
            retry_left = 0;
            if (st > 0 && s_notify_hwnd && IsWindow(s_notify_hwnd)) {
                PostMessageW(s_notify_hwnd, WM_APP_CONF_CHANGED, 0, 0);
            }
        }
    }
    return 0;
}

bool conf_watch_start(HWND notify_hwnd, const WCHAR *dir, const WCHAR *conf_path) {
    if (s_thread) return true;
    if (!notify_hwnd || !dir || !*dir || !conf_path || !*conf_path) return false;
    size_t conf_len = wcslen(conf_path);
    if (conf_len >= MAX_PATH) return false;

    memcpy(s_conf_path, conf_path, (conf_len + 1) * sizeof(WCHAR));
    /*
     * Arm the directory notification BEFORE sampling the baseline metadata so
     * an edit landing in the start-up gap is never missed (same ordering
     * invariant as FindNextChangeNotification in watch_proc).
     */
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

    s_conf_existed = false;
    memset(&s_conf_write, 0, sizeof(s_conf_write));
    s_conf_size_lo = 0;
    s_conf_size_hi = 0;
    (void)conf_metadata_changed(); /* baseline: only later changes are reported */

    s_notify_hwnd = notify_hwnd;
    s_thread = CreateThread(NULL, CONF_WATCH_STACK_BYTES, watch_proc, NULL,
                            STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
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

void conf_watch_request_stop(void) {
    /* Wakes the watcher out of WaitForMultipleObjects; the handles stay open
       until conf_watch_stop() has confirmed the thread is gone. */
    if (s_abort) {
        SetEvent(s_abort);
    }
}

void conf_watch_stop(void) {
    conf_watch_request_stop();

    /*
     * Only tear the shared handles down once the watcher has really stopped.
     * The wait used to be unconditional and its result ignored: if the thread
     * was still inside WaitForMultipleObjects (or between the wait and the next
     * FindNextChangeNotification), closing s_change/s_abort underneath it would
     * make it act on recycled handles. A watcher that outlives this call is left
     * to process teardown instead - a leaked handle is harmless there, whereas
     * closing one a live thread still uses is not.
     */
    if (s_thread) {
        bool exited = (WaitForSingleObject(s_thread, CONF_WATCH_STOP_WAIT_MS) == WAIT_OBJECT_0);
        CloseHandle(s_thread);
        s_thread = NULL;
        if (!exited) {
            return;
        }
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
