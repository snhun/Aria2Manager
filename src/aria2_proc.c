#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>

#include "aria2_proc.h"
#include "resource.h"
#include "conf_text.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ARIA2_STABLE_RUNTIME_MS         60000ULL
#define ARIA2_BACKOFF_INITIAL_MS        1000UL
#define ARIA2_BACKOFF_MAX_MS            30000UL
#define ARIA2_MAX_CONSECUTIVE_FAILURES  5U
/*
 * Shutdown budget. Windows kills a window that blocks WM_ENDSESSION for longer
 * than HungAppTimeout (5 s by default), so the whole graceful path has to fit
 * comfortably inside that together with the rest of cleanup. Loopback RPC on a
 * local aria2 answers in single-digit milliseconds, so these are generous; they
 * only bound the pathological case (aria2 wedged, disk stalled).
 */
#define ARIA2_RPC_TIMEOUT_MS            400UL
#define ARIA2_GRACEFUL_WAIT_MS          1200UL
#define ARIA2_FORCE_SHUTDOWN_WAIT_MS    400UL
#define ARIA2_CONF_CACHE_MAX_BYTES      (512 * 1024)
/* Longest single conf line the parser will consider; bounds the value buffer. */
#define ARIA2_CONF_LINE_MAX_BYTES       (64 * 1024)
#define ARIA2_LOG_ROTATE_BYTES          (8ULL * 1024 * 1024)

#define LOCAL_PROCESS_POWER_THROTTLING  4
#define LOCAL_POWER_THROTTLING_VER      1UL
#define LOCAL_POWER_THROTTLING_ECOQOS   1UL

void aria2_set_process_ecoqos(HANDLE hproc, bool enable) {
    if (!hproc) return;

    typedef struct LocalPowerThrottling {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    } LocalPowerThrottling;

    typedef BOOL (WINAPI *PFN_SetProcessInformation)(HANDLE, int, LPVOID, DWORD);

    HMODULE hkernel = GetModuleHandleW(L"kernel32.dll");
    if (!hkernel) return;

    PFN_SetProcessInformation pSetProcInfo =
        (PFN_SetProcessInformation)(ULONG_PTR)GetProcAddress(hkernel, "SetProcessInformation");
    if (pSetProcInfo) {
        LocalPowerThrottling pt;
        pt.Version = LOCAL_POWER_THROTTLING_VER;
        pt.ControlMask = LOCAL_POWER_THROTTLING_ECOQOS;
        pt.StateMask = enable ? LOCAL_POWER_THROTTLING_ECOQOS : 0;
        pSetProcInfo(hproc, LOCAL_PROCESS_POWER_THROTTLING, &pt, sizeof(pt));
    }
}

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

static bool parse_conf_bool(const char *val, bool default_val) {
    if (!val || !*val) return default_val;
    if (_stricmp(val, "true") == 0 || strcmp(val, "1") == 0) return true;
    if (_stricmp(val, "false") == 0 || strcmp(val, "0") == 0) return false;
    return default_val;
}

