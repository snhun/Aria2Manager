#ifndef ARIA2_LOG_VIEWER_H
#define ARIA2_LOG_VIEWER_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct LogViewer {
    HWND            owner_hwnd;
    HWND            hwnd;
    HWND            edit_hwnd;
    HFONT           font;
    WCHAR           log_path[MAX_PATH];
    LARGE_INTEGER   last_offset;
    FILETIME        last_mtime;
    uint64_t        tail_hash;
    DWORD           tail_hash_len;
    unsigned int    line_num;
    bool            at_line_start;
    bool            has_real_content;
    bool            was_minimized;
} LogViewer;

void log_viewer_open(LogViewer *lv, HWND owner_hwnd, HINSTANCE hinst, const WCHAR *log_path);
void log_viewer_close(LogViewer *lv);
void log_viewer_toggle(LogViewer *lv, HWND owner_hwnd, HINSTANCE hinst, const WCHAR *log_path);
bool log_viewer_clear_file(LogViewer *lv, const WCHAR *log_path);
bool log_viewer_is_open(const LogViewer *lv);

#endif /* ARIA2_LOG_VIEWER_H */
