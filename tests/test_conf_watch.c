/* Keep assert() active even when the compiler is invoked with -DNDEBUG. */
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#include "windows.h"

typedef void *HWND;
typedef unsigned int UINT;
typedef uintptr_t UINT_PTR;
typedef void (*TIMERPROC)(HWND, UINT, UINT_PTR, DWORD);

#define FILE_LIST_DIRECTORY          0x0001UL
#define FILE_FLAG_BACKUP_SEMANTICS   0x02000000UL
#define FILE_FLAG_OVERLAPPED         0x40000000UL
#define FILE_NOTIFY_CHANGE_FILE_NAME 0x00000001UL
#define FILE_NOTIFY_CHANGE_SIZE      0x00000008UL
#define FILE_NOTIFY_CHANGE_LAST_WRITE 0x00000010UL
#define ERROR_SUCCESS                0UL
#define ERROR_NOTIFY_ENUM_DIR        1022UL
#define ERROR_OPERATION_ABORTED      995UL
#define ERROR_IO_INCOMPLETE          996UL
#define ERROR_NOT_FOUND              1168UL

typedef struct _FILE_NOTIFY_INFORMATION {
    DWORD NextEntryOffset;
    DWORD Action;
    DWORD FileNameLength;
    WCHAR FileName[1];
} FILE_NOTIFY_INFORMATION;

static int mock_wcsnicmp(const WCHAR *a, const WCHAR *b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        wint_t ca = towlower((wint_t)a[i]);
        wint_t cb = towlower((wint_t)b[i]);
        if (ca != cb) return (ca < cb) ? -1 : 1;
        if (ca == 0) return 0;
    }
    return 0;
}

static int mock_wcsicmp(const WCHAR *a, const WCHAR *b) {
    while (*a && *b) {
        wint_t ca = towlower((wint_t)*a++);
        wint_t cb = towlower((wint_t)*b++);
        if (ca != cb) return (ca < cb) ? -1 : 1;
    }
    wint_t ca = towlower((wint_t)*a);
    wint_t cb = towlower((wint_t)*b);
    return (ca < cb) ? -1 : (ca > cb ? 1 : 0);
}

#define _wcsnicmp mock_wcsnicmp
#define _wcsicmp  mock_wcsicmp

/* Mock state */
static BOOL g_create_file_fail = FALSE;
static BOOL g_read_changes_fail = FALSE;
static BOOL g_set_timer_fail = FALSE;
static BOOL g_overlapped_ok = TRUE;
static DWORD g_overlapped_bytes = 0;
static DWORD g_last_error = 0;
static int g_open_dir_calls = 0;
static int g_set_timer_calls = 0;
static UINT g_last_timer_ms = 0;
static int g_kill_timer_calls = 0;
static int g_dummy_dir_token = 1;
static int g_dummy_ev_token = 2;
static DWORD g_wait_ret = WAIT_OBJECT_0;
static int g_read_changes_calls = 0;

static void reset_watch_mock(void) {
    g_create_file_fail = FALSE;
    g_read_changes_fail = FALSE;
    g_set_timer_fail = FALSE;
    g_overlapped_ok = TRUE;
    g_overlapped_bytes = 0;
    g_last_error = 0;
    g_open_dir_calls = 0;
    g_set_timer_calls = 0;
    g_last_timer_ms = 0;
    g_kill_timer_calls = 0;
    g_wait_ret = WAIT_OBJECT_0;
    g_read_changes_calls = 0;
}