static void ensure_parent_dir_exists(const WCHAR *file_path) {
    if (!file_path || !*file_path) return;
    WCHAR dir[MAX_PATH];
    wcsncpy(dir, file_path, MAX_PATH - 1);
    dir[MAX_PATH - 1] = L'\0';

    WCHAR *last_slash = wcsrchr(dir, L'\\');
    if (!last_slash) return;
    *last_slash = L'\0';
    if (dir[0] == L'\0') return;
    if (wcslen(dir) == 2 && dir[1] == L':') return;

    DWORD attr = GetFileAttributesW(dir);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        return;
    }

    WCHAR *p = dir;
    if (p[0] != L'\0' && p[1] == L':' && p[2] == L'\\') {
        p += 3;
    } else if (p[0] == L'\\' && p[1] == L'\\') {
        p += 2;
        WCHAR *s = wcschr(p, L'\\');
        if (!s) return;
        p = s + 1;
        s = wcschr(p, L'\\');
        if (!s) return;
        p = s + 1;
    }

    for (; *p; ++p) {
        if (*p == L'\\') {
            *p = L'\0';
            CreateDirectoryW(dir, NULL);
            *p = L'\\';
        }
    }
    CreateDirectoryW(dir, NULL);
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
        /*
         * The executable can live at a drive root ("C:\\Aria2Manager.exe").
         * Stripping the last backslash then leaves "C:", and "C:" is *not* the
         * drive root - it means "the current directory on C:", so "C:\\aria2c.exe"
         * would resolve somewhere else entirely. Keep the separator in that one
         * case so every join below produces an absolute path.
         */
        if (ctx->base_dir[0] != L'\0' && ctx->base_dir[1] == L':' &&
            ctx->base_dir[2] == L'\0') {
            ctx->base_dir[2] = L'\\';
            ctx->base_dir[3] = L'\0';
        }
    }

    /* base_dir already ends with a separator when it is a drive root, so the
       join must not add a second one. */
    const WCHAR *sep = (ctx->base_dir[0] != L'\0' &&
                        ctx->base_dir[wcslen(ctx->base_dir) - 1] == L'\\') ? L"" : L"\\";

    int n1 = _snwprintf(ctx->aria2_exe, MAX_PATH, L"%ls%lsaria2c.exe", ctx->base_dir, sep);
    if (n1 < 0 || n1 >= MAX_PATH) ctx->aria2_exe[0] = L'\0';
    else ctx->aria2_exe[MAX_PATH - 1] = L'\0';

    int n2 = _snwprintf(ctx->conf_path, MAX_PATH, L"%ls%lsaria2.conf", ctx->base_dir, sep);
    if (n2 < 0 || n2 >= MAX_PATH) ctx->conf_path[0] = L'\0';
    else ctx->conf_path[MAX_PATH - 1] = L'\0';
}

static void resolve_rel_or_abs_w(const WCHAR *base_dir, const char *utf8_path, WCHAR *out_w, size_t out_cap) {
    char norm[2048];
    size_t raw_len = strlen(utf8_path);
    if (raw_len >= sizeof(norm)) {
        out_w[0] = L'\0'; /* Refuse silently truncated paths instead of guessing */
        return;
    }
    memcpy(norm, utf8_path, raw_len + 1);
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
        out_w[out_cap - 1] = L'\0';
    } else {
        int n = _snwprintf(out_w, out_cap, L"%ls\\%ls", base_dir, tmp);
        if (n < 0 || (size_t)n >= out_cap) {
            out_w[0] = L'\0';
        } else {
            out_w[out_cap - 1] = L'\0';
        }
    }
}

/*
 * Reset every conf-derived field. `has_conf` keeps the launch mode stable: the
 * caller launches `aria2c --conf-path=...` whenever a conf exists, even when the
 * file cannot be read right now (sharing violation during an atomic rewrite, AV
 * scan, ...), so a transient I/O failure can never silently downgrade us to the
 * no-config launch path.
 */
static void reset_conf_derived(Aria2Proc *ctx, bool has_conf) {
    ctx->conf_exists = has_conf;
    ctx->conf_has_log = false;
    ctx->rpc_enabled = !has_conf; /* --enable-rpc is only implied without a conf */
    ctx->rpc_secure = false;
    ctx->conf_mtime.dwLowDateTime = 0;
    ctx->conf_mtime.dwHighDateTime = 0;
    ctx->conf_size_low = 0;
    ctx->conf_size_high = 0;
    ctx->rpc_port = 6800;
    ctx->rpc_secret[0] = '\0';
    ctx->input_file[0] = L'\0';

    int nlog = _snwprintf(ctx->log_path, MAX_PATH, L"%ls\\aria2.log", ctx->base_dir);
    if (nlog < 0 || nlog >= MAX_PATH) ctx->log_path[0] = L'\0';
    else ctx->log_path[MAX_PATH - 1] = L'\0';

    wcsncpy(ctx->download_dir, ctx->base_dir, MAX_PATH - 1);
    ctx->download_dir[MAX_PATH - 1] = L'\0';
}

static bool key_is(const char *key, const char *name) {
    return aria2_conf_key_equals(key, name);
}

