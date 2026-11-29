#include "log_viewer.h"
#include "i18n.h"
#include "resource.h"
#include "shell_open.h"
#include "sys_dll.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_VIEWER_CLASS        L"Aria2ManagerLogWnd"
#define LOG_TAIL_MAX_BYTES      (64 * 1024)
/* The edit control's limit counts characters (WCHARs), not bytes, so the
   buffer is sized in characters: 256 K chars is 256 KB of ASCII text. */
#define LOG_EDIT_LIMIT_CHARS    (256 * 1024)
#define LOG_TRIM_THRESHOLD      (96 * 1024)
/*
 * Worst-case per-line growth when a chunk is rendered. format_line_prefix
 * emits '[' + at most LOG_PREFIX_MAX_DIGITS digits + ']' + ' ', and a bare LF
 * becomes CRLF for one more character. The static assertion below keeps the two
 * constants in step: under-sizing this would let the render buffer overflow.
 */
#define LOG_PREFIX_MAX_DIGITS   10
#define LOG_LINE_OVERHEAD_W     (LOG_PREFIX_MAX_DIGITS + 4)
#define LOG_TAIL_HASH_BYTES     64U
#define LOG_REFRESH_TIMER_ID    101
#define LOG_REFRESH_INTERVAL_MS 1000
#define LOG_BTN_CLEAR_ID        3001
#define LOG_BTN_OPEN_ID         3002
#define LOG_BTN_END_ID          3003
#define LOG_BTN_COPY_ID         3004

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

/* Best effort: ask DWM for a dark title bar (Win10 1809+ / Win11). */
static void apply_title_theme(HWND hwnd, bool dark) {
    HMODULE hdwm = aria2_load_system_dll(L"dwmapi.dll");
    if (!hdwm) return;

    typedef HRESULT (WINAPI *PFN_DwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);
    PFN_DwmSetWindowAttribute set_attr =
        (PFN_DwmSetWindowAttribute)(ULONG_PTR)GetProcAddress(hdwm, "DwmSetWindowAttribute");
    if (set_attr) {
        BOOL on = dark ? TRUE : FALSE;
        /* 20 = DWMWA_USE_IMMERSIVE_DARK_MODE, 19 = the pre-20H1 attribute id */
        if (FAILED(set_attr(hwnd, 20, &on, sizeof(on)))) {
            set_attr(hwnd, 19, &on, sizeof(on));
        }
    }
    FreeLibrary(hdwm);
}

/* Best effort: themed scrollbar (uxtheme is already resident in most sessions). */
static void apply_edit_theme(HWND edit, bool dark) {
    HMODULE hux = aria2_load_system_dll(L"uxtheme.dll");
    if (!hux) return;
    typedef HRESULT (WINAPI *PFN_SetWindowTheme)(HWND, LPCWSTR, LPCWSTR);
    PFN_SetWindowTheme set_theme = (PFN_SetWindowTheme)(ULONG_PTR)GetProcAddress(hux, "SetWindowTheme");
    if (set_theme) {
        set_theme(edit, dark ? L"DarkMode_Explorer" : L"Explorer", NULL);
    }
    FreeLibrary(hux);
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
}

/*
 * Build the new GDI objects first, install them, and only then delete the old
 * ones: the edit control keeps using lv->font until WM_SETFONT is processed, so
 * deleting it up front would leave a dangling handle for that window.
 */
static void theme_apply(LogViewer *lv) {
    theme_resolve(&lv->theme);

    HBRUSH new_edit  = CreateSolidBrush(lv->theme.edit_bg);
    HBRUSH new_win   = CreateSolidBrush(lv->theme.win_bg);
    HBRUSH new_bar   = CreateSolidBrush(lv->theme.bar_bg);
    HBRUSH new_frame = CreateSolidBrush(lv->theme.frame);
    HFONT  new_font  = create_font(L"Consolas", 10, FW_NORMAL, lv->dpi, true);
    HFONT  new_ui    = create_font(L"Segoe UI", 9, FW_NORMAL, lv->dpi, false);

    if (lv->edit_hwnd && new_font) {
        SendMessageW(lv->edit_hwnd, WM_SETFONT, (WPARAM)new_font, TRUE);
    }
    if (lv->edit_hwnd) {
        apply_edit_theme(lv->edit_hwnd, lv->theme.dark);
    }

    iswap_brush(&lv->brush_edit, new_edit);
    iswap_brush(&lv->brush_win, new_win);
    iswap_brush(&lv->brush_bar, new_bar);
    iswap_brush(&lv->brush_frame, new_frame);
    iswap_font(&lv->font, new_font);
    iswap_font(&lv->font_ui, new_ui);

    if (lv->hwnd) {
        apply_title_theme(lv->hwnd, lv->theme.dark);
        InvalidateRect(lv->hwnd, NULL, TRUE);
    }
}

