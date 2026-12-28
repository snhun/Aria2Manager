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
    assert(aria2_rpc_parse_content_length(h1, strlen(h1), &cl));
    assert(cl == 42);

    /* 大小写不敏感 + 多余空格/制表符。 */
    const char *h2 = "HTTP/1.1 200 OK\r\ncOnTeNt-LeNgTh:\t  1024 \r\n\r\n";
    assert(aria2_rpc_parse_content_length(h2, strlen(h2), &cl));
    assert(cl == 1024);

    /* 缺失、非数字、尾随垃圾字符、超大整数溢出必须全部拒绝。 */
    const char *h_missing = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n";
    assert(!aria2_rpc_parse_content_length(h_missing, strlen(h_missing), &cl));

    const char *h_bad = "HTTP/1.1 200 OK\r\nContent-Length: 12abc\r\n\r\n";
    assert(!aria2_rpc_parse_content_length(h_bad, strlen(h_bad), &cl));

    const char *h_overflow = "HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999999999999\r\n\r\n";
    assert(!aria2_rpc_parse_content_length(h_overflow, strlen(h_overflow), &cl));

    /* 冲突的重复 Content-Length 必须拒绝，完全一致的重复值允许通过。 */
    const char *h_conflict = "HTTP/1.1 200 OK\r\nContent-Length: 42\r\nContent-Length: 99\r\n\r\n";
    assert(!aria2_rpc_parse_content_length(h_conflict, strlen(h_conflict), &cl));
    const char *h_dup_same = "HTTP/1.1 200 OK\r\nContent-Length: 42\r\nContent-Length: 42\r\n\r\n";
    assert(aria2_rpc_parse_content_length(h_dup_same, strlen(h_dup_same), &cl) && cl == 42);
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
    test_verify_http_response();
    test_rpc_recv_state_machine();
    printf("All Aria2Manager rpc_proto tests PASSED.\n");
    return 0;
}