static void parse_conf_text(Aria2Proc *ctx, char *buf, size_t bytes_read) {
    buf[bytes_read] = '\0';
    char *p = buf;
    if (bytes_read >= 3 && (unsigned char)p[0] == 0xEF &&
        (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
        p += 3;
    }

    /*
     * The value buffer must hold any line aria2 itself would accept. A fixed
     * 1024 byte buffer silently rejected - and therefore ignored - anything
     * longer; a `bt-tracker=` list of a few hundred entries is already ~5 KB,
     * and a long `dir=`/`rpc-secret=` was dropped the same way. The splitter
     * refuses oversized input rather than truncating it, so the buffer is sized
     * from the actual line instead of a worst-case constant: a 64 KB stack frame
     * in a routine called from the UI thread is its own hazard.
     */
    char key[64];
    char stack_val[1024];
    char *val = stack_val;
    size_t val_cap = sizeof(stack_val);

    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';

        size_t line_len = strlen(p);
        if (line_len + 1 > val_cap) {
            if (line_len + 1 > ARIA2_CONF_LINE_MAX_BYTES) {
                /* Longer than any line we are willing to parse: skip it whole
                   rather than silently parsing a truncated key/value pair. */
                if (!nl) break;
                p = nl + 1;
                continue;
            }
            char *grown = (char *)realloc(val == stack_val ? NULL : val, line_len + 1);
            if (!grown) {
                if (!nl) break;
                p = nl + 1;
                continue;
            }
            if (val != stack_val) free(val);
            val = grown;
            val_cap = line_len + 1;
        }

        if (aria2_conf_split_line(p, key, sizeof(key), val, val_cap)) {
            if (key_is(key, "enable-rpc")) {
                ctx->rpc_enabled = parse_conf_bool(val, ctx->rpc_enabled);
            } else if (key_is(key, "rpc-secure")) {
                ctx->rpc_secure = parse_conf_bool(val, ctx->rpc_secure);
            } else if (key_is(key, "rpc-listen-port")) {
                char *end = NULL;
                long port = strtol(val, &end, 10);
                if (end && *end == '\0' && port > 0 && port <= 65535) {
                    ctx->rpc_port = (int)port;
                }
            } else if (key_is(key, "rpc-secret")) {
                /*
                 * A secret that does not fit is worse than none: every RPC call
                 * would authenticate with a truncated token and fail, and the
                 * only visible symptom would be "graceful shutdown stopped
                 * working". Drop it so the caller falls back to the explicit
                 * "RPC not manageable" path instead of a half-working one.
                 */
                if (strlen(val) < sizeof(ctx->rpc_secret)) {
                    memcpy(ctx->rpc_secret, val, strlen(val) + 1);
                } else {
                    ctx->rpc_secret[0] = '\0';
                }
            } else if (key_is(key, "log")) {
                if (val[0] != '\0' && strcmp(val, "-") != 0) {
                    WCHAR candidate[MAX_PATH];
                    resolve_rel_or_abs_w(ctx->base_dir, val, candidate, MAX_PATH);
                    if (candidate[0] != L'\0') {
                        wcsncpy(ctx->log_path, candidate, MAX_PATH - 1);
                        ctx->log_path[MAX_PATH - 1] = L'\0';
                        ctx->conf_has_log = true;
                    }
                }
            } else if (key_is(key, "dir")) {
                if (val[0] != '\0') {
                    WCHAR candidate[MAX_PATH];
                    resolve_rel_or_abs_w(ctx->base_dir, val, candidate, MAX_PATH);
                    if (candidate[0] != L'\0') {
                        wcsncpy(ctx->download_dir, candidate, MAX_PATH - 1);
                        ctx->download_dir[MAX_PATH - 1] = L'\0';
                    }
                }
            } else if (key_is(key, "input-file")) {
                if (val[0] != '\0') {
                    resolve_rel_or_abs_w(ctx->base_dir, val, ctx->input_file, MAX_PATH);
                }
            }
        }

        if (!nl) break;
        p = nl + 1;
    }

    if (val != stack_val) free(val);
}

