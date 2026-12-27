#ifndef ARIA2_RPC_PROTO_H
#define ARIA2_RPC_PROTO_H

/*
 * Aria2 本机 JSON-RPC 2.0 协议编解码模块（纯可移植 C11，零 Win32 依赖）
 *
 * 第一性原理设计：
 * 与 aria2c 通信分两层——「报文格式（JSON-RPC over HTTP）」与「字节传输（Winsock）」。
 * 过去报文构造和 HTTP 响应校验混在 aria2_proc.c 的 Socket 代码里，无法在 Linux CI
 * 中用 ASan/UBSan 测试。把纯文本协议层抽离出来后，边界条件（如畸形 HTTP 头、
 * Content-Length 整数溢出、HTTP 200 但携带 JSON-RPC error、密钥转义边界）
 * 全部可以被单元测试严格锁死。
 */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 构造无额外参数的 JSON-RPC 2.0 请求体（如 aria2.shutdown / aria2.forceShutdown）。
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
 * 校验完整的 HTTP JSON-RPC 响应（resp 必须以 '\0' 结尾且长度为 total）：
 *   1. 状态行必须是 HTTP/1.x 200
 *   2. 存在 "\r\n\r\n" 头部结束边界
 *   3. 仅在 Body 区域中检查包含 "\"result\"" 且不包含 "\"error\""
 *      （因为 aria2 对部分 JSON-RPC 业务错误仍返回 HTTP 200）
 */
bool aria2_rpc_verify_http_response(const char *resp, size_t total);

#ifdef __cplusplus
}
#endif

#endif /* ARIA2_RPC_PROTO_H */
