/*
 * Host-native regression tests for src/aria2_proc.c using mock Win32/Winsock layers.
 *
 * Built ONLY on non-WIN32 hosts (tests/mock_win provides <windows.h>, <winsock2.h>,
 * <wincrypt.h>). This file directly includes ../src/aria2_proc.c so internal static
 * helpers can be exercised; CMake links real src/conf_text.c, src/rpc_proto.c and
 * src/retry.c. All time advances happen on a virtual GetTickCount64 clock.
 *
 * Upstream behavior modelled here:
 *   - aria2's event loop is single-threaded: saveSession runs SessionSerializer::save
 *     synchronously (writing __temp then atomically renaming at completion instant),
 *     blocking subsequent RPC dispatch until the write completes.
 *   - aria2.shutdown and aria2.forceShutdown both only queue TimedHaltCommand(3s);
 *     they return result:"OK" immediately and do not exit the process for 3 seconds.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "windows.h"
#include "winsock2.h"
#include "wincrypt.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        abort(); \
    } \
} while (0)

/* ---------------- Mock state & models ---------------- */
static ULONGLONG g_tick = 100000;
static int g_sleep_calls = 0;
static ULONGLONG g_sleep_total_ms = 0;
static DWORD g_last_error = 0;
static const WCHAR *g_mod_name = L"C:\\app\\Aria2Manager.exe";

#define MAX_VFILES 64
typedef struct VFile {
    int used;
    int is_dir;
    int exists;
    WCHAR path[MAX_PATH];
    char *content;
    size_t len;
    FILETIME mtime;
    int attr_fail_times;
    DWORD attr_fail_err;
    int open_fail_times;
    DWORD open_fail_err;
} VFile;

static VFile g_files[MAX_VFILES];

typedef struct OpenHandle {
    uint64_t kind; /* 0xA11CE */
    VFile *vf;
    size_t len;
    size_t pos;
    char *data;
    BY_HANDLE_FILE_INFORMATION info;
} OpenHandle;

typedef struct MockProc {
    uint64_t kind; /* 0xB22CE */
    int alive;
    ULONGLONG halt_at;
    int terminated;
    int closed;
    int assigned_to_job;
} MockProc;

static MockProc g_procs[32];
static int g_proc_count = 0;
static WCHAR g_last_cmdline[4096];
static WCHAR g_last_app[MAX_PATH];
static int g_terminate_calls = 0;
static unsigned int g_last_terminate_code = 0;
static DWORD g_resume_thread_ret = 1;
static int g_assign_job_ret = 1;
static int g_assign_job_calls = 0;
static int g_create_file_total_calls = 0;
static int g_create_file_unc_count = 0;
static int g_unc_attr_ex_calls = 0;
static int g_read_file_calls = 0;

/* Fake TCP socket model */
typedef struct FakeSock {
    int used;
    int nonblock;
    ULONGLONG connect_ready_at;
    DWORD rcvtimeo;
    DWORD sndtimeo;
    char tx[8192];
    size_t tx_len;
    char rx[8192];
    size_t rx_len;
    size_t rx_pos;
    ULONGLONG rx_ready_at;
    size_t drip_bytes;
    ULONGLONG drip_interval_ms;
    ULONGLONG last_drip_at;
    int partial_send_bytes;
    ULONGLONG partial_send_cost_ms;
    int silent;
} FakeSock;

static FakeSock g_socks[8];
static int g_closesocket_calls = 0;
static int g_wsa_startup_calls = 0;
static int g_wsa_cleanup_calls = 0;
static int g_connect_calls = 0;
static int g_ioctl_fail = 0;
static int g_rpc_allow_connect = 1;
static int g_all_silent = 0;
static int g_omit_content_length = 0;
static int g_recv_err_after_rx = 0;
static DWORD g_term_exit_delay_ms = 0;
static int g_fail_connect_after_closes = 0;
static int g_rpc_json_error = 0;
static int g_wsa_last_err = 10035;
static int g_so_err = 0;
static int g_move_file_calls = 0;
static WCHAR g_last_move_dst[MAX_PATH + 16];
static int g_get_attr_unc_calls = 0;

static int g_sim_save_session_ms = 20;
static int g_sim_shutdown_delay_ms = 3000;
static ULONGLONG g_save_done_at = 0;
static ULONGLONG g_loop_busy_until = 0;
static int g_session_persisted = 0;
static int g_partial_send_bytes = 0;
static ULONGLONG g_partial_send_cost_ms = 0;
static size_t g_drip_bytes = 0;
static ULONGLONG g_drip_interval_ms = 0;

static int g_save_calls = 0;
static int g_shutdown_calls = 0;
static int g_force_shutdown_calls = 0;
static char g_last_save_body[2048];
static char g_last_shutdown_body[2048];

static int g_crypt_fail = 0;
static int g_crypt_acquire_calls = 0;
static BYTE g_crypt_seed = 0x31;

static int g_mutate_conf_on_read = 0;
static const char *g_conf_rewrite_during_read = NULL;
static DWORD g_conf_rewrite_mtime = 2002;

static int wicmp(const WCHAR *a, const WCHAR *b) {
    while (*a && *b) {
        WCHAR ca = (*a >= L'A' && *a <= L'Z') ? *a + 32 : *a;
        WCHAR cb = (*b >= L'A' && *b <= L'Z') ? *b + 32 : *b;
        if (ca != cb) return (int)ca - (int)cb;
        a++; b++;
    }
    return (int)*a - (int)*b;
}

static VFile *find_vfile(const WCHAR *path) {
    for (int i = 0; i < MAX_VFILES; ++i) {
        if (g_files[i].used && wicmp(g_files[i].path, path) == 0) return &g_files[i];
    }
    return NULL;
}

static VFile *put_vfile(const WCHAR *path, const char *content, size_t len, DWORD mtime_lo) {
    VFile *vf = find_vfile(path);
    if (!vf) {
        for (int i = 0; i < MAX_VFILES; ++i) {
            if (!g_files[i].used) { vf = &g_files[i]; break; }
        }
    }
    CHECK(vf != NULL);
    char *owned = (char *)malloc(len + 1);
    CHECK(owned != NULL);
    memcpy(owned, content, len);
    owned[len] = '\0';
    free(vf->content);
    memset(vf, 0, sizeof(*vf));
    vf->used = 1;
    vf->exists = 1;
    CHECK(wcslen(path) < MAX_PATH);
    wcscpy(vf->path, path);
    vf->content = owned;
    vf->len = len;
    vf->mtime.dwLowDateTime = mtime_lo;
    vf->mtime.dwHighDateTime = 1;
    return vf;
}

static void put_vdir(const WCHAR *path) {
    VFile *vf = put_vfile(path, "", 0, 1);
    vf->is_dir = 1;
}

static void clear_vfs(void) {
    for (int i = 0; i < MAX_VFILES; ++i) free(g_files[i].content);
    memset(g_files, 0, sizeof(g_files));
}

static int any_process_alive(void) {
    for (int i = 0; i < g_proc_count; ++i) {
        if (g_procs[i].alive) return 1;
    }
    return 0;
}

static void advance_time(ULONGLONG now) {
    if (now > g_tick) g_tick = now;
    if (g_save_done_at) {
        if (!any_process_alive()) {
            /* Writer terminated before SessionSerializer finished atomic rename. */
            g_save_done_at = 0;
        } else if (g_tick >= g_save_done_at) {
            g_session_persisted = 1;
            g_save_done_at = 0;
        }
    }
    for (int i = 0; i < g_proc_count; ++i) {
        MockProc *p = &g_procs[i];
        if (p->alive && p->halt_at && g_tick >= p->halt_at) {
            p->alive = 0;
        }
    }
}

static void reset_mocks(void) {
    clear_vfs();
    put_vdir(L"C:\\");
    put_vdir(L"C:\\app");
    g_tick = 100000;
    g_sleep_calls = 0;
    g_sleep_total_ms = 0;
    g_last_error = 0;
    g_proc_count = 0;
    g_terminate_calls = 0;
    g_last_terminate_code = 0;
    g_resume_thread_ret = 1;
    g_assign_job_ret = 1;
    g_assign_job_calls = 0;
    g_create_file_total_calls = 0;
    g_create_file_unc_count = 0;
    g_unc_attr_ex_calls = 0;
    g_get_attr_unc_calls = 0;
    g_wsa_last_err = 10035;
    g_so_err = 0;
    g_move_file_calls = 0;
    g_last_move_dst[0] = L'\0';
    g_read_file_calls = 0;
    g_closesocket_calls = 0;
    g_wsa_startup_calls = 0;
    g_wsa_cleanup_calls = 0;
    g_connect_calls = 0;
    g_ioctl_fail = 0;
    g_rpc_allow_connect = 1;
    g_all_silent = 0;
    g_omit_content_length = 0;
    g_recv_err_after_rx = 0;
    g_term_exit_delay_ms = 0;
    g_fail_connect_after_closes = 0;
    g_rpc_json_error = 0;
    g_sim_save_session_ms = 20;
    g_sim_shutdown_delay_ms = 3000;
    g_save_done_at = 0;
    g_loop_busy_until = 0;
    g_session_persisted = 0;
    g_partial_send_bytes = 0;
    g_partial_send_cost_ms = 0;
    g_drip_bytes = 0;
    g_drip_interval_ms = 0;
    g_save_calls = 0;
    g_shutdown_calls = 0;
    g_force_shutdown_calls = 0;
    g_last_save_body[0] = '\0';
    g_last_shutdown_body[0] = '\0';
    g_crypt_fail = 0;
    g_crypt_acquire_calls = 0;
    g_crypt_seed = 0x31;
    g_mutate_conf_on_read = 0;
    g_conf_rewrite_during_read = NULL;
    memset(g_procs, 0, sizeof(g_procs));
    memset(g_socks, 0, sizeof(g_socks));
    g_last_cmdline[0] = L'\0';
    g_last_app[0] = L'\0';
}