/* ------------------------------------------------------------------------- */
/* Small formatters (no CRT per line)                                         */
/* ------------------------------------------------------------------------- */

static uint64_t fnv1a_64(const char *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= (unsigned char)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* "[0001] " - runs once per rendered line, so keep it allocation/CRT free. */
static size_t format_line_prefix(WCHAR *dst, unsigned int line_num) {
    WCHAR digits[LOG_PREFIX_MAX_DIGITS];
    int n = 0;
    unsigned int v = line_num;

    do {
        digits[n++] = (WCHAR)(L'0' + (v % 10U));
        v /= 10U;
    } while (v != 0U && n < LOG_PREFIX_MAX_DIGITS);
    while (n < 4) {
        digits[n++] = L'0';
    }

    size_t o = 0;
    dst[o++] = L'[';
    while (n > 0) {
        dst[o++] = digits[--n];
    }
    dst[o++] = L']';
    dst[o++] = L' ';
    dst[o] = L'\0';
    return o;
}

static void format_bytes(WCHAR *buf, size_t cap, uint64_t bytes) {
    if (!buf || cap == 0) return;
    if (bytes < 1024ULL) {
        _snwprintf(buf, cap, L"%llu B", (unsigned long long)bytes);
    } else if (bytes < 1024ULL * 1024ULL) {
        _snwprintf(buf, cap, L"%llu.%llu KB",
                   (unsigned long long)(bytes / 1024ULL),
                   (unsigned long long)((bytes % 1024ULL) * 10ULL / 1024ULL));
    } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
        _snwprintf(buf, cap, L"%llu.%llu MB",
                   (unsigned long long)(bytes / (1024ULL * 1024ULL)),
                   (unsigned long long)((bytes >> 10) % 1024ULL * 10ULL / 1024ULL));
    } else {
        _snwprintf(buf, cap, L"%llu.%llu GB",
                   (unsigned long long)(bytes / (1024ULL * 1024ULL * 1024ULL)),
                   (unsigned long long)((bytes >> 20) % 1024ULL * 10ULL / 1024ULL));
    }
    buf[cap - 1] = L'\0';
}

/* ------------------------------------------------------------------------- */
/* Log tail engine                                                            */
/* ------------------------------------------------------------------------- */

static size_t trim_incomplete_utf8_tail(const char *buf, size_t len) {
    if (len <= 3) return len;
    size_t back = 0;
    while (back < 3 && back < len) {
        unsigned char c = (unsigned char)buf[len - 1 - back];
        if ((c & 0x80) == 0) {
            return len;
        }
        if ((c & 0xC0) != 0x80) {
            size_t expected = 1;
            if ((c & 0xE0) == 0xC0) expected = 2;
            else if ((c & 0xF0) == 0xE0) expected = 3;
            else if ((c & 0xF8) == 0xF0) expected = 4;
            else return len;

            size_t actual = back + 1;
            return (actual < expected) ? (len - actual) : len;
        }
        back++;
    }
    return len;
}

