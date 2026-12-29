#include "crash.h"
#include "sys_dll.h"
#include "win_io.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CRASH_DUMPS_TO_KEEP       2
/* Upper bound on deletions per start-up so a pathological folder cannot stall
   the process; normal runs delete zero or one. */
#define CRASH_PRUNE_MAX_DELETES   256
#define CRASH_NAME_PREFIX         L"crash-"
#define CRASH_NOTIFIED_MARK_FILE  L"notified.mark"

/* Old shape: "crash-YYYYMMDD-HHMMSS.dmp" (25 chars)
   New shape: "crash-YYYYMMDD-HHMMSS-mmm.dmp" (29 chars) */
#define CRASH_NAME_CHARS_OLD      25
#define CRASH_NAME_CHARS          29

/* MiniDumpNormal | MiniDumpWithThreadInfo: small, but keeps every thread's stack. */
#define CRASH_DUMP_TYPE           0x00001000

typedef struct LocalMinidumpExceptionInfo {
    DWORD               ThreadId;
    PEXCEPTION_POINTERS ExceptionPointers;
    BOOL                ClientPointers;
} LocalMinidumpExceptionInfo;

typedef BOOL (WINAPI *PFN_MiniDumpWriteDump)(HANDLE, DWORD, HANDLE, int, void *, void *, void *);

static WCHAR                 s_dir[MAX_PATH];
static WCHAR                 s_latest_recent_dump[CRASH_NAME_CHARS + 1];
static bool                  s_have_previous_dump = false;
static volatile LONG         s_filter_tid = 0;
static HMODULE               s_hdbg = NULL;
static PFN_MiniDumpWriteDump s_write_dump = NULL;

/* ------------------------------------------------------------------------- */
/* Path helpers - no CRT formatting on the crash path: the heap or the CRT may */
/* already be unusable when the filter runs.                                  */
/* ------------------------------------------------------------------------- */

static WCHAR *append_wide(WCHAR *p, const WCHAR *s) {
    while (*s) *p++ = *s++;
    return p;
}

static WCHAR *append_digits(WCHAR *p, unsigned value, int width) {
    for (int i = width - 1; i >= 0; --i) {
        p[i] = (WCHAR)(L'0' + (value % 10U));
        value /= 10U;
    }
    return p + width;
}

/*
 * True only for the exact shape build_dump_path() writes (or the legacy
 * 25-char second-resolution shape). Anything else is ignored so user copies
 * like "crash-before-fix.dmp" are never evicted or deleted.
 */
static bool is_own_dump_name(const WCHAR *name) {
    size_t len = wcslen(name);
    if (len != CRASH_NAME_CHARS && len != CRASH_NAME_CHARS_OLD) return false;
    if (wcsncmp(name, CRASH_NAME_PREFIX, 6) != 0) return false;

    for (size_t i = 6; i < 14; ++i) {        /* YYYYMMDD */
        if (name[i] < L'0' || name[i] > L'9') return false;
    }
    if (name[14] != L'-') return false;
    for (size_t i = 15; i < 21; ++i) {       /* HHMMSS */
        if (name[i] < L'0' || name[i] > L'9') return false;
    }
    if (len == CRASH_NAME_CHARS_OLD) {
        return wcscmp(name + 21, L".dmp") == 0;
    }
    if (name[21] != L'-') return false;
    for (size_t i = 22; i < 25; ++i) {       /* mmm */
        if (name[i] < L'0' || name[i] > L'9') return false;
    }
    return wcscmp(name + 25, L".dmp") == 0;
}

/* `cap` is checked up front, so the writes below can never run past the buffer. */
static void build_dump_path(WCHAR *out, size_t cap) {
    size_t dir_len = wcslen(s_dir);
    if (dir_len + 1 + CRASH_NAME_CHARS + 1 > cap) {
        if (cap != 0) out[0] = L'\0';
        return;
    }

    SYSTEMTIME st;
    GetLocalTime(&st);

    WCHAR *p = append_wide(out, s_dir);
    *p++ = L'\\';
    p = append_wide(p, CRASH_NAME_PREFIX);
    p = append_digits(p, st.wYear, 4);
    p = append_digits(p, st.wMonth, 2);
    p = append_digits(p, st.wDay, 2);
    *p++ = L'-';
    p = append_digits(p, st.wHour, 2);
    p = append_digits(p, st.wMinute, 2);
    p = append_digits(p, st.wSecond, 2);
    *p++ = L'-';
    p = append_digits(p, st.wMilliseconds, 3);
    p = append_wide(p, L".dmp");
    *p = L'\0';
}

