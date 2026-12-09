#ifndef ARIA2_LOG_VIEWER_H
#define ARIA2_LOG_VIEWER_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>

/* Palette resolved once per window from the per-user AppsUseLightTheme setting. */
typedef struct LogTheme {
    bool     dark;
    COLORREF win_bg;
    COLORREF edit_bg;
    COLORREF edit_text;
    COLORREF frame;
    COLORREF bar_bg;
    COLORREF bar_text;
    COLORREF bar_dim;
} LogTheme;

typedef struct LogViewer {
    HWND            owner_hwnd;
    HWND            hwnd;
    HWND            edit_hwnd;
    HFONT           font;        /* monospaced log font */
    HFONT           font_ui;     /* status bar font */
    HBRUSH          brush_edit;
    HBRUSH          brush_win;
    HBRUSH          brush_bar;
    HBRUSH          brush_frame;
    LogTheme        theme;
    int             dpi;
    int             theme_dpi;
    bool            theme_ready;
    WCHAR           log_path[MAX_PATH];
    LARGE_INTEGER   last_offset;
    FILETIME        last_mtime;
    FILETIME        last_creation;   /* detects a rotated/recreated log file */
    DWORD           last_vol_serial; /* volume + file index defeats NTFS tunneling */
    DWORD           last_file_idx_hi;
    DWORD           last_file_idx_lo;
    bool            have_file_id;
    uint64_t        tail_hash;
    DWORD           tail_hash_len;
    bool            utf8_tail_pending;
    uint64_t        file_bytes;  /* last seen size, shown in the status bar */
    unsigned int    line_num;
    bool            at_line_start;
    bool            has_real_content;
    bool            was_minimized;
    bool            needs_full_reload;
    bool            follow;      /* last rendered view was following the tail */
    int             menu_file_state; /* -1 unknown, 0 missing, 1 present */
    RECT            last_rect;   /* session-only window geometry (never persisted) */
    bool            has_rect;
} LogViewer;

void log_viewer_close(LogViewer *lv);
void log_viewer_toggle(LogViewer *lv, HWND owner_hwnd, HINSTANCE hinst, const WCHAR *log_path);
void log_viewer_set_path(LogViewer *lv, const WCHAR *log_path);
bool log_viewer_clear_file(LogViewer *lv, const WCHAR *log_path);
bool log_viewer_is_open(const LogViewer *lv);

#endif /* ARIA2_LOG_VIEWER_H */
