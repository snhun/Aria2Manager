#include "url_parse.h"

#include <ctype.h>
#include <string.h>

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool starts_with_ci(const char *str, const char *prefix) {
    while (*prefix) {
        if (tolower((unsigned char)*str) != tolower((unsigned char)*prefix)) {
            return false;
        }
        str++;
        prefix++;
    }
    return true;
}

static bool has_utf8_bom(const char *s, size_t len) {
    return len >= 3 &&
           (unsigned char)s[0] == 0xEF &&
           (unsigned char)s[1] == 0xBB &&
           (unsigned char)s[2] == 0xBF;
}

size_t aria2_percent_decode(const char *src, size_t src_len, char *dst, size_t dst_cap, bool query_mode) {
    if (!src || !dst || dst_cap == 0) {
        return (size_t)-1;
    }

    size_t out = 0;
    for (size_t i = 0; i < src_len; ++i) {
        if (out + 1 >= dst_cap) {
            dst[out] = '\0';
            return (size_t)-1;
        }
        if (src[i] == '%' && i + 2 < src_len) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                unsigned char decoded = (unsigned char)((hi << 4) | lo);
                if (decoded == 0) {
                    /* Reject embedded NUL bytes (%00) to prevent path truncation */
                    dst[out] = '\0';
                    return (size_t)-1;
                }
                dst[out++] = (char)decoded;
                i += 2;
                continue;
            }
        }
        if (query_mode && src[i] == '+') {
            dst[out++] = ' ';
        } else {
            dst[out++] = src[i];
        }
    }
    dst[out] = '\0';
    return out;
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
    bool prev_slash = false;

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

