#include "tracker_updater.h"
#include "resource.h"
#include "sys_dll.h"
#include "conf_text.h"
#include "version.h"
#include "win_io.h"

#include <winhttp.h>
#include <aclapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif

#define LOCAL_WINHTTP_OPT_SECURE_PROTOCOLS  84
#define LOCAL_WINHTTP_OPT_DECOMPRESSION     118
#define LOCAL_WINHTTP_DECOMP_GZIP_DEFLATE   0x00000003UL
#define LOCAL_WINHTTP_PROTO_TLS1_2          0x00000800UL
#define LOCAL_WINHTTP_PROTO_TLS1_3          0x00002000UL

/*
 * 多镜像源回退列表（第一性原理：单源易受区域网络波动或 CDN 故障影响，
 * 且 HTTP 200 不等于内容有效——如 CDN 质询页或门户劫持会返回 HTML）。
 * 按顺序尝试，每个镜像的正文在循环内立即经 aria2_sanitize_trackers() 校验，
 * 仅当提取出至少 1 条合法 Tracker 时才停止回退；主源正常时零额外开销，
 * 每次切换前均检查取消标志。
 */
typedef struct TrackerMirror {
    const WCHAR *host;
    const WCHAR *path;
} TrackerMirror;

static const TrackerMirror kTrackerMirrors[] = {
    { L"cf.trackerslist.com",    L"/all_aria2.txt" },
    { L"fastly.jsdelivr.net",    L"/gh/XIU2/TrackersListCollection/all_aria2.txt" },
    { L"raw.githubusercontent.com", L"/XIU2/TrackersListCollection/master/all_aria2.txt" },
};
#define MAX_TRACKER_BYTES                   (256 * 1024)
/* 单镜像与全局墙钟硬截止：防止缓慢滴漏响应无限占住 g_updating 锁死更新功能。 */
#define TRACKER_MIRROR_DEADLINE_MS          15000ULL
#define TRACKER_TOTAL_DEADLINE_MS           45000ULL
/* 退出等待预算：UI 线程退出时最多等待 1 s，避免阻塞 Windows 5 s 关机窗口。 */
#define TRACKER_CANCEL_WAIT_MS              1000UL
/* Brief join when reaping on WM_APP_TRACKERS_DONE: the worker posts that
   message right before `return 0`, so a 0 ms check often races its teardown
   and leaves the handle open until the next update or exit. */
#define TRACKER_REAP_WAIT_MS                50UL
/* 后台抓包与写配置仅需轻量栈空间，显式预约 256 KB 代替默认 1 MB 以降低虚拟内存占用。 */
#define TRACKER_WORKER_STACK_BYTES          (256U * 1024U)
#ifndef STACK_SIZE_PARAM_IS_A_RESERVATION
#define STACK_SIZE_PARAM_IS_A_RESERVATION   0x00010000UL
#endif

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

static volatile LONG g_updating = 0;
static volatile LONG g_abort = 0;
static volatile LONG g_tmp_seq = 0;
static HANDLE        g_worker_thread = NULL; /* UI-thread owned */
static bool          g_written_valid = false;
static FILETIME      g_written_mtime;
static DWORD         g_written_size_low = 0;
static DWORD         g_written_size_high = 0;
static void *volatile g_pending_trackers = NULL;
static bool          g_pending_conf_clean = false;

typedef struct TrackerJob {
    HWND     notify_hwnd;
    bool     conf_was_clean;
    FILETIME orig_mtime;
    DWORD    orig_size_low;
    DWORD    orig_size_high;
    WCHAR    conf_path[MAX_PATH];
} TrackerJob;

static bool is_aborted(void) {
    return InterlockedCompareExchange(&g_abort, 0, 0) != 0;
}

bool tracker_updater_is_busy(void) {
    return InterlockedCompareExchange(&g_updating, 0, 0) != 0;
}

bool tracker_updater_matches_written_meta(const FILETIME *mtime, DWORD size_low, DWORD size_high) {
    if (!mtime || tracker_updater_is_busy() || !g_written_valid) return false;
    return mtime->dwLowDateTime == g_written_mtime.dwLowDateTime &&
           mtime->dwHighDateTime == g_written_mtime.dwHighDateTime &&
           size_low == g_written_size_low &&
           size_high == g_written_size_high;
}

