#include "conf_text.h"

#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Initial de-duplication capacity; the set doubles as the load factor rises. */
#define TRACKER_HASH_SLOTS      1024U

/* 长度受限的 UTF-8 BOM (EF BB BF) 检测，供配置解析与日志查看器共用。 */
bool aria2_has_utf8_bom(const char *s, size_t len) {
    return s && len >= 3 &&
           (unsigned char)s[0] == 0xEF &&
           (unsigned char)s[1] == 0xBB &&
           (unsigned char)s[2] == 0xBF;
}

/* Case-insensitive key compare lives in aria2_conf_key_equals() below; the
   boolean parser reuses it instead of keeping a second copy of the same loop. */
static bool parse_conf_bool(const char *val, bool default_val) {
    if (!val || !*val) return default_val;
    if (aria2_conf_key_equals(val, "true") || strcmp(val, "1") == 0) return true;
    if (aria2_conf_key_equals(val, "false") || strcmp(val, "0") == 0) return false;
    return default_val;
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
 * Internal line splitter returning:
 *   1  - valid key=value copied into out_key / out_val
 *   0  - blank, comment, malformed, or key exceeds key_cap
 *  -1  - valid key copied into out_key, but value exceeds val_cap
 */
static int split_line_n_status(const char *line, size_t line_len,
                               char *out_key, size_t key_cap,
                               char *out_val, size_t val_cap) {
    if (!line || !out_key || !out_val || key_cap == 0 || val_cap == 0) return 0;

    const char *end = line + line_len;
    if (aria2_has_utf8_bom(line, line_len)) line += 3;

    while (line < end && (*line == ' ' || *line == '\t')) line++;
    if (line >= end || *line == '#') return 0;

    const char *eq = (const char *)memchr(line, '=', (size_t)(end - line));
    if (!eq) return 0;

    const char *key_end = eq;
    while (key_end > line && (key_end[-1] == ' ' || key_end[-1] == '\t')) key_end--;

    size_t key_len = (size_t)(key_end - line);
    /* cppcheck claims this is always true; it is not - "=value" reaches here
       with key_end == line, and that must be rejected. Pinned by the edge-case
       test in tests/test_conf_text.c. */
    // cppcheck-suppress knownConditionTrueFalse
    if (key_len == 0 || key_len + 1 > key_cap) return 0;

    memcpy(out_key, line, key_len);
    out_key[key_len] = '\0';

    const char *val = eq + 1;
    while (val < end && (*val == ' ' || *val == '\t')) val++;

    const char *val_end = end;
    while (val_end > val && (val_end[-1] == '\r' || val_end[-1] == '\n' ||
                             val_end[-1] == ' ' || val_end[-1] == '\t')) {
        val_end--;
    }

    /* Same false positive: a bare `dir="` (one quote character) must keep its
       quote, which is exactly what the >= 2 test decides. */
    // cppcheck-suppress knownConditionTrueFalse
    if (val_end - val >= 2 && val[0] == '"' && val_end[-1] == '"') {
        val++;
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
     * and nothing past one is configuration. This is what the previous
     * strchr-based parser did implicitly.
     */
    const char *end = (const char *)memchr(text, '\0', len);
    if (!end) end = text + len;

    const char *p = text;
    if (aria2_has_utf8_bom(text, (size_t)(end - text))) p += 3;

    char key[64];
    char val[ARIA2_CONF_PATH_MAX];

    /*
     * The input is read-only: every field is copied out of the caller's buffer,
     * never rewritten in it. A line is processed through its length alone, so
     * the scan works on any slice of a larger read and needs no NUL terminator.
     */
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);

        if (line_len >= ARIA2_CONF_LINE_MAX_BYTES) {
            /* Longer than any line worth parsing: skip it whole instead of
               handing the splitter a truncated key/value pair. */
            if (!nl) break;
            p = nl + 1;
            continue;
        }

        int split_rc = split_line_n_status(p, line_len, key, sizeof(key), val, sizeof(val));
        if (split_rc == 1) {
            if (aria2_conf_key_equals(key, "enable-rpc")) {
                out->rpc_enabled = parse_conf_bool(val, out->rpc_enabled);
            } else if (aria2_conf_key_equals(key, "rpc-secure")) {
                out->rpc_secure = parse_conf_bool(val, out->rpc_secure);
            } else if (aria2_conf_key_equals(key, "rpc-listen-port")) {
                if (val[0] >= '0' && val[0] <= '9') {
                    char *num_end = NULL;
                    long port = strtol(val, &num_end, 10);
                    if (num_end && *num_end == '\0' && port > 0 && port <= 65535) {
                        out->rpc_port = (int)port;
                    }
                }
            } else if (aria2_conf_key_equals(key, "rpc-secret")) {
                /*
                 * A secret that does not fit is worse than none: every RPC call
                 * would authenticate with a truncated token and fail. Drop it
                 * instead of silently sending a half-copied token.
                 */
                copy_field(out->rpc_secret, sizeof(out->rpc_secret), val);
            } else if (aria2_conf_key_equals(key, "log")) {
                if (val[0] != '\0' && strcmp(val, "-") != 0) {
                    out->has_log = copy_field(out->log_path, sizeof(out->log_path), val);
                } else {
                    out->has_log = false;
                    out->log_path[0] = '\0';
                }
            } else if (aria2_conf_key_equals(key, "dir")) {
                if (val[0] != '\0') {
                    copy_field(out->download_dir, sizeof(out->download_dir), val);
                } else {
                    out->download_dir[0] = '\0';
                }
            } else if (aria2_conf_key_equals(key, "input-file")) {
                if (val[0] != '\0') {
                    copy_field(out->input_file, sizeof(out->input_file), val);
                } else {
                    out->input_file[0] = '\0';
                }
            } else if (aria2_conf_key_equals(key, "save-session")) {
                if (val[0] != '\0') {
                    copy_field(out->save_session, sizeof(out->save_session), val);
                } else {
                    out->save_session[0] = '\0';
                }
            }
        } else if (split_rc < 0) {
            /* An oversized later occurrence still overrides and drops an earlier
               value, matching the shorter-overflow behaviour of copy_field(). */
            if (aria2_conf_key_equals(key, "rpc-secret")) {
                out->rpc_secret[0] = '\0';
            } else if (aria2_conf_key_equals(key, "log")) {
                out->has_log = false;
                out->log_path[0] = '\0';
            } else if (aria2_conf_key_equals(key, "dir")) {
                out->download_dir[0] = '\0';
            } else if (aria2_conf_key_equals(key, "input-file")) {
                out->input_file[0] = '\0';
            } else if (aria2_conf_key_equals(key, "save-session")) {
                out->save_session[0] = '\0';
            }
        }

        if (!nl) break;
        p = nl + 1;
    }
}

