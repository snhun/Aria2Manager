#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>

#include "aria2_proc.h"
#include "resource.h"
#include "url_parse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ARIA2_STABLE_RUNTIME_MS     60000ULL
#define ARIA2_BACKOFF_INITIAL_MS    1000UL
#define ARIA2_BACKOFF_MAX_MS        30000UL
#define ARIA2_GRACEFUL_WAIT_MS      1200UL
#define ARIA2_CONF_CACHE_MAX_BYTES  (512 * 1024)

static bool is_shutting_down(Aria2Proc *ctx) {
    return InterlockedCompareExchange(&ctx->shutting_down, 0, 0) != 0;
}

static void release_process_handles(Aria2Proc *ctx) {
    if (ctx->wait_handle) {
        UnregisterWaitEx(ctx->wait_handle, INVALID_HANDLE_VALUE);
        ctx->wait_handle = NULL;
    }
    if (ctx->process_handle) {
        CloseHandle(ctx->process_handle);
        ctx->process_handle = NULL;
        ctx->process_id = 0;
    }
}

static bool read_file_exact(HANDLE hfile, char *buf, DWORD to_read, DWORD *out_read) {
    DWORD total = 0;
    while (total < to_read) {
        DWORD chunk = 0;
        if (!ReadFile(hfile, buf + total, to_read - total, &chunk, NULL)) {
            return false;
        }
        if (chunk == 0) {
            break;
        }
        total += chunk;
    }
    *out_read = total;
    return true;
}

static void resolve_base_paths(Aria2Proc *ctx) {
    DWORD len = GetModuleFileNameW(NULL, ctx->base_dir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        ctx->base_dir[0] = L'.';
        ctx->base_dir[1] = L'\0';
    } else {
        WCHAR *slash = wcsrchr(ctx->base_dir, L'\\');
        if (slash) {
            *slash = L'\0';
        }
    }

    _snwprintf(ctx->aria2_exe, MAX_PATH, L"%ls\\aria2c.exe", ctx->base_dir);
    ctx->aria2_exe[MAX_PATH - 1] = L'\0';

    _snwprintf(ctx->conf_path, MAX_PATH, L"%ls\\aria2.conf", ctx->base_dir);
    ctx->conf_path[MAX_PATH - 1] = L'\0';
}

static void resolve_rel_or_abs_w(const WCHAR *base_dir, const char *utf8_path, WCHAR *out_w, size_t out_cap) {
    char norm[1024];
    strncpy(norm, utf8_path, sizeof(norm) - 1);
    norm[sizeof(norm) - 1] = '\0';
    aria2_normalize_win_path(norm);

    const char *rel = norm;
    while (rel[0] == '.' && rel[1] == '\\') {
        rel += 2;
    }

    WCHAR tmp[MAX_PATH];
    if (MultiByteToWideChar(CP_UTF8, 0, rel, -1, tmp, MAX_PATH) <= 0) {
        out_w[0] = L'\0';
        return;
    }

    bool is_abs = (tmp[0] == L'\\' || (tmp[0] != L'\0' && tmp[1] == L':'));
    if (is_abs) {
        wcsncpy(out_w, tmp, out_cap - 1);
    } else {
        _snwprintf(out_w, out_cap, L"%ls\\%ls", base_dir, tmp);
    }
    out_w[out_cap - 1] = L'\0';
}