static void reload_conf_cache(Aria2Proc *ctx) {
    if (!ctx) return;

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(ctx->conf_path, GetFileExInfoStandard, &fad)) {
        ctx->conf_generation++;
        reset_conf_derived(ctx, false);
        return;
    }

    ULONGLONG fsize = ((ULONGLONG)fad.nFileSizeHigh << 32) | (ULONGLONG)fad.nFileSizeLow;

    /* An empty or oversized conf is accepted without parsing: the launch mode
       only needs "a conf exists", and slurping >512 KB is not worth the memory.
       The timestamps are recorded so the next refresh does not retry forever. */
    if (fsize == 0 || fsize > ARIA2_CONF_CACHE_MAX_BYTES) {
        ctx->conf_generation++;
        reset_conf_derived(ctx, true);
        ctx->conf_mtime = fad.ftLastWriteTime;
        ctx->conf_size_low = fad.nFileSizeLow;
        ctx->conf_size_high = fad.nFileSizeHigh;
        return;
    }

    HANDLE hfile = CreateFileW(ctx->conf_path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hfile == INVALID_HANDLE_VALUE) {
        /* Transient failure (sharing violation during an atomic rewrite, AV
           scan, ...). Keep the previous cache *and* its timestamps untouched so
           the next refresh retries, instead of wiping rpc-* and silently
           downgrading the exit path to TerminateProcess. */
        return;
    }

    char stack_buf[2048];
    bool use_heap = ((size_t)fsize + 1 > sizeof(stack_buf));
    char *buf = use_heap ? (char *)malloc((size_t)fsize + 1) : stack_buf;
    if (!buf) {
        CloseHandle(hfile);
        return;
    }

    DWORD bytes_read = 0;
    bool read_ok = read_file_exact(hfile, buf, (DWORD)fsize, &bytes_read);
    CloseHandle(hfile);

    /*
     * Only a complete read is authoritative. A short read means the file shrank
     * or the volume hiccuped; parsing the prefix would cache a half config
     * (possibly losing enable-rpc / rpc-secret) and then pin those timestamps,
     * so the damage would never be corrected. Leave the cache and retry.
     */
    if (!read_ok || bytes_read != (DWORD)fsize) {
        if (use_heap) free(buf);
        return;
    }

    ctx->conf_generation++;
    reset_conf_derived(ctx, true);
    parse_conf_text(ctx, buf, bytes_read);
    ctx->conf_mtime = fad.ftLastWriteTime;
    ctx->conf_size_low = fad.nFileSizeLow;
    ctx->conf_size_high = fad.nFileSizeHigh;

    if (use_heap) free(buf);
}

void aria2_proc_refresh_conf_if_changed(Aria2Proc *ctx) {
    if (!ctx || ctx->conf_path[0] == L'\0') return;

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(ctx->conf_path, GetFileExInfoStandard, &fad)) {
        DWORD err = GetLastError();
        /* Only a definitive "gone" resets the cache; transient failures keep it. */
        if (ctx->conf_exists && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) {
            reload_conf_cache(ctx);
        }
        return;
    }

    if (!ctx->conf_exists ||
        fad.ftLastWriteTime.dwLowDateTime != ctx->conf_mtime.dwLowDateTime ||
        fad.ftLastWriteTime.dwHighDateTime != ctx->conf_mtime.dwHighDateTime ||
        fad.nFileSizeLow != ctx->conf_size_low ||
        fad.nFileSizeHigh != ctx->conf_size_high) {
        reload_conf_cache(ctx);
    }
}

static void aria2_proc_reset_backoff(Aria2Proc *ctx) {
    if (!ctx) return;
    ctx->backoff_ms = ARIA2_BACKOFF_INITIAL_MS;
    ctx->consecutive_failures = 0;
}

static void ensure_input_session_file(const Aria2Proc *ctx) {
    if (!ctx || ctx->input_file[0] == L'\0') return;
    ensure_parent_dir_exists(ctx->input_file);
    HANDLE hfile = CreateFileW(ctx->input_file, GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hfile != INVALID_HANDLE_VALUE) {
        CloseHandle(hfile);
    }
}

/*
 * Keep aria2.log bounded across restarts: once it passes the limit it is renamed
 * to `aria2.log.1` (replacing the previous backup) right before aria2c starts.
 * A long-running session can still grow the log; the next start rotates it.
 */
static void rotate_log_if_needed(const WCHAR *log_path) {
    if (!log_path || log_path[0] == L'\0') return;

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(log_path, GetFileExInfoStandard, &fad)) return;

    ULONGLONG size = ((ULONGLONG)fad.nFileSizeHigh << 32) | (ULONGLONG)fad.nFileSizeLow;
    if (size < ARIA2_LOG_ROTATE_BYTES) return;

    WCHAR backup[MAX_PATH + 8];
    int n = _snwprintf(backup, MAX_PATH + 8, L"%ls.1", log_path);
    if (n < 0 || n >= MAX_PATH + 8) return;
    backup[MAX_PATH + 7] = L'\0';

    /* MOVEFILE_REPLACE_EXISTING replaces the old backup in one step; deleting it
       first would lose the previous log if the rename then failed. */
    MoveFileExW(log_path, backup, MOVEFILE_REPLACE_EXISTING);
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

