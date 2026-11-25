#include "tracker_updater.h"
#include "resource.h"
#include "url_parse.h"
#include "version.h"

#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

#define TRACKER_HOST        L"cf.trackerslist.com"
#define TRACKER_PATH        L"/all_aria2.txt"
#define MAX_TRACKER_BYTES   (256 * 1024)
#define MAX_CONF_BYTES      (512 * 1024)

static volatile LONG g_updating = 0;
static volatile LONG g_abort = 0;

typedef struct TrackerJob {
    HWND    notify_hwnd;
    int     rpc_port;
    char    rpc_secret[256];
    WCHAR   conf_path[MAX_PATH];
} TrackerJob;

typedef HINTERNET (WINAPI *PFN_WinHttpOpen)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
typedef BOOL      (WINAPI *PFN_WinHttpSetTimeouts)(HINTERNET, int, int, int, int);
typedef HINTERNET (WINAPI *PFN_WinHttpConnect)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
typedef HINTERNET (WINAPI *PFN_WinHttpOpenRequest)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR *, DWORD);
typedef BOOL      (WINAPI *PFN_WinHttpSendRequest)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
typedef BOOL      (WINAPI *PFN_WinHttpReceiveResponse)(HINTERNET, LPVOID);
typedef BOOL      (WINAPI *PFN_WinHttpQueryHeaders)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
typedef BOOL      (WINAPI *PFN_WinHttpQueryDataAvailable)(HINTERNET, LPDWORD);
typedef BOOL      (WINAPI *PFN_WinHttpReadData)(HINTERNET, LPVOID, DWORD, LPDWORD);
typedef BOOL      (WINAPI *PFN_WinHttpCloseHandle)(HINTERNET);

static bool is_aborted(void) {
    return InterlockedCompareExchange(&g_abort, 0, 0) != 0;
}

bool tracker_updater_is_busy(void) {
    return InterlockedCompareExchange(&g_updating, 0, 0) != 0;
}

void tracker_updater_cancel(void) {
    InterlockedExchange(&g_abort, 1);
}