void aria2_proc_reload_conf_cache(Aria2Proc *ctx) {
    if (!ctx) return;

    ctx->conf_exists = false;
    ctx->conf_has_log = false;
    ctx->conf_mtime.dwLowDateTime = 0;
    ctx->conf_mtime.dwHighDateTime = 0;
    ctx->conf_size_low = 0;
    ctx->conf_size_high = 0;
    ctx->rpc_port = 6800;
    ctx->rpc_secret[0] = '\0';
    ctx->input_file[0] = L'\0';

    _snwprintf(ctx->log_path, MAX_PATH, L"%ls\\aria2.log", ctx->base_dir);
    ctx->log_path[MAX_PATH - 1] = L'\0';
    wcsncpy(ctx->download_dir, ctx->base_dir, MAX_PATH - 1);
    ctx->download_dir[MAX_PATH - 1] = L'\0';

    HANDLE hfile = CreateFileW(ctx->conf_path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hfile == INVALID_HANDLE_VALUE) {
        return;
    }
    ctx->conf_exists = true;

    BY_HANDLE_FILE_INFORMATION finfo;
    if (GetFileInformationByHandle(hfile, &finfo)) {
        ctx->conf_mtime = finfo.ftLastWriteTime;
        ctx->conf_size_low = finfo.nFileSizeLow;
        ctx->conf_size_high = finfo.nFileSizeHigh;
    }

    LARGE_INTEGER fsize;
    if (!GetFileSizeEx(hfile, &fsize) || fsize.QuadPart <= 0 || fsize.QuadPart > ARIA2_CONF_CACHE_MAX_BYTES) {
        CloseHandle(hfile);
        return;
    }

    char stack_buf[16384];
    bool use_heap = ((size_t)fsize.QuadPart + 1 > sizeof(stack_buf));
    char *buf = use_heap ? (char *)malloc((size_t)fsize.QuadPart + 1) : stack_buf;
    if (!buf) {
        CloseHandle(hfile);
        return;
    }

    DWORD bytes_read = 0;
    bool read_ok = read_file_exact(hfile, buf, (DWORD)fsize.QuadPart, &bytes_read);
    CloseHandle(hfile);

    if (read_ok && bytes_read > 0) {
        buf[bytes_read] = '\0';
        char val[1024];
        char *p = buf;
        if (bytes_read >= 3 && (unsigned char)p[0] == 0xEF &&
            (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
            p += 3;
        }
        while (*p) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';

            if (aria2_parse_conf_line(p, "rpc-listen-port", val, sizeof(val))) {
                char *end = NULL;
                long port = strtol(val, &end, 10);
                if (end && *end == '\0' && port > 0 && port <= 65535) {
                    ctx->rpc_port = (int)port;
                }
            } else if (aria2_parse_conf_line(p, "rpc-secret", val, sizeof(val))) {
                strncpy(ctx->rpc_secret, val, sizeof(ctx->rpc_secret) - 1);
                ctx->rpc_secret[sizeof(ctx->rpc_secret) - 1] = '\0';
            } else if (aria2_parse_conf_line(p, "log", val, sizeof(val)) && val[0] != '\0') {
                resolve_rel_or_abs_w(ctx->base_dir, val, ctx->log_path, MAX_PATH);
                if (ctx->log_path[0] != L'\0') ctx->conf_has_log = true;
            } else if (aria2_parse_conf_line(p, "dir", val, sizeof(val)) && val[0] != '\0') {
                WCHAR candidate[MAX_PATH];
                resolve_rel_or_abs_w(ctx->base_dir, val, candidate, MAX_PATH);
                if (candidate[0] != L'\0') {
                    wcsncpy(ctx->download_dir, candidate, MAX_PATH - 1);
                    ctx->download_dir[MAX_PATH - 1] = L'\0';
                }
            } else if (aria2_parse_conf_line(p, "input-file", val, sizeof(val)) && val[0] != '\0') {
                resolve_rel_or_abs_w(ctx->base_dir, val, ctx->input_file, MAX_PATH);
            }

            if (!nl) break;
            p = nl + 1;
        }
    }

    if (use_heap) free(buf);
}

void aria2_proc_refresh_conf_if_changed(Aria2Proc *ctx) {
    if (!ctx) return;

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(ctx->conf_path, GetFileExInfoStandard, &fad)) {
        if (ctx->conf_exists) {
            aria2_proc_reload_conf_cache(ctx);
        }
        return;
    }

    if (!ctx->conf_exists ||
        fad.ftLastWriteTime.dwLowDateTime != ctx->conf_mtime.dwLowDateTime ||
        fad.ftLastWriteTime.dwHighDateTime != ctx->conf_mtime.dwHighDateTime ||
        fad.nFileSizeLow != ctx->conf_size_low ||
        fad.nFileSizeHigh != ctx->conf_size_high) {
        aria2_proc_reload_conf_cache(ctx);
    }
}

