#include "shell_open.h"
#include "win_io.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

void shell_open_path(const WCHAR *path) {
    if (!path || !*path) return;

    WCHAR win_dir[MAX_PATH];
    UINT n = GetWindowsDirectoryW(win_dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;

    WCHAR explorer_exe[MAX_PATH + 16];
    const WCHAR *sep = win_path_sep(win_dir);
    int n1 = _snwprintf(explorer_exe, sizeof(explorer_exe) / sizeof(WCHAR), L"%ls%lsexplorer.exe", win_dir, sep);
    if (n1 < 0 || (size_t)n1 >= sizeof(explorer_exe) / sizeof(WCHAR)) return;

    WCHAR clean_path[1024];
    size_t plen = wcslen(path);
    if (plen >= sizeof(clean_path) / sizeof(WCHAR)) return;
    if (wcschr(path, L'"') != NULL) return; /* disallow quote injection into explorer.exe */
    memcpy(clean_path, path, (plen + 1) * sizeof(WCHAR));

    while (plen > 1 && clean_path[plen - 1] == L'\\') {
        if (plen == 3 && clean_path[1] == L':') {
            break;
        }
        clean_path[--plen] = L'\0';
    }

    /* Paths ending in '\' (e.g. drive roots like "D:\") must not be wrapped in
       quotes because \" escapes the closing quote in Windows argument parsing. */
    bool ends_with_slash = (clean_path[plen - 1] == L'\\');

    WCHAR cmdline[MAX_PATH + 1024 + 32];
    int n2;
    if (ends_with_slash) {
        n2 = _snwprintf(cmdline, sizeof(cmdline) / sizeof(WCHAR), L"\"%ls\" %ls", explorer_exe, clean_path);
    } else {
        n2 = _snwprintf(cmdline, sizeof(cmdline) / sizeof(WCHAR), L"\"%ls\" \"%ls\"", explorer_exe, clean_path);
    }
    if (n2 < 0 || (size_t)n2 >= sizeof(cmdline) / sizeof(WCHAR)) return;

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);

    /* Use win_dir as CWD so explorer.exe does not inherit and hold a lock on
       the portable app directory (e.g. when running from a removable drive). */
    if (CreateProcessW(explorer_exe, cmdline, NULL, NULL, FALSE,
                       NORMAL_PRIORITY_CLASS, NULL, win_dir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}
