#include "log_viewer.h"
#include "i18n.h"
#include "resource.h"
#include "shell_open.h"
#include "conf_text.h"
#include "sys_dll.h"
#include "text_util.h"
#include "win_io.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_VIEWER_CLASS        L"Aria2ManagerLogWnd"
#define LOG_TAIL_MAX_BYTES      (64 * 1024)
/* The edit control's limit counts characters (WCHARs), not bytes, so the
   buffer is sized in characters: 256 K chars is 256 KB of ASCII text. */
#define LOG_EDIT_LIMIT_CHARS    (256 * 1024)
#define LOG_TRIM_THRESHOLD      (96 * 1024)
#define LOG_TAIL_HASH_BYTES     64U
#define LOG_REFRESH_TIMER_ID    101
#define LOG_REFRESH_INTERVAL_MS 1000
#define LOG_BTN_CLEAR_ID        3001
#define LOG_BTN_OPEN_ID         3002
#define LOG_BTN_END_ID          3003
#define LOG_BTN_COPY_ID         3004
#define LOG_BTN_REFRESH_ID      3005
#define LOG_BTN_SELECT_ALL_ID   3006

/* Layout metrics expressed in 96-DPI units */
#define LOG_PAD_DU              8
#define LOG_BAR_DU              22
#define LOG_GAP_DU              6
#define LOG_MIN_W_DU            380
#define LOG_MIN_H_DU            240
#define LOG_TEXT_MARGIN_DU      6

#ifndef WM_DPICHANGED
#define WM_DPICHANGED           0x02E0
#endif

static bool g_class_registered = false;

static int scale_du(int value, int dpi) {
    if (dpi <= 0) dpi = 96;
    return MulDiv(value, dpi, 96);
}

/* ------------------------------------------------------------------------- */
/* Theme                                                                      */
/* ------------------------------------------------------------------------- */

static void theme_resolve(LogTheme *t) {
    HIGHCONTRASTW hc;
    memset(&hc, 0, sizeof(hc));
    hc.cbSize = sizeof(hc);
    t->high_contrast = (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) &&
                        (hc.dwFlags & HCF_HIGHCONTRASTON) != 0);
    if (t->high_contrast) {
        t->dark      = false;
        t->win_bg    = GetSysColor(COLOR_3DFACE);
        t->edit_bg   = GetSysColor(COLOR_WINDOW);
        t->edit_text = GetSysColor(COLOR_WINDOWTEXT);
        t->frame     = GetSysColor(COLOR_WINDOWFRAME);
        t->bar_bg    = GetSysColor(COLOR_3DFACE);
        t->bar_text  = GetSysColor(COLOR_BTNTEXT);
        t->bar_dim   = GetSysColor(COLOR_GRAYTEXT);
        return;
    }

    DWORD light = 1;
    DWORD cb = sizeof(light);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &light, &cb) != ERROR_SUCCESS) {
        light = 1;
    }
    t->dark = (light == 0);

    if (t->dark) {
        t->win_bg    = RGB(0x0D, 0x11, 0x17);
        t->edit_bg   = RGB(0x0D, 0x11, 0x17);
        t->edit_text = RGB(0xC9, 0xD1, 0xD9);
        t->frame     = RGB(0x30, 0x36, 0x3D);
        t->bar_bg    = RGB(0x16, 0x1B, 0x22);
        t->bar_text  = RGB(0x8B, 0x94, 0x9E);
        t->bar_dim   = RGB(0x6E, 0x76, 0x81);
    } else {
        t->win_bg    = RGB(0xF6, 0xF8, 0xFA);
        t->edit_bg   = RGB(0xFF, 0xFF, 0xFF);
        t->edit_text = RGB(0x1F, 0x23, 0x28);
        t->frame     = RGB(0xD0, 0xD7, 0xDE);
        t->bar_bg    = RGB(0xF0, 0xF3, 0xF6);
        t->bar_text  = RGB(0x57, 0x60, 0x6A);
        t->bar_dim   = RGB(0x8C, 0x95, 0x9F);
    }
}

static HFONT create_font(const WCHAR *face, int points, int weight, int dpi, bool mono) {
    LOGFONTW lf;
    memset(&lf, 0, sizeof(lf));
    lf.lfHeight = -MulDiv(points, dpi > 0 ? dpi : 96, 72);
    lf.lfWeight = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lf.lfPitchAndFamily = mono ? (FIXED_PITCH | FF_MODERN) : (VARIABLE_PITCH | FF_SWISS);
    wcsncpy(lf.lfFaceName, face, LF_FACESIZE - 1);
    return CreateFontIndirectW(&lf);
}

/*
 * Best effort: ask DWM for a dark title bar (Win10 1809+ / Win11).
 * Runs on the UI thread only. Prefer a module already mapped into the process
 * (system GUI sessions normally load dwmapi/uxtheme via shell/comctl32) and fall
 * back to the safe System32 loader. Cache both HMODULE and the entry point for
 * the process lifetime and never FreeLibrary: repeated load/unload on theme
 * changes needlessly acquires the Loader Lock and can unload/reload the DLL.
 */
static void apply_title_theme(HWND hwnd, bool dark) {
    typedef HRESULT (WINAPI *PFN_DwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);
    static HMODULE s_hdwm = NULL;
    static PFN_DwmSetWindowAttribute s_set_attr = NULL;
    if (!s_hdwm) {
        s_hdwm = GetModuleHandleW(L"dwmapi.dll");
        if (!s_hdwm) {
            s_hdwm = aria2_load_system_dll(L"dwmapi.dll");
        }
        if (s_hdwm) {
            /* Reference intentionally kept for the lifetime of the process. */
            s_set_attr = (PFN_DwmSetWindowAttribute)(ULONG_PTR)GetProcAddress(s_hdwm, "DwmSetWindowAttribute");
        }
    }
    if (s_set_attr) {
        BOOL on = dark ? TRUE : FALSE;
        /* 20 = DWMWA_USE_IMMERSIVE_DARK_MODE, 19 = the pre-20H1 attribute id */
        if (FAILED(s_set_attr(hwnd, 20, &on, sizeof(on)))) {
            s_set_attr(hwnd, 19, &on, sizeof(on));
        }
    }
}

/* Best effort: themed scrollbar (uxtheme is already resident in most sessions). */
static void apply_edit_theme(HWND edit, bool dark, bool high_contrast) {
    typedef HRESULT (WINAPI *PFN_SetWindowTheme)(HWND, LPCWSTR, LPCWSTR);
    static HMODULE s_hux = NULL;
    static PFN_SetWindowTheme s_set_theme = NULL;
    if (!s_hux) {
        s_hux = GetModuleHandleW(L"uxtheme.dll");
        if (!s_hux) {
            s_hux = aria2_load_system_dll(L"uxtheme.dll");
        }
        if (s_hux) {
            s_set_theme = (PFN_SetWindowTheme)(ULONG_PTR)GetProcAddress(s_hux, "SetWindowTheme");
        }
    }
    if (s_set_theme) {
        s_set_theme(edit, high_contrast ? NULL : (dark ? L"DarkMode_Explorer" : L"Explorer"), NULL);
    }
}

static void iswap_brush(HBRUSH *slot, HBRUSH fresh) {
    if (!fresh) return;              /* keep the working brush if GDI failed */
    if (*slot) DeleteObject(*slot);
    *slot = fresh;
}

static void iswap_font(HFONT *slot, HFONT fresh) {
    if (!fresh) return;
    if (*slot) DeleteObject(*slot);
    *slot = fresh;
}

static void theme_release(LogViewer *lv) {
    if (lv->brush_edit)  { DeleteObject(lv->brush_edit);  lv->brush_edit = NULL; }
    if (lv->brush_win)   { DeleteObject(lv->brush_win);   lv->brush_win = NULL; }
    if (lv->brush_bar)   { DeleteObject(lv->brush_bar);   lv->brush_bar = NULL; }
    if (lv->brush_frame) { DeleteObject(lv->brush_frame); lv->brush_frame = NULL; }
    if (lv->font)        { DeleteObject(lv->font);        lv->font = NULL; }
    if (lv->font_ui)     { DeleteObject(lv->font_ui);     lv->font_ui = NULL; }
    lv->theme_ready = false;
    lv->theme_dpi = 0;
}

/*
 * Build the new GDI objects first, install them, and only then delete the old
 * ones: the edit control keeps using lv->font until WM_SETFONT is processed, so
 * deleting it up front would leave a dangling handle for that window.
 */
static bool theme_equal(const LogTheme *a, const LogTheme *b) {
    return a->dark == b->dark &&
           a->high_contrast == b->high_contrast &&
           a->win_bg == b->win_bg &&
           a->edit_bg == b->edit_bg &&
           a->edit_text == b->edit_text &&
           a->frame == b->frame &&
           a->bar_bg == b->bar_bg &&
           a->bar_text == b->bar_text &&
           a->bar_dim == b->bar_dim;
}

