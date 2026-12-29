#ifndef ARIA2_RPC_PROTO_H
#define ARIA2_RPC_PROTO_H

/*
 * Aria2 本机 JSON-RPC 2.0 协议编解码与 HTTP 帧接收状态机（纯可移植 C11，零 Win32 依赖）
 *
 * 第一性原理设计：
 * 与 aria2c 通信分两层——「报文格式与完整帧判定（本模块）」与「字节传输（Winsock）」。
 * 把 HTTP 响应分片重组、Content-Length 完整性判定与严格 RFC 8259 JSON 校验全部沉淀在
 * 纯 C 模块中，可在 Linux CI 的 ASan/UBSan 下直接验证半包、截断、冲突/非法 CL、
 * 转义键名与畸形 JSON 等所有边界。
 */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum Aria2RpcRecvStatus {
    ARIA2_RPC_RECV_MORE = 0,     /* 尚未收满完整响应，继续 recv */
    ARIA2_RPC_RECV_COMPLETE = 1, /* 已收满 Content-Length 声明的完整报文 */
    ARIA2_RPC_RECV_ERROR = 2     /* Content-Length 非法/冲突/超上限或含不支持的传输编码 */
} Aria2RpcRecvStatus;

typedef enum Aria2RpcClStatus {
    ARIA2_RPC_CL_ABSENT = 0,     /* 响应头未包含 Content-Length（也无冲突/非法头） */
    ARIA2_RPC_CL_OK = 1,         /* 存在合法且一致的 Content-Length */
    ARIA2_RPC_CL_INVALID = 2     /* 非法/溢出/冲突 CL、任何 Transfer-Encoding 或畸形头格式（冒号前空白/行首空白/非法行尾） */
} Aria2RpcClStatus;

typedef struct Aria2RpcRecvState {
    size_t max_bytes;            /* 接收缓冲区可用字节上限（不含结尾 '\0'） */
    bool   headers_parsed;
    bool   have_cl;
    bool   failed;               /* 锁存错误态：一旦置位，后续任意 feed 均返回 ERROR */
    size_t expected_total;
} Aria2RpcRecvState;

/* 初始化增量 HTTP 响应接收状态机。 */
void aria2_rpc_recv_init(Aria2RpcRecvState *st, size_t max_bytes);

/*
 * 在每次追加字节后调用，检查当前已收到 buf[0..total) 是否已形成完整帧：
 *   - 若头部存在非法/冲突 Content-Length、Transfer-Encoding 或 header + cl > max_bytes，
 *     立即返回 ERROR，且 ERROR 为锁存（吸收）状态：后续重喂同一或更长缓冲始终返回 ERROR；
 *   - 若已收满 header + cl，返回 COMPLETE；
 *   - 否则返回 MORE。
 */
Aria2RpcRecvStatus aria2_rpc_recv_feed(Aria2RpcRecvState *st, const char *buf, size_t total);

/*
 * 构造无额外参数的 JSON-RPC 2.0 请求体（如 aria2.saveSession / aria2.shutdown / aria2.forceShutdown）。
 * method 必须是非空 [A-Za-z0-9._] 字符序列（防止未转义拼入 JSON 造成注入），否则返回 (size_t)-1。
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
 * 三态解析 HTTP 响应头中的 Content-Length，并拒绝 Transfer-Encoding：
 *   - ARIA2_RPC_CL_OK：合法且一致，写入 *out_len；
 *   - ARIA2_RPC_CL_ABSENT：未出现 Content-Length 且无 Transfer-Encoding 及畸形字段名；
 *   - ARIA2_RPC_CL_INVALID：非法/溢出/冲突 Content-Length、包含 Transfer-Encoding，
 *     或字段名带冒号前空白/行首空白、行尾出现多余 '\r' 等畸形 framing（fail-closed）。
 */
Aria2RpcClStatus aria2_rpc_parse_content_length_ex(const char *headers, size_t hdr_len, size_t *out_len);

/*
 * 严格校验完整的 HTTP JSON-RPC 响应（不依赖 NUL 结尾，有界访问 resp[0..total)）：
 *   1. 状态行必须是 HTTP/1.0 200 或 HTTP/1.1 200
 *   2. 存在 "\r\n\r\n" 头部结束边界
 *   3. 拒绝非法/冲突 Content-Length 与 Transfer-Encoding；若存在合法 Content-Length，
 *      Body 实际长度必须至少达到声明长度
 *   4. Body 必须严格符合 RFC 8259 JSON 对象语法（字符串内原始非 ASCII 字节必须是合法
 *      RFC 3629 UTF-8；\uXXXX 转义按 RFC 8259 §8.2 ABNF 保留接受未配对代理项的策略，
 *      与 Python json.loads 一致；非 ASCII 键名不会匹配 ASCII 的 result/error），
 *      且解码转义后的顶层键包含 "result" 且不包含 "error"
 */
bool aria2_rpc_verify_http_response(const char *resp, size_t total);

#ifdef __cplusplus
}
#endif

#endif /* ARIA2_RPC_PROTO_H */