static bool parse_content_length_ci(const char *headers, size_t hdr_len, size_t *out_len) {
    const char *p = headers;
    const char *end = headers + hdr_len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (line_len > 15 && _strnicmp(p, "content-length:", 15) == 0) {
            const char *v = p + 15;
            while (v < p + line_len && (*v == ' ' || *v == '\t')) v++;
            char *num_end = NULL;
            unsigned long val = strtoul(v, &num_end, 10);
            if (num_end > v) {
                *out_len = (size_t)val;
                return true;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

static bool verify_rpc_http_response(const char *resp, size_t total) {
    if (total < 12 || strncmp(resp, "HTTP/1.", 7) != 0) return false;
    const char *eol = strstr(resp, "\r\n");
    if (!eol) return false;
    const char *sp = (const char *)memchr(resp, ' ', (size_t)(eol - resp));
    if (!sp || (size_t)(eol - sp) < 4 || strncmp(sp, " 200", 4) != 0) {
        return false;
    }
    const char *sep = strstr(resp, "\r\n\r\n");
    if (!sep) return false;
    const char *body = sep + 4;
    return strstr(body, "\"result\"") != NULL && strstr(body, "\"error\"") == NULL;
}

/*
 * Winsock is initialised at most once per process: per-call WSAStartup/WSACleanup
 * only churns the reference count, and a WSACleanup issued by the UI thread while
 * the tracker worker still owns a socket is explicitly not guaranteed to be safe.
 * Process exit reclaims the stack.
 */
static INIT_ONCE g_wsa_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK wsa_init_cb(PINIT_ONCE once, PVOID param, PVOID *context) {
    (void)once;
    (void)param;
    (void)context;
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
}

static bool ensure_winsock(void) {
    return InitOnceExecuteOnce(&g_wsa_once, wsa_init_cb, NULL, NULL) != FALSE;
}

static bool send_local_rpc_ex(int port, const char *json_body, size_t body_len, DWORD timeout_ms) {
    if (port <= 0 || port > 65535) port = 6800;
    if (!ensure_winsock()) {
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
                "Content-Length: %lu\r\n"
                "Connection: close\r\n\r\n",
                port, (unsigned long)body_len);
            if (hdr_len > 0 && hdr_len < (int)sizeof(header) &&
                send_all(sock, header, (size_t)hdr_len) &&
                send_all(sock, json_body, body_len)) {
                char resp[2048];
                size_t total = 0;
                bool have_cl = false;
                size_t expected_total = 0;
                while (total < sizeof(resp) - 1) {
                    int r = recv(sock, resp + total, (int)(sizeof(resp) - 1 - total), 0);
                    if (r <= 0) break;
                    total += (size_t)r;
                    resp[total] = '\0';
                    if (!have_cl) {
                        const char *sep = strstr(resp, "\r\n\r\n");
                        if (sep) {
                            size_t cl = 0;
                            size_t hbytes = (size_t)(sep - resp + 4);
                            if (parse_content_length_ci(resp, hbytes, &cl)) {
                                have_cl = true;
                                expected_total = hbytes + cl;
                            }
                        }
                    }
                    if (have_cl && total >= expected_total) {
                        break;
                    }
                }
                if (total > 0) {
                    resp[total] = '\0';
                    ok = verify_rpc_http_response(resp, total);
                }
            }
        }
        closesocket(sock);
    }

    return ok;
}

static bool send_rpc_simple_method(const Aria2Proc *ctx, const char *method, DWORD timeout_ms) {
    char esc_secret[512] = "";
    if (ctx->running_rpc_secret[0] != '\0') {
        if (aria2_json_escape(ctx->running_rpc_secret, esc_secret, sizeof(esc_secret)) == (size_t)-1) {
            return false;
        }
    }

    char body[768];
    int body_len;
    if (esc_secret[0] != '\0') {
        body_len = _snprintf(
            body, sizeof(body),
            "{\"jsonrpc\":\"2.0\",\"id\":\"quit\",\"method\":\"%s\",\"params\":[\"token:%s\"]}",
            method, esc_secret);
    } else {
        body_len = _snprintf(
            body, sizeof(body),
            "{\"jsonrpc\":\"2.0\",\"id\":\"quit\",\"method\":\"%s\",\"params\":[]}",
            method);
    }
    if (body_len > 0 && body_len < (int)sizeof(body)) {
        return send_local_rpc_ex(ctx->running_rpc_port, body, (size_t)body_len, timeout_ms);
    }
    return false;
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
        LONG gen = InterlockedCompareExchange(&ctx->run_gen, 0, 0);
        PostMessageW(ctx->notify_hwnd, WM_APP_ARIA2_EXITED, (WPARAM)gen, 0);
    }
}

