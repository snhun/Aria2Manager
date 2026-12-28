#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>

#include "aria2_proc.h"
#include "conf_text.h"
#include "rpc_proto.h"
#include "sys_dll.h"
#include "win_io.h"

#include <wincrypt.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Stop budgets (all enforced against one monotonic GetTickCount64 deadline).
 * Upstream aria2.shutdown / forceShutdown only schedule TimedHaltCommand after
 * 3 seconds, so waiting 1.0 s + 0.4 s never observes a graceful exit. Instead we
 * give aria2.saveSession (synchronous __temp write + atomic rename on aria2's
 * single event loop) the primary window, send shutdown, briefly poll, then fall
 * back to TerminateProcess. Worst-case shutdown stop = 1800 + 300 + 200 + 250 =
 * 2550 ms (<= ARIA2_STOP_BUDGET_MS 2600 ms); manual stop budget is 1450 ms so UI
 * never stalls on a silent RPC endpoint. Remaining headroom before Windows 5 s
 * HungAppTimeout covers tracker join (recommended <=300 ms) and shell cleanup.
 */
#define ARIA2_STOP_BUDGET_MS            2600UL
#define ARIA2_MANUAL_STOP_BUDGET_MS     1450UL
#define ARIA2_SAVE_SESSION_TIMEOUT_MS   1800UL
#define ARIA2_SHUTDOWN_RPC_TIMEOUT_MS   300UL
#define ARIA2_SHUTDOWN_POST_WAIT_MS     200UL
#define ARIA2_TERM_WAIT_MS              250UL
#define ARIA2_TRACKER_RPC_TIMEOUT_MS    250UL
#define ARIA2_LOG_ROTATE_BYTES          (8ULL * 1024 * 1024)

#define LOCAL_PROCESS_POWER_THROTTLING  4
#define LOCAL_POWER_THROTTLING_VER      1UL
#define LOCAL_POWER_THROTTLING_ECOQOS   1UL

typedef BOOL (WINAPI *PFN_SetProcessInformation)(HANDLE, int, LPVOID, DWORD);
static INIT_ONCE g_set_proc_info_once = INIT_ONCE_STATIC_INIT;
static PFN_SetProcessInformation g_set_proc_info = NULL;

static BOOL CALLBACK resolve_set_proc_info_cb(PINIT_ONCE once, PVOID param, PVOID *context) {
    (void)once;
    (void)param;
    (void)context;
    HMODULE hkernel = GetModuleHandleW(L"kernel32.dll");
    if (hkernel) {
        g_set_proc_info = (PFN_SetProcessInformation)(ULONG_PTR)GetProcAddress(hkernel, "SetProcessInformation");
    }
    return TRUE;
}

void aria2_set_process_ecoqos(HANDLE hproc, bool enable) {
    if (!hproc) return;

    typedef struct LocalPowerThrottling {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    } LocalPowerThrottling;

    InitOnceExecuteOnce(&g_set_proc_info_once, resolve_set_proc_info_cb, NULL, NULL);
    if (g_set_proc_info) {
        LocalPowerThrottling pt;
        pt.Version = LOCAL_POWER_THROTTLING_VER;
        pt.ControlMask = LOCAL_POWER_THROTTLING_ECOQOS;
        pt.StateMask = enable ? LOCAL_POWER_THROTTLING_ECOQOS : 0;
        g_set_proc_info(hproc, LOCAL_PROCESS_POWER_THROTTLING, &pt, sizeof(pt));
    }
}

static void release_process_handle(Aria2Proc *ctx) {
    if (ctx->process_handle) {
        CloseHandle(ctx->process_handle);
        ctx->process_handle = NULL;
    }
}

static bool is_unc_path_w(const WCHAR *path) {
    return path && path[0] == L'\\' && path[1] == L'\\';
}

static bool is_safe_cli_file_path(const WCHAR *path);