static void theme_apply(LogViewer *lv, bool force_colors) {
    LogTheme fresh;
    theme_resolve(&fresh);
    bool need_colors = force_colors || !lv->theme_ready || !theme_equal(&fresh, &lv->theme);
    bool need_fonts  = !lv->theme_ready || (lv->theme_dpi != lv->dpi);
    if (!need_colors && !need_fonts) {
        return;
    }

    if (need_colors) {
        lv->theme = fresh;
        HBRUSH new_edit  = CreateSolidBrush(lv->theme.edit_bg);
        HBRUSH new_win   = CreateSolidBrush(lv->theme.win_bg);
        HBRUSH new_bar   = CreateSolidBrush(lv->theme.bar_bg);
        HBRUSH new_frame = CreateSolidBrush(lv->theme.frame);
        if (lv->edit_hwnd) {
            apply_edit_theme(lv->edit_hwnd, lv->theme.dark, lv->theme.high_contrast);
        }
        iswap_brush(&lv->brush_edit, new_edit);
        iswap_brush(&lv->brush_win, new_win);
        iswap_brush(&lv->brush_bar, new_bar);
        iswap_brush(&lv->brush_frame, new_frame);
        if (lv->hwnd) {
            apply_title_theme(lv->hwnd, lv->theme.dark);
        }
    }

    if (need_fonts) {
        HFONT new_font = create_font(L"Consolas", 10, FW_NORMAL, lv->dpi, true);
        HFONT new_ui   = create_font(L"Segoe UI", 9, FW_NORMAL, lv->dpi, false);
        if (lv->edit_hwnd && new_font) {
            SendMessageW(lv->edit_hwnd, WM_SETFONT, (WPARAM)new_font, TRUE);
        }
        iswap_font(&lv->font, new_font);
        iswap_font(&lv->font_ui, new_ui);
        if (new_font && new_ui) {
            lv->theme_dpi = lv->dpi;
        }
    }

    lv->theme_ready = true;

    if (lv->hwnd) {
        InvalidateRect(lv->hwnd, NULL, FALSE);
    }
    if (need_colors && lv->edit_hwnd) {
        /* Parent uses WS_CLIPCHILDREN, so any color theme change must
           explicitly repaint the edit control and its themed scrollbar frame. */
        RedrawWindow(lv->edit_hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME);
    }
}

/* ------------------------------------------------------------------------- */
/* Log tail engine                                                            */
/* ------------------------------------------------------------------------- */

static void sync_menu_state(LogViewer *lv, bool file_exists);

static void reset_placeholder(LogViewer *lv, const WCHAR *placeholder) {
    lv->line_num = 1;
    lv->line_count = 0;
    lv->at_line_start = true;
    lv->has_real_content = false;
    lv->follow = true;
    SetWindowTextW(lv->edit_hwnd, placeholder);
    /* 状态机单一事实来源：一旦切回占位提示，立刻同步置灰“全选/复制全部”。 */
    if (lv->menu_file_state >= 0) {
        sync_menu_state(lv, (lv->menu_file_state & 1) != 0);
    }
}

/*
 * Every "start over from the beginning of the file" path must clear the same
 * fields. They used to be spelled out at five call sites, and one of them was
 * already missing last_creation/have_creation, which silently disabled the
 * rotation check after switching files. Keep them in one place.
 */
static void reset_read_cache(LogViewer *lv) {
    lv->last_offset.QuadPart = 0;
    lv->last_mtime.dwLowDateTime = 0;
    lv->last_mtime.dwHighDateTime = 0;
    lv->last_creation.dwLowDateTime = 0;
    lv->last_creation.dwHighDateTime = 0;
    lv->last_vol_serial = 0;
    lv->last_file_idx_hi = 0;
    lv->last_file_idx_lo = 0;
    lv->have_file_id = false;
    lv->has_deferred_tail = false;
    lv->deferred_tail_size = 0;
    lv->deferred_tail_mtime.dwLowDateTime = 0;
    lv->deferred_tail_mtime.dwHighDateTime = 0;
    lv->tail_hash = 0;
    lv->tail_hash_len = 0;
    lv->file_bytes = 0;
}

static void store_file_id(LogViewer *lv, const BY_HANDLE_FILE_INFORMATION *finfo) {
    lv->last_creation = finfo->ftCreationTime;
    lv->last_vol_serial = finfo->dwVolumeSerialNumber;
    lv->last_file_idx_hi = finfo->nFileIndexHigh;
    lv->last_file_idx_lo = finfo->nFileIndexLow;
    lv->have_file_id = true;
}

static void reset_viewer_state(LogViewer *lv) {
    reset_read_cache(lv);
    lv->line_num = 1;
    lv->line_count = 0;
    lv->at_line_start = true;
    lv->has_real_content = false;
    lv->was_minimized = false;
    lv->needs_full_reload = false;
    lv->follow = true;
    lv->menu_file_state = -1;
}

