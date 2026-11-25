#include "log_viewer.h"
#include "resource.h"

#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_VIEWER_CLASS        L"Aria2ManagerLogWnd"
#define LOG_TAIL_MAX_BYTES      (64 * 1024)
#define LOG_REFRESH_TIMER_ID    101
#define LOG_REFRESH_INTERVAL_MS 1000
#define LOG_BTN_CLEAR_ID        3001
#define LOG_BTN_OPEN_ID         3002

static bool g_class_registered = false;

static size_t format_line_prefix(WCHAR *dst, unsigned int line_num) {
    int n = _snwprintf(dst, 16, L"[%04u] ", line_num);
    return (n > 0) ? (size_t)n : 0;
}

static void reset_placeholder(LogViewer *lv, const WCHAR *placeholder) {
    lv->line_num = 1;
    lv->at_line_start = true;
    lv->has_real_content = false;
    SetWindowTextW(lv->edit_hwnd, placeholder);
}

static void convert_and_render_log(LogViewer *lv, const char *utf8, size_t len, bool append) {
    if (!lv || !lv->edit_hwnd) return;
    if (len == 0) {
        if (!append) {
            reset_placeholder(lv, L"（aria2.log 当前为空）");
        }
        return;
    }

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, NULL, 0);
    if (wlen <= 0) return;

    WCHAR stack_wbuf[2048];
    WCHAR stack_norm[6144];
    bool heap_wbuf = ((size_t)wlen + 1 > sizeof(stack_wbuf) / sizeof(WCHAR));
    WCHAR *wbuf = heap_wbuf ? (WCHAR *)malloc(((size_t)wlen + 1) * sizeof(WCHAR)) : stack_wbuf;
    if (!wbuf) return;

    MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, wbuf, wlen);
    wbuf[wlen] = L'\0';

    size_t nl_count = 1;
    for (int i = 0; i < wlen; ++i) {
        if (wbuf[i] == L'\n') nl_count++;
    }

    size_t norm_cap = (size_t)wlen + nl_count * 14 + 16;
    bool heap_norm = (norm_cap > sizeof(stack_norm) / sizeof(WCHAR));
    WCHAR *norm = heap_norm ? (WCHAR *)malloc(norm_cap * sizeof(WCHAR)) : stack_norm;

    if (norm) {
        /* If currently showing a placeholder ("为空"/"已清空"), replace instead of appending */
        bool do_append = append && lv->has_real_content;
        if (!do_append) {
            lv->line_num = 1;
            lv->at_line_start = true;
        }

        size_t o = 0;
        for (int i = 0; i < wlen; ++i) {
            WCHAR ch = wbuf[i];
            if (lv->at_line_start && ch != L'\r' && ch != L'\n') {
                o += format_line_prefix(norm + o, lv->line_num++);
                lv->at_line_start = false;
            }
            if (ch == L'\n') {
                if (i == 0 || wbuf[i - 1] != L'\r') {
                    norm[o++] = L'\r';
                }
                norm[o++] = L'\n';
                lv->at_line_start = true;
            } else {
                norm[o++] = ch;
            }
        }
        norm[o] = L'\0';

        SendMessageW(lv->edit_hwnd, WM_SETREDRAW, FALSE, 0);
        if (!do_append) {
            SetWindowTextW(lv->edit_hwnd, norm);
        } else {
            int cur_len = GetWindowTextLengthW(lv->edit_hwnd);
            if (cur_len > 96 * 1024) {
                /* Trim on a clean line boundary instead of slicing mid-line */
                int cut_line = (int)SendMessageW(lv->edit_hwnd, EM_LINEFROMCHAR, (WPARAM)(cur_len / 2), 0);
                int cut_idx = (int)SendMessageW(lv->edit_hwnd, EM_LINEINDEX, (WPARAM)(cut_line + 1), 0);
                if (cut_idx <= 0) cut_idx = cur_len / 2;
                SendMessageW(lv->edit_hwnd, EM_SETSEL, 0, cut_idx);
                SendMessageW(lv->edit_hwnd, EM_REPLACESEL, FALSE, (LPARAM)L"");
                cur_len = GetWindowTextLengthW(lv->edit_hwnd);
            }
            SendMessageW(lv->edit_hwnd, EM_SETSEL, cur_len, cur_len);
            SendMessageW(lv->edit_hwnd, EM_REPLACESEL, FALSE, (LPARAM)norm);
        }
        lv->has_real_content = true;
        SendMessageW(lv->edit_hwnd, EM_SCROLLCARET, 0, 0);
        SendMessageW(lv->edit_hwnd, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(lv->edit_hwnd, NULL, FALSE);

        if (heap_norm) free(norm);
    }

    if (heap_wbuf) free(wbuf);
}