char *tracker_updater_take_pending_trackers(bool *out_conf_clean) {
    if (out_conf_clean) *out_conf_clean = false;
    if (tracker_updater_is_busy()) return NULL;
    char *p = (char *)InterlockedExchangePointer(&g_pending_trackers, NULL);
    if (out_conf_clean) *out_conf_clean = g_pending_conf_clean;
    g_pending_conf_clean = false;
    return p;
}

/*
 * Thread-handle ownership is single-writer: the UI thread owns g_worker_thread
 * and is the only side that ever closes it, so there is nothing to lock here.
 * The worker never touches the slot.
 */
void tracker_updater_reap_thread(void) {
    if (!g_worker_thread || tracker_updater_is_busy()) return;
    if (WaitForSingleObject(g_worker_thread, TRACKER_REAP_WAIT_MS) != WAIT_OBJECT_0) return;

    CloseHandle(g_worker_thread);
    g_worker_thread = NULL;
}

void tracker_updater_cancel_begin(void) {
    /*
     * Only a flag is set here. The worker checks it between WinHTTP calls and
     * owns every handle it opened, closing them on its own way out. An earlier
     * version closed the in-flight request handle from this thread, which is
     * not a documented-safe thing to do to WinHTTP: the worker could still be
     * inside WinHttpReadData on that very handle.
     */
    InterlockedExchange(&g_abort, 1);
}

void tracker_updater_cancel(void) {
    tracker_updater_cancel_begin();
    HANDLE thread = g_worker_thread;
    if (thread) {
        if (WaitForSingleObject(thread, TRACKER_CANCEL_WAIT_MS) == WAIT_OBJECT_0) {
            CloseHandle(thread);
            g_worker_thread = NULL;
            free(InterlockedExchangePointer(&g_pending_trackers, NULL));
            g_pending_conf_clean = false;
        }
        /*
         * A worker that is still running keeps its handle: leaking one during
         * process teardown is strictly better than closing a live thread's
         * handle and letting a later reap close the recycled one.
         */
    }
}

