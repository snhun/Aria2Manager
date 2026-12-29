#ifndef ARIA2_WIN_IO_H
#define ARIA2_WIN_IO_H

/*
 * Win32 底层文件与路径公共辅助（纯内联头文件）
 *
 * 第一性原理设计：
 * 多个 Win32 模块（进程管理、Tracker 更新器、日志查看器、崩溃转储、托盘菜单）
 * 都需要做四件完全相同的底层操作：
 *   1. 判断文件是否存在（且不是目录）
 *   2. 拼接目录路径时避免根目录出现双反斜杠（如 E:\\aria2.log）
 *   3. 完整读取/写入指定字节数（处理 ReadFile/WriteFile 的短读写）
 * 把它们集中在这里，消除跨文件重复代码，保证错误边界一致。
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include <string.h>

/* 判断路径指向的是否为一个普通文件（排除不存在与目录）。 */
static inline bool win_file_exists(const WCHAR *path) {
    if (!path || path[0] == L'\0') return false;
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

/*
 * 返回拼接子路径时所需的分隔符：
 * 当程序放在盘符根目录（例如 "E:\"）时，目录本身已以 '\' 结尾；
 * 若再硬拼一个 '\' 会变成 "E:\\aria2.log"，传给 aria2c 等外部程序时
 * 可能不被自动折叠，因此这里按需返回 "" 或 "\"。
 */
static inline const WCHAR *win_path_sep(const WCHAR *dir) {
    if (!dir || dir[0] == L'\0') return L"\\";
    size_t len = wcslen(dir);
    return (dir[len - 1] == L'\\') ? L"" : L"\\";
}

/* 解析当前可执行文件所在目录；盘符根目录（如 "C:"）保留末尾 '\' 以便安全拼接子路径。 */
static inline bool win_resolve_exe_dir(WCHAR *out_dir, size_t cap) {
    if (!out_dir || cap < 4) return false;
    DWORD len = GetModuleFileNameW(NULL, out_dir, (DWORD)cap);
    if (len == 0 || len >= cap) {
        out_dir[0] = L'\0';
        return false;
    }
    WCHAR *slash = wcsrchr(out_dir, L'\\');
    if (slash) {
        *slash = L'\0';
    }
    if (out_dir[0] != L'\0' && out_dir[1] == L':' && out_dir[2] == L'\0') {
        out_dir[2] = L'\\';
        out_dir[3] = L'\0';
    }
    return out_dir[0] != L'\0';
}

/*
 * 循环读取直到凑满 to_read 字节或遇到 EOF。
 * 若 out_read 非 NULL，会写入实际读到的总字节数；仅当 ReadFile 报错时返回 false。
 */
static inline bool win_read_file_exact(HANDLE hfile, char *buf, DWORD to_read, DWORD *out_read) {
    DWORD total = 0;
    while (total < to_read) {
        DWORD chunk = 0;
        if (!ReadFile(hfile, buf + total, to_read - total, &chunk, NULL)) {
            if (out_read) *out_read = total;
            return false;
        }
        if (chunk == 0) {
            break;
        }
        total += chunk;
    }
    if (out_read) *out_read = total;
    return true;
}

/* 循环写入直到把 to_write 字节全部落盘（或操作系统缓冲区），短写/失败返回 false。 */
static inline bool win_write_file_exact(HANDLE hfile, const char *buf, DWORD to_write) {
    DWORD total = 0;
    while (total < to_write) {
        DWORD chunk = 0;
        if (!WriteFile(hfile, buf + total, to_write - total, &chunk, NULL) || chunk == 0) {
            return false;
        }
        total += chunk;
    }
    return true;
}

#endif /* ARIA2_WIN_IO_H */
