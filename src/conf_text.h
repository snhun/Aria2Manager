#ifndef ARIA2_CONF_TEXT_H
#define ARIA2_CONF_TEXT_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * aria2.conf 纯文本解析与重写模块（零 Win32 依赖）
 *
 * 第一性原理设计：
 * 读取配置分成两件彼此正交的事：
 *   1. 「解码文本」：按与 aria2 上游 OptionParser / prefs.cc 一致的精确规则，
 *      把字节流里的 key=value 解析为结构化字段（本模块负责）；
 *   2. 「落盘解析」：把相对路径拼到程序所在目录（由 aria2_proc.c 负责）。
 * 拆开之后，长行、UTF-8 BOM、重复键、超长值、Tracker 去重等最容易藏 Bug 的
 * 文本边界逻辑，无需 Windows 环境即可在 Linux CI 中通过 ASan/UBSan 彻底验证。
 */

/* 单行解析上限：行内容长度（不含换行符）大于等于此字节数的行整行跳过，防止畸形大行撑爆缓冲区。 */
#define ARIA2_CONF_LINE_MAX_BYTES   (64 * 1024)
/* 路径类字段最大保留长度，与 aria2_proc.c 的路径转换缓冲区一致。 */
#define ARIA2_CONF_PATH_MAX         2048
#define ARIA2_CONF_SECRET_MAX       256
#define ARIA2_CONF_DEFAULT_RPC_PORT 6800
/* 管理器愿意读取或重写的 aria2.conf 文件大小上限（统一缓存与重写器口径）。 */
#define ARIA2_CONF_MAX_BYTES        (512 * 1024)

/*
 * 管理器关心的 aria2.conf 字段子集（UTF-8 原文，不做磁盘路径拼接）。
 */
typedef struct Aria2ConfSettings {
    bool rpc_enabled;
    bool rpc_secure;
    bool rpc_allow_origin_all;
    int  rpc_port;
    char rpc_secret[ARIA2_CONF_SECRET_MAX];
    bool has_log_key;                         /* 配置中是否出现过 log= 键（含 log= 或 log=-） */
    bool has_log;                             /* 配置中是否显式指定了有效日志文件 */
    bool has_log_level;                       /* 配置中是否显式指定了 log-level= */
    bool has_input_file_key;                  /* 配置中是否出现过 input-file= 键 */
    bool has_save_session_key;                /* 配置中是否出现过 save-session= 键 */
    bool has_invalid_option;                  /* 是否检测到 aria2 会拒绝的非法布尔/端口值 */
    char log_path[ARIA2_CONF_PATH_MAX];       /* 配置原文，可能为相对路径 */
    char download_dir[ARIA2_CONF_PATH_MAX];
    char input_file[ARIA2_CONF_PATH_MAX];
    char save_session[ARIA2_CONF_PATH_MAX];
    /* rpc-secret 值超出 ARIA2_CONF_SECRET_MAX - 1 字节被丢弃时置 true（此时 rpc_secret 为空串）；
       后续较短 rpc-secret 覆盖或重新解析普通配置时由解析器复位为 false。
       下游（如 aria2_proc）据此区分「未配置密钥（空串且 false）」与「配置了超长密钥但被丢弃（空串且 true）」，
       避免把后者当作无密钥而发送不带 token 的 RPC；aria2 本身接受该值，故不置 has_invalid_option。 */
    bool rpc_secret_overflow;
} Aria2ConfSettings;

/* 判断长度为 len 的字节切片是否以 UTF-8 BOM (EF BB BF) 开头。 */
bool aria2_has_utf8_bom(const char *s, size_t len);

/* 计算有界字节切片的 FNV-1a 64 位哈希（供配置内容变更检测与日志尾部校验共用）。 */
uint64_t aria2_fnv1a_64(const char *data, size_t len);

/*
 * 扫描长度为 len 的 aria2.conf 文本并填充到 out。
 * conf_exists 仅决定默认值：无配置文件时管理器会用 --enable-rpc 启动 aria2c，
 * 因此默认 rpc_enabled=true；有配置文件时与 aria2 自身规则一致，必须显式开启。
 *
 * 与 aria2 上游一致的解析规则：
 *   - 键名精确区分大小写（与 prefs.cc 的 std::map 保持一致）；
 *   - 支持 CRLF、LF 与单独 CR 三种换行符（与内存重写器一致）；
 *   - 仅文件开头剥离一次 UTF-8 BOM，非首行行首的 U+FEFF 属于键名一部分（与上游一致）；
 *   - 仅剥离首尾空白字符（' ', '\t', '\r', '\n'），绝不剥离外层双引号；
 *   - 布尔选项（enable-rpc / rpc-secure / rpc-allow-origin-all）为 OPT_ARG，
 *     仅接受精确小写 "true"、"false" 或空值（空值按 true 处理），其余值标记
 *     has_invalid_option=true；
 *   - 同名键后出现者覆盖前者；超过字段容量的值直接丢弃（绝不静默截断）；
 *     其中 rpc-secret 值超过 ARIA2_CONF_SECRET_MAX-1 被丢弃时置 rpc_secret_overflow=true、
 *     rpc_secret[0]='\0'（不置 has_invalid_option），后续较短 rpc-secret 覆盖会复位该标志；
 *     下游消费 rpc_secret 时必须检查 rpc_secret_overflow，避免把「超长密钥被丢弃」误判为「未配置密钥」；
 *   - 行内容长度（不含换行符）大于等于 ARIA2_CONF_LINE_MAX_BYTES（即达到 64 KiB）的行整行跳过，
 *     小于该值的行正常接受。
 */
void aria2_conf_parse_settings(const char *text, size_t len, bool conf_exists,
                               Aria2ConfSettings *out);

/* 规范化 Windows 路径（统一反斜杠、折叠多余分隔符、保留盘符根与 UNC 前缀；不剥离引号以对齐 aria2 上游）。 */
void aria2_normalize_win_path(char *path);

/* 清洗原始 Tracker 列表（去注释、校协议、O(N) 哈希去重），输出逗号分隔列表并返回条数。
 * 允许 out_buf == raw 原地清洗（输出长度严格不大于已扫描的输入前缀），避免双份大缓冲。 */
size_t aria2_sanitize_trackers(const char *raw, size_t raw_len, char *out_buf, size_t out_cap);

/* 在内存中替换或追加 `key=new_value`（精确匹配键名，保留原文件 BOM 与换行符风格，清理重复同名键）。 */
size_t aria2_update_conf_key_in_memory(const char *conf_text, const char *key,
                                       const char *new_value, char *out_buf, size_t out_cap);

/* 计算 aria2_json_escape() 对 src 产生的精确字节数（不含 '\0'），供调用方按需精确分配。 */
size_t aria2_json_escaped_len(const char *src);

/* 将 UTF-8 字符串转义为可安全嵌入 JSON 双引号字面量的文本（按 RFC 8259 转义控制字符，绝不丢弃字符）。 */
size_t aria2_json_escape(const char *src, char *dst, size_t dst_cap);

#ifdef __cplusplus
}
#endif

#endif /* ARIA2_CONF_TEXT_H */