static void ensure_input_session_file(const Aria2Proc *ctx) {
    if (!ctx || ctx->input_file[0] == L'\0') return;
    HANDLE hfile = CreateFileW(ctx->input_file, GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hfile != INVALID_HANDLE_VALUE) {
        CloseHandle(hfile);
    }
}

static bool send_all(SOCKET sock, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(sock, data + sent, (int)(len - sent), 0);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static bool connect_with_timeout(SOCKET sock, const struct sockaddr_in *addr, DWORD timeout_ms) {
    u_long nonblock = 1;
    if (ioctlsocket(sock, FIONBIO, &nonblock) != 0) {
        return connect(sock, (const struct sockaddr *)addr, sizeof(*addr)) == 0;
    }

    int rc = connect(sock, (const struct sockaddr *)addr, sizeof(*addr));
    bool connected = false;
    if (rc == 0) {
        connected = true;
    } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set wfds, efds;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(sock, &wfds);
        FD_SET(sock, &efds);

        struct timeval tv;
        tv.tv_sec = (long)(timeout_ms / 1000);
        tv.tv_usec = (long)((timeout_ms % 1000) * 1000);

        if (select(0, NULL, &wfds, &efds, &tv) > 0 && FD_ISSET(sock, &wfds)) {
            int so_err = 0;
            int opt_len = sizeof(so_err);
            if (getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&so_err, &opt_len) == 0 && so_err == 0) {
                connected = true;
            }
        }
    }

    nonblock = 0;
    ioctlsocket(sock, FIONBIO, &nonblock);
    return connected;
}

static bool send_local_rpc_ex(int port, const char *json_body, size_t body_len, DWORD timeout_ms) {
    if (port <= 0 || port > 65535) port = 6800;

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return false;
    }

    bool ok = false;
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock != INVALID_SOCKET) {
        BOOL nodelay = TRUE;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof(nodelay));
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons((u_short)port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        if (connect_with_timeout(sock, &addr, timeout_ms)) {
            char header[256];
            int hdr_len = _snprintf(
                header, sizeof(header),
                "POST /jsonrpc HTTP/1.1\r\n"
                "Host: 127.0.0.1:%d\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: %zu\r\n"
                "Connection: close\r\n\r\n",
                port, body_len);
            if (hdr_len > 0 && hdr_len < (int)sizeof(header) &&
                send_all(sock, header, (size_t)hdr_len) &&
                send_all(sock, json_body, body_len)) {
                char resp[512];
                size_t total = 0;
                while (total < sizeof(resp) - 1) {
                    int r = recv(sock, resp + total, (int)(sizeof(resp) - 1 - total), 0);
                    if (r <= 0) break;
                    total += (size_t)r;
                }
                if (total > 0) {
                    resp[total] = '\0';
                    if (strstr(resp, " 200 ") != NULL && strstr(resp, "\"error\"") == NULL) {
                        ok = true;
                    }
                }
            }
        }
        closesocket(sock);
    }

    WSACleanup();
    return ok;
}

static void send_rpc_shutdown(const Aria2Proc *ctx) {
    char esc_secret[512] = "";
    if (ctx->rpc_secret[0] != '\0') {
        if (aria2_json_escape(ctx->rpc_secret, esc_secret, sizeof(esc_secret)) == (size_t)-1) {
            return;
        }
    }

    char body[768];
    int body_len;
    if (esc_secret[0] != '\0') {
        body_len = _snprintf(
            body, sizeof(body),
            "{\"jsonrpc\":\"2.0\",\"id\":\"quit\",\"method\":\"aria2.shutdown\",\"params\":[\"token:%s\"]}",
            esc_secret);
    } else {
        body_len = _snprintf(
            body, sizeof(body),
            "{\"jsonrpc\":\"2.0\",\"id\":\"quit\",\"method\":\"aria2.shutdown\",\"params\":[]}");
    }
    if (body_len > 0 && body_len < (int)sizeof(body)) {
        send_local_rpc_ex(ctx->rpc_port, body, (size_t)body_len, 250);
    }
}

