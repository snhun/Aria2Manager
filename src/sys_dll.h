#ifndef ARIA2_SYS_DLL_H
#define ARIA2_SYS_DLL_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string.h>

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

/*
 * Load a DLL from System32 only.
 *
 * A bare LoadLibraryW(L"winhttp.dll") fallback resolves through the application
 * directory and the current directory first, so a planted winhttp.dll /
 * dbghelp.dll dropped next to the executable would be loaded instead of the
 * system one. Windows 7 without KB2533623 rejects LOAD_LIBRARY_SEARCH_SYSTEM32,
 * so the retry uses the fully qualified System32 path rather than a bare name.
 *
 * Uses no CRT allocation (fixed stack buffer), but calls LoadLibrary and therefore
 * acquires the Windows Loader Lock; preload DLLs at startup instead of inside a crash filter.
 */
static inline HMODULE aria2_load_system_dll(const WCHAR *name) {
    if (!name || !*name) return NULL;

    HMODULE mod = LoadLibraryExW(name, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (mod) return mod;

    WCHAR path[MAX_PATH];
    UINT dir_len = GetSystemDirectoryW(path, MAX_PATH);
    if (dir_len == 0 || dir_len >= MAX_PATH) return NULL;

    size_t name_len = wcslen(name);
    if ((size_t)dir_len + 1 + name_len + 1 > MAX_PATH) return NULL;

    path[dir_len] = L'\\';
    memcpy(path + dir_len + 1, name, (name_len + 1) * sizeof(WCHAR));
    return LoadLibraryW(path);
}

#endif /* ARIA2_SYS_DLL_H */