static void build_rpc_response(FakeSock *s) {
    s->rx_len = 0;
    s->rx_pos = 0;
    s->last_drip_at = 0;
    s->drip_bytes = g_drip_bytes;
    s->drip_interval_ms = g_drip_interval_ms;
    const char *body = strstr(s->tx, "\r\n\r\n");
    if (!body) return;
    body += 4;

    ULONGLONG exec_start = (g_tick > g_loop_busy_until) ? g_tick : g_loop_busy_until;
    if (strstr(body, "\"method\":\"aria2.saveSession\"")) {
        g_save_calls++;
        snprintf(g_last_save_body, sizeof(g_last_save_body), "%s", body);
        ULONGLONG done = exec_start + (ULONGLONG)g_sim_save_session_ms;
        s->rx_ready_at = done;
        g_loop_busy_until = done;
        g_save_done_at = done;
    } else {
        s->rx_ready_at = exec_start;
        g_loop_busy_until = exec_start + 1;
        if (strstr(body, "\"method\":\"aria2.forceShutdown\"")) {
            g_force_shutdown_calls++;
            for (int i = 0; i < g_proc_count; ++i) {
                if (g_procs[i].alive) {
                    ULONGLONG target = exec_start + (ULONGLONG)g_sim_shutdown_delay_ms;
                    if (!g_procs[i].halt_at || target < g_procs[i].halt_at) g_procs[i].halt_at = target;
                }
            }
        } else if (strstr(body, "\"method\":\"aria2.shutdown\"")) {
            g_shutdown_calls++;
            snprintf(g_last_shutdown_body, sizeof(g_last_shutdown_body), "%s", body);
            for (int i = 0; i < g_proc_count; ++i) {
                if (g_procs[i].alive) {
                    ULONGLONG target = exec_start + (ULONGLONG)g_sim_shutdown_delay_ms;
                    if (!g_procs[i].halt_at || target < g_procs[i].halt_at) g_procs[i].halt_at = target;
                }
            }
        }
    }
    const char *jb = g_rpc_json_error
        ? "{\"jsonrpc\":\"2.0\",\"id\":\"quit\",\"error\":{\"code\":-32601,\"message\":\"err\"}}"
        : "{\"jsonrpc\":\"2.0\",\"id\":\"quit\",\"result\":\"OK\"}";
    char hdr[256];
    if (g_omit_content_length) {
        snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 200 OK\r\nContent-Type: application/json-rpc\r\nConnection: close\r\n\r\n");
    } else {
        snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 200 OK\r\nContent-Type: application/json-rpc\r\nContent-Length: %lu\r\nConnection: close\r\n\r\n",
                 (unsigned long)strlen(jb));
    }
    s->rx_len = (size_t)snprintf(s->rx, sizeof(s->rx), "%s%s", hdr, jb);
}

/* ---------------- Winsock mocks ---------------- */
static int WSAAPI mock_WSAStartup(WORD v, LPWSADATA d) {
    (void)v; (void)d; g_wsa_startup_calls++; return 0;
}
static int WSAAPI mock_WSACleanup(void) { g_wsa_cleanup_calls++; return 0; }
static int WSAAPI mock_WSAGetLastError(void) { return g_wsa_last_err; }
static SOCKET WSAAPI mock_socket(int af, int type, int proto) {
    (void)af; (void)type; (void)proto;
    for (int i = 0; i < 8; ++i) {
        if (!g_socks[i].used) {
            memset(&g_socks[i], 0, sizeof(g_socks[i]));
            g_socks[i].used = 1;
            g_socks[i].rcvtimeo = 5000;
            g_socks[i].sndtimeo = 5000;
            g_socks[i].connect_ready_at = g_tick;
            g_socks[i].partial_send_bytes = g_partial_send_bytes;
            g_socks[i].partial_send_cost_ms = g_partial_send_cost_ms;
            g_socks[i].silent = g_all_silent;
            return (SOCKET)(i + 10);
        }
    }
    return INVALID_SOCKET;
}
static int WSAAPI mock_setsockopt(SOCKET sock, int level, int opt, const char *optval, int optlen) {
    (void)level; (void)optlen;
    FakeSock *s = &g_socks[(int)sock - 10];
    if (opt == SO_RCVTIMEO) memcpy(&s->rcvtimeo, optval, sizeof(DWORD));
    if (opt == SO_SNDTIMEO) memcpy(&s->sndtimeo, optval, sizeof(DWORD));
    return 0;
}
static int WSAAPI mock_getsockopt(SOCKET sock, int level, int opt, char *optval, int *optlen) {
    (void)level; (void)opt; (void)optlen; (void)sock;
    int val = g_so_err;
    memcpy(optval, &val, sizeof(int));
    return 0;
}
static int WSAAPI mock_ioctlsocket(SOCKET sock, long cmd, u_long *arg) {
    (void)cmd;
    FakeSock *s = &g_socks[(int)sock - 10];
    if (g_ioctl_fail) return -1;
    s->nonblock = (int)*arg;
    return 0;
}
static int WSAAPI mock_connect(SOCKET sock, const struct sockaddr *addr, int len) {
    (void)addr; (void)len;
    g_connect_calls++;
    FakeSock *s = &g_socks[(int)sock - 10];
    if (!g_rpc_allow_connect || (g_fail_connect_after_closes > 0 && g_closesocket_calls >= g_fail_connect_after_closes)) {
        s->connect_ready_at = g_tick + 100000;
        return -1;
    }
    s->connect_ready_at = g_tick;
    if (s->nonblock) return -1;
    return 0;
}
static int WSAAPI mock_select(int nfds, fd_set *rfds, fd_set *wfds, fd_set *efds, const struct timeval *tv) {
    (void)nfds; (void)rfds; (void)efds;
    ULONGLONG wait_ms = (ULONGLONG)tv->tv_sec * 1000ULL + (ULONGLONG)tv->tv_usec / 1000ULL;
    if (wfds && wfds->fd_count > 0) {
        FakeSock *s = &g_socks[(int)wfds->fd_array[0] - 10];
        if (s->connect_ready_at <= g_tick + wait_ms) {
            advance_time(s->connect_ready_at);
            return 1;
        }
    }
    advance_time(g_tick + wait_ms);
    if (wfds) wfds->fd_count = 0;
    return 0;
}
static int WSAAPI mock_WSASend(SOCKET sock, LPWSABUF bufs, DWORD count, LPDWORD sent, DWORD flags, void *ov, void *cr) {
    (void)flags; (void)ov; (void)cr;
    FakeSock *s = &g_socks[(int)sock - 10];
    size_t total = 0;
    for (DWORD i = 0; i < count; ++i) total += bufs[i].len;
    size_t max_send = total;
    if (s->partial_send_bytes > 0 && max_send > (size_t)s->partial_send_bytes) max_send = (size_t)s->partial_send_bytes;
    if (max_send > sizeof(s->tx) - s->tx_len - 1) max_send = sizeof(s->tx) - s->tx_len - 1;
    if (s->partial_send_cost_ms) {
        if (s->partial_send_cost_ms > s->sndtimeo) {
            advance_time(g_tick + s->sndtimeo);
            return -1;
        }
        advance_time(g_tick + s->partial_send_cost_ms);
    }
    size_t copied = 0;
    for (DWORD i = 0; i < count && copied < max_send; ++i) {
        size_t n = bufs[i].len;
        if (n > max_send - copied) n = max_send - copied;
        memcpy(s->tx + s->tx_len, bufs[i].buf, n);
        s->tx_len += n;
        copied += n;
    }
    s->tx[s->tx_len] = '\0';
    *sent = (DWORD)copied;
    const char *sep = strstr(s->tx, "\r\n\r\n");
    if (sep) {
        const char *clp = strstr(s->tx, "Content-Length: ");
        if (clp) {
            size_t cl = (size_t)strtoul(clp + 16, NULL, 10);
            size_t hbytes = (size_t)(sep - s->tx) + 4;
            if (s->tx_len >= hbytes + cl) {
                if (!s->silent) build_rpc_response(s);
                else s->rx_len = 0;
                s->tx_len = 0;
                s->tx[0] = '\0';
            }
        }
    }
    return 0;
}
static int WSAAPI mock_recv(SOCKET sock, char *buf, int len, int flags) {
    (void)flags;
    FakeSock *s = &g_socks[(int)sock - 10];
    if (s->rx_pos >= s->rx_len) {
        if (s->rx_len > 0) return g_recv_err_after_rx ? -1 : 0;
        advance_time(g_tick + s->rcvtimeo);
        return -1;
    }
    if (g_tick < s->rx_ready_at) {
        ULONGLONG diff = s->rx_ready_at - g_tick;
        if (diff > (ULONGLONG)s->rcvtimeo) {
            advance_time(g_tick + s->rcvtimeo);
            return -1;
        }
        advance_time(s->rx_ready_at);
    }
    if (s->last_drip_at && s->drip_interval_ms) {
        ULONGLONG next = s->last_drip_at + s->drip_interval_ms;
        if (next > g_tick) {
            if (next - g_tick > (ULONGLONG)s->rcvtimeo) { advance_time(g_tick + s->rcvtimeo); return -1; }
            advance_time(next);
        }
    }
    size_t avail = s->rx_len - s->rx_pos;
    size_t n = avail;
    if (s->drip_bytes && n > s->drip_bytes) n = s->drip_bytes;
    if ((size_t)len < n) n = (size_t)len;
    memcpy(buf, s->rx + s->rx_pos, n);
    s->rx_pos += n;
    s->last_drip_at = g_tick;
    return (int)n;
}
static int WSAAPI mock_closesocket(SOCKET sock) {
    int idx = (int)sock - 10;
    if (idx >= 0 && idx < 8) g_socks[idx].used = 0;
    g_closesocket_calls++;
    return 0;
}