static void sync_menu_state(LogViewer *lv, bool file_exists) {
    if (!lv || !lv->hwnd) return;
    bool has_content = lv->has_real_content;
    int want = (file_exists ? 1 : 0) | (has_content ? 2 : 0);
    if (lv->menu_file_state == want) return;
    HMENU menubar = GetMenu(lv->hwnd);
    if (!menubar) return;
    UINT file_state = MF_BYCOMMAND | (file_exists ? MF_ENABLED : MF_GRAYED);
    UINT content_state = MF_BYCOMMAND | (has_content ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(menubar, LOG_BTN_CLEAR_ID, file_state);
    EnableMenuItem(menubar, LOG_BTN_OPEN_ID, file_state);
    EnableMenuItem(menubar, LOG_BTN_COPY_ID, content_state);
    EnableMenuItem(menubar, LOG_BTN_SELECT_ALL_ID, content_state);
    DrawMenuBar(lv->hwnd);
    lv->menu_file_state = want;
}

static bool edit_is_at_bottom(HWND edit_hwnd) {
    SCROLLINFO si;
    memset(&si, 0, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    if (!GetScrollInfo(edit_hwnd, SB_VERT, &si)) {
        return true;
    }
    if (si.nPage == 0 || (int)si.nPage >= si.nMax) {
        return true;
    }
    return (si.nPos + (int)si.nPage >= si.nMax - 1);
}

static bool edit_is_following(HWND edit_hwnd) {
    DWORD sel_start = 0;
    DWORD sel_end = 0;
    SendMessageW(edit_hwnd, EM_GETSEL, (WPARAM)&sel_start, (LPARAM)&sel_end);
    return (sel_start == sel_end) && edit_is_at_bottom(edit_hwnd);
}

static void invalidate_status(LogViewer *lv) {
    if (!lv || !lv->hwnd) return;
    RECT rc;
    GetClientRect(lv->hwnd, &rc);
    const int pad = scale_du(LOG_PAD_DU, lv->dpi);
    const int bar = scale_du(LOG_BAR_DU, lv->dpi);
    RECT r = { pad, rc.bottom - pad - bar, rc.right - pad, rc.bottom - pad };
    if (r.bottom > r.top) {
        InvalidateRect(lv->hwnd, &r, FALSE);
    }
}

/*
 * Drop the oldest *logical* lines so the control plus `incoming` characters
 * fits LOG_TRIM_THRESHOLD. Returns the number of characters removed; the number
 * of visual (wrapped) lines that went with them is stored in *out_vis_lines so
 * a paused view can be kept in place.
 *
 * The control word-wraps, so EM_LINEFROMCHAR/EM_LINEINDEX work on *visual*
 * lines: the previous trim cut at a wrap point and left the top of the window
 * starting in the middle of a log line, without its [0001] prefix. The cut is
 * now made right after a real CR/LF found in the text itself. At least half of
 * the old text goes in one step, so this runs rarely (once per ~48 K new
 * characters) and the one-off copy of the control text is cheap.
 */
static int trim_oldest_lines(HWND edit, int cur_len, int incoming,
                             int *out_vis_lines, unsigned int *out_logical_lines) {
    *out_vis_lines = 0;
    *out_logical_lines = 0;
    long long excess = (long long)cur_len + (long long)incoming - LOG_TRIM_THRESHOLD;
    if (cur_len <= 0 || excess <= 0) return 0;

    int target = cur_len / 2;
    if (excess > target) {
        target = (excess >= cur_len) ? cur_len : (int)excess;
    }

    WCHAR *text = (WCHAR *)malloc(((size_t)cur_len + 1) * sizeof(WCHAR));
    if (!text) return 0;   /* the render budget below still bounds the control */
    int got = GetWindowTextW(edit, text, cur_len + 1);
    int cut = got;         /* no line break after the target: drop all old text */
    for (int i = (target > 0) ? target - 1 : 0; i < got; ++i) {
        if (text[i] == L'\n') {
            cut = i + 1;
            break;
        }
    }
    /* Count non-empty logical lines in [0, cut) using the same rule as
       convert_and_render_log, which only increments line_count on the first
       non-CR/LF character of a line. */
    unsigned int logical = 0;
    bool at_start = true;
    for (int i = 0; i < cut; ++i) {
        WCHAR ch = text[i];
        if (ch == L'\n') {
            at_start = true;
        } else if (ch != L'\r' && at_start) {
            logical++;
            at_start = false;
        }
    }
    free(text);
    if (cut <= 0) return 0;

    int vis_lines = (int)SendMessageW(edit, EM_LINEFROMCHAR, (WPARAM)cut, 0);
    SendMessageW(edit, EM_SETSEL, 0, cut);
    SendMessageW(edit, EM_REPLACESEL, FALSE, (LPARAM)L"");
    int new_len = GetWindowTextLengthW(edit);
    if (new_len >= cur_len) return 0;   /* the control refused the edit */
    *out_vis_lines = vis_lines;
    *out_logical_lines = logical;
    return cur_len - new_len;
}

typedef enum LogRenderMode {
    LOG_RENDER_REPLACE_RESET = 0,  /* true reset: reset line counter to 1 and follow tail */
    LOG_RENDER_APPEND,             /* append incrementally onto current view */
    LOG_RENDER_REPLACE_TAIL        /* burst window slide: replace text, keep line counter & prior follow */
} LogRenderMode;

typedef struct LogViewPos {
    DWORD sel_s;
    DWORD sel_e;
    int   target_vis;
} LogViewPos;

/* Clamp a saved selection/first-visible-line pair into a replacement buffer of
   end_len characters. Pure so both the renderer and host tests share it. */
static LogViewPos log_clamp_view_pos(DWORD sel_s, DWORD sel_e, int first_vis, int end_len) {
    LogViewPos p;
    DWORD limit = (end_len > 0) ? (DWORD)end_len : (DWORD)0;
    p.sel_s = (sel_s < limit) ? sel_s : limit;
    p.sel_e = (sel_e < limit) ? sel_e : limit;
    if (p.sel_e < p.sel_s) p.sel_e = p.sel_s;
    p.target_vis = (first_vis > 0) ? first_vis : 0;
    return p;
}

static void convert_and_render_log(LogViewer *lv, const char *utf8, size_t len, LogRenderMode mode) {
    if (!lv || !lv->edit_hwnd) return;
    if (len == 0) {
        if (mode == LOG_RENDER_REPLACE_RESET) {
            reset_placeholder(lv, i18n_tr(L"（aria2.log 当前为空）", L"(aria2.log is currently empty)"));
            invalidate_status(lv);
        }
        return;
    }

    /*
     * UTF-8 never needs more UTF-16 units than it has bytes (an invalid byte
     * becomes one U+FFFD), so `len` units are always enough and the text is
     * converted in a single pass instead of a sizing pass plus a real one.
     */
    /* Align with refresh_log_content's 2048-byte stack read buffer so typical
       <= 2 KB incremental ticks complete with zero heap allocations. */
    WCHAR stack_wbuf[2048];
    WCHAR stack_norm[3072];
    bool heap_wbuf = (len + 1 > sizeof(stack_wbuf) / sizeof(WCHAR));
    WCHAR *wbuf = heap_wbuf ? (WCHAR *)malloc((len + 1) * sizeof(WCHAR)) : stack_wbuf;
    if (!wbuf) return;

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, wbuf, (int)len);
    if (wlen <= 0) {
        if (heap_wbuf) free(wbuf);
        return;
    }
    wbuf[wlen] = L'\0';

    bool do_append = (mode == LOG_RENDER_APPEND) && lv->has_real_content;
    bool tail_skip = (mode == LOG_RENDER_REPLACE_TAIL);
    /* tail_skip never resets line_num; first real content replacing a placeholder
       starts numbering at 1 just like a full reset. */
    bool reset_counter = !do_append && !tail_skip;
    unsigned int saved_line_count = lv->line_count;
    bool saved_at_line_start = lv->at_line_start;

    /*
     * Make room first, then decide how much of the new chunk to keep. The other
     * order is subtly wrong: budgeting against the *untrimmed* control leaves
     * only a few characters of room, so almost the entire chunk is dropped even
     * though trimming the old text would have made space for all of it. The
     * newest lines are the ones worth keeping, so old text gives way first.
     */
    DWORD sel_start = 0;
    DWORD sel_end = 0;
    int first_vis = 0;
    bool auto_follow = false;
    int cur_len = 0;
    int trimmed_chars = 0;
    int trimmed_lines = 0;
    bool frozen = false;
    if (do_append) {
        /*
         * EM_GETSEL takes a pointer to the start in wParam and a pointer to the
         * end in lParam; its 16-bit packed return value is unusable past 65,535
         * characters, which a 256 K buffer exceeds.
         */
        SendMessageW(lv->edit_hwnd, EM_GETSEL, (WPARAM)&sel_start, (LPARAM)&sel_end);
        first_vis = (int)SendMessageW(lv->edit_hwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
        auto_follow = (sel_start == sel_end) && edit_is_at_bottom(lv->edit_hwnd);

        size_t est_lines = 1;
        for (int i = 0; i < wlen; ++i) {
            if (wbuf[i] == L'\n') est_lines++;
        }
        long long est_incoming = (long long)wlen + (long long)est_lines * (long long)LOG_LINE_OVERHEAD_W;
        cur_len = GetWindowTextLengthW(lv->edit_hwnd);
        if ((long long)cur_len + est_incoming > LOG_TRIM_THRESHOLD) {
            /* Redraw stays off until the append below finishes: re-enabling it
               here would repaint the half-updated control and then repaint again
               once the new lines land. */
            SendMessageW(lv->edit_hwnd, WM_SETREDRAW, FALSE, 0);
            frozen = true;
            int trim_need = (est_incoming > LOG_TRIM_THRESHOLD)
                                ? LOG_TRIM_THRESHOLD
                                : (int)est_incoming;
            unsigned int trimmed_logical = 0;
            trimmed_chars = trim_oldest_lines(lv->edit_hwnd, cur_len, trim_need,
                                              &trimmed_lines, &trimmed_logical);
            cur_len -= trimmed_chars;
            if (cur_len == 0) {
                lv->at_line_start = true;
                lv->line_count = 0;
            } else {
                lv->line_count = (lv->line_count > trimmed_logical)
                                     ? (lv->line_count - trimmed_logical)
                                     : 0U;
            }
        }
    }

    /* Never hand the control more than it will keep: it drops the overflow. */
    size_t budget = LOG_EDIT_LIMIT_CHARS - 1;
    if (do_append) {
        budget = ((size_t)cur_len < budget) ? (budget - (size_t)cur_len) : 0;
    }
    size_t effective_budget = (do_append && !lv->at_line_start && budget >= 2)
                                  ? (budget - 2)
                                  : budget;

    const WCHAR *head = wbuf;
    size_t head_len = (size_t)wlen;
    size_t nl_count = log_trim_head_to_budget(&head, &head_len, effective_budget);

    size_t norm_cap = head_len + nl_count * LOG_LINE_OVERHEAD_W + 32;
    bool heap_norm = (norm_cap > sizeof(stack_norm) / sizeof(WCHAR));
    WCHAR *norm = heap_norm ? (WCHAR *)malloc(norm_cap * sizeof(WCHAR)) : stack_norm;

    if (norm) {
        if (reset_counter) {
            /* The prefix is a display counter, not a file offset: dropped lines
               were never shown, so the first visible one is line 1 again. */
            lv->line_num = 1;
        }
        if (!do_append) {
            /* Window replacement discards all retained lines. During tail_skip,
               line_num keeps its running display-counter value (monotonic line
               sequence of rendered line starts, not exact file line offsets),
               while line_count/at_line_start describe the new window. */
            lv->line_count = 0;
            lv->at_line_start = true;
        }

        /*
         * norm_cap is sized from a worst-case constant, but the loop below also
         * stops on the real capacity: a future change to the prefix format must
         * not be able to turn this into a heap overflow.
         */
        size_t o = 0;
        /* If leading lines were trimmed off an appended chunk while the previous
           chunk ended mid-line, close that line before starting the kept line. */
        if (do_append && head_len > 0 && head != wbuf && !lv->at_line_start) {
            norm[o++] = L'\r';
            norm[o++] = L'\n';
            lv->at_line_start = true;
        }
        for (size_t i = 0; i < head_len; ++i) {
            WCHAR ch = head[i];
            /* Skip CR (normalized to CRLF below) and embedded NULs (e.g. sparse
               holes left when aria2c keeps writing after SetEndOfFile truncation),
               otherwise SetWindowTextW / EM_REPLACESEL would stop at the first NUL. */
            if (ch == L'\r' || ch == L'\0') {
                continue;
            }
            if (ch == L'\n') {
                if (o + 2 >= norm_cap) break;
                norm[o++] = L'\r';
                norm[o++] = L'\n';
                lv->at_line_start = true;
            } else {
                if (lv->at_line_start) {
                    if (o + LOG_LINE_OVERHEAD_W + 1 >= norm_cap) break;
                    o += log_format_line_prefix(norm + o, lv->line_num++);
                    lv->line_count++;
                    lv->at_line_start = false;
                }
                if (o + 1 >= norm_cap) break;
                norm[o++] = ch;
            }
        }
        norm[o] = L'\0';

        if (!do_append) {
            if (o == 0) {
                if (tail_skip) {
                    lv->line_count = saved_line_count;
                    lv->at_line_start = saved_at_line_start;
                    invalidate_status(lv);
                } else {
                    reset_placeholder(lv, i18n_tr(L"（aria2.log 当前为空）", L"(aria2.log is currently empty)"));
                    invalidate_status(lv);
                }
            } else {
                /* Preserve the pre-refresh follow state and, for paused readers,
                   the caret/first-visible-line to restore after replacement. */
                bool want_follow = true;
                DWORD saved_sel_s = 0, saved_sel_e = 0;
                int saved_first_vis = 0;
                if (tail_skip) {
                    want_follow = lv->has_real_content
                                      ? edit_is_following(lv->edit_hwnd)
                                      : lv->follow;
                    if (!want_follow) {
                        SendMessageW(lv->edit_hwnd, EM_GETSEL, (WPARAM)&saved_sel_s, (LPARAM)&saved_sel_e);
                        saved_first_vis = (int)SendMessageW(lv->edit_hwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
                    }
                }

                /* Full replacement: freeze, then invalidate client + scrollbar
                   together once redraw is restored (single paint, no flash). */
                SendMessageW(lv->edit_hwnd, WM_SETREDRAW, FALSE, 0);
                SetWindowTextW(lv->edit_hwnd, norm);
                int end_len = GetWindowTextLengthW(lv->edit_hwnd);
                if (tail_skip && !want_follow) {
                    LogViewPos pos = log_clamp_view_pos(saved_sel_s, saved_sel_e, saved_first_vis, end_len);
                    SendMessageW(lv->edit_hwnd, EM_SETSEL, pos.sel_s, pos.sel_e);
                    int cur_vis = (int)SendMessageW(lv->edit_hwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
                    if (cur_vis != pos.target_vis) {
                        SendMessageW(lv->edit_hwnd, EM_LINESCROLL, 0, (LPARAM)(pos.target_vis - cur_vis));
                    }
                    lv->follow = false;
                } else {
                    SendMessageW(lv->edit_hwnd, EM_SETSEL, end_len, end_len);
                    SendMessageW(lv->edit_hwnd, EM_SCROLLCARET, 0, 0);
                    lv->follow = true;
                }
                SendMessageW(lv->edit_hwnd, WM_SETREDRAW, TRUE, 0);
                RedrawWindow(lv->edit_hwnd, NULL, NULL, RDW_INVALIDATE | RDW_FRAME);
                lv->has_real_content = true;
                /* 首次加载到真实日志后立刻点亮“全选/复制全部”，无需等待用户打开菜单。 */
                if (lv->menu_file_state >= 0) {
                    sync_menu_state(lv, (lv->menu_file_state & 1) != 0);
                }
                invalidate_status(lv);
            }
        } else if (o > 0 || frozen) {
            /* Only freeze (and repaint in one go) when the view actually shifts. */
            if (!auto_follow && !frozen) {
                SendMessageW(lv->edit_hwnd, WM_SETREDRAW, FALSE, 0);
                frozen = true;
            }

            if (o > 0) {
                SendMessageW(lv->edit_hwnd, EM_SETSEL, cur_len, cur_len);
                SendMessageW(lv->edit_hwnd, EM_REPLACESEL, FALSE, (LPARAM)norm);
            }

            if (auto_follow) {
                if (o == 0) {
                    SendMessageW(lv->edit_hwnd, EM_SETSEL, cur_len, cur_len);
                }
                SendMessageW(lv->edit_hwnd, EM_SCROLLCARET, 0, 0);
            } else {
                DWORD new_s = (sel_start > (DWORD)trimmed_chars) ? (sel_start - (DWORD)trimmed_chars) : 0;
                DWORD new_e = (sel_end > (DWORD)trimmed_chars) ? (sel_end - (DWORD)trimmed_chars) : 0;
                int target_vis = (first_vis > trimmed_lines) ? (first_vis - trimmed_lines) : 0;
                SendMessageW(lv->edit_hwnd, EM_SETSEL, new_s, new_e);
                int cur_vis = (int)SendMessageW(lv->edit_hwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
                if (cur_vis != target_vis) {
                    SendMessageW(lv->edit_hwnd, EM_LINESCROLL, 0, (LPARAM)(target_vis - cur_vis));
                }
            }
            if (frozen) {
                SendMessageW(lv->edit_hwnd, WM_SETREDRAW, TRUE, 0);
                RedrawWindow(lv->edit_hwnd, NULL, NULL, RDW_INVALIDATE | RDW_FRAME);
            }
            lv->follow = auto_follow;
            invalidate_status(lv);
        }

        if (heap_norm) free(norm);
    } else if (frozen) {
        /* Allocation failed after the control was frozen: never leave redraw
           switched off, or the window would stop painting for the rest of the
           session. */
        SendMessageW(lv->edit_hwnd, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(lv->edit_hwnd, NULL, TRUE);
    }

    if (heap_wbuf) free(wbuf);
}

static bool verify_tail_unchanged(HANDLE hfile, LONGLONG fsize, const LogViewer *lv) {
    /*
     * Incremental appends shorter than LOG_TAIL_HASH_BYTES hash only the bytes
     * just read (1..LOG_TAIL_HASH_BYTES). Verify against that exact stored
     * tail length rather than requiring a full 64-byte hash, otherwise every
     * delayed NTFS mtime flush after a short log line would force a full 64 KB
     * reload and reset line numbers / scroll position.
     */
    DWORD sample_len = lv->tail_hash_len;
    if (fsize <= 0 || sample_len == 0 || sample_len > LOG_TAIL_HASH_BYTES ||
        (LONGLONG)sample_len > fsize) {
        return false;
    }

    LARGE_INTEGER pos;
    pos.QuadPart = fsize - (LONGLONG)sample_len;
    if (!SetFilePointerEx(hfile, pos, NULL, FILE_BEGIN)) return false;

    char sample[LOG_TAIL_HASH_BYTES];
    DWORD rb = 0;
    if (!win_read_file_exact(hfile, sample, sample_len, &rb) || rb != sample_len) return false;
    return aria2_fnv1a_64(sample, rb) == lv->tail_hash;
}

static void clear_missing_log_view(LogViewer *lv) {
    sync_menu_state(lv, false);
    if (lv->has_real_content || lv->have_file_id) {
        reset_read_cache(lv);
        reset_placeholder(lv, i18n_tr(L"（尚未生成 aria2.log 文件，请确认 aria2c 已启动）",
                                      L"(aria2.log not found yet; make sure aria2c is running)"));
        invalidate_status(lv);
    }
}

static void refresh_log_content(LogViewer *lv, bool initial_load) {
    if (!lv || !lv->edit_hwnd) return;

    if (lv->log_path[0] == L'\0') {
        sync_menu_state(lv, false);
        if (initial_load || lv->has_real_content || lv->have_file_id) {
            reset_read_cache(lv);
            reset_placeholder(lv, i18n_tr(L"（已在 aria2.conf 中关闭文件日志）",
                                          L"(File logging is disabled in aria2.conf)"));
            invalidate_status(lv);
        }
        return;
    }

    bool mtime_changed_same_size = false;
    if (!initial_load) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExW(lv->log_path, GetFileExInfoStandard, &fad)) {
            DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                clear_missing_log_view(lv);
            }
            return;
        }
        if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            clear_missing_log_view(lv);
            return;
        }
        sync_menu_state(lv, true);
        LARGE_INTEGER meta_size;
        meta_size.u.HighPart = (LONG)fad.nFileSizeHigh;
        meta_size.u.LowPart = fad.nFileSizeLow;
        bool same_mtime = (fad.ftLastWriteTime.dwLowDateTime == lv->last_mtime.dwLowDateTime &&
                           fad.ftLastWriteTime.dwHighDateTime == lv->last_mtime.dwHighDateTime);
        bool same_ctime = (!lv->have_file_id ||
                           (fad.ftCreationTime.dwLowDateTime == lv->last_creation.dwLowDateTime &&
                            fad.ftCreationTime.dwHighDateTime == lv->last_creation.dwHighDateTime));
        if (meta_size.QuadPart == lv->last_offset.QuadPart) {
            if (same_mtime && same_ctime) {
                return;
            }
            mtime_changed_same_size = true;
        }
    }

    HANDLE hfile = CreateFileW(lv->log_path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hfile == INVALID_HANDLE_VALUE) {
        if (initial_load) {
            sync_menu_state(lv, false);
            reset_placeholder(lv, i18n_tr(L"（尚未生成 aria2.log 文件，请确认 aria2c 已启动）",
                                          L"(aria2.log not found yet; make sure aria2c is running)"));
            reset_read_cache(lv);
        }
        return;
    }

    BY_HANDLE_FILE_INFORMATION finfo;
    if (!GetFileInformationByHandle(hfile, &finfo)) {
        CloseHandle(hfile);
        return;
    }
    sync_menu_state(lv, true);

    FILETIME cur_mtime = finfo.ftLastWriteTime;
    LARGE_INTEGER fsize;
    fsize.u.HighPart = (LONG)finfo.nFileSizeHigh;
    fsize.u.LowPart = finfo.nFileSizeLow;
    lv->file_bytes = (uint64_t)fsize.QuadPart;

    /* A rotated log is a different file with the same name: compare volume +
       file index in addition to creation time because NTFS tunneling preserves
       ftCreationTime when a file is replaced within 15 seconds. */
    bool recreated = lv->have_file_id &&
                     (finfo.ftCreationTime.dwLowDateTime != lv->last_creation.dwLowDateTime ||
                      finfo.ftCreationTime.dwHighDateTime != lv->last_creation.dwHighDateTime ||
                      finfo.dwVolumeSerialNumber != lv->last_vol_serial ||
                      finfo.nFileIndexHigh != lv->last_file_idx_hi ||
                      finfo.nFileIndexLow != lv->last_file_idx_lo);

    /* Guard against NTFS delayed mtime flush when file size & tail bytes did not change */
    if (!initial_load && !recreated && mtime_changed_same_size && fsize.QuadPart == lv->last_offset.QuadPart) {
        if (fsize.QuadPart == 0 || verify_tail_unchanged(hfile, fsize.QuadPart, lv)) {
            store_file_id(lv, &finfo);
            lv->last_mtime = cur_mtime;
            lv->has_deferred_tail = false;
            CloseHandle(hfile);
            return;
        }
    }

    /* true_reset covers genuine file rebuilds: initial load, same-size rewrite,
       rotation/recreation, truncation, or in-place overwrite detected below. */
    bool true_reset = initial_load || mtime_changed_same_size || recreated ||
                      (fsize.QuadPart < lv->last_offset.QuadPart);
    LARGE_INTEGER start_pos;
    if (true_reset) {
        start_pos.QuadPart = (fsize.QuadPart > LOG_TAIL_MAX_BYTES)
                                 ? (fsize.QuadPart - LOG_TAIL_MAX_BYTES)
                                 : 0;
    } else if (fsize.QuadPart == lv->last_offset.QuadPart) {
        store_file_id(lv, &finfo);
        lv->last_mtime = cur_mtime;
        lv->has_deferred_tail = false;
        CloseHandle(hfile);
        return;
    } else {
        /* 增量追加前核验旧偏移处的尾部哈希：若文件被原地覆写且新尺寸增大，及时转全量重载避免新旧混排。 */
        if (lv->last_offset.QuadPart > 0 && lv->tail_hash_len > 0 &&
            !verify_tail_unchanged(hfile, lv->last_offset.QuadPart, lv)) {
            true_reset = true;
            start_pos.QuadPart = (fsize.QuadPart > LOG_TAIL_MAX_BYTES)
                                     ? (fsize.QuadPart - LOG_TAIL_MAX_BYTES)
                                     : 0;
        } else {
            start_pos = lv->last_offset;
        }
    }

    LONGLONG to_read = fsize.QuadPart - start_pos.QuadPart;
    bool tail_skip = false;
    if (to_read > LOG_TAIL_MAX_BYTES) {
        start_pos.QuadPart = fsize.QuadPart - LOG_TAIL_MAX_BYTES;
        to_read = LOG_TAIL_MAX_BYTES;
        /* Pure incremental span > 64 KiB is a sliding tail window, not a file
           reset: still replace the window text (never splice onto stale text),
           but preserve line_num continuity and a paused follow state. */
        tail_skip = !true_reset;
    }

    if (to_read == 0) {
        store_file_id(lv, &finfo);
        lv->last_offset = fsize;
        lv->last_mtime = cur_mtime;
        lv->has_deferred_tail = false;
        lv->tail_hash = 0;
        lv->tail_hash_len = 0;
        CloseHandle(hfile);
        if (true_reset) {
            reset_placeholder(lv, i18n_tr(L"（aria2.log 当前为空）", L"(aria2.log is currently empty)"));
            invalidate_status(lv);
        }
        return;
    }

    if (SetFilePointerEx(hfile, start_pos, NULL, FILE_BEGIN)) {
        char stack_buf[2048];
        bool heap_buf = ((size_t)to_read + 1 > sizeof(stack_buf));
        char *buf = heap_buf ? (char *)malloc((size_t)to_read + 1) : stack_buf;
        if (buf) {
            DWORD bytes_read = 0;
            if (win_read_file_exact(hfile, buf, (DWORD)to_read, &bytes_read) && bytes_read > 0) {
                /* 不完整 UTF-8 尾字节停留在 last_offset，等待后续字节补齐，不强行渲染 U+FFFD；
                   若文件尺寸与 mtime 静置一个完整周期仍未变化，则判定为永久非法/截断尾字节并放行，
                   避免 1 Hz 永久重复读取空转且尾部内容永不显示。 */
                size_t trim_keep = log_trim_incomplete_utf8_tail(buf, bytes_read);
                size_t valid_bytes = (trim_keep <= (size_t)bytes_read) ? trim_keep : (size_t)bytes_read;
                if (valid_bytes < (size_t)bytes_read) {
                    bool same_deferred = lv->has_deferred_tail &&
                                         lv->deferred_tail_size == fsize.QuadPart &&
                                         lv->deferred_tail_mtime.dwLowDateTime == cur_mtime.dwLowDateTime &&
                                         lv->deferred_tail_mtime.dwHighDateTime == cur_mtime.dwHighDateTime;
                    if (!true_reset && !tail_skip && same_deferred) {
                        valid_bytes = (size_t)bytes_read;
                        lv->has_deferred_tail = false;
                    } else {
                        lv->has_deferred_tail = true;
                        lv->deferred_tail_size = fsize.QuadPart;
                        lv->deferred_tail_mtime = cur_mtime;
                    }
                } else {
                    lv->has_deferred_tail = false;
                }
                buf[valid_bytes] = '\0';
                const char *text = buf;
                size_t text_len = valid_bytes;

                if (true_reset || tail_skip) {
                    if (start_pos.QuadPart == 0 && aria2_has_utf8_bom(text, text_len)) {
                        text += 3;
                        text_len -= 3;
                    } else if (start_pos.QuadPart > 0) {
                        const char *nl = (const char *)memchr(text, '\n', text_len);
                        if (nl && (size_t)(nl - text + 1) < text_len) {
                            text_len -= (size_t)(nl - text + 1);
                            text = nl + 1;
                        } else {
                            /* Align to next valid UTF-8 codepoint if tail slice has no newline */
                            while (text_len > 0 && (((unsigned char)*text) & 0xC0) == 0x80) {
                                text++;
                                text_len--;
                            }
                        }
                    }
                }

                /*
                 * Only render when there is something to render. An empty
                 * true-reset result (BOM-only, incomplete leading UTF-8 bytes
                 * after truncation, or lone continuation bytes) must still
                 * clear stale lines so later appends never concatenate onto an
                 * older file's view. A tail_skip with no displayable text keeps
                 * the current view for this tick instead.
                 */
                LogRenderMode mode = LOG_RENDER_APPEND;
                if (true_reset) mode = LOG_RENDER_REPLACE_RESET;
                else if (tail_skip) mode = LOG_RENDER_REPLACE_TAIL;
                if (text_len > 0) {
                    convert_and_render_log(lv, text, text_len, mode);
                } else if (true_reset) {
                    convert_and_render_log(lv, "", 0, LOG_RENDER_REPLACE_RESET);
                }

                store_file_id(lv, &finfo);
                lv->last_offset.QuadPart = start_pos.QuadPart + (LONGLONG)valid_bytes;
                lv->last_mtime = cur_mtime;
                if (valid_bytes > 0) {
                    DWORD tail_len = (valid_bytes >= LOG_TAIL_HASH_BYTES) ? LOG_TAIL_HASH_BYTES : (DWORD)valid_bytes;
                    lv->tail_hash = aria2_fnv1a_64(buf + (valid_bytes - tail_len), tail_len);
                    lv->tail_hash_len = tail_len;
                } else if (true_reset || tail_skip) {
                    lv->tail_hash = 0;
                    lv->tail_hash_len = 0;
                }
            }
            if (heap_buf) free(buf);
        }
    }

    CloseHandle(hfile);
}

/* ------------------------------------------------------------------------- */
/* Painting & layout                                                          */
/* ------------------------------------------------------------------------- */

static void paint_status_text(LogViewer *lv, HDC hdc, const RECT *bar) {
    WCHAR right[128];

    const WCHAR *name = (lv->log_path[0] != L'\0')
                            ? lv->log_path
                            : i18n_tr(L"（未打开日志文件）", L"(no log file)");

    WCHAR size_txt[32];
    log_format_bytes(size_txt, 32, lv->file_bytes);

    unsigned int lines = lv->has_real_content ? lv->line_count : 0U;
    const WCHAR *follow = lv->follow ? i18n_tr(L"跟随中", L"following")
                                     : i18n_tr(L"已暂停", L"paused");
    _snwprintf(right, 128, L"%ls · %u %ls · %ls",
               size_txt, lines, i18n_tr(L"行", L"lines"), follow);
    right[127] = L'\0';

    int old_mode = SetBkMode(hdc, TRANSPARENT);
    HFONT old_font = (HFONT)SelectObject(hdc, lv->font_ui ? lv->font_ui : (HFONT)GetStockObject(DEFAULT_GUI_FONT));

    RECT r = *bar;
    r.left += scale_du(8, lv->dpi);
    r.right -= scale_du(8, lv->dpi);

    RECT calc = r;
    DrawTextW(hdc, right, -1, &calc, DT_SINGLELINE | DT_CALCRECT | DT_NOPREFIX);
    int right_w = calc.right - calc.left;

    RECT right_rc = r;
    right_rc.left = r.right - right_w;
    if (right_rc.left < r.left) right_rc.left = r.left;
    SetTextColor(hdc, lv->theme.bar_text);
    DrawTextW(hdc, right, -1, &right_rc, DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_NOPREFIX);

    RECT left_rc = r;
    left_rc.right = right_rc.left - scale_du(12, lv->dpi);
    if (left_rc.right > left_rc.left) {
        SetTextColor(hdc, lv->theme.bar_dim);
        DrawTextW(hdc, name, -1, &left_rc, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    }

    SelectObject(hdc, old_font);
    SetBkMode(hdc, old_mode);
}

static void paint_frame(LogViewer *lv, HDC hdc, const RECT *rc_paint) {
    RECT rc;
    GetClientRect(lv->hwnd, &rc);

    const int pad = scale_du(LOG_PAD_DU, lv->dpi);
    const int bar = scale_du(LOG_BAR_DU, lv->dpi);
    const int gap = scale_du(LOG_GAP_DU, lv->dpi);
    const int edit_bottom = rc.bottom - pad - bar - gap;

    RECT border = { pad - 1, pad - 1, rc.right - pad + 1, edit_bottom + 1 };
    RECT bar_rc = { pad, rc.bottom - pad - bar, rc.right - pad, rc.bottom - pad };
    bool have_bar = (bar_rc.bottom > bar_rc.top && bar_rc.right > bar_rc.left);

    /* Status-bar-only repaints (the 1 s refresh path) skip outer frame fills,
       and full repaints exclude bar_rc from the outer FillRect so the status
       strip never flashes win_bg before painting bar_bg. */
    bool bar_only = have_bar &&
                    rc_paint->left >= bar_rc.left && rc_paint->top >= bar_rc.top &&
                    rc_paint->right <= bar_rc.right && rc_paint->bottom <= bar_rc.bottom;

    if (!bar_only) {
        int saved = SaveDC(hdc);
        if (have_bar) {
            ExcludeClipRect(hdc, bar_rc.left, bar_rc.top, bar_rc.right, bar_rc.bottom);
        }
        HBRUSH fallback = (HBRUSH)GetStockObject(lv->theme.dark ? BLACK_BRUSH : WHITE_BRUSH);
        HBRUSH b_win   = lv->brush_win   ? lv->brush_win   : fallback;
        HBRUSH b_frame = lv->brush_frame ? lv->brush_frame : (HBRUSH)GetStockObject(GRAY_BRUSH);
        FillRect(hdc, &rc, b_win);
        if (border.right > border.left && border.bottom > border.top) {
            FrameRect(hdc, &border, b_frame);
        }
        if (have_bar) {
            RECT sep = { bar_rc.left, bar_rc.top - gap / 2, bar_rc.right, bar_rc.top - gap / 2 + 1 };
            FillRect(hdc, &sep, b_frame);
        }
        RestoreDC(hdc, saved);
    }

    if (have_bar) {
        HBRUSH b_bar = lv->brush_bar ? lv->brush_bar
                                     : (HBRUSH)GetStockObject(lv->theme.dark ? BLACK_BRUSH : WHITE_BRUSH);
        FillRect(hdc, &bar_rc, b_bar);
        paint_status_text(lv, hdc, &bar_rc);
    }
}

/* Text inset inside the edit control; depends on DPI, so re-applied on changes. */
static void apply_text_margins(LogViewer *lv) {
    if (!lv || !lv->edit_hwnd) return;
    int margin = scale_du(LOG_TEXT_MARGIN_DU, lv->dpi);
    SendMessageW(lv->edit_hwnd, EM_SETMARGINS,
                 EC_LEFTMARGIN | EC_RIGHTMARGIN,
                 MAKELPARAM(margin, margin));
}

static void layout_children(LogViewer *lv) {
    if (!lv || !lv->hwnd || !lv->edit_hwnd) return;

    RECT rc;
    GetClientRect(lv->hwnd, &rc);
    const int pad = scale_du(LOG_PAD_DU, lv->dpi);
    const int bar = scale_du(LOG_BAR_DU, lv->dpi);
    const int gap = scale_du(LOG_GAP_DU, lv->dpi);

    int w = rc.right - 2 * pad;
    int h = rc.bottom - 2 * pad - bar - gap;
    if (w < 1) w = 1;
    if (h < 1) h = 1;

    MoveWindow(lv->edit_hwnd, pad, pad, w, h, TRUE);
    InvalidateRect(lv->hwnd, NULL, FALSE);
}

/* ------------------------------------------------------------------------- */
/* Window procedure                                                           */
/* ------------------------------------------------------------------------- */

static int query_window_dpi(HWND hwnd) {
    typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);
    static PFN_GetDpiForWindow s_get_dpi = NULL;
    static bool s_dpi_resolved = false;
    if (!s_dpi_resolved) {
        s_dpi_resolved = true;
        HMODULE huser = GetModuleHandleW(L"user32.dll");
        if (huser) {
            s_get_dpi = (PFN_GetDpiForWindow)(ULONG_PTR)GetProcAddress(huser, "GetDpiForWindow");
        }
    }
    if (s_get_dpi && hwnd) {
        UINT dpi = s_get_dpi(hwnd);
        if (dpi > 0) return (int)dpi;
    }

    int dpi = 96;
    HDC hdc = GetDC(hwnd);
    if (hdc) {
        int y_dpi = GetDeviceCaps(hdc, LOGPIXELSY);
        if (y_dpi > 0) dpi = y_dpi;
        ReleaseDC(hwnd, hdc);
    }
    return dpi;
}

static LRESULT CALLBACK log_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    LogViewer *lv = (LogViewer *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lparam;
        lv = (LogViewer *)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)lv);
        lv->hwnd = hwnd;
        lv->dpi = query_window_dpi(hwnd);

        /*
         * The "Edit" submenu is destroyed together with its parent, so only the
         * menu bar needs to be tracked for the failure path below. `extra` is
         * deliberately not cleared here: doing so left the popup owned by the
         * still-live bar (a double destroy if it were ever used again) and made
         * the variable look unused to static analysis.
         */
        HMENU menubar = CreateMenu();
        bool menu_attached = false;
        if (menubar) {
            AppendMenuW(menubar, MF_STRING, LOG_BTN_CLEAR_ID,
                        i18n_tr(L"清空日志", L"Clear Log"));
            AppendMenuW(menubar, MF_STRING, LOG_BTN_OPEN_ID,
                        i18n_tr(L"用外部编辑器打开", L"Open in External Editor"));

            HMENU extra = CreatePopupMenu();
            if (extra) {
                AppendMenuW(extra, MF_STRING, LOG_BTN_REFRESH_ID,
                            i18n_tr(L"立即刷新\tF5", L"Refresh\tF5"));
                AppendMenuW(extra, MF_STRING, LOG_BTN_END_ID,
                            i18n_tr(L"跳到最新", L"Jump to Latest"));
                AppendMenuW(extra, MF_SEPARATOR, 0, NULL);
                AppendMenuW(extra, MF_STRING, LOG_BTN_SELECT_ALL_ID,
                            i18n_tr(L"全选\tCtrl+A", L"Select All\tCtrl+A"));
                AppendMenuW(extra, MF_STRING, LOG_BTN_COPY_ID,
                            i18n_tr(L"复制全部", L"Copy All"));
                if (!AppendMenuW(menubar, MF_POPUP, (UINT_PTR)extra, i18n_tr(L"编辑", L"Edit"))) {
                    DestroyMenu(extra);
                }
            }

            if (SetMenu(hwnd, menubar)) {
                menu_attached = true;
            } else {
                DestroyMenu(menubar);
                menubar = NULL;
            }
        }

        RECT rc;
        GetClientRect(hwnd, &rc);
        lv->edit_hwnd = CreateWindowExW(
            0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL |
            ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
            0, 0, rc.right - rc.left, rc.bottom - rc.top, hwnd, NULL, cs->hInstance, NULL);
        if (!lv->edit_hwnd) {
            if (menu_attached) {
                SetMenu(hwnd, NULL);
                DestroyMenu(menubar);
            }
            lv->hwnd = NULL;
            return -1;
        }

        SendMessageW(lv->edit_hwnd, EM_SETLIMITTEXT, LOG_EDIT_LIMIT_CHARS, 0);
        apply_text_margins(lv);

        theme_apply(lv, true);
        layout_children(lv);

        refresh_log_content(lv, true);
        if (lv->log_path[0] != L'\0') {
            SetTimer(hwnd, LOG_REFRESH_TIMER_ID, LOG_REFRESH_INTERVAL_MS, NULL);
        }
        return 0;
    }

    case WM_GETMINMAXINFO: {
        MINMAXINFO *mmi = (MINMAXINFO *)lparam;
        int dpi = (lv && lv->dpi > 0) ? lv->dpi : 96;
        mmi->ptMinTrackSize.x = scale_du(LOG_MIN_W_DU, dpi);
        mmi->ptMinTrackSize.y = scale_du(LOG_MIN_H_DU, dpi);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        if (lv) paint_frame(lv, hdc, &ps.rcPaint);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CTLCOLORSTATIC:
        if (lv && (HWND)lparam == lv->edit_hwnd) {
            HDC hdc = (HDC)wparam;
            SetTextColor(hdc, lv->theme.edit_text);
            SetBkColor(hdc, lv->theme.edit_bg);
            return (LRESULT)(lv->brush_edit ? lv->brush_edit : (HBRUSH)GetStockObject(WHITE_BRUSH));
        }
        break;

    case WM_DPICHANGED:
        if (lv) {
            lv->dpi = (int)HIWORD(wparam);
            theme_apply(lv, false);
            apply_text_margins(lv);
            const RECT *suggested = (const RECT *)lparam;
            if (suggested) {
                RECT before, after;
                GetClientRect(hwnd, &before);
                SetWindowPos(hwnd, NULL,
                             suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                GetClientRect(hwnd, &after);
                if (before.right == after.right && before.bottom == after.bottom) {
                    layout_children(lv);
                }
            } else {
                layout_children(lv);
            }
        }
        return 0;

    case WM_SIZE:
        if (lv) {
            if (wparam == SIZE_MINIMIZED) {
                lv->was_minimized = true;
                KillTimer(hwnd, LOG_REFRESH_TIMER_ID);
                if (lv->owner_hwnd && IsWindow(lv->owner_hwnd)) {
                    PostMessageW(lv->owner_hwnd, WM_APP_LOG_CLOSED, 0, 0);
                }
            } else {
                layout_children(lv);
                if (lv->was_minimized) {
                    lv->was_minimized = false;
                    bool full = lv->needs_full_reload;
                    lv->needs_full_reload = false;
                    refresh_log_content(lv, full);
                    if (full) {
                        invalidate_status(lv);
                    }
                    if (lv->log_path[0] != L'\0') {
                        SetTimer(hwnd, LOG_REFRESH_TIMER_ID, LOG_REFRESH_INTERVAL_MS, NULL);
                    }
                }
            }
        }
        return 0;

    case WM_TIMER:
        if (wparam == LOG_REFRESH_TIMER_ID && lv && !IsIconic(hwnd) && IsWindowVisible(hwnd)) {
            refresh_log_content(lv, false);
            if (lv->has_real_content && lv->edit_hwnd) {
                bool following = edit_is_following(lv->edit_hwnd);
                if (following != lv->follow) {
                    lv->follow = following;
                    invalidate_status(lv);
                }
            }
        }
        return 0;

    case WM_SETTINGCHANGE:
        /* Windows broadcasts "ImmersiveColorSet" when the user flips light/dark
           mode; follow it live instead of waiting for the window to be reopened. */
        if (lv && wparam == 0 && lparam && _wcsicmp((LPCWSTR)lparam, L"ImmersiveColorSet") == 0) {
            theme_apply(lv, false);
        }
        break;

    case WM_SYSCOLORCHANGE:
    case WM_THEMECHANGED:
        if (lv) {
            theme_apply(lv, true);
        }
        return 0;

    case WM_INITMENU: {
        /* Top-level menu bar items (Clear Log, Open in External Editor) live
           directly on the bar, not inside a submenu, so WM_INITMENU is what
           runs before they are activated. */
        if (!lv) return 0;
        sync_menu_state(lv, win_file_exists(lv->log_path));
        return 0;
    }

    case WM_COMMAND:
        if (!lv) return 0;
        if ((HWND)lparam == lv->edit_hwnd && HIWORD(wparam) == EN_VSCROLL) {
            /* Keep the "following / paused" indicator in sync with the scrollbar. */
            if (lv->has_real_content) {
                bool following = edit_is_following(lv->edit_hwnd);
                if (following != lv->follow) {
                    lv->follow = following;
                    invalidate_status(lv);
                }
            }
            return 0;
        }
        switch (LOWORD(wparam)) {
        case LOG_BTN_CLEAR_ID:
            if (!log_viewer_clear_file(lv, lv->log_path)) {
                MessageBeep(MB_ICONWARNING);
            }
            break;
        case LOG_BTN_OPEN_ID:
            if (!win_file_exists(lv->log_path) || !shell_open_text_file(lv->log_path)) {
                MessageBeep(MB_ICONWARNING);
            }
            break;
        case LOG_BTN_END_ID: {
            int end_len = GetWindowTextLengthW(lv->edit_hwnd);
            SendMessageW(lv->edit_hwnd, EM_SETSEL, end_len, end_len);
            SendMessageW(lv->edit_hwnd, EM_SCROLLCARET, 0, 0);
            SetFocus(lv->edit_hwnd);
            lv->follow = true;
            invalidate_status(lv);
            break;
        }
        case LOG_BTN_REFRESH_ID:
            refresh_log_content(lv, false);
            invalidate_status(lv);
            break;
        case LOG_BTN_SELECT_ALL_ID:
            if (lv->edit_hwnd && lv->has_real_content) {
                SendMessageW(lv->edit_hwnd, EM_SETSEL, 0, -1);
                SetFocus(lv->edit_hwnd);
                bool following = edit_is_following(lv->edit_hwnd);
                if (following != lv->follow) {
                    lv->follow = following;
                    invalidate_status(lv);
                }
            }
            break;
        case LOG_BTN_COPY_ID: {
            /* 防止在空日志/未生成日志的占位提示下误覆盖用户剪贴板。 */
            if (!lv->has_real_content) break;
            DWORD sel_s = 0, sel_e = 0;
            SendMessageW(lv->edit_hwnd, EM_GETSEL, (WPARAM)&sel_s, (LPARAM)&sel_e);
            int first_vis = (int)SendMessageW(lv->edit_hwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
            DWORD clip_seq = GetClipboardSequenceNumber();
            SendMessageW(lv->edit_hwnd, WM_SETREDRAW, FALSE, 0);
            SendMessageW(lv->edit_hwnd, EM_SETSEL, 0, -1);
            SendMessageW(lv->edit_hwnd, WM_COPY, 0, 0);
            if (GetClipboardSequenceNumber() == clip_seq) {
                MessageBeep(MB_ICONWARNING);
            }
            SendMessageW(lv->edit_hwnd, EM_SETSEL, sel_s, sel_e);
            int cur_vis = (int)SendMessageW(lv->edit_hwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
            if (cur_vis != first_vis) {
                SendMessageW(lv->edit_hwnd, EM_LINESCROLL, 0, (LPARAM)(first_vis - cur_vis));
            }
            SendMessageW(lv->edit_hwnd, WM_SETREDRAW, TRUE, 0);
            RedrawWindow(lv->edit_hwnd, NULL, NULL, RDW_INVALIDATE | RDW_FRAME);
            break;
        }
        }
        return 0;

    case WM_SETFOCUS:
        if (lv && lv->edit_hwnd) SetFocus(lv->edit_hwnd);
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, LOG_REFRESH_TIMER_ID);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (lv) {
            HWND owner = lv->owner_hwnd;
            if (lv->edit_hwnd) {
                /* Kept in memory only: the program stays portable, nothing is written.
                   Use GetWindowRect when normal (exact screen coords); when minimized
                   or maximized, convert rcNormalPosition from workspace to screen coords
                   so top/left taskbars do not cause the window to drift on reopen. */
                if (!IsIconic(hwnd) && !IsZoomed(hwnd)) {
                    if (GetWindowRect(hwnd, &lv->last_rect)) {
                        lv->has_rect = true;
                    }
                } else {
                    WINDOWPLACEMENT wp;
                    wp.length = sizeof(wp);
                    if (GetWindowPlacement(hwnd, &wp)) {
                        /* rcNormalPosition uses workspace coords relative to the primary
                           monitor's work area origin, independent of the minimized pos. */
                        RECT work;
                        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
                            OffsetRect(&wp.rcNormalPosition, (int)work.left, (int)work.top);
                        }
                        lv->last_rect = wp.rcNormalPosition;
                        lv->has_rect = true;
                    }
                }
                /* Detach custom HFONT before deleting it so the child EDIT never
                   holds a dangling font handle during teardown. */
                SendMessageW(lv->edit_hwnd, WM_SETFONT, 0, FALSE);
            }
            theme_release(lv);
            lv->edit_hwnd = NULL;
            lv->hwnd = NULL;
            reset_viewer_state(lv);
            if (owner && IsWindow(owner)) {
                PostMessageW(owner, WM_APP_LOG_CLOSED, 0, 0);
            }
        }
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                 */
/* ------------------------------------------------------------------------- */

static void format_log_window_title(const WCHAR *log_path, WCHAR *out, size_t cap) {
    if (log_path && log_path[0] != L'\0') {
        const WCHAR *slash = wcsrchr(log_path, L'\\');
        const WCHAR *base = (slash && slash[1] != L'\0') ? (slash + 1) : log_path;
        _snwprintf(out, cap, L"%ls · %ls",
                   i18n_tr(L"Aria2 运行日志", L"Aria2 Log"), base);
    } else {
        _snwprintf(out, cap, L"%ls", i18n_tr(L"Aria2 运行日志", L"Aria2 Log"));
    }
    out[cap - 1] = L'\0';
}

static void log_viewer_open(LogViewer *lv, HWND owner_hwnd, HINSTANCE hinst, const WCHAR *log_path) {
    if (!lv || !log_path) return;

    /* Only reached through log_viewer_toggle(), i.e. when no window exists:
       every open starts from a clean read cache (see reset_read_cache below). */
    lv->owner_hwnd = owner_hwnd;
    wcsncpy(lv->log_path, log_path, MAX_PATH - 1);
    lv->log_path[MAX_PATH - 1] = L'\0';

    if (!g_class_registered) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = log_wnd_proc;
        wc.hInstance = hinst;
        wc.hIcon = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                     GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON),
                                     LR_SHARED);
        wc.hIconSm = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                       GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                                       LR_SHARED);
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        wc.hbrBackground = NULL; /* painted in WM_PAINT */
        wc.lpszClassName = LOG_VIEWER_CLASS;
        if (!RegisterClassExW(&wc)) {
            return;
        }
        g_class_registered = true;
    }

    reset_viewer_state(lv);

    int dpi = query_window_dpi(NULL);
    int w = MulDiv(860, dpi, 96);
    int h = MulDiv(500, dpi, 96);
    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;

    /* Reuse the geometry from the previous open of this session. */
    if (lv->has_rect) {
        RECT last = lv->last_rect;
        int last_w = last.right - last.left;
        int last_h = last.bottom - last.top;
        /* Check against 96-DPI minimums so a window closed on a 100% secondary
           monitor is not rejected when the primary monitor is at 200% DPI. */
        if (last_w >= LOG_MIN_W_DU && last_h >= LOG_MIN_H_DU &&
            MonitorFromRect(&last, MONITOR_DEFAULTTONULL) != NULL) {
            x = last.left;
            y = last.top;
            w = last_w;
            h = last_h;
        }
    }

    WCHAR title[MAX_PATH + 32];
    format_log_window_title(lv->log_path, title, sizeof(title) / sizeof(WCHAR));
    HWND hwnd = CreateWindowExW(
        0, LOG_VIEWER_CLASS,
        title,
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        x, y, w, h,
        NULL, NULL, hinst, lv);
    if (hwnd) {
        ShowWindow(hwnd, SW_SHOWNORMAL);
        UpdateWindow(hwnd);
        SetForegroundWindow(hwnd);
    }
}

