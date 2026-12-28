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
    /* Consecutive polls where an unconsumed UTF-8 tail at EOF made no progress
       (0 = not stalled, saturates at 10). Purely observational: it never forces
       partial UTF-8 sequences to render; incomplete tails stay at last_offset
       until continuation bytes (or a following byte/newline) resolve them. */
    unsigned int    utf8_tail_stall_polls;
    uint64_t        file_bytes;  /* last seen size, shown in the status bar */
    unsigned int    line_num;    /* 下一条渲染行使用的显示行号：真重置归 1；突发 tail_skip 窗口滑动时不清零、继续递增 */
    unsigned int    line_count;  /* 控件内当前保留的逻辑行数（顶部裁剪后同步扣减） */
    bool            at_line_start;
    bool            has_real_content;
    bool            was_minimized;
    bool            needs_full_reload;
    bool            follow;      /* last rendered view was following the tail */
    int             menu_file_state; /* -1 unknown; otherwise bit0=file_exists, bit1=has_real_content */
    RECT            last_rect;   /* session-only window geometry (never persisted) */
    bool            has_rect;
} LogViewer;

void log_viewer_close(LogViewer *lv);
void log_viewer_toggle(LogViewer *lv, HWND owner_hwnd, HINSTANCE hinst, const WCHAR *log_path);
/* 双击托盘专用：窗口已最小化时优先还原并前置，其余情况切换开关。 */
void log_viewer_restore_or_toggle(LogViewer *lv, HWND owner_hwnd, HINSTANCE hinst, const WCHAR *log_path);
void log_viewer_set_path(LogViewer *lv, const WCHAR *log_path);
bool log_viewer_clear_file(LogViewer *lv, const WCHAR *log_path);
bool log_viewer_is_open(const LogViewer *lv);
/* 窗口已打开且未最小化时返回 true（最小化时定时器已停，可视为空闲并回收工作集）。 */
bool log_viewer_is_active(const LogViewer *lv);

/*
 * 在主消息循环 TranslateMessage 之前拦截日志窗口的快捷键：
 *   - Ctrl+A：全选日志（弥补 Win32 原生多行 EDIT 控件不支持 Ctrl+A 的历史缺陷）
 *   - Esc：关闭日志窗口并立即释放缓冲内存
 *   - F5：立刻刷新日志而不必等待 1 秒定时器
 * 若消息已消费返回 true，主循环直接跳过后续派发。
 */
bool log_viewer_handle_message(LogViewer *lv, const MSG *msg);

#endif /* ARIA2_LOG_VIEWER_H */