bool aria2_proc_init(Aria2Proc *ctx, HWND notify_hwnd) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->notify_hwnd = notify_hwnd;
    ctx->backoff_ms = ARIA2_BACKOFF_INITIAL_MS;

    resolve_base_paths(ctx);
    reload_conf_cache(ctx);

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
    if (!ctx || ctx->aria2_exe[0] == L'\0') return false;
    if (aria2_proc_is_running(ctx)) {
        return true;
    }

    release_process_handles(ctx);
    aria2_proc_refresh_conf_if_changed(ctx);

    /*
     * The launch mode must follow what is on disk right now, not whatever the
     * cache last saw: a conf written by another tool between two refreshes must
     * be picked up, and a deleted conf must fall back to the no-config launch
     * instead of making aria2c fail on a missing --conf-path.
     */
    const bool has_conf = (ctx->conf_path[0] != L'\0' &&
                           GetFileAttributesW(ctx->conf_path) != INVALID_FILE_ATTRIBUTES);
    if (has_conf != ctx->conf_exists) {
        reload_conf_cache(ctx);
    }

    if (ctx->log_path[0] != L'\0') {
        ensure_parent_dir_exists(ctx->log_path);
        rotate_log_if_needed(ctx->log_path);
    }

    WCHAR cmdline[MAX_PATH * 3 + 128];
    int ncmd;
    if (has_conf) {
        ensure_input_session_file(ctx);
        if (ctx->conf_has_log || ctx->log_path[0] == L'\0') {
            ncmd = _snwprintf(cmdline, sizeof(cmdline) / sizeof(WCHAR),
                              L"\"%ls\" --conf-path=\"%ls\"", ctx->aria2_exe, ctx->conf_path);
        } else {
            ncmd = _snwprintf(cmdline, sizeof(cmdline) / sizeof(WCHAR),
                              L"\"%ls\" --conf-path=\"%ls\" --log=\"%ls\" --log-level=notice",
                              ctx->aria2_exe, ctx->conf_path, ctx->log_path);
        }
    } else if (ctx->log_path[0] != L'\0') {
        ncmd = _snwprintf(cmdline, sizeof(cmdline) / sizeof(WCHAR),
                          L"\"%ls\" --enable-rpc --rpc-listen-all=false --log=\"%ls\" --log-level=notice",
                          ctx->aria2_exe, ctx->log_path);
    } else {
        ncmd = _snwprintf(cmdline, sizeof(cmdline) / sizeof(WCHAR),
                          L"\"%ls\" --enable-rpc --rpc-listen-all=false",
                          ctx->aria2_exe);
    }
    if (ncmd < 0 || (size_t)ncmd >= sizeof(cmdline) / sizeof(WCHAR)) {
        return false;
    }
    cmdline[(sizeof(cmdline) / sizeof(WCHAR)) - 1] = L'\0';

    /* Freeze the settings this process is being launched with. */
    ctx->launch_conf_generation = ctx->conf_generation;
    ctx->running_rpc_enabled = ctx->rpc_enabled;
    ctx->running_rpc_secure = ctx->rpc_secure;
    ctx->running_rpc_port = ctx->rpc_port;
    strncpy(ctx->running_rpc_secret, ctx->rpc_secret, sizeof(ctx->running_rpc_secret) - 1);
    ctx->running_rpc_secret[sizeof(ctx->running_rpc_secret) - 1] = '\0';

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

    /* Prevent Win11 child inheritance of parent EcoQoS efficiency mode */
    aria2_set_process_ecoqos(pi.hProcess, false);

    InterlockedIncrement(&ctx->run_gen);
    InterlockedExchange(&ctx->shutting_down, 0);
    ctx->process_handle = pi.hProcess;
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
            bool exited = false;
            if (ctx->running_rpc_enabled && !ctx->running_rpc_secure &&
                send_rpc_simple_method(ctx, "aria2.shutdown", ARIA2_RPC_TIMEOUT_MS)) {
                exited = (WaitForSingleObject(ctx->process_handle, ARIA2_GRACEFUL_WAIT_MS) == WAIT_OBJECT_0);
                if (!exited && send_rpc_simple_method(ctx, "aria2.forceShutdown", ARIA2_RPC_TIMEOUT_MS)) {
                    exited = (WaitForSingleObject(ctx->process_handle, ARIA2_FORCE_SHUTDOWN_WAIT_MS) == WAIT_OBJECT_0);
                }
            }
            if (!exited) {
                TerminateProcess(ctx->process_handle, 0);
                WaitForSingleObject(ctx->process_handle, 300);
            }
        }
        CloseHandle(ctx->process_handle);
        ctx->process_handle = NULL;
    }
}

