#include "conf_text.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static bool ascii_is_alpha(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool ascii_is_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

static unsigned char ascii_to_lower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

/* Initial de-duplication capacity; the set doubles as the load factor rises. */
#define TRACKER_HASH_SLOTS      1024U

/* 长度受限的 UTF-8 BOM (EF BB BF) 检测，供 Tracker 清洗与日志查看器共用。 */
bool aria2_has_utf8_bom(const char *s, size_t len) {
    return s && len >= 3 &&
           (unsigned char)s[0] == 0xEF &&
           (unsigned char)s[1] == 0xBB &&
           (unsigned char)s[2] == 0xBF;
}

uint64_t aria2_fnv1a_64(const char *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    if (!data) return h;
    for (size_t i = 0; i < len; ++i) {
        h ^= (unsigned char)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/*
 * 与 aria2 上游 OptionHandlerImpl.cc 的 BooleanOptionHandler::parseArg 一致：
 *   - 仅接受精确小写 "true" / "false"；
 *   - 对于 OPT_ARG 选项（enable-rpc / rpc-secure / rpc-allow-origin-all），空值按 true 处理；
 *   - 其余值（如 "TRUE"、"1"、"0"、"yes"）在 aria2 启动时会直接抛异常终止，返回 false 交由调用方标记非法配置。
 */
static bool parse_conf_bool_strict(const char *val, bool opt_arg_empty_true, bool *out_val) {
    if (!val || !out_val) return false;
    if (val[0] == '\0') {
        if (opt_arg_empty_true) {
            *out_val = true;
            return true;
        }
        return false;
    }
    if (strcmp(val, "true") == 0) {
        *out_val = true;
        return true;
    }
    if (strcmp(val, "false") == 0) {
        *out_val = false;
        return true;
    }
    return false;
}

/* Copy only when it fits, NUL included. Returns false on a would-be truncation. */
static bool copy_field(char *dst, size_t cap, const char *src) {
    size_t len = strlen(src);
    if (len + 1 > cap) {
        dst[0] = '\0';
        return false;
    }
    memcpy(dst, src, len + 1);
    return true;
}

/*
 * Internal line splitter matching aria2's OptionParser.cc (util::divide with
 * DEFAULT_STRIP_CHARSET = "\r\n\t ", no quote stripping):
 *   1  - valid key=value copied into out_key / out_val
 *        (or bare non-empty key without '=' -> value is "", matching util::divide)
 *   0  - blank, comment, empty stripped key, or key exceeds key_cap
 *  -1  - valid key copied into out_key, but value exceeds val_cap
 */
static bool is_conf_strip_char(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int split_line_n_status(const char *line, size_t line_len,
                               char *out_key, size_t key_cap,
                               char *out_val, size_t val_cap) {
    if (!line || !out_key || !out_val || key_cap == 0 || val_cap == 0) return 0;

    const char *end = line + line_len;

    while (line < end && is_conf_strip_char(*line)) line++;
    if (line >= end || *line == '#') return 0;

    const char *eq = (const char *)memchr(line, '=', (size_t)(end - line));
    const char *key_end = eq ? eq : end;
    while (key_end > line && is_conf_strip_char(key_end[-1])) {
        key_end--;
    }

    size_t key_len = (size_t)(key_end - line);
    // cppcheck-suppress knownConditionTrueFalse
    if (key_len == 0 || key_len + 1 > key_cap) return 0;

    memcpy(out_key, line, key_len);
    out_key[key_len] = '\0';

    if (!eq) {
        /* 上游 util::divide 无 '=' 时返回 stripped 非空键名与空值 ""：
           裸布尔键（OPT_ARG）按空值置 true，裸 rpc-port/rpc-secret 因空值非法而拒绝。 */
        out_val[0] = '\0';
        return 1;
    }

    const char *val = eq + 1;
    while (val < end && is_conf_strip_char(*val)) val++;

    const char *val_end = end;
    while (val_end > val && is_conf_strip_char(val_end[-1])) {
        val_end--;
    }

    size_t val_len = (size_t)(val_end - val);
    if (val_len + 1 > val_cap) return -1;

    memcpy(out_val, val, val_len);
    out_val[val_len] = '\0';
    return 1;
}

void aria2_conf_parse_settings(const char *text, size_t len, bool conf_exists,
                               Aria2ConfSettings *out) {
    if (!out) return;

    memset(out, 0, sizeof(*out));
    out->rpc_enabled = !conf_exists;   /* --enable-rpc is only implied without a conf */
    out->rpc_port = ARIA2_CONF_DEFAULT_RPC_PORT;
    if (!text) return;

    /*
     * The scan is bounded by `len`, but also stops at the first NUL: a read may
     * return more bytes than the text it contains (embedded NULs, a sparse tail),
     * and nothing past one is configuration.
     */
    const char *end = (const char *)memchr(text, '\0', len);
    if (!end) end = text + len;

    /* 上游 option_processing.cc 以 "rb" 读取且不做 BOM 剥离：文件首 BOM 会成为首行
       键名前缀使其匹配不到已知键而被忽略（而非按剥除 BOM 后的键生效）。 */
    const char *p = text;

    char key[64];
    char val[ARIA2_CONF_PATH_MAX];

    while (p < end) {
        /* 与上游 std::getline(is, line) 一致只按 '\n' 切行：
           CRLF 行尾紧邻的 '\r' 由 split_line_n_status 的 strip 字符集剥除；
           行内裸 '\r' 保留在值中参与解析（如 CR-only 粘连导致布尔值非法）。 */
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        const char *br = nl ? nl : end;
        size_t line_len = (size_t)(br - p);
        const char *next = nl ? (nl + 1) : end;

        if (line_len >= ARIA2_CONF_LINE_MAX_BYTES) {
            p = next;
            continue;
        }

        int split_rc = split_line_n_status(p, line_len, key, sizeof(key), val, sizeof(val));
        if (split_rc == 1) {
            if (strcmp(key, "enable-rpc") == 0) {
                bool parsed = false;
                if (parse_conf_bool_strict(val, true, &parsed)) {
                    out->rpc_enabled = parsed;
                } else {
                    out->has_invalid_option = true;
                }
            } else if (strcmp(key, "rpc-secure") == 0) {
                bool parsed = false;
                if (parse_conf_bool_strict(val, true, &parsed)) {
                    out->rpc_secure = parsed;
                } else {
                    out->has_invalid_option = true;
                }
            } else if (strcmp(key, "rpc-allow-origin-all") == 0) {
                bool parsed = false;
                if (parse_conf_bool_strict(val, true, &parsed)) {
                    out->rpc_allow_origin_all = parsed;
                } else {
                    out->has_invalid_option = true;
                }
            } else if (strcmp(key, "rpc-listen-port") == 0) {
                /* NumberOptionHandler(..., 1024, 65535)：strtol 支持前导 '+'（对齐上游 parseLong），
                   数字后允许任意 isspace（空格、\t、\n、\r、\v、\f）直到结尾。 */
                char *num_end = NULL;
                errno = 0;
                long port = strtol(val, &num_end, 10);
                if (num_end) {
                    while (*num_end == ' ' || *num_end == '\t' || *num_end == '\r' ||
                           *num_end == '\n' || *num_end == '\v' || *num_end == '\f') {
                        num_end++;
                    }
                }
                if (errno != ERANGE && num_end && num_end != val && *num_end == '\0' &&
                    port >= 1024L && port <= 65535L) {
                    out->rpc_port = (int)port;
                } else {
                    out->has_invalid_option = true;
                }
            } else if (strcmp(key, "rpc-secret") == 0) {
                if (val[0] == '\0') {
                    /* setAllowEmpty(false)：上游遇到空 rpc-secret 立即抛异常退出，
                       即使后续行有好密钥也救不回来，因此 has_invalid_option 粘性保持 true。 */
                    out->has_invalid_option = true;
                    out->rpc_secret[0] = '\0';
                    out->rpc_secret_overflow = false;
                } else {
                    out->rpc_secret_overflow = !copy_field(out->rpc_secret, sizeof(out->rpc_secret), val);
                }
            } else if (strcmp(key, "log") == 0) {
                out->has_log_key = true;
                if (val[0] != '\0' && strcmp(val, "-") != 0) {
                    out->has_log = copy_field(out->log_path, sizeof(out->log_path), val);
                } else {
                    out->has_log = false;
                    out->log_path[0] = '\0';
                }
            } else if (strcmp(key, "log-level") == 0) {
                out->has_log_level = (val[0] != '\0');
            } else if (strcmp(key, "dir") == 0) {
                if (val[0] != '\0') {
                    copy_field(out->download_dir, sizeof(out->download_dir), val);
                } else {
                    out->download_dir[0] = '\0';
                }
            } else if (strcmp(key, "input-file") == 0) {
                out->has_input_file_key = true;
                if (val[0] != '\0') {
                    copy_field(out->input_file, sizeof(out->input_file), val);
                } else {
                    out->input_file[0] = '\0';
                }
            } else if (strcmp(key, "save-session") == 0) {
                out->has_save_session_key = true;
                if (val[0] != '\0') {
                    copy_field(out->save_session, sizeof(out->save_session), val);
                } else {
                    out->save_session[0] = '\0';
                }
            }
        } else if (split_rc < 0) {
            /* An oversized later occurrence still overrides and drops an earlier
               value, matching the shorter-overflow behaviour of copy_field(). */
            if (strcmp(key, "enable-rpc") == 0 || strcmp(key, "rpc-secure") == 0 ||
                strcmp(key, "rpc-allow-origin-all") == 0 || strcmp(key, "rpc-listen-port") == 0) {
                out->has_invalid_option = true;
            } else if (strcmp(key, "rpc-secret") == 0) {
                out->rpc_secret[0] = '\0';
                out->rpc_secret_overflow = true;
            } else if (strcmp(key, "log") == 0) {
                out->has_log_key = true;
                out->has_log = false;
                out->log_path[0] = '\0';
            } else if (strcmp(key, "log-level") == 0) {
                out->has_log_level = false;
            } else if (strcmp(key, "dir") == 0) {
                out->download_dir[0] = '\0';
            } else if (strcmp(key, "input-file") == 0) {
                out->has_input_file_key = true;
                out->input_file[0] = '\0';
            } else if (strcmp(key, "save-session") == 0) {
                out->has_save_session_key = true;
                out->save_session[0] = '\0';
            }
        }

        p = next;
    }
}

void aria2_normalize_win_path(char *path) {
    if (!path || !*path) return;

    size_t len = strlen(path);

    for (size_t i = 0; i < len; ++i) {
        if (path[i] == '/') {
            path[i] = '\\';
        }
    }

    /* Strip one or more leading backslashes before a drive letter (e.g. \C:\ or \\C:\ -> C:\) */
    size_t lead = 0;
    while (lead < len && path[lead] == '\\') {
        lead++;
    }
    if (lead > 0 && lead + 1 < len && ascii_is_alpha((unsigned char)path[lead]) && path[lead + 1] == ':') {
        memmove(path, path + lead, len - lead + 1);
        len -= lead;
    }

    bool is_unc = (len >= 2 && path[0] == '\\' && path[1] == '\\');
    size_t read_idx = is_unc ? 2 : 0;
    size_t write_idx = read_idx;
    bool prev_slash = is_unc;

    for (; read_idx < len; ++read_idx) {
        char c = path[read_idx];
        if (c == '\\') {
            if (!prev_slash) {
                path[write_idx++] = c;
                prev_slash = true;
            }
        } else {
            path[write_idx++] = c;
            prev_slash = false;
        }
    }
    path[write_idx] = '\0';

    while (write_idx > 1 && path[write_idx - 1] == '\\') {
        if (write_idx == 3 && ascii_is_alpha((unsigned char)path[0]) && path[1] == ':') {
            break;
        }
        /* 裸 UNC "\\" 保留双反斜杠根前缀；UNC 服务器根 "\\NAS\" 保留尾斜杠，
           而共享级路径（如 "\\NAS\Share\"）仍去除尾斜杠。 */
        if (is_unc && write_idx == 2) {
            break;
        }
        if (is_unc && write_idx > 3 && memchr(path + 2, '\\', write_idx - 3) == NULL) {
            break;
        }
        /* 扩展/设备命名空间盘符根目录 "\\?\C:\"、"\\.\C:\" 必须保留尾斜杠，
           否则退化为卷设备路径而非驱动器根目录。 */
        if (is_unc && write_idx == 7 &&
            (path[2] == '?' || path[2] == '.') && path[3] == '\\' &&
            ascii_is_alpha((unsigned char)path[4]) && path[5] == ':') {
            break;
        }
        path[--write_idx] = '\0';
    }
}

static bool is_bt_tracker_scheme(const char *s, size_t len) {
    static const char *const kSchemes[] = { "http", "https", "udp", "ws", "wss" };
    for (size_t i = 0; i < sizeof(kSchemes) / sizeof(kSchemes[0]); ++i) {
        const char *ref = kSchemes[i];
        size_t rlen = strlen(ref);
        if (len != rlen) continue;
        bool match = true;
        for (size_t k = 0; k < rlen; ++k) {
            if (ascii_to_lower((unsigned char)s[k]) != (unsigned char)ref[k]) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

/*
 * 严格校验单条 BT Tracker URI：
 *   1. 仅放行 Aria2 实际支持的 5 种 Tracker 协议（http/https/udp/ws/wss）；
 *   2. 拒绝控制字符及 HTML/脚本常见非法字符（" ' < > \ `），防止镜像返回
 *      HTTP 200 的 CDN 质询页或门户劫持 HTML 时把网页碎片误判为合法 Tracker；
 *   3. 要求 "://" 后紧跟非分隔符主机字符。
 */
static bool is_valid_tracker_token(const char *tok, size_t tok_len) {
    size_t sep = 0;
    for (size_t k = 0; k < tok_len; ++k) {
        unsigned char c = (unsigned char)tok[k];
        if (c < 0x21 || c == 0x7F ||
            c == '"' || c == '\'' || c == '<' || c == '>' || c == '\\' || c == '`') {
            return false;
        }
        if (sep == 0 && k + 2 < tok_len && tok[k] == ':' && tok[k + 1] == '/' && tok[k + 2] == '/') {
            sep = k;
        }
    }
    if (sep == 0 || sep + 3 >= tok_len || !is_bt_tracker_scheme(tok, sep)) {
        return false;
    }
    unsigned char host0 = (unsigned char)tok[sep + 3];
    if (host0 == '/' || host0 == ':' || host0 == '?' || host0 == '#') {
        return false;
    }
    return true;
}

static bool tracker_already_present_linear(const char *out_buf, size_t out_len, const char *tok, size_t tok_len) {
    size_t pos = 0;
    while (pos < out_len) {
        const char *comma = (const char *)memchr(out_buf + pos, ',', out_len - pos);
        size_t seg_len = comma ? (size_t)(comma - (out_buf + pos)) : (out_len - pos);
        if (seg_len == tok_len && memcmp(out_buf + pos, tok, tok_len) == 0) {
            return true;
        }
        if (!comma) break;
        pos = (size_t)(comma - out_buf) + 1;
    }
    return false;
}

typedef struct TrackerSlot {
    uint32_t off;
    uint32_t len;
} TrackerSlot;

typedef struct TrackerTable {
    TrackerSlot *slots;
    size_t       nslots;   /* always a power of two */
    size_t       used;
} TrackerTable;

static bool tracker_table_init(TrackerTable *tbl) {
    tbl->nslots = TRACKER_HASH_SLOTS;
    tbl->used = 0;
    tbl->slots = (TrackerSlot *)calloc(tbl->nslots, sizeof(TrackerSlot));
    return tbl->slots != NULL;
}

static void tracker_table_free(TrackerTable *tbl) {
    free(tbl->slots);
    tbl->slots = NULL;
    tbl->nslots = 0;
    tbl->used = 0;
}

/* Slot index for `tok`, or the first free slot when it is absent. */
static size_t tracker_table_probe(const TrackerTable *tbl, const char *out_buf,
                                  const char *tok, size_t tok_len, bool *found) {
    const size_t mask = tbl->nslots - 1;
    size_t s = (size_t)aria2_fnv1a_64(tok, tok_len) & mask;
    for (;;) {
        if (tbl->slots[s].len == 0) {
            *found = false;
            return s;
        }
        if (tbl->slots[s].len == tok_len &&
            memcmp(out_buf + tbl->slots[s].off, tok, tok_len) == 0) {
            *found = true;
            return s;
        }
        s = (s + 1) & mask;
    }
}

static bool tracker_table_grow(TrackerTable *tbl, const char *out_buf) {
    if (tbl->nslots > SIZE_MAX / 2 / sizeof(TrackerSlot)) return false;
    size_t new_n = tbl->nslots * 2;
    TrackerSlot *fresh = (TrackerSlot *)calloc(new_n, sizeof(TrackerSlot));
    if (!fresh) return false;

    const size_t mask = new_n - 1;
    for (size_t i = 0; i < tbl->nslots; ++i) {
        if (tbl->slots[i].len == 0) continue;
        size_t s = (size_t)aria2_fnv1a_64(out_buf + tbl->slots[i].off, tbl->slots[i].len) & mask;
        while (fresh[s].len != 0) {
            s = (s + 1) & mask;
        }
        fresh[s] = tbl->slots[i];
    }

    free(tbl->slots);
    tbl->slots = fresh;
    tbl->nslots = new_n;
    return true;
}

size_t aria2_sanitize_trackers(const char *raw, size_t raw_len, char *out_buf, size_t out_cap) {
    if (!raw || !out_buf || out_cap == 0) return 0;

    TrackerTable tbl;
    bool have_table = tracker_table_init(&tbl);

    size_t out_len = 0;
    size_t count = 0;
    size_t i = 0;
    while (i + 3 <= raw_len && aria2_has_utf8_bom(raw + i, raw_len - i)) {
        i += 3;
    }
    bool at_line_start = true;

    while (i < raw_len) {
        while (i < raw_len) {
            unsigned char c = (unsigned char)raw[i];
            if (c == '\r' || c == '\n') {
                at_line_start = true;
                i++;
            } else if (c == ',' || ascii_is_space(c)) {
                i++;
            } else if (at_line_start && c == '#') {
                while (i < raw_len && raw[i] != '\n' && raw[i] != '\r') i++;
            } else {
                break;
            }
        }
        if (i >= raw_len) break;

        at_line_start = false;
        size_t start = i;
        while (i < raw_len && raw[i] != ',' && !ascii_is_space((unsigned char)raw[i])) {
            i++;
        }
        size_t tok_len = i - start;
        const char *tok = raw + start;

        if (!is_valid_tracker_token(tok, tok_len)) {
            continue;
        }

        bool dup = false;
        size_t slot = 0;
        if (have_table) {
            slot = tracker_table_probe(&tbl, out_buf, tok, tok_len, &dup);
        } else {
            dup = tracker_already_present_linear(out_buf, out_len, tok, tok_len);
        }
        if (dup) continue;

        size_t need = tok_len + (count > 0 ? 1 : 0);
        if (need >= out_cap - out_len) {
            break;
        }
        if (count > 0) {
            out_buf[out_len++] = ',';
        }
        size_t tok_off = out_len;
        /* Use memmove so out_buf == raw (in-place sanitization) is strictly UB-free:
           each kept token starts at or after out_len, so unread bytes are never clobbered. */
        memmove(out_buf + out_len, tok, tok_len);
        out_len += tok_len;
        count++;

        if (have_table) {
            if (tok_off > UINT32_MAX || tok_len > UINT32_MAX) {
                tracker_table_free(&tbl);
                have_table = false;
            } else {
                tbl.slots[slot].off = (uint32_t)tok_off;
                tbl.slots[slot].len = (uint32_t)tok_len;
                tbl.used++;
                if (tbl.used >= (tbl.nslots / 4) * 3) {
                    if (!tracker_table_grow(&tbl, out_buf)) {
                        tracker_table_free(&tbl);
                        have_table = false;
                    }
                }
            }
        }
    }

    if (have_table) {
        tracker_table_free(&tbl);
    }
    out_buf[out_len] = '\0';
    return count;
}

static bool line_matches_key(const char *line, size_t line_len, const char *key, size_t key_len) {
    /* 与解析器 / util::divide 共用同一键名 strip 字符集 "\r\n\t "，首 '=' 切键名（无 '=' 用整行）；
       避免 'bt-tracker\r=...' 或 '\rbt-tracker=...' 漏判导致旧键残留覆盖新值。 */
    size_t start = 0;
    while (start < line_len && is_conf_strip_char(line[start])) start++;
    if (start >= line_len || line[start] == '#') return false;

    size_t key_end = line_len;
    for (size_t i = start; i < line_len; ++i) {
        if (line[i] == '=') {
            key_end = i;
            break;
        }
    }
    while (key_end > start && is_conf_strip_char(line[key_end - 1])) key_end--;

    if (key_end - start != key_len) return false;
    return memcmp(line + start, key, key_len) == 0;
}

static bool append_bytes(char *dst, size_t *pos, size_t cap, const char *src, size_t len) {
    if (len >= cap - *pos) return false;
    memcpy(dst + *pos, src, len);
    *pos += len;
    dst[*pos] = '\0';
    return true;
}

size_t aria2_update_conf_key_in_memory(const char *conf_text, const char *key,
                                       const char *new_value, char *out_buf, size_t out_cap) {
    if (!key || !*key || !new_value || !out_buf || out_cap == 0) return (size_t)-1;
    if (strpbrk(key, "\r\n=") != NULL || strpbrk(new_value, "\r\n") != NULL) {
        return (size_t)-1;
    }
    if (!conf_text) conf_text = "";

    size_t key_len = strlen(key);
    size_t val_len = strlen(new_value);
    size_t out_pos = 0;
    out_buf[0] = '\0';

    /* 检测原文件首处换行风格（CRLF / LF），绝不选择单独 CR；无 '\n' 时默认 CRLF。 */
    const char *eol = "\r\n";
    size_t eol_len = 2;
    for (const char *q = conf_text; *q; ++q) {
        if (*q == '\n') {
            if (q > conf_text && q[-1] == '\r') {
                eol = "\r\n";
                eol_len = 2;
            } else {
                eol = "\n";
                eol_len = 1;
            }
            break;
        }
    }

    const char *p = conf_text;
    /* 循环跳过开头连续全部 UTF-8 BOM 以便首行键正常匹配合并，但不向输出写 BOM
       （即使输入双 BOM，落盘也规范化为无 BOM UTF-8）。 */
    /* 短路求值确保在 0/1/2 字节短串上不会越过 '\0' 越界读取。 */
    while ((unsigned char)p[0] == 0xEF &&
           (unsigned char)p[1] == 0xBB &&
           (unsigned char)p[2] == 0xBF) {
        p += 3;
    }

    bool replaced = false;
    while (*p) {
        const char *q = p;
        while (*q && *q != '\n') q++;
        const char *next = (*q == '\n') ? (q + 1) : q;
        size_t raw_body_len = (size_t)(q - p);
        size_t body_len = raw_body_len;
        const char *line_eol = eol;
        size_t line_eol_len = eol_len;
        if (*q == '\n') {
            if (body_len > 0 && p[body_len - 1] == '\r') {
                /* CRLF：行体不含末尾 CR，写出的行尾恰好一个 \r\n（不产生 \r\r\n）。 */
                body_len--;
                line_eol = "\r\n";
                line_eol_len = 2;
            } else {
                line_eol = "\n";
                line_eol_len = 1;
            }
        } else if (body_len > 0 && p[body_len - 1] == '\r') {
            /* EOF 行无 '\n' 但末尾残留裸 '\r'：剥除该残留 CR，统一以合法 EOL 收尾。 */
            body_len--;
        }

        if (line_matches_key(p, body_len, key, key_len)) {
            if (!replaced) {
                if (!append_bytes(out_buf, &out_pos, out_cap, key, key_len)) return (size_t)-1;
                if (!append_bytes(out_buf, &out_pos, out_cap, "=", 1)) return (size_t)-1;
                if (!append_bytes(out_buf, &out_pos, out_cap, new_value, val_len)) return (size_t)-1;
                if (!append_bytes(out_buf, &out_pos, out_cap, line_eol, line_eol_len)) return (size_t)-1;
                replaced = true;
            }
        } else {
            /* 非目标行：行内裸 '\r' 作为行内字节原样保留，行尾统一为合法 CRLF/LF。 */
            if (!append_bytes(out_buf, &out_pos, out_cap, p, body_len)) return (size_t)-1;
            if (!append_bytes(out_buf, &out_pos, out_cap, line_eol, line_eol_len)) return (size_t)-1;
        }

        p = next;
    }

    if (!replaced) {
        if (!append_bytes(out_buf, &out_pos, out_cap, key, key_len)) return (size_t)-1;
        if (!append_bytes(out_buf, &out_pos, out_cap, "=", 1)) return (size_t)-1;
        if (!append_bytes(out_buf, &out_pos, out_cap, new_value, val_len)) return (size_t)-1;
        if (!append_bytes(out_buf, &out_pos, out_cap, eol, eol_len)) return (size_t)-1;
    }

    return out_pos;
}

static char json_short_escape(unsigned char c) {
    switch (c) {
    case '"':  return '"';
    case '\\': return '\\';
    case '\b': return 'b';
    case '\f': return 'f';
    case '\n': return 'n';
    case '\r': return 'r';
    case '\t': return 't';
    default:   return '\0';
    }
}

size_t aria2_json_escaped_len(const char *src) {
    if (!src) return 0;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; ++p) {
        unsigned char c = *p;
        if (json_short_escape(c) != '\0') {
            n += 2;
        } else if (c < 0x20 || c == 0x7F) {
            n += 6; /* \u00XX */
        } else {
            n += 1;
        }
    }
    return n;
}

size_t aria2_json_escape(const char *src, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0) return (size_t)-1;

    static const char kHex[] = "0123456789abcdef";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; ++p) {
        unsigned char c = *p;
        char sh = json_short_escape(c);
        if (sh != '\0') {
            if (o + 2 >= dst_cap) {
                dst[o] = '\0';
                return (size_t)-1;
            }
            dst[o++] = '\\';
            dst[o++] = sh;
        } else if (c < 0x20 || c == 0x7F) {
            if (o + 6 >= dst_cap) {
                dst[o] = '\0';
                return (size_t)-1;
            }
            dst[o++] = '\\';
            dst[o++] = 'u';
            dst[o++] = '0';
            dst[o++] = '0';
            dst[o++] = kHex[(c >> 4) & 0x0F];
            dst[o++] = kHex[c & 0x0F];
        } else {
            if (o + 1 >= dst_cap) {
                dst[o] = '\0';
                return (size_t)-1;
            }
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
    return o;
}