DWORD WINAPI GetLastError(void) { return g_last_error; }
BOOL WINAPI CloseHandle(HANDLE h) { (void)h; return TRUE; }
BOOL WINAPI ResetEvent(HANDLE h) { (void)h; return TRUE; }
HANDLE WINAPI CreateEventW(void *sa, BOOL manual, BOOL init, const WCHAR *name) {
    (void)sa; (void)manual; (void)init; (void)name;
    return (HANDLE)&g_dummy_ev_token;
}
HANDLE WINAPI CreateFileW(const WCHAR *path, DWORD access, DWORD share, void *sa,
                          DWORD disp, DWORD flags, HANDLE tmpl) {
    (void)path; (void)access; (void)share; (void)sa; (void)disp; (void)flags; (void)tmpl;
    g_open_dir_calls++;
    if (g_create_file_fail) {
        g_last_error = ERROR_ACCESS_DENIED;
        return INVALID_HANDLE_VALUE;
    }
    return (HANDLE)&g_dummy_dir_token;
}
BOOL WINAPI ReadDirectoryChangesW(HANDLE hdir, void *buf, DWORD len, BOOL subtree,
                                  DWORD filter, DWORD *ret, OVERLAPPED *ov, void *comp) {
    (void)hdir; (void)buf; (void)len; (void)subtree; (void)filter; (void)ret; (void)ov; (void)comp;
    g_read_changes_calls++;
    if (g_read_changes_fail) {
        g_last_error = ERROR_ACCESS_DENIED;
        return FALSE;
    }
    return TRUE;
}
BOOL WINAPI GetOverlappedResult(HANDLE hfile, OVERLAPPED *ov, DWORD *transferred, BOOL wait) {
    (void)hfile; (void)ov; (void)wait;
    if (transferred) *transferred = g_overlapped_bytes;
    return g_overlapped_ok;
}
BOOL WINAPI CancelIoEx(HANDLE hfile, OVERLAPPED *ov) { (void)hfile; (void)ov; return TRUE; }
BOOL WINAPI CancelIo(HANDLE hfile) { (void)hfile; return TRUE; }
DWORD WINAPI WaitForSingleObject(HANDLE h, DWORD ms) { (void)h; (void)ms; return g_wait_ret; }
UINT_PTR WINAPI SetTimer(HWND hwnd, UINT_PTR id, UINT elapse, TIMERPROC fn) {
    (void)hwnd; (void)id; (void)fn;
    g_set_timer_calls++;
    g_last_timer_ms = elapse;
    return g_set_timer_fail ? 0 : 1;
}
BOOL WINAPI KillTimer(HWND hwnd, UINT_PTR id) {
    (void)hwnd; (void)id;
    g_kill_timer_calls++;
    return TRUE;
}

#include "../src/conf_watch.c"

static void test_t2_01_bogus_filename_length_no_oob(void) {
    reset_watch_mock();
    assert(conf_watch_start(L"C:\\app", L"C:\\app\\aria2.conf"));

    /* 构造损坏的 FileNameLength（接近 UINT32_MAX）以验证减法边界检查不回绕。 */
    memset(s_sess->buf, 0, sizeof(s_sess->buf));
    FILE_NOTIFY_INFORMATION *fni = (FILE_NOTIFY_INFORMATION *)s_sess->buf;
    fni->NextEntryOffset = 0;
    fni->Action = 3;
    fni->FileNameLength = 0xFFFFFFF0U;
    assert(!buffer_mentions_target(s_sess, 64));

    conf_watch_stop();
}

static void test_t2_03_idle_timer_recovery_sets_degraded_poll(void) {
    reset_watch_mock();
    HWND fake_hwnd = (HWND)(uintptr_t)0x1234;
    g_create_file_fail = TRUE;
    g_set_timer_fail = TRUE; /* 模拟无内部定时器，等待 idle_timer 恢复。 */

    assert(!conf_watch_start(L"C:\\app", L"C:\\app\\aria2.conf"));
    assert(s_degraded);
    assert(s_timer_mode == WATCH_TIMER_NONE);

    /* 恢复成功：必须置位 degraded_poll_ready，让主循环补偿核对窗口期变更。 */
    g_create_file_fail = FALSE;
    conf_watch_on_idle_timer(fake_hwnd);
    assert(!s_degraded);
    assert(conf_watch_wait_handle() != NULL);
    assert(conf_watch_take_degraded_poll() == true);
    assert(conf_watch_take_degraded_poll() == false);

    conf_watch_stop();
}