void log_viewer_close(LogViewer *lv) {
    if (lv && lv->hwnd && IsWindow(lv->hwnd)) {
        DestroyWindow(lv->hwnd);
    }
}

void log_viewer_toggle(LogViewer *lv, HWND owner_hwnd, HINSTANCE hinst, const WCHAR *log_path) {
    if (log_viewer_is_open(lv)) {
        log_viewer_close(lv);
    } else {
        log_viewer_open(lv, owner_hwnd, hinst, log_path);
    }
}

void log_viewer_restore_or_toggle(LogViewer *lv, HWND owner_hwnd, HINSTANCE hinst, const WCHAR *log_path) {
    if (log_viewer_is_open(lv)) {
        if (IsIconic(lv->hwnd)) {
            ShowWindow(lv->hwnd, SW_RESTORE);
            SetForegroundWindow(lv->hwnd);
        } else {
            log_viewer_close(lv);
        }
    } else {
        log_viewer_open(lv, owner_hwnd, hinst, log_path);
    }
}

void log_viewer_set_path(LogViewer *lv, const WCHAR *log_path) {
    if (!lv || !log_path || !log_viewer_is_open(lv)) return;
    if (_wcsicmp(lv->log_path, log_path) == 0) return;

    wcsncpy(lv->log_path, log_path, MAX_PATH - 1);
    lv->log_path[MAX_PATH - 1] = L'\0';
    WCHAR title[MAX_PATH + 32];
    format_log_window_title(lv->log_path, title, sizeof(title) / sizeof(WCHAR));
    SetWindowTextW(lv->hwnd, title);
    bool minimized = (IsIconic(lv->hwnd) != FALSE);
    reset_viewer_state(lv);
    lv->was_minimized = minimized;
    if (lv->log_path[0] == L'\0') {
        KillTimer(lv->hwnd, LOG_REFRESH_TIMER_ID);
    } else if (!minimized) {
        SetTimer(lv->hwnd, LOG_REFRESH_TIMER_ID, LOG_REFRESH_INTERVAL_MS, NULL);
    }
    if (!minimized) {
        refresh_log_content(lv, true);
        invalidate_status(lv);
    } else {
        lv->needs_full_reload = true;
    }
}