static bool read_notified_mark(WCHAR *out_name, size_t cap) {
    if (!out_name || cap == 0 || s_dir[0] == L'\0') return false;
    out_name[0] = L'\0';

    WCHAR mark_path[MAX_PATH];
    int n = _snwprintf(mark_path, MAX_PATH, L"%ls\\%ls", s_dir, CRASH_NOTIFIED_MARK_FILE);
    if (n < 0 || n >= MAX_PATH) return false;
    mark_path[MAX_PATH - 1] = L'\0';

    HANDLE hf = CreateFileW(mark_path, GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return false;

    char buf[64];
    DWORD rb = 0;
    bool ok = win_read_file_exact(hf, buf, (DWORD)(sizeof(buf) - 1), &rb);
    CloseHandle(hf);
    if (!ok || rb == 0) return false;

    buf[rb] = '\0';
    while (rb > 0 && (buf[rb - 1] == '\r' || buf[rb - 1] == '\n' || buf[rb - 1] == ' ')) {
        buf[--rb] = '\0';
    }
    if (rb == 0) return false;

    int wlen = MultiByteToWideChar(CP_UTF8, 0, buf, -1, out_name, (int)cap);
    return wlen > 0;
}

static void prune_dumps(bool *out_have_recent) {
    WCHAR pattern[MAX_PATH];
    int npat = _snwprintf(pattern, MAX_PATH, L"%ls\\%ls*.dmp", s_dir, CRASH_NAME_PREFIX);
    if (npat < 0 || npat >= MAX_PATH) {
        return;
    }
    pattern[MAX_PATH - 1] = L'\0';

    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE) return;

    FILETIME now_ft;
    GetSystemTimeAsFileTime(&now_ft);
    ULARGE_INTEGER now;
    now.u.LowPart = now_ft.dwLowDateTime;
    now.u.HighPart = now_ft.dwHighDateTime;
    const ULONGLONG recent_window = 7ULL * 24ULL * 60ULL * 60ULL * 10000000ULL;
    const ULONGLONG future_skew   = 5ULL * 60ULL * 10000000ULL; /* 容忍 5 分钟 NTP 回拨 */

    struct {
        ULONGLONG mtime;
        WCHAR     name[CRASH_NAME_CHARS + 1];
    } keep[CRASH_DUMPS_TO_KEEP];
    int keep_count = 0;

    ULONGLONG newest_recent_mtime = 0;
    WCHAR newest_recent_name[CRASH_NAME_CHARS + 1];
    newest_recent_name[0] = L'\0';

    WCHAR (*victims)[CRASH_NAME_CHARS + 1] = NULL;
    int victim_count = 0;
    bool victim_oom = false;

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!is_own_dump_name(fd.cFileName)) continue;

        ULARGE_INTEGER written;
        written.u.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        written.u.HighPart = fd.ftLastWriteTime.dwHighDateTime;

        bool is_recent = false;
        if (now.QuadPart >= written.QuadPart) {
            is_recent = ((now.QuadPart - written.QuadPart) < recent_window);
        } else {
            is_recent = ((written.QuadPart - now.QuadPart) <= future_skew);
        }
        if (is_recent) {
            if (newest_recent_name[0] == L'\0' ||
                written.QuadPart > newest_recent_mtime ||
                (written.QuadPart == newest_recent_mtime &&
                 wcscmp(fd.cFileName, newest_recent_name) > 0)) {
                newest_recent_mtime = written.QuadPart;
                wcsncpy(newest_recent_name, fd.cFileName, CRASH_NAME_CHARS);
                newest_recent_name[CRASH_NAME_CHARS] = L'\0';
            }
        }

        if (victim_oom) continue;

        WCHAR evicted[CRASH_NAME_CHARS + 1];
        evicted[0] = L'\0';

        if (keep_count == CRASH_DUMPS_TO_KEEP) {
            const bool newer_than_last =
                (written.QuadPart > keep[CRASH_DUMPS_TO_KEEP - 1].mtime) ||
                (written.QuadPart == keep[CRASH_DUMPS_TO_KEEP - 1].mtime &&
                 wcscmp(fd.cFileName, keep[CRASH_DUMPS_TO_KEEP - 1].name) > 0);
            if (newer_than_last) {
                memcpy(evicted, keep[CRASH_DUMPS_TO_KEEP - 1].name, sizeof(evicted));
            }
        }

        int slot = keep_count;
        while (slot > 0 &&
               (written.QuadPart > keep[slot - 1].mtime ||
                (written.QuadPart == keep[slot - 1].mtime &&
                 wcscmp(fd.cFileName, keep[slot - 1].name) > 0))) {
            if (slot < CRASH_DUMPS_TO_KEEP) {
                keep[slot] = keep[slot - 1];
            }
            slot--;
        }

        if (slot < CRASH_DUMPS_TO_KEEP) {
            keep[slot].mtime = written.QuadPart;
            wcsncpy(keep[slot].name, fd.cFileName, CRASH_NAME_CHARS);
            keep[slot].name[CRASH_NAME_CHARS] = L'\0';
            if (keep_count < CRASH_DUMPS_TO_KEEP) keep_count++;
        } else {
            wcsncpy(evicted, fd.cFileName, CRASH_NAME_CHARS);
            evicted[CRASH_NAME_CHARS] = L'\0';
        }

        if (evicted[0] != L'\0' && victim_count < CRASH_PRUNE_MAX_DELETES) {
            if (!victims) {
                victims = (WCHAR (*)[CRASH_NAME_CHARS + 1])malloc(
                    sizeof(WCHAR[CRASH_NAME_CHARS + 1]) * CRASH_PRUNE_MAX_DELETES);
                if (!victims) {
                    victim_oom = true;
                    continue;
                }
            }
            memcpy(victims[victim_count], evicted, sizeof(evicted));
            victim_count++;
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);

    if (newest_recent_name[0] != L'\0') {
        WCHAR last_notified[CRASH_NAME_CHARS + 1];
        bool already_notified = read_notified_mark(last_notified, CRASH_NAME_CHARS + 1) &&
                                wcscmp(last_notified, newest_recent_name) == 0;
        if (!already_notified) {
            wcsncpy(s_latest_recent_dump, newest_recent_name, CRASH_NAME_CHARS);
            s_latest_recent_dump[CRASH_NAME_CHARS] = L'\0';
            if (out_have_recent) {
                *out_have_recent = true;
            }
        }
    }

    if (victims) {
        for (int i = 0; i < victim_count; ++i) {
            WCHAR full[MAX_PATH];
            int nfull = _snwprintf(full, MAX_PATH, L"%ls\\%ls", s_dir, victims[i]);
            if (nfull < 0 || nfull >= MAX_PATH) {
                continue;
            }
            full[MAX_PATH - 1] = L'\0';
            DeleteFileW(full);
        }
    }
    free(victims);
}

