#include "conf_watch.h"
#include "resource.h"

#include <stdlib.h>
#include <string.h>

#define CONF_WATCH_DEBOUNCE_MS        250U
#define CONF_WATCH_ERROR_RETRY_MS     50U
#define CONF_WATCH_DEGRADED_POLL_MS   3000U
#define CONF_WATCH_CANCEL_WAIT_MS     1000UL

typedef enum WatchTimerMode {
    WATCH_TIMER_NONE = 0,
    WATCH_TIMER_DEBOUNCE,
    WATCH_TIMER_ERROR_RETRY,
    WATCH_TIMER_DEGRADED_POLL
} WatchTimerMode;

/*
 * 每次监听会话独占一份 OVERLAPPED 与 4KB 内核写入缓冲（ov 置首便于测试桩定位会话块）。
 * 内核/过滤驱动可能异步向 ov、buf 写入并触发 hev；因此超时未完成的会话块绝不 free 或复用。
 */
typedef struct WatchSession {
    OVERLAPPED ov;
    HANDLE     hdir;
    HANDLE     hev;
    bool       pending;
    DWORD      buf[1024]; /* 4 KB，DWORD 对齐满足 FILE_NOTIFY_INFORMATION 要求 */
} WatchSession;

static WatchSession  *s_sess = NULL;
static bool           s_degraded = false;
static bool           s_final_stopped = false;
static bool           s_degraded_poll_ready = false;
static WatchTimerMode s_timer_mode = WATCH_TIMER_NONE;
static HWND           s_hwnd = NULL;

static WCHAR          s_dir_path[MAX_PATH];
static WCHAR          s_target_name[MAX_PATH];
static size_t         s_target_len = 0;

static void teardown_session(void);

static void schedule_conf_timer(HWND hwnd, WatchTimerMode mode, UINT ms) {
    if (hwnd) {
        KillTimer(hwnd, IDT_CONF_DEBOUNCE);
        if (SetTimer(hwnd, IDT_CONF_DEBOUNCE, ms, NULL)) {
            s_timer_mode = mode;
            return;
        }
    }
    s_timer_mode = WATCH_TIMER_NONE;
}

static bool issue_read(void) {
    if (!s_sess || s_sess->hdir == INVALID_HANDLE_VALUE || !s_sess->hev) return false;
    if (s_sess->pending) return true;

    ResetEvent(s_sess->hev);
    memset(&s_sess->ov, 0, sizeof(s_sess->ov));
    s_sess->ov.hEvent = s_sess->hev;

    BOOL ok = ReadDirectoryChangesW(
        s_sess->hdir,
        s_sess->buf,
        (DWORD)sizeof(s_sess->buf),
        FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE,
        NULL,
        &s_sess->ov,
        NULL);
    if (!ok) {
        s_sess->pending = false;
        return false;
    }
    s_sess->pending = true;
    return true;
}

/* 当前会话不可用或需重开目录句柄时，确保会话存在并投递一次 ReadDirectoryChangesW。 */
static bool open_session_and_issue(void) {
    if (s_final_stopped || s_dir_path[0] == L'\0') return false;

    if (!s_sess) {
        WatchSession *fresh = (WatchSession *)calloc(1, sizeof(WatchSession));
        if (!fresh) return false;
        fresh->hdir = INVALID_HANDLE_VALUE;

        fresh->hdir = CreateFileW(s_dir_path, FILE_LIST_DIRECTORY,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  NULL, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
                                  NULL);
        if (fresh->hdir == INVALID_HANDLE_VALUE) {
            free(fresh);
            return false;
        }

        fresh->hev = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!fresh->hev) {
            CloseHandle(fresh->hdir);
            free(fresh);
            return false;
        }
        s_sess = fresh;
    }

    return issue_read();
}

static void enter_degraded_poll(HWND hwnd) {
    HWND target = hwnd ? hwnd : s_hwnd;
    if (target) s_hwnd = target;

    teardown_session();
    s_degraded = true;
    schedule_conf_timer(target, WATCH_TIMER_DEGRADED_POLL, CONF_WATCH_DEGRADED_POLL_MS);
}

