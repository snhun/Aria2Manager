#include "../src/rpc_proto.h"

/* 即使编译参数带 -DNDEBUG 也保持断言生效。 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_build_simple_request(void) {
    char buf[256];

    size_t n1 = aria2_rpc_build_simple_request("aria2.shutdown", "", buf, sizeof(buf));
    assert(n1 == strlen(buf));
    assert(strcmp(buf, "{\"jsonrpc\":\"2.0\",\"id\":\"quit\",\"method\":\"aria2.shutdown\",\"params\":[]}") == 0);

    size_t n2 = aria2_rpc_build_simple_request("aria2.forceShutdown", "a\"b\\c", buf, sizeof(buf));
    assert(n2 == strlen(buf));
    assert(strcmp(buf, "{\"jsonrpc\":\"2.0\",\"id\":\"quit\",\"method\":\"aria2.forceShutdown\","
                       "\"params\":[\"token:a\\\"b\\\\c\"]}") == 0);

    /* 缓冲区过小或方法名为空时应安全失败，且写入空串。 */
    char tiny[16];
    assert(aria2_rpc_build_simple_request("aria2.shutdown", "", tiny, sizeof(tiny)) == (size_t)-1);
    assert(tiny[0] == '\0');
    assert(aria2_rpc_build_simple_request("", "", buf, sizeof(buf)) == (size_t)-1);
    assert(aria2_rpc_build_simple_request(NULL, "", buf, sizeof(buf)) == (size_t)-1);

    /* method 仅允许非空 [A-Za-z0-9._]，拒绝任何 JSON 结构注入或畸形字符。 */
    const char *bad_methods[] = {
        "aria2.x\",\"params\":[\"injected",
        "aria2.shutdown\"}",
        "aria2 shutdown",
        "aria2-shutdown",
        "aria2\nshutdown",
        "aria2.\xE4\xB8\xAD",
        "\""
    };
    for (size_t i = 0; i < sizeof(bad_methods) / sizeof(bad_methods[0]); ++i) {
        memset(buf, 'X', sizeof(buf));
        assert(aria2_rpc_build_simple_request(bad_methods[i], "", buf, sizeof(buf)) == (size_t)-1);
        assert(buf[0] == '\0');
    }
    size_t n3 = aria2_rpc_build_simple_request("system.multicall_1", "", buf, sizeof(buf));
    assert(n3 == strlen(buf));
}