static void reset_placeholder(LogViewer *lv, const WCHAR *placeholder) {
    lv->line_num = 1;
    lv->at_line_start = true;
    lv->has_real_content = false;
    lv->follow = true;
    SetWindowTextW(lv->edit_hwnd, placeholder);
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
 * Drop whole leading lines until the text plus its per-line decoration fits
 * `budget` characters. Callers pass a text that starts at a line boundary, so
 * the result never splits a codepoint or a line.
 */
static void trim_head_to_budget(const WCHAR **text, size_t *len, size_t budget) {
    size_t lines = 1;
    for (size_t i = 0; i < *len; ++i) {
        if ((*text)[i] == L'\n') lines++;
    }

    while (*len > 0) {
        if (*len + lines * LOG_LINE_OVERHEAD_W + 1 <= budget) break;

        const WCHAR *nl = NULL;
        for (size_t i = 0; i < *len; ++i) {
            if ((*text)[i] == L'\n') {
                nl = *text + i + 1;
                break;
            }
        }
        if (!nl) {
            /* One over-long line with no break: nothing whole can be kept. */
            *text += *len;
            *len = 0;
            break;
        }
        *len -= (size_t)(nl - *text);
        *text = nl;
        lines--;
    }
}

static void convert_and_render_log(LogViewer *lv, const char *utf8, size_t len, bool append) {
    if (!lv || !lv->edit_hwnd) return;
    if (len == 0) {
        if (!append) {
            reset_placeholder(lv, i18n_tr(L"（aria2.log 当前为空）", L"(aria2.log is currently empty)"));
            invalidate_status(lv);
        }
        return;
    }

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, NULL, 0);
    if (wlen <= 0) return;

    WCHAR stack_wbuf[512];
    WCHAR stack_norm[1024];
    bool heap_wbuf = ((size_t)wlen + 1 > sizeof(stack_wbuf) / sizeof(WCHAR));
    WCHAR *wbuf = heap_wbuf ? (WCHAR *)malloc(((size_t)wlen + 1) * sizeof(WCHAR)) : stack_wbuf;
    if (!wbuf) return;

    MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, wbuf, wlen);
    wbuf[wlen] = L'\0';

    bool do_append = append && lv->has_real_content;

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

        int cur_len = GetWindowTextLengthW(lv->edit_hwnd);
        if ((long long)cur_len + (long long)wlen > LOG_TRIM_THRESHOLD) {
            /* Redraw stays off until the append below finishes: re-enabling it
               here would repaint the half-updated control and then repaint again
               once the new lines land. */
            SendMessageW(lv->edit_hwnd, WM_SETREDRAW, FALSE, 0);
            frozen = true;
            while (cur_len > 0 && ((long long)cur_len + (long long)wlen) > LOG_TRIM_THRESHOLD) {
                int cut_line = (int)SendMessageW(lv->edit_hwnd, EM_LINEFROMCHAR, (WPARAM)(cur_len / 2), 0);
                int cut_idx = (int)SendMessageW(lv->edit_hwnd, EM_LINEINDEX, (WPARAM)(cut_line + 1), 0);
                int cut_lines = cut_line + 1;
                if (cut_idx <= 0) {
                    cut_idx = (int)SendMessageW(lv->edit_hwnd, EM_LINEINDEX, (WPARAM)cut_line, 0);
                    cut_lines = cut_line;
                }
                if (cut_idx <= 0) {
                    /* One unbreakable line: fall back to a character cut so the
                       control stays bounded instead of dropping the new lines. */
                    cut_idx = cur_len / 2;
                    cut_lines = 0;
                    if (cut_idx <= 0) break;
                }
                SendMessageW(lv->edit_hwnd, EM_SETSEL, 0, cut_idx);
                SendMessageW(lv->edit_hwnd, EM_REPLACESEL, FALSE, (LPARAM)L"");
                cur_len = GetWindowTextLengthW(lv->edit_hwnd);
                trimmed_chars += cut_idx;
                trimmed_lines += cut_lines;
            }
        }
    }

    /* Never hand the control more than it will keep: it drops the overflow. */
    size_t budget = LOG_EDIT_LIMIT_CHARS - 1;
    if (do_append) {
        int cur_len = GetWindowTextLengthW(lv->edit_hwnd);
        budget = ((size_t)cur_len < budget) ? (budget - (size_t)cur_len) : 0;
    }

    const WCHAR *head = wbuf;
    size_t head_len = (size_t)wlen;
    trim_head_to_budget(&head, &head_len, budget);

    size_t nl_count = 1;
    for (size_t i = 0; i < head_len; ++i) {
        if (head[i] == L'\n') nl_count++;
    }

    size_t norm_cap = head_len + nl_count * LOG_LINE_OVERHEAD_W + 32;
    bool heap_norm = (norm_cap > sizeof(stack_norm) / sizeof(WCHAR));
    WCHAR *norm = heap_norm ? (WCHAR *)malloc(norm_cap * sizeof(WCHAR)) : stack_norm;

    if (norm) {
        if (!do_append) {
            /* The prefix is a display counter, not a file offset: dropped lines
               were never shown, so the first visible one is line 1 again. */
            lv->line_num = 1;
            lv->at_line_start = true;
        }

        /*
         * norm_cap is sized from a worst-case constant, but the loop below also
         * stops on the real capacity: a future change to the prefix format must
         * not be able to turn this into a heap overflow.
         */
        size_t o = 0;
        for (size_t i = 0; i < head_len; ++i) {
            WCHAR ch = head[i];
            if (ch == L'\r') {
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
                    o += format_line_prefix(norm + o, lv->line_num++);
                    lv->at_line_start = false;
                }
                if (o + 1 >= norm_cap) break;
                norm[o++] = ch;
            }
        }
        norm[o] = L'\0';

        if (!do_append) {
            /* Full replacement: freeze, then let the control invalidate itself. */
            SendMessageW(lv->edit_hwnd, WM_SETREDRAW, FALSE, 0);
            SetWindowTextW(lv->edit_hwnd, norm);
            int end_len = GetWindowTextLengthW(lv->edit_hwnd);
            SendMessageW(lv->edit_hwnd, EM_SETSEL, end_len, end_len);
            SendMessageW(lv->edit_hwnd, EM_SCROLLCARET, 0, 0);
            SendMessageW(lv->edit_hwnd, WM_SETREDRAW, TRUE, 0);
            lv->follow = true;
        } else {
            int cur_len = GetWindowTextLengthW(lv->edit_hwnd);

            /* Only freeze (and repaint in one go) when the view actually shifts. */
            if (!auto_follow && !frozen) {
                SendMessageW(lv->edit_hwnd, WM_SETREDRAW, FALSE, 0);
                frozen = true;
            }

            SendMessageW(lv->edit_hwnd, EM_SETSEL, cur_len, cur_len);
            if (o > 0) {
                SendMessageW(lv->edit_hwnd, EM_REPLACESEL, FALSE, (LPARAM)norm);
            }

            if (auto_follow) {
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
            }
            lv->follow = auto_follow;
        }

        lv->has_real_content = true;
        invalidate_status(lv);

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
    if (fsize <= 0 || lv->tail_hash_len == 0) return false;
    DWORD sample_len = (fsize >= (LONGLONG)LOG_TAIL_HASH_BYTES) ? LOG_TAIL_HASH_BYTES : (DWORD)fsize;
    if (sample_len != lv->tail_hash_len) return false;

    LARGE_INTEGER pos;
    pos.QuadPart = fsize - (LONGLONG)sample_len;
    if (!SetFilePointerEx(hfile, pos, NULL, FILE_BEGIN)) return false;

    char sample[LOG_TAIL_HASH_BYTES];
    DWORD rb = 0;
    if (!ReadFile(hfile, sample, sample_len, &rb, NULL) || rb != sample_len) return false;
    return fnv1a_64(sample, rb) == lv->tail_hash;
}