void *WINAPI GetProcAddress(HMODULE mod, const char *name) {
    (void)mod;
    if (strcmp(name, "SetProcessInformation") == 0) return NULL;
    if (strcmp(name, "WSAStartup") == 0) return (void *)mock_WSAStartup;
    if (strcmp(name, "WSACleanup") == 0) return (void *)mock_WSACleanup;
    if (strcmp(name, "WSAGetLastError") == 0) return (void *)mock_WSAGetLastError;
    if (strcmp(name, "socket") == 0) return (void *)mock_socket;
    if (strcmp(name, "setsockopt") == 0) return (void *)mock_setsockopt;
    if (strcmp(name, "getsockopt") == 0) return (void *)mock_getsockopt;
    if (strcmp(name, "ioctlsocket") == 0) return (void *)mock_ioctlsocket;
    if (strcmp(name, "connect") == 0) return (void *)mock_connect;
    if (strcmp(name, "select") == 0) return (void *)mock_select;
    if (strcmp(name, "WSASend") == 0) return (void *)mock_WSASend;
    if (strcmp(name, "recv") == 0) return (void *)mock_recv;
    if (strcmp(name, "closesocket") == 0) return (void *)mock_closesocket;
    return NULL;
}

/* ---------------- CAPI crypto mocks ---------------- */
BOOL WINAPI CryptAcquireContextW(HCRYPTPROV *phProv, LPCWSTR container, LPCWSTR provider,
                                 DWORD prov_type, DWORD flags) {
    (void)container; (void)provider; (void)prov_type; (void)flags;
    if (g_crypt_fail) { g_last_error = ERROR_ACCESS_DENIED; return FALSE; }
    g_crypt_acquire_calls++;
    *phProv = (HCRYPTPROV)0xC0FFEE;
    return TRUE;
}
BOOL WINAPI CryptReleaseContext(HCRYPTPROV hProv, DWORD flags) {
    (void)hProv; (void)flags; return TRUE;
}
BOOL WINAPI CryptGenRandom(HCRYPTPROV hProv, DWORD len, BYTE *buf) {
    (void)hProv;
    for (DWORD i = 0; i < len; ++i) {
        g_crypt_seed = (BYTE)(g_crypt_seed * 73u + 41u + (BYTE)i);
        buf[i] = g_crypt_seed;
    }
    return TRUE;
}

/* ---------------- Win32 mocks ---------------- */
HMODULE WINAPI GetModuleHandleW(const WCHAR *name) { (void)name; return (HMODULE)0x1000; }
BOOL WINAPI InitOnceExecuteOnce(PINIT_ONCE once, PINIT_ONCE_FN cb, PVOID param, PVOID *context) {
    if (!once->Ptr) { once->Ptr = (PVOID)1; cb(once, param, context); }
    return TRUE;
}
BOOL WINAPI CloseHandle(HANDLE h) {
    uintptr_t v = (uintptr_t)h;
    if (!h || h == INVALID_HANDLE_VALUE) return FALSE;
    if (v == 0x2000 || v == 0x3001 || v == 0x1000) return TRUE;
    if (*(uint64_t *)h == 0xB22CEULL) {
        MockProc *mp = (MockProc *)h;
        mp->closed++;
        return TRUE;
    }
    CHECK(*(uint64_t *)h == 0xA11CEULL);
    OpenHandle *oh = (OpenHandle *)h;
    free(oh->data);
    free(oh);
    return TRUE;
}
DWORD WINAPI GetFileAttributesW(const WCHAR *path) {
    if (path && path[0] == L'\\' && path[1] == L'\\') g_get_attr_unc_calls++;
    VFile *vf = find_vfile(path);
    if (!vf || !vf->exists) { g_last_error = ERROR_FILE_NOT_FOUND; return INVALID_FILE_ATTRIBUTES; }
    return vf->is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}
BOOL WINAPI GetFileAttributesExW(const WCHAR *path, int level, WIN32_FILE_ATTRIBUTE_DATA *data) {
    (void)level;
    if (path[0] == L'\\' && path[1] == L'\\') g_unc_attr_ex_calls++;
    VFile *vf = find_vfile(path);
    if (vf && vf->attr_fail_times != 0) {
        if (vf->attr_fail_times > 0) vf->attr_fail_times--;
        g_last_error = vf->attr_fail_err ? vf->attr_fail_err : ERROR_FILE_NOT_FOUND;
        return FALSE;
    }
    if (!vf || !vf->exists) { g_last_error = ERROR_FILE_NOT_FOUND; return FALSE; }
    memset(data, 0, sizeof(*data));
    data->dwFileAttributes = vf->is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    data->ftLastWriteTime = vf->mtime;
    data->nFileSizeLow = (DWORD)vf->len;
    data->nFileSizeHigh = (DWORD)(vf->len >> 32);
    return TRUE;
}
HANDLE WINAPI CreateFileW(const WCHAR *path, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    (void)access; (void)share; (void)sa; (void)flags; (void)tmpl;
    g_create_file_total_calls++;
    if (path[0] == L'\\' && path[1] == L'\\') g_create_file_unc_count++;
    VFile *vf = find_vfile(path);
    if (vf && vf->open_fail_times != 0) {
        if (vf->open_fail_times > 0) vf->open_fail_times--;
        g_last_error = vf->open_fail_err ? vf->open_fail_err : ERROR_SHARING_VIOLATION;
        return INVALID_HANDLE_VALUE;
    }
    if (disp == CREATE_NEW) {
        if (vf && vf->exists) { g_last_error = ERROR_ALREADY_EXISTS; return INVALID_HANDLE_VALUE; }
        put_vfile(path, "", 0, 1234);
        vf = find_vfile(path);
    }
    if (!vf || !vf->exists || vf->is_dir) { g_last_error = ERROR_FILE_NOT_FOUND; return INVALID_HANDLE_VALUE; }
    OpenHandle *oh = (OpenHandle *)calloc(1, sizeof(OpenHandle));
    CHECK(oh != NULL);
    oh->kind = 0xA11CEULL;
    oh->vf = vf;
    oh->len = vf->len;
    oh->data = (char *)malloc(oh->len + 1);
    CHECK(oh->data != NULL);
    memcpy(oh->data, vf->content, oh->len);
    oh->data[oh->len] = '\0';
    memset(&oh->info, 0, sizeof(oh->info));
    oh->info.dwFileAttributes = vf->is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    oh->info.ftLastWriteTime = vf->mtime;
    oh->info.nFileSizeLow = (DWORD)oh->len;
    oh->info.nFileSizeHigh = (DWORD)(oh->len >> 32);
    return (HANDLE)oh;
}
BOOL WINAPI GetFileInformationByHandle(HANDLE h, BY_HANDLE_FILE_INFORMATION *info) {
    OpenHandle *oh = (OpenHandle *)h;
    if (oh->vf) {
        oh->info.ftLastWriteTime = oh->vf->mtime;
        oh->info.nFileSizeLow = (DWORD)oh->vf->len;
        oh->info.nFileSizeHigh = (DWORD)(oh->vf->len >> 32);
    }
    *info = oh->info;
    return TRUE;
}
DWORD WINAPI GetModuleFileNameW(void *mod, WCHAR *buf, DWORD size) {
    (void)mod;
    size_t n = wcslen(g_mod_name);
    if (n >= size) return size;
    wcsncpy(buf, g_mod_name, size - 1);
    buf[n] = L'\0';
    return (DWORD)n;
}
BOOL WINAPI WriteFile(HANDLE h, const void *buf, DWORD to_write, DWORD *written, void *ov) {
    (void)h; (void)buf; (void)to_write; (void)ov; *written = 0; return FALSE;
}
BOOL WINAPI ReadFile(HANDLE h, void *buf, DWORD to_read, DWORD *read, void *ov) {
    (void)ov;
    g_read_file_calls++;
    OpenHandle *oh = (OpenHandle *)h;
    size_t avail = oh->len - oh->pos;
    size_t n = to_read < avail ? to_read : avail;
    memcpy(buf, oh->data + oh->pos, n);
    oh->pos += n;
    *read = (DWORD)n;
    if (g_mutate_conf_on_read) {
        g_mutate_conf_on_read = 0;
        const char *nc = g_conf_rewrite_during_read;
        if (nc) put_vfile(L"C:\\app\\aria2.conf", nc, strlen(nc), g_conf_rewrite_mtime);
        else if (oh->vf) oh->vf->mtime.dwLowDateTime += 13;
    }
    return TRUE;
}
BOOL WINAPI CreateDirectoryW(const WCHAR *path, void *sa) {
    (void)path; (void)sa; return 1;
}
BOOL WINAPI MoveFileExW(const WCHAR *src, const WCHAR *dst, DWORD flags) {
    (void)src; (void)flags;
    g_move_file_calls++;
    if (dst) {
        wcsncpy(g_last_move_dst, dst, (sizeof(g_last_move_dst) / sizeof(WCHAR)) - 1);
        g_last_move_dst[(sizeof(g_last_move_dst) / sizeof(WCHAR)) - 1] = L'\0';
    }
    return TRUE;
}
int WINAPI MultiByteToWideChar(unsigned int cp, DWORD flags, const char *src, int clen, WCHAR *dst, int cch) {
    (void)cp; (void)flags; (void)clen;
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; ++p) {
        if (dst && n < cch) dst[n] = (WCHAR)(*p);
        n++;
    }
    if (dst && n < cch) { dst[n] = L'\0'; n++; }
    else if (dst) return 0;
    return n;
}
DWORD WINAPI GetLastError(void) { return g_last_error; }
void WINAPI SetLastError(DWORD err) { g_last_error = err; }
BOOL WINAPI SetInformationJobObject(HANDLE h, int cls, void *info, DWORD len) {
    (void)h; (void)cls; (void)info; (void)len; return TRUE;
}
HANDLE WINAPI CreateJobObjectW(void *sa, const WCHAR *name) {
    (void)sa; (void)name; return (HANDLE)0x2000;
}
BOOL WINAPI CreateProcessW(const WCHAR *app, WCHAR *cmd, void *pa, void *ta, BOOL inherit, DWORD flags, void *env, const WCHAR *cwd, STARTUPINFOW *si, PROCESS_INFORMATION *pi) {
    (void)pa; (void)ta; (void)inherit; (void)flags; (void)env; (void)cwd; (void)si;
    CHECK(wcslen(cmd) < 4096);
    wcscpy(g_last_app, app);
    wcscpy(g_last_cmdline, cmd);
    CHECK(g_proc_count < 32);
    MockProc *mp = &g_procs[g_proc_count++];
    memset(mp, 0, sizeof(*mp));
    mp->kind = 0xB22CEULL;
    mp->alive = 1;
    pi->hProcess = (HANDLE)mp;
    pi->hThread = (HANDLE)0x3001;
    pi->dwProcessId = (DWORD)(1000 + g_proc_count);
    return TRUE;
}
BOOL WINAPI AssignProcessToJobObject(HANDLE job, HANDLE proc) {
    (void)job; g_assign_job_calls++;
    MockProc *mp = (MockProc *)proc;
    mp->assigned_to_job = g_assign_job_ret;
    return g_assign_job_ret;
}
DWORD WINAPI ResumeThread(HANDLE th) { (void)th; return g_resume_thread_ret; }
BOOL WINAPI TerminateProcess(HANDLE proc, unsigned int code) {
    g_last_terminate_code = code;
    MockProc *mp = (MockProc *)proc;
    g_terminate_calls++;
    mp->terminated++;
    if (g_term_exit_delay_ms) mp->halt_at = g_tick + g_term_exit_delay_ms;
    else mp->alive = 0;
    advance_time(g_tick);
    return TRUE;
}
DWORD WINAPI WaitForSingleObject(HANDLE h, DWORD ms) {
    MockProc *mp = (MockProc *)h;
    if (mp->kind != 0xB22CEULL) return WAIT_TIMEOUT;
    if (!mp->alive) return WAIT_OBJECT_0;
    if (ms == 0) return WAIT_TIMEOUT;
    ULONGLONG end = g_tick + ms;
    if (mp->halt_at && mp->halt_at <= end) {
        advance_time(mp->halt_at);
        mp->alive = 0;
        return WAIT_OBJECT_0;
    }
    advance_time(end);
    return WAIT_TIMEOUT;
}
ULONGLONG WINAPI GetTickCount64(void) { advance_time(g_tick); return g_tick; }
HMODULE WINAPI LoadLibraryExW(const WCHAR *name, HANDLE file, DWORD flags) {
    (void)name; (void)file; (void)flags; return (HMODULE)0x2000;
}
HMODULE WINAPI LoadLibraryW(const WCHAR *name) { (void)name; return (HMODULE)0x2000; }
UINT WINAPI GetSystemDirectoryW(WCHAR *buf, UINT size) {
    (void)size;
    wcscpy(buf, L"C:\\Windows\\System32");
    return (UINT)wcslen(L"C:\\Windows\\System32");
}
BOOL WINAPI FreeLibrary(HMODULE mod) { (void)mod; return TRUE; }
void WINAPI Sleep(DWORD ms) { g_sleep_calls++; g_sleep_total_ms += ms; advance_time(g_tick + ms); }