static size_t make_http_response(const char *body, size_t body_len, char *out, size_t out_cap) {
    int hn = snprintf(out, out_cap, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", body_len);
    assert(hn > 0 && (size_t)hn < out_cap);
    assert(body_len + (size_t)hn <= out_cap);
    memcpy(out + hn, body, body_len);
    out[hn + body_len] = '\0';
    return (size_t)hn + body_len;
}

static void test_build_tracker_request(void) {
    char buf[512];

    size_t n1 = aria2_rpc_build_tracker_request("", "udp://a:80/announce,https://b/x", buf, sizeof(buf));
    assert(n1 == strlen(buf));
    assert(strcmp(buf, "{\"jsonrpc\":\"2.0\",\"id\":\"trk\",\"method\":\"aria2.changeGlobalOption\","
                       "\"params\":[{\"bt-tracker\":\"udp://a:80/announce,https://b/x\"}]}") == 0);

    size_t n2 = aria2_rpc_build_tracker_request("tok\\1", "udp://a:80/announce", buf, sizeof(buf));
    assert(n2 == strlen(buf));
    assert(strcmp(buf, "{\"jsonrpc\":\"2.0\",\"id\":\"trk\",\"method\":\"aria2.changeGlobalOption\","
                       "\"params\":[\"token:tok\\\\1\",{\"bt-tracker\":\"udp://a:80/announce\"}]}") == 0);

    /* 精确测试边界容量：少 1 字节必须返回失败而非溢出。 */
    assert(aria2_rpc_build_tracker_request("", "udp://a:80/announce", buf, 10) == (size_t)-1);
    assert(buf[0] == '\0');
}

static void test_parse_content_length(void) {
    size_t cl = 0;

    const char *h1 = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 42\r\n\r\n";
    assert(aria2_rpc_parse_content_length_ex(h1, strlen(h1), &cl) == ARIA2_RPC_CL_OK);
    assert(cl == 42);

    /* 大小写不敏感 + 多余空格/制表符。 */
    const char *h2 = "HTTP/1.1 200 OK\r\ncOnTeNt-LeNgTh:\t  1024 \r\n\r\n";
    assert(aria2_rpc_parse_content_length_ex(h2, strlen(h2), &cl) == ARIA2_RPC_CL_OK);
    assert(cl == 1024);

    /* 缺失返回三态中的 ABSENT，区别于畸形 CL 的 INVALID。 */
    const char *h_missing = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n";
    assert(aria2_rpc_parse_content_length_ex(h_missing, strlen(h_missing), &cl) == ARIA2_RPC_CL_ABSENT);
    assert(aria2_rpc_parse_content_length_ex(NULL, 10, &cl) == ARIA2_RPC_CL_INVALID);
    assert(aria2_rpc_parse_content_length_ex(h1, strlen(h1), NULL) == ARIA2_RPC_CL_INVALID);

    /* 非数字、尾随垃圾字符、超大整数溢出必须全部判 INVALID。 */
    const char *h_bad = "HTTP/1.1 200 OK\r\nContent-Length: 12abc\r\n\r\n";
    assert(aria2_rpc_parse_content_length_ex(h_bad, strlen(h_bad), &cl) == ARIA2_RPC_CL_INVALID);

    const char *h_overflow = "HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999999999999\r\n\r\n";
    assert(aria2_rpc_parse_content_length_ex(h_overflow, strlen(h_overflow), &cl) == ARIA2_RPC_CL_INVALID);

    /* 冲突的重复 Content-Length 必须拒绝，完全一致的重复值允许通过。 */
    const char *h_conflict = "HTTP/1.1 200 OK\r\nContent-Length: 42\r\nContent-Length: 99\r\n\r\n";
    assert(aria2_rpc_parse_content_length_ex(h_conflict, strlen(h_conflict), &cl) == ARIA2_RPC_CL_INVALID);
    const char *h_dup_same = "HTTP/1.1 200 OK\r\nContent-Length: 42\r\nContent-Length: 42\r\n\r\n";
    assert(aria2_rpc_parse_content_length_ex(h_dup_same, strlen(h_dup_same), &cl) == ARIA2_RPC_CL_OK && cl == 42);
}

static void test_http_header_strictness(void) {
    struct BadCase {
        const char *hdr;
        Aria2RpcClStatus expected;
    };
    const struct BadCase cases[] = {
        { "HTTP/1.1 200 OK\r\nContent-Length : 5\r\n\r\n", ARIA2_RPC_CL_INVALID },
        { "HTTP/1.1 200 OK\r\n Content-Length: 42\r\n\r\n", ARIA2_RPC_CL_INVALID },
        { "HTTP/1.1 200 OK\r\n\tContent-Length: 42\r\n\r\n", ARIA2_RPC_CL_INVALID },
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding : chunked\r\n\r\n", ARIA2_RPC_CL_INVALID },
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding : chunked\r\nContent-Length: 42\r\n\r\n", ARIA2_RPC_CL_INVALID },
        { "HTTP/1.1 200 OK\r\nContent-Length: 42\r\nTransfer-Encoding : chunked\r\n\r\n", ARIA2_RPC_CL_INVALID },
        { "HTTP/1.1 200 OK\r\nContent-Length: 42\r\r\n\r\n", ARIA2_RPC_CL_INVALID },
        { "HTTP/1.1 200 OK\r\nContent-Length:\t 42 \r\n\r\n", ARIA2_RPC_CL_OK },
        { "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n", ARIA2_RPC_CL_OK },
        { "HTTP/1.1 200 OK\r\nX-Custom : ok\r\n\r\n", ARIA2_RPC_CL_INVALID }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        size_t cl = 12345;
        size_t hlen = strlen(cases[i].hdr);
        Aria2RpcClStatus st = aria2_rpc_parse_content_length_ex(cases[i].hdr, hlen, &cl);
        assert(st == cases[i].expected);

        /* 同一头部供 verify_http_response 与 recv_feed 使用时必须一致 fail-closed。 */
        char full[512];
        int n = snprintf(full, sizeof(full), "%s{\"result\":\"OK\"}", cases[i].hdr);
        assert(n > 0);
        bool verified = aria2_rpc_verify_http_response(full, (size_t)n);
        Aria2RpcRecvState rs;
        aria2_rpc_recv_init(&rs, 1024);
        Aria2RpcRecvStatus rs_st = aria2_rpc_recv_feed(&rs, full, (size_t)n);
        if (st == ARIA2_RPC_CL_INVALID) {
            assert(!verified);
            assert(rs_st == ARIA2_RPC_RECV_ERROR);
        }
    }

    /* 精确复现报告中的绕过：Content-Length : 5 配 15 字节 body 不得返回 true。 */
    const char *bypass = "HTTP/1.1 200 OK\r\nContent-Length : 5\r\n\r\n{\"result\":\"OK\"}";
    assert(!aria2_rpc_verify_http_response(bypass, strlen(bypass)));

    /* 行尾空白中夹裸 \r（无标准 \r\n\r\n 结束边界）：_ex 与 verify 仍均判非法。 */
    const char *bare_cr = "HTTP/1.1 200 OK\r\nContent-Length: 42 \r \n\r\n{\"result\":\"OK\"}";
    assert(aria2_rpc_parse_content_length_ex(bare_cr, strlen(bare_cr), NULL) == ARIA2_RPC_CL_INVALID);
    assert(!aria2_rpc_verify_http_response(bare_cr, strlen(bare_cr)));
}

static void test_json_raw_utf8_and_keys(void) {
    char buf[512];
    const char *bad_bodies[] = {
        "{\"result\":\"\xFF\"}",
        "{\"result\":\"\x80\"}",
        "{\"result\":\"\xC0\xAF\"}",          /* overlong */
        "{\"result\":\"\xED\xA0\x80\"}",     /* surrogate U+D800 */
        "{\"result\":\"\xF4\x90\x80\x80\"}", /* > U+10FFFF */
        "{\"result\":\"\xE0\x80\x80\"}",     /* overlong 3-byte */
        "{\"result\":\"\xE2\x82\"}",         /* truncated seq must not swallow quote */
        "{\"result\":\"\xF0\x9F\x98\"}",     /* truncated 4-byte seq */
        "{\"k\":\"\xFF\",\"result\":1}",     /* invalid UTF-8 in non-result value */
        "{\"result\":\"ok\"} \xFF"            /* invalid trailing byte outside JSON */
    };
    for (size_t i = 0; i < sizeof(bad_bodies) / sizeof(bad_bodies[0]); ++i) {
        const char *body = bad_bodies[i];
        size_t blen = strlen(body);
        size_t rlen = make_http_response(body, blen, buf, sizeof(buf));
        assert(!aria2_rpc_verify_http_response(buf, rlen));

        /* 非 NUL 结尾精确长度堆缓冲，ASan 下验证不越界读。 */
        char *exact = (char *)malloc(rlen);
        assert(exact != NULL);
        memcpy(exact, buf, rlen);
        assert(!aria2_rpc_verify_http_response(exact, rlen));
        free(exact);
    }

    /* 合法原始 UTF-8（2/3/4 字节）与转义键名必须正常通过。 */
    const char *good_bodies[] = {
        "{\"result\":\"\xC3\xA9\"}",                  /* é */
        "{\"result\":\"\xE4\xB8\xAD\xE6\x96\x87\"}", /* 中文 */
        "{\"result\":\"\xF0\x9F\x98\x80\"}",          /* raw emoji U+1F600 */
        "{\"result\":\"\xF4\x8F\xBF\xBF\"}",          /* max U+10FFFF */
        "{\"result\":\"\xED\x9F\xBF\"}",              /* U+D7FF below surrogates */
        "{\"result\":\"\xEE\x80\x80\"}",              /* U+E000 above surrogates */
        "{\"中\":\"x\",\"\\u0072esult\":\"OK\"}",     /* escaped key \u0072esult */
        "{\"result\":\"\\uD83D\\uDE00\\uD800\"}"       /* \u escapes (paired + documented lone policy) */
    };
    for (size_t i = 0; i < sizeof(good_bodies) / sizeof(good_bodies[0]); ++i) {
        size_t blen = strlen(good_bodies[i]);
        size_t rlen = make_http_response(good_bodies[i], blen, buf, sizeof(buf));
        assert(aria2_rpc_verify_http_response(buf, rlen));
    }

    /* 转义键 result 后若同时存在转义 error 键仍须拒绝。 */
    const char *both = "{\"\\u0072esult\":\"OK\",\"err\\u006fr\":null}";
    size_t rlen = make_http_response(both, strlen(both), buf, sizeof(buf));
    assert(!aria2_rpc_verify_http_response(buf, rlen));
}

static void test_recv_error_latching(void) {
    struct ErrCase {
        const char *msg;
        size_t max_bytes;
    };
    const struct ErrCase cases[] = {
        { "HTTP/1.1 200 OK\r\nContent-Length: 42\r\nContent-Length: 99\r\n\r\n{\"result\":\"OK\"}", 256 },
        { "HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999999999999\r\n\r\n{}", 256 },
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n", 256 },
        { "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n", 64 },
        { "HTTP/1.1 200 OK\r\nContent-Length : 5\r\n\r\n{\"result\":\"OK\"}", 256 },
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding : chunked\r\nContent-Length: 5\r\n\r\nhello", 256 }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const char *msg = cases[i].msg;
        size_t mlen = strlen(msg);
        const char *sep = strstr(msg, "\r\n\r\n");
        assert(sep != NULL);
        size_t hbytes = (size_t)(sep - msg) + 4;

        /* 同一缓冲重复喂入 N 次：每次都必须稳定返回 ERROR（吸收态）。 */
        Aria2RpcRecvState st;
        aria2_rpc_recv_init(&st, cases[i].max_bytes);
        for (int round = 0; round < 5; ++round) {
            assert(aria2_rpc_recv_feed(&st, msg, mlen) == ARIA2_RPC_RECV_ERROR);
        }

        /* 头部收满后的任意递增前缀，首次及后续喂入均持续 ERROR。 */
        aria2_rpc_recv_init(&st, cases[i].max_bytes);
        bool seen_error = false;
        for (size_t n = 1; n <= mlen; ++n) {
            Aria2RpcRecvStatus s = aria2_rpc_recv_feed(&st, msg, n);
            if (n < hbytes) {
                assert(s == ARIA2_RPC_RECV_MORE);
            } else {
                assert(s == ARIA2_RPC_RECV_ERROR);
                seen_error = true;
            }
        }
        assert(seen_error);
    }
}

static void test_verify_http_response(void) {
    const char *ok_resp =
        "HTTP/1.1 200 OK\r\nContent-Length: 42\r\n\r\n{\"id\":\"trk\",\"jsonrpc\":\"2.0\",\"result\":\"OK\"}";
    assert(aria2_rpc_verify_http_response(ok_resp, strlen(ok_resp)));

    /* 状态码 200 但响应体是 JSON-RPC error（例如 rpc-secret 错误）必须判失败。 */
    const char *rpc_err =
        "HTTP/1.1 200 OK\r\nContent-Length: 72\r\n\r\n"
        "{\"id\":\"trk\",\"jsonrpc\":\"2.0\",\"error\":{\"code\":1,\"message\":\"Unauthorized\"}}";
    assert(!aria2_rpc_verify_http_response(rpc_err, strlen(rpc_err)));

    /* 非 200 状态码（含 2000 这种前缀伪装）必须判失败。 */
    const char *bad_status = "HTTP/1.1 400 Bad Request\r\n\r\n{\"result\":\"OK\"}";
    assert(!aria2_rpc_verify_http_response(bad_status, strlen(bad_status)));
    const char *fake_status = "HTTP/1.1 2000 Weird\r\n\r\n{\"result\":\"OK\"}";
    assert(!aria2_rpc_verify_http_response(fake_status, strlen(fake_status)));

    /* 响应头里伪造 "result" 但 Body 为空必须判失败。 */
    const char *hdr_trick = "HTTP/1.1 200 OK\r\nX-Fake: \"result\"\r\n\r\n{}";
    assert(!aria2_rpc_verify_http_response(hdr_trick, strlen(hdr_trick)));

    /* 截断或空响应必须安全返回 false。 */
    assert(!aria2_rpc_verify_http_response("", 0));
    assert(!aria2_rpc_verify_http_response(NULL, 10));

    /* Content-Length 声明长度大于实际收到 Body 长度（截断响应）必须判失败。 */
    const char *trunc_cl =
        "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n{\"id\":\"trk\",\"jsonrpc\":\"2.0\",\"result\":\"OK\"}";
    assert(!aria2_rpc_verify_http_response(trunc_cl, strlen(trunc_cl)));

    /* 未闭合 JSON 或尾随垃圾字节必须判失败。 */
    const char *unclosed_json =
        "HTTP/1.1 200 OK\r\n\r\n{\"id\":\"trk\",\"result\":\"OK\"";
    assert(!aria2_rpc_verify_http_response(unclosed_json, strlen(unclosed_json)));
    const char *trailing_junk =
        "HTTP/1.1 200 OK\r\n\r\n{\"id\":\"trk\",\"result\":\"OK\"} garbage";
    assert(!aria2_rpc_verify_http_response(trailing_junk, strlen(trailing_junk)));

    /* "result" 仅出现在嵌套字符串值里而非顶层键时，必须判失败。 */
    const char *nested_trick =
        "HTTP/1.1 200 OK\r\n\r\n{\"id\":\"\\\"result\\\":1\",\"error\":{\"code\":1}}";
    assert(!aria2_rpc_verify_http_response(nested_trick, strlen(nested_trick)));
    const char *nested_only =
        "HTTP/1.1 200 OK\r\n\r\n{\"meta\":{\"result\":\"OK\"}}";
    assert(!aria2_rpc_verify_http_response(nested_only, strlen(nested_only)));

    /* 非 NUL 结尾的精确长度堆缓冲（在 ASan 下可立即暴露越界读取）。 */
    size_t ok_len = strlen(ok_resp);
    char *raw_slice = (char *)malloc(ok_len);
    assert(raw_slice != NULL);
    memcpy(raw_slice, ok_resp, ok_len);
    assert(aria2_rpc_verify_http_response(raw_slice, ok_len));
    /* 当 total 截断在 "result" 之前时，绝不能越过 total 读到后面的 "result"。 */
    assert(!aria2_rpc_verify_http_response(raw_slice, ok_len - 16));
    free(raw_slice);
}

static void test_rpc_recv_state_machine(void) {
    Aria2RpcRecvState st;
    const char *full =
        "HTTP/1.1 200 OK\r\nContent-Length: 42\r\n\r\n"
        "{\"id\":\"trk\",\"jsonrpc\":\"2.0\",\"result\":\"OK\"}";
    size_t full_len = strlen(full);

    /* 分片到达：逐字节喂入，直到最后一字节才返回 COMPLETE。 */
    aria2_rpc_recv_init(&st, 256);
    for (size_t n = 1; n < full_len; ++n) {
        assert(aria2_rpc_recv_feed(&st, full, n) == ARIA2_RPC_RECV_MORE);
    }
    assert(aria2_rpc_recv_feed(&st, full, full_len) == ARIA2_RPC_RECV_COMPLETE);

    /* Content-Length 声明超过接收缓冲上限时，立即报错拒绝截断。 */
    aria2_rpc_recv_init(&st, 64);
    assert(aria2_rpc_recv_feed(&st, full, 42) == ARIA2_RPC_RECV_ERROR);

    /* 无 Content-Length 时保持 MORE（由调用方读到对端关闭）。 */
    const char *no_cl = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n{\"result\":\"OK\"}";
    aria2_rpc_recv_init(&st, 256);
    assert(aria2_rpc_recv_feed(&st, no_cl, strlen(no_cl)) == ARIA2_RPC_RECV_MORE);

    /* 冲突/非法 Content-Length 与 Transfer-Encoding 必须立即返回 ERROR（不视为无 CL）。 */
    const char *bad_cl = "HTTP/1.1 200 OK\r\nContent-Length: 42\r\nContent-Length: 99\r\n\r\n{\"result\":\"OK\"}";
    aria2_rpc_recv_init(&st, 256);
    assert(aria2_rpc_recv_feed(&st, bad_cl, strlen(bad_cl)) == ARIA2_RPC_RECV_ERROR);
    assert(!aria2_rpc_verify_http_response(bad_cl, strlen(bad_cl)));

    const char *te_chunked = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n{\"result\":\"OK\"}";
    aria2_rpc_recv_init(&st, 256);
    assert(aria2_rpc_recv_feed(&st, te_chunked, strlen(te_chunked)) == ARIA2_RPC_RECV_ERROR);
    assert(!aria2_rpc_verify_http_response(te_chunked, strlen(te_chunked)));

    /* 畸形 JSON 与 \uXXXX 转义 error 键必须全部拒绝。 */
    const char *malformed[] = {
        "HTTP/1.1 200 OK\r\n\r\n{\"result\":tru}",
        "HTTP/1.1 200 OK\r\n\r\n{\"result\"::123}",
        "HTTP/1.1 200 OK\r\n\r\n{\"result\":1,}",
        "HTTP/1.1 200 OK\r\n\r\n{\"result\":\"OK\" \"id\":\"x\"}",
        "HTTP/1.1 200 OK\r\n\r\n{\"result\":\"\\q\"}",
        "HTTP/1.1 200 OK\r\n\r\n{\"result\":\"\\uZZZZ\"}",
        "HTTP/1.1 200 OK\r\n\r\n{\"result\":\"OK\",\"err\\u006fr\":{\"code\":1}}"
    };
    for (size_t mi = 0; mi < sizeof(malformed) / sizeof(malformed[0]); ++mi) {
        assert(!aria2_rpc_verify_http_response(malformed[mi], strlen(malformed[mi])));
    }

    /* 合法复杂 JSON（数组、数字、布尔、null、转义 result 键）必须通过。 */
    const char *valid_complex =
        "HTTP/1.1 200 OK\r\n\r\n{\"id\":\"1\",\"res\\u0075lt\":[1,-2.5e+1,true,false,null,{\"a\":\"\\u0041\"}]}";
    assert(aria2_rpc_verify_http_response(valid_complex, strlen(valid_complex)));
}

int main(void) {
    test_build_simple_request();
    test_build_tracker_request();
    test_parse_content_length();
    test_http_header_strictness();
    test_json_raw_utf8_and_keys();
    test_verify_http_response();
    test_rpc_recv_state_machine();
    test_recv_error_latching();
    /* T2-06: HTTP 状态行 reason phrase 含 " : " 不应误判为畸形头。 */
    {
        const char *resp = "HTTP/1.1 200 OK : Ready\r\nContent-Length: 15\r\n\r\n{\"result\":\"OK\"}";
        size_t cl = 999;
        assert(aria2_rpc_parse_content_length_ex(resp, strlen(resp), &cl) == ARIA2_RPC_CL_OK);
        assert(cl == 15);
        assert(aria2_rpc_verify_http_response(resp, strlen(resp)));
    }
    /* T2-07: ERROR 锁存后重喂更短合法缓冲仍须返回 ERROR。 */
    {
        Aria2RpcRecvState st;
        aria2_rpc_recv_init(&st, 256);
        const char *bad = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n";
        const char *good_short = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}";
        assert(aria2_rpc_recv_feed(&st, bad, strlen(bad)) == ARIA2_RPC_RECV_ERROR);
        assert(aria2_rpc_recv_feed(&st, good_short, strlen(good_short)) == ARIA2_RPC_RECV_ERROR);
    }
    /* Wave 3 补盲：空字段名拒绝、max_bytes 精确边界（命中通过/差1字节拒收）、JSON-RPC 2.0 含 error:null 显式拒绝。 */
    {
        const char *empty_name = "HTTP/1.1 200 OK\r\n: bad\r\nContent-Length: 15\r\n\r\n";
        size_t cl = 0;
        assert(aria2_rpc_parse_content_length_ex(empty_name, strlen(empty_name), &cl) == ARIA2_RPC_CL_INVALID);

        const char *exact = "HTTP/1.1 200 OK\r\nContent-Length: 24\r\n\r\n{\"id\":\"1\",\"result\":\"OK\"}";
        size_t exact_len = strlen(exact);
        Aria2RpcRecvState st;
        aria2_rpc_recv_init(&st, exact_len);
        assert(aria2_rpc_recv_feed(&st, exact, exact_len) == ARIA2_RPC_RECV_COMPLETE);
        assert(aria2_rpc_verify_http_response(exact, exact_len));

        Aria2RpcRecvState st_short;
        aria2_rpc_recv_init(&st_short, exact_len - 1);
        assert(aria2_rpc_recv_feed(&st_short, exact, exact_len - 1) == ARIA2_RPC_RECV_ERROR);

        const char *err_null = "HTTP/1.1 200 OK\r\nContent-Length: 28\r\n\r\n{\"result\":\"OK\",\"error\":null}";
        assert(!aria2_rpc_verify_http_response(err_null, strlen(err_null)));
    }
    printf("All Aria2Manager rpc_proto tests PASSED.\n");
    return 0;
}
