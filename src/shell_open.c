#include "shell_open.h"
#include "win_io.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static bool launch_detached_with_arg(const WCHAR *exe_path, const WCHAR *work_dir,
                                     const WCHAR *target_path, bool strip_trailing_slash) {
    if (!exe_path || !*exe_path || !target_path || !*target_path) return false;

    WCHAR clean_path[1024];
    size_t plen = wcslen(target_path);
    if (plen >= sizeof(clean_path) / sizeof(WCHAR)) return false;
    if (wcschr(target_path, L'"') != NULL) return false; /* disallow quote injection */
    memcpy(clean_path, target_path, (plen + 1) * sizeof(WCHAR));

    if (strip_trailing_slash) {
        while (plen > 1 && clean_path[plen - 1] == L'\\') {
            if (plen == 3 && clean_path[1] == L':') {
                break;
            }
            clean_path[--plen] = L'\0';
        }
    }

    /* Paths ending in '\' (e.g. drive roots like "D:\") must not be wrapped in
       quotes because \" escapes the closing quote in Windows argument parsing.
       A text file path (strip_trailing_slash == false) can never end in '\'. */
    bool ends_with_slash = (plen > 0 && clean_path[plen - 1] == L'\\');
    if (ends_with_slash && !strip_trailing_slash) return false;

    WCHAR cmdline[MAX_PATH + 1024 + 32];
    int n2;
    if (ends_with_slash) {
        n2 = _snwprintf(cmdline, sizeof(cmdline) / sizeof(WCHAR), L"\"%ls\" %ls", exe_path, clean_path);
    } else {
        n2 = _snwprintf(cmdline, sizeof(cmdline) / sizeof(WCHAR), L"\"%ls\" \"%ls\"", exe_path, clean_path);
    }
    if (n2 < 0 || (size_t)n2 >= sizeof(cmdline) / sizeof(WCHAR)) return false;

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);

    /* Use a system directory as CWD so the launched process never inherits and
       holds a lock on the portable app directory (e.g. on a removable drive). */
    if (CreateProcessW(exe_path, cmdline, NULL, NULL, FALSE,
                       NORMAL_PRIORITY_CLASS, NULL, work_dir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    return false;
}

bool shell_open_path(const WCHAR *path) {
    if (!path || !*path) return false;

    WCHAR win_dir[MAX_PATH];
    UINT n = GetWindowsDirectoryW(win_dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;

    WCHAR explorer_exe[MAX_PATH + 16];
    int n1 = _snwprintf(explorer_exe, sizeof(explorer_exe) / sizeof(WCHAR),
                        L"%ls%lsexplorer.exe", win_dir, win_path_sep(win_dir));
    if (n1 < 0 || (size_t)n1 >= sizeof(explorer_exe) / sizeof(WCHAR)) return false;

    return launch_detached_with_arg(explorer_exe, win_dir, path, true);
}

bool shell_open_text_file(const WCHAR *path) {
    if (!path || !*path) return false;

    WCHAR sys_dir[MAX_PATH];
    UINT n = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;

    WCHAR notepad_exe[MAX_PATH + 16];
    int n1 = _snwprintf(notepad_exe, sizeof(notepad_exe) / sizeof(WCHAR),
                        L"%ls%lsnotepad.exe", sys_dir, win_path_sep(sys_dir));
    if (n1 < 0 || (size_t)n1 >= sizeof(notepad_exe) / sizeof(WCHAR)) return false;

    return launch_detached_with_arg(notepad_exe, sys_dir, path, false);
}