static bool buffer_mentions_target(const WatchSession *sess, DWORD bytes) {
    /* bytes == 0 表示内核通知缓冲溢出，保守视为目标可能已变更。 */
    if (bytes == 0) return true;
    if (bytes > (DWORD)sizeof(sess->buf)) bytes = (DWORD)sizeof(sess->buf);

    const BYTE *base = (const BYTE *)sess->buf;
    DWORD offset = 0;
    while (offset + sizeof(DWORD) * 3 <= bytes) {
        const FILE_NOTIFY_INFORMATION *fni = (const FILE_NOTIFY_INFORMATION *)(base + offset);
        DWORD name_bytes = fni->FileNameLength;
        const BYTE *fname_ptr = (const BYTE *)fni->FileName;
        if (fname_ptr <= base + bytes &&
            name_bytes <= (DWORD)((base + bytes) - fname_ptr)) {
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
    if (!dir || !*dir || !conf_path || !*conf_path) return false;

    size_t dlen = wcslen(dir);
    if (dlen == 0 || dlen >= MAX_PATH) return false;

    const WCHAR *slash = NULL;
    for (const WCHAR *p = conf_path; *p; ++p) {
        if (*p == L'\\' || *p == L'/') {
            slash = p;
        }
    }
    const WCHAR *fname = slash ? (slash + 1) : conf_path;
    size_t flen = wcslen(fname);
    if (flen == 0 || flen >= MAX_PATH) return false;

    if (s_sess && s_sess->pending && !s_degraded && !s_final_stopped &&
        s_target_len == flen &&
        _wcsnicmp(s_target_name, fname, flen) == 0 &&
        _wcsicmp(s_dir_path, dir) == 0) {
        return true;
    }

    HWND prev_hwnd = s_hwnd;
    teardown_session();
    if (prev_hwnd) KillTimer(prev_hwnd, IDT_CONF_DEBOUNCE);

    s_timer_mode = WATCH_TIMER_NONE;
    s_degraded = false;
    s_final_stopped = false;
    s_degraded_poll_ready = false;
    s_target_len = flen;
    memcpy(s_target_name, fname, (flen + 1) * sizeof(WCHAR));
    memcpy(s_dir_path, dir, (dlen + 1) * sizeof(WCHAR));

    if (open_session_and_issue()) {
        return true;
    }

    /* 首次即失败：保留 s_dir_path 与目标名，进入降级等待 idle/轮询恢复。 */
    enter_degraded_poll(s_hwnd);
    return false;
}

HANDLE conf_watch_wait_handle(void) {
    if (s_final_stopped || s_degraded || s_timer_mode != WATCH_TIMER_NONE ||
        !s_sess || !s_sess->pending || !s_sess->hev) {
        return NULL;
    }
    return s_sess->hev;
}

void conf_watch_on_signaled(HWND hwnd) {
    if (hwnd) s_hwnd = hwnd;
    if (s_final_stopped || s_degraded || !s_sess || !s_sess->pending) return;

    DWORD bytes = 0;
    BOOL ok = GetOverlappedResult(s_sess->hdir, &s_sess->ov, &bytes, FALSE);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    if (!ok && err == ERROR_IO_INCOMPLETE) {
        /* 伪唤醒或内核 IRP 仍在途：保持 pending=true，严禁复用/释放 OVERLAPPED 与缓冲。 */
        return;
    }
    s_sess->pending = false;

    HWND target = hwnd ? hwnd : s_hwnd;

    if (!ok) {
        if (err == ERROR_NOTIFY_ENUM_DIR) {
            /*
             * 系统事件缓冲溢出：变更集合已丢失但目录句柄仍有效。
             * 安排 50ms 补偿重读，到期回调返回 true 由调用方按内容哈希全量核对。
             */
            schedule_conf_timer(target, WATCH_TIMER_ERROR_RETRY, CONF_WATCH_ERROR_RETRY_MS);
            if (s_timer_mode != WATCH_TIMER_ERROR_RETRY) {
                /* 无法挂定时器时至少恢复布防，绝不死监听。 */
                if (!issue_read()) enter_degraded_poll(target);
            }
            return;
        }
        conf_watch_handle_broken(target);
        return;
    }

    if (!buffer_mentions_target(s_sess, bytes)) {
        /* 仅为 aria2.log / aria2.session 等无关文件写入，直接重新布防，零定时器零 stat。 */
        if (!issue_read()) enter_degraded_poll(target);
        return;
    }

    schedule_conf_timer(target, WATCH_TIMER_DEBOUNCE, CONF_WATCH_DEBOUNCE_MS);
    if (s_timer_mode != WATCH_TIMER_DEBOUNCE) {
        if (!issue_read()) enter_degraded_poll(target);
    }
}

bool conf_watch_on_debounce_timer(HWND hwnd) {
    if (hwnd) {
        KillTimer(hwnd, IDT_CONF_DEBOUNCE);
        s_hwnd = hwnd;
    }

    WatchTimerMode mode = s_timer_mode;
    s_timer_mode = WATCH_TIMER_NONE;
    s_degraded_poll_ready = false;

    if (s_final_stopped) return false;

    HWND target = hwnd ? hwnd : s_hwnd;

    if (mode == WATCH_TIMER_DEBOUNCE || mode == WATCH_TIMER_ERROR_RETRY) {
        s_degraded = false;
        /* 在调用方重读配置之前先重新投递监听，确保重读期间的后续编辑不会丢失。 */
        if (!open_session_and_issue()) {
            enter_degraded_poll(target);
        }
        return true;
    }

    if (mode == WATCH_TIMER_DEGRADED_POLL || s_degraded) {
        /* 纯降级周期探测：无论本次是否恢复投递成功，都不触发 handle_conf_changed。 */
        if (open_session_and_issue()) {
            s_degraded = false;
            /* 已恢复事件监听：顶部已 KillTimer，不再保留任何周期定时器。 */
        } else {
            s_degraded = true;
            schedule_conf_timer(target, WATCH_TIMER_DEGRADED_POLL, CONF_WATCH_DEGRADED_POLL_MS);
        }
        s_degraded_poll_ready = true;
        return false;
    }

    return false;
}

bool conf_watch_take_degraded_poll(void) {
    bool ready = s_degraded_poll_ready;
    s_degraded_poll_ready = false;
    return ready;
}

void conf_watch_on_idle_timer(HWND hwnd) {
    /* 健康事件驱动或已最终停止：零 syscall 快路径。 */
    if (s_final_stopped || !s_degraded) return;
    if (s_timer_mode != WATCH_TIMER_NONE) return;

    if (hwnd) s_hwnd = hwnd;
    if (open_session_and_issue()) {
        s_degraded = false;
        /* 降级窗口期可能漏过配置变更：置位通知调用方执行一次补偿刷新。 */
        s_degraded_poll_ready = true;
        return;
    }

    /* 恢复投递仍失败：挂上 3s 周期探测定时器继续自恢复。 */
    schedule_conf_timer(hwnd ? hwnd : s_hwnd,
                        WATCH_TIMER_DEGRADED_POLL, CONF_WATCH_DEGRADED_POLL_MS);
}

void conf_watch_schedule_recheck(HWND hwnd) {
    if (s_final_stopped) return;
    if (hwnd) s_hwnd = hwnd;

    HWND target = hwnd ? hwnd : s_hwnd;
    if (!target) return;

    if (s_timer_mode == WATCH_TIMER_DEBOUNCE || s_timer_mode == WATCH_TIMER_ERROR_RETRY) {
        return;
    }

    schedule_conf_timer(target, WATCH_TIMER_ERROR_RETRY, CONF_WATCH_ERROR_RETRY_MS);
}

void conf_watch_handle_broken(HWND hwnd) {
    if (s_final_stopped) return;
    if (hwnd) s_hwnd = hwnd;

    HWND target = hwnd ? hwnd : s_hwnd;
    bool owed_full_check = (s_timer_mode == WATCH_TIMER_DEBOUNCE ||
                            s_timer_mode == WATCH_TIMER_ERROR_RETRY);

    if (target) KillTimer(target, IDT_CONF_DEBOUNCE);
    s_timer_mode = WATCH_TIMER_NONE;
    s_degraded_poll_ready = false;

    teardown_session();
    s_degraded = true;

    if (owed_full_check) {
        /* 先兑现一次全量核对债务（到期返回 true），若句柄仍坏则回调内部转回降级轮询。 */
        schedule_conf_timer(target, WATCH_TIMER_ERROR_RETRY, CONF_WATCH_ERROR_RETRY_MS);
        if (s_timer_mode == WATCH_TIMER_NONE) {
            schedule_conf_timer(target, WATCH_TIMER_DEGRADED_POLL, CONF_WATCH_DEGRADED_POLL_MS);
        }
    } else {
        schedule_conf_timer(target, WATCH_TIMER_DEGRADED_POLL, CONF_WATCH_DEGRADED_POLL_MS);
    }
}

/*
 * 有界回收辅助：先脱离全局会话指针再取消旧会话。
 * - 正常路径：CancelIo / CancelIoEx + 最多 1s WaitForSingleObject，收割后关闭句柄并 free(sess)；
 * - 超时分支（防 UAF 核心）：1s 后事件仍未触发，说明内核/过滤驱动仍可能向 sess->ov、sess->buf
 *   写数据并稍后触发 sess->hev。此时关闭 hdir/hev 或 free(sess) 都可能引发驱动回调 UAF；
 *   因此直接丢弃引用、故意泄漏这一块 4KB+ 会话内存与两个句柄（仅极端驱动卡死路径发生，
 *   最终由 ExitProcess 统一回收），后续 conf_watch_start 只会 calloc 全新的 WatchSession，
 *   从数学上彻底隔离迟到 DMA/内核写。
 */
static void dispose_session(WatchSession *sess) {
    if (!sess) return;

    if (sess->hdir != INVALID_HANDLE_VALUE) {
        if (sess->pending) {
            BOOL cancelled = CancelIo(sess->hdir);
            if (!cancelled) {
                (void)CancelIoEx(sess->hdir, &sess->ov);
            }
            DWORD wr = WaitForSingleObject(sess->hev, CONF_WATCH_CANCEL_WAIT_MS);
            if (wr != WAIT_OBJECT_0) {
                /* cppcheck-suppress memleak */
                return; /* 防 UAF 故意保留：既不 CloseHandle 也不 free，不再触碰 sess */
            }
            DWORD dummy = 0;
            (void)GetOverlappedResult(sess->hdir, &sess->ov, &dummy, FALSE);
            sess->pending = false;
        }
        CloseHandle(sess->hdir);
        sess->hdir = INVALID_HANDLE_VALUE;
    }

    if (sess->hev) {
        CloseHandle(sess->hev);
        sess->hev = NULL;
    }
    free(sess);
}

static void teardown_session(void) {
    WatchSession *old = s_sess;
    s_sess = NULL; /* 先置空，杜绝任何重入或迟到回调触碰当前静态状态 */
    dispose_session(old);
}

void conf_watch_stop(void) {
    s_final_stopped = true;
    if (s_hwnd) {
        KillTimer(s_hwnd, IDT_CONF_DEBOUNCE);
    }
    s_hwnd = NULL;
    s_timer_mode = WATCH_TIMER_NONE;
    s_degraded = false;
    s_degraded_poll_ready = false;

    teardown_session();

    s_dir_path[0] = L'\0';
    s_target_name[0] = L'\0';
    s_target_len = 0;
}