static bool fetch_https_text(char **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;

    if (is_aborted()) return false;

    HMODULE hmod = LoadLibraryExW(L"winhttp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hmod) {
        hmod = LoadLibraryW(L"winhttp.dll");
    }
    if (!hmod) return false;

    PFN_WinHttpOpen               pOpen     = (PFN_WinHttpOpen)GetProcAddress(hmod, "WinHttpOpen");
    PFN_WinHttpSetTimeouts        pTimeouts = (PFN_WinHttpSetTimeouts)GetProcAddress(hmod, "WinHttpSetTimeouts");
    PFN_WinHttpConnect            pConnect  = (PFN_WinHttpConnect)GetProcAddress(hmod, "WinHttpConnect");
    PFN_WinHttpOpenRequest        pOpenReq  = (PFN_WinHttpOpenRequest)GetProcAddress(hmod, "WinHttpOpenRequest");
    PFN_WinHttpSendRequest        pSendReq  = (PFN_WinHttpSendRequest)GetProcAddress(hmod, "WinHttpSendRequest");
    PFN_WinHttpReceiveResponse    pRecvResp = (PFN_WinHttpReceiveResponse)GetProcAddress(hmod, "WinHttpReceiveResponse");
    PFN_WinHttpQueryHeaders       pQueryHdr = (PFN_WinHttpQueryHeaders)GetProcAddress(hmod, "WinHttpQueryHeaders");
    PFN_WinHttpQueryDataAvailable pQueryAv  = (PFN_WinHttpQueryDataAvailable)GetProcAddress(hmod, "WinHttpQueryDataAvailable");
    PFN_WinHttpReadData           pReadData = (PFN_WinHttpReadData)GetProcAddress(hmod, "WinHttpReadData");
    PFN_WinHttpCloseHandle        pClose    = (PFN_WinHttpCloseHandle)GetProcAddress(hmod, "WinHttpCloseHandle");

    if (!pOpen || !pTimeouts || !pConnect || !pOpenReq || !pSendReq ||
        !pRecvResp || !pQueryHdr || !pQueryAv || !pReadData || !pClose) {
        FreeLibrary(hmod);
        return false;
    }

    HINTERNET hsession = pOpen(L"Aria2Manager/" APP_VERSION_WSTR,
                               WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                               WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hsession) {
        FreeLibrary(hmod);
        return false;
    }

    pTimeouts(hsession, 5000, 8000, 8000, 12000);

    HINTERNET hconnect = pConnect(hsession, TRACKER_HOST, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hconnect) {
        pClose(hsession);
        FreeLibrary(hmod);
        return false;
    }

    HINTERNET hreq = pOpenReq(hconnect, L"GET", TRACKER_PATH,
                              NULL, WINHTTP_NO_REFERER,
                              WINHTTP_DEFAULT_ACCEPT_TYPES,
                              WINHTTP_FLAG_SECURE);
    if (!hreq) {
        pClose(hconnect);
        pClose(hsession);
        FreeLibrary(hmod);
        return false;
    }

    bool ok = false;
    if (!is_aborted() &&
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
            char *buf = (char *)malloc(cap);
            if (buf) {
                DWORD avail = 0;
                while (!is_aborted() && pQueryAv(hreq, &avail) && avail > 0) {
                    if (len + avail + 1 > MAX_TRACKER_BYTES) {
                        break;
                    }
                    if (len + avail + 1 > cap) {
                        size_t new_cap = cap * 2;
                        while (new_cap < len + avail + 1) new_cap *= 2;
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
                    if (!pReadData(hreq, buf + len, avail, &read_bytes) || read_bytes == 0) {
                        break;
                    }
                    len += read_bytes;
                }
                if (!is_aborted() && buf && len > 0) {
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

    pClose(hreq);
    pClose(hconnect);
    pClose(hsession);
    FreeLibrary(hmod);
    return ok;
}

static bool write_updated_conf_atomic(const WCHAR *conf_path, const char *trackers) {
    if (is_aborted()) return false;

    char *old_conf = NULL;
    size_t old_len = 0;

    HANDLE hfile = CreateFileW(conf_path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hfile != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz;
        if (GetFileSizeEx(hfile, &sz) && sz.QuadPart > 0 && sz.QuadPart < MAX_CONF_BYTES) {
            old_conf = (char *)malloc((size_t)sz.QuadPart + 1);
            if (old_conf) {
                DWORD rb = 0;
                if (ReadFile(hfile, old_conf, (DWORD)sz.QuadPart, &rb, NULL)) {
                    old_len = rb;
                    old_conf[old_len] = '\0';
                } else {
                    free(old_conf);
                    old_conf = NULL;
                }
            }
        }
        CloseHandle(hfile);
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
    DWORD written = 0;
    bool wrote = (WriteFile(htmp, new_conf, (DWORD)new_len, &written, NULL) != 0) &&
                 (written == (DWORD)new_len);
    CloseHandle(htmp);
    free(new_conf);

    if (!wrote || is_aborted()) {
        DeleteFileW(tmp_path);
        return false;
    }

    if (!MoveFileExW(tmp_path, conf_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp_path);
        return false;
    }
    return true;
}

static DWORD WINAPI tracker_worker_proc(LPVOID param) {
    TrackerJob *job = (TrackerJob *)param;
    bool success = false;
    size_t tracker_count = 0;

    char *raw = NULL;
    size_t raw_len = 0;
    if (fetch_https_text(&raw, &raw_len) && !is_aborted()) {
        char *clean = (char *)malloc(raw_len + 1);
        if (clean) {
            tracker_count = aria2_sanitize_trackers(raw, raw_len, clean, raw_len + 1);
            if (tracker_count > 0 && write_updated_conf_atomic(job->conf_path, clean) && !is_aborted()) {
                aria2_rpc_update_trackers_cached(job->rpc_port, job->rpc_secret, clean);
                success = true;
            }
            free(clean);
        }
        free(raw);
    }

    HWND hwnd = job->notify_hwnd;
    free(job);
    InterlockedExchange(&g_updating, 0);

    if (!is_aborted() && hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_APP_TRACKERS_DONE, success ? 1 : 0, (LPARAM)tracker_count);
    }
    return 0;
}

bool tracker_updater_start_async(HWND notify_hwnd, const Aria2Proc *proc) {
    if (!notify_hwnd || !proc || is_aborted()) return false;
    if (InterlockedCompareExchange(&g_updating, 1, 0) != 0) {
        return false;
    }

    TrackerJob *job = (TrackerJob *)calloc(1, sizeof(TrackerJob));
    if (!job) {
        InterlockedExchange(&g_updating, 0);
        return false;
    }

    job->notify_hwnd = notify_hwnd;
    job->rpc_port = proc->rpc_port;
    strncpy(job->rpc_secret, proc->rpc_secret, sizeof(job->rpc_secret) - 1);
    wcsncpy(job->conf_path, proc->conf_path, MAX_PATH - 1);
    job->conf_path[MAX_PATH - 1] = L'\0';

    HANDLE hthread = CreateThread(NULL, 0, tracker_worker_proc, job, 0, NULL);
    if (!hthread) {
        free(job);
        InterlockedExchange(&g_updating, 0);
        return false;
    }
    CloseHandle(hthread);
    return true;
}