bool aria2_rpc_update_trackers_cached(int rpc_port, const char *rpc_secret, const char *trackers_csv) {
    if (!trackers_csv) return false;
    if (!rpc_secret) rpc_secret = "";

    char esc_secret[512] = "";
    if (rpc_secret[0] != '\0' &&
        aria2_json_escape(rpc_secret, esc_secret, sizeof(esc_secret)) == (size_t)-1) {
        return false;
    }

    size_t trk_cap = strlen(trackers_csv) * 2 + 1;
    char *esc_trk = (char *)malloc(trk_cap);
    if (!esc_trk) return false;

    if (aria2_json_escape(trackers_csv, esc_trk, trk_cap) == (size_t)-1) {
        free(esc_trk);
        return false;
    }

    size_t cap = strlen(esc_trk) + strlen(esc_secret) + 256;
    char *body = (char *)malloc(cap);
    if (!body) {
        free(esc_trk);
        return false;
    }

    int body_len;
    if (esc_secret[0] != '\0') {
        body_len = _snprintf(
            body, cap,
            "{\"jsonrpc\":\"2.0\",\"id\":\"trk\",\"method\":\"aria2.changeGlobalOption\","
            "\"params\":[\"token:%s\",{\"bt-tracker\":\"%s\"}]}",
            esc_secret, esc_trk);
    } else {
        body_len = _snprintf(
            body, cap,
            "{\"jsonrpc\":\"2.0\",\"id\":\"trk\",\"method\":\"aria2.changeGlobalOption\","
            "\"params\":[{\"bt-tracker\":\"%s\"}]}",
            esc_trk);
    }

    free(esc_trk);
    bool ok = false;
    if (body_len > 0 && (size_t)body_len < cap) {
        ok = send_local_rpc_ex(rpc_port, body, (size_t)body_len, 800);
    }
    free(body);
    return ok;
}

static VOID CALLBACK on_process_exit_cb(PVOID lpParameter, BOOLEAN TimerOrWaitFired) {
    (void)TimerOrWaitFired;
    Aria2Proc *ctx = (Aria2Proc *)lpParameter;
    if (ctx && !is_shutting_down(ctx) && ctx->notify_hwnd) {
        PostMessageW(ctx->notify_hwnd, WM_APP_ARIA2_EXITED, 0, 0);
    }
}

bool aria2_proc_init(Aria2Proc *ctx, HWND notify_hwnd) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->notify_hwnd = notify_hwnd;
    ctx->backoff_ms = ARIA2_BACKOFF_INITIAL_MS;

    resolve_base_paths(ctx);
    aria2_proc_reload_conf_cache(ctx);

    ctx->job_handle = CreateJobObjectW(NULL, NULL);
    if (ctx->job_handle) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        memset(&jeli, 0, sizeof(jeli));
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(ctx->job_handle, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }
    return true;
}

bool aria2_proc_start(Aria2Proc *ctx) {
    if (!ctx) return false;
    if (aria2_proc_is_running(ctx)) {
        return true;
    }

    /* Clean up any stale handles from a previously exited child before respawning */
    release_process_handles(ctx);
    aria2_proc_refresh_conf_if_changed(ctx);

    WCHAR cmdline[MAX_PATH * 3 + 128];
    if (ctx->conf_exists) {
        ensure_input_session_file(ctx);
        if (ctx->conf_has_log) {
            _snwprintf(cmdline, sizeof(cmdline) / sizeof(WCHAR),
                       L"\"%ls\" --conf-path=\"%ls\"", ctx->aria2_exe, ctx->conf_path);
        } else {
            _snwprintf(cmdline, sizeof(cmdline) / sizeof(WCHAR),
                       L"\"%ls\" --conf-path=\"%ls\" --log=\"%ls\" --log-level=notice",
                       ctx->aria2_exe, ctx->conf_path, ctx->log_path);
        }
    } else {
        _snwprintf(cmdline, sizeof(cmdline) / sizeof(WCHAR),
                   L"\"%ls\" --enable-rpc --rpc-listen-all=false --log=\"%ls\" --log-level=notice",
                   ctx->aria2_exe, ctx->log_path);
    }
    cmdline[(sizeof(cmdline) / sizeof(WCHAR)) - 1] = L'\0';

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);

    DWORD flags = CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS;

    if (!CreateProcessW(ctx->aria2_exe, cmdline, NULL, NULL, FALSE, flags,
                        NULL, ctx->base_dir, &si, &pi)) {
        return false;
    }

    if (ctx->job_handle) {
        AssignProcessToJobObject(ctx->job_handle, pi.hProcess);
    }

    InterlockedExchange(&ctx->shutting_down, 0);
    ctx->process_handle = pi.hProcess;
    ctx->process_id = pi.dwProcessId;
    ctx->last_start_tick = GetTickCount64();

    if (!RegisterWaitForSingleObject(&ctx->wait_handle, ctx->process_handle,
                                     on_process_exit_cb, ctx, INFINITE, WT_EXECUTEONLYONCE)) {
        ctx->wait_handle = NULL;
    }

    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    return true;
}