static void ensure_parent_dir_exists(const WCHAR *file_path) {
    /* UNC paths can block for tens of seconds on SMB reconnect on the UI thread. */
    if (!file_path || !*file_path || is_unc_path_w(file_path)) return;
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

static void resolve_base_paths(Aria2Proc *ctx) {
    DWORD len = GetModuleFileNameW(NULL, ctx->base_dir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        ctx->base_dir[0] = L'\0';
        ctx->aria2_exe[0] = L'\0';
        ctx->conf_path[0] = L'\0';
        return;
    } else {
        WCHAR *slash = wcsrchr(ctx->base_dir, L'\\');
        if (slash) {
            *slash = L'\0';
        }
        /*
         * The executable can live at a drive root ("C:\\Aria2Manager.exe").
         * Keep the trailing backslash so every join produces an absolute path.
         */
        if (ctx->base_dir[0] != L'\0' && ctx->base_dir[1] == L':' &&
            ctx->base_dir[2] == L'\0') {
            ctx->base_dir[2] = L'\\';
            ctx->base_dir[3] = L'\0';
        }
    }

    const WCHAR *sep = win_path_sep(ctx->base_dir);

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
    int need = MultiByteToWideChar(CP_UTF8, 0, rel, -1, tmp, MAX_PATH);
    if (need <= 0 || need > MAX_PATH || wcschr(tmp, L'"') != NULL) {
        out_w[0] = L'\0';
        return;
    }

    bool has_drive = (((tmp[0] >= L'A' && tmp[0] <= L'Z') ||
                       (tmp[0] >= L'a' && tmp[0] <= L'z')) &&
                      tmp[1] == L':' && (tmp[2] == L'\\' || tmp[2] == L'\0'));
    bool is_unc = (tmp[0] == L'\\' && tmp[1] == L'\\');
    bool is_drive_root_rel = (tmp[0] == L'\\' && tmp[1] != L'\\');
    if (((tmp[0] >= L'A' && tmp[0] <= L'Z') || (tmp[0] >= L'a' && tmp[0] <= L'z')) &&
        tmp[1] == L':' && !has_drive) {
        /* 拒绝盘符相对路径 X:foo（依赖每盘 CWD，拼进 base_dir 会产生非法冒号路径）。 */
        out_w[0] = L'\0';
        return;
    } else if (is_drive_root_rel) {
        /* 根相对路径 \foo：按 base_dir 的盘符归约，与 aria2c（CWD=base_dir）解析保持一致。 */
        bool base_has_drive = (base_dir &&
                               ((base_dir[0] >= L'A' && base_dir[0] <= L'Z') ||
                                (base_dir[0] >= L'a' && base_dir[0] <= L'z')) &&
                               base_dir[1] == L':');
        if (base_has_drive) {
            int n = _snwprintf(out_w, out_cap, L"%lc:%ls", base_dir[0], tmp);
            if (n < 0 || (size_t)n >= out_cap) {
                out_w[0] = L'\0';
            } else {
                out_w[out_cap - 1] = L'\0';
            }
        } else if ((size_t)need <= out_cap) {
            memcpy(out_w, tmp, (size_t)need * sizeof(WCHAR));
        } else {
            out_w[0] = L'\0';
        }
    } else if (has_drive || is_unc) {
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
        if ((size_t)need > out_cap) {
            out_w[0] = L'\0';
            return;
        }
        memcpy(out_w, tmp, (size_t)need * sizeof(WCHAR));
    } else if (tmp[0] == L'.' && tmp[1] == L'\0') {
        size_t blen = wcslen(base_dir);
        if (blen + 1 > out_cap) {
            out_w[0] = L'\0';
            return;
        }
        memcpy(out_w, base_dir, (blen + 1) * sizeof(WCHAR));
    } else {
        int n = _snwprintf(out_w, out_cap, L"%ls%ls%ls", base_dir, win_path_sep(base_dir), tmp);
        if (n < 0 || (size_t)n >= out_cap) {
            out_w[0] = L'\0';
        } else {
            out_w[out_cap - 1] = L'\0';
        }
    }
}

static void format_default_file_path(const WCHAR *base_dir, const WCHAR *filename, WCHAR *out_w, size_t out_cap) {
    int n = _snwprintf(out_w, out_cap, L"%ls%ls%ls", base_dir, win_path_sep(base_dir), filename);
    if (n < 0 || (size_t)n >= out_cap) {
        out_w[0] = L'\0';
    } else {
        out_w[out_cap - 1] = L'\0';
    }
}

/*
 * Reset every conf-derived field. `has_conf` keeps the launch mode stable: the
 * cache keeps `conf_exists=true` (never silently downgrading to the no-conf
 * launch path) so start_ex can refuse to launch until the conf is readable again.
 */
static void reset_conf_derived(Aria2Proc *ctx, bool has_conf, bool readable) {
    ctx->conf_exists = has_conf;
    ctx->conf_readable = readable;
    ctx->conf_oversized = false;
    ctx->conf_has_log_key = false;
    ctx->conf_has_log_level = false;
    ctx->conf_has_input_file_key = false;
    ctx->conf_has_save_session_key = false;
    ctx->conf_has_invalid_option = false;
    ctx->rpc_enabled = !has_conf; /* --enable-rpc is only implied without a conf */
    ctx->rpc_secure = false;
    ctx->rpc_allow_origin_all = false;
    ctx->rpc_secret_overflow = false;
    ctx->conf_missing_streak = 0;
    ctx->conf_mtime.dwLowDateTime = 0;
    ctx->conf_mtime.dwHighDateTime = 0;
    ctx->conf_size_low = 0;
    ctx->conf_size_high = 0;
    ctx->rpc_port = ARIA2_CONF_DEFAULT_RPC_PORT;
    ctx->rpc_secret[0] = '\0';
    ctx->input_file[0] = L'\0';
    ctx->save_session[0] = L'\0';

    format_default_file_path(ctx->base_dir, L"aria2.log", ctx->log_path, MAX_PATH);
    if (!has_conf) {
        /* 无配置文件模式也补齐默认会话文件闭环，确保退出时进度能持久化。 */
        format_default_file_path(ctx->base_dir, L"aria2.session", ctx->save_session, MAX_PATH);
        format_default_file_path(ctx->base_dir, L"aria2.session", ctx->input_file, MAX_PATH);
    }

    wcsncpy(ctx->download_dir, ctx->base_dir, MAX_PATH - 1);
    ctx->download_dir[MAX_PATH - 1] = L'\0';
}

static void apply_conf_settings(Aria2Proc *ctx, const Aria2ConfSettings *st) {
    ctx->rpc_enabled = st->rpc_enabled;
    ctx->rpc_secure = st->rpc_secure;
    ctx->rpc_allow_origin_all = st->rpc_allow_origin_all;
    ctx->rpc_secret_overflow = st->rpc_secret_overflow;
    ctx->rpc_port = st->rpc_port;
    ctx->conf_has_log_key = st->has_log_key;
    ctx->conf_has_log_level = st->has_log_level;
    ctx->conf_has_input_file_key = st->has_input_file_key;
    ctx->conf_has_save_session_key = st->has_save_session_key;
    ctx->conf_has_invalid_option = st->has_invalid_option;
    memcpy(ctx->rpc_secret, st->rpc_secret, sizeof(ctx->rpc_secret));

    if (st->has_log_key) {
        if (st->has_log && st->log_path[0] != '\0') {
            WCHAR candidate[MAX_PATH];
            resolve_rel_or_abs_w(ctx->base_dir, st->log_path, candidate, MAX_PATH);
            if (candidate[0] != L'\0') {
                DWORD attr = GetFileAttributesW(candidate);
                if (is_safe_cli_file_path(candidate) &&
                    !(attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))) {
                    wcsncpy(ctx->log_path, candidate, MAX_PATH - 1);
                    ctx->log_path[MAX_PATH - 1] = L'\0';
                } else {
                    /* 目录路径（如 log=. / log=C:\）不能作为日志文件，也不开启查看入口。 */
                    ctx->log_path[0] = L'\0';
                }
            } else {
                ctx->log_path[0] = L'\0';
            }
        } else {
            /* 用户显式写了 log= 或 log=-，尊重关闭文件日志的意图，不伪造默认路径。 */
            ctx->log_path[0] = L'\0';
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

    if (st->has_input_file_key) {
        if (st->input_file[0] != '\0') {
            resolve_rel_or_abs_w(ctx->base_dir, st->input_file, ctx->input_file, MAX_PATH);
        }
    }
    if (st->has_save_session_key) {
        if (st->save_session[0] != '\0') {
            resolve_rel_or_abs_w(ctx->base_dir, st->save_session, ctx->save_session, MAX_PATH);
        }
    } else if (!st->has_input_file_key) {
        /* 两者都未写时双指向 aria2.session 构成闭环；若用户只指定了 input-file，
           不覆写其清单、也不另存一个下次启动不会读取的 aria2.session。 */
        format_default_file_path(ctx->base_dir, L"aria2.session", ctx->save_session, MAX_PATH);
        format_default_file_path(ctx->base_dir, L"aria2.session", ctx->input_file, MAX_PATH);
    }
}

static void note_unreadable_conf(Aria2Proc *ctx) {
    if (ctx->conf_hash_valid) {
        /* 已有上次可信快照：仅标记本次不可读，绝不清零已知的 RPC/会话状态。 */
        ctx->conf_readable = false;
        return;
    }
    if (!ctx->conf_exists) {
        ctx->conf_generation++;
        ctx->conf_hash_valid = false;
        reset_conf_derived(ctx, true, false);
    } else {
        ctx->conf_readable = false;
    }
}

static void apply_empty_or_oversized_conf(Aria2Proc *ctx, ULONGLONG fsize,
                                          FILETIME mtime, DWORD size_lo, DWORD size_hi) {
    bool oversized_meta_changed =
        !ctx->conf_exists || !ctx->conf_oversized ||
        ctx->conf_size_low != size_lo || ctx->conf_size_high != size_hi ||
        ctx->conf_mtime.dwLowDateTime != mtime.dwLowDateTime ||
        ctx->conf_mtime.dwHighDateTime != mtime.dwHighDateTime;
    uint64_t empty_hash = aria2_fnv1a_64("", 0);
    bool changed = (fsize > ARIA2_CONF_MAX_BYTES)
                       ? oversized_meta_changed
                       : (!ctx->conf_exists || !ctx->conf_hash_valid ||
                          ctx->conf_content_hash != empty_hash);
    if (changed) {
        ctx->conf_generation++;
    }
    reset_conf_derived(ctx, true, fsize == 0);
    if (fsize == 0) {
        ctx->conf_content_hash = empty_hash;
        ctx->conf_hash_valid = true;
        format_default_file_path(ctx->base_dir, L"aria2.session", ctx->save_session, MAX_PATH);
        format_default_file_path(ctx->base_dir, L"aria2.session", ctx->input_file, MAX_PATH);
    } else {
        ctx->conf_oversized = true;
        ctx->conf_hash_valid = false;
    }
    ctx->conf_mtime = mtime;
    ctx->conf_size_low = size_lo;
    ctx->conf_size_high = size_hi;
}

static void reload_conf_cache(Aria2Proc *ctx) {
    if (!ctx) return;
    if (ctx->conf_path[0] == L'\0') {
        if (ctx->conf_exists) {
            ctx->conf_generation++;
        }
        ctx->conf_hash_valid = false;
        reset_conf_derived(ctx, false, false);
        return;
    }

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(ctx->conf_path, GetFileExInfoStandard, &fad)) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            if (!ctx->conf_exists) {
                reset_conf_derived(ctx, false, false);
                return;
            }
            /* 原子 Delete+rename 间隙防抖：首次 missing 保留上次可信快照，
               连续第 2 次独立观测仍 missing 才认定文件真正被删除。 */
            if (ctx->conf_missing_streak < 2) {
                ctx->conf_missing_streak++;
            }
            if (ctx->conf_missing_streak < 2) {
                return;
            }
            ctx->conf_generation++;
            ctx->conf_hash_valid = false;
            reset_conf_derived(ctx, false, false);
        } else {
            /* ACL 拒绝等非 not-found 属性读取失败：文件并未确认消失，但绝不能保留过期的可读标记。 */
            ctx->conf_missing_streak = 0;
            note_unreadable_conf(ctx);
        }
        return;
    }
    ctx->conf_missing_streak = 0;

    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        if (ctx->conf_exists) {
            ctx->conf_generation++;
        }
        ctx->conf_hash_valid = false;
        reset_conf_derived(ctx, false, false);
        return;
    }

    ULONGLONG stat_size = ((ULONGLONG)fad.nFileSizeHigh << 32) | (ULONGLONG)fad.nFileSizeLow;

    if (stat_size == 0 || stat_size > ARIA2_CONF_MAX_BYTES) {
        apply_empty_or_oversized_conf(ctx, stat_size, fad.ftLastWriteTime,
                                      fad.nFileSizeLow, fad.nFileSizeHigh);
        return;
    }

    HANDLE hfile = INVALID_HANDLE_VALUE;
    for (int open_try = 0; open_try < 5; ++open_try) {
        hfile = CreateFileW(ctx->conf_path, GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (hfile != INVALID_HANDLE_VALUE) break;
        DWORD err = GetLastError();
        if (err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION && err != ERROR_ACCESS_DENIED) {
            break;
        }
        if (open_try + 1 < 5) {
            Sleep(25);
        }
    }
    if (hfile == INVALID_HANDLE_VALUE) {
        note_unreadable_conf(ctx);
        return;
    }

    BY_HANDLE_FILE_INFORMATION finfo;
    if (!GetFileInformationByHandle(hfile, &finfo)) {
        CloseHandle(hfile);
        note_unreadable_conf(ctx);
        return;
    }
    if (finfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        CloseHandle(hfile);
        if (ctx->conf_exists) {
            ctx->conf_generation++;
        }
        ctx->conf_hash_valid = false;
        reset_conf_derived(ctx, false, false);
        return;
    }
    ULONGLONG fsize = ((ULONGLONG)finfo.nFileSizeHigh << 32) | (ULONGLONG)finfo.nFileSizeLow;
    if (fsize == 0 || fsize > ARIA2_CONF_MAX_BYTES) {
        CloseHandle(hfile);
        apply_empty_or_oversized_conf(ctx, fsize, finfo.ftLastWriteTime,
                                      finfo.nFileSizeLow, finfo.nFileSizeHigh);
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
    bool read_ok = win_read_file_exact(hfile, buf, (DWORD)fsize, &bytes_read);
    BY_HANDLE_FILE_INFORMATION finfo_after;
    bool info_after_ok = GetFileInformationByHandle(hfile, &finfo_after);
    CloseHandle(hfile);

    /* 读取后复核句柄元数据：原地并发改写会造成撕裂快照，本次不固化 hash/mtime。 */
    if (!read_ok || bytes_read != (DWORD)fsize || !info_after_ok ||
        finfo_after.nFileSizeLow != finfo.nFileSizeLow ||
        finfo_after.nFileSizeHigh != finfo.nFileSizeHigh ||
        finfo_after.ftLastWriteTime.dwLowDateTime != finfo.ftLastWriteTime.dwLowDateTime ||
        finfo_after.ftLastWriteTime.dwHighDateTime != finfo.ftLastWriteTime.dwHighDateTime) {
        if (use_heap) free(buf);
        note_unreadable_conf(ctx);
        return;
    }

    uint64_t content_hash = aria2_fnv1a_64(buf, bytes_read);
    bool content_changed = !ctx->conf_exists || !ctx->conf_hash_valid ||
                           ctx->conf_content_hash != content_hash;
    if (content_changed) {
        ctx->conf_generation++;
    }
    ctx->conf_content_hash = content_hash;
    ctx->conf_hash_valid = true;

    reset_conf_derived(ctx, true, true);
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
    /* UI 点击轻量路径：缓存可信且 size+mtime 未变时零 ReadFile、零 malloc、零锁重试直接返回。
       FAT32 同尺寸同 mtime 改写由 conf_watch 的 force 路径与启动前强读兜底；
       missing 防抖、锁文件重读和属性错误统一交由 reload_conf_cache 处理。 */
    if (ctx->conf_readable && ctx->conf_hash_valid && !ctx->conf_oversized &&
        ctx->conf_missing_streak == 0) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExW(ctx->conf_path, GetFileExInfoStandard, &fad) &&
            !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            fad.nFileSizeLow == ctx->conf_size_low &&
            fad.nFileSizeHigh == ctx->conf_size_high &&
            fad.ftLastWriteTime.dwLowDateTime == ctx->conf_mtime.dwLowDateTime &&
            fad.ftLastWriteTime.dwHighDateTime == ctx->conf_mtime.dwHighDateTime) {
            return;
        }
    }
    reload_conf_cache(ctx);
}

