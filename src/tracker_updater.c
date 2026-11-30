#include "tracker_updater.h"
#include "resource.h"
#include "sys_dll.h"
#include "conf_text.h"
#include "version.h"

#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif

#define LOCAL_WINHTTP_OPT_SECURE_PROTOCOLS  84
#define LOCAL_WINHTTP_PROTO_TLS1_2          0x00000800UL
#define LOCAL_WINHTTP_PROTO_TLS1_3          0x00002000UL

#define TRACKER_HOST                        L"cf.trackerslist.com"
#define TRACKER_PATH                        L"/all_aria2.txt"
#define MAX_TRACKER_BYTES                   (256 * 1024)
#define MAX_CONF_BYTES                      (512 * 1024)
/* Shutdown budget: the worker's own WinHTTP timeouts total 10 s, but the UI
   thread must not block that long on exit. Whatever is still running then is
   left to the process teardown. */
#define TRACKER_CANCEL_WAIT_MS              1000UL

typedef HINTERNET (WINAPI *PFN_WinHttpOpen)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
typedef BOOL      (WINAPI *PFN_WinHttpSetTimeouts)(HINTERNET, int, int, int, int);
typedef BOOL      (WINAPI *PFN_WinHttpSetOption)(HINTERNET, DWORD, LPVOID, DWORD);
typedef HINTERNET (WINAPI *PFN_WinHttpConnect)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
typedef HINTERNET (WINAPI *PFN_WinHttpOpenRequest)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR *, DWORD);
typedef BOOL      (WINAPI *PFN_WinHttpSendRequest)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
typedef BOOL      (WINAPI *PFN_WinHttpReceiveResponse)(HINTERNET, LPVOID);
typedef BOOL      (WINAPI *PFN_WinHttpQueryHeaders)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
typedef BOOL      (WINAPI *PFN_WinHttpQueryDataAvailable)(HINTERNET, LPDWORD);
typedef BOOL      (WINAPI *PFN_WinHttpReadData)(HINTERNET, LPVOID, DWORD, LPDWORD);
typedef BOOL      (WINAPI *PFN_WinHttpCloseHandle)(HINTERNET);

static volatile LONG          g_updating = 0;
static volatile LONG          g_abort = 0;
static HANDLE                 g_worker_thread = NULL; /* UI-thread owned */
static SRWLOCK                g_cancel_lock = SRWLOCK_INIT;
static HINTERNET              g_active_req = NULL;
static PFN_WinHttpCloseHandle g_active_close = NULL;

typedef struct TrackerJob {
    HWND    notify_hwnd;
    int     rpc_port;
    bool    can_rpc;
    char    rpc_secret[256];
    WCHAR   conf_path[MAX_PATH];
} TrackerJob;

static bool is_aborted(void) {
    return InterlockedCompareExchange(&g_abort, 0, 0) != 0;
}

bool tracker_updater_is_busy(void) {
    return InterlockedCompareExchange(&g_updating, 0, 0) != 0;
}

/*
 * The worker thread closes its own handle contract here: the UI thread only
 * ever closes a handle after the thread has signalled, and it NULLs the slot
 * under g_cancel_lock first so cancel and reap can never both close it.
 */
void tracker_updater_reap_thread(void) {
    if (!g_worker_thread || tracker_updater_is_busy()) return;
    if (WaitForSingleObject(g_worker_thread, 0) != WAIT_OBJECT_0) return;

    AcquireSRWLockExclusive(&g_cancel_lock);
    HANDLE done = g_worker_thread;
    g_worker_thread = NULL;
    ReleaseSRWLockExclusive(&g_cancel_lock);

    if (done) CloseHandle(done);
}

void tracker_updater_cancel(void) {
    InterlockedExchange(&g_abort, 1);

    AcquireSRWLockExclusive(&g_cancel_lock);
    HINTERNET req = g_active_req;
    PFN_WinHttpCloseHandle close_fn = g_active_close;
    g_active_req = NULL;
    g_active_close = NULL;
    if (req && close_fn) {
        close_fn(req);
    }
    ReleaseSRWLockExclusive(&g_cancel_lock);

    /*
     * Wait *outside* the lock: the worker needs it to clear g_active_req on its
     * way out, so holding it here would deadlock against the very thread we are
     * waiting for. A timed-out worker is still owned by the process; leaking one
     * handle during shutdown is strictly better than closing a live thread's
     * handle and letting a later reap close the recycled one.
     */
    HANDLE thread = g_worker_thread;
    if (thread) {
        bool exited = (WaitForSingleObject(thread, TRACKER_CANCEL_WAIT_MS) == WAIT_OBJECT_0);
        AcquireSRWLockExclusive(&g_cancel_lock);
        if (g_worker_thread == thread) {
            g_worker_thread = NULL;
        } else {
            exited = false; /* already reaped by the UI thread */
        }
        ReleaseSRWLockExclusive(&g_cancel_lock);
        if (exited) CloseHandle(thread);
    }
}

