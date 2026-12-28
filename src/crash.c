#include "crash.h"
#include "sys_dll.h"
#include "win_io.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CRASH_DUMPS_TO_KEEP 2
/* Upper bound on deletions per start-up so a pathological folder cannot stall
   the process; normal runs delete zero or one. */
#define CRASH_PRUNE_MAX_DELETES 256
#define CRASH_NAME_PREFIX   L"crash-"

/* "crash-YYYYMMDD-HHMMSS.dmp" */
#define CRASH_NAME_CHARS    25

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
 * True only for the exact shape build_dump_path() writes.
 *
 * The prune below keeps the newest dumps by plain string ordering, which is
 * only valid for names this program produced. A dump copied aside for a bug
 * report ("crash-before-fix.dmp") sorts *above* every "crash-2026..." name, so
 * it would sit in a keeper slot forever and evict a genuine dump on every
 * start. Anything that is not exactly ours is therefore neither kept nor
 * deleted.
 */
static bool is_own_dump_name(const WCHAR *name) {
    if (wcslen(name) != CRASH_NAME_CHARS) return false;
    if (wcsncmp(name, CRASH_NAME_PREFIX, 6) != 0) return false;

    for (size_t i = 6; i < 14; ++i) {        /* YYYYMMDD */
        if (name[i] < L'0' || name[i] > L'9') return false;
    }
    if (name[14] != L'-') return false;
    for (size_t i = 15; i < 21; ++i) {       /* HHMMSS */
        if (name[i] < L'0' || name[i] > L'9') return false;
    }
    return wcscmp(name + 21, L".dmp") == 0;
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
    p = append_wide(p, L".dmp");
    *p = L'\0';
}

/*
 * Keep the dump folder bounded: delete the oldest files (names sort by time).
 *
 * This used to rescan the whole directory once per deleted file and stop after
 * 64 deletions, so a folder holding more than CRASH_DUMPS_TO_KEEP + 64 dumps was
 * never fully pruned, and the work was O(deletions x entries). One pass that
 * collects the names, then a bounded number of deletes, is both complete and
 * linear. Runs at start-up only, never on the crash path.
 */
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

    /*
     * The "was there a recent crash?" answer is collected in this same pass
     * instead of a separate scan of the same directory: start-up used to walk
     * the dump folder twice, back to back.
     */
    FILETIME now_ft;
    GetSystemTimeAsFileTime(&now_ft);
    ULARGE_INTEGER now;
    now.u.LowPart = now_ft.dwLowDateTime;
    now.u.HighPart = now_ft.dwHighDateTime;
    const ULONGLONG recent_window = 7ULL * 24ULL * 60ULL * 60ULL * 10000000ULL;

    /*
     * Order primarily by UTC ftLastWriteTime (immune to DST fall-back and
     * timezone changes that affect local-time filenames), breaking ties by
     * filename. Every entry accepted by is_own_dump_name() is exactly
     * CRASH_NAME_CHARS wide, so we store fixed 26-WCHAR slots instead of
     * MAX_PATH (10x smaller on both stack and heap).
     */
    struct {
        ULONGLONG mtime;
        WCHAR     name[CRASH_NAME_CHARS + 1];
    } keep[CRASH_DUMPS_TO_KEEP];
    int keep_count = 0;

    /*
     * Allocated on the first victim, not up front: a healthy install has nothing
     * to prune, so healthy runs do zero heap allocations here.
     */
    WCHAR (*victims)[CRASH_NAME_CHARS + 1] = NULL;
    int victim_count = 0;
    bool victim_oom = false;

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!is_own_dump_name(fd.cFileName)) continue;

        ULARGE_INTEGER written;
        written.u.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        written.u.HighPart = fd.ftLastWriteTime.dwHighDateTime;

        if (out_have_recent && !*out_have_recent) {
            /* Only nag about dumps that are still worth investigating. */
            if (now.QuadPart >= written.QuadPart &&
                (now.QuadPart - written.QuadPart) < recent_window) {
                *out_have_recent = true;
            }
        }

        if (victim_oom) continue;

        /*
         * Decide what this file displaces *before* shifting the keeper list:
         * once the insertion loop has moved entries down, keep[KEEP-1] no longer
         * holds the dump that is falling off the end, so reading it afterwards
         * deleted the second-newest dump and left the oldest one in place
         * forever. A file that belongs in the list always evicts the current
         * last entry; a file older than everything kept is itself the victim.
         */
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
            memcpy(keep[slot].name, fd.cFileName, sizeof(keep[slot].name));
            if (keep_count < CRASH_DUMPS_TO_KEEP) keep_count++;
        } else {
            /* Older than every keeper: it is the one to delete. */
            memcpy(evicted, fd.cFileName, sizeof(evicted));
        }

        if (evicted[0] != L'\0' && victim_count < CRASH_PRUNE_MAX_DELETES) {
            if (!victims) {
                victims = (WCHAR (*)[CRASH_NAME_CHARS + 1])malloc(
                    sizeof(WCHAR[CRASH_NAME_CHARS + 1]) * CRASH_PRUNE_MAX_DELETES);
                if (!victims) {
                    /* Cannot queue deletions: keep scanning for recent flag only. */
                    victim_oom = true;
                    continue;
                }
            }
            memcpy(victims[victim_count], evicted, sizeof(evicted));
            victim_count++;
        }
        /* Beyond the bound the surplus simply stays until the next start. */
    } while (FindNextFileW(find, &fd));
    FindClose(find);

    /*
     * Collect the surplus in the same scan that found the keepers, then delete
     * it after the find handle is closed. Deleting during enumeration makes
     * FindNextFile's results undefined, and rescanning once per victim would
     * make this O(deletions x entries) - noticeable on a folder that has
     * accumulated hundreds of dumps. The list is bounded so a pathological
     * folder cannot drive the memory use either.
     */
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
/* Dump writer                                                                */
/* ------------------------------------------------------------------------- */

