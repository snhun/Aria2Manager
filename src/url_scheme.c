#include "url_scheme.h"
#include "url_parse.h"

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>

#define ARIA2_REG_ROOT_KEY  L"Software\\Classes\\aria2"
#define ARIA2_REG_CMD_KEY   L"Software\\Classes\\aria2\\shell\\open\\command"

static bool format_scheme_command(WCHAR *out_buf, size_t out_cap) {
    WCHAR exe_path[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exe_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return false;
    }
    int n = _snwprintf(out_buf, out_cap, L"\"%ls\" \"%%1\"", exe_path);
    if (n < 0 || (size_t)n >= out_cap) {
        return false;
    }
    out_buf[out_cap - 1] = L'\0';
    return true;
}

void url_scheme_open_path(const WCHAR *path) {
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

bool url_scheme_register(void) {
    WCHAR cmd[MAX_PATH + 32];
    if (!format_scheme_command(cmd, sizeof(cmd) / sizeof(WCHAR))) {
        return false;
    }

    HKEY hkey = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, ARIA2_REG_ROOT_KEY, 0, NULL,
                        REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hkey, NULL) != ERROR_SUCCESS) {
        return false;
    }

    const WCHAR *desc = L"URL:Aria2 Manager Protocol";
    LSTATUS st1 = RegSetValueExW(hkey, NULL, 0, REG_SZ, (const BYTE *)desc,
                                 (DWORD)((wcslen(desc) + 1) * sizeof(WCHAR)));
    LSTATUS st2 = RegSetValueExW(hkey, L"URL Protocol", 0, REG_SZ, (const BYTE *)L"", sizeof(WCHAR));
    RegCloseKey(hkey);
    if (st1 != ERROR_SUCCESS || st2 != ERROR_SUCCESS) {
        return false;
    }

    if (RegCreateKeyExW(HKEY_CURRENT_USER, ARIA2_REG_CMD_KEY, 0, NULL,
                        REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hkey, NULL) != ERROR_SUCCESS) {
        return false;
    }
    LSTATUS st3 = RegSetValueExW(hkey, NULL, 0, REG_SZ, (const BYTE *)cmd,
                                 (DWORD)((wcslen(cmd) + 1) * sizeof(WCHAR)));
    RegCloseKey(hkey);
    if (st3 == ERROR_SUCCESS) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);
        return true;
    }
    return false;
}

bool url_scheme_unregister(void) {
    LSTATUS st = RegDeleteTreeW(HKEY_CURRENT_USER, ARIA2_REG_ROOT_KEY);
    if (st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);
        return true;
    }
    return false;
}

bool url_scheme_is_registered(void) {
    WCHAR expected[MAX_PATH + 32];
    if (!format_scheme_command(expected, sizeof(expected) / sizeof(WCHAR))) {
        return false;
    }

    WCHAR actual[MAX_PATH + 64] = {0};
    DWORD cb = sizeof(actual);
    if (RegGetValueW(HKEY_CURRENT_USER, ARIA2_REG_CMD_KEY, NULL, RRF_RT_REG_SZ, NULL, actual, &cb) != ERROR_SUCCESS) {
        return false;
    }
    return _wcsicmp(actual, expected) == 0;
}

static void reveal_in_explorer(const WCHAR *target_w) {
    if (!target_w || !*target_w) return;

    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(target_w);
    if (pidl) {
        SHOpenFolderAndSelectItems(pidl, 0, NULL, 0);
        ILFree(pidl);
    } else {
        WCHAR parent[4096];
        wcsncpy(parent, target_w, (sizeof(parent) / sizeof(WCHAR)) - 1);
        parent[(sizeof(parent) / sizeof(WCHAR)) - 1] = L'\0';

        DWORD attr = GetFileAttributesW(parent);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            ShellExecuteW(NULL, L"open", parent, NULL, NULL, SW_SHOWNORMAL);
        } else {
            WCHAR *slash = wcsrchr(parent, L'\\');
            if (slash) {
                if (slash == parent + 2 && parent[1] == L':') {
                    slash[1] = L'\0';
                } else {
                    *slash = L'\0';
                }
                DWORD pattr = GetFileAttributesW(parent);
                if (pattr != INVALID_FILE_ATTRIBUTES && (pattr & FILE_ATTRIBUTE_DIRECTORY)) {
                    ShellExecuteW(NULL, L"open", parent, NULL, NULL, SW_SHOWNORMAL);
                }
            }
        }
    }
}

bool url_scheme_handle_cmdline(const WCHAR *url_w, bool *out_is_start) {
    if (out_is_start) *out_is_start = false;
    if (!url_w || !*url_w) return false;

    char url_utf8[4096];
    int utf8_len = WideCharToMultiByte(CP_UTF8, 0, url_w, -1, url_utf8, sizeof(url_utf8), NULL, NULL);
    if (utf8_len <= 0) return false;

    Aria2UrlCommand cmd;
    if (!aria2_parse_url_utf8(url_utf8, &cmd)) {
        return false;
    }

    if (cmd.action == ARIA2_ACTION_START) {
        if (out_is_start) *out_is_start = true;
        return false;
    }

    WCHAR target_w[4096];
    if (MultiByteToWideChar(CP_UTF8, 0, cmd.target_utf8, -1, target_w, sizeof(target_w) / sizeof(WCHAR)) <= 0) {
        return true;
    }

    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool com_inited = SUCCEEDED(hr);

    if (cmd.action == ARIA2_ACTION_BROWSE) {
        reveal_in_explorer(target_w);
    } else if (cmd.action == ARIA2_ACTION_OPEN) {
        if (GetFileAttributesW(target_w) != INVALID_FILE_ATTRIBUTES) {
            ShellExecuteW(NULL, L"open", target_w, NULL, NULL, SW_SHOWNORMAL);
        } else {
            reveal_in_explorer(target_w);
        }
    }

    if (com_inited) {
        CoUninitialize();
    }
    return true;
}
