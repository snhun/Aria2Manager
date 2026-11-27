#include "log_viewer.h"
#include "i18n.h"
#include "resource.h"
#include "url_scheme.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_VIEWER_CLASS        L"Aria2ManagerLogWnd"
#define LOG_TAIL_MAX_BYTES      (64 * 1024)
#define LOG_EDIT_LIMIT_BYTES    (512 * 1024)
#define LOG_TRIM_THRESHOLD      (96 * 1024)
#define LOG_TAIL_HASH_BYTES     64U
#define LOG_REFRESH_TIMER_ID    101
#define LOG_REFRESH_INTERVAL_MS 1000
#define LOG_BTN_CLEAR_ID        3001
#define LOG_BTN_OPEN_ID         3002

#ifndef WM_DPICHANGED
#define WM_DPICHANGED           0x02E0
#endif

static bool g_class_registered = false;

static uint64_t fnv1a_64(const char *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= (unsigned char)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static size_t format_line_prefix(WCHAR *dst, unsigned int line_num) {
    int n = _snwprintf(dst, 16, L"[%04u] ", line_num);
    return (n > 0) ? (size_t)n : 0;
}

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

static void convert_and_render_log(LogViewer *lv, const char *utf8, size_t len, bool append) {
    if (!lv || !lv->edit_hwnd) return;
    if (len == 0) {
        if (!append) {
            reset_placeholder(lv, i18n_tr(L"（aria2.log 当前为空）", L"(aria2.log is currently empty)"));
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

    size_t nl_count = 1;
    for (int i = 0; i < wlen; ++i) {
        if (wbuf[i] == L'\n') nl_count++;
    }

    size_t norm_cap = (size_t)wlen + nl_count * 16 + 16;
    bool heap_norm = (norm_cap > sizeof(stack_norm) / sizeof(WCHAR));
    WCHAR *norm = heap_norm ? (WCHAR *)malloc(norm_cap * sizeof(WCHAR)) : stack_norm;

    if (norm) {
        bool do_append = append && lv->has_real_content;
        if (!do_append) {
            lv->line_num = 1;
            lv->at_line_start = true;
        }

        size_t o = 0;
        for (int i = 0; i < wlen; ++i) {
            WCHAR ch = wbuf[i];
            if (ch == L'\r') {
                continue;
            }
            if (ch == L'\n') {
                norm[o++] = L'\r';
                norm[o++] = L'\n';
                lv->at_line_start = true;
            } else {
                if (lv->at_line_start) {
                    o += format_line_prefix(norm + o, lv->line_num++);
                    lv->at_line_start = false;
                }
                norm[o++] = ch;
            }
        }
        norm[o] = L'\0';

        SendMessageW(lv->edit_hwnd, WM_SETREDRAW, FALSE, 0);
        if (!do_append) {
            SetWindowTextW(lv->edit_hwnd, norm);
            int end_len = GetWindowTextLengthW(lv->edit_hwnd);
            SendMessageW(lv->edit_hwnd, EM_SETSEL, end_len, end_len);
            SendMessageW(lv->edit_hwnd, EM_SCROLLCARET, 0, 0);
        } else {
            DWORD sel_start = 0, sel_end = 0;
            SendMessageW(lv->edit_hwnd, EM_GETSEL, (WPARAM)&sel_start, (LPARAM)&sel_end);
            int first_vis = (int)SendMessageW(lv->edit_hwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
            bool auto_follow = (sel_start == sel_end) && edit_is_at_bottom(lv->edit_hwnd);

            int cur_len = GetWindowTextLengthW(lv->edit_hwnd);
            int trimmed_chars = 0;
            int trimmed_lines = 0;
            if (cur_len + (int)o > LOG_TRIM_THRESHOLD) {
                int cut_target = cur_len / 2;
                int cut_line = (int)SendMessageW(lv->edit_hwnd, EM_LINEFROMCHAR, (WPARAM)cut_target, 0);
                int cut_idx = (int)SendMessageW(lv->edit_hwnd, EM_LINEINDEX, (WPARAM)(cut_line + 1), 0);
                if (cut_idx <= 0) {
                    cut_idx = (int)SendMessageW(lv->edit_hwnd, EM_LINEINDEX, (WPARAM)cut_line, 0);
                }
                if (cut_idx <= 0) {
                    cut_idx = cut_target;
                }
                trimmed_chars = cut_idx;
                trimmed_lines = cut_line + 1;
                SendMessageW(lv->edit_hwnd, EM_SETSEL, 0, cut_idx);
                SendMessageW(lv->edit_hwnd, EM_REPLACESEL, FALSE, (LPARAM)L"");
                cur_len = GetWindowTextLengthW(lv->edit_hwnd);
            }
            SendMessageW(lv->edit_hwnd, EM_SETSEL, cur_len, cur_len);
            SendMessageW(lv->edit_hwnd, EM_REPLACESEL, FALSE, (LPARAM)norm);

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
        }
        lv->has_real_content = true;
        SendMessageW(lv->edit_hwnd, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(lv->edit_hwnd, NULL, FALSE);

        if (heap_norm) free(norm);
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
                reset_placeholder(lv, i18n_tr(L"（尚未生成 aria2.log 文件，请确认 aria2c 已启动）",
                                              L"(aria2.log not found yet; make sure aria2c is running)"));
            }
            return;
        }
        LARGE_INTEGER meta_size;
        meta_size.HighPart = (LONG)fad.nFileSizeHigh;
        meta_size.LowPart = fad.nFileSizeLow;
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

    /* Guard against NTFS delayed mtime flush when file size & tail bytes did not change */
    if (!initial_load && mtime_changed_same_size && fsize.QuadPart == lv->last_offset.QuadPart) {
        if (fsize.QuadPart == 0 || verify_tail_unchanged(hfile, fsize.QuadPart, lv)) {
            lv->last_mtime = cur_mtime;
            CloseHandle(hfile);
            return;
        }
    }

    bool full_reload = initial_load || mtime_changed_same_size || (fsize.QuadPart < lv->last_offset.QuadPart);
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

static HFONT create_dpi_font(int dpi) {
    if (dpi <= 0) dpi = 96;
    int height = -MulDiv(10, dpi, 72);
    return CreateFontW(height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
}

static LRESULT CALLBACK log_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    LogViewer *lv = (LogViewer *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lparam;
        lv = (LogViewer *)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)lv);

        HMENU menubar = CreateMenu();
        bool menu_attached = false;
        if (menubar) {
            AppendMenuW(menubar, MF_STRING, LOG_BTN_CLEAR_ID,
                        i18n_tr(L"清空日志", L"Clear Log"));
            AppendMenuW(menubar, MF_STRING, LOG_BTN_OPEN_ID,
                        i18n_tr(L"用外部编辑器打开", L"Open in External Editor"));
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
            return -1;
        }

        lv->font = create_dpi_font(query_window_dpi(hwnd));
        if (lv->font) {
            SendMessageW(lv->edit_hwnd, WM_SETFONT, (WPARAM)lv->font, TRUE);
        }
        SendMessageW(lv->edit_hwnd, EM_SETLIMITTEXT, LOG_EDIT_LIMIT_BYTES, 0);

        lv->hwnd = hwnd;
        lv->line_num = 1;
        lv->at_line_start = true;
        lv->has_real_content = false;
        lv->was_minimized = false;
        refresh_log_content(lv, true);
        SetTimer(hwnd, LOG_REFRESH_TIMER_ID, LOG_REFRESH_INTERVAL_MS, NULL);
        return 0;
    }

    case WM_DPICHANGED:
        if (lv && lv->edit_hwnd) {
            HFONT new_font = create_dpi_font((int)HIWORD(wparam));
            if (new_font) {
                SendMessageW(lv->edit_hwnd, WM_SETFONT, (WPARAM)new_font, TRUE);
                if (lv->font) DeleteObject(lv->font);
                lv->font = new_font;
            }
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
                if (lv->edit_hwnd) {
                    MoveWindow(lv->edit_hwnd, 0, 0, LOWORD(lparam), HIWORD(lparam), TRUE);
                }
                if (lv->was_minimized) {
                    lv->was_minimized = false;
                    refresh_log_content(lv, false);
                    SetTimer(hwnd, LOG_REFRESH_TIMER_ID, LOG_REFRESH_INTERVAL_MS, NULL);
                }
            }
        }
        return 0;

    case WM_TIMER:
        if (wparam == LOG_REFRESH_TIMER_ID && lv && !IsIconic(hwnd)) {
            refresh_log_content(lv, false);
        }
        return 0;

    case WM_COMMAND:
        if (lv && LOWORD(wparam) == LOG_BTN_CLEAR_ID) {
            log_viewer_clear_file(lv, lv->log_path);
        } else if (lv && LOWORD(wparam) == LOG_BTN_OPEN_ID) {
            if (GetFileAttributesW(lv->log_path) != INVALID_FILE_ATTRIBUTES) {
                url_scheme_open_path(lv->log_path);
            }
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, LOG_REFRESH_TIMER_ID);
        if (lv) {
            HWND owner = lv->owner_hwnd;
            if (lv->font) {
                DeleteObject(lv->font);
                lv->font = NULL;
            }
            lv->edit_hwnd = NULL;
            lv->hwnd = NULL;
            lv->last_offset.QuadPart = 0;
            lv->last_mtime.dwLowDateTime = 0;
            lv->last_mtime.dwHighDateTime = 0;
            lv->tail_hash = 0;
            lv->tail_hash_len = 0;
            lv->line_num = 1;
            lv->at_line_start = true;
            lv->has_real_content = false;
            lv->was_minimized = false;
            if (owner && IsWindow(owner)) {
                PostMessageW(owner, WM_APP_LOG_CLOSED, 0, 0);
            }
        }
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void log_viewer_open(LogViewer *lv, HWND owner_hwnd, HINSTANCE hinst, const WCHAR *log_path) {
    if (!lv || !log_path) return;

    bool path_changed = (_wcsicmp(lv->log_path, log_path) != 0);
    lv->owner_hwnd = owner_hwnd;
    wcsncpy(lv->log_path, log_path, MAX_PATH - 1);
    lv->log_path[MAX_PATH - 1] = L'\0';

    if (lv->hwnd && IsWindow(lv->hwnd)) {
        if (path_changed) {
            lv->last_offset.QuadPart = 0;
            lv->last_mtime.dwLowDateTime = 0;
            lv->last_mtime.dwHighDateTime = 0;
            lv->tail_hash = 0;
            lv->tail_hash_len = 0;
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
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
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
    lv->line_num = 1;
    lv->at_line_start = true;
    lv->has_real_content = false;
    lv->was_minimized = false;

    int dpi = query_window_dpi(NULL);
    int w = MulDiv(820, dpi, 96);
    int h = MulDiv(480, dpi, 96);

    HWND hwnd = CreateWindowExW(
        0, LOG_VIEWER_CLASS,
        i18n_tr(L"Aria2 运行日志 (aria2.log)", L"Aria2 Log (aria2.log)"),
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, w, h,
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

    if (ok && lv && lv->edit_hwnd) {
        lv->last_offset.QuadPart = 0;
        lv->last_mtime = cleared_mtime;
        lv->tail_hash = 0;
        lv->tail_hash_len = 0;
        reset_placeholder(lv, i18n_tr(L"（日志已清空）", L"(Log cleared)"));
    }
    return ok;
}

bool log_viewer_is_open(const LogViewer *lv) {
    return lv && lv->hwnd && IsWindow(lv->hwnd);
}