/* ---------------- Include production C file ---------------- */
#include "../src/aria2_proc.c"

static void setup_default_conf(void) {
    put_vfile(L"C:\\app\\aria2c.exe", "MZ", 2, 1);
    const char *conf =
        "enable-rpc=true\n"
        "rpc-listen-port=6800\n"
        "log=aria2.log\n"
        "input-file=aria2.session\n"
        "save-session=aria2.session\n";
    put_vfile(L"C:\\app\\aria2.conf", conf, strlen(conf), 1000);
}

static void setup_conf_text(const char *conf, DWORD mtime_lo) {
    put_vfile(L"C:\\app\\aria2c.exe", "MZ", 2, 1);
    put_vfile(L"C:\\app\\aria2.conf", conf, strlen(conf), mtime_lo);
}

static void extract_autogen_hex(const Aria2Proc *ctx, char out_hex[33]) {
    const WCHAR *p = wcsstr(g_last_cmdline, L" --rpc-secret=");
    CHECK(p != NULL);
    p += wcslen(L" --rpc-secret=");
    for (int i = 0; i < 32; ++i) {
        WCHAR c = p[i];
        CHECK((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'));
        out_hex[i] = (char)c;
    }
    CHECK(p[32] == L'\0' || p[32] == L' ');
    out_hex[32] = '\0';
    CHECK(strcmp(ctx->running_rpc_secret, out_hex) == 0);
    CHECK(ctx->running_rpc_secret_autogen == true);
}

/* P1-1: 1500ms saveSession completes and persists on shutdown; no forceShutdown, budget respected. */
static void test_slow_savesession_persists_within_budget(void) {
    reset_mocks();
    setup_default_conf();
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    g_sim_save_session_ms = 1500; /* Baseline killed at <=700ms or 2500ms with 300ms save timeout -> 0. */
    ULONGLONG t0 = g_tick;
    bool ok = aria2_proc_stop(&ctx, true);
    ULONGLONG dt = g_tick - t0;
    CHECK(g_session_persisted == 1);
    CHECK(g_save_calls == 1);
    CHECK(g_shutdown_calls == 1);
    CHECK(g_force_shutdown_calls == 0);
    CHECK(dt >= 1500);
    CHECK(dt <= ARIA2_STOP_BUDGET_MS);
    CHECK(ctx.process_handle == NULL);
    CHECK(ok == true);
    aria2_proc_cleanup(&ctx);

    /* 1200ms saveSession even if subsequent shutdown connect fails must still persist. */
    reset_mocks();
    setup_default_conf();
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    g_sim_save_session_ms = 1200;
    g_fail_connect_after_closes = 1; /* saveSession connect ok, shutdown connect fails */
    t0 = g_tick;
    aria2_proc_stop(&ctx, true);
    dt = g_tick - t0;
    CHECK(g_session_persisted == 1);
    CHECK(g_force_shutdown_calls == 0);
    CHECK(dt <= ARIA2_STOP_BUDGET_MS);
    aria2_proc_cleanup(&ctx);
}

/* P1-1 / P2-5: worst-case RPC silent budgets and manual stop bounded blocking. */
static void test_stop_worst_case_and_manual_responsiveness(void) {
    reset_mocks();
    setup_default_conf();
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    g_all_silent = 1;
    g_term_exit_delay_ms = 500;
    ULONGLONG t0 = g_tick;
    bool exited = aria2_proc_stop(&ctx, true);
    ULONGLONG dt = g_tick - t0;
    printf("[stop-shutdown-silent] elapsed=%llu ms exited=%d\n", (unsigned long long)dt, (int)exited);
    CHECK(dt <= ARIA2_STOP_BUDGET_MS);
    CHECK(dt >= 2300 && dt <= 2550); /* 1800 save + 300 shutdown + 200 post + <=250 term */
    CHECK(g_force_shutdown_calls == 0);
    CHECK(ctx.process_handle == NULL); /* is_shutdown=true releases handle safely (Job protects) */
    aria2_proc_cleanup(&ctx);

    /* Manual stop with silent RPC + slow kernel teardown: UI block <=1450ms, handle kept for async reap. */
    reset_mocks();
    setup_default_conf();
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    g_all_silent = 1;
    g_term_exit_delay_ms = 1000;
    t0 = g_tick;
    bool stopped = aria2_proc_stop_manual(&ctx);
    dt = g_tick - t0;
    printf("[stop-manual-silent] elapsed=%llu ms returned_exited=%d\n", (unsigned long long)dt, (int)stopped);
    CHECK(stopped == false);
    CHECK(dt <= ARIA2_MANUAL_STOP_BUDGET_MS);
    CHECK(dt < 1500);
    CHECK(ctx.process_handle != NULL); /* retained for MsgWaitForMultipleObjectsEx */
    CHECK(ctx.manual_stopped == true);
    advance_time(g_tick + 1000);
    CHECK(aria2_proc_on_exited(&ctx, NULL) == 0);
    CHECK(ctx.process_handle == NULL);
    aria2_proc_cleanup(&ctx);

    /* Normal manual stop is fast (no 1.4s TimedHaltCommand dead wait), saves session, no forceShutdown. */
    reset_mocks();
    setup_default_conf();
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    t0 = g_tick;
    CHECK(aria2_proc_stop_manual(&ctx));
    dt = g_tick - t0;
    CHECK(dt < 500);
    CHECK(g_session_persisted == 1);
    CHECK(g_force_shutdown_calls == 0);
    aria2_proc_cleanup(&ctx);
}

/* Overflow secret: running snapshot marks overflow, never sends empty-token RPC during stop. */
static void test_rpc_secret_overflow_skips_rpc(void) {
    reset_mocks();
    char conf[512];
    const char *pfx = "enable-rpc=true\nrpc-secret=";
    size_t plen = strlen(pfx);
    memcpy(conf, pfx, plen);
    memset(conf + plen, 'k', 300);
    memcpy(conf + plen + 300, "\n", sizeof("\n")); /* newline + NUL terminator */
    setup_conf_text(conf, 1000);
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.rpc_secret_overflow == true);
    CHECK(ctx.rpc_secret[0] == '\0');
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.running_rpc_secret_overflow == true);
    CHECK(ctx.running_rpc_secret_autogen == false);
    CHECK(wcsstr(g_last_cmdline, L" --rpc-secret=") == NULL);

    ULONGLONG t0 = g_tick;
    CHECK(aria2_proc_stop_manual(&ctx));
    CHECK(g_save_calls == 0);
    CHECK(g_shutdown_calls == 0);
    CHECK(g_force_shutdown_calls == 0);
    CHECK(g_terminate_calls == 1);
    CHECK(g_tick - t0 < 100);
    aria2_proc_cleanup(&ctx);

    /* Shorter later rpc-secret overrides and clears overflow state. */
    setup_conf_text("enable-rpc=true\nrpc-secret=short\n", 1001);
    aria2_proc_refresh_conf_force(&ctx);
    CHECK(ctx.rpc_secret_overflow == false);
    CHECK(strcmp(ctx.rpc_secret, "short") == 0);
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.running_rpc_secret_overflow == false);
    CHECK(aria2_proc_stop_manual(&ctx));
    CHECK(strstr(g_last_save_body, "\"token:short\"") != NULL);
    aria2_proc_cleanup(&ctx);
}