static bool read_file_exact(HANDLE hfile, char *buf, DWORD to_read) {
    DWORD total = 0;
    while (total < to_read) {
        DWORD chunk = 0;
        if (!ReadFile(hfile, buf + total, to_read - total, &chunk, NULL) || chunk == 0) {
            return false;
        }
        total += chunk;
    }
    return true;
}

static bool write_file_exact(HANDLE hfile, const char *buf, DWORD to_write) {
    DWORD total = 0;
    while (total < to_write) {
        DWORD chunk = 0;
        if (!WriteFile(hfile, buf + total, to_write - total, &chunk, NULL) || chunk == 0) {
            return false;
        }
        total += chunk;
    }
    return true;
}

static bool fetch_https_text(char **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;

    if (is_aborted()) return false;

    HMODULE hmod = aria2_load_system_dll(L"winhttp.dll");
    if (!hmod) return false;

    PFN_WinHttpOpen               pOpen     = (PFN_WinHttpOpen)(ULONG_PTR)GetProcAddress(hmod, "WinHttpOpen");
    PFN_WinHttpSetTimeouts        pTimeouts = (PFN_WinHttpSetTimeouts)(ULONG_PTR)GetProcAddress(hmod, "WinHttpSetTimeouts");
    PFN_WinHttpSetOption          pSetOpt   = (PFN_WinHttpSetOption)(ULONG_PTR)GetProcAddress(hmod, "WinHttpSetOption");
    PFN_WinHttpConnect            pConnect  = (PFN_WinHttpConnect)(ULONG_PTR)GetProcAddress(hmod, "WinHttpConnect");
    PFN_WinHttpOpenRequest        pOpenReq  = (PFN_WinHttpOpenRequest)(ULONG_PTR)GetProcAddress(hmod, "WinHttpOpenRequest");
    PFN_WinHttpSendRequest        pSendReq  = (PFN_WinHttpSendRequest)(ULONG_PTR)GetProcAddress(hmod, "WinHttpSendRequest");
    PFN_WinHttpReceiveResponse    pRecvResp = (PFN_WinHttpReceiveResponse)(ULONG_PTR)GetProcAddress(hmod, "WinHttpReceiveResponse");
    PFN_WinHttpQueryHeaders       pQueryHdr = (PFN_WinHttpQueryHeaders)(ULONG_PTR)GetProcAddress(hmod, "WinHttpQueryHeaders");
    PFN_WinHttpQueryDataAvailable pQueryAv  = (PFN_WinHttpQueryDataAvailable)(ULONG_PTR)GetProcAddress(hmod, "WinHttpQueryDataAvailable");
    PFN_WinHttpReadData           pReadData = (PFN_WinHttpReadData)(ULONG_PTR)GetProcAddress(hmod, "WinHttpReadData");
    PFN_WinHttpCloseHandle        pClose    = (PFN_WinHttpCloseHandle)(ULONG_PTR)GetProcAddress(hmod, "WinHttpCloseHandle");

    if (!pOpen || !pTimeouts || !pConnect || !pOpenReq || !pSendReq ||
        !pRecvResp || !pQueryHdr || !pQueryAv || !pReadData || !pClose) {
        FreeLibrary(hmod);
        return false;
    }

    HINTERNET hsession = pOpen(L"Aria2Manager/" APP_VERSION_WSTR,
                               WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hsession) {
        hsession = pOpen(L"Aria2Manager/" APP_VERSION_WSTR,
                         WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                         WINHTTP_NO_PROXY_NAME,
                         WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!hsession) {
        FreeLibrary(hmod);
        return false;
    }

    pTimeouts(hsession, 5000, 8000, 8000, 10000);

    /* Explicitly enable TLS 1.2/1.3 so Windows 7 can negotiate HTTPS reliably */
    if (pSetOpt) {
        DWORD protos = LOCAL_WINHTTP_PROTO_TLS1_2 | LOCAL_WINHTTP_PROTO_TLS1_3;
        if (!pSetOpt(hsession, LOCAL_WINHTTP_OPT_SECURE_PROTOCOLS, &protos, sizeof(protos))) {
            protos = LOCAL_WINHTTP_PROTO_TLS1_2;
            pSetOpt(hsession, LOCAL_WINHTTP_OPT_SECURE_PROTOCOLS, &protos, sizeof(protos));
        }
    }

    HINTERNET hconnect = pConnect(hsession, TRACKER_HOST, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hconnect) {
        pClose(hsession);
        FreeLibrary(hmod);
        return false;
    }

    HINTERNET hreq = pOpenReq(hconnect, L"GET", TRACKER_PATH,
                              NULL, WINHTTP_NO_REFERER,
                              WINHTTP_DEFAULT_ACCEPT_TYPES,
                              WINHTTP_FLAG_SECURE | WINHTTP_FLAG_REFRESH);
    if (!hreq) {
        pClose(hconnect);
        pClose(hsession);
        FreeLibrary(hmod);
        return false;
    }

    AcquireSRWLockExclusive(&g_cancel_lock);
    bool already_aborted = is_aborted();
    if (!already_aborted) {
        g_active_req = hreq;
        g_active_close = pClose;
    }
    ReleaseSRWLockExclusive(&g_cancel_lock);

    bool ok = false;
    if (!already_aborted &&
        pSendReq(hreq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                 WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        pRecvResp(hreq, NULL)) {

        DWORD status = 0;
        DWORD status_sz = sizeof(status);
        pQueryHdr(hreq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                  WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX);

        if (status == 200) {
            size_t cap = 16384;
            size_t len = 0;
            bool overflow = false;
            bool read_err = false;
            char *buf = (char *)malloc(cap);
            if (buf) {
                DWORD avail = 0;
                while (!is_aborted()) {
                    if (!pQueryAv(hreq, &avail)) {
                        read_err = true;
                        break;
                    }
                    if (avail == 0) {
                        break;
                    }
                    if (len + (size_t)avail + 1 > MAX_TRACKER_BYTES) {
                        overflow = true;
                        break;
                    }
                    if (len + (size_t)avail + 1 > cap) {
                        size_t new_cap = cap * 2;
                        while (new_cap < len + (size_t)avail + 1) new_cap *= 2;
                        char *nb = (char *)realloc(buf, new_cap);
                        if (!nb) {
                            free(buf);
                            buf = NULL;
                            break;
                        }
                        buf = nb;
                        cap = new_cap;
                    }
                    DWORD read_bytes = 0;
                    if (!pReadData(hreq, buf + len, avail, &read_bytes)) {
                        read_err = true;
                        break;
                    }
                    if (read_bytes == 0) {
                        break;
                    }
                    len += read_bytes;
                }
                if (!is_aborted() && !overflow && !read_err && buf && len > 0) {
                    buf[len] = '\0';
                    *out_buf = buf;
                    *out_len = len;
                    ok = true;
                } else {
                    free(buf);
                }
            }
        }
    }

    /*
     * Exactly one side closes hreq.
     *  - Never published (already_aborted): cancel() cannot know about it, so
     *    this side owns it.
     *  - Published and still ours: unpublish and close.
     *  - Published but cancel() already cleared the slot: cancel() closed it.
     */
    bool we_own_req = false;
    AcquireSRWLockExclusive(&g_cancel_lock);
    if (already_aborted) {
        we_own_req = true;
    } else if (g_active_req == hreq) {
        g_active_req = NULL;
        g_active_close = NULL;
        we_own_req = true;
    }
    ReleaseSRWLockExclusive(&g_cancel_lock);

    if (we_own_req) {
        pClose(hreq);
    }
    pClose(hconnect);
    pClose(hsession);
    FreeLibrary(hmod);
    return ok;
}

/*
 * Rewrite `bt-tracker=` in aria2.conf atomically. Returns false without touching
 * the disk when the file does not exist: writing a fresh conf that only contains
 * bt-tracker would silently drop --enable-rpc (and every other user setting) on
 * the next start.
 */
static bool write_updated_conf_atomic(const WCHAR *conf_path, const char *trackers, bool *out_no_conf) {
    if (out_no_conf) *out_no_conf = false;
    if (is_aborted()) return false;

    char *old_conf = NULL;
    size_t old_len = 0;

    HANDLE hfile = CreateFileW(conf_path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hfile != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(hfile, &sz) || sz.QuadPart < 0 || sz.QuadPart >= MAX_CONF_BYTES) {
            CloseHandle(hfile);
            return false;
        }
        if (sz.QuadPart > 0) {
            old_conf = (char *)malloc((size_t)sz.QuadPart + 1);
            if (!old_conf) {
                CloseHandle(hfile);
                return false;
            }
            if (!read_file_exact(hfile, old_conf, (DWORD)sz.QuadPart)) {
                free(old_conf);
                CloseHandle(hfile);
                return false;
            }
            old_len = (size_t)sz.QuadPart;
            old_conf[old_len] = '\0';
        }
        CloseHandle(hfile);
    } else {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            if (out_no_conf) *out_no_conf = true;
            return false;
        }
        return false;
    }

    size_t out_cap = old_len + strlen(trackers) + 128;
    char *new_conf = (char *)malloc(out_cap);
    if (!new_conf) {
        free(old_conf);
        return false;
    }

    size_t new_len = aria2_update_conf_key_in_memory(old_conf ? old_conf : "",
                                                     "bt-tracker", trackers,
                                                     new_conf, out_cap);
    free(old_conf);

    if (new_len == (size_t)-1 || is_aborted()) {
        free(new_conf);
        return false;
    }

    WCHAR tmp_path[MAX_PATH + 8];
    _snwprintf(tmp_path, sizeof(tmp_path) / sizeof(WCHAR), L"%ls.tmp", conf_path);
    tmp_path[(sizeof(tmp_path) / sizeof(WCHAR)) - 1] = L'\0';

    HANDLE htmp = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (htmp == INVALID_HANDLE_VALUE) {
        free(new_conf);
        return false;
    }
    bool wrote = write_file_exact(htmp, new_conf, (DWORD)new_len);
    if (wrote) {
        FlushFileBuffers(htmp);
    }
    CloseHandle(htmp);
    free(new_conf);

    if (!wrote || is_aborted()) {
        DeleteFileW(tmp_path);
        return false;
    }

    bool moved = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (MoveFileExW(tmp_path, conf_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            moved = true;
            break;
        }
        DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) {
            break;
        }
        if (is_aborted()) break;
        Sleep(50);
    }
    if (!moved) {
        DeleteFileW(tmp_path);
        return false;
    }
    return true;
}