static void test_t2_05_slash_and_target_switch(void) {
    reset_watch_mock();

    /* 前斜杠路径也应正确提取目标文件名。 */
    assert(conf_watch_start(L"C:/app", L"C:/app/aria2.conf"));
    assert(wcscmp(s_target_name, L"aria2.conf") == 0);
    int opens_before = g_open_dir_calls;

    /* 相同目标重复调用应走快路径不重开句柄。 */
    assert(conf_watch_start(L"C:/app", L"C:/app/aria2.conf"));
    assert(g_open_dir_calls == opens_before);

    /* 切换目标文件名时必须重建监听而非继续监听旧文件。 */
    assert(conf_watch_start(L"C:/app", L"C:/app/other.conf"));
    assert(g_open_dir_calls == opens_before + 1);
    assert(wcscmp(s_target_name, L"other.conf") == 0);

    conf_watch_stop();
}

static void test_w1_io_incomplete_keeps_pending(void) {
    reset_watch_mock();
    HWND fake_hwnd = (HWND)(uintptr_t)0x1234;
    assert(conf_watch_start(L"C:\\app", L"C:\\app\\aria2.conf"));
    assert(s_sess != NULL && s_sess->pending);

    g_overlapped_ok = FALSE;
    g_last_error = ERROR_IO_INCOMPLETE;
    conf_watch_on_signaled(fake_hwnd);

    /* IRP 仍在途：必须维持 pending=true、不降级、不挂定时器、等待句柄仍有效。 */
    assert(s_sess != NULL && s_sess->pending);
    assert(!s_degraded);
    assert(s_timer_mode == WATCH_TIMER_NONE);
    assert(conf_watch_wait_handle() != NULL);

    conf_watch_stop();
}

static void test_w1b_schedule_recheck(void) {
    HWND fake_hwnd = (HWND)(uintptr_t)0x1234;

    /* 1. 无有效窗口为空操作；健康监听态 -> 切至 ERROR_RETRY（重复调用不重置），到期返回 true 并恢复监听。 */
    reset_watch_mock();
    assert(conf_watch_start(L"C:\\app", L"C:\\app\\aria2.conf"));
    assert(conf_watch_wait_handle() != NULL);
    conf_watch_schedule_recheck(NULL);
    assert(s_timer_mode == WATCH_TIMER_NONE && g_set_timer_calls == 0);
    conf_watch_schedule_recheck(fake_hwnd);
    assert(s_timer_mode == WATCH_TIMER_ERROR_RETRY);
    assert(g_last_timer_ms == CONF_WATCH_ERROR_RETRY_MS);
    assert(conf_watch_wait_handle() == NULL);
    int retry_timers = g_set_timer_calls;
    conf_watch_schedule_recheck(fake_hwnd);
    assert(s_timer_mode == WATCH_TIMER_ERROR_RETRY && g_set_timer_calls == retry_timers);
    assert(conf_watch_on_debounce_timer(fake_hwnd) == true);
    assert(s_timer_mode == WATCH_TIMER_NONE);
    assert(!s_degraded);
    assert(conf_watch_wait_handle() != NULL);

    /* 2. 已有 WATCH_TIMER_DEBOUNCE 挂起 -> 不覆盖既有防抖模式与定时器。 */
    g_overlapped_ok = TRUE;
    g_overlapped_bytes = 0; /* 触发 WATCH_TIMER_DEBOUNCE */
    conf_watch_on_signaled(fake_hwnd);
    assert(s_timer_mode == WATCH_TIMER_DEBOUNCE);
    int timers_before = g_set_timer_calls;
    conf_watch_schedule_recheck(fake_hwnd);
    assert(s_timer_mode == WATCH_TIMER_DEBOUNCE);
    assert(g_set_timer_calls == timers_before);
    assert(conf_watch_on_debounce_timer(fake_hwnd) == true);

    /* 3. 降级模式 WATCH_TIMER_DEGRADED_POLL 下 -> 挂 ERROR_RETRY，到期返回 true；目录仍不可打开时退回 DEGRADED_POLL。 */
    g_create_file_fail = TRUE;
    conf_watch_handle_broken(fake_hwnd);
    assert(s_degraded);
    assert(s_timer_mode == WATCH_TIMER_DEGRADED_POLL);
    conf_watch_schedule_recheck(fake_hwnd);
    assert(s_timer_mode == WATCH_TIMER_ERROR_RETRY);
    assert(g_last_timer_ms == CONF_WATCH_ERROR_RETRY_MS);
    assert(conf_watch_on_debounce_timer(fake_hwnd) == true);
    assert(s_degraded);
    assert(s_timer_mode == WATCH_TIMER_DEGRADED_POLL);

    /* 4. conf_watch_stop 后调用 -> 严格空操作、不挂定时器。 */
    g_create_file_fail = FALSE;
    conf_watch_stop();
    int timers_after_stop = g_set_timer_calls;
    conf_watch_schedule_recheck(fake_hwnd);
    assert(s_timer_mode == WATCH_TIMER_NONE);
    assert(g_set_timer_calls == timers_after_stop);
    assert(conf_watch_wait_handle() == NULL);
}