void aria2_proc_stop(Aria2Proc *ctx) {
    if (!ctx) return;

    InterlockedExchange(&ctx->shutting_down, 1);

    if (ctx->wait_handle) {
        UnregisterWaitEx(ctx->wait_handle, INVALID_HANDLE_VALUE);
        ctx->wait_handle = NULL;
    }

    if (ctx->process_handle) {
        if (WaitForSingleObject(ctx->process_handle, 0) == WAIT_TIMEOUT) {
            send_rpc_shutdown(ctx);

            if (WaitForSingleObject(ctx->process_handle, ARIA2_GRACEFUL_WAIT_MS) == WAIT_TIMEOUT) {
                TerminateProcess(ctx->process_handle, 0);
                WaitForSingleObject(ctx->process_handle, 300);
            }
        }
        CloseHandle(ctx->process_handle);
        ctx->process_handle = NULL;
        ctx->process_id = 0;
    }
}

bool aria2_proc_restart(Aria2Proc *ctx) {
    if (!ctx) return false;
    aria2_proc_stop(ctx);
    aria2_proc_reload_conf_cache(ctx);
    ctx->backoff_ms = ARIA2_BACKOFF_INITIAL_MS;
    return aria2_proc_start(ctx);
}

DWORD aria2_proc_on_exited(Aria2Proc *ctx) {
    if (!ctx) return 0;

    /* Ignore stale exit notifications if no child exists or a new child is already running */
    if (!ctx->process_handle || WaitForSingleObject(ctx->process_handle, 0) == WAIT_TIMEOUT) {
        return 0;
    }

    /* Wait for threadpool callback completion before closing process_handle (race-free) */
    release_process_handles(ctx);

    if (is_shutting_down(ctx)) {
        return 0;
    }

    ULONGLONG uptime = GetTickCount64() - ctx->last_start_tick;
    if (uptime >= ARIA2_STABLE_RUNTIME_MS) {
        ctx->backoff_ms = ARIA2_BACKOFF_INITIAL_MS;
    }

    DWORD delay = ctx->backoff_ms;
    DWORD next_backoff = ctx->backoff_ms * 2;
    ctx->backoff_ms = (next_backoff > ARIA2_BACKOFF_MAX_MS) ? ARIA2_BACKOFF_MAX_MS : next_backoff;
    return delay;
}

bool aria2_proc_is_running(const Aria2Proc *ctx) {
    if (!ctx || !ctx->process_handle) return false;
    return WaitForSingleObject(ctx->process_handle, 0) == WAIT_TIMEOUT;
}

void aria2_proc_get_download_dir(Aria2Proc *ctx, WCHAR *out_dir, size_t out_cap) {
    if (!ctx || !out_dir || out_cap == 0) return;

    aria2_proc_refresh_conf_if_changed(ctx);

    if (ctx->download_dir[0] != L'\0' &&
        GetFileAttributesW(ctx->download_dir) != INVALID_FILE_ATTRIBUTES) {
        wcsncpy(out_dir, ctx->download_dir, out_cap - 1);
    } else {
        wcsncpy(out_dir, ctx->base_dir, out_cap - 1);
    }
    out_dir[out_cap - 1] = L'\0';
}

void aria2_proc_cleanup(Aria2Proc *ctx) {
    if (!ctx) return;
    aria2_proc_stop(ctx);
    if (ctx->job_handle) {
        CloseHandle(ctx->job_handle);
        ctx->job_handle = NULL;
    }
}