static bool fetch_and_sanitize_trackers(char **out_clean, size_t *out_count) {
    *out_clean = NULL;
    *out_count = 0;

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

    bool ok = false;
    HINTERNET hsession = NULL;
    HINTERNET hconnect = NULL;
    HINTERNET hreq = NULL;

    hsession = pOpen(L"Aria2Manager/" APP_VERSION_WSTR,
                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                     WINHTTP_NO_PROXY_NAME,
                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hsession) {
        hsession = pOpen(L"Aria2Manager/" APP_VERSION_WSTR,
                         WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                         WINHTTP_NO_PROXY_NAME,
                         WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!hsession) goto cleanup;

    /* 单镜像超时控制在 4s 解析 / 5s 连接 / 5s 发送 / 8s 接收，兼顾响应速度与容错。 */
    pTimeouts(hsession, 4000, 5000, 5000, 8000);

    /* 显式开启 TLS 1.2/1.3，确保 Windows 7 也能正常握手现代 HTTPS 镜像。 */
    if (pSetOpt) {
        DWORD protos = LOCAL_WINHTTP_PROTO_TLS1_2 | LOCAL_WINHTTP_PROTO_TLS1_3;
        if (!pSetOpt(hsession, LOCAL_WINHTTP_OPT_SECURE_PROTOCOLS, &protos, sizeof(protos))) {
            protos = LOCAL_WINHTTP_PROTO_TLS1_2;
            pSetOpt(hsession, LOCAL_WINHTTP_OPT_SECURE_PROTOCOLS, &protos, sizeof(protos));
        }
    }

    const ULONGLONG total_start = GetTickCount64();
    const size_t mirror_count = sizeof(kTrackerMirrors) / sizeof(kTrackerMirrors[0]);
    for (size_t m = 0; m < mirror_count && !ok && !is_aborted(); ++m) {
        ULONGLONG now_tick = GetTickCount64();
        if (now_tick - total_start >= TRACKER_TOTAL_DEADLINE_MS) {
            break;
        }
        ULONGLONG mirror_start = now_tick;
        hconnect = pConnect(hsession, kTrackerMirrors[m].host, INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (!hconnect || is_aborted()) {
            if (hconnect) { pClose(hconnect); hconnect = NULL; }
            continue;
        }

        hreq = pOpenReq(hconnect, L"GET", kTrackerMirrors[m].path,
                        NULL, WINHTTP_NO_REFERER,
                        WINHTTP_DEFAULT_ACCEPT_TYPES,
                        WINHTTP_FLAG_SECURE | WINHTTP_FLAG_REFRESH);
        if (!hreq) {
            pClose(hconnect);
            hconnect = NULL;
            continue;
        }

        /* Win 8.1+ 请求 gzip/deflate 自动解压（传输体积减少约 75%），Win 7 静默忽略。 */
        if (pSetOpt) {
            DWORD decomp = LOCAL_WINHTTP_DECOMP_GZIP_DEFLATE;
            pSetOpt(hreq, LOCAL_WINHTTP_OPT_DECOMPRESSION, &decomp, sizeof(decomp));
        }

        /* 按全局剩余预算收紧当前请求的各阶段超时，防止最后一个镜像在建连/回包阶段突破 45s 硬截止。 */
        {
            ULONGLONG rem_total = TRACKER_TOTAL_DEADLINE_MS - (now_tick - total_start);
            if (rem_total < 8000ULL) {
                int r_ms = (rem_total < 4000ULL) ? (int)rem_total : 4000;
                int c_ms = (rem_total < 5000ULL) ? (int)rem_total : 5000;
                int s_ms = (rem_total < 5000ULL) ? (int)rem_total : 5000;
                int v_ms = (int)rem_total;
                if (r_ms < 1) r_ms = 1;
                if (c_ms < 1) c_ms = 1;
                if (s_ms < 1) s_ms = 1;
                if (v_ms < 1) v_ms = 1;
                pTimeouts(hreq, r_ms, c_ms, s_ms, v_ms);
            }
        }

        if (!is_aborted() &&
            pSendReq(hreq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                     WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            !is_aborted() &&
            pRecvResp(hreq, NULL)) {

            DWORD status = 0;
            DWORD status_sz = sizeof(status);
            BOOL got_status = pQueryHdr(hreq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX);

            if (got_status && status == 200) {
                size_t cap = 16384;
                char *buf = (char *)malloc(cap);
                if (buf) {
                    size_t len = 0;
                    bool overflow = false;
                    bool read_err = false;
                    DWORD avail = 0;
                    DWORD last_rcv_to = 8000UL;
                    while (!is_aborted()) {
                        ULONGLONG cur_tick = GetTickCount64();
                        ULONGLONG total_elapsed = cur_tick - total_start;
                        ULONGLONG mirror_elapsed = cur_tick - mirror_start;
                        if (total_elapsed >= TRACKER_TOTAL_DEADLINE_MS ||
                            mirror_elapsed >= TRACKER_MIRROR_DEADLINE_MS) {
                            read_err = true;
                            break;
                        }
                        if (pSetOpt) {
                            ULONGLONG rem_total = TRACKER_TOTAL_DEADLINE_MS - total_elapsed;
                            ULONGLONG rem_mirror = TRACKER_MIRROR_DEADLINE_MS - mirror_elapsed;
                            ULONGLONG rem = (rem_total < rem_mirror) ? rem_total : rem_mirror;
                            if (rem < 8000ULL) {
                                DWORD rcv_to = (DWORD)rem;
                                if (rcv_to < last_rcv_to) {
                                    pSetOpt(hreq, WINHTTP_OPTION_RECEIVE_TIMEOUT, &rcv_to, sizeof(rcv_to));
                                    last_rcv_to = rcv_to;
                                }
                            }
                        }
                        if (!pQueryAv(hreq, &avail)) {
                            read_err = true;
                            break;
                        }
                        if (avail == 0) {
                            break;
                        }
                        if ((size_t)avail > MAX_TRACKER_BYTES - 1 - len) {
                            overflow = true;
                            break;
                        }
                        if (len + (size_t)avail + 1 > cap) {
                            size_t new_cap = cap * 2;
                            while (new_cap < len + (size_t)avail + 1) new_cap *= 2;
                            if (new_cap > MAX_TRACKER_BYTES) new_cap = MAX_TRACKER_BYTES;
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
                        /*
                         * 原地净化（消除双份 256 KB 峰值分配）：净化后的列表严格不长于
                         * 原始正文；立即在镜像循环内校验，若镜像返回 HTML 质询页则
                         * count == 0，释放缓冲并回退到下一个镜像。
                         */
                        size_t count = aria2_sanitize_trackers(buf, len, buf, len + 1);
                        if (count > 0) {
                            size_t clean_len = strlen(buf);
                            if (cap > clean_len + 4096) {
                                char *shrunk = (char *)realloc(buf, clean_len + 1);
                                if (shrunk) buf = shrunk;
                            }
                            *out_clean = buf;
                            *out_count = count;
                            ok = true;
                        } else {
                            free(buf);
                        }
                    } else {
                        free(buf);
                    }
                }
            }
        }

        pClose(hreq);
        hreq = NULL;
        pClose(hconnect);
        hconnect = NULL;
    }

cleanup:
    /* This thread opened every handle, so it closes every handle. */
    if (hreq) pClose(hreq);
    if (hconnect) pClose(hconnect);
    if (hsession) pClose(hsession);
    FreeLibrary(hmod);
    return ok;
}

/*
 * Rewrite `bt-tracker=` in aria2.conf atomically. Returns false without touching
 * the disk when the file does not exist: writing a fresh conf that only contains
 * bt-tracker would silently drop --enable-rpc (and every other user setting) on
 * the next start.
 */
static bool conf_snapshot_matches(const WCHAR *conf_path, const BY_HANDLE_FILE_INFORMATION *snap) {
    HANDLE hcheck = CreateFileW(conf_path, FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hcheck == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION cur;
    bool ok = (GetFileInformationByHandle(hcheck, &cur) != FALSE);
    CloseHandle(hcheck);
    if (!ok) return false;
    return cur.dwVolumeSerialNumber == snap->dwVolumeSerialNumber &&
           cur.nFileIndexHigh == snap->nFileIndexHigh &&
           cur.nFileIndexLow == snap->nFileIndexLow &&
           cur.ftLastWriteTime.dwLowDateTime == snap->ftLastWriteTime.dwLowDateTime &&
           cur.ftLastWriteTime.dwHighDateTime == snap->ftLastWriteTime.dwHighDateTime &&
           cur.nFileSizeLow == snap->nFileSizeLow &&
           cur.nFileSizeHigh == snap->nFileSizeHigh;
}

static bool write_updated_conf_atomic(const TrackerJob *job, const char *trackers,
                                      bool *out_no_conf, bool *out_conf_untouched) {
    if (out_no_conf) *out_no_conf = false;
    if (out_conf_untouched) *out_conf_untouched = false;
    if (is_aborted()) return false;

    const WCHAR *conf_path = job->conf_path;

    /* 有界读-改-写重试（最多 3 次）：若在读旧配置到改名落盘期间外部工具修改了
       aria2.conf，立即放弃本次临时文件并基于最新文件重新合并，防止静默覆盖用户编辑。 */
    for (int merge_try = 0; merge_try < 3 && !is_aborted(); ++merge_try) {
        char *old_conf = NULL;
        size_t old_len = 0;

        HANDLE hfile = CreateFileW(conf_path, GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (hfile == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                if (out_no_conf) *out_no_conf = true;
            }
            return false;
        }

        BY_HANDLE_FILE_INFORMATION finfo;
        if (!GetFileInformationByHandle(hfile, &finfo)) {
            CloseHandle(hfile);
            return false;
        }
        ULONGLONG fsize = ((ULONGLONG)finfo.nFileSizeHigh << 32) | (ULONGLONG)finfo.nFileSizeLow;
        if (fsize > ARIA2_CONF_MAX_BYTES) {
            CloseHandle(hfile);
            return false;
        }
        if (out_conf_untouched) {
            *out_conf_untouched =
                (finfo.ftLastWriteTime.dwLowDateTime == job->orig_mtime.dwLowDateTime &&
                 finfo.ftLastWriteTime.dwHighDateTime == job->orig_mtime.dwHighDateTime &&
                 finfo.nFileSizeLow == job->orig_size_low &&
                 finfo.nFileSizeHigh == job->orig_size_high);
        }
        if (fsize > 0) {
            old_conf = (char *)malloc((size_t)fsize + 1);
            if (!old_conf) {
                CloseHandle(hfile);
                return false;
            }
            DWORD read_got = 0;
            if (!win_read_file_exact(hfile, old_conf, (DWORD)fsize, &read_got) || read_got != (DWORD)fsize) {
                free(old_conf);
                CloseHandle(hfile);
                return false;
            }
            old_len = (size_t)fsize;
            old_conf[old_len] = '\0';
        }
        CloseHandle(hfile);

        size_t out_cap = old_len + strlen(trackers) + 128;
        char *new_conf = (char *)malloc(out_cap);
        if (!new_conf) {
            free(old_conf);
            return false;
        }

        size_t new_len = aria2_update_conf_key_in_memory(old_conf ? old_conf : "",
                                                         "bt-tracker", trackers,
                                                         new_conf, out_cap);
        bool unchanged = (new_len != (size_t)-1 && new_len == old_len &&
                          old_conf && memcmp(old_conf, new_conf, new_len) == 0);
        free(old_conf);

        if (new_len == (size_t)-1 || is_aborted()) {
            free(new_conf);
            return false;
        }

        /* Skip disk write + fsync when the tracker list is already identical. */
        if (unchanged) {
            free(new_conf);
            g_written_mtime = finfo.ftLastWriteTime;
            g_written_size_low = finfo.nFileSizeLow;
            g_written_size_high = finfo.nFileSizeHigh;
            g_written_valid = true;
            return true;
        }

        /* 使用 PID + 单调序号 + CREATE_NEW 生成唯一临时文件，避免与外部脚本冲突。 */
        WCHAR tmp_path[MAX_PATH + 32];
        HANDLE htmp = INVALID_HANDLE_VALUE;
        for (int tmp_try = 0; tmp_try < 8; ++tmp_try) {
            unsigned long seq = (unsigned long)InterlockedIncrement(&g_tmp_seq);
            int ntmp = _snwprintf(tmp_path, sizeof(tmp_path) / sizeof(WCHAR),
                                  L"%ls.%lu.%lu.tmp", conf_path,
                                  (unsigned long)GetCurrentProcessId(), seq);
            if (ntmp < 0 || (size_t)ntmp >= sizeof(tmp_path) / sizeof(WCHAR)) {
                free(new_conf);
                return false;
            }
            tmp_path[(sizeof(tmp_path) / sizeof(WCHAR)) - 1] = L'\0';
            htmp = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, NULL);
            if (htmp != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS) {
                break;
            }
        }
        if (htmp == INVALID_HANDLE_VALUE) {
            free(new_conf);
            return false;
        }
        bool wrote = win_write_file_exact(htmp, new_conf, (DWORD)new_len) &&
                     (FlushFileBuffers(htmp) != FALSE);
        CloseHandle(htmp);
        free(new_conf);

        if (!wrote || is_aborted()) {
            DeleteFileW(tmp_path);
            return false;
        }

        /* 保留原 aria2.conf 的自定义 DACL（如收紧的 rpc-secret 权限）与文件属性。 */
        {
            PACL orig_dacl = NULL;
            PSECURITY_DESCRIPTOR orig_sd = NULL;
            if (GetNamedSecurityInfoW(conf_path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                      NULL, NULL, &orig_dacl, NULL, &orig_sd) == ERROR_SUCCESS && orig_sd) {
                SECURITY_DESCRIPTOR_CONTROL sd_ctrl = 0;
                DWORD sd_rev = 0;
                SECURITY_INFORMATION si = DACL_SECURITY_INFORMATION;
                if (GetSecurityDescriptorControl(orig_sd, &sd_ctrl, &sd_rev)) {
                    if (sd_ctrl & SE_DACL_PROTECTED) {
                        si |= PROTECTED_DACL_SECURITY_INFORMATION;
                    } else {
                        si |= UNPROTECTED_DACL_SECURITY_INFORMATION;
                    }
                }
                (void)SetNamedSecurityInfoW(tmp_path, SE_FILE_OBJECT, si, NULL, NULL, orig_dacl, NULL);
                LocalFree(orig_sd);
            }
            DWORD keep_attrs = finfo.dwFileAttributes &
                               (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE);
            if (keep_attrs != 0) {
                (void)SetFileAttributesW(tmp_path, keep_attrs);
            }
        }

        WIN32_FILE_ATTRIBUTE_DATA written_fad;
        bool have_written_meta =
            (GetFileAttributesExW(tmp_path, GetFileExInfoStandard, &written_fad) != FALSE);

        bool moved = false;
        bool concurrent_edit = false;
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (!conf_snapshot_matches(conf_path, &finfo)) {
                concurrent_edit = true;
                break;
            }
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
        if (moved) {
            if (have_written_meta) {
                g_written_mtime = written_fad.ftLastWriteTime;
                g_written_size_low = written_fad.nFileSizeLow;
                g_written_size_high = written_fad.nFileSizeHigh;
                g_written_valid = true;
            }
            return true;
        }
        DeleteFileW(tmp_path);
        if (!concurrent_edit) {
            return false;
        }
    }
    return false;
}

static DWORD WINAPI tracker_worker_proc(LPVOID param) {
    TrackerJob *job = (TrackerJob *)param;
    WPARAM status = TRACKER_UPDATE_FAILED;
    size_t tracker_count = 0;

    char *clean = NULL;
    if (fetch_and_sanitize_trackers(&clean, &tracker_count) && tracker_count > 0 && !is_aborted()) {
        bool no_conf = false;
        bool conf_untouched = false;
        if (write_updated_conf_atomic(job, clean, &no_conf, &conf_untouched) && !is_aborted()) {
            /* 交由 UI 线程使用最新的 running_* 快照执行本机 RPC 热更新，避免抓取期间重启/改密失效。 */
            g_pending_conf_clean = (job->conf_was_clean && conf_untouched);
            free(InterlockedExchangePointer(&g_pending_trackers, clean));
            clean = NULL;
            status = TRACKER_UPDATE_WRITTEN;
        } else if (no_conf) {
            status = TRACKER_UPDATE_NO_CONF;
        }
    }
    free(clean);

    HWND hwnd = job->notify_hwnd;
    free(job);

    if (!is_aborted() && hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_APP_TRACKERS_DONE, status, (LPARAM)tracker_count);
    }
    /* Release g_updating only after PostMessageW so a follow-up start cannot
       overwrite g_pending_trackers before the previous completion is queued. */
    InterlockedExchange(&g_updating, 0);
    return 0;
}

bool tracker_updater_start_async(HWND notify_hwnd, const Aria2Proc *proc) {
    if (!notify_hwnd || !proc || proc->conf_path[0] == L'\0' || is_aborted()) return false;
    if (InterlockedCompareExchange(&g_updating, 1, 0) != 0) {
        return false;
    }
    /* Reap any previous worker before starting a new one so we never abandon
       or close the handle of a thread that is still winding down. */
    if (g_worker_thread) {
        if (WaitForSingleObject(g_worker_thread, TRACKER_REAP_WAIT_MS) != WAIT_OBJECT_0) {
            InterlockedExchange(&g_updating, 0);
            return false;
        }
        CloseHandle(g_worker_thread);
        g_worker_thread = NULL;
    }
    g_written_valid = false;
    free(InterlockedExchangePointer(&g_pending_trackers, NULL));
    g_pending_conf_clean = false;

    TrackerJob *job = (TrackerJob *)calloc(1, sizeof(TrackerJob));
    if (!job) {
        InterlockedExchange(&g_updating, 0);
        return false;
    }

    job->notify_hwnd = notify_hwnd;
    job->conf_was_clean = !aria2_proc_conf_stale(proc);
    job->orig_mtime = proc->conf_mtime;
    job->orig_size_low = proc->conf_size_low;
    job->orig_size_high = proc->conf_size_high;
    wcsncpy(job->conf_path, proc->conf_path, MAX_PATH - 1);
    job->conf_path[MAX_PATH - 1] = L'\0';

    HANDLE hthread = CreateThread(NULL, TRACKER_WORKER_STACK_BYTES, tracker_worker_proc, job, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!hthread) {
        free(job);
        InterlockedExchange(&g_updating, 0);
        return false;
    }

    g_worker_thread = hthread;
    return true;
}