void aria2_proc_refresh_conf_force(Aria2Proc *ctx) {
    if (!ctx) return;
    reload_conf_cache(ctx);
}

/* 当用户修复 aria2.conf 时，只要不是手动停止，无论处于退避等待还是已熔断都立即重置并重试。 */
bool aria2_proc_should_retry_on_conf_change(Aria2Proc *ctx) {
    if (!ctx || ctx->manual_stopped) return false;
    if (!aria2_retry_has_failures(&ctx->retry)) return false;
    aria2_retry_reset(&ctx->retry);
    return true;
}

/* 启动前补建缺失的 input-file 空文件，并确保 save-session 所在父目录存在，防止刷盘失败。 */
static void ensure_session_files(const Aria2Proc *ctx) {
    if (!ctx) return;
    if (ctx->save_session[0] != L'\0' && !is_unc_path_w(ctx->save_session)) {
        ensure_parent_dir_exists(ctx->save_session);
    }
    if (ctx->input_file[0] == L'\0') return;
    if (is_unc_path_w(ctx->input_file)) return; /* 不在 UI 线程对远端 SMB 做预建 I/O */
    ensure_parent_dir_exists(ctx->input_file);
    HANDLE hfile = CreateFileW(ctx->input_file, GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hfile != INVALID_HANDLE_VALUE) {
        CloseHandle(hfile);
    }
}

