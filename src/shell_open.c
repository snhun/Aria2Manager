#include "shell_open.h"
#include "conf_text.h"
#include "win_io.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static bool launch_detached_with_arg(const WCHAR *exe_path, const WCHAR *work_dir,
                                     const WCHAR *target_path, bool strip_trailing_slash) {
    if (!exe_path || !*exe_path || !target_path || !*target_path) return false;
    /* 拒绝以 '/' 或 '-' 开头的路径，避免被 explorer.exe/notepad.exe 解析为命令行开关。 */
    if (target_path[0] == L'/' || target_path[0] == L'-') return false;

    WCHAR clean_path[ARIA2_CONF_PATH_MAX];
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

    WCHAR cmdline[MAX_PATH + ARIA2_CONF_PATH_MAX + 40];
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

static bool launch_system_exe(bool use_sys_dir, const WCHAR *exe_name,
                              const WCHAR *path, bool strip_trailing_slash) {
    if (!path || !*path) return false;

    WCHAR base_dir[MAX_PATH];
    UINT n = use_sys_dir ? GetSystemDirectoryW(base_dir, MAX_PATH)
                         : GetWindowsDirectoryW(base_dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;

    WCHAR exe_path[MAX_PATH + 32];
    int n1 = _snwprintf(exe_path, sizeof(exe_path) / sizeof(WCHAR),
                        L"%ls%ls%ls", base_dir, win_path_sep(base_dir), exe_name);
    if (n1 < 0 || (size_t)n1 >= sizeof(exe_path) / sizeof(WCHAR)) return false;

    return launch_detached_with_arg(exe_path, base_dir, path, strip_trailing_slash);
}

bool shell_open_path(const WCHAR *path) {
    return launch_system_exe(false, L"explorer.exe", path, true);
}

bool shell_open_text_file(const WCHAR *path) {
    return launch_system_exe(true, L"notepad.exe", path, false);
}