bool log_viewer_clear_file(LogViewer *lv, const WCHAR *log_path) {
    if (!log_path || !*log_path) return false;
    HANDLE hfile = CreateFileW(log_path, GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hfile == INVALID_HANDLE_VALUE) return false;

    bool ok = (SetEndOfFile(hfile) != 0);
    BY_HANDLE_FILE_INFORMATION cleared_finfo;
    memset(&cleared_finfo, 0, sizeof(cleared_finfo));
    bool have_finfo = false;
    if (ok && GetFileInformationByHandle(hfile, &cleared_finfo)) {
        have_finfo = true;
    }
    CloseHandle(hfile);

    if (ok && lv && lv->edit_hwnd && _wcsicmp(lv->log_path, log_path) == 0) {
        reset_read_cache(lv);
        lv->needs_full_reload = false;
        if (have_finfo) {
            lv->last_mtime = cleared_finfo.ftLastWriteTime;
            store_file_id(lv, &cleared_finfo);
        }
        reset_placeholder(lv, i18n_tr(L"（日志已清空）", L"(Log cleared)"));
        invalidate_status(lv);
    }
    return ok;
}

bool log_viewer_is_open(const LogViewer *lv) {
    return lv && lv->hwnd && IsWindow(lv->hwnd);
}

bool log_viewer_is_active(const LogViewer *lv) {
    return log_viewer_is_open(lv) && !IsIconic(lv->hwnd);
}

bool log_viewer_handle_message(LogViewer *lv, const MSG *msg) {
    if (!lv || !msg || !log_viewer_is_open(lv)) return false;
    if (msg->message != WM_KEYDOWN) return false;
    if (msg->hwnd != lv->hwnd && msg->hwnd != lv->edit_hwnd) return false;

    if (msg->wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000) != 0 &&
        (GetKeyState(VK_MENU) & 0x8000) == 0 &&
        (GetKeyState(VK_SHIFT) & 0x8000) == 0) {
        if (lv->edit_hwnd && lv->has_real_content) {
            SendMessageW(lv->edit_hwnd, EM_SETSEL, 0, -1);
            bool following = edit_is_following(lv->edit_hwnd);
            if (following != lv->follow) {
                lv->follow = following;
                invalidate_status(lv);
            }
            return true;
        }
    } else if (msg->wParam == VK_ESCAPE) {
        PostMessageW(lv->hwnd, WM_CLOSE, 0, 0);
        return true;
    } else if (msg->wParam == VK_F5) {
        refresh_log_content(lv, false);
        invalidate_status(lv);
        return true;
    }
    return false;
}