/* Autogen loopback secret: 32 hex on CLI + running snapshot, used in token: RPC, never written to cache. */
static void test_autogen_rpc_secret_variants(void) {
    reset_mocks();
    setup_conf_text("enable-rpc=true\nrpc-listen-port=6800\n", 1000);
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.rpc_secret[0] == '\0'); /* config cache unpolluted */
    char token1[33];
    extract_autogen_hex(&ctx, token1);
    CHECK(g_crypt_acquire_calls == 1);
    CHECK(aria2_proc_stop_manual(&ctx));
    char expected[80];
    snprintf(expected, sizeof(expected), "\"token:%s\"", token1);
    CHECK(strstr(g_last_save_body, expected) != NULL);
    CHECK(strstr(g_last_shutdown_body, expected) != NULL);
    CHECK(g_force_shutdown_calls == 0);
    aria2_proc_cleanup(&ctx);

    /* Explicit user rpc-secret is never overridden and not injected onto CLI. */
    reset_mocks();
    setup_conf_text("enable-rpc=true\nrpc-secret=mykey\n", 1000);
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    CHECK(strcmp(ctx.running_rpc_secret, "mykey") == 0);
    CHECK(ctx.running_rpc_secret_autogen == false);
    CHECK(wcsstr(g_last_cmdline, L"--rpc-secret=") == NULL);
    aria2_proc_cleanup(&ctx);

    /* CAPI failure falls back to mixed entropy without refusing start. */
    reset_mocks();
    setup_conf_text("enable-rpc=true\n", 1000);
    g_crypt_fail = 1;
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    char fallback_hex[33];
    extract_autogen_hex(&ctx, fallback_hex);
    CHECK(strlen(fallback_hex) == 32);
    aria2_proc_cleanup(&ctx);

    /* rpc-allow-origin-all=true leaves secret untouched so user-configured Web UI token flow applies. */
    reset_mocks();
    setup_conf_text("enable-rpc=true\nrpc-allow-origin-all=true\n", 1000);
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.running_rpc_secret[0] == '\0');
    CHECK(ctx.running_rpc_secret_autogen == false);
    CHECK(wcsstr(g_last_cmdline, L"--rpc-secret=") == NULL);
    aria2_proc_cleanup(&ctx);

    /* rpc-secure=true is skipped (HTTPS cannot be spoken by plain HTTP manager). */
    reset_mocks();
    setup_conf_text("enable-rpc=true\nrpc-secure=true\n", 1000);
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.running_rpc_secret_autogen == false);
    CHECK(wcsstr(g_last_cmdline, L"--rpc-secret=") == NULL);
    aria2_proc_cleanup(&ctx);
}

/* P2-1: start and refresh_force strong-read conf, ignoring FAT32 same-size/same-mtime edits. */
static void test_fat32_forced_reload_on_start_and_refresh(void) {
    reset_mocks();
    const char *conf1 =
        "enable-rpc=true\n"
        "rpc-listen-port=6800\n"
        "rpc-secret=aaaa\n"
        "input-file=aria2.session\n"
        "save-session=aria2.session\n";
    setup_conf_text(conf1, 1000);
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.running_rpc_port == 6800);
    CHECK(strcmp(ctx.running_rpc_secret, "aaaa") == 0);
    aria2_proc_stop(&ctx, true);

    /* Same byte length & same mtime; also switch log=absent -> log=set (same length by padding comment). */
    const char *conf2 =
        "enable-rpc=true\n"
        "rpc-listen-port=6801\n"
        "rpc-secret=bbbb\n"
        "input-file=aria2.session\n"
        "save-session=aria2.session\n";
    CHECK(strlen(conf1) == strlen(conf2));
    put_vfile(L"C:\\app\\aria2.conf", conf2, strlen(conf2), 1000);

    aria2_proc_refresh_conf_force(&ctx);
    CHECK(ctx.rpc_port == 6801); /* force content-hash refresh catches FAT32 same-size/mtime edit */
    CHECK(strcmp(ctx.rpc_secret, "bbbb") == 0);
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.running_rpc_port == 6801);
    CHECK(strcmp(ctx.running_rpc_secret, "bbbb") == 0);

    /* Now a same-mtime edit adding log= key must not be masked by stale CLI --log injection. */
    aria2_proc_stop(&ctx, true);
    const char *base =
        "enable-rpc=true\n"
        "rpc-listen-port=6801\n"
        "rpc-secret=bbbb\n"
        "save-session=x.ses\n";
    const char *with_log =
        "enable-rpc=true\n"
        "rpc-listen-port=6801\n"
        "rpc-secret=bbbb\n"
        "log=my-custom1.log\n";
    setup_conf_text(base, 1000);
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    aria2_proc_stop(&ctx, true);
    put_vfile(L"C:\\app\\aria2.conf", with_log, strlen(with_log), 1000); /* same length */
    CHECK(strlen(base) == strlen(with_log));
    /* Force non-force public start path specifically: cache manually left stale to emulate missed watch. */
    CHECK(aria2_proc_start(&ctx));
    CHECK(wcsstr(g_last_cmdline, L"--log=") == NULL); /* did not override user's new log= with CLI default */
    CHECK(ctx.running_rpc_port == 6801);
    aria2_proc_cleanup(&ctx);
}

/* P2-3: single transient FILE_NOT_FOUND never downgrades to naked no-conf launch; real delete confirmed twice. */
static void test_transient_missing_and_real_delete(void) {
    reset_mocks();
    setup_default_conf();
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.conf_exists);
    unsigned int gen0 = ctx.conf_generation;

    /* T6: one transient ERROR_FILE_NOT_FOUND then refresh + start. */
    VFile *vf = find_vfile(L"C:\\app\\aria2.conf");
    vf->attr_fail_times = 1;
    vf->attr_fail_err = ERROR_FILE_NOT_FOUND;
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(ctx.conf_exists == true);
    CHECK(ctx.conf_generation == gen0);
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.conf_exists == true);
    CHECK(wcsstr(g_last_cmdline, L"--conf-path=") != NULL);
    aria2_proc_stop(&ctx, true);

    /* Direct 1-time miss right before start (no prior refresh) is also resolved by start's 15ms re-stat. */
    vf->attr_fail_times = 1;
    vf->attr_fail_err = ERROR_FILE_NOT_FOUND;
    g_sleep_calls = 0;
    g_sleep_total_ms = 0;
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.conf_exists == true);
    CHECK(wcsstr(g_last_cmdline, L"--conf-path=") != NULL);
    CHECK(g_sleep_calls == 1 && g_sleep_total_ms == 15);
    aria2_proc_stop(&ctx, true);

    /* Genuine deletion: first miss keeps trusted cache and generation, second confirms deletion. */
    vf->exists = 0;
    unsigned int gen_before = ctx.conf_generation;
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(ctx.conf_exists == true);
    CHECK(ctx.conf_generation == gen_before);
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(ctx.conf_exists == false);
    CHECK(ctx.conf_generation == gen_before + 1);

    /* Starting when truly absent uses no-conf mode without hanging. */
    CHECK(aria2_proc_start(&ctx));
    CHECK(wcsstr(g_last_cmdline, L"--conf-path=") == NULL);
    CHECK(wcsstr(g_last_cmdline, L"--enable-rpc") != NULL);
    aria2_proc_cleanup(&ctx);
}

/* P2-5 & P2-3 companion: open retry sleeps at most 4 times (100ms), preserves last trusted snapshot. */
static void test_conf_open_retry_sleep_cap(void) {
    reset_mocks();
    setup_default_conf();
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.rpc_port == 6800);
    VFile *vf = find_vfile(L"C:\\app\\aria2.conf");
    vf->open_fail_times = -1;
    vf->open_fail_err = ERROR_SHARING_VIOLATION;
    g_sleep_calls = 0;
    g_sleep_total_ms = 0;
    ULONGLONG t0 = g_tick;
    aria2_proc_refresh_conf_force(&ctx);
    CHECK(g_sleep_calls <= 4);
    CHECK(g_sleep_total_ms <= 100);
    CHECK(g_tick - t0 <= 100);
    CHECK(ctx.conf_exists == true);
    CHECK(ctx.conf_readable == false);
    CHECK(ctx.rpc_port == 6800); /* previous trusted port retained */

    /* Without any trusted hash start refuses; even with a prior trusted hash a locked conf must not blind-launch. */
    Aria2Proc fresh;
    vf->open_fail_times = -1;
    vf->open_fail_err = ERROR_SHARING_VIOLATION;
    CHECK(aria2_proc_init(&fresh));
    CHECK(fresh.conf_exists == true);
    CHECK(fresh.conf_hash_valid == false);
    CHECK(aria2_proc_start(&fresh) == false);
    CHECK(g_proc_count == 0 || !fresh.process_handle);
    aria2_proc_cleanup(&fresh);
    aria2_proc_cleanup(&ctx);
}

/* P3-6: post-read metadata mismatch rejects torn snapshot and preserves prior hash/mtime/port. */
static void test_post_read_metadata_recheck(void) {
    reset_mocks();
    setup_default_conf();
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    uint64_t hash_before = ctx.conf_content_hash;
    FILETIME mtime_before = ctx.conf_mtime;
    CHECK(ctx.rpc_port == 6800);

    const char *mutated =
        "enable-rpc=true\n"
        "rpc-listen-port=6805\n" /* same length as 6800 */
        "log=aria2.log\n"
        "input-file=aria2.session\n"
        "save-session=aria2.session\n";
    g_mutate_conf_on_read = 1;
    g_conf_rewrite_during_read = mutated;
    g_conf_rewrite_mtime = mtime_before.dwLowDateTime + 77;
    aria2_proc_refresh_conf_force(&ctx);
    CHECK(ctx.conf_content_hash == hash_before);
    CHECK(ctx.conf_mtime.dwLowDateTime == mtime_before.dwLowDateTime);
    CHECK(ctx.rpc_port == 6800);
    CHECK(ctx.conf_readable == false);

    /* Next refresh reads stable new content normally. */
    aria2_proc_refresh_conf_force(&ctx);
    CHECK(ctx.rpc_port == 6805);
    CHECK(ctx.conf_content_hash != hash_before);
    CHECK(ctx.conf_readable == true);
    aria2_proc_cleanup(&ctx);
}