static void rotate_log_if_needed(const WCHAR *log_path) {
    if (!log_path || log_path[0] == L'\0') return;
    /* 跳过 UNC 日志预扫描/改名，避免断网 SMB 阻塞 UI；交给 aria2c 自行写日志。 */
    if (is_unc_path_w(log_path)) return;

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(log_path, GetFileExInfoStandard, &fad)) return;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return;

    ULONGLONG size = ((ULONGLONG)fad.nFileSizeHigh << 32) | (ULONGLONG)fad.nFileSizeLow;
    if (size < ARIA2_LOG_ROTATE_BYTES) return;

    WCHAR backup[MAX_PATH + 8];
    int n = _snwprintf(backup, MAX_PATH + 8, L"%ls.1", log_path);
    if (n < 0 || n >= MAX_PATH + 8) return;
    backup[MAX_PATH + 7] = L'\0';

    MoveFileExW(log_path, backup, MOVEFILE_REPLACE_EXISTING);
}

typedef int    (WSAAPI *PFN_WSAStartup)(WORD, LPWSADATA);
typedef int    (WSAAPI *PFN_WSACleanup)(void);
typedef SOCKET (WSAAPI *PFN_socket)(int, int, int);
typedef int    (WSAAPI *PFN_setsockopt)(SOCKET, int, int, const char *, int);
typedef int    (WSAAPI *PFN_getsockopt)(SOCKET, int, int, char *, int *);
typedef int    (WSAAPI *PFN_ioctlsocket)(SOCKET, long, u_long *);
typedef int    (WSAAPI *PFN_connect)(SOCKET, const struct sockaddr *, int);
typedef int    (WSAAPI *PFN_select)(int, fd_set *, fd_set *, fd_set *, const struct timeval *);
typedef int    (WSAAPI *PFN_WSASend)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
typedef int    (WSAAPI *PFN_recv)(SOCKET, char *, int, int);
typedef int    (WSAAPI *PFN_closesocket)(SOCKET);
typedef int    (WSAAPI *PFN_WSAGetLastError)(void);

typedef struct Ws2Api {
    HMODULE             hmod;
    PFN_WSACleanup      p_WSACleanup;
    PFN_socket          p_socket;
    PFN_setsockopt      p_setsockopt;
    PFN_getsockopt      p_getsockopt;
    PFN_ioctlsocket     p_ioctlsocket;
    PFN_connect         p_connect;
    PFN_select          p_select;
    PFN_WSASend         p_WSASend;
    PFN_recv            p_recv;
    PFN_closesocket     p_closesocket;
    PFN_WSAGetLastError p_WSAGetLastError;
} Ws2Api;

static bool ws2_acquire(Ws2Api *api) {
    memset(api, 0, sizeof(*api));
    HMODULE hws2 = aria2_load_system_dll(L"ws2_32.dll");
    if (!hws2) return false;

    PFN_WSAStartup p_startup = (PFN_WSAStartup)(ULONG_PTR)GetProcAddress(hws2, "WSAStartup");
    api->p_WSACleanup      = (PFN_WSACleanup)(ULONG_PTR)GetProcAddress(hws2, "WSACleanup");
    api->p_socket          = (PFN_socket)(ULONG_PTR)GetProcAddress(hws2, "socket");
    api->p_setsockopt      = (PFN_setsockopt)(ULONG_PTR)GetProcAddress(hws2, "setsockopt");
    api->p_getsockopt      = (PFN_getsockopt)(ULONG_PTR)GetProcAddress(hws2, "getsockopt");
    api->p_ioctlsocket     = (PFN_ioctlsocket)(ULONG_PTR)GetProcAddress(hws2, "ioctlsocket");
    api->p_connect         = (PFN_connect)(ULONG_PTR)GetProcAddress(hws2, "connect");
    api->p_select          = (PFN_select)(ULONG_PTR)GetProcAddress(hws2, "select");
    api->p_WSASend         = (PFN_WSASend)(ULONG_PTR)GetProcAddress(hws2, "WSASend");
    api->p_recv            = (PFN_recv)(ULONG_PTR)GetProcAddress(hws2, "recv");
    api->p_closesocket     = (PFN_closesocket)(ULONG_PTR)GetProcAddress(hws2, "closesocket");
    api->p_WSAGetLastError = (PFN_WSAGetLastError)(ULONG_PTR)GetProcAddress(hws2, "WSAGetLastError");

    if (!p_startup || !api->p_WSACleanup || !api->p_socket || !api->p_setsockopt ||
        !api->p_getsockopt || !api->p_ioctlsocket || !api->p_connect || !api->p_select ||
        !api->p_WSASend || !api->p_recv || !api->p_closesocket || !api->p_WSAGetLastError) {
        FreeLibrary(hws2);
        return false;
    }

    WSADATA wsa;
    if (p_startup(MAKEWORD(2, 2), &wsa) != 0) {
        FreeLibrary(hws2);
        return false;
    }
    api->hmod = hws2;
    return true;
}