/* True when aria2.conf changed after the running process was launched. */
bool aria2_proc_conf_stale(const Aria2Proc *ctx) {
    if (!ctx || !aria2_proc_is_running(ctx)) return false;
    return ctx->conf_generation != ctx->launch_conf_generation;
}

/* The tracker update rewrites bt-tracker and hot-applies it: that change is live,
   so it must not keep nagging about a restart. */
void aria2_proc_mark_conf_applied(Aria2Proc *ctx) {
    if (!ctx) return;
    ctx->launch_conf_generation = ctx->conf_generation;
}

bool aria2_proc_restart(Aria2Proc *ctx) {
    if (!ctx) return false;
    aria2_proc_stop(ctx);
    reload_conf_cache(ctx);
    aria2_proc_reset_backoff(ctx);
    return aria2_proc_start(ctx);
}

/*
 * Shared exponential backoff for both "process exited too early" and
 * "CreateProcess failed" paths. Returns the delay before the next attempt, or 0
 * once the retry budget is exhausted (*out_gave_up set).
 */
static DWORD schedule_retry(Aria2Proc *ctx, bool *out_gave_up) {
    if (ctx->consecutive_failures >= ARIA2_MAX_CONSECUTIVE_FAILURES) {
        if (out_gave_up) *out_gave_up = true;
        return 0;
    }
    ctx->consecutive_failures++;

    DWORD delay = ctx->backoff_ms;
    DWORD next_backoff = ctx->backoff_ms * 2;
    ctx->backoff_ms = (next_backoff > ARIA2_BACKOFF_MAX_MS) ? ARIA2_BACKOFF_MAX_MS : next_backoff;
    return delay;
}

DWORD aria2_proc_on_exited(Aria2Proc *ctx, WPARAM run_gen, bool *out_gave_up) {
    if (out_gave_up) *out_gave_up = false;
    if (!ctx) return 0;

    LONG current_gen = InterlockedCompareExchange(&ctx->run_gen, 0, 0);
    if ((LONG)run_gen != current_gen) {
        return 0;
    }

    if (!ctx->process_handle || WaitForSingleObject(ctx->process_handle, 0) == WAIT_TIMEOUT) {
        return 0;
    }

    release_process_handles(ctx);

    if (is_shutting_down(ctx)) {
        return 0;
    }

    ULONGLONG uptime = GetTickCount64() - ctx->last_start_tick;
    if (uptime >= ARIA2_STABLE_RUNTIME_MS) {
        ctx->backoff_ms = ARIA2_BACKOFF_INITIAL_MS;
        ctx->consecutive_failures = 0;
        return ARIA2_BACKOFF_INITIAL_MS;
    }

    return schedule_retry(ctx, out_gave_up);
}

DWORD aria2_proc_on_start_failed(Aria2Proc *ctx, bool *out_gave_up) {
    if (out_gave_up) *out_gave_up = false;
    if (!ctx) return 0;
    return schedule_retry(ctx, out_gave_up);
}

bool aria2_proc_is_running(const Aria2Proc *ctx) {
    if (!ctx || !ctx->process_handle) return false;
    return WaitForSingleObject(ctx->process_handle, 0) == WAIT_TIMEOUT;
}

void aria2_proc_get_download_dir(Aria2Proc *ctx, WCHAR *out_dir, size_t out_cap) {
    if (!ctx || !out_dir || out_cap == 0) return;

    aria2_proc_refresh_conf_if_changed(ctx);

    DWORD attr = (ctx->download_dir[0] != L'\0')
                     ? GetFileAttributesW(ctx->download_dir)
                     : INVALID_FILE_ATTRIBUTES;
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        wcsncpy(out_dir, ctx->download_dir, out_cap - 1);
    } else {
        /* Missing or pointing at a plain file: fall back to the program folder. */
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