void aria2_normalize_win_path(char *path) {
    if (!path || !*path) return;

    size_t len = strlen(path);

    if (len >= 2 && path[0] == '"' && path[len - 1] == '"') {
        memmove(path, path + 1, len - 2);
        path[len - 2] = '\0';
        len -= 2;
    }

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
    if (lead > 0 && lead + 1 < len && isalpha((unsigned char)path[lead]) && path[lead + 1] == ':') {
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
        if (write_idx == 3 && isalpha((unsigned char)path[0]) && path[1] == ':') {
            break;
        }
        path[--write_idx] = '\0';
    }
}

bool aria2_conf_split_line_n(const char *line, size_t line_len,
                             char *out_key, size_t key_cap,
                             char *out_val, size_t val_cap) {
    return split_line_n_status(line, line_len, out_key, key_cap, out_val, val_cap) == 1;
}

bool aria2_conf_split_line(const char *line, char *out_key, size_t key_cap,
                           char *out_val, size_t val_cap) {
    if (!line) return false;
    return aria2_conf_split_line_n(line, strlen(line), out_key, key_cap, out_val, val_cap);
}

bool aria2_conf_key_equals(const char *key, const char *name) {
    if (!key || !name) return false;
    while (*key != '\0' && *name != '\0') {
        if (tolower((unsigned char)*key) != tolower((unsigned char)*name)) {
            return false;
        }
        ++key;
        ++name;
    }
    return *key == '\0' && *name == '\0';
}

