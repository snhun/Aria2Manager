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
}

static void test_verify_http_response(void) {
    const char *ok_resp =
        "HTTP/1.1 200 OK\r\nContent-Length: 38\r\n\r\n{\"id\":\"trk\",\"jsonrpc\":\"2.0\",\"result\":\"OK\"}";
    assert(aria2_rpc_verify_http_response(ok_resp, strlen(ok_resp)));

    /* 状态码 200 但响应体是 JSON-RPC error（例如 rpc-secret 错误）必须判失败。 */
    const char *rpc_err =
        "HTTP/1.1 200 OK\r\nContent-Length: 62\r\n\r\n"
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

int main(void) {
    test_build_simple_request();
    test_build_tracker_request();
    test_parse_content_length();
    test_verify_http_response();
    printf("All Aria2Manager rpc_proto tests PASSED.\n");
    return 0;
}