static const char *find_query_param(const char *query, size_t query_len, const char *key, size_t *out_val_len) {
    size_t key_len = strlen(key);
    const char *p = query;
    const char *end = query + query_len;

    while (p < end) {
        const char *amp = (const char *)memchr(p, '&', (size_t)(end - p));
        size_t seg_len = amp ? (size_t)(amp - p) : (size_t)(end - p);
        if (seg_len > key_len && starts_with_ci(p, key) && p[key_len] == '=') {
            *out_val_len = seg_len - key_len - 1;
            return p + key_len + 1;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return NULL;
}

bool aria2_parse_url_utf8(const char *url, Aria2UrlCommand *out_cmd) {
    if (!url || !out_cmd) return false;
    memset(out_cmd, 0, sizeof(*out_cmd));

    while (*url && (isspace((unsigned char)*url) || *url == '"')) url++;

    if (!starts_with_ci(url, "aria2://")) {
        return false;
    }
    const char *p = url + 8;

    Aria2UrlAction action = ARIA2_ACTION_NONE;
    if (starts_with_ci(p, "start") &&
        (p[5] == '\0' || p[5] == '/' || p[5] == '?' || p[5] == '#' ||
         p[5] == '"' || isspace((unsigned char)p[5]))) {
        out_cmd->action = ARIA2_ACTION_START;
        return true;
    } else if (starts_with_ci(p, "browse") && (p[6] == '/' || p[6] == '?')) {
        action = ARIA2_ACTION_BROWSE;
        p += 6;
    } else if (starts_with_ci(p, "open") && (p[4] == '/' || p[4] == '?')) {
        action = ARIA2_ACTION_OPEN;
        p += 4;
    } else {
        return false;
    }

    size_t raw_len = strlen(p);
    while (raw_len > 0 && (isspace((unsigned char)p[raw_len - 1]) || p[raw_len - 1] == '"')) {
        raw_len--;
    }

    /* Strip URL fragment (#...) if present */
    const char *hash = (const char *)memchr(p, '#', raw_len);
    if (hash) {
        raw_len = (size_t)(hash - p);
    }

    const char *payload = NULL;
    size_t payload_len = 0;
    bool query_mode = false;

    if (raw_len > 0 && *p == '?') {
        payload = find_query_param(p + 1, raw_len - 1, "path", &payload_len);
        query_mode = true;
    } else if (raw_len > 0 && *p == '/') {
        if (raw_len >= 2 && p[1] == '?') {
            payload = find_query_param(p + 2, raw_len - 2, "path", &payload_len);
            query_mode = true;
        } else {
            payload = p + 1;
            payload_len = raw_len - 1;
            const char *q = (const char *)memchr(payload, '?', payload_len);
            if (q) payload_len = (size_t)(q - payload);
        }
    }

    if (!payload || payload_len == 0) {
        return false;
    }

    while (payload_len > 0 && (isspace((unsigned char)payload[payload_len - 1]) || payload[payload_len - 1] == '"')) {
        payload_len--;
    }
    if (payload_len == 0) {
        return false;
    }

    if (aria2_percent_decode(payload, payload_len, out_cmd->target_utf8, sizeof(out_cmd->target_utf8), query_mode) == (size_t)-1) {
        return false;
    }

    aria2_normalize_win_path(out_cmd->target_utf8);
    if (out_cmd->target_utf8[0] == '\0') {
        return false;
    }

    out_cmd->action = action;
    return true;
}

bool aria2_parse_conf_line(const char *line, const char *target_key, char *out_val, size_t out_cap) {
    if (!line || !target_key || !out_val || out_cap == 0) return false;

    if ((unsigned char)line[0] == 0xEF &&
        (unsigned char)line[1] == 0xBB &&
        (unsigned char)line[2] == 0xBF) {
        line += 3;
    }

    while (*line == ' ' || *line == '\t') line++;
    if (*line == '#' || *line == '\0' || *line == '\r' || *line == '\n') return false;

    const char *eq = strchr(line, '=');
    if (!eq) return false;

    const char *key_end = eq;
    while (key_end > line && (key_end[-1] == ' ' || key_end[-1] == '\t')) key_end--;

    size_t key_len = (size_t)(key_end - line);
    if (key_len != strlen(target_key)) return false;
    for (size_t i = 0; i < key_len; ++i) {
        if (tolower((unsigned char)line[i]) != tolower((unsigned char)target_key[i])) {
            return false;
        }
    }

    const char *val = eq + 1;
    while (*val == ' ' || *val == '\t') val++;

    const char *val_end = val + strlen(val);
    while (val_end > val && (val_end[-1] == '\r' || val_end[-1] == '\n' || val_end[-1] == ' ' || val_end[-1] == '\t')) {
        val_end--;
    }

    if (val_end - val >= 2 && val[0] == '"' && val_end[-1] == '"') {
        val++;
        val_end--;
    }

    size_t val_len = (size_t)(val_end - val);
    if (val_len + 1 > out_cap) return false;

    memcpy(out_val, val, val_len);
    out_val[val_len] = '\0';
    return true;
}

static bool is_valid_tracker_token(const char *tok, size_t tok_len) {
    size_t sep = 0;
    for (size_t k = 0; k + 2 < tok_len; ++k) {
        if (tok[k] == ':' && tok[k + 1] == '/' && tok[k + 2] == '/') {
            sep = k;
            break;
        }
    }
    /* Require non-empty scheme and non-empty authority/host after "://" */
    if (sep == 0 || sep + 3 >= tok_len) {
        return false;
    }
    for (size_t k = 0; k < sep; ++k) {
        unsigned char c = (unsigned char)tok[k];
        if (!isalnum(c) && c != '+' && c != '-' && c != '.') {
            return false;
        }
    }
    return true;
}

static bool tracker_already_present(const char *out_buf, size_t out_len, const char *tok, size_t tok_len) {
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

size_t aria2_sanitize_trackers(const char *raw, size_t raw_len, char *out_buf, size_t out_cap) {
    if (!raw || !out_buf || out_cap == 0) return 0;

    size_t out_len = 0;
    size_t count = 0;
    size_t i = has_utf8_bom(raw, raw_len) ? 3 : 0;

    while (i < raw_len) {
        while (i < raw_len && (raw[i] == ',' || isspace((unsigned char)raw[i]))) {
            i++;
        }
        if (i >= raw_len) break;

        size_t start = i;
        while (i < raw_len && raw[i] != ',' && !isspace((unsigned char)raw[i])) {
            i++;
        }
        size_t tok_len = i - start;

        if (!is_valid_tracker_token(raw + start, tok_len)) {
            continue;
        }
        if (tracker_already_present(out_buf, out_len, raw + start, tok_len)) {
            continue;
        }

        size_t need = tok_len + (count > 0 ? 1 : 0);
        if (out_len + need + 1 > out_cap) {
            break;
        }
        if (count > 0) {
            out_buf[out_len++] = ',';
        }
        memcpy(out_buf + out_len, raw + start, tok_len);
        out_len += tok_len;
        count++;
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
    if (*pos + len + 1 > cap) return false;
    memcpy(dst + *pos, src, len);
    *pos += len;
    dst[*pos] = '\0';
    return true;
}

size_t aria2_update_conf_key_in_memory(const char *conf_text, const char *key,
                                       const char *new_value, char *out_buf, size_t out_cap) {
    if (!key || !new_value || !out_buf || out_cap == 0) return (size_t)-1;
    if (!conf_text) conf_text = "";

    size_t key_len = strlen(key);
    size_t val_len = strlen(new_value);
    size_t out_pos = 0;
    out_buf[0] = '\0';

    const char *eol = strstr(conf_text, "\r\n") ? "\r\n" : (strchr(conf_text, '\n') ? "\n" : "\r\n");
    size_t eol_len = strlen(eol);

    const char *p = conf_text;
    if ((unsigned char)p[0] == 0xEF &&
        (unsigned char)p[1] == 0xBB &&
        (unsigned char)p[2] == 0xBF) {
        if (!append_bytes(out_buf, &out_pos, out_cap, p, 3)) return (size_t)-1;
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
        if (out_pos > 0 && out_buf[out_pos - 1] != '\n') {
            if (!append_bytes(out_buf, &out_pos, out_cap, eol, eol_len)) return (size_t)-1;
        }
        if (!append_bytes(out_buf, &out_pos, out_cap, key, key_len)) return (size_t)-1;
        if (!append_bytes(out_buf, &out_pos, out_cap, "=", 1)) return (size_t)-1;
        if (!append_bytes(out_buf, &out_pos, out_cap, new_value, val_len)) return (size_t)-1;
        if (!append_bytes(out_buf, &out_pos, out_cap, eol, eol_len)) return (size_t)-1;
    }

    return out_pos;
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
            /* Skip control characters in RPC tokens/tracker URLs */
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