static DWORD WINAPI tracker_worker_proc(LPVOID param) {
    TrackerJob *job = (TrackerJob *)param;
    WPARAM status = TRACKER_UPDATE_FAILED;
    size_t tracker_count = 0;

    char *raw = NULL;
    size_t raw_len = 0;
    bool fetched = fetch_https_text(&raw, &raw_len);
    if (fetched && !is_aborted()) {
        char *clean = (char *)malloc(raw_len + 1);
        if (clean) {
            tracker_count = aria2_sanitize_trackers(raw, raw_len, clean, raw_len + 1);
            if (tracker_count > 0 && !is_aborted()) {
                bool no_conf = false;
                if (write_updated_conf_atomic(job->conf_path, clean, &no_conf) && !is_aborted()) {
                    bool rpc_ok = job->can_rpc &&
                                  aria2_rpc_update_trackers_cached(job->rpc_port, job->rpc_secret, clean);
                    status = rpc_ok ? TRACKER_UPDATE_APPLIED : TRACKER_UPDATE_CONF_ONLY;
                } else if (no_conf) {
                    status = TRACKER_UPDATE_NO_CONF;
                }
            }
            free(clean);
        }
    }
    free(raw);

    HWND hwnd = job->notify_hwnd;
    free(job);
    InterlockedExchange(&g_updating, 0);

    if (!is_aborted() && hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_APP_TRACKERS_DONE, status, (LPARAM)tracker_count);
    }
    return 0;
}