static void refresh_log_content(LogViewer *lv, bool initial_load) {
    if (!lv || !lv->edit_hwnd) return;

    bool mtime_changed_same_size = false;
    if (!initial_load) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExW(lv->log_path, GetFileExInfoStandard, &fad)) {
            DWORD err = GetLastError();
            if (lv->has_real_content && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) {
                lv->last_offset.QuadPart = 0;
                lv->last_mtime.dwLowDateTime = 0;
                lv->last_mtime.dwHighDateTime = 0;
                lv->tail_hash = 0;
                lv->tail_hash_len = 0;
                lv->have_creation = false;
                lv->file_bytes = 0;
                reset_placeholder(lv, i18n_tr(L"（尚未生成 aria2.log 文件，请确认 aria2c 已启动）",
                                              L"(aria2.log not found yet; make sure aria2c is running)"));
                invalidate_status(lv);
            }
            return;
        }
        LARGE_INTEGER meta_size;
        meta_size.HighPart = (LONG)fad.nFileSizeHigh;
        meta_size.LowPart = fad.nFileSizeLow;
        lv->file_bytes = (uint64_t)meta_size.QuadPart;
        bool same_mtime = (fad.ftLastWriteTime.dwLowDateTime == lv->last_mtime.dwLowDateTime &&
                           fad.ftLastWriteTime.dwHighDateTime == lv->last_mtime.dwHighDateTime);
        if (meta_size.QuadPart == lv->last_offset.QuadPart) {
            if (same_mtime) {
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
            reset_placeholder(lv, i18n_tr(L"（尚未生成 aria2.log 文件，请确认 aria2c 已启动）",
                                          L"(aria2.log not found yet; make sure aria2c is running)"));
            lv->last_offset.QuadPart = 0;
            lv->last_mtime.dwLowDateTime = 0;
            lv->last_mtime.dwHighDateTime = 0;
            lv->tail_hash = 0;
            lv->tail_hash_len = 0;
            lv->have_creation = false;
            lv->file_bytes = 0;
        }
        return;
    }

    BY_HANDLE_FILE_INFORMATION finfo;
    if (!GetFileInformationByHandle(hfile, &finfo)) {
        CloseHandle(hfile);
        return;
    }

    FILETIME cur_mtime = finfo.ftLastWriteTime;
    LARGE_INTEGER fsize;
    fsize.HighPart = (LONG)finfo.nFileSizeHigh;
    fsize.LowPart = finfo.nFileSizeLow;
    lv->file_bytes = (uint64_t)fsize.QuadPart;

    /* A rotated log is a different file with the same name: without this check a
       replacement that is already larger than the old offset would be appended
       mid-line and render a garbage fragment. */
    bool recreated = lv->have_creation &&
                     (finfo.ftCreationTime.dwLowDateTime != lv->last_creation.dwLowDateTime ||
                      finfo.ftCreationTime.dwHighDateTime != lv->last_creation.dwHighDateTime);
    lv->last_creation = finfo.ftCreationTime;
    lv->have_creation = true;

    /* Guard against NTFS delayed mtime flush when file size & tail bytes did not change */
    if (!initial_load && mtime_changed_same_size && fsize.QuadPart == lv->last_offset.QuadPart) {
        if (fsize.QuadPart == 0 || verify_tail_unchanged(hfile, fsize.QuadPart, lv)) {
            lv->last_mtime = cur_mtime;
            CloseHandle(hfile);
            return;
        }
    }

    bool full_reload = initial_load || mtime_changed_same_size || recreated ||
                       (fsize.QuadPart < lv->last_offset.QuadPart);
    LARGE_INTEGER start_pos;
    if (full_reload) {
        start_pos.QuadPart = (fsize.QuadPart > LOG_TAIL_MAX_BYTES)
                                 ? (fsize.QuadPart - LOG_TAIL_MAX_BYTES)
                                 : 0;
    } else if (fsize.QuadPart == lv->last_offset.QuadPart) {
        lv->last_mtime = cur_mtime;
        CloseHandle(hfile);
        return;
    } else {
        start_pos = lv->last_offset;
    }

    LONGLONG to_read = fsize.QuadPart - start_pos.QuadPart;
    if (to_read > LOG_TAIL_MAX_BYTES) {
        start_pos.QuadPart = fsize.QuadPart - LOG_TAIL_MAX_BYTES;
        to_read = LOG_TAIL_MAX_BYTES;
        full_reload = true;
    }

    if (to_read == 0) {
        lv->last_offset = fsize;
        lv->last_mtime = cur_mtime;
        lv->tail_hash = 0;
        lv->tail_hash_len = 0;
        CloseHandle(hfile);
        if (full_reload) {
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
            if (ReadFile(hfile, buf, (DWORD)to_read, &bytes_read, NULL)) {
                size_t valid_bytes = trim_incomplete_utf8_tail(buf, bytes_read);
                buf[valid_bytes] = '\0';
                const char *text = buf;
                size_t text_len = valid_bytes;

                if (full_reload) {
                    if (start_pos.QuadPart == 0 && text_len >= 3 &&
                        (unsigned char)text[0] == 0xEF &&
                        (unsigned char)text[1] == 0xBB &&
                        (unsigned char)text[2] == 0xBF) {
                        text += 3;
                        text_len -= 3;
                    } else if (start_pos.QuadPart > 0) {
                        const char *nl = (const char *)memchr(text, '\n', text_len);
                        if (nl) {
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
                if (text_len > 0 || full_reload) {
                    convert_and_render_log(lv, text, text_len, !full_reload);
                }

                lv->last_offset.QuadPart = start_pos.QuadPart + (LONGLONG)valid_bytes;
                lv->last_mtime = cur_mtime;
                if (valid_bytes > 0) {
                    DWORD tail_len = (valid_bytes >= LOG_TAIL_HASH_BYTES) ? LOG_TAIL_HASH_BYTES : (DWORD)valid_bytes;
                    lv->tail_hash = fnv1a_64(buf + (valid_bytes - tail_len), tail_len);
                    lv->tail_hash_len = tail_len;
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
    WCHAR left[MAX_PATH + 1];
    WCHAR right[128];

    const WCHAR *name = (lv->log_path[0] != L'\0')
                            ? lv->log_path
                            : i18n_tr(L"（未打开日志文件）", L"(no log file)");
    wcsncpy(left, name, MAX_PATH);
    left[MAX_PATH] = L'\0';

    WCHAR size_txt[32];
    format_bytes(size_txt, 32, lv->file_bytes);

    unsigned int lines = lv->has_real_content ? (lv->line_num - 1U) : 0U;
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
        DrawTextW(hdc, left, -1, &left_rc, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    }

    SelectObject(hdc, old_font);
    SetBkMode(hdc, old_mode);
}

static void paint_frame(LogViewer *lv, HDC hdc) {
    RECT rc;
    GetClientRect(lv->hwnd, &rc);

    FillRect(hdc, &rc, lv->brush_win);

    const int pad = scale_du(LOG_PAD_DU, lv->dpi);
    const int bar = scale_du(LOG_BAR_DU, lv->dpi);

    const int gap = scale_du(LOG_GAP_DU, lv->dpi);
    const int edit_bottom = rc.bottom - pad - bar - gap;

    RECT border = { pad - 1, pad - 1, rc.right - pad + 1, edit_bottom + 1 };
    if (border.right > border.left && border.bottom > border.top) {
        FrameRect(hdc, &border, lv->brush_frame);
    }

    RECT bar_rc = { pad, rc.bottom - pad - bar, rc.right - pad, rc.bottom - pad };
    if (bar_rc.bottom > bar_rc.top && bar_rc.right > bar_rc.left) {
        RECT sep = { bar_rc.left, bar_rc.top - gap / 2, bar_rc.right, bar_rc.top - gap / 2 + 1 };
        FillRect(hdc, &sep, lv->brush_frame);
        FillRect(hdc, &bar_rc, lv->brush_bar);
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
    InvalidateRect(lv->hwnd, NULL, TRUE);
}

/* ------------------------------------------------------------------------- */
/* Window procedure                                                           */
/* ------------------------------------------------------------------------- */

static int query_window_dpi(HWND hwnd) {
    typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);
    HMODULE huser = GetModuleHandleW(L"user32.dll");
    if (huser) {
        PFN_GetDpiForWindow pGetDpi =
            (PFN_GetDpiForWindow)(ULONG_PTR)GetProcAddress(huser, "GetDpiForWindow");
        if (pGetDpi && hwnd) {
            UINT dpi = pGetDpi(hwnd);
            if (dpi > 0) return (int)dpi;
        }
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

        HMENU menubar = CreateMenu();
        HMENU extra = CreatePopupMenu();
        bool menu_attached = false;
        if (menubar) {
            AppendMenuW(menubar, MF_STRING, LOG_BTN_CLEAR_ID,
                        i18n_tr(L"清空日志", L"Clear Log"));
            AppendMenuW(menubar, MF_STRING, LOG_BTN_OPEN_ID,
                        i18n_tr(L"用外部编辑器打开", L"Open in External Editor"));
            if (extra) {
                AppendMenuW(extra, MF_STRING, LOG_BTN_END_ID,
                            i18n_tr(L"跳到最新", L"Jump to Latest"));
                AppendMenuW(extra, MF_STRING, LOG_BTN_COPY_ID,
                            i18n_tr(L"复制全部", L"Copy All"));
                AppendMenuW(menubar, MF_POPUP, (UINT_PTR)extra, i18n_tr(L"编辑", L"Edit"));
            }
            if (SetMenu(hwnd, menubar)) {
                menu_attached = true;
            } else {
                DestroyMenu(menubar);
                menubar = NULL;
                extra = NULL;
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
            return -1;
        }

        SendMessageW(lv->edit_hwnd, EM_SETLIMITTEXT, LOG_EDIT_LIMIT_CHARS, 0);
        apply_text_margins(lv);

        theme_apply(lv);
        layout_children(lv);

        lv->line_num = 1;
        lv->at_line_start = true;
        lv->has_real_content = false;
        lv->was_minimized = false;
        lv->file_bytes = 0;
        lv->follow = true;
        refresh_log_content(lv, true);
        SetTimer(hwnd, LOG_REFRESH_TIMER_ID, LOG_REFRESH_INTERVAL_MS, NULL);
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
        if (lv) paint_frame(lv, hdc);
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
            theme_apply(lv);
            apply_text_margins(lv);
            layout_children(lv);
            const RECT *suggested = (const RECT *)lparam;
            if (suggested) {
                SetWindowPos(hwnd, NULL,
                             suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        return 0;

    case WM_SIZE:
        if (lv) {
            if (wparam == SIZE_MINIMIZED) {
                lv->was_minimized = true;
                KillTimer(hwnd, LOG_REFRESH_TIMER_ID);
            } else {
                layout_children(lv);
                if (lv->was_minimized) {
                    lv->was_minimized = false;
                    refresh_log_content(lv, false);
                    SetTimer(hwnd, LOG_REFRESH_TIMER_ID, LOG_REFRESH_INTERVAL_MS, NULL);
                }
            }
        }
        return 0;

    case WM_TIMER:
        if (wparam == LOG_REFRESH_TIMER_ID && lv && !IsIconic(hwnd) && IsWindowVisible(hwnd)) {
            refresh_log_content(lv, false);
        }
        return 0;

    case WM_SETTINGCHANGE:
        /* Windows broadcasts "ImmersiveColorSet" when the user flips light/dark
           mode; follow it live instead of waiting for the window to be reopened. */
        if (lv && wparam == 0 && lparam && _wcsicmp((LPCWSTR)lparam, L"ImmersiveColorSet") == 0) {
            theme_apply(lv);
        }
        break;

    case WM_THEMECHANGED:
        if (lv) {
            theme_apply(lv);
        }
        return 0;

    case WM_INITMENUPOPUP: {
        /* Grey out the actions that cannot work instead of failing silently. */
        if (!lv) return 0;
        HMENU menu = (HMENU)wparam;
        bool have_file = (lv->log_path[0] != L'\0' &&
                          GetFileAttributesW(lv->log_path) != INVALID_FILE_ATTRIBUTES);
        UINT state = MF_BYCOMMAND | (have_file ? MF_ENABLED : MF_GRAYED);
        EnableMenuItem(menu, LOG_BTN_CLEAR_ID, state);
        EnableMenuItem(menu, LOG_BTN_OPEN_ID, state);
        return 0;
    }

    case WM_COMMAND:
        if (!lv) return 0;
        if (HIWORD(wparam) == EN_VSCROLL) {
            /* Keep the "following / paused" indicator in sync with the scrollbar. */
            bool at_bottom = edit_is_at_bottom(lv->edit_hwnd);
            if (at_bottom != lv->follow) {
                lv->follow = at_bottom;
                invalidate_status(lv);
            }
            return 0;
        }
        switch (LOWORD(wparam)) {
        case LOG_BTN_CLEAR_ID:
            log_viewer_clear_file(lv, lv->log_path);
            break;
        case LOG_BTN_OPEN_ID:
            if (GetFileAttributesW(lv->log_path) != INVALID_FILE_ATTRIBUTES) {
                shell_open_path(lv->log_path);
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
        case LOG_BTN_COPY_ID:
            SendMessageW(lv->edit_hwnd, WM_SETREDRAW, FALSE, 0);
            SendMessageW(lv->edit_hwnd, EM_SETSEL, 0, -1);
            SendMessageW(lv->edit_hwnd, WM_COPY, 0, 0);
            SendMessageW(lv->edit_hwnd, EM_SETSEL, -1, 0);
            SendMessageW(lv->edit_hwnd, WM_SETREDRAW, TRUE, 0);
            break;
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
        if (lv) {
            HWND owner = lv->owner_hwnd;
            WINDOWPLACEMENT wp;
            wp.length = sizeof(wp);
            if (GetWindowPlacement(hwnd, &wp)) {
                /* Kept in memory only: the program stays portable, nothing is written. */
                lv->last_rect = wp.rcNormalPosition;
                lv->has_rect = true;
            }
            theme_release(lv);
            lv->edit_hwnd = NULL;
            lv->hwnd = NULL;
            lv->last_offset.QuadPart = 0;
            lv->last_mtime.dwLowDateTime = 0;
            lv->last_mtime.dwHighDateTime = 0;
            lv->tail_hash = 0;
            lv->tail_hash_len = 0;
            lv->have_creation = false;
            lv->file_bytes = 0;
            lv->line_num = 1;
            lv->at_line_start = true;
            lv->has_real_content = false;
            lv->was_minimized = false;
            lv->follow = true;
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

void log_viewer_open(LogViewer *lv, HWND owner_hwnd, HINSTANCE hinst, const WCHAR *log_path) {
    if (!lv || !log_path) return;

    bool path_changed = (_wcsicmp(lv->log_path, log_path) != 0);
    lv->owner_hwnd = owner_hwnd;
    wcsncpy(lv->log_path, log_path, MAX_PATH - 1);
    lv->log_path[MAX_PATH - 1] = L'\0';

    if (lv->hwnd && IsWindow(lv->hwnd)) {
        if (path_changed) {
            /* A different file may share the same size and mtime as the old one,
               so every piece of cached identity has to go, including the creation
               time used to detect rotation. */
            lv->last_offset.QuadPart = 0;
            lv->last_mtime.dwLowDateTime = 0;
            lv->last_mtime.dwHighDateTime = 0;
            lv->last_creation.dwLowDateTime = 0;
            lv->last_creation.dwHighDateTime = 0;
            lv->have_creation = false;
            lv->tail_hash = 0;
            lv->tail_hash_len = 0;
            lv->file_bytes = 0;
        }
        bool was_min = lv->was_minimized;
        ShowWindow(lv->hwnd, IsIconic(lv->hwnd) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(lv->hwnd);
        if (!was_min || path_changed) {
            refresh_log_content(lv, path_changed);
        }
        return;
    }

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
        if (RegisterClassExW(&wc)) {
            g_class_registered = true;
        }
    }

    lv->last_offset.QuadPart = 0;
    lv->last_mtime.dwLowDateTime = 0;
    lv->last_mtime.dwHighDateTime = 0;
    lv->tail_hash = 0;
    lv->tail_hash_len = 0;
    lv->have_creation = false;
    lv->line_num = 1;
    lv->at_line_start = true;
    lv->has_real_content = false;
    lv->was_minimized = false;
    lv->file_bytes = 0;
    lv->follow = true;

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
        if (last_w >= scale_du(LOG_MIN_W_DU, dpi) && last_h >= scale_du(LOG_MIN_H_DU, dpi) &&
            MonitorFromRect(&last, MONITOR_DEFAULTTONULL) != NULL) {
            x = last.left;
            y = last.top;
            w = last_w;
            h = last_h;
        }
    }

    HWND hwnd = CreateWindowExW(
        0, LOG_VIEWER_CLASS,
        i18n_tr(L"Aria2 运行日志 · aria2.log", L"Aria2 Log · aria2.log"),
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        x, y, w, h,
        NULL, NULL, hinst, lv);
    if (hwnd) {
        ShowWindow(hwnd, SW_SHOWNORMAL);
        UpdateWindow(hwnd);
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

bool log_viewer_clear_file(LogViewer *lv, const WCHAR *log_path) {
    if (!log_path || !*log_path) return false;
    HANDLE hfile = CreateFileW(log_path, GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hfile == INVALID_HANDLE_VALUE) return false;

    bool ok = (SetEndOfFile(hfile) != 0);
    FILETIME cleared_mtime = {0, 0};
    if (ok) {
        BY_HANDLE_FILE_INFORMATION finfo;
        if (GetFileInformationByHandle(hfile, &finfo)) {
            cleared_mtime = finfo.ftLastWriteTime;
        }
    }
    CloseHandle(hfile);

    if (ok) {
        if (lv && lv->edit_hwnd) {
            lv->last_offset.QuadPart = 0;
            lv->last_mtime = cleared_mtime;
            lv->tail_hash = 0;
            lv->tail_hash_len = 0;
            lv->file_bytes = 0;
            reset_placeholder(lv, i18n_tr(L"（日志已清空）", L"(Log cleared)"));
        }
        if (lv) invalidate_status(lv);
    }
    return ok;
}

bool log_viewer_is_open(const LogViewer *lv) {
    return lv && lv->hwnd && IsWindow(lv->hwnd);
}
