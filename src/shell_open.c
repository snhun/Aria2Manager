#include "shell_open.h"

#include <stdio.h>
#include <string.h>

#define LEGACY_SCHEME_KEY   L"Software\\Classes\\aria2"
#define LEGACY_COMMAND_KEY  L"Software\\Classes\\aria2\\shell\\open\\command"

void shell_open_path(const WCHAR *path) {
    if (!path || !*path) return;

    WCHAR win_dir[MAX_PATH];
    UINT n = GetWindowsDirectoryW(win_dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;

    WCHAR explorer_exe[MAX_PATH + 16];
    int n1 = _snwprintf(explorer_exe, sizeof(explorer_exe) / sizeof(WCHAR), L"%ls\\explorer.exe", win_dir);
    if (n1 < 0 || (size_t)n1 >= sizeof(explorer_exe) / sizeof(WCHAR)) return;

    WCHAR clean_path[1024];
    wcsncpy(clean_path, path, (sizeof(clean_path) / sizeof(WCHAR)) - 1);
    clean_path[(sizeof(clean_path) / sizeof(WCHAR)) - 1] = L'\0';

    size_t plen = wcslen(clean_path);
    while (plen > 3 && clean_path[plen - 1] == L'\\') {
        clean_path[--plen] = L'\0';
    }

    /* Drive roots like "D:\" must not be quoted as "\"D:\"" because \" escapes the closing quote */
    bool is_drive_root = (plen == 3 && clean_path[1] == L':' && clean_path[2] == L'\\');

    WCHAR cmdline[MAX_PATH + 1024 + 32];
    int n2;
    if (is_drive_root) {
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

    if (CreateProcessW(explorer_exe, cmdline, NULL, NULL, FALSE,
                       NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

bool shell_open_remove_legacy_scheme(void) {
    WCHAR exe_path[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exe_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;

    WCHAR expected[MAX_PATH + 32];
    int n = _snwprintf(expected, sizeof(expected) / sizeof(WCHAR), L"\"%ls\" \"%%1\"", exe_path);
    if (n < 0 || (size_t)n >= sizeof(expected) / sizeof(WCHAR)) return false;
    expected[(sizeof(expected) / sizeof(WCHAR)) - 1] = L'\0';

    WCHAR actual[MAX_PATH + 64] = {0};
    DWORD cb = sizeof(actual);
    if (RegGetValueW(HKEY_CURRENT_USER, LEGACY_COMMAND_KEY, NULL, RRF_RT_REG_SZ,
                     NULL, actual, &cb) != ERROR_SUCCESS) {
        return false;
    }
    if (_wcsicmp(actual, expected) != 0) {
        return false; /* registered to some other tool - leave it alone */
    }

    LSTATUS st = RegDeleteTreeW(HKEY_CURRENT_USER, LEGACY_SCHEME_KEY);
    return st == ERROR_SUCCESS;
}
