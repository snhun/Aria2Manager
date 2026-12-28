#ifndef ARIA2_RPC_PROTO_H
#define ARIA2_RPC_PROTO_H

/*
 * Aria2 本机 JSON-RPC 2.0 协议编解码与 HTTP 帧接收状态机（纯可移植 C11，零 Win32 依赖）
 *
 * 第一性原理设计：
 * 与 aria2c 通信分两层——「报文格式与完整帧判定（本模块）」与「字节传输（Winsock）」。
 * 把 HTTP 响应分片重组、Content-Length 完整性判定与 JSON 结构校验全部沉淀在纯 C
 * 模块中，可在 Linux CI 的 ASan/UBSan 下直接验证半包、截断、超大 Content-Length 与
 * 未闭合 JSON 等所有边界。
 */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum Aria2RpcRecvStatus {
    ARIA2_RPC_RECV_MORE = 0,     /* 尚未收满完整响应，继续 recv */
    ARIA2_RPC_RECV_COMPLETE = 1, /* 已收满 Content-Length 声明的完整报文 */
    ARIA2_RPC_RECV_ERROR = 2     /* Content-Length 超出缓冲区上限或参数非法 */
} Aria2RpcRecvStatus;

typedef struct Aria2RpcRecvState {
    size_t max_bytes;            /* 接收缓冲区可用字节上限（不含结尾 '\0'） */
    bool   headers_parsed;
    bool   have_cl;
    size_t expected_total;
} Aria2RpcRecvState;

/* 初始化增量 HTTP 响应接收状态机。 */
void aria2_rpc_recv_init(Aria2RpcRecvState *st, size_t max_bytes);

/*
 * 在每次追加字节后调用，检查当前已收到 buf[0..total) 是否已形成完整帧：
 *   - 若头部已到达且声明了 Content-Length，一旦 header + cl > max_bytes 立即返回 ERROR
 *     （拒绝静默截断）；
 *   - 若已收满 header + cl，返回 COMPLETE；
 *   - 否则返回 MORE。
 */
Aria2RpcRecvStatus aria2_rpc_recv_feed(Aria2RpcRecvState *st, const char *buf, size_t total);

/*
 * 构造无额外参数的 JSON-RPC 2.0 请求体（如 aria2.saveSession / aria2.shutdown / aria2.forceShutdown）。
 * 当 rpc_secret 非空时自动做 JSON 转义并作为 ["token:<secret>"] 传入。
 * 成功返回写入的字节数（不含末尾 '\0'）；缓冲区不足或参数非法时返回 (size_t)-1。
 */
size_t aria2_rpc_build_simple_request(const char *method, const char *rpc_secret,
                                      char *out_buf, size_t out_cap);

/*
 * 构造 aria2.changeGlobalOption 请求体，用于在运行中热更新 bt-tracker。
 * 成功返回写入的字节数（不含末尾 '\0'）；缓冲区不足或参数非法时返回 (size_t)-1。
 */
size_t aria2_rpc_build_tracker_request(const char *rpc_secret, const char *trackers_csv,
                                       char *out_buf, size_t out_cap);

/*
 * 从 HTTP 响应头切片（长度 hdr_len）中大小写不敏感地解析 Content-Length。
 * 会检查十进制整数溢出及尾随非法字符；成功返回 true 并写入 *out_len。
 */
bool aria2_rpc_parse_content_length(const char *headers, size_t hdr_len, size_t *out_len);

/*
 * 严格校验完整的 HTTP JSON-RPC 响应（不依赖 NUL 结尾，有界访问 resp[0..total)）：
 *   1. 状态行必须是 HTTP/1.0 200 或 HTTP/1.1 200
 *   2. 存在 "\r\n\r\n" 头部结束边界
 *   3. 若响应头包含 Content-Length，Body 实际长度必须至少达到声明的 Content-Length
 *   4. Body 必须是结构完整、括号与字符串均正常闭合的 JSON 对象，且顶层键包含 "result"
 *      且不包含 "error"
 */
bool aria2_rpc_verify_http_response(const char *resp, size_t total);

#ifdef __cplusplus
}
#endif

#endif /* ARIA2_RPC_PROTO_H */