int main(void) {
    test_t2_01_bogus_filename_length_no_oob();
    test_t2_03_idle_timer_recovery_sets_degraded_poll();
    test_t2_05_slash_and_target_switch();
    test_w1_io_incomplete_keeps_pending();
    test_w1b_schedule_recheck();
    /* Wave 2 (T2-05): on_signaled 过滤/溢出/ENUM_DIR、debounce 3 模式、stop 后防重启。 */
    {
        reset_watch_mock();
        HWND fake_hwnd = (HWND)(uintptr_t)0x1234;
        assert(conf_watch_start(L"C:\\app", L"C:\\app\\aria2.conf"));

        /* 1. 无关文件名 -> 不挂定时器，直接重新布防 */
        memset(s_sess->buf, 0, sizeof(s_sess->buf));
        FILE_NOTIFY_INFORMATION *fni = (FILE_NOTIFY_INFORMATION *)s_sess->buf;
        const WCHAR *other = L"aria2.log";
        fni->NextEntryOffset = 0;
        fni->Action = 3;
        fni->FileNameLength = (DWORD)(wcslen(other) * sizeof(WCHAR));
        memcpy(fni->FileName, other, fni->FileNameLength);
        g_overlapped_ok = TRUE;
        g_overlapped_bytes = (DWORD)(offsetof(FILE_NOTIFY_INFORMATION, FileName) + fni->FileNameLength);
        int reads_before = g_read_changes_calls;
        conf_watch_on_signaled(fake_hwnd);
        assert(g_set_timer_calls == 0);
        assert(g_read_changes_calls == reads_before + 1);
        assert(s_sess->pending);

        /* 2. 目标文件名匹配 -> 挂 DEBOUNCE 定时器，到期返回 true 并重新布防 */
        const WCHAR *target = L"ARIA2.CONF";
        fni->FileNameLength = (DWORD)(wcslen(target) * sizeof(WCHAR));
        memcpy(fni->FileName, target, fni->FileNameLength);
        g_overlapped_bytes = (DWORD)(offsetof(FILE_NOTIFY_INFORMATION, FileName) + fni->FileNameLength);
        conf_watch_on_signaled(fake_hwnd);
        assert(s_timer_mode == WATCH_TIMER_DEBOUNCE);
        assert(conf_watch_wait_handle() == NULL);
        assert(conf_watch_on_debounce_timer(fake_hwnd) == true);
        assert(s_timer_mode == WATCH_TIMER_NONE);
        assert(conf_watch_wait_handle() != NULL);

        /* 3. ERROR_NOTIFY_ENUM_DIR -> 挂 ERROR_RETRY 定时器，到期返回 true 并重新布防 */
        g_overlapped_ok = FALSE;
        g_last_error = ERROR_NOTIFY_ENUM_DIR;
        conf_watch_on_signaled(fake_hwnd);
        assert(s_timer_mode == WATCH_TIMER_ERROR_RETRY);
        assert(conf_watch_on_debounce_timer(fake_hwnd) == true);
        assert(!s_degraded && conf_watch_wait_handle() != NULL);

        /* 4. bytes == 0 缓冲溢出 -> 视为可能命中目标，挂 DEBOUNCE */
        g_overlapped_ok = TRUE;
        g_overlapped_bytes = 0;
        conf_watch_on_signaled(fake_hwnd);
        assert(s_timer_mode == WATCH_TIMER_DEBOUNCE);

        /* 5. handle_broken 保留欠账全量核对：DEBOUNCE 时断连先挂 ERROR_RETRY 兑现核对，失败后再转 DEGRADED_POLL */
        g_create_file_fail = TRUE;
        conf_watch_handle_broken(fake_hwnd);
        assert(s_degraded);
        assert(s_timer_mode == WATCH_TIMER_ERROR_RETRY);
        assert(conf_watch_on_debounce_timer(fake_hwnd) == true);
        assert(s_timer_mode == WATCH_TIMER_DEGRADED_POLL);

        /* 5b. 多条串联 FILE_NOTIFY_INFORMATION（首条无关、次条命中 aria2.conf）及越界 NextEntryOffset 安全终止 */
        g_create_file_fail = FALSE;
        g_overlapped_ok = TRUE;
        conf_watch_stop();
        s_final_stopped = false;
        assert(conf_watch_start(L"C:\\app", L"C:\\app\\aria2.conf"));
        {
            const WCHAR *other = L"other.tmp";
            const WCHAR *target = L"aria2.conf";
            BYTE *raw = (BYTE *)s_sess->buf;
            FILE_NOTIFY_INFORMATION *r1 = (FILE_NOTIFY_INFORMATION *)raw;
            DWORD align = (DWORD)_Alignof(FILE_NOTIFY_INFORMATION);
            DWORD r1_sz = (DWORD)(offsetof(FILE_NOTIFY_INFORMATION, FileName) + wcslen(other) * sizeof(WCHAR));
            r1_sz = (r1_sz + align - 1U) & ~(align - 1U);
            r1->NextEntryOffset = r1_sz;
            r1->Action = 3;
            r1->FileNameLength = (DWORD)(wcslen(other) * sizeof(WCHAR));
            memcpy(r1->FileName, other, r1->FileNameLength);

            FILE_NOTIFY_INFORMATION *r2 = (FILE_NOTIFY_INFORMATION *)(raw + r1_sz);
            r2->NextEntryOffset = 0;
            r2->Action = 3;
            r2->FileNameLength = (DWORD)(wcslen(target) * sizeof(WCHAR));
            memcpy(r2->FileName, target, r2->FileNameLength);

            g_overlapped_bytes = r1_sz + (DWORD)(offsetof(FILE_NOTIFY_INFORMATION, FileName) + r2->FileNameLength);
            conf_watch_on_signaled(fake_hwnd);
            assert(s_timer_mode == WATCH_TIMER_DEBOUNCE);
            assert(conf_watch_on_debounce_timer(fake_hwnd) == true);

            /* 畸形越界 NextEntryOffset 不得越界访问且不触发误报 */
            r1->NextEntryOffset = 0x7FFFFFFFU;
            g_overlapped_bytes = r1_sz;
            conf_watch_on_signaled(fake_hwnd);
            assert(s_timer_mode == WATCH_TIMER_NONE);
        }

        /* 6. conf_watch_stop 后 on_idle_timer / on_signaled / handle_broken 均不得重启 */
        g_create_file_fail = FALSE;
        conf_watch_stop();
        int opens_after_stop = g_open_dir_calls;
        conf_watch_on_idle_timer(fake_hwnd);
        conf_watch_on_signaled(fake_hwnd);
        conf_watch_handle_broken(fake_hwnd);
        assert(g_open_dir_calls == opens_after_stop);
        assert(conf_watch_wait_handle() == NULL);
    }
    printf("All Aria2Manager conf_watch tests PASSED.\n");
    return 0;
}