/* P2-2: >512KB conf refuses managed start, keeps conf_oversized flag, never injects bare --enable-rpc. */
static void test_oversized_conf_rejected(void) {
    reset_mocks();
    put_vfile(L"C:\\app\\aria2c.exe", "MZ", 2, 1);
    size_t len = ARIA2_CONF_MAX_BYTES + 100;
    char *big = (char *)malloc(len + 1);
    CHECK(big != NULL);
    const char prefix[] = "enable-rpc=true\nrpc-listen-port=7000\n";
    memcpy(big, prefix, sizeof(prefix) - 1);
    memset(big + sizeof(prefix) - 1, '#', len - (sizeof(prefix) - 1));
    big[len] = '\0';
    put_vfile(L"C:\\app\\aria2.conf", big, len, 2000);
    free(big);

    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.conf_oversized == true);
    CHECK(aria2_proc_start(&ctx) == false);
    CHECK(ctx.process_handle == NULL);
    CHECK(g_proc_count == 0); /* CreateProcessW never called */
    CHECK(g_last_cmdline[0] == L'\0');
    CHECK(ctx.conf_oversized == true); /* flag retained for UI balloon */

    /* Fixing config size restores normal startup. */
    setup_default_conf();
    aria2_proc_refresh_conf_force(&ctx);
    CHECK(ctx.conf_oversized == false);
    CHECK(aria2_proc_start(&ctx) == true);
    aria2_proc_cleanup(&ctx);
}

/* P3-7: directory-valued log= yields empty log_path, no CLI --log, no active log viewer entry. */
static void test_log_directory_paths_cleared(void) {
    reset_mocks();
    put_vdir(L"C:\\");
    put_vdir(L"C:\\app");
    setup_conf_text("enable-rpc=true\nlog=.\n", 1000);
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.log_path[0] == L'\0');
    CHECK(wcslen(aria2_proc_active_log_path(&ctx)) == 0);
    CHECK(aria2_proc_start(&ctx));
    CHECK(wcsstr(g_last_cmdline, L"--log=") == NULL);
    CHECK(wcslen(aria2_proc_active_log_path(&ctx)) == 0);
    aria2_proc_cleanup(&ctx);

    reset_mocks();
    setup_conf_text("enable-rpc=true\nlog=C:\\\n", 1000);
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.log_path[0] == L'\0');
    CHECK(wcslen(aria2_proc_active_log_path(&ctx)) == 0);
    CHECK(aria2_proc_start(&ctx));
    CHECK(wcsstr(g_last_cmdline, L"--log=") == NULL);
    aria2_proc_cleanup(&ctx);

    /* Regular file log path still works (user's log= lives in conf, not duplicated on CLI). */
    reset_mocks();
    setup_conf_text("enable-rpc=true\nlog=logs\\aria2.log\n", 1000);
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.log_path[0] != L'\0');
    CHECK(aria2_proc_start(&ctx));
    CHECK(wcscmp(ctx.log_path, L"C:\\app\\logs\\aria2.log") == 0);
    CHECK(wcscmp(aria2_proc_active_log_path(&ctx), L"C:\\app\\logs\\aria2.log") == 0);
    aria2_proc_cleanup(&ctx);
}

/* P3-1: custom input-file without save-session does not create a never-read aria2.session. */
static void test_session_pairing_matrix(void) {
    reset_mocks();
    setup_conf_text("enable-rpc=true\ninput-file=mylinks.txt\n", 1000);
    put_vfile(L"C:\\app\\mylinks.txt", "https://example.com/a.zip\n",
              sizeof("https://example.com/a.zip\n") - 1, 1000);
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.save_session[0] == L'\0');
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.running_has_save_session == false);
    CHECK(wcsstr(g_last_cmdline, L"--save-session=") == NULL);
    CHECK(wcsstr(g_last_cmdline, L"--input-file=") == NULL);
    CHECK(aria2_proc_stop_manual(&ctx));
    CHECK(g_save_calls == 0); /* running_has_save_session=false so no useless saveSession RPC */
    CHECK(g_shutdown_calls == 1);
    aria2_proc_cleanup(&ctx);

    /* Both omitted: keep default aria2.session closed loop. */
    reset_mocks();
    setup_conf_text("enable-rpc=true\n", 1000);
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.running_has_save_session == true);
    CHECK(wcsstr(g_last_cmdline, L"--save-session=") != NULL);
    CHECK(wcsstr(g_last_cmdline, L"--input-file=") != NULL);
    aria2_proc_cleanup(&ctx);

    /* Explicit empty save-session= disables auto session saving. */
    reset_mocks();
    setup_conf_text("enable-rpc=true\nsave-session=\n", 1000);
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.save_session[0] == L'\0');
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.running_has_save_session == false);
    CHECK(wcsstr(g_last_cmdline, L"--save-session=") == NULL);
    aria2_proc_cleanup(&ctx);

    /* Explicit save-session with custom input-file never points save-session at input-file. */
    reset_mocks();
    setup_conf_text("enable-rpc=true\ninput-file=mylinks.txt\nsave-session=saved.ses\n", 1000);
    CHECK(aria2_proc_init(&ctx));
    CHECK(wcscmp(ctx.save_session, L"C:\\app\\saved.ses") == 0);
    CHECK(wcscmp(ctx.input_file, L"C:\\app\\mylinks.txt") == 0);
    CHECK(aria2_proc_start(&ctx));
    CHECK(ctx.running_has_save_session == true);
    CHECK(wcsstr(g_last_cmdline, L"--save-session=") == NULL); /* explicit key already in conf */
    CHECK(wcsstr(g_last_cmdline, L"--input-file=") == NULL);
    aria2_proc_cleanup(&ctx);
}

/* P3-2: failed restart sets manual_stopped so on_exited returns 0; user manual start still works. */
static void test_restart_cancel_and_success_semantics(void) {
    reset_mocks();
    setup_default_conf();
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    g_all_silent = 1;
    g_term_exit_delay_ms = 10000;
    CHECK(aria2_proc_restart(&ctx) == false);
    CHECK(ctx.manual_stopped == true);
    CHECK(aria2_proc_is_running(&ctx) == true);
    CHECK(ctx.process_handle != NULL);

    /* Old process eventually dies: on_exited must NOT auto-restart. */
    g_procs[0].alive = 0;
    g_procs[0].halt_at = 0;
    bool gave_up = true;
    CHECK(aria2_proc_on_exited(&ctx, &gave_up) == 0);
    CHECK(gave_up == false);
    CHECK(ctx.process_handle == NULL);

    /* Explicit manual Start afterwards is still allowed and clears manual_stopped. */
    g_all_silent = 0;
    g_term_exit_delay_ms = 0;
    CHECK(aria2_proc_start(&ctx) == true);
    CHECK(ctx.manual_stopped == false);
    CHECK(aria2_proc_is_running(&ctx) == true);

    /* Successful restart starts exactly one new instance. */
    int procs_before_restart = g_proc_count;
    CHECK(aria2_proc_restart(&ctx) == true);
    CHECK(ctx.manual_stopped == false);
    CHECK(g_proc_count == procs_before_restart + 1);
    aria2_proc_cleanup(&ctx);
}

/* P3-4: send_http_post honors shared deadline under partial short writes; FIONBIO failure never calls connect. */
static void test_rpc_deadline_and_connect_fallback(void) {
    reset_mocks();
    setup_default_conf();
    Ws2Api ws2;
    CHECK(ws2_acquire(&ws2));

    g_drip_bytes = 2;
    g_drip_interval_ms = 60;
    const char *req = "{\"jsonrpc\":\"2.0\",\"id\":\"x\",\"method\":\"aria2.getVersion\",\"params\":[]}";
    ULONGLONG t0 = g_tick;
    bool ok = send_local_rpc_with_ws2(&ws2, 6800, req, strlen(req), 400, NULL);
    ULONGLONG dt = g_tick - t0;
    CHECK(ok == false);
    CHECK(dt <= 405);

    g_drip_bytes = 0;
    g_drip_interval_ms = 0;
    g_partial_send_bytes = 1;
    g_partial_send_cost_ms = 30;
    t0 = g_tick;
    ok = send_local_rpc_with_ws2(&ws2, 6800, req, strlen(req), 400, NULL);
    dt = g_tick - t0;
    printf("[short-write deadline] ok=%d elapsed=%llu ms (limit 450)\n", (int)ok, (unsigned long long)dt);
    CHECK(ok == false);
    CHECK(dt <= 400 + 50);
    CHECK(dt < 1000);

    g_partial_send_bytes = 0;
    g_partial_send_cost_ms = 0;
    g_ioctl_fail = 1;
    int connects_before = g_connect_calls;
    int closes_before = g_closesocket_calls;
    ok = send_local_rpc_with_ws2(&ws2, 6800, req, strlen(req), 400, NULL);
    CHECK(ok == false);
    CHECK(g_connect_calls == connects_before); /* blocking connect fallback removed */
    CHECK(g_closesocket_calls == closes_before + 1);
    g_ioctl_fail = 0;
    ws2_release(&ws2);

    /* RPC result validation: HTTP 200 with JSON-RPC error object is failure, result:"OK" succeeds. */
    char req_body[512];
    CHECK(aria2_rpc_build_simple_request("aria2.saveSession", "k", req_body, sizeof(req_body)) > 0);
    g_rpc_json_error = 1;
    CHECK(send_local_rpc_ex(6800, req_body, strlen(req_body), 300) == false);
    g_rpc_json_error = 0;
    CHECK(send_local_rpc_ex(6800, req_body, strlen(req_body), 300) == true);
}

