#include "rpc_proto.h"
#include "conf_text.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* 跨平台有界格式化：Windows 沿用 _snprintf，POSIX 测试环境用 snprintf。 */
#ifdef _WIN32
#define RPC_PROTO_SNPRINTF _snprintf
#else
#define RPC_PROTO_SNPRINTF snprintf
#endif

static unsigned char ascii_to_lower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

/* 大小写不敏感的纯 ASCII 前缀匹配（不依赖区域设置与 _strnicmp，保持纯 C11 可移植）。 */
static bool ascii_prefix_iequals(const char *s, size_t s_len, const char *prefix, size_t prefix_len) {
    if (s_len < prefix_len) return false;
    for (size_t i = 0; i < prefix_len; ++i) {
        if (ascii_to_lower((unsigned char)s[i]) != ascii_to_lower((unsigned char)prefix[i])) {
            return false;
        }
    }
    return true;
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

void aria2_rpc_recv_init(Aria2RpcRecvState *st, size_t max_bytes) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->max_bytes = max_bytes;
}

Aria2RpcRecvStatus aria2_rpc_recv_feed(Aria2RpcRecvState *st, const char *buf, size_t total) {
    if (!st || !buf || total > st->max_bytes) {
        return ARIA2_RPC_RECV_ERROR;
    }
    if (!st->headers_parsed) {
        const char *sep = mem_find(buf, total, "\r\n\r\n", 4);
        if (sep) {
            st->headers_parsed = true;
            size_t hbytes = (size_t)(sep - buf + 4);
            size_t cl = 0;
            if (aria2_rpc_parse_content_length(buf, hbytes, &cl)) {
                if (cl > st->max_bytes - hbytes) {
                    /* 超出缓冲区容量的响应直接拒绝，绝不静默截断后误判成功。 */
                    return ARIA2_RPC_RECV_ERROR;
                }
                st->have_cl = true;
                st->expected_total = hbytes + cl;
            }
        }
    }
    if (st->have_cl && total >= st->expected_total) {
        return ARIA2_RPC_RECV_COMPLETE;
    }
    return ARIA2_RPC_RECV_MORE;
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

    bool found = false;
    size_t parsed_val = 0;
    const char *p = headers;
    const char *end = headers + hdr_len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (line_len >= 15 && ascii_prefix_iequals(p, line_len, "content-length:", 15)) {
            const char *v = p + 15;
            const char *line_end = p + line_len;
            while (v < line_end && (*v == ' ' || *v == '\t')) v++;
            if (v >= line_end || *v < '0' || *v > '9') {
                return false;
            }
            size_t val = 0;
            while (v < line_end && *v >= '0' && *v <= '9') {
                size_t digit = (size_t)(*v - '0');
                if (val > (SIZE_MAX - digit) / 10) {
                    return false;
                }
                val = val * 10 + digit;
                v++;
            }
            while (v < line_end && (*v == ' ' || *v == '\t' || *v == '\r')) v++;
            if (v != line_end) {
                return false;
            }
            if (found && val != parsed_val) {
                return false; /* 拒绝存在歧义的冲突 Content-Length 头 */
            }
            parsed_val = val;
            found = true;
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (found) {
        *out_len = parsed_val;
    }
    return found;
}

static bool is_json_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*
 * 零堆分配的轻量 JSON 对象完整性与顶层键校验：
 *   - 要求首尾去空白后以 '{' 开头、以 '}' 闭合且无尾随垃圾；
 *   - 校验所有字符串引号与反斜杠转义完整闭合，{} / [] 嵌套严格配对；
 *   - 仅在顶层对象（depth == 1）统计键名 "result" 与 "error"，避免字符串值里的
 *     子串误判，并拒绝任何未闭合或截断的 JSON 响应。
 */
static bool verify_json_rpc_result_object(const char *body, size_t body_len) {
    size_t i = 0;
    while (i < body_len && is_json_ws(body[i])) i++;
    if (i >= body_len || body[i] != '{') return false;

    /* 嵌套栈：最多跟踪 32 层容器类型（'{' 或 '['），足以覆盖一切合法 aria2 RPC 响应。 */
    char stack[32];
    size_t depth = 0;
    bool has_result = false;
    bool has_error = false;
    bool expect_top_key = true;

    stack[depth++] = '{';
    i++;

    while (i < body_len && depth > 0) {
        char c = body[i];
        if (is_json_ws(c)) {
            i++;
            continue;
        }
        if (c == '"') {
            size_t str_start = i + 1;
            i++;
            bool escaped = false;
            bool closed = false;
            while (i < body_len) {
                char sc = body[i++];
                if (escaped) {
                    escaped = false;
                } else if (sc == '\\') {
                    escaped = true;
                } else if (sc == '"') {
                    closed = true;
                    break;
                } else if ((unsigned char)sc < 0x20) {
                    return false;
                }
            }
            if (!closed) return false;

            if (depth == 1 && expect_top_key) {
                size_t key_len = (i - 1) - str_start;
                size_t j = i;
                while (j < body_len && is_json_ws(body[j])) j++;
                if (j >= body_len || body[j] != ':') return false;
                if (key_len == 6 && memcmp(body + str_start, "result", 6) == 0) {
                    has_result = true;
                } else if (key_len == 5 && memcmp(body + str_start, "error", 5) == 0) {
                    has_error = true;
                }
                expect_top_key = false;
                i = j + 1;
                /* 键冒号后面必须存在值（不能紧跟 '}'、',' 或 EOF）。 */
                while (i < body_len && is_json_ws(body[i])) i++;
                if (i >= body_len || body[i] == '}' || body[i] == ',' || body[i] == ']') {
                    return false;
                }
            }
            continue;
        }
        if (c == '{' || c == '[') {
            if (depth == 1 && expect_top_key) return false;
            if (depth >= sizeof(stack)) return false;
            stack[depth++] = c;
            i++;
            continue;
        }
        if (c == '}' || c == ']') {
            char want = (c == '}') ? '{' : '[';
            if (stack[depth - 1] != want) return false;
            depth--;
            i++;
            continue;
        }
        if (c == ',' && depth == 1) {
            expect_top_key = true;
            i++;
            continue;
        }
        i++;
    }

    if (depth != 0) return false;
    while (i < body_len && is_json_ws(body[i])) i++;
    if (i != body_len) return false;

    return has_result && !has_error;
}

bool aria2_rpc_verify_http_response(const char *resp, size_t total) {
    if (!resp || total < 12 || memcmp(resp, "HTTP/1.", 7) != 0) return false;
    if ((resp[7] != '0' && resp[7] != '1') || resp[8] != ' ') return false;

    const char *eol = mem_find(resp, total, "\r\n", 2);
    if (!eol) return false;

    const char *sp = resp + 8;
    if ((size_t)(eol - sp) < 4 || memcmp(sp, " 200", 4) != 0 ||
        ((size_t)(eol - sp) > 4 && sp[4] != ' ')) {
        return false;
    }

    const char *sep = mem_find(resp, total, "\r\n\r\n", 4);
    if (!sep) return false;

    size_t hbytes = (size_t)(sep - resp + 4);
    const char *body = sep + 4;
    size_t body_len = total - hbytes;

    size_t cl = 0;
    if (aria2_rpc_parse_content_length(resp, hbytes, &cl)) {
        if (body_len < cl) {
            return false;
        }
        body_len = cl;
    }

    return verify_json_rpc_result_object(body, body_len);
}