static void ws2_release(Ws2Api *api) {
    if (api->hmod) {
        api->p_WSACleanup();
        FreeLibrary(api->hmod);
        api->hmod = NULL;
    }
}

static u_short local_htons(u_short v) {
    return (u_short)((v >> 8) | (v << 8));
}

static bool send_http_post(const Ws2Api *ws2, SOCKET sock, const char *hdr, size_t hdr_len,
                           const char *body, size_t body_len,
                           ULONGLONG start_tick, DWORD timeout_ms) {
    if (hdr_len > (size_t)INT_MAX || body_len > (size_t)INT_MAX) return false;
    if (timeout_ms == 0) return false;

    WSABUF bufs[2];
    bufs[0].buf = (CHAR *)(uintptr_t)hdr;
    bufs[0].len = (ULONG)hdr_len;
    bufs[1].buf = (CHAR *)(uintptr_t)body;
    bufs[1].len = (ULONG)body_len;

    DWORD idx = 0;
    DWORD cur_sndtimeo = 0;
    while (idx < 2) {
        if (bufs[idx].len == 0) {
            idx++;
            continue;
        }
        ULONGLONG now = GetTickCount64();
        ULONGLONG elapsed = (now >= start_tick) ? (now - start_tick) : 0;
        if (elapsed >= (ULONGLONG)timeout_ms) {
            return false;
        }
        DWORD send_remain = (DWORD)((ULONGLONG)timeout_ms - elapsed);
        if (send_remain != cur_sndtimeo) {
            ws2->p_setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char *)&send_remain, sizeof(send_remain));
            cur_sndtimeo = send_remain;
        }
        DWORD sent = 0;
        if (ws2->p_WSASend(sock, bufs + idx, 2 - idx, &sent, 0, NULL, NULL) != 0 || sent == 0) {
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

static bool connect_with_timeout(const Ws2Api *ws2, SOCKET sock, const struct sockaddr_in *addr, DWORD timeout_ms) {
    u_long nonblock = 1;
    if (ws2->p_ioctlsocket(sock, FIONBIO, &nonblock) != 0) {
        /* 绝不退化为无超时阻塞 connect；socket 由调用方统一 closesocket 一次。 */
        return false;
    }

    int rc = ws2->p_connect(sock, (const struct sockaddr *)addr, sizeof(*addr));
    bool connected = false;
    if (rc == 0) {
        connected = true;
    } else if (ws2->p_WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set wfds, efds;
        wfds.fd_count = 1;
        wfds.fd_array[0] = sock;
        efds.fd_count = 1;
        efds.fd_array[0] = sock;

        struct timeval tv;
        tv.tv_sec = (long)(timeout_ms / 1000);
        tv.tv_usec = (long)((timeout_ms % 1000) * 1000);

        if (ws2->p_select(0, NULL, &wfds, &efds, &tv) > 0 &&
            wfds.fd_count > 0 && wfds.fd_array[0] == sock) {
            int so_err = 0;
            int opt_len = sizeof(so_err);
            if (ws2->p_getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&so_err, &opt_len) == 0 && so_err == 0) {
                connected = true;
            }
        }
    }

    nonblock = 0;
    ws2->p_ioctlsocket(sock, FIONBIO, &nonblock);
    return connected;
}

static bool send_local_rpc_with_ws2(const Ws2Api *ws2, int port, const char *json_body,
                                    size_t body_len, DWORD timeout_ms, bool *out_sent) {
    if (out_sent) *out_sent = false;
    if (!ws2 || !ws2->hmod) return false;
    if (port <= 0 || port > 65535) port = ARIA2_CONF_DEFAULT_RPC_PORT;

    bool ok = false;
    SOCKET sock = ws2->p_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock != INVALID_SOCKET) {
        BOOL nodelay = TRUE;
        ws2->p_setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof(nodelay));

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = local_htons((u_short)port);
        addr.sin_addr.s_addr = 0x0100007FUL;

        ULONGLONG start_tick = GetTickCount64();
        if (connect_with_timeout(ws2, sock, &addr, timeout_ms)) {
            ULONGLONG after_conn = GetTickCount64() - start_tick;
            char header[256];
            int hdr_len = _snprintf(
                header, sizeof(header),
                "POST /jsonrpc HTTP/1.1\r\n"
                "Host: 127.0.0.1:%d\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: %lu\r\n"
                "Connection: close\r\n\r\n",
                port, (unsigned long)body_len);
            if (after_conn < (ULONGLONG)timeout_ms &&
                hdr_len > 0 && hdr_len < (int)sizeof(header) &&
                send_http_post(ws2, sock, header, (size_t)hdr_len, json_body, body_len,
                               start_tick, timeout_ms)) {
                if (out_sent) *out_sent = true;
                char resp[2048];
                size_t total = 0;
                Aria2RpcRecvState rstate;
                aria2_rpc_recv_init(&rstate, sizeof(resp) - 1);
                bool recv_err = false;
                DWORD cur_rcvtimeo = 0;

                while (total < sizeof(resp) - 1) {
                    ULONGLONG elapsed = GetTickCount64() - start_tick;
                    if (elapsed >= (ULONGLONG)timeout_ms) {
                        break;
                    }
                    DWORD remain_ms = (DWORD)((ULONGLONG)timeout_ms - elapsed);
                    if (remain_ms != cur_rcvtimeo) {
                        ws2->p_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
                                          (const char *)&remain_ms, sizeof(remain_ms));
                        cur_rcvtimeo = remain_ms;
                    }
                    int r = ws2->p_recv(sock, resp + total, (int)(sizeof(resp) - 1 - total), 0);
                    if (r <= 0) break;
                    total += (size_t)r;
                    resp[total] = '\0';

                    Aria2RpcRecvStatus st = aria2_rpc_recv_feed(&rstate, resp, total);
                    if (st == ARIA2_RPC_RECV_COMPLETE) {
                        break;
                    }
                    if (st == ARIA2_RPC_RECV_ERROR) {
                        recv_err = true;
                        break;
                    }
                }
                if (!recv_err && total > 0 &&
                    (!rstate.have_cl || total >= rstate.expected_total)) {
                    resp[total] = '\0';
                    ok = aria2_rpc_verify_http_response(resp, total);
                }
            }
        }
        ws2->p_closesocket(sock);
    }
    return ok;
}