/* P2-5: tracker RPC timeout 250ms; UNC paths skip directory/file precreation and log rotation stat. */
static void test_tracker_timeout_and_unc_guards(void) {
    reset_mocks();
    g_all_silent = 1;
    ULONGLONG t0 = g_tick;
    bool ok = aria2_rpc_update_trackers_cached(6800, "tok", "udp://tracker.example:80/announce");
    CHECK(ok == false);
    CHECK(g_tick - t0 <= 255); /* reduced from 800ms to 250ms */

    reset_mocks();
    const char *conf =
        "enable-rpc=true\n"
        "input-file=\\\\unreachable\\share\\in.txt\n"
        "save-session=\\\\unreachable\\share\\s.txt\n"
        "log=\\\\unreachable\\share\\a.log\n";
    setup_conf_text(conf, 1000);
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(aria2_proc_start(&ctx));
    CHECK(g_create_file_unc_count == 0);
    CHECK(g_unc_attr_ex_calls == 0);
    CHECK(g_get_attr_unc_calls == 0);
    aria2_proc_cleanup(&ctx);

    /* Local relative input-file is still pre-created (prevents upstream openUriListParser abort). */
    reset_mocks();
    setup_conf_text("enable-rpc=false\ninput-file=local_in.txt\nsave-session=local_ses.txt\n", 1000);
    CHECK(aria2_proc_init(&ctx));
    CHECK(find_vfile(L"C:\\app\\local_in.txt") == NULL);
    CHECK(aria2_proc_start(&ctx));
    CHECK(find_vfile(L"C:\\app\\local_in.txt") != NULL);
    aria2_proc_cleanup(&ctx);
}

/* Core handoff: drive-relative X:foo rejected instead of treated as X:\foo or joined with colon inside. */
static void test_path_resolution_and_escaping(void) {
    WCHAR out[MAX_PATH];
    resolve_rel_or_abs_w(L"C:\\app", "D:foo.txt", out, MAX_PATH);
    CHECK(out[0] == L'\0');
    resolve_rel_or_abs_w(L"C:\\app", "D:\\foo.txt", out, MAX_PATH);
    CHECK(wcscmp(out, L"D:\\foo.txt") == 0);
    resolve_rel_or_abs_w(L"C:\\app", "sub\\foo.txt", out, MAX_PATH);
    CHECK(wcscmp(out, L"C:\\app\\sub\\foo.txt") == 0);

    char buf[ARIA2_CONF_SECRET_MAX * 6 + 256];
    size_t n = aria2_rpc_build_simple_request("aria2.saveSession", "a\"b\\c\n\x01", buf, sizeof(buf));
    CHECK(n != (size_t)-1);
    CHECK(strstr(buf, "\"params\":[\"token:a\\\"b\\\\c\\n\\u0001\"]") != NULL);
}

/* P2-4: existing conf locked by sharing violation refuses blind launch from stale trusted snapshot. */
static void test_unreadable_conf_refuses_blind_start(void) {
    reset_mocks();
    put_vfile(L"C:\\app\\aria2c.exe", "MZ", 2, 1);
    const char *conf = "enable-rpc=true\nrpc-listen-port=7123\nlog=my.log\n";
    put_vfile(L"C:\\app\\aria2.conf", conf, strlen(conf), 1000);
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.conf_hash_valid == true);
    CHECK(ctx.conf_readable == true);
    CHECK(ctx.rpc_port == 7123);

    VFile *vf = find_vfile(L"C:\\app\\aria2.conf");
    vf->open_fail_times = -1;
    vf->open_fail_err = ERROR_SHARING_VIOLATION;
    int procs_before = g_proc_count;

    /* Cached hash is still valid and port 7123 retained, but start/restart must never CreateProcess. */
    CHECK(aria2_proc_start(&ctx) == false);
    CHECK(g_proc_count == procs_before);
    CHECK(ctx.process_handle == NULL);
    CHECK(ctx.conf_exists == true);
    CHECK(ctx.conf_readable == false);
    CHECK(ctx.conf_hash_valid == true);
    CHECK(aria2_proc_restart(&ctx) == false);
    CHECK(g_proc_count == procs_before);
    CHECK(ctx.process_handle == NULL);

    /* Lock released: normal start restores reading and freezes port 7123 into running snapshot. */
    vf->open_fail_times = 0;
    CHECK(aria2_proc_start(&ctx) == true);
    CHECK(ctx.conf_readable == true);
    CHECK(ctx.running_rpc_enabled == true);
    CHECK(ctx.running_rpc_port == 7123);
    CHECK(g_proc_count == procs_before + 1);

    /* Restart while an old instance is running: old stops, but locked conf blocks pulling a new one. */
    vf->open_fail_times = -1;
    vf->open_fail_err = ERROR_SHARING_VIOLATION;
    procs_before = g_proc_count;
    CHECK(aria2_proc_restart(&ctx) == false);
    CHECK(g_proc_count == procs_before);
    CHECK(ctx.process_handle == NULL);
    CHECK(aria2_proc_is_running(&ctx) == false);
    CHECK(aria2_proc_start(&ctx) == false);
    CHECK(g_proc_count == procs_before);

    vf->open_fail_times = 0;
    CHECK(aria2_proc_start(&ctx) == true);
    CHECK(ctx.running_rpc_port == 7123);
    aria2_proc_cleanup(&ctx);
}

/* P2-4b: GetFileAttributesExW non-not-found error (ACL ACCESS_DENIED) clears stale conf_readable. */
static void test_attr_error_marks_conf_unreadable(void) {
    reset_mocks();
    setup_conf_text("enable-rpc=true\nrpc-listen-port=7123\nlog=my.log\n", 1000);
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.conf_readable == true);
    CHECK(ctx.conf_hash_valid == true);

    VFile *vf = find_vfile(L"C:\\app\\aria2.conf");
    vf->attr_fail_times = -1;
    vf->attr_fail_err = ERROR_ACCESS_DENIED;
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(ctx.conf_readable == false);
    CHECK(ctx.conf_exists == true);
    CHECK(ctx.conf_hash_valid == true); /* trusted snapshot metadata kept */

    int procs_before = g_proc_count;
    CHECK(aria2_proc_start(&ctx) == false);
    CHECK(g_proc_count == procs_before);
    CHECK(ctx.process_handle == NULL);
    aria2_proc_refresh_conf_force(&ctx);
    CHECK(ctx.conf_readable == false);
    CHECK(aria2_proc_restart(&ctx) == false);
    CHECK(g_proc_count == procs_before);

    vf->attr_fail_times = 0;
    CHECK(aria2_proc_start(&ctx) == true);
    CHECK(ctx.running_rpc_port == 7123);
    aria2_proc_cleanup(&ctx);
}

/* P3-1: oversized conf bumps conf_generation only when size/mtime/state changes; normal recovery works. */
static void test_oversized_generation_stable_and_recovery(void) {
    reset_mocks();
    put_vfile(L"C:\\app\\aria2c.exe", "MZ", 2, 1);
    size_t len = ARIA2_CONF_MAX_BYTES + 100;
    char *big = (char *)malloc(len + 64 + 1);
    CHECK(big != NULL);
    const char prefix[] = "enable-rpc=true\nrpc-listen-port=7000\n";
    memcpy(big, prefix, sizeof(prefix) - 1);
    memset(big + sizeof(prefix) - 1, '#', len + 64 - (sizeof(prefix) - 1));
    big[len + 64] = '\0';
    put_vfile(L"C:\\app\\aria2.conf", big, len, 2000);

    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.conf_oversized == true);
    CHECK(ctx.conf_hash_valid == false);
    unsigned int gen0 = ctx.conf_generation;

    for (int i = 0; i < 25; ++i) {
        if (i % 2 == 0) aria2_proc_refresh_conf_if_changed(&ctx);
        else aria2_proc_refresh_conf_force(&ctx);
        CHECK(ctx.conf_generation == gen0);
        CHECK(ctx.conf_oversized == true);
    }
    CHECK(aria2_proc_start(&ctx) == false); /* also strong-reloads; unchanged oversized must not bump gen */
    CHECK(ctx.conf_generation == gen0);

    /* Same mtime, different size -> generation advances once, then stays stable again. */
    put_vfile(L"C:\\app\\aria2.conf", big, len + 64, 2000);
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(ctx.conf_generation == gen0 + 1);
    CHECK(ctx.conf_oversized == true);
    gen0 = ctx.conf_generation;
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(ctx.conf_generation == gen0);

    /* Same size, different mtime -> generation advances once. */
    put_vfile(L"C:\\app\\aria2.conf", big, len + 64, 2001);
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(ctx.conf_generation == gen0 + 1);
    gen0 = ctx.conf_generation;
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(ctx.conf_generation == gen0);
    free(big);

    /* Shrinking back to normal restores parsed cache and managed start. */
    const char *normal = "enable-rpc=true\nrpc-listen-port=7345\n";
    put_vfile(L"C:\\app\\aria2.conf", normal, strlen(normal), 3000);
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(ctx.conf_oversized == false);
    CHECK(ctx.conf_hash_valid == true);
    CHECK(ctx.conf_readable == true);
    CHECK(ctx.rpc_port == 7345);
    CHECK(ctx.conf_generation == gen0 + 1);
    CHECK(aria2_proc_start(&ctx) == true);
    CHECK(ctx.running_rpc_port == 7345);
    aria2_proc_cleanup(&ctx);
}