static void refresh_log_content(LogViewer *lv, bool initial_load) {
    if (!lv || !lv->edit_hwnd) return;

    if (!initial_load) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExW(lv->log_path, GetFileExInfoStandard, &fad)) {
            return;
        }
        LARGE_INTEGER meta_size;
        meta_size.HighPart = (LONG)fad.nFileSizeHigh;
        meta_size.LowPart = fad.nFileSizeLow;
        if (meta_size.QuadPart == lv->last_offset.QuadPart) {
            return;
        }
    }

    HANDLE hfile = CreateFileW(lv->log_path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hfile == INVALID_HANDLE_VALUE) {
        if (initial_load) {
            reset_placeholder(lv, L"（尚未生成 aria2.log 文件，请确认 aria2c 已启动）");
            lv->last_offset.QuadPart = 0;
        }
        return;
    }

    LARGE_INTEGER fsize;
    if (!GetFileSizeEx(hfile, &fsize)) {
        CloseHandle(hfile);
        return;
    }

    bool full_reload = initial_load || (fsize.QuadPart < lv->last_offset.QuadPart);
    LARGE_INTEGER start_pos;
    if (full_reload) {
        start_pos.QuadPart = (fsize.QuadPart > LOG_TAIL_MAX_BYTES)
                                 ? (fsize.QuadPart - LOG_TAIL_MAX_BYTES)
                                 : 0;
    } else if (fsize.QuadPart == lv->last_offset.QuadPart) {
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
        CloseHandle(hfile);
        if (full_reload) {
            reset_placeholder(lv, L"（aria2.log 当前为空）");
        }
        return;
    }

    if (SetFilePointerEx(hfile, start_pos, NULL, FILE_BEGIN)) {
        char stack_buf[4096];
        bool heap_buf = ((size_t)to_read + 1 > sizeof(stack_buf));
        char *buf = heap_buf ? (char *)malloc((size_t)to_read + 1) : stack_buf;
        if (buf) {
            DWORD bytes_read = 0;
            if (ReadFile(hfile, buf, (DWORD)to_read, &bytes_read, NULL)) {
                buf[bytes_read] = '\0';
                const char *text = buf;
                size_t text_len = bytes_read;

                if (full_reload && start_pos.QuadPart > 0) {
                    const char *nl = (const char *)memchr(text, '\n', text_len);
                    if (nl) {
                        text_len -= (size_t)(nl - text + 1);
                        text = nl + 1;
                    }
                }
                convert_and_render_log(lv, text, text_len, !full_reload);
                lv->last_offset.QuadPart = start_pos.QuadPart + bytes_read;
            }
            if (heap_buf) free(buf);
        }
    }

    CloseHandle(hfile);
}

static LRESULT CALLBACK log_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    LogViewer *lv = (LogViewer *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lparam;
        lv = (LogViewer *)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)lv);

        HMENU menubar = CreateMenu();
        AppendMenuW(menubar, MF_STRING, LOG_BTN_CLEAR_ID, L"清空日志");
        AppendMenuW(menubar, MF_STRING, LOG_BTN_OPEN_ID, L"用外部编辑器打开");
        SetMenu(hwnd, menubar);

        lv->edit_hwnd = CreateWindowExW(
            0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL |
            ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
            0, 0, 100, 100, hwnd, NULL, cs->hInstance, NULL);

        lv->font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
        if (lv->font && lv->edit_hwnd) {
            SendMessageW(lv->edit_hwnd, WM_SETFONT, (WPARAM)lv->font, TRUE);
        }
        SendMessageW(lv->edit_hwnd, EM_SETLIMITTEXT, 256 * 1024, 0);

        lv->hwnd = hwnd;
        lv->line_num = 1;
        lv->at_line_start = true;
        lv->has_real_content = false;
        refresh_log_content(lv, true);
        SetTimer(hwnd, LOG_REFRESH_TIMER_ID, LOG_REFRESH_INTERVAL_MS, NULL);
        return 0;
    }

    case WM_SIZE:
        if (lv && lv->edit_hwnd && wparam != SIZE_MINIMIZED) {
            MoveWindow(lv->edit_hwnd, 0, 0, LOWORD(lparam), HIWORD(lparam), TRUE);
            if (wparam == SIZE_RESTORED || wparam == SIZE_MAXIMIZED) {
                refresh_log_content(lv, false);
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
            ShellExecuteW(NULL, L"open", lv->log_path, NULL, NULL, SW_SHOWNORMAL);
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, LOG_REFRESH_TIMER_ID);
        if (lv) {
            if (lv->font) {
                DeleteObject(lv->font);
                lv->font = NULL;
            }
            lv->edit_hwnd = NULL;
            lv->hwnd = NULL;
            lv->last_offset.QuadPart = 0;
            lv->line_num = 1;
            lv->at_line_start = true;
            lv->has_real_content = false;
        }
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void log_viewer_open(LogViewer *lv, HINSTANCE hinst, const WCHAR *log_path) {
    if (!lv || !log_path) return;

    wcsncpy(lv->log_path, log_path, MAX_PATH - 1);
    lv->log_path[MAX_PATH - 1] = L'\0';

    if (lv->hwnd && IsWindow(lv->hwnd)) {
        ShowWindow(lv->hwnd, SW_RESTORE);
        SetForegroundWindow(lv->hwnd);
        refresh_log_content(lv, false);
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
    lv->line_num = 1;
    lv->at_line_start = true;
    lv->has_real_content = false;
    HWND hwnd = CreateWindowExW(
        0, LOG_VIEWER_CLASS, L"Aria2 运行日志 (aria2.log)",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 820, 480,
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

void log_viewer_toggle(LogViewer *lv, HINSTANCE hinst, const WCHAR *log_path) {
    if (log_viewer_is_open(lv)) {
        log_viewer_close(lv);
    } else {
        log_viewer_open(lv, hinst, log_path);
    }
}

bool log_viewer_clear_file(LogViewer *lv, const WCHAR *log_path) {
    if (!log_path || !*log_path) return false;
    HANDLE hfile = CreateFileW(log_path, GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hfile == INVALID_HANDLE_VALUE) return false;

    bool ok = (SetEndOfFile(hfile) != 0);
    CloseHandle(hfile);

    if (ok && lv && lv->edit_hwnd) {
        lv->last_offset.QuadPart = 0;
        reset_placeholder(lv, L"（日志已清空）");
    }
    return ok;
}

bool log_viewer_is_open(const LogViewer *lv) {
    return lv && lv->hwnd && IsWindow(lv->hwnd);
}
