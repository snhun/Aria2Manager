#include "crash.h"

#include <stdio.h>
#include <string.h>

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

#define CRASH_DUMPS_TO_KEEP 3
#define CRASH_NAME_PREFIX   L"crash-"

/* MiniDumpNormal | MiniDumpWithThreadInfo: small, but keeps every thread's stack. */
#define CRASH_DUMP_TYPE     0x00001000

typedef struct LocalMinidumpExceptionInfo {
    DWORD               ThreadId;
    PEXCEPTION_POINTERS ExceptionPointers;
    BOOL                ClientPointers;
} LocalMinidumpExceptionInfo;

static WCHAR  s_dir[MAX_PATH];
static bool   s_have_previous_dump = false;
static volatile LONG s_in_filter = 0;

/* ------------------------------------------------------------------------- */
/* Path helpers - deliberately free of CRT formatting: this runs on a crashing */
/* process, where the heap or the CRT may already be unusable.                */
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

static void build_dump_path(WCHAR *out, size_t cap) {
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
    p = append_wide(p, L".dmp");
    *p = L'\0';

    if ((size_t)(p - out) >= cap) {
        out[cap - 1] = L'\0';
    }
}

static void make_dir(const WCHAR *path) {
    WCHAR tmp[MAX_PATH];
    size_t len = wcslen(path);
    if (len == 0 || len >= MAX_PATH) return;
    memcpy(tmp, path, (len + 1) * sizeof(WCHAR));

    for (WCHAR *p = tmp + 3; *p; ++p) {
        if (*p == L'\\') {
            *p = L'\0';
            CreateDirectoryW(tmp, NULL);
            *p = L'\\';
        }
    }
    CreateDirectoryW(tmp, NULL);
}

/* Keep the dump folder bounded: delete the oldest files (names sort by time). */
static void prune_dumps(void) {
    for (int guard = 0; guard < 64; ++guard) {
        WIN32_FIND_DATAW fd;
        WCHAR pattern[MAX_PATH];
        WCHAR oldest[MAX_PATH];
        bool have_oldest = false;
        int count = 0;

        if ((size_t)_snwprintf(pattern, MAX_PATH, L"%ls\\%ls*.dmp", s_dir, CRASH_NAME_PREFIX) >= MAX_PATH) {
            return;
        }
        pattern[MAX_PATH - 1] = L'\0';

        HANDLE find = FindFirstFileW(pattern, &fd);
        if (find == INVALID_HANDLE_VALUE) return;

        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            ++count;
            if (!have_oldest || _wcsicmp(fd.cFileName, oldest) < 0) {
                wcsncpy(oldest, fd.cFileName, MAX_PATH - 1);
                oldest[MAX_PATH - 1] = L'\0';
                have_oldest = true;
            }
        } while (FindNextFileW(find, &fd));
        FindClose(find);

        if (count <= CRASH_DUMPS_TO_KEEP || !have_oldest) return;

        WCHAR victim[MAX_PATH];
        if ((size_t)_snwprintf(victim, MAX_PATH, L"%ls\\%ls", s_dir, oldest) >= MAX_PATH) return;
        victim[MAX_PATH - 1] = L'\0';
        DeleteFileW(victim);
    }
}

/* ------------------------------------------------------------------------- */
/* Dump writer                                                                */
/* ------------------------------------------------------------------------- */

static void write_minidump(const WCHAR *path, EXCEPTION_POINTERS *ep) {
    HMODULE hdbg = LoadLibraryExW(L"dbghelp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hdbg) hdbg = LoadLibraryW(L"dbghelp.dll");
    if (!hdbg) return;

    typedef BOOL (WINAPI *PFN_MiniDumpWriteDump)(HANDLE, DWORD, HANDLE, int, void *, void *, void *);
    PFN_MiniDumpWriteDump write_dump =
        (PFN_MiniDumpWriteDump)(ULONG_PTR)GetProcAddress(hdbg, "MiniDumpWriteDump");
    if (!write_dump) {
        FreeLibrary(hdbg);
        return;
    }

    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE) {
        LocalMinidumpExceptionInfo info;
        info.ThreadId = GetCurrentThreadId();
        info.ExceptionPointers = ep;
        info.ClientPointers = FALSE;
        write_dump(GetCurrentProcess(), GetCurrentProcessId(), file, CRASH_DUMP_TYPE,
                   ep ? &info : NULL, NULL, NULL);
        CloseHandle(file);
    }

    FreeLibrary(hdbg);
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep) {
    /* A fault inside the handler itself must not recurse. */
    if (InterlockedExchange(&s_in_filter, 1) != 0) {
        return EXCEPTION_EXECUTE_HANDLER;
    }

    WCHAR path[MAX_PATH] = {0};
    build_dump_path(path, MAX_PATH);
    write_minidump(path, ep);
    prune_dumps();

    InterlockedExchange(&s_in_filter, 0);
    return EXCEPTION_EXECUTE_HANDLER;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                 */
/* ------------------------------------------------------------------------- */

void crash_handler_install(const WCHAR *fallback_dir) {
    s_dir[0] = L'\0';

    WCHAR base[MAX_PATH];
    DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        if ((size_t)_snwprintf(s_dir, MAX_PATH, L"%ls\\Aria2Manager", base) >= MAX_PATH) {
            s_dir[0] = L'\0';
        }
    }
    if (s_dir[0] == L'\0') {
        if (fallback_dir && *fallback_dir) {
            if ((size_t)_snwprintf(s_dir, MAX_PATH, L"%ls\\crashdumps", fallback_dir) >= MAX_PATH) {
                s_dir[0] = L'\0';
            }
        }
    }
    s_dir[MAX_PATH - 1] = L'\0';
    if (s_dir[0] == L'\0') return;

    make_dir(s_dir);

    WIN32_FIND_DATAW fd;
    WCHAR pattern[MAX_PATH];
    if ((size_t)_snwprintf(pattern, MAX_PATH, L"%ls\\%ls*.dmp", s_dir, CRASH_NAME_PREFIX) < MAX_PATH) {
        pattern[MAX_PATH - 1] = L'\0';
        HANDLE find = FindFirstFileW(pattern, &fd);
        if (find != INVALID_HANDLE_VALUE) {
            FILETIME now_ft;
            GetSystemTimeAsFileTime(&now_ft);
            ULARGE_INTEGER now;
            now.LowPart = now_ft.dwLowDateTime;
            now.HighPart = now_ft.dwHighDateTime;
            const ULONGLONG recent_window = 7ULL * 24ULL * 60ULL * 60ULL * 10000000ULL;

            do {
                ULARGE_INTEGER written;
                written.LowPart = fd.ftLastWriteTime.dwLowDateTime;
                written.HighPart = fd.ftLastWriteTime.dwHighDateTime;
                /* Only nag about dumps that are still worth investigating. */
                if (now.QuadPart > written.QuadPart &&
                    (now.QuadPart - written.QuadPart) < recent_window) {
                    s_have_previous_dump = true;
                }
            } while (FindNextFileW(find, &fd));
            FindClose(find);
        }
    }

    prune_dumps();
    SetUnhandledExceptionFilter(crash_filter);
}

bool crash_handler_has_previous_dump(void) {
    return s_have_previous_dump;
}

void crash_handler_get_dir(WCHAR *out, size_t cap) {
    if (!out || cap == 0) return;
    wcsncpy(out, s_dir, cap - 1);
    out[cap - 1] = L'\0';
}
