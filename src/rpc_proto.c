#include "rpc_proto.h"
#include "conf_text.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* 跨平台有界格式化：Windows 沿用 _snprintf，POSIX 测试环境用 snprintf。 */
#ifdef _WIN32
#define RPC_PROTO_SNPRINTF _snprintf
#else
#define RPC_PROTO_SNPRINTF snprintf
#endif

/* 大小写不敏感的前缀匹配（替代非标准的 _strnicmp，保持模块纯 C11 可移植）。 */
static bool ascii_prefix_iequals(const char *s, size_t s_len, const char *prefix, size_t prefix_len) {
    if (s_len < prefix_len) return false;
    for (size_t i = 0; i < prefix_len; ++i) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i])) {
            return false;
        }
    }
    return true;
}

size_t aria2_rpc_build_simple_request(const char *method, const char *rpc_secret,
                                      char *out_buf, size_t out_cap) {
    if (!method || !*method || !out_buf || out_cap == 0) return (size_t)-1;
    if (!rpc_secret) rpc_secret = "";

    char esc_secret[ARIA2_CONF_SECRET_MAX * 2];
    esc_secret[0] = '\0';
    if (rpc_secret[0] != '\0') {
        if (aria2_json_escape(rpc_secret, esc_secret, sizeof(esc_secret)) == (size_t)-1) {
            out_buf[0] = '\0';
            return (size_t)-1;
        }
    }

    int n;
    if (esc_secret[0] != '\0') {
        n = RPC_PROTO_SNPRINTF(
            out_buf, out_cap,
            "{\"jsonrpc\":\"2.0\",\"id\":\"quit\",\"method\":\"%s\",\"params\":[\"token:%s\"]}",
            method, esc_secret);
    } else {
        n = RPC_PROTO_SNPRINTF(
            out_buf, out_cap,
            "{\"jsonrpc\":\"2.0\",\"id\":\"quit\",\"method\":\"%s\",\"params\":[]}",
            method);
    }
    if (n <= 0 || (size_t)n >= out_cap) {
        out_buf[0] = '\0';
        return (size_t)-1;
    }
    return (size_t)n;
}

size_t aria2_rpc_build_tracker_request(const char *rpc_secret, const char *trackers_csv,
                                       char *out_buf, size_t out_cap) {
    if (!trackers_csv || !out_buf || out_cap == 0) return (size_t)-1;
    if (!rpc_secret) rpc_secret = "";

    char esc_secret[ARIA2_CONF_SECRET_MAX * 2];
    esc_secret[0] = '\0';
    size_t esc_secret_len = 0;
    if (rpc_secret[0] != '\0') {
        esc_secret_len = aria2_json_escape(rpc_secret, esc_secret, sizeof(esc_secret));
        if (esc_secret_len == (size_t)-1) {
            out_buf[0] = '\0';
            return (size_t)-1;
        }
    }

    int prefix_len;
    if (esc_secret_len > 0) {
        prefix_len = RPC_PROTO_SNPRINTF(
            out_buf, out_cap,
            "{\"jsonrpc\":\"2.0\",\"id\":\"trk\",\"method\":\"aria2.changeGlobalOption\","
            "\"params\":[\"token:%s\",{\"bt-tracker\":\"",
            esc_secret);
    } else {
        prefix_len = RPC_PROTO_SNPRINTF(
            out_buf, out_cap,
            "{\"jsonrpc\":\"2.0\",\"id\":\"trk\",\"method\":\"aria2.changeGlobalOption\","
            "\"params\":[{\"bt-tracker\":\"");
    }

    /* 末尾需要 4 字节 "\"}]}" 外加 1 字节 '\0'，共 5 字节余量。 */
    if (prefix_len <= 0 || (size_t)prefix_len + 5 > out_cap) {
        out_buf[0] = '\0';
        return (size_t)-1;
    }

    size_t pos = (size_t)prefix_len;
    size_t esc_trk_len = aria2_json_escape(trackers_csv, out_buf + pos, out_cap - pos - 4);
    if (esc_trk_len == (size_t)-1) {
        out_buf[0] = '\0';
        return (size_t)-1;
    }
    pos += esc_trk_len;
    memcpy(out_buf + pos, "\"}]}", 5);
    return pos + 4;
}

bool aria2_rpc_parse_content_length(const char *headers, size_t hdr_len, size_t *out_len) {
    if (!headers || !out_len) return false;

    const char *p = headers;
    const char *end = headers + hdr_len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (line_len > 15 && ascii_prefix_iequals(p, line_len, "content-length:", 15)) {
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

/* 有界字节串查找：严格限制在 [hay, hay + hay_len) 内，绝不依赖 NUL 终止符。 */
static const char *mem_find(const char *hay, size_t hay_len,
                            const char *needle, size_t needle_len) {
    if (needle_len == 0 || hay_len < needle_len) return NULL;
    const char *p = hay;
    size_t remain = hay_len - needle_len + 1;
    while (remain > 0) {
        const char *hit = (const char *)memchr(p, (unsigned char)needle[0], remain);
        if (!hit) return NULL;
        if (memcmp(hit, needle, needle_len) == 0) return hit;
        size_t step = (size_t)(hit - p) + 1;
        p += step;
        remain -= step;
    }
    return NULL;
}

bool aria2_rpc_verify_http_response(const char *resp, size_t total) {
    if (!resp || total < 12 || memcmp(resp, "HTTP/1.", 7) != 0) return false;
    if ((resp[7] != '0' && resp[7] != '1') || resp[8] != ' ') return false;

    const char *eol = mem_find(resp, total, "\r\n", 2);
    if (!eol) return false;

    /* resp[8] == ' ' is already verified above; check status code directly at offset 8. */
    const char *sp = resp + 8;
    if ((size_t)(eol - sp) < 4 || memcmp(sp, " 200", 4) != 0 ||
        ((size_t)(eol - sp) > 4 && sp[4] != ' ')) {
        return false;
    }

    const char *sep = mem_find(resp, total, "\r\n\r\n", 4);
    if (!sep) return false;

    const char *body = sep + 4;
    size_t body_len = total - (size_t)(body - resp);
    /* 仅在有界响应体内检查，避免响应头伪造或越界读取。 */
    return mem_find(body, body_len, "\"result\"", 8) != NULL &&
           mem_find(body, body_len, "\"error\"", 7) == NULL;
}
