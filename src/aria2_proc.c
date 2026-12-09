#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>

#include "aria2_proc.h"
#include "resource.h"
#include "conf_text.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    } else if (p[0] == L'\\') {
        p += 1;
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

/*
 * The program folder ends with a separator only when the executable lives at a
 * drive root (see resolve_base_paths). Every join against it has to respect
 * that: producing "E:\\aria2.log" is not just cosmetic, because the value is
 * handed to aria2c as --log= and resolved by its own path handling rather than
 * by the Win32 parser that collapses duplicate separators.
 */
static const WCHAR *base_dir_sep(const WCHAR *base_dir) {
    size_t len = wcslen(base_dir);
    return (len > 0 && base_dir[len - 1] == L'\\') ? L"" : L"\\";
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

    const WCHAR *sep = base_dir_sep(ctx->base_dir);

    int n1 = _snwprintf(ctx->aria2_exe, MAX_PATH, L"%ls%lsaria2c.exe", ctx->base_dir, sep);
    if (n1 < 0 || n1 >= MAX_PATH) ctx->aria2_exe[0] = L'\0';
    else ctx->aria2_exe[MAX_PATH - 1] = L'\0';

    int n2 = _snwprintf(ctx->conf_path, MAX_PATH, L"%ls%lsaria2.conf", ctx->base_dir, sep);
    if (n2 < 0 || n2 >= MAX_PATH) ctx->conf_path[0] = L'\0';
    else ctx->conf_path[MAX_PATH - 1] = L'\0';
}