/* 7.1: refresh_if_changed skips I/O on unchanged size+mtime; refresh_force catches FAT32 edits. */
static void test_refresh_if_changed_fast_path(void) {
    reset_mocks();
    setup_conf_text("enable-rpc=true\nrpc-listen-port=6800\n", 1000);
    Aria2Proc ctx;
    CHECK(aria2_proc_init(&ctx));
    CHECK(ctx.conf_readable == true && ctx.conf_hash_valid == true);
    unsigned int gen0 = ctx.conf_generation;

    int cf0 = g_create_file_total_calls;
    int rf0 = g_read_file_calls;
    int sl0 = g_sleep_calls;
    ULONGLONG st0 = g_sleep_total_ms;
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(g_create_file_total_calls == cf0); /* zero CreateFileW */
    CHECK(g_read_file_calls == rf0);         /* zero ReadFile */
    CHECK(g_sleep_calls == sl0 && g_sleep_total_ms == st0);
    CHECK(ctx.conf_generation == gen0);

    /* Locked conf with unchanged mtime+size: fast path does not call CreateFileW or sleep 100ms. */
    VFile *vf = find_vfile(L"C:\\app\\aria2.conf");
    vf->open_fail_times = -1;
    vf->open_fail_err = ERROR_SHARING_VIOLATION;
    cf0 = g_create_file_total_calls;
    ULONGLONG t0 = g_tick;
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(g_create_file_total_calls == cf0);
    CHECK(g_tick - t0 == 0);
    CHECK(g_sleep_total_ms == st0);
    CHECK(ctx.conf_readable == true);
    vf->open_fail_times = 0;

    /* mtime change triggers real read and content-hash generation check. */
    const char *c1 = "enable-rpc=true\nrpc-listen-port=6801\n";
    put_vfile(L"C:\\app\\aria2.conf", c1, strlen(c1), 1001);
    rf0 = g_read_file_calls;
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(g_read_file_calls == rf0 + 1);
    CHECK(ctx.rpc_port == 6801);
    CHECK(ctx.conf_generation == gen0 + 1);

    /* size change with same mtime triggers real read. */
    const char *bigger = "enable-rpc=true\nrpc-listen-port=6802\n#pad\n";
    put_vfile(L"C:\\app\\aria2.conf", bigger, strlen(bigger), 1001);
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(ctx.rpc_port == 6802);

    /* Same mtime+size rewrite: if_changed fast path skips, force hash refresh catches immediately. */
    const char *same_len = "enable-rpc=true\nrpc-listen-port=6803\n#pad\n";
    CHECK(strlen(same_len) == strlen(bigger));
    put_vfile(L"C:\\app\\aria2.conf", same_len, strlen(same_len), 1001);
    aria2_proc_refresh_conf_if_changed(&ctx);
    CHECK(ctx.rpc_port == 6802);
    aria2_proc_refresh_conf_force(&ctx);
    CHECK(ctx.rpc_port == 6803);

    /* start still strong-reads same mtime+size edits without any prior refresh. */
    const char *same_len2 = "enable-rpc=true\nrpc-listen-port=6804\n#pad\n";
    CHECK(strlen(same_len2) == strlen(bigger));
    put_vfile(L"C:\\app\\aria2.conf", same_len2, strlen(same_len2), 1001);
    CHECK(aria2_proc_start(&ctx) == true);
    CHECK(ctx.running_rpc_port == 6804);
    aria2_proc_cleanup(&ctx);
}

int main(void) {
    test_slow_savesession_persists_within_budget();
    test_stop_worst_case_and_manual_responsiveness();
    test_rpc_secret_overflow_skips_rpc();
    test_autogen_rpc_secret_variants();
    test_fat32_forced_reload_on_start_and_refresh();
    test_transient_missing_and_real_delete();
    test_conf_open_retry_sleep_cap();
    test_post_read_metadata_recheck();
    test_oversized_conf_rejected();
    test_log_directory_paths_cleared();
    test_session_pairing_matrix();
    test_restart_cancel_and_success_semantics();
    test_rpc_deadline_and_connect_fallback();
    test_tracker_timeout_and_unc_guards();
    test_path_resolution_and_escaping();
    test_unreadable_conf_refuses_blind_start();
    test_attr_error_marks_conf_unreadable();
    test_oversized_generation_stable_and_recovery();
    test_refresh_if_changed_fast_path();
    /* Wave 2: Job 降级、ResumeThread 失败回滚、强杀退出码非零、256B secret 边界与下载目录回退。 */
    {
        /* 1. AssignProcessToJobObject 失败 -> 启动成功但 running_job_protected == false */
        reset_mocks();
        put_vfile(L"C:\\app\\aria2c.exe", "MZ", 2, 100);
        put_vfile(L"C:\\app\\aria2.conf", "enable-rpc=true\n", 16, 100);
        g_assign_job_ret = 0;
        Aria2Proc ctx;
        aria2_proc_init(&ctx);
        CHECK(aria2_proc_start(&ctx) == true);
        CHECK(ctx.running_job_protected == false);
        aria2_proc_cleanup(&ctx);

        /* 2. ResumeThread 返回 (DWORD)-1 -> 触发 TerminateProcess(..., 1) 回滚并返回 false */
        reset_mocks();
        put_vfile(L"C:\\app\\aria2c.exe", "MZ", 2, 100);
        put_vfile(L"C:\\app\\aria2.conf", "enable-rpc=true\n", 16, 100);
        g_resume_thread_ret = (DWORD)-1;
        aria2_proc_init(&ctx);
        CHECK(aria2_proc_start(&ctx) == false);
        CHECK(g_terminate_calls == 1);
        CHECK(g_last_terminate_code == 1);
        CHECK(ctx.process_handle == NULL);
        aria2_proc_cleanup(&ctx);

        /* 3. T1-03: 恰好 256 字节的 rpc_secret 必须被拒绝（有效上限 255） */
        char sec256[257];
        memset(sec256, 'a', 256);
        sec256[256] = '\0';
        CHECK(aria2_rpc_update_trackers_cached(6800, sec256, "udp://t:80") == false);

        /* 4. aria2_proc_get_download_dir: 配置目录存在则返回，不存在则回退 base_dir */
        reset_mocks();
        put_vfile(L"C:\\app\\aria2c.exe", "MZ", 2, 100);
        put_vfile(L"C:\\app\\aria2.conf", "dir=D:\\downloads\n", 17, 100);
        aria2_proc_init(&ctx);
        WCHAR out_dir[MAX_PATH];
        aria2_proc_get_download_dir(&ctx, out_dir, MAX_PATH);
        CHECK(wcscmp(out_dir, L"C:\\app") == 0);
        put_vdir(L"D:\\downloads");
        aria2_proc_get_download_dir(&ctx, out_dir, MAX_PATH);
        CHECK(wcscmp(out_dir, L"D:\\downloads") == 0);
        aria2_proc_cleanup(&ctx);
    }
    /* Wave 2 (T2-02, T2-03, T2-06): UNC 下载目录零探测、日志轮转 MAX_PATH 守卫与 so_err!=0 失败路径。 */
    {
        /* 1. T2-02: dir=\\unreachable\share\downloads 不得调用 GetFileAttributesW */
        reset_mocks();
        put_vfile(L"C:\\app\\aria2c.exe", "MZ", 2, 100);
        const char *unc_conf = "dir=\\\\unreachable\\share\\downloads\n";
        put_vfile(L"C:\\app\\aria2.conf", unc_conf, strlen(unc_conf), 100);
        Aria2Proc ctx;
        aria2_proc_init(&ctx);
        WCHAR out_dir[MAX_PATH];
        aria2_proc_get_download_dir(&ctx, out_dir, MAX_PATH);
        CHECK(g_get_attr_unc_calls == 0);
        CHECK(wcscmp(out_dir, L"\\\\unreachable\\share\\downloads") == 0);
        aria2_proc_cleanup(&ctx);

        /* 2. T2-03: 8 MiB 日志正常路径轮转为 .1；258 字符超 MAX_PATH 备份路径不调用 MoveFileExW */
        reset_mocks();
        VFile *big = put_vfile(L"C:\\app\\aria2.log", "x", 1, 100);
        big->len = ARIA2_LOG_ROTATE_BYTES;
        rotate_log_if_needed(L"C:\\app\\aria2.log");
        CHECK(g_move_file_calls == 1);
        CHECK(wcscmp(g_last_move_dst, L"C:\\app\\aria2.log.1") == 0);

        WCHAR long_log[MAX_PATH];
        wcscpy(long_log, L"C:\\");
        size_t pos = 3;
        while (pos < MAX_PATH - 2) long_log[pos++] = L'a';
        long_log[pos] = L'\0'; /* len == 258; + ".1" == 260 >= MAX_PATH */
        VFile *big_long = put_vfile(long_log, "x", 1, 100);
        big_long->len = ARIA2_LOG_ROTATE_BYTES;
        g_move_file_calls = 0;
        rotate_log_if_needed(long_log);
        CHECK(g_move_file_calls == 0);

        /* 3. T2-06: connect_with_timeout 在 getsockopt 返回 so_err != 0 时必须判失败 */
        reset_mocks();
        g_so_err = 10061; /* WSAECONNREFUSED */
        CHECK(aria2_rpc_update_trackers_cached(6800, "tok", "udp://t:80") == false);

        /* 4. P2-02: 无 Content-Length 响应遇到 recv() < 0（超时/错误）必须置 recv_err 判失败，正常 EOF 才成功 */
        reset_mocks();
        g_omit_content_length = 1;
        g_recv_err_after_rx = 0;
        CHECK(aria2_rpc_update_trackers_cached(6800, "tok", "udp://t:80") == true);
        reset_mocks();
        g_omit_content_length = 1;
        g_recv_err_after_rx = 1;
        CHECK(aria2_rpc_update_trackers_cached(6800, "tok", "udp://t:80") == false);

        /* 5. W4-P0-01: 无 Content-Length 响应在两次 recv 之间耗尽墙钟预算，必须置 recv_err 判失败 */
        reset_mocks();
        g_omit_content_length = 1;
        g_drip_bytes = 45;
        g_drip_interval_ms = 125; /* 第 1/2/3 包分别在 0/125/250ms 抵达，下一轮循环精确命中 elapsed >= timeout_ms */
        CHECK(aria2_rpc_update_trackers_cached(6800, "tok", "udp://t:80") == false);
    }
    printf("ALL PROC MOCK REGRESSION TESTS PASSED (23 groups)\n");
    return 0;
}