static bool is_bt_tracker_scheme(const char *s, size_t len) {
    static const char *const kSchemes[] = { "http", "https", "udp", "ws", "wss" };
    for (size_t i = 0; i < sizeof(kSchemes) / sizeof(kSchemes[0]); ++i) {
        const char *ref = kSchemes[i];
        size_t rlen = strlen(ref);
        if (len != rlen) continue;
        bool match = true;
        for (size_t k = 0; k < rlen; ++k) {
            if (tolower((unsigned char)s[k]) != (unsigned char)ref[k]) {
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

static uint32_t fnv1a_32(const char *data, size_t len) {
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < len; ++i) {
        h ^= (unsigned char)data[i];
        h *= 16777619U;
    }
    return h;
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

/*
 * Open-addressing set used to de-duplicate the tracker list in one pass.
 *
 * It starts at TRACKER_HASH_SLOTS and doubles when the load factor reaches 3/4,
 * so a list of a few hundred entries (what the upstream source ships today)
 * stays at 1024 slots, while a pathological multi-thousand-entry feed keeps O(1)
 * probing instead of collapsing into the O(n^2) linear rescan the previous
 * fixed-size table fell back to (measured: 0.07 ms at 768 entries, 73.9 ms at
 * 6000). If growth ever fails the set is abandoned and the caller degrades to a
 * linear scan, which is slower but still correct.
 */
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
    size_t s = (size_t)fnv1a_32(tok, tok_len) & mask;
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
        size_t s = (size_t)fnv1a_32(out_buf + tbl->slots[i].off, tbl->slots[i].len) & mask;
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
    size_t i = aria2_has_utf8_bom(raw, raw_len) ? 3 : 0;
    bool at_line_start = true;

    while (i < raw_len) {
        while (i < raw_len) {
            unsigned char c = (unsigned char)raw[i];
            if (c == '\r' || c == '\n') {
                at_line_start = true;
                i++;
            } else if (c == ',' || isspace(c)) {
                i++;
            } else if (at_line_start && c == '#') {
                while (i < raw_len && raw[i] != '\n') i++;
            } else {
                break;
            }
        }
        if (i >= raw_len) break;

        at_line_start = false;
        size_t start = i;
        while (i < raw_len && raw[i] != ',' && !isspace((unsigned char)raw[i])) {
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
        if (out_len + need + 1 > out_cap) {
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
                /* Cannot be addressed by the table: fall back for the rest. */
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
    size_t i = 0;
    while (i < line_len && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i >= line_len || line[i] == '#') return false;

    size_t key_start = i;
    while (i < line_len && line[i] != '=' && line[i] != '\r' && line[i] != '\n') i++;
    if (i >= line_len || line[i] != '=') return false;

    size_t key_end = i;
    while (key_end > key_start && (line[key_end - 1] == ' ' || line[key_end - 1] == '\t')) {
        key_end--;
    }

    if (key_end - key_start != key_len) return false;
    for (size_t k = 0; k < key_len; ++k) {
        if (tolower((unsigned char)line[key_start + k]) != tolower((unsigned char)key[k])) {
            return false;
        }
    }
    return true;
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
    if (!conf_text) conf_text = "";

    size_t key_len = strlen(key);
    size_t val_len = strlen(new_value);
    size_t out_pos = 0;
    size_t bom_len = 0;
    out_buf[0] = '\0';

    const char *first_nl = strchr(conf_text, '\n');
    const char *eol = (first_nl && (first_nl == conf_text || first_nl[-1] != '\r')) ? "\n" : "\r\n";
    size_t eol_len = (eol[0] == '\r') ? 2 : 1;

    const char *p = conf_text;
    /* 短路求值确保在 0/1/2 字节短串上不会越过 '\0' 越界读取。 */
    if ((unsigned char)p[0] == 0xEF &&
        (unsigned char)p[1] == 0xBB &&
        (unsigned char)p[2] == 0xBF) {
        if (!append_bytes(out_buf, &out_pos, out_cap, p, 3)) return (size_t)-1;
        bom_len = 3;
        p += 3;
    }

    bool replaced = false;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t full_len = nl ? (size_t)(nl - p + 1) : strlen(p);
        size_t body_len = full_len;
        bool had_crlf = false;
        bool had_lf = false;

        if (body_len >= 2 && p[body_len - 2] == '\r' && p[body_len - 1] == '\n') {
            body_len -= 2;
            had_crlf = true;
        } else if (body_len >= 1 && p[body_len - 1] == '\n') {
            body_len -= 1;
            had_lf = true;
        }

        if (line_matches_key(p, body_len, key, key_len)) {
            if (!replaced) {
                if (!append_bytes(out_buf, &out_pos, out_cap, key, key_len)) return (size_t)-1;
                if (!append_bytes(out_buf, &out_pos, out_cap, "=", 1)) return (size_t)-1;
                if (!append_bytes(out_buf, &out_pos, out_cap, new_value, val_len)) return (size_t)-1;
                if (had_crlf) {
                    if (!append_bytes(out_buf, &out_pos, out_cap, "\r\n", 2)) return (size_t)-1;
                } else if (had_lf) {
                    if (!append_bytes(out_buf, &out_pos, out_cap, "\n", 1)) return (size_t)-1;
                }
                replaced = true;
            }
        } else {
            if (!append_bytes(out_buf, &out_pos, out_cap, p, full_len)) return (size_t)-1;
        }

        p += full_len;
    }

    if (!replaced) {
        if (out_pos > bom_len && out_buf[out_pos - 1] != '\n') {
            if (!append_bytes(out_buf, &out_pos, out_cap, eol, eol_len)) return (size_t)-1;
        }
        if (!append_bytes(out_buf, &out_pos, out_cap, key, key_len)) return (size_t)-1;
        if (!append_bytes(out_buf, &out_pos, out_cap, "=", 1)) return (size_t)-1;
        if (!append_bytes(out_buf, &out_pos, out_cap, new_value, val_len)) return (size_t)-1;
        if (!append_bytes(out_buf, &out_pos, out_cap, eol, eol_len)) return (size_t)-1;
    }

    return out_pos;
}

size_t aria2_json_escaped_len(const char *src) {
    if (!src) return 0;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; ++p) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            n += 2;
        } else if (c < 0x20 || c == 0x7F) {
            continue;
        } else {
            n += 1;
        }
    }
    return n;
}

size_t aria2_json_escape(const char *src, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0) return (size_t)-1;

    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; ++p) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            if (o + 2 >= dst_cap) {
                dst[o] = '\0';
                return (size_t)-1;
            }
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c < 0x20 || c == 0x7F) {
            continue;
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