static void resolve_rel_or_abs_w(const WCHAR *base_dir, const char *utf8_path, WCHAR *out_w, size_t out_cap) {
    if (out_cap == 0) return;
    char norm[ARIA2_CONF_PATH_MAX];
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
    /*
     * MultiByteToWideChar returns the required length including the NUL, so a
     * value at or above MAX_PATH means the conversion was truncated. Treating
     * that as success would hand back a path that points somewhere else - the
     * same class of silent degradation the relative branch below already
     * refuses, so both must reject it.
     */
    int need = MultiByteToWideChar(CP_UTF8, 0, rel, -1, tmp, MAX_PATH);
    if (need <= 0 || need > MAX_PATH) {
        out_w[0] = L'\0';
        return;
    }

    bool has_drive = (((tmp[0] >= L'A' && tmp[0] <= L'Z') ||
                       (tmp[0] >= L'a' && tmp[0] <= L'z')) &&
                      tmp[1] == L':');
    bool is_abs = (tmp[0] == L'\\' || has_drive);
    if (is_abs) {
        /* Bare drive specifier ("D:") means drive-current-dir in Win32, not root;
           canonicalize to "D:\" so directory checks and explorer open the root. */
        if (has_drive && tmp[2] == L'\0') {
            if (out_cap < 4) {
                out_w[0] = L'\0';
                return;
            }
            out_w[0] = tmp[0];
            out_w[1] = L':';
            out_w[2] = L'\\';
            out_w[3] = L'\0';
            return;
        }
        /*
         * Reject rather than truncate, exactly like the relative branch below:
         * a silently shortened path points at some *other* file, and the caller
         * would then open the wrong log or download folder.
         */
        if ((size_t)need > out_cap) {
            out_w[0] = L'\0';
            return;
        }
        memcpy(out_w, tmp, (size_t)need * sizeof(WCHAR));
    } else if (tmp[0] == L'.' && tmp[1] == L'\0') {
        /* "." or "./" resolves directly to base_dir instead of "base_dir\.". */
        size_t blen = wcslen(base_dir);
        if (blen + 1 > out_cap) {
            out_w[0] = L'\0';
            return;
        }
        memcpy(out_w, base_dir, (blen + 1) * sizeof(WCHAR));
    } else {
        int n = _snwprintf(out_w, out_cap, L"%ls%ls%ls", base_dir, base_dir_sep(base_dir), tmp);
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
    ctx->rpc_port = ARIA2_CONF_DEFAULT_RPC_PORT;
    ctx->rpc_secret[0] = '\0';
    ctx->input_file[0] = L'\0';

    int nlog = _snwprintf(ctx->log_path, MAX_PATH, L"%ls%lsaria2.log", ctx->base_dir,
                          base_dir_sep(ctx->base_dir));
    if (nlog < 0 || nlog >= MAX_PATH) ctx->log_path[0] = L'\0';
    else ctx->log_path[MAX_PATH - 1] = L'\0';

    wcsncpy(ctx->download_dir, ctx->base_dir, MAX_PATH - 1);
    ctx->download_dir[MAX_PATH - 1] = L'\0';
}

/*
 * Turn the decoded settings into the concrete paths this process needs. Path
 * resolution is the only Windows-specific part of reading aria2.conf, so it
 * lives here while the actual scanning stays in the portable conf_text module
 * (which is what makes it testable off Windows).
 */
static void apply_conf_settings(Aria2Proc *ctx, const Aria2ConfSettings *st) {
    ctx->rpc_enabled = st->rpc_enabled;
    ctx->rpc_secure = st->rpc_secure;
    ctx->rpc_port = st->rpc_port;
    memcpy(ctx->rpc_secret, st->rpc_secret, sizeof(ctx->rpc_secret));

    if (st->has_log && st->log_path[0] != '\0') {
        WCHAR candidate[MAX_PATH];
        resolve_rel_or_abs_w(ctx->base_dir, st->log_path, candidate, MAX_PATH);
        if (candidate[0] != L'\0') {
            wcsncpy(ctx->log_path, candidate, MAX_PATH - 1);
            ctx->log_path[MAX_PATH - 1] = L'\0';
            ctx->conf_has_log = true;
        }
    }

    if (st->download_dir[0] != '\0') {
        WCHAR candidate[MAX_PATH];
        resolve_rel_or_abs_w(ctx->base_dir, st->download_dir, candidate, MAX_PATH);
        if (candidate[0] != L'\0') {
            wcsncpy(ctx->download_dir, candidate, MAX_PATH - 1);
            ctx->download_dir[MAX_PATH - 1] = L'\0';
        }
    }

    if (st->input_file[0] != '\0') {
        resolve_rel_or_abs_w(ctx->base_dir, st->input_file, ctx->input_file, MAX_PATH);
    }
}

/*
 * The file exists but could not be read completely right now (sharing violation
 * during an atomic rewrite, AV scan, short read, out of memory). A cache that
 * already describes the file is kept untouched, timestamps included, so the
 * next refresh retries without wiping rpc-* and downgrading the exit path to
 * TerminateProcess. A conf seen for the first time still has to select the
 * --conf-path launch, though: launching without it would run aria2c with none
 * of the user's settings. Its timestamps stay zero, so the next refresh retries.
 */
static void note_unreadable_conf(Aria2Proc *ctx) {
    if (!ctx->conf_exists) {
        ctx->conf_generation++;
        reset_conf_derived(ctx, true);
    }
}

/*
 * `known` lets a caller that has just stat'ed the file hand its observation
 * over instead of making this function stat it a second time. Two back-to-back
 * stats can disagree (the file may be rewritten in between), and then the
 * decision to reload and the metadata recorded for that reload would describe
 * two different versions of the file - the cache would be pinned to a mtime
 * that never matches again. NULL means "stat it here".
 */
static void reload_conf_cache(Aria2Proc *ctx, const WIN32_FILE_ATTRIBUTE_DATA *known) {
    if (!ctx) return;
    if (ctx->conf_path[0] == L'\0') {
        if (ctx->conf_exists) {
            ctx->conf_generation++;
        }
        reset_conf_derived(ctx, false);
        return;
    }

    WIN32_FILE_ATTRIBUTE_DATA local;
    const WIN32_FILE_ATTRIBUTE_DATA *fad = known;
    if (!fad) {
        if (!GetFileAttributesExW(ctx->conf_path, GetFileExInfoStandard, &local)) {
            DWORD err = GetLastError();
            if (!ctx->conf_exists || err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                ctx->conf_generation++;
                reset_conf_derived(ctx, false);
            }
            return;
        }
        fad = &local;
    }

    if (fad->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        ctx->conf_generation++;
        reset_conf_derived(ctx, false);
        return;
    }

    ULONGLONG stat_size = ((ULONGLONG)fad->nFileSizeHigh << 32) | (ULONGLONG)fad->nFileSizeLow;

    /* An empty or oversized conf is accepted without parsing: the launch mode
       only needs "a conf exists", and slurping >512 KB is not worth the memory.
       The timestamps are recorded so the next refresh does not retry forever. */
    if (stat_size == 0 || stat_size > ARIA2_CONF_MAX_BYTES) {
        ctx->conf_generation++;
        reset_conf_derived(ctx, true);
        ctx->conf_mtime = fad->ftLastWriteTime;
        ctx->conf_size_low = fad->nFileSizeLow;
        ctx->conf_size_high = fad->nFileSizeHigh;
        return;
    }

    HANDLE hfile = CreateFileW(ctx->conf_path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hfile == INVALID_HANDLE_VALUE) {
        note_unreadable_conf(ctx);
        return;
    }

    /*
     * Query metadata from the open handle so the byte count we read and the
     * timestamps we pin describe the exact same file instance even if
     * aria2.conf was atomically replaced between stat and CreateFileW.
     */
    BY_HANDLE_FILE_INFORMATION finfo;
    if (!GetFileInformationByHandle(hfile, &finfo)) {
        CloseHandle(hfile);
        note_unreadable_conf(ctx);
        return;
    }
    if (finfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        CloseHandle(hfile);
        ctx->conf_generation++;
        reset_conf_derived(ctx, false);
        return;
    }
    ULONGLONG fsize = ((ULONGLONG)finfo.nFileSizeHigh << 32) | (ULONGLONG)finfo.nFileSizeLow;
    if (fsize == 0 || fsize > ARIA2_CONF_MAX_BYTES) {
        CloseHandle(hfile);
        ctx->conf_generation++;
        reset_conf_derived(ctx, true);
        ctx->conf_mtime = finfo.ftLastWriteTime;
        ctx->conf_size_low = finfo.nFileSizeLow;
        ctx->conf_size_high = finfo.nFileSizeHigh;
        return;
    }

    char stack_buf[2048];
    bool use_heap = ((size_t)fsize + 1 > sizeof(stack_buf));
    char *buf = use_heap ? (char *)malloc((size_t)fsize + 1) : stack_buf;
    if (!buf) {
        CloseHandle(hfile);
        note_unreadable_conf(ctx);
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
        note_unreadable_conf(ctx);
        return;
    }

    ctx->conf_generation++;
    reset_conf_derived(ctx, true);
    {
        Aria2ConfSettings st;
        aria2_conf_parse_settings(buf, bytes_read, true, &st);
        apply_conf_settings(ctx, &st);
    }
    ctx->conf_mtime = finfo.ftLastWriteTime;
    ctx->conf_size_low = finfo.nFileSizeLow;
    ctx->conf_size_high = finfo.nFileSizeHigh;

    if (use_heap) free(buf);
}

void aria2_proc_refresh_conf_if_changed(Aria2Proc *ctx) {
    if (!ctx || ctx->conf_path[0] == L'\0') return;

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(ctx->conf_path, GetFileExInfoStandard, &fad)) {
        DWORD err = GetLastError();
        /* Only a definitive "gone" resets the cache; transient failures keep it. */
        if (ctx->conf_exists && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) {
            ctx->conf_generation++;
            reset_conf_derived(ctx, false);
        }
        return;
    }

    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        if (ctx->conf_exists) {
            ctx->conf_generation++;
            reset_conf_derived(ctx, false);
        }
        return;
    }

    if (!ctx->conf_exists ||
        fad.ftLastWriteTime.dwLowDateTime != ctx->conf_mtime.dwLowDateTime ||
        fad.ftLastWriteTime.dwHighDateTime != ctx->conf_mtime.dwHighDateTime ||
        fad.nFileSizeLow != ctx->conf_size_low ||
        fad.nFileSizeHigh != ctx->conf_size_high) {
        reload_conf_cache(ctx, &fad);
    }
}

