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
/* 退出等待预算：UI 线程退出时最多等待 300 ms，避免阻塞 Windows 5 s 关机窗口。 */
#define TRACKER_CANCEL_WAIT_MS              300UL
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
/* Written by the worker only while g_updating != 0, strictly before the releasing
 * InterlockedExchange(&g_updating, 0). Readers in matches_written_meta() call
 * tracker_updater_is_busy() first, whose InterlockedCompareExchange full barrier
 * acquires every g_written_* store that preceded the worker's release. */
static bool          g_written_valid = false;
static FILETIME      g_written_mtime;
static DWORD         g_written_size_low = 0;
static DWORD         g_written_size_high = 0;
static void *volatile g_pending_trackers = NULL;
static volatile bool g_pending_conf_clean = false;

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
    /* is_busy() performs a full-barrier InterlockedCompareExchange: observing
       g_updating == 0 guarantees the worker's g_written_* stores are visible. */
    if (!mtime || tracker_updater_is_busy() || !g_written_valid) return false;
    return mtime->dwLowDateTime == g_written_mtime.dwLowDateTime &&
           mtime->dwHighDateTime == g_written_mtime.dwHighDateTime &&
           size_low == g_written_size_low &&
           size_high == g_written_size_high;
}

char *tracker_updater_take_pending_trackers(bool *out_conf_clean) {
    if (out_conf_clean) *out_conf_clean = false;
    if (tracker_updater_is_busy()) return NULL;
    /* Full-barrier exchange acquires g_pending_conf_clean, which the worker wrote
       before publishing g_pending_trackers (and before clearing g_updating). */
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
    /* Pure non-blocking check on the UI thread: the worker clears g_updating right
       before PostMessageW and may still be returning from its entry point. Any
       handle not yet signaled is reaped by the 5 s IDT_IDLE_MEM_TRIM hook or the
       next start_async, never by sleeping inside message handling. */
    if (WaitForSingleObject(g_worker_thread, 0) != WAIT_OBJECT_0) return;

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

/* Remaining wall-clock budget in ms: min(rem_mirror, rem_total), 0 once either
 * deadline is reached. GetTickCount64 is monotonic and never regresses. */
static ULONGLONG tracker_stage_budget_ms(ULONGLONG now_tick, ULONGLONG total_start, ULONGLONG mirror_start) {
    ULONGLONG total_elapsed = now_tick - total_start;
    ULONGLONG mirror_elapsed = now_tick - mirror_start;
    ULONGLONG rem_total = (total_elapsed >= TRACKER_TOTAL_DEADLINE_MS) ? 0ULL : (TRACKER_TOTAL_DEADLINE_MS - total_elapsed);
    ULONGLONG rem_mirror = (mirror_elapsed >= TRACKER_MIRROR_DEADLINE_MS) ? 0ULL : (TRACKER_MIRROR_DEADLINE_MS - mirror_elapsed);
    return (rem_total < rem_mirror) ? rem_total : rem_mirror;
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

    /* 会话初始默认超时（每次阻塞调用前都会在请求句柄上按剩余预算收紧覆盖）。 */
    pTimeouts(hsession, 4000, 5000, 5000, 8000);

    /* 显式开启 TLS 1.2/1.3，确保 Windows 7 也能正常握手现代 HTTPS 镜像。 */
    if (pSetOpt) {
        DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
        if (!pSetOpt(hsession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos))) {
            protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
            pSetOpt(hsession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos));
        }
    }

    const ULONGLONG total_start = GetTickCount64();
    const size_t mirror_count = sizeof(kTrackerMirrors) / sizeof(kTrackerMirrors[0]);
    for (size_t m = 0; m < mirror_count && !ok && !is_aborted(); ++m) {
        ULONGLONG now_tick = GetTickCount64();
        if (now_tick - total_start >= TRACKER_TOTAL_DEADLINE_MS) {
            break;
        }
        const ULONGLONG mirror_start = now_tick;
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
            DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_ALL;
            pSetOpt(hreq, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
        }

        /*
         * WinHTTP 硬预算分配：DNS 解析 + TCP 建连 + TLS 握手全部发生在 WinHttpSendRequest
         * 内部，因此给该阶段的 resolve/connect/send 不活动超时之和限定为
         * send_budget = min(7000, budget/2)；首包接收 WinHttpReceiveResponse 将当前剩余
         * budget 减去 3 ms（给其余三个参数各 1 ms）后作为 receive 超时，保证传给
         * WinHttpSetTimeouts 的四段参数之和不超过当前剩余墙钟预算 budget。
         * 注意 WinHTTP 超时参数 0 表示“无限等待”，绝不可传 0。
         */
        do {
            now_tick = GetTickCount64();
            ULONGLONG budget = tracker_stage_budget_ms(now_tick, total_start, mirror_start);
            ULONGLONG send_budget = (budget / 2ULL < 7000ULL) ? (budget / 2ULL) : 7000ULL;
            if (send_budget < 3ULL) {
                break;
            }
            {
                int r_ms = (int)(send_budget / 3ULL);
                int c_ms = (int)(send_budget / 3ULL);
                int s_ms = (int)(send_budget - (ULONGLONG)r_ms - (ULONGLONG)c_ms);
                ULONGLONG rest_ms = budget - send_budget;
                /* send_budget <= budget / 2 且 >= 3，因此 rest_ms >= 3，v_ms 恒 >= 3（绝不为 0）。 */
                int v_ms = (int)((rest_ms < 8000ULL) ? rest_ms : 8000ULL);
                (void)pTimeouts(hreq, r_ms, c_ms, s_ms, v_ms);
            }
            if (is_aborted() ||
                !pSendReq(hreq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                          WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
                break;
            }

            /* pSendReq 返回后立即核对单镜像与全局墙钟截止，超期直接关闭句柄回退/结束。 */
            budget = tracker_stage_budget_ms(GetTickCount64(), total_start, mirror_start);
            if (budget < 4ULL) {
                break;
            }
            /* ReceiveResponse 只消费已建连句柄的回包，仅 receive 超时生效：
               resolve/connect/send 各 1 ms，四者之和恰为 budget。 */
            (void)pTimeouts(hreq, 1, 1, 1, (int)(budget - 3ULL));
            BOOL recv_ok = (!is_aborted() && pRecvResp(hreq, NULL));
            budget = tracker_stage_budget_ms(GetTickCount64(), total_start, mirror_start);
            if (budget == 0ULL) {
                break;
            }
            if (!recv_ok) {
                break;
            }

            {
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
                        DWORD last_rcv_to = (budget < 8000ULL) ? (DWORD)budget : 8000UL;
                        if (last_rcv_to == 0UL) last_rcv_to = 1UL;
                        if (pSetOpt) {
                            DWORD rcv_init = last_rcv_to;
                            pSetOpt(hreq, WINHTTP_OPTION_RECEIVE_TIMEOUT, &rcv_init, sizeof(rcv_init));
                        }
                        while (!is_aborted()) {
                            ULONGLONG cur_tick = GetTickCount64();
                            ULONGLONG rem = tracker_stage_budget_ms(cur_tick, total_start, mirror_start);
                            if (rem == 0ULL) {
                                read_err = true;
                                break;
                            }
                            if (pSetOpt && rem < 8000ULL) {
                                DWORD rcv_to = (DWORD)rem;
                                if (rcv_to < last_rcv_to) {
                                    pSetOpt(hreq, WINHTTP_OPTION_RECEIVE_TIMEOUT, &rcv_to, sizeof(rcv_to));
                                    last_rcv_to = rcv_to;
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
        } while (0);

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
/* Re-read the target and verify identity + mtime + size snapshot AND exact content
 * (length, FNV-1a hash and bytes) before each MoveFileExW attempt. Catches FAT32
 * same-size edits made within a single 2-second coarse mtime tick. */
static bool conf_snapshot_matches(const WCHAR *conf_path, const BY_HANDLE_FILE_INFORMATION *snap,
                                  const char *expected, size_t expected_len, uint64_t expected_hash,
                                  char **scratch, size_t *scratch_cap) {
    if (!expected || expected_len > ARIA2_CONF_MAX_BYTES || !scratch || !scratch_cap) return false;
    HANDLE hcheck = CreateFileW(conf_path, GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hcheck == INVALID_HANDLE_VALUE) return false;

    BY_HANDLE_FILE_INFORMATION cur;
    bool ok = (GetFileInformationByHandle(hcheck, &cur) != FALSE);
    if (ok) {
        ULONGLONG cur_size = ((ULONGLONG)cur.nFileSizeHigh << 32) | (ULONGLONG)cur.nFileSizeLow;
        ok = (cur.dwVolumeSerialNumber == snap->dwVolumeSerialNumber &&
              cur.nFileIndexHigh == snap->nFileIndexHigh &&
              cur.nFileIndexLow == snap->nFileIndexLow &&
              cur.ftLastWriteTime.dwLowDateTime == snap->ftLastWriteTime.dwLowDateTime &&
              cur.ftLastWriteTime.dwHighDateTime == snap->ftLastWriteTime.dwHighDateTime &&
              cur.nFileSizeLow == snap->nFileSizeLow &&
              cur.nFileSizeHigh == snap->nFileSizeHigh &&
              cur_size == (ULONGLONG)expected_len);
    }
    if (ok && expected_len > 0) {
        if (*scratch_cap < expected_len) {
            char *grown = (char *)realloc(*scratch, expected_len);
            if (!grown) {
                ok = false;
            } else {
                *scratch = grown;
                *scratch_cap = expected_len;
            }
        }
        if (ok) {
            DWORD got = 0;
            if (!win_read_file_exact(hcheck, *scratch, (DWORD)expected_len, &got) ||
                got != (DWORD)expected_len ||
                aria2_fnv1a_64(*scratch, expected_len) != expected_hash ||
                memcmp(*scratch, expected, expected_len) != 0) {
                ok = false;
            }
        }
    }
    CloseHandle(hcheck);
    return ok;
}

static bool write_updated_conf_atomic(const TrackerJob *job, const char *trackers,
                                      bool *out_no_conf, bool *out_conf_untouched) {
    if (out_no_conf) *out_no_conf = false;
    if (out_conf_untouched) *out_conf_untouched = false;
    if (is_aborted()) return false;

    const WCHAR *conf_path = job->conf_path;

    /* 有界读-改-写重试（最多 3 次）：若在读旧配置到改名落盘期间外部工具修改了
       aria2.conf，立即放弃本次临时文件并基于最新文件重新合并，防止静默覆盖用户编辑。 */
    uint64_t initial_hash = 0;
    size_t initial_len = 0;
    bool have_initial_hash = false;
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
        old_conf = (char *)malloc((size_t)fsize + 1);
        if (!old_conf) {
            CloseHandle(hfile);
            return false;
        }
        if (fsize > 0) {
            DWORD read_got = 0;
            if (!win_read_file_exact(hfile, old_conf, (DWORD)fsize, &read_got) || read_got != (DWORD)fsize) {
                free(old_conf);
                CloseHandle(hfile);
                return false;
            }
            old_len = (size_t)fsize;
        }
        old_conf[old_len] = '\0';
        CloseHandle(hfile);

        /* 纯字节文本守卫：嵌入 NUL 或 UTF-16LE/BE（含 UTF-32LE）BOM 会让 NUL 结尾的
           合并器在首个 NUL 处截断并丢弃后续全部配置。立即放弃且不创建临时文件，
           原文件逐字节保持不变。空配置（old_len == 0）合法；UTF-8 BOM 保留支持。 */
        bool binary_conf = false;
        if (old_len > 0 && memchr(old_conf, '\0', old_len) != NULL) {
            binary_conf = true;
        }
        if (old_len >= 2) {
            unsigned char b0 = (unsigned char)old_conf[0];
            unsigned char b1 = (unsigned char)old_conf[1];
            /* FF FE 同时覆盖 UTF-16LE BOM 与 UTF-32LE BOM (FF FE 00 00) */
            if ((b0 == 0xFF && b1 == 0xFE) || (b0 == 0xFE && b1 == 0xFF)) {
                binary_conf = true;
            }
        }
        if (binary_conf) {
            free(old_conf);
            return false;
        }

        uint64_t old_hash = aria2_fnv1a_64(old_conf, old_len);
        if (out_conf_untouched) {
            bool meta_same =
                (finfo.ftLastWriteTime.dwLowDateTime == job->orig_mtime.dwLowDateTime &&
                 finfo.ftLastWriteTime.dwHighDateTime == job->orig_mtime.dwHighDateTime &&
                 finfo.nFileSizeLow == job->orig_size_low &&
                 finfo.nFileSizeHigh == job->orig_size_high);
            /* 若重试前发生过并发修改，old_hash 会与首次读入哈希不同，同样判为非 untouched。 */
            *out_conf_untouched = meta_same &&
                (!have_initial_hash || (old_hash == initial_hash && old_len == initial_len));
        }
        if (!have_initial_hash) {
            initial_hash = old_hash;
            initial_len = old_len;
            have_initial_hash = true;
        }

        size_t out_cap = old_len + strlen(trackers) + 128;
        char *new_conf = (char *)malloc(out_cap);
        if (!new_conf) {
            free(old_conf);
            return false;
        }

        size_t new_len = aria2_update_conf_key_in_memory(old_conf,
                                                         "bt-tracker", trackers,
                                                         new_conf, out_cap);
        bool unchanged = (new_len != (size_t)-1 && new_len == old_len &&
                          memcmp(old_conf, new_conf, new_len) == 0);

        /* 防止合并后超过管理上限 512KB，导致管理器下一轮因 conf_oversized 拒管该配置。 */
        if (new_len == (size_t)-1 || new_len > ARIA2_CONF_MAX_BYTES || is_aborted()) {
            free(old_conf);
            free(new_conf);
            return false;
        }

        /* Skip disk write + fsync when the tracker list is already identical. */
        if (unchanged) {
            free(old_conf);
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
                free(old_conf);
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
            free(old_conf);
            free(new_conf);
            return false;
        }
        bool wrote = win_write_file_exact(htmp, new_conf, (DWORD)new_len) &&
                     (FlushFileBuffers(htmp) != FALSE);
        CloseHandle(htmp);
        free(new_conf);

        if (!wrote || is_aborted()) {
            free(old_conf);
            DeleteFileW(tmp_path);
            return false;
        }

        /* 保留原 aria2.conf 的自定义 DACL（如收紧的 rpc-secret 权限）与文件属性。 */
        {
            bool dacl_restore_failed = false;
            PACL orig_dacl = NULL;
            PSECURITY_DESCRIPTOR orig_sd = NULL;
            DWORD get_sec_err = GetNamedSecurityInfoW(conf_path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                                      NULL, NULL, &orig_dacl, NULL, &orig_sd);
            if (get_sec_err == ERROR_SUCCESS && orig_sd) {
                SECURITY_DESCRIPTOR_CONTROL sd_ctrl = 0;
                DWORD sd_rev = 0;
                SECURITY_INFORMATION si = DACL_SECURITY_INFORMATION;
                bool dacl_protected = false;
                if (GetSecurityDescriptorControl(orig_sd, &sd_ctrl, &sd_rev)) {
                    if (sd_ctrl & SE_DACL_PROTECTED) {
                        si |= PROTECTED_DACL_SECURITY_INFORMATION;
                        dacl_protected = true;
                    } else {
                        si |= UNPROTECTED_DACL_SECURITY_INFORMATION;
                    }
                }
                DWORD sec_err = SetNamedSecurityInfoW(tmp_path, SE_FILE_OBJECT, si, NULL, NULL, orig_dacl, NULL);
                LocalFree(orig_sd);
                if (sec_err != ERROR_SUCCESS && dacl_protected) {
                    /* 原文件有受保护 DACL 时，恢复失败绝不能用宽继承权限临时文件覆盖。 */
                    dacl_restore_failed = true;
                }
            } else if (get_sec_err == ERROR_ACCESS_DENIED ||
                       get_sec_err == ERROR_PRIVILEGE_NOT_HELD) {
                /* 无法读取原文件 DACL（可能已收紧 READ_CONTROL），禁止用宽继承权限临时文件覆盖。 */
                dacl_restore_failed = true;
            }
            if (dacl_restore_failed) {
                free(old_conf);
                DeleteFileW(tmp_path);
                return false;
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
        char *snap_buf = NULL;
        size_t snap_cap = 0;
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (!conf_snapshot_matches(conf_path, &finfo, old_conf, old_len, old_hash,
                                       &snap_buf, &snap_cap)) {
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
        free(snap_buf);
        if (moved) {
            free(old_conf);
            if (have_written_meta) {
                g_written_mtime = written_fad.ftLastWriteTime;
                g_written_size_low = written_fad.nFileSizeLow;
                g_written_size_high = written_fad.nFileSizeHigh;
                g_written_valid = true;
            }
            return true;
        }
        free(old_conf);
        DeleteFileW(tmp_path);
        if (!concurrent_edit) {
            return false;
        }
    }
    return false;
}

static DWORD WINAPI tracker_worker_proc(LPVOID param) {
    /* Worker 默认栈预约为 256 KB，为崩溃过滤器 dbghelp 预留 32 KB 栈保证（仅影响保留页，不增常驻内存）。 */
    ULONG guar = 32768UL;
    (void)SetThreadStackGuarantee(&guar);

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
        } else {
            status = TRACKER_UPDATE_WRITE_FAILED;
        }
    }
    if (status != TRACKER_UPDATE_WRITTEN) {
        /* 失败/无配置路径同样清理旧 pending（指针交换原子转移所有权，无双重释放），
           保证 UI 领取结果时与本次完成状态严格一致。 */
        g_pending_conf_clean = false;
        free(InterlockedExchangePointer(&g_pending_trackers, NULL));
    }
    free(clean);

    HWND hwnd = job->notify_hwnd;
    free(job);

    /* 严格完成顺序：所有结果字段（g_written_* 已在上方写入）与 g_pending_conf_clean、
       g_pending_trackers（InterlockedExchangePointer 全屏障发布）先全部就绪，
       再用全屏障 InterlockedExchange 清 g_updating=0，最后投递完成消息。
       这样 UI 收到 WM_APP_TRACKERS_DONE 时 !is_busy()、take_pending_trackers 与
       matches_written_meta 均已可见且非阻塞；若用户在投递前瞬间再次启动新任务，
       start_async 会把 g_updating 置回 1，旧 DONE 到达时 is_busy() 为 true 自动忽略旧结果。 */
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
    /* Reap any previous worker before starting a new one so we never abandon
       or close the handle of a thread that is still winding down.
       非阻塞检查：仅当上一线程已退出（句柄已 signaled）才关闭其句柄。 */
    if (g_worker_thread) {
        if (WaitForSingleObject(g_worker_thread, 0) != WAIT_OBJECT_0) {
            InterlockedExchange(&g_updating, 0);
            return false;
        }
        CloseHandle(g_worker_thread);
        g_worker_thread = NULL;
    }
    g_written_valid = false;
    /* g_updating 已为 1 且上一 worker（若有）已退出，此处清理未领取的旧 pending 安全无竞争。 */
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