static bool send_local_rpc_ex(int port, const char *json_body, size_t body_len, DWORD timeout_ms) {
    Ws2Api ws2;
    if (!ws2_acquire(&ws2)) {
        return false;
    }
    bool ok = send_local_rpc_with_ws2(&ws2, port, json_body, body_len, timeout_ms, NULL);
    ws2_release(&ws2);
    return ok;
}

static bool send_rpc_simple_method(const Ws2Api *ws2, const Aria2Proc *ctx,
                                   const char *method, DWORD timeout_ms, bool *out_sent) {
    if (out_sent) *out_sent = false;
    char body[ARIA2_CONF_SECRET_MAX * 6 + 256];
    size_t body_len = aria2_rpc_build_simple_request(method, ctx->running_rpc_secret, body, sizeof(body));
    if (body_len == (size_t)-1) {
        return false;
    }
    return send_local_rpc_with_ws2(ws2, ctx->running_rpc_port, body, body_len, timeout_ms, out_sent);
}

bool aria2_rpc_update_trackers_cached(int rpc_port, const char *rpc_secret, const char *trackers_csv) {
    if (!trackers_csv) return false;
    if (!rpc_secret) rpc_secret = "";

    size_t secret_len = strlen(rpc_secret);
    if (secret_len > ARIA2_CONF_SECRET_MAX) {
        return false;
    }
    size_t esc_secret_len = aria2_json_escaped_len(rpc_secret);
    size_t esc_trk_len = aria2_json_escaped_len(trackers_csv);
    if (esc_trk_len > SIZE_MAX - 256 - esc_secret_len) {
        return false;
    }

    size_t cap = esc_trk_len + esc_secret_len + 256;
    char *body = (char *)malloc(cap);
    if (!body) return false;

    bool ok = false;
    size_t body_len = aria2_rpc_build_tracker_request(rpc_secret, trackers_csv, body, cap);
    if (body_len != (size_t)-1) {
        ok = send_local_rpc_ex(rpc_port, body, body_len, ARIA2_TRACKER_RPC_TIMEOUT_MS);
    }
    free(body);
    return ok;
}

bool aria2_proc_init(Aria2Proc *ctx) {
    if (!ctx) return false;
    memset(ctx, 0, sizeof(*ctx));
    aria2_retry_init(&ctx->retry);

    resolve_base_paths(ctx);
    if (ctx->base_dir[0] == L'\0') {
        return false;
    }
    reload_conf_cache(ctx);

    HANDLE hjob = CreateJobObjectW(NULL, NULL);
    if (hjob) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        memset(&jeli, 0, sizeof(jeli));
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (SetInformationJobObject(hjob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) {
            ctx->job_handle = hjob;
        } else {
            /* 限额设置失败时绝不保留无 KILL_ON_JOB_CLOSE 的空壳 Job 句柄。 */
            CloseHandle(hjob);
        }
    }
    return true;
}

static bool is_safe_cli_file_path(const WCHAR *path) {
    if (!path || path[0] == L'\0') return false;
    size_t len = wcslen(path);
    return path[len - 1] != L'\\' && wcschr(path, L'"') == NULL;
}

static bool append_cmd_arg(WCHAR *buf, size_t cap, size_t *pos, const WCHAR *fmt, const WCHAR *arg) {
    if (*pos >= cap) return false;
    int n = arg ? _snwprintf(buf + *pos, cap - *pos, fmt, arg)
                : _snwprintf(buf + *pos, cap - *pos, L"%ls", fmt);
    if (n < 0 || (size_t)n >= cap - *pos) {
        return false;
    }
    *pos += (size_t)n;
    return true;
}

/* 为本机明文回环且未配置密钥的实例生成一次性 32 位十六进制随机 RPC token（CAPI）。 */
static void generate_autogen_secret(char out_hex[33]) {
    BYTE raw[16];
    bool ok = false;
    HCRYPTPROV hprov = 0;
    if (CryptAcquireContextW(&hprov, NULL, NULL, PROV_RSA_AES,
                             CRYPT_VERIFYCONTEXT | CRYPT_SILENT)) {
        if (CryptGenRandom(hprov, (DWORD)sizeof(raw), raw)) {
            ok = true;
        }
        CryptReleaseContext(hprov, 0);
    }
    if (!ok) {
        /* 随机 API 不可用时回退 tick/地址/单调计数混合熵，绝不因此拒绝启动。 */
        static volatile uint64_t s_fallback_counter = 0;
        uint64_t state = GetTickCount64() ^ ((uint64_t)(uintptr_t)out_hex * 0x9E3779B97F4A7C15ULL) ^
                         ((uint64_t)(++s_fallback_counter) << 32) ^ (uint64_t)(uintptr_t)&hprov;
        for (int i = 0; i < 16; ++i) {
            state += 0x9E3779B97F4A7C15ULL;
            uint64_t z = state;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
            z ^= (z >> 31);
            raw[i] = (BYTE)((z >> ((i & 3) * 8)) & 0xFFu);
        }
    }
    static const char k_hex_digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) {
        out_hex[i * 2] = k_hex_digits[(raw[i] >> 4) & 0x0F];
        out_hex[i * 2 + 1] = k_hex_digits[raw[i] & 0x0F];
    }
    out_hex[32] = '\0';
}

