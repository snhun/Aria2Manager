#include "conf_watch.h"
#include "resource.h"

#include <string.h>

/*
 * The folder watch also fires for aria2.log and aria2.session, which aria2
 * rewrites continuously while downloading. Pausing 250 ms before calling
 * FindNextChangeNotification collapses a burst into a single stat without
 * losing any edit that lands during the pause.
 */
#define CONF_WATCH_DEBOUNCE_MS  250UL
/* Bounded retries after a transient stat failure (e.g. AV/editor lock); zero
   polling during normal idle waits. */
#define CONF_WATCH_STAT_RETRIES 4U

static HANDLE       s_change = NULL;     /* FindFirstChangeNotification handle */
static bool         s_paused = false;    /* true while debounce timer is pending */
static unsigned int s_retry_left = 0;

/* Last seen aria2.conf metadata (main-thread owned, zero locking). */
static WCHAR        s_conf_path[MAX_PATH];
static bool         s_conf_existed = false;
static FILETIME     s_conf_write;
static DWORD        s_conf_size_lo = 0;
static DWORD        s_conf_size_hi = 0;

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

bool conf_watch_start(const WCHAR *dir, const WCHAR *conf_path) {
    if (s_change) return true;
    if (!dir || !*dir || !conf_path || !*conf_path) return false;
    size_t conf_len = wcslen(conf_path);
    if (conf_len >= MAX_PATH) return false;

    memcpy(s_conf_path, conf_path, (conf_len + 1) * sizeof(WCHAR));
    /*
     * Arm the directory notification BEFORE sampling the baseline metadata so
     * an edit landing in the start-up gap is never missed.
     */
    s_change = FindFirstChangeNotificationW(
        dir, FALSE,
        FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_FILE_NAME);
    if (s_change == INVALID_HANDLE_VALUE) {
        s_change = NULL;
        return false;
    }

    s_paused = false;
    s_retry_left = 0;
    s_conf_existed = false;
    memset(&s_conf_write, 0, sizeof(s_conf_write));
    s_conf_size_lo = 0;
    s_conf_size_hi = 0;
    (void)conf_metadata_changed(); /* baseline: only later changes are reported */
    return true;
}

HANDLE conf_watch_wait_handle(void) {
    /*
     * Both the initial 250 ms debounce and any bounded stat-retry wait keep the
     * directory handle out of MsgWaitForMultipleObjectsEx so unrelated writes
     * (aria2.log / aria2.session) cannot fire conf_watch_on_signaled() and reset
     * s_retry_left back to full, which would turn 4 bounded retries into endless
     * 4 Hz polling.
     */
    return (s_change && !s_paused && s_retry_left == 0) ? s_change : NULL;
}

void conf_watch_on_signaled(HWND hwnd) {
    if (!s_change || s_paused || s_retry_left > 0) return;
    if (!hwnd || !SetTimer(hwnd, IDT_CONF_DEBOUNCE, CONF_WATCH_DEBOUNCE_MS, NULL)) {
        /* 无法挂载去抖定时器时立即重装监听，避免 s_paused 永久卡死 */
        if (!FindNextChangeNotification(s_change)) {
            conf_watch_stop();
        }
        return;
    }
    s_paused = true;
    s_retry_left = 0;
}

bool conf_watch_on_debounce_timer(HWND hwnd) {
    if (hwnd) {
        KillTimer(hwnd, IDT_CONF_DEBOUNCE);
    }
    if (!s_change) {
        s_paused = false;
        s_retry_left = 0;
        return false;
    }

    bool from_signal = s_paused;
    if (from_signal) {
        s_paused = false;
        /*
         * Re-arm BEFORE reading metadata: if aria2.conf is edited while or
         * right after we stat it, the handle becomes signalled again and the
         * next wait catches it.
         */
        if (!FindNextChangeNotification(s_change)) {
            conf_watch_stop();
            return false;
        }
    } else if (s_retry_left > 0) {
        s_retry_left--;
    } else {
        return false;
    }

    int st = conf_metadata_changed();
    if (st < 0) {
        if (from_signal) {
            s_retry_left = CONF_WATCH_STAT_RETRIES;
        }
        if (s_retry_left > 0) {
            if (!hwnd || !SetTimer(hwnd, IDT_CONF_DEBOUNCE, CONF_WATCH_DEBOUNCE_MS, NULL)) {
                s_retry_left = 0;
            }
        }
        return false;
    }

    s_retry_left = 0;
    return st > 0;
}

void conf_watch_stop(void) {
    if (s_change) {
        FindCloseChangeNotification(s_change);
        s_change = NULL;
    }
    s_paused = false;
    s_retry_left = 0;
}
