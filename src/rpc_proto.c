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

/* 大小写不敏感的纯 ASCII 精确等长匹配（不依赖区域设置与 _strnicmp，保持纯 C11 可移植）。 */
static bool ascii_iequals_exact(const char *s, size_t s_len, const char *lit, size_t lit_len) {
    if (s_len != lit_len) return false;
    for (size_t i = 0; i < lit_len; ++i) {
        if (ascii_to_lower((unsigned char)s[i]) != ascii_to_lower((unsigned char)lit[i])) {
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
    if (!st) {
        return ARIA2_RPC_RECV_ERROR;
    }
    if (st->failed) {
        return ARIA2_RPC_RECV_ERROR;
    }
    if (!buf || total > st->max_bytes) {
        st->failed = true;
        return ARIA2_RPC_RECV_ERROR;
    }
    if (!st->headers_parsed) {
        const char *sep = mem_find(buf, total, "\r\n\r\n", 4);
        if (sep) {
            size_t hbytes = (size_t)(sep - buf + 4);
            size_t cl = 0;
            Aria2RpcClStatus cl_st = aria2_rpc_parse_content_length_ex(buf, hbytes, &cl);
            if (cl_st == ARIA2_RPC_CL_INVALID) {
                st->failed = true;
                return ARIA2_RPC_RECV_ERROR;
            }
            if (cl_st == ARIA2_RPC_CL_OK) {
                if (cl > st->max_bytes - hbytes) {
                    /* 超出缓冲区容量的响应直接拒绝，绝不静默截断后误判成功。 */
                    st->failed = true;
                    return ARIA2_RPC_RECV_ERROR;
                }
                st->have_cl = true;
                st->expected_total = hbytes + cl;
            }
            st->headers_parsed = true;
        }
    }
    if (st->have_cl && total >= st->expected_total) {
        return ARIA2_RPC_RECV_COMPLETE;
    }
    return ARIA2_RPC_RECV_MORE;
}

size_t aria2_rpc_build_simple_request(const char *method, const char *rpc_secret,
                                      char *out_buf, size_t out_cap) {
    if (!out_buf || out_cap == 0) return (size_t)-1;
    if (!method || !*method) {
        out_buf[0] = '\0';
        return (size_t)-1;
    }
    /* method 直接拼入 JSON，限定 [A-Za-z0-9._] 白名单杜绝结构注入。 */
    for (const char *m = method; *m; ++m) {
        unsigned char mc = (unsigned char)*m;
        bool ok = (mc >= 'A' && mc <= 'Z') || (mc >= 'a' && mc <= 'z') ||
                  (mc >= '0' && mc <= '9') || mc == '.' || mc == '_';
        if (!ok) {
            out_buf[0] = '\0';
            return (size_t)-1;
        }
    }
    if (!rpc_secret) rpc_secret = "";

    /* 最坏情况每个字节转义为 6 字节 \u00XX，预留 6x + 1。 */
    char esc_secret[ARIA2_CONF_SECRET_MAX * 6 + 1];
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

    char esc_secret[ARIA2_CONF_SECRET_MAX * 6 + 1];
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

Aria2RpcClStatus aria2_rpc_parse_content_length_ex(const char *headers, size_t hdr_len, size_t *out_len) {
    if (!headers || !out_len) return ARIA2_RPC_CL_INVALID;

    bool found = false;
    size_t parsed_val = 0;
    const char *p = headers;
    const char *end = headers + hdr_len;
    /* 若首行为 HTTP 状态行（如 HTTP/1.1 200 OK），跳过该行避免 reason phrase 中的 ':' 触发误判。 */
    if ((size_t)(end - p) >= 5 && memcmp(p, "HTTP/", 5) == 0) {
        const char *status_nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        if (!status_nl) {
            *out_len = 0;
            return ARIA2_RPC_CL_ABSENT;
        }
        p = status_nl + 1;
    }
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        const char *colon = (const char *)memchr(p, ':', line_len);
        if (colon) {
            /* 结构化解析 field-name：拒绝冒号前 BWS、行首空白及空字段名（fail-closed）。 */
            const char *name_start = p;
            const char *name_end = colon;
            while (name_start < colon && (*name_start == ' ' || *name_start == '\t')) name_start++;
            while (name_end > name_start && (name_end[-1] == ' ' || name_end[-1] == '\t')) name_end--;
            if (name_start != p || name_end != colon || name_start == name_end) {
                return ARIA2_RPC_CL_INVALID;
            }
            size_t name_len = (size_t)(name_end - name_start);
            if (ascii_iequals_exact(name_start, name_len, "transfer-encoding", 17)) {
                return ARIA2_RPC_CL_INVALID;
            }
            if (ascii_iequals_exact(name_start, name_len, "content-length", 14)) {
                const char *v = colon + 1;
                const char *line_end = p + line_len;
                /* 行尾仅允许单个 '\r'（CRLF 的 CR），不允许 \r\r\n 或夹杂在行尾空白里。 */
                const char *val_end = line_end;
                if (val_end > v && val_end[-1] == '\r') val_end--;
                while (v < val_end && (*v == ' ' || *v == '\t')) v++;
                if (v >= val_end || *v < '0' || *v > '9') {
                    return ARIA2_RPC_CL_INVALID;
                }
                size_t val = 0;
                while (v < val_end && *v >= '0' && *v <= '9') {
                    size_t digit = (size_t)(*v - '0');
                    if (val > (SIZE_MAX - digit) / 10) {
                        return ARIA2_RPC_CL_INVALID;
                    }
                    val = val * 10 + digit;
                    v++;
                }
                while (v < val_end && (*v == ' ' || *v == '\t')) v++;
                if (v != val_end) {
                    return ARIA2_RPC_CL_INVALID;
                }
                if (found && val != parsed_val) {
                    return ARIA2_RPC_CL_INVALID; /* 拒绝存在歧义的冲突 Content-Length 头 */
                }
                parsed_val = val;
                found = true;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (found) {
        *out_len = parsed_val;
        return ARIA2_RPC_CL_OK;
    }
    return ARIA2_RPC_CL_ABSENT;
}

static bool is_json_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/*
 * 严格解析 RFC 8259 JSON 字符串（从开引号 '"' 开始，停在闭引号之后）。
 * 若 key_buf 非空，同步把解码后的 ASCII 键名写入 key_buf（超出 key_cap 时置 *key_trunc=true），
 * 使 "err\u006fr" 等合法转义键名也能被准确识别。
 */
static bool parse_json_string(const char *s, size_t len, size_t *pos,
                              char *key_buf, size_t key_cap, size_t *key_len_out, bool *key_trunc) {
    size_t i = *pos;
    if (i >= len || s[i] != '"') return false;
    i++;

    size_t klen = 0;
    bool trunc = false;

    while (i < len) {
        unsigned char c = (unsigned char)s[i++];
        if (c == '"') {
            *pos = i;
            if (key_len_out) *key_len_out = klen;
            if (key_trunc) *key_trunc = trunc;
            return true;
        }
        if (c < 0x20) {
            return false;
        }
        if (c == '\\') {
            if (i >= len) return false;
            char esc = s[i++];
            char decoded = '\0';
            bool is_ascii = true;
            switch (esc) {
            case '"':  decoded = '"';  break;
            case '\\': decoded = '\\'; break;
            case '/':  decoded = '/';  break;
            case 'b':  decoded = '\b'; break;
            case 'f':  decoded = '\f'; break;
            case 'n':  decoded = '\n'; break;
            case 'r':  decoded = '\r'; break;
            case 't':  decoded = '\t'; break;
            case 'u': {
                if (i + 4 > len) return false;
                int h0 = hex_val(s[i]);
                int h1 = hex_val(s[i + 1]);
                int h2 = hex_val(s[i + 2]);
                int h3 = hex_val(s[i + 3]);
                if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) return false;
                unsigned int cp = (unsigned int)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                i += 4;
                if (cp < 0x80U) {
                    decoded = (char)cp;
                } else {
                    is_ascii = false;
                }
                break;
            }
            default:
                return false;
            }
            if (key_buf) {
                if (!is_ascii || klen >= key_cap) {
                    trunc = true;
                } else {
                    key_buf[klen++] = decoded;
                }
            }
        } else if (c < 0x80) {
            if (key_buf) {
                if (klen >= key_cap) {
                    trunc = true;
                } else {
                    key_buf[klen++] = (char)c;
                }
            }
        } else {
            /* 原始非 ASCII 字节必须构成完整合法的 RFC 3629 UTF-8 序列（RFC 8259 §8.1）。 */
            size_t seq_start = i - 1;
            size_t seq_len = 0;
            if (c >= 0xC2 && c <= 0xDF) seq_len = 2;
            else if (c >= 0xE0 && c <= 0xEF) seq_len = 3;
            else if (c >= 0xF0 && c <= 0xF4) seq_len = 4;
            else return false;
            if (seq_start + seq_len > len) return false;
            for (size_t k = 1; k < seq_len; ++k) {
                unsigned char b = (unsigned char)s[seq_start + k];
                if ((b & 0xC0) != 0x80) return false;
            }
            unsigned char b1 = (unsigned char)s[seq_start + 1];
            if (c == 0xE0 && b1 < 0xA0) return false;
            if (c == 0xED && b1 > 0x9F) return false;
            if (c == 0xF0 && b1 < 0x90) return false;
            if (c == 0xF4 && b1 > 0x8F) return false;
            i = seq_start + seq_len;
            if (key_buf) {
                if (klen + seq_len > key_cap) {
                    trunc = true;
                } else {
                    memcpy(key_buf + klen, s + seq_start, seq_len);
                    klen += seq_len;
                }
            }
        }
    }
    return false;
}

static bool parse_json_number(const char *s, size_t len, size_t *pos) {
    size_t i = *pos;
    if (i < len && s[i] == '-') i++;
    if (i >= len) return false;

    if (s[i] == '0') {
        i++;
    } else if (s[i] >= '1' && s[i] <= '9') {
        while (i < len && s[i] >= '0' && s[i] <= '9') i++;
    } else {
        return false;
    }

    if (i < len && s[i] == '.') {
        i++;
        if (i >= len || s[i] < '0' || s[i] > '9') return false;
        while (i < len && s[i] >= '0' && s[i] <= '9') i++;
    }

    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < len && (s[i] == '+' || s[i] == '-')) i++;
        if (i >= len || s[i] < '0' || s[i] > '9') return false;
        while (i < len && s[i] >= '0' && s[i] <= '9') i++;
    }

    *pos = i;
    return true;
}

typedef enum JsonFrameKind {
    JSON_FRAME_OBJ = 0,
    JSON_FRAME_ARR = 1
} JsonFrameKind;

typedef enum JsonExpect {
    JSON_EXP_VALUE = 0,
    JSON_EXP_OBJ_KEY_OR_END,
    JSON_EXP_OBJ_KEY,
    JSON_EXP_OBJ_COLON,
    JSON_EXP_OBJ_COMMA_OR_END,
    JSON_EXP_ARR_VAL_OR_END,
    JSON_EXP_ARR_COMMA_OR_END
} JsonExpect;

/*
 * 零堆分配、迭代式严格 RFC 8259 JSON 对象校验与顶层键识别：
 *   - 拒绝畸形字面量（如 tru）、多余逗号/冒号、缺失分隔符、非法转义；
 *   - 正确解码顶层键名中的 \uXXXX 转义（如 "err\u006fr"），防止绕过 error 检测；
 *   - 最大 32 层嵌套，足以覆盖所有合法 aria2 JSON-RPC 响应。
 */
static bool verify_json_rpc_result_object(const char *body, size_t body_len) {
    size_t i = 0;
    while (i < body_len && is_json_ws(body[i])) i++;
    if (i >= body_len || body[i] != '{') return false;

    JsonFrameKind stack[32];
    size_t depth = 0;
    bool has_result = false;
    bool has_error = false;

    stack[depth++] = JSON_FRAME_OBJ;
    JsonExpect expect = JSON_EXP_OBJ_KEY_OR_END;
    i++;

    while (depth > 0) {
        while (i < body_len && is_json_ws(body[i])) i++;
        if (i >= body_len) return false;

        char c = body[i];
        switch (expect) {
        case JSON_EXP_OBJ_KEY_OR_END:
            if (c == '}') {
                i++;
                depth--;
                expect = (depth == 0) ? JSON_EXP_VALUE
                                      : (stack[depth - 1] == JSON_FRAME_OBJ
                                             ? JSON_EXP_OBJ_COMMA_OR_END
                                             : JSON_EXP_ARR_COMMA_OR_END);
                break;
            }
            /* fallthrough */
        case JSON_EXP_OBJ_KEY: {
            if (c != '"') return false;
            char key_buf[16] = {0};
            size_t key_len = 0;
            bool key_trunc = false;
            bool capture = (depth == 1);
            if (!parse_json_string(body, body_len, &i,
                                   capture ? key_buf : NULL, sizeof(key_buf),
                                   capture ? &key_len : NULL,
                                   capture ? &key_trunc : NULL)) {
                return false;
            }
            if (capture && !key_trunc) {
                if (key_len == 6 && memcmp(key_buf, "result", 6) == 0) {
                    has_result = true;
                } else if (key_len == 5 && memcmp(key_buf, "error", 5) == 0) {
                    has_error = true;
                }
            }
            expect = JSON_EXP_OBJ_COLON;
            break;
        }
        case JSON_EXP_OBJ_COLON:
            if (c != ':') return false;
            i++;
            expect = JSON_EXP_VALUE;
            break;

        case JSON_EXP_OBJ_COMMA_OR_END:
            if (c == ',') {
                i++;
                expect = JSON_EXP_OBJ_KEY;
            } else if (c == '}') {
                i++;
                depth--;
                expect = (depth == 0) ? JSON_EXP_VALUE
                                      : (stack[depth - 1] == JSON_FRAME_OBJ
                                             ? JSON_EXP_OBJ_COMMA_OR_END
                                             : JSON_EXP_ARR_COMMA_OR_END);
            } else {
                return false;
            }
            break;

        case JSON_EXP_ARR_VAL_OR_END:
            if (c == ']') {
                i++;
                depth--;
                expect = (depth == 0) ? JSON_EXP_VALUE
                                      : (stack[depth - 1] == JSON_FRAME_OBJ
                                             ? JSON_EXP_OBJ_COMMA_OR_END
                                             : JSON_EXP_ARR_COMMA_OR_END);
                break;
            }
            /* fallthrough */
        case JSON_EXP_VALUE:
            if (c == '{') {
                if (depth >= sizeof(stack) / sizeof(stack[0])) return false;
                stack[depth++] = JSON_FRAME_OBJ;
                i++;
                expect = JSON_EXP_OBJ_KEY_OR_END;
            } else if (c == '[') {
                if (depth >= sizeof(stack) / sizeof(stack[0])) return false;
                stack[depth++] = JSON_FRAME_ARR;
                i++;
                expect = JSON_EXP_ARR_VAL_OR_END;
            } else {
                if (c == '"') {
                    if (!parse_json_string(body, body_len, &i, NULL, 0, NULL, NULL)) {
                        return false;
                    }
                } else if (c == '-' || (c >= '0' && c <= '9')) {
                    if (!parse_json_number(body, body_len, &i)) {
                        return false;
                    }
                } else if (i + 4 <= body_len && memcmp(body + i, "true", 4) == 0) {
                    i += 4;
                } else if (i + 5 <= body_len && memcmp(body + i, "false", 5) == 0) {
                    i += 5;
                } else if (i + 4 <= body_len && memcmp(body + i, "null", 4) == 0) {
                    i += 4;
                } else {
                    return false;
                }
                expect = (stack[depth - 1] == JSON_FRAME_OBJ)
                             ? JSON_EXP_OBJ_COMMA_OR_END
                             : JSON_EXP_ARR_COMMA_OR_END;
            }
            break;

        case JSON_EXP_ARR_COMMA_OR_END:
            if (c == ',') {
                i++;
                expect = JSON_EXP_VALUE;
            } else if (c == ']') {
                i++;
                depth--;
                expect = (depth == 0) ? JSON_EXP_VALUE
                                      : (stack[depth - 1] == JSON_FRAME_OBJ
                                             ? JSON_EXP_OBJ_COMMA_OR_END
                                             : JSON_EXP_ARR_COMMA_OR_END);
            } else {
                return false;
            }
            break;
        }
    }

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
    Aria2RpcClStatus cl_st = aria2_rpc_parse_content_length_ex(resp, hbytes, &cl);
    if (cl_st == ARIA2_RPC_CL_INVALID) {
        return false;
    }
    if (cl_st == ARIA2_RPC_CL_OK) {
        if (body_len < cl) {
            return false;
        }
        body_len = cl;
    }

    return verify_json_rpc_result_object(body, body_len);
}