static bool aria2_proc_start_ex(Aria2Proc *ctx) {
    if (!ctx || ctx->aria2_exe[0] == L'\0') return false;
    if (aria2_proc_is_running(ctx)) {
        /* 旧进程仍在运行则绝不拉起第二个 aria2c 并发写 session。 */
        return true;
    }

    release_process_handle(ctx);

    /* 启动不是高频路径（本地读几 KB <1ms）：一律绕过 mtime+size 捷径强读磁盘，
       确保 running_* 快照与注入的默认 CLI 参数不会反向覆盖新配置。 */
    ctx->conf_missing_streak = 0;
    reload_conf_cache(ctx);
    if (ctx->conf_missing_streak > 0) {
        /* 首次撞见 missing：给编辑器 rename 留 15ms 做一次有界二次复核，仍缺失才认删。 */
        Sleep(15);
        reload_conf_cache(ctx);
    }

    if (!win_file_exists(ctx->aria2_exe)) {
        return false;
    }

    /* 超 512KB 配置文件 aria2c 自己能读但管理器读不全：拒绝按伪造默认快照托管，
       保留 ctx->conf_oversized 供 UI 弹专用提示，绝不注入默认 --enable-rpc 裸跑。 */
    if (ctx->conf_oversized) {
        return false;
    }
    /* 配置文件存在但当前不可读（独占锁/ACL 拒绝等）时一律拒绝启动：
       aria2c 打不开 --conf-path 会静默跳过配置以 enable-rpc=false 裸跑，而管理器若按旧缓存
       快照托管则退出时向错误端口发 RPC 超时强杀丢会话。交由退避重试等锁释放后再拉起。 */
    if (ctx->conf_exists && !ctx->conf_readable) {
        return false;
    }

    const bool has_conf = ctx->conf_exists;

    if (ctx->log_path[0] != L'\0') {
        ensure_parent_dir_exists(ctx->log_path);
        rotate_log_if_needed(ctx->log_path);
    }
    ensure_session_files(ctx);

    char launch_rpc_secret[ARIA2_CONF_SECRET_MAX];
    memcpy(launch_rpc_secret, ctx->rpc_secret, sizeof(launch_rpc_secret));
    launch_rpc_secret[sizeof(launch_rpc_secret) - 1] = '\0';
    bool autogen_secret = false;
    WCHAR cli_rpc_secret[33];
    cli_rpc_secret[0] = L'\0';
    if (ctx->rpc_enabled && !ctx->rpc_secure && !ctx->rpc_allow_origin_all &&
        ctx->rpc_secret[0] == '\0' && !ctx->rpc_secret_overflow) {
        /* aria2 HTTP 层不查 Content-Type，明文回环无密钥 RPC 可被网页 text/plain
           盲 POST 调用；非跨源 Web UI 场景默认注入一次性随机密钥（不写回 conf）。 */
        char hex[33];
        generate_autogen_secret(hex);
        for (int i = 0; i <= 32; ++i) {
            cli_rpc_secret[i] = (WCHAR)(unsigned char)hex[i];
        }
        memcpy(launch_rpc_secret, hex, sizeof(hex));
        autogen_secret = true;
    }

    WCHAR cmdline[MAX_PATH * 5 + 512];
    size_t cmd_pos = 0;
    const size_t cmd_cap = sizeof(cmdline) / sizeof(WCHAR);

    if (!append_cmd_arg(cmdline, cmd_cap, &cmd_pos, L"\"%ls\"", ctx->aria2_exe)) {
        return false;
    }

    if (has_conf) {
        if (!append_cmd_arg(cmdline, cmd_cap, &cmd_pos, L" --conf-path=\"%ls\"", ctx->conf_path)) {
            return false;
        }
        /*
         * 仅当配置可读且用户未显式配置 log= 时才补默认日志路径；
         * 且绝不在用户已配置 log-level= 时用命令行 --log-level=notice 覆盖其级别。
         */
        if (ctx->conf_readable && !ctx->conf_has_log_key && is_safe_cli_file_path(ctx->log_path)) {
            if (!append_cmd_arg(cmdline, cmd_cap, &cmd_pos, L" --log=\"%ls\"", ctx->log_path)) {
                return false;
            }
            if (!ctx->conf_has_log_level &&
                !append_cmd_arg(cmdline, cmd_cap, &cmd_pos, L" --log-level=notice", NULL)) {
                return false;
            }
        }
        /*
         * 若配置文件省略了 save-session 键，自动补齐默认会话闭环，
         * 使退出时 aria2.saveSession / aria2.shutdown 真正能落盘进度；
         * 若用户显式写了 save-session=（空值），则完全尊重不注入。
         */
        if (ctx->conf_readable && !ctx->conf_has_save_session_key && is_safe_cli_file_path(ctx->save_session)) {
            if (!append_cmd_arg(cmdline, cmd_cap, &cmd_pos, L" --save-session=\"%ls\"", ctx->save_session)) {
                return false;
            }
            if (!ctx->conf_has_input_file_key && is_safe_cli_file_path(ctx->input_file) &&
                !append_cmd_arg(cmdline, cmd_cap, &cmd_pos, L" --input-file=\"%ls\"", ctx->input_file)) {
                return false;
            }
        }
    } else {
        if (!append_cmd_arg(cmdline, cmd_cap, &cmd_pos, L" --enable-rpc --rpc-listen-all=false", NULL)) {
            return false;
        }
        if (is_safe_cli_file_path(ctx->log_path) &&
            !append_cmd_arg(cmdline, cmd_cap, &cmd_pos, L" --log=\"%ls\" --log-level=notice", ctx->log_path)) {
            return false;
        }
        if (is_safe_cli_file_path(ctx->save_session) &&
            !append_cmd_arg(cmdline, cmd_cap, &cmd_pos, L" --save-session=\"%ls\"", ctx->save_session)) {
            return false;
        }
        if (is_safe_cli_file_path(ctx->input_file) &&
            !append_cmd_arg(cmdline, cmd_cap, &cmd_pos, L" --input-file=\"%ls\"", ctx->input_file)) {
            return false;
        }
    }
    if (autogen_secret &&
        !append_cmd_arg(cmdline, cmd_cap, &cmd_pos, L" --rpc-secret=%ls", cli_rpc_secret)) {
        return false;
    }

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

    bool job_protected = false;
    if (ctx->job_handle) {
        job_protected = (AssignProcessToJobObject(ctx->job_handle, pi.hProcess) != FALSE);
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
    ctx->running_rpc_secret_overflow = ctx->rpc_secret_overflow;
    ctx->running_rpc_secret_autogen = autogen_secret;
    ctx->running_has_save_session = (ctx->save_session[0] != L'\0');
    ctx->running_job_protected = job_protected;
    ctx->running_rpc_port = ctx->rpc_port;
    memcpy(ctx->running_rpc_secret, launch_rpc_secret, sizeof(ctx->running_rpc_secret));
    ctx->running_rpc_secret[sizeof(ctx->running_rpc_secret) - 1] = '\0';
    wcsncpy(ctx->running_log_path, ctx->log_path, MAX_PATH - 1);
    ctx->running_log_path[MAX_PATH - 1] = L'\0';

    ctx->manual_stopped = false;
    ctx->process_handle = pi.hProcess;
    ctx->last_start_tick = GetTickCount64();
    return true;
}

bool aria2_proc_start(Aria2Proc *ctx) {
    return aria2_proc_start_ex(ctx);
}

static bool aria2_proc_stop(Aria2Proc *ctx, bool is_shutdown) {
    if (!ctx) return true;
    if (!ctx->process_handle) return true;

    const ULONGLONG budget = is_shutdown ? (ULONGLONG)ARIA2_STOP_BUDGET_MS
                                         : (ULONGLONG)ARIA2_MANUAL_STOP_BUDGET_MS;
    const ULONGLONG deadline = GetTickCount64() + budget;
    bool exited = (WaitForSingleObject(ctx->process_handle, 0) == WAIT_OBJECT_0);
    if (!exited) {
        if (ctx->running_rpc_enabled && !ctx->running_rpc_secure && !ctx->running_rpc_secret_overflow) {
            /*
             * 所有阶段共享同一单调 deadline。上游 saveSession 在 aria2 单线程循环内
             * 同步写 __temp 再原子 rename（真正可靠落盘手段）；shutdown/forceShutdown
             * 都只是排一个 3 秒 TimedHaltCommand，故不空等 3s、也不再发 forceShutdown。
            */
            Ws2Api ws2;
            if (ws2_acquire(&ws2)) {
                ULONGLONG now = GetTickCount64();
                DWORD remain = (now < deadline) ? (DWORD)(deadline - now) : 0;
                if (ctx->running_has_save_session && remain > 0) {
                    DWORD save_timeout = remain < ARIA2_SAVE_SESSION_TIMEOUT_MS
                                             ? remain : ARIA2_SAVE_SESSION_TIMEOUT_MS;
                    (void)send_rpc_simple_method(&ws2, ctx, "aria2.saveSession",
                                                 save_timeout, NULL);
                }
                exited = (WaitForSingleObject(ctx->process_handle, 0) == WAIT_OBJECT_0);
                now = GetTickCount64();
                remain = (now < deadline) ? (DWORD)(deadline - now) : 0;
                if (!exited && remain > 0) {
                    DWORD shut_timeout = remain < ARIA2_SHUTDOWN_RPC_TIMEOUT_MS
                                             ? remain : ARIA2_SHUTDOWN_RPC_TIMEOUT_MS;
                    (void)send_rpc_simple_method(&ws2, ctx, "aria2.shutdown",
                                                 shut_timeout, NULL);
                    now = GetTickCount64();
                    remain = (now < deadline) ? (DWORD)(deadline - now) : 0;
                    DWORD post_wait = remain < ARIA2_SHUTDOWN_POST_WAIT_MS
                                          ? remain : ARIA2_SHUTDOWN_POST_WAIT_MS;
                    if (post_wait > 0) {
                        exited = (WaitForSingleObject(ctx->process_handle, post_wait) == WAIT_OBJECT_0);
                    }
                }
                ws2_release(&ws2);
            }
        }
        if (!exited) {
            exited = (WaitForSingleObject(ctx->process_handle, 0) == WAIT_OBJECT_0);
        }
        if (!exited) {
            (void)TerminateProcess(ctx->process_handle, 0);
            ULONGLONG now = GetTickCount64();
            DWORD remain = (now < deadline) ? (DWORD)(deadline - now) : 0;
            DWORD wait_ms = remain < ARIA2_TERM_WAIT_MS ? remain : ARIA2_TERM_WAIT_MS;
            /* 手动停止超时未死也保留 process_handle 交由主循环异步收割（manual_stopped 已防拉起）。 */
            exited = (WaitForSingleObject(ctx->process_handle, wait_ms) == WAIT_OBJECT_0);
        }
    }

    if (exited || is_shutdown) {
        CloseHandle(ctx->process_handle);
        ctx->process_handle = NULL;
    }
    return exited;
}

/* True when aria2.conf content changed after the running process was launched. */
bool aria2_proc_conf_stale(const Aria2Proc *ctx) {
    if (!ctx || !aria2_proc_is_running(ctx)) return false;
    return ctx->conf_generation != ctx->launch_conf_generation;
}

void aria2_proc_mark_conf_applied(Aria2Proc *ctx) {
    if (!ctx) return;
    ctx->launch_conf_generation = ctx->conf_generation;
}

bool aria2_proc_restart(Aria2Proc *ctx) {
    if (!ctx) return false;
    if (!aria2_proc_stop(ctx, false)) {
        /* 旧进程尚未确认消亡时绝不拉起第二个 aria2c，防止并发写 session/抢端口。 */
        /* 与「已取消重启」提示一致：旧进程稍后退出也不自动拉起。 */
        ctx->manual_stopped = true;
        return false;
    }
    ctx->manual_stopped = false;
    aria2_retry_reset(&ctx->retry);
    return aria2_proc_start_ex(ctx);
}

bool aria2_proc_stop_manual(Aria2Proc *ctx) {
    if (!ctx) return false;
    ctx->manual_stopped = true;
    bool stopped = aria2_proc_stop(ctx, false);
    aria2_retry_reset(&ctx->retry);
    return stopped;
}

bool aria2_proc_is_manual_stopped(const Aria2Proc *ctx) {
    return ctx && ctx->manual_stopped;
}

bool aria2_proc_retry_gave_up(const Aria2Proc *ctx) {
    return ctx && aria2_retry_gave_up(&ctx->retry);
}

DWORD aria2_proc_on_exited(Aria2Proc *ctx, bool *out_gave_up) {
    if (out_gave_up) *out_gave_up = false;
    if (!ctx) return 0;

    if (!ctx->process_handle || WaitForSingleObject(ctx->process_handle, 0) == WAIT_TIMEOUT) {
        return 0;
    }

    release_process_handle(ctx);

    if (ctx->manual_stopped) {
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

HANDLE aria2_proc_wait_handle(const Aria2Proc *ctx) {
    return ctx ? ctx->process_handle : NULL;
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
        wcsncpy(out_dir, ctx->base_dir, out_cap - 1);
    }
    out_dir[out_cap - 1] = L'\0';
}

const WCHAR *aria2_proc_active_log_path(const Aria2Proc *ctx) {
    if (!ctx) return L"";
    if (aria2_proc_is_running(ctx)) {
        return ctx->running_log_path;
    }
    return ctx->log_path;
}

void aria2_proc_cleanup(Aria2Proc *ctx) {
    if (!ctx) return;
    (void)aria2_proc_stop(ctx, true);
    if (ctx->job_handle) {
        CloseHandle(ctx->job_handle);
        ctx->job_handle = NULL;
    }
}