bool tracker_updater_start_async(HWND notify_hwnd, const Aria2Proc *proc) {
    if (!notify_hwnd || !proc || proc->conf_path[0] == L'\0' || is_aborted()) return false;
    if (InterlockedCompareExchange(&g_updating, 1, 0) != 0) {
        return false;
    }

    TrackerJob *job = (TrackerJob *)calloc(1, sizeof(TrackerJob));
    if (!job) {
        InterlockedExchange(&g_updating, 0);
        return false;
    }

    job->notify_hwnd = notify_hwnd;
    /* The running process keeps the settings it was launched with. */
    job->rpc_port = proc->running_rpc_port;
    job->can_rpc = aria2_proc_is_running(proc) && proc->running_rpc_enabled && !proc->running_rpc_secure;
    strncpy(job->rpc_secret, proc->running_rpc_secret, sizeof(job->rpc_secret) - 1);
    wcsncpy(job->conf_path, proc->conf_path, MAX_PATH - 1);
    job->conf_path[MAX_PATH - 1] = L'\0';

    HANDLE hthread = CreateThread(NULL, 0, tracker_worker_proc, job, 0, NULL);
    if (!hthread) {
        free(job);
        InterlockedExchange(&g_updating, 0);
        return false;
    }

    if (g_worker_thread) {
        CloseHandle(g_worker_thread);
    }
    g_worker_thread = hthread;
    return true;
}
