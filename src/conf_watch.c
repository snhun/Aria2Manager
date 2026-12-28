#include "conf_watch.h"
#include "resource.h"

#include <string.h>

#define CONF_WATCH_DEBOUNCE_MS  250UL

static HANDLE     s_dir = INVALID_HANDLE_VALUE;
static HANDLE     s_event = NULL;
static OVERLAPPED s_ov;
static DWORD      s_buf[1024]; /* 4 KB，DWORD 对齐满足 FILE_NOTIFY_INFORMATION 要求 */
static bool       s_pending = false;
static bool       s_paused = false;

static WCHAR      s_target_name[MAX_PATH];
static size_t     s_target_len = 0;

static bool issue_read(void) {
    if (s_dir == INVALID_HANDLE_VALUE || !s_event) return false;
    ResetEvent(s_event);
    memset(&s_ov, 0, sizeof(s_ov));
    s_ov.hEvent = s_event;

    BOOL ok = ReadDirectoryChangesW(
        s_dir,
        s_buf,
        (DWORD)sizeof(s_buf),
        FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE,
        NULL,
        &s_ov,
        NULL);
    if (!ok) {
        conf_watch_stop();
        return false;
    }
    s_pending = true;
    return true;
}

static bool buffer_mentions_target(DWORD bytes) {
    /* bytes == 0 表示内核通知缓冲溢出，保守视为目标可能已变更。 */
    if (bytes == 0) return true;

    const BYTE *base = (const BYTE *)s_buf;
    DWORD offset = 0;
    while (offset + sizeof(DWORD) * 3 <= bytes) {
        const FILE_NOTIFY_INFORMATION *fni = (const FILE_NOTIFY_INFORMATION *)(base + offset);
        DWORD name_bytes = fni->FileNameLength;
        if ((const BYTE *)fni->FileName + name_bytes <= base + bytes) {
            if (name_bytes == s_target_len * sizeof(WCHAR) &&
                _wcsnicmp(fni->FileName, s_target_name, s_target_len) == 0) {
                return true;
            }
        }

        if (fni->NextEntryOffset == 0) break;
        if (fni->NextEntryOffset > bytes - offset) break;
        offset += fni->NextEntryOffset;
    }
    return false;
}

bool conf_watch_start(const WCHAR *dir, const WCHAR *conf_path) {
    if (s_dir != INVALID_HANDLE_VALUE) return true;
    if (!dir || !*dir || !conf_path || !*conf_path) return false;

    const WCHAR *slash = wcsrchr(conf_path, L'\\');
    const WCHAR *fname = slash ? (slash + 1) : conf_path;
    size_t flen = wcslen(fname);
    if (flen == 0 || flen >= MAX_PATH) return false;
    memcpy(s_target_name, fname, (flen + 1) * sizeof(WCHAR));
    s_target_len = flen;

    s_dir = CreateFileW(dir, FILE_LIST_DIRECTORY,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
                        NULL);
    if (s_dir == INVALID_HANDLE_VALUE) {
        return false;
    }

    s_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!s_event) {
        CloseHandle(s_dir);
        s_dir = INVALID_HANDLE_VALUE;
        return false;
    }

    s_pending = false;
    s_paused = false;
    return issue_read();
}

HANDLE conf_watch_wait_handle(void) {
    return (s_dir != INVALID_HANDLE_VALUE && s_event && s_pending && !s_paused) ? s_event : NULL;
}

void conf_watch_on_signaled(HWND hwnd) {
    if (s_dir == INVALID_HANDLE_VALUE || !s_pending || s_paused) return;

    DWORD bytes = 0;
    BOOL ok = GetOverlappedResult(s_dir, &s_ov, &bytes, FALSE);
    s_pending = false;
    if (!ok) {
        conf_watch_stop();
        return;
    }

    if (!buffer_mentions_target(bytes)) {
        /* 仅为 aria2.log / aria2.session 等无关文件写入，直接重新布防，零定时器零 stat。 */
        (void)issue_read();
        return;
    }

    if (!hwnd || !SetTimer(hwnd, IDT_CONF_DEBOUNCE, CONF_WATCH_DEBOUNCE_MS, NULL)) {
        (void)issue_read();
        return;
    }
    s_paused = true;
}

bool conf_watch_on_debounce_timer(HWND hwnd) {
    if (hwnd) {
        KillTimer(hwnd, IDT_CONF_DEBOUNCE);
    }
    if (s_dir == INVALID_HANDLE_VALUE || !s_paused) {
        s_paused = false;
        return false;
    }

    s_paused = false;
    /* 在调用方重读配置之前先重新投递监听，确保重读期间的后续编辑不会丢失。 */
    (void)issue_read();
    return true;
}

void conf_watch_stop(void) {
    if (s_dir != INVALID_HANDLE_VALUE) {
        if (s_pending) {
            CancelIo(s_dir);
            DWORD dummy = 0;
            GetOverlappedResult(s_dir, &s_ov, &dummy, TRUE);
            s_pending = false;
        }
        CloseHandle(s_dir);
        s_dir = INVALID_HANDLE_VALUE;
    }
    if (s_event) {
        CloseHandle(s_event);
        s_event = NULL;
    }
    s_paused = false;
}