/* Re-arm the automatic restart after the give-up latch was set. */
bool aria2_proc_rearm_if_gave_up(Aria2Proc *ctx) {
    if (!ctx) return false;
    return aria2_retry_rearm(&ctx->retry);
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
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return;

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

static bool send_http_post(SOCKET sock, const char *hdr, size_t hdr_len,
                           const char *body, size_t body_len) {
    if (hdr_len > (size_t)INT_MAX || body_len > (size_t)INT_MAX) return false;

    WSABUF bufs[2];
    bufs[0].buf = (CHAR *)hdr;
    bufs[0].len = (ULONG)hdr_len;
    bufs[1].buf = (CHAR *)body;
    bufs[1].len = (ULONG)body_len;

    DWORD idx = 0;
    while (idx < 2) {
        if (bufs[idx].len == 0) {
            idx++;
            continue;
        }
        DWORD sent = 0;
        if (WSASend(sock, bufs + idx, 2 - idx, &sent, 0, NULL, NULL) != 0 || sent == 0) {
            return false;
        }
        while (idx < 2 && sent >= bufs[idx].len) {
            sent -= bufs[idx].len;
            bufs[idx].len = 0;
            idx++;
        }
        if (idx < 2 && sent > 0) {
            bufs[idx].buf += sent;
            bufs[idx].len -= sent;
        }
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
            const char *line_end = p + line_len;
            while (v < line_end && (*v == ' ' || *v == '\t')) v++;
            if (v < line_end && *v >= '0' && *v <= '9') {
                size_t val = 0;
                bool overflow = false;
                while (v < line_end && *v >= '0' && *v <= '9') {
                    size_t digit = (size_t)(*v - '0');
                    if (val > (SIZE_MAX - digit) / 10) {
                        overflow = true;
                        break;
                    }
                    val = val * 10 + digit;
                    v++;
                }
                while (v < line_end && (*v == ' ' || *v == '\t' || *v == '\r')) v++;
                if (!overflow && v == line_end) {
                    *out_len = val;
                    return true;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

/*
 * A 200 status is not enough: aria2 answers JSON-RPC errors with 200 as well,
 * so the body has to carry a result and no error object. Both checks are made
 * against the *body* only - searching the whole response could match a header -
 * and the caller always NUL-terminates the buffer before calling this.
 */
static bool verify_rpc_http_response(const char *resp, size_t total) {
    if (total < 12 || strncmp(resp, "HTTP/1.", 7) != 0) return false;
    const char *eol = strstr(resp, "\r\n");
    if (!eol) return false;
    const char *sp = (const char *)memchr(resp, ' ', (size_t)(eol - resp));
    if (!sp || (size_t)(eol - sp) < 4 || strncmp(sp, " 200", 4) != 0 ||
        ((size_t)(eol - sp) > 4 && sp[4] != ' ')) {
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
    if (port <= 0 || port > 65535) port = ARIA2_CONF_DEFAULT_RPC_PORT;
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
                send_http_post(sock, header, (size_t)hdr_len, json_body, body_len)) {
                char resp[2048];
                size_t total = 0;
                bool headers_parsed = false;
                bool have_cl = false;
                size_t expected_total = 0;
                ULONGLONG recv_start = GetTickCount64();
                DWORD cur_rcvtimeo = timeout_ms;
                while (total < sizeof(resp) - 1) {
                    ULONGLONG elapsed = GetTickCount64() - recv_start;
                    if (elapsed >= (ULONGLONG)timeout_ms) {
                        break;
                    }
                    DWORD remain_ms = (DWORD)((ULONGLONG)timeout_ms - elapsed);
                    if (remain_ms != cur_rcvtimeo) {
                        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
                                   (const char *)&remain_ms, sizeof(remain_ms));
                        cur_rcvtimeo = remain_ms;
                    }
                    int r = recv(sock, resp + total, (int)(sizeof(resp) - 1 - total), 0);
                    if (r <= 0) break;
                    total += (size_t)r;
                    resp[total] = '\0';
                    if (!headers_parsed) {
                        const char *sep = strstr(resp, "\r\n\r\n");
                        if (sep) {
                            headers_parsed = true;
                            size_t cl = 0;
                            size_t hbytes = (size_t)(sep - resp + 4);
                            if (parse_content_length_ci(resp, hbytes, &cl)) {
                                have_cl = true;
                                size_t max_body = sizeof(resp) - 1 - hbytes;
                                expected_total = hbytes + (cl < max_body ? cl : max_body);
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
    char esc_secret[ARIA2_CONF_SECRET_MAX * 2] = "";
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

    char esc_secret[ARIA2_CONF_SECRET_MAX * 2] = "";
    size_t esc_secret_len = 0;
    if (rpc_secret[0] != '\0') {
        esc_secret_len = aria2_json_escape(rpc_secret, esc_secret, sizeof(esc_secret));
        if (esc_secret_len == (size_t)-1) {
            return false;
        }
    }

    size_t trk_len = strlen(trackers_csv);
    if (trk_len > (SIZE_MAX - 256 - esc_secret_len) / 2) {
        return false;
    }

    size_t cap = trk_len * 2 + esc_secret_len + 256;
    char *body = (char *)malloc(cap);
    if (!body) return false;

    int prefix_len;
    if (esc_secret_len > 0) {
        prefix_len = _snprintf(
            body, cap,
            "{\"jsonrpc\":\"2.0\",\"id\":\"trk\",\"method\":\"aria2.changeGlobalOption\","
            "\"params\":[\"token:%s\",{\"bt-tracker\":\"",
            esc_secret);
    } else {
        prefix_len = _snprintf(
            body, cap,
            "{\"jsonrpc\":\"2.0\",\"id\":\"trk\",\"method\":\"aria2.changeGlobalOption\","
            "\"params\":[{\"bt-tracker\":\"");
    }

    bool ok = false;
    if (prefix_len > 0 && (size_t)prefix_len + 5 < cap) {
        size_t pos = (size_t)prefix_len;
        size_t esc_trk_len = aria2_json_escape(trackers_csv, body + pos, cap - pos - 4);
        if (esc_trk_len != (size_t)-1) {
            pos += esc_trk_len;
            memcpy(body + pos, "\"}]}", 5);
            pos += 4;
            ok = send_local_rpc_ex(rpc_port, body, pos, 800);
        }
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

void aria2_proc_init(Aria2Proc *ctx, HWND notify_hwnd) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->notify_hwnd = notify_hwnd;
    aria2_retry_init(&ctx->retry);

    resolve_base_paths(ctx);
    reload_conf_cache(ctx, NULL);

    ctx->job_handle = CreateJobObjectW(NULL, NULL);
    if (ctx->job_handle) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        memset(&jeli, 0, sizeof(jeli));
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(ctx->job_handle, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }
}

static bool aria2_proc_start_ex(Aria2Proc *ctx, bool force_reload) {
    if (!ctx || ctx->aria2_exe[0] == L'\0') return false;
    if (aria2_proc_is_running(ctx)) {
        return true;
    }

    release_process_handles(ctx);

    /*
     * The launch mode must follow what is on disk right now, not whatever the
     * cache last saw: a conf written by another tool between two refreshes must
     * be picked up, and a deleted conf must fall back to the no-config launch
     * instead of making aria2c fail on a missing --conf-path. Both paths keep
     * the existing cache on a transient stat failure instead of downgrading to
     * the no-config launch.
     */
    if (force_reload) {
        reload_conf_cache(ctx, NULL);
    } else {
        aria2_proc_refresh_conf_if_changed(ctx);
    }
    const bool has_conf = ctx->conf_exists;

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

    if (ResumeThread(pi.hThread) == (DWORD)-1) {
        CloseHandle(pi.hThread);
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        return false;
    }
    CloseHandle(pi.hThread);

    /* Freeze the settings this process was launched with. */
    ctx->launch_conf_generation = ctx->conf_generation;
    ctx->running_rpc_enabled = ctx->rpc_enabled;
    ctx->running_rpc_secure = ctx->rpc_secure;
    ctx->running_rpc_port = ctx->rpc_port;
    memcpy(ctx->running_rpc_secret, ctx->rpc_secret, sizeof(ctx->running_rpc_secret));
    ctx->running_rpc_secret[sizeof(ctx->running_rpc_secret) - 1] = '\0';
    wcsncpy(ctx->running_log_path, ctx->log_path, MAX_PATH - 1);
    ctx->running_log_path[MAX_PATH - 1] = L'\0';

    InterlockedIncrement(&ctx->run_gen);
    InterlockedExchange(&ctx->shutting_down, 0);
    ctx->process_handle = pi.hProcess;
    ctx->last_start_tick = GetTickCount64();

    if (!RegisterWaitForSingleObject(&ctx->wait_handle, ctx->process_handle,
                                     on_process_exit_cb, ctx, INFINITE, WT_EXECUTEONLYONCE)) {
        ctx->wait_handle = NULL;
    }
    return true;
}

bool aria2_proc_start(Aria2Proc *ctx) {
    return aria2_proc_start_ex(ctx, false);
}

static void aria2_proc_stop(Aria2Proc *ctx) {
    if (!ctx) return;

    InterlockedExchange(&ctx->shutting_down, 1);
    InterlockedIncrement(&ctx->run_gen);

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
    aria2_retry_reset(&ctx->retry);
    return aria2_proc_start_ex(ctx, true);
}

/* Retry policy lives in retry.c so it can be tested without Win32. */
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
    return (DWORD)aria2_retry_on_exit(&ctx->retry, uptime, out_gave_up);
}

DWORD aria2_proc_on_start_failed(Aria2Proc *ctx, bool *out_gave_up) {
    if (out_gave_up) *out_gave_up = false;
    if (!ctx) return 0;
    return (DWORD)aria2_retry_on_failure(&ctx->retry, out_gave_up);
}

bool aria2_proc_is_running(const Aria2Proc *ctx) {
    if (!ctx || !ctx->process_handle) return false;
    return WaitForSingleObject(ctx->process_handle, 0) == WAIT_TIMEOUT;
}

bool aria2_proc_needs_poll(const Aria2Proc *ctx) {
    return ctx && ctx->process_handle != NULL && ctx->wait_handle == NULL;
}

LONG aria2_proc_current_gen(const Aria2Proc *ctx) {
    if (!ctx) return 0;
    /* Written only by this (UI) thread, so a plain volatile read is exact. */
    return ctx->run_gen;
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

const WCHAR *aria2_proc_active_log_path(const Aria2Proc *ctx) {
    if (!ctx) return L"";
    if (aria2_proc_is_running(ctx) && ctx->running_log_path[0] != L'\0') {
        return ctx->running_log_path;
    }
    return ctx->log_path;
}

void aria2_proc_cleanup(Aria2Proc *ctx) {
    if (!ctx) return;
    aria2_proc_stop(ctx);
    if (ctx->job_handle) {
        CloseHandle(ctx->job_handle);
        ctx->job_handle = NULL;
    }
}