/* ------------------------------------------------------------------------- */
/* Dump writer - zero LoadLibrary / Loader Lock on the crash path             */
/* ------------------------------------------------------------------------- */

static void write_minidump(const WCHAR *path, EXCEPTION_POINTERS *ep) {
    PFN_MiniDumpWriteDump write_dump = s_write_dump;
    if (!write_dump) return;

    CreateDirectoryW(s_dir, NULL);

    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE) {
        LocalMinidumpExceptionInfo info;
        info.ThreadId = GetCurrentThreadId();
        info.ExceptionPointers = ep;
        info.ClientPointers = FALSE;
        BOOL ok = write_dump(GetCurrentProcess(), GetCurrentProcessId(), file, CRASH_DUMP_TYPE,
                             ep ? &info : NULL, NULL, NULL);
        CloseHandle(file);
        if (!ok) {
            DeleteFileW(path);
        }
    }
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep) {
    LONG tid = (LONG)GetCurrentThreadId();
    if (tid == 0) tid = 1;
    LONG owner = InterlockedCompareExchange(&s_filter_tid, tid, 0);
    if (owner != 0) {
        if (owner != tid) {
            /* 另一线程正在落盘 minidump：短暂等待避免进程提前终止导致转储文件截断损坏。 */
            Sleep(5000);
        }
        return EXCEPTION_EXECUTE_HANDLER;
    }

    WCHAR path[MAX_PATH];
    build_dump_path(path, MAX_PATH);
    if (path[0] != L'\0') {
        write_minidump(path, ep);
    }

    /* 进程即将终止，不复位 s_filter_tid，防止并发线程重复写盘覆盖。 */
    return EXCEPTION_EXECUTE_HANDLER;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                 */
/* ------------------------------------------------------------------------- */

static bool set_dir_from(const WCHAR *base, const WCHAR *suffix) {
    int n = _snwprintf(s_dir, MAX_PATH, L"%ls%ls", base, suffix);
    if (n < 0 || (size_t)n + 1 + CRASH_NAME_CHARS + 1 > MAX_PATH) {
        s_dir[0] = L'\0';
        return false;
    }
    s_dir[MAX_PATH - 1] = L'\0';
    return true;
}

void crash_handler_install(const WCHAR *app_dir) {
    s_dir[0] = L'\0';
    s_latest_recent_dump[0] = L'\0';
    s_have_previous_dump = false;
    if (!app_dir || !*app_dir) return;

    const WCHAR *suffix = (win_path_sep(app_dir)[0] == L'\0') ? L"crashdumps" : L"\\crashdumps";
    if (!set_dir_from(app_dir, suffix)) return;

    /* 启动阶段预加载 dbghelp.dll 并保留句柄，避免在崩溃过滤器内触发 Loader Lock 死锁。 */
    if (!s_hdbg) {
        HMODULE hdbg = aria2_load_system_dll(L"dbghelp.dll");
        if (hdbg) {
            PFN_MiniDumpWriteDump fn =
                (PFN_MiniDumpWriteDump)(ULONG_PTR)GetProcAddress(hdbg, "MiniDumpWriteDump");
            if (fn) {
                s_hdbg = hdbg;
                s_write_dump = fn;
            } else {
                FreeLibrary(hdbg);
            }
        }
    }

    /* 预留 64 KB 异常处理栈空间，确保栈溢出崩溃时仍能顺利落盘 minidump。 */
    ULONG stack_guarantee = 65536UL;
    (void)SetThreadStackGuarantee(&stack_guarantee);

    prune_dumps(&s_have_previous_dump);
    SetUnhandledExceptionFilter(crash_filter);
}

bool crash_handler_has_previous_dump(void) {
    return s_have_previous_dump;
}

void crash_handler_mark_notified(void) {
    if (s_dir[0] == L'\0' || s_latest_recent_dump[0] == L'\0') return;

    WCHAR mark_path[MAX_PATH];
    int n = _snwprintf(mark_path, MAX_PATH, L"%ls\\%ls", s_dir, CRASH_NOTIFIED_MARK_FILE);
    if (n < 0 || n >= MAX_PATH) return;
    mark_path[MAX_PATH - 1] = L'\0';

    /* 临时名带 PID，避免多实例/残留临时文件冲突；先写同目录临时文件再原子替换。 */
    WCHAR tmp_path[MAX_PATH];
    int nt = _snwprintf(tmp_path, MAX_PATH, L"%ls\\%ls.%lu.tmp",
                        s_dir, CRASH_NOTIFIED_MARK_FILE,
                        (unsigned long)GetCurrentProcessId());
    if (nt < 0 || nt >= MAX_PATH) return;
    tmp_path[MAX_PATH - 1] = L'\0';

    char utf8[64];
    int ulen = WideCharToMultiByte(CP_UTF8, 0, s_latest_recent_dump, -1, utf8, (int)sizeof(utf8), NULL, NULL);
    if (ulen <= 1) return;

    HANDLE hf = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return;

    bool written = win_write_file_exact(hf, utf8, (DWORD)(ulen - 1)) &&
                   (FlushFileBuffers(hf) != FALSE);
    CloseHandle(hf);
    if (!written) {
        DeleteFileW(tmp_path);
        return;
    }

    if (!MoveFileExW(tmp_path, mark_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp_path);
        return;
    }
    s_have_previous_dump = false;
}

void crash_handler_get_dir(WCHAR *out, size_t cap) {
    if (!out || cap == 0) return;
    wcsncpy(out, s_dir, cap - 1);
    out[cap - 1] = L'\0';
}