static void write_minidump(const WCHAR *path, EXCEPTION_POINTERS *ep) {
    HMODULE hdbg = aria2_load_system_dll(L"dbghelp.dll");
    if (!hdbg) return;

    typedef BOOL (WINAPI *PFN_MiniDumpWriteDump)(HANDLE, DWORD, HANDLE, int, void *, void *, void *);
    PFN_MiniDumpWriteDump write_dump =
        (PFN_MiniDumpWriteDump)(ULONG_PTR)GetProcAddress(hdbg, "MiniDumpWriteDump");
    if (!write_dump) {
        FreeLibrary(hdbg);
        return;
    }

    /* The folder is created here, not at start-up: a portable program should not
       leave an empty directory behind on every run. The parent (the app folder)
       always exists, so a single call is enough. */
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
            /* Do not leave an empty/corrupt dump to trigger a bogus alert on next launch. */
            DeleteFileW(path);
        }
    }

    FreeLibrary(hdbg);
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep) {
    /* A fault inside the handler itself must not recurse. */
    if (InterlockedExchange(&s_in_filter, 1) != 0) {
        return EXCEPTION_EXECUTE_HANDLER;
    }

    WCHAR path[MAX_PATH];
    build_dump_path(path, MAX_PATH);
    if (path[0] != L'\0') {
        write_minidump(path, ep);
    }
    /* Deliberately no directory scan here: the folder is pruned at start-up. */

    InterlockedExchange(&s_in_filter, 0);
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
    s_have_previous_dump = false;
    if (!app_dir || !*app_dir) return;

    /* Portable layout: dumps stay inside the program folder, nothing in %APPDATA%.
       At a drive root the folder already ends with a separator (E:\ ), and
       appending another one produced a doubled separator in the dump path that
       also showed up verbatim in the start-up balloon. */
    const WCHAR *suffix = (win_path_sep(app_dir)[0] == L'\0') ? L"crashdumps" : L"\\crashdumps";
    if (!set_dir_from(app_dir, suffix)) return;

    /*
     * One directory walk answers both questions: whether a recent dump should
     * be surfaced on start-up, and which old dumps to delete. These used to be
     * two back-to-back scans of the same folder.
     */
    prune_dumps(&s_have_previous_dump);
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
