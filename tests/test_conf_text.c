#include "../src/conf_text.h"

/* Keep assert() active even when the compiler is invoked with -DNDEBUG. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static void test_fnv1a_64(void) {
    /* Standard FNV-1a 64-bit test vectors. */
    assert(aria2_fnv1a_64("", 0) == 14695981039346656037ULL);
    assert(aria2_fnv1a_64(NULL, 0) == 14695981039346656037ULL);
    assert(aria2_fnv1a_64("foobar", 6) == 0x85944171f73967e8ULL);
    assert(aria2_fnv1a_64("a", 1) != aria2_fnv1a_64("b", 1));
}

static void test_tracker_sanitizer_and_conf_updater(void) {
    char clean[512];
    const char *raw = "\xEF\xBB\xBF# comment http://ignored.example/announce\n"
                      "udp://tracker1.example:80/announce,\n"
                      "  https://tracker2.example/announce  \r\n\r\n"
                      "udp://tracker1.example:80/announce,://broken,udp://,1bad://host,"
                      "not-a-tracker,wss://tracker3.example/ws,\n";
    size_t count = aria2_sanitize_trackers(raw, strlen(raw), clean, sizeof(clean));
    assert(count == 3);
    assert(strcmp(clean, "udp://tracker1.example:80/announce,https://tracker2.example/announce,wss://tracker3.example/ws") == 0);

    /* In-place sanitization (out_buf == raw) must match out-of-place without UB. */
    char inplace[512];
    size_t raw_len = strlen(raw);
    memcpy(inplace, raw, raw_len + 1);
    assert(aria2_sanitize_trackers(inplace, raw_len, inplace, sizeof(inplace)) == 3);
    assert(strcmp(inplace, clean) == 0);

    /* Single token starting at offset 0 with zero leading whitespace (self-overlap). */
    char self_tok[64] = "udp://solo.example:80/announce";
    assert(aria2_sanitize_trackers(self_tok, strlen(self_tok), self_tok, sizeof(self_tok)) == 1);
    assert(strcmp(self_tok, "udp://solo.example:80/announce") == 0);

    /* Reject non-BT schemes, empty host, and HTML challenge/portal fragments. */
    const char *html_junk =
        "<!DOCTYPE html><html><body>"
        "<script src=\"https://cdn.example/c.js\"></script>"
        "ftp://files.example/a javascript://void(0) http:///nohost "
        "https://bad.example/a\"b https://bad.example/<tag>"
        "</body></html>";
    char junk_clean[128];
    assert(aria2_sanitize_trackers(html_junk, strlen(html_junk), junk_clean, sizeof(junk_clean)) == 0);
    assert(junk_clean[0] == '\0');

    /* Stress test O(N) hash table + overflow fallback (900 unique + 200 duplicates) */
    size_t big_cap = 96 * 1024;
    char *big_raw = (char *)malloc(big_cap);
    char *big_out = (char *)malloc(big_cap);
    assert(big_raw && big_out);
    size_t pos = 0;
    for (int i = 0; i < 900; ++i) {
        pos += (size_t)snprintf(big_raw + pos, big_cap - pos, "udp://t%d.example.org:6969/announce\n", i);
    }
    for (int i = 0; i < 200; ++i) {
        pos += (size_t)snprintf(big_raw + pos, big_cap - pos, "udp://t%d.example.org:6969/announce\n", i);
    }
    size_t big_count = aria2_sanitize_trackers(big_raw, pos, big_out, big_cap);
    assert(big_count == 900);
    free(big_raw);
    free(big_out);

    char out[1024];
    const char *conf1 = "# comment\r\ndir=D:/Downloads\r\nbt-tracker=udp://old:80\r\nbt-tracker=udp://dup:80\r\nenable-rpc=true\r\n";
    size_t len1 = aria2_update_conf_key_in_memory(conf1, "bt-tracker", clean, out, sizeof(out));
    assert(len1 != (size_t)-1);
    assert(strcmp(out, "# comment\r\ndir=D:/Downloads\r\nbt-tracker=udp://tracker1.example:80/announce,https://tracker2.example/announce,wss://tracker3.example/ws\r\nenable-rpc=true\r\n") == 0);

    const char *conf2 = "dir=D:/Downloads\n# bt-tracker=commented\n";
    size_t len2 = aria2_update_conf_key_in_memory(conf2, "bt-tracker", "udp://a:80", out, sizeof(out));
    assert(len2 != (size_t)-1);
    assert(strcmp(out, "dir=D:/Downloads\n# bt-tracker=commented\nbt-tracker=udp://a:80\n") == 0);

    const char *conf_bom = "\xEF\xBB\xBF" "bt-tracker=udp://old:80\r\ndir=D:/Downloads\r\n";
    size_t len3 = aria2_update_conf_key_in_memory(conf_bom, "bt-tracker", "udp://new:80", out, sizeof(out));
    assert(len3 != (size_t)-1);
    /* 重写器不输出 BOM：定位首行时跳过输入 BOM 合并替换键，落盘为无 BOM UTF-8。 */
    assert(strcmp(out, "bt-tracker=udp://new:80\r\ndir=D:/Downloads\r\n") == 0);

    const char *conf_bom_only = "\xEF\xBB\xBF";
    size_t len4 = aria2_update_conf_key_in_memory(conf_bom_only, "bt-tracker", "udp://new:80", out, sizeof(out));
    assert(len4 != (size_t)-1);
    assert(strcmp(out, "bt-tracker=udp://new:80\r\n") == 0);

    /* 上述 raw 首行带 BOM 的注释文本：Tracker 清洗器仍剥 BOM 去注释（count==3 已在上方验证）；
       而 aria2.conf 解析器不剥 BOM，首行 BOM 粘在 '#' 前不会误解析其中的 URL 或置 invalid。 */
    {
        Aria2ConfSettings st;
        aria2_conf_parse_settings(raw, strlen(raw), true, &st);
        assert(!st.has_invalid_option);
        assert(st.rpc_secret[0] == '\0');
        assert(strcmp(st.download_dir, "") == 0);
    }
}

static void test_path_normalization(void) {
    char buf[128];

    strcpy(buf, "C:/Users//Test/./file.iso");
    aria2_normalize_win_path(buf);
    assert(strcmp(buf, "C:\\Users\\Test\\.\\file.iso") == 0);

    strcpy(buf, "\\\\\\\\NAS\\\\Share\\\\");
    aria2_normalize_win_path(buf);
    assert(strcmp(buf, "\\\\NAS\\Share") == 0);

    strcpy(buf, "\\C:\\Downloads");
    aria2_normalize_win_path(buf);
    assert(strcmp(buf, "C:\\Downloads") == 0);

    strcpy(buf, "C:\\");
    aria2_normalize_win_path(buf);
    assert(strcmp(buf, "C:\\") == 0);

    /* 裸 UNC 双反斜杠与 UNC 服务器根尾斜杠保留，不误折叠为单反斜杠或裸服务器名。 */
    strcpy(buf, "\\\\");
    aria2_normalize_win_path(buf);
    assert(strcmp(buf, "\\\\") == 0);

    strcpy(buf, "\\\\NAS\\");
    aria2_normalize_win_path(buf);
    assert(strcmp(buf, "\\\\NAS\\") == 0);

    /* 盘符相对路径 C:foo 保持原样，不在本层被拼成 C:\foo 绝对路径。 */
    strcpy(buf, "C:foo");
    aria2_normalize_win_path(buf);
    assert(strcmp(buf, "C:foo") == 0);

    /* Outer quotes are NOT stripped (matches aria2 OptionParser). */
    strcpy(buf, "\"D:\\Quoted Path\\file.bin\"");
    aria2_normalize_win_path(buf);
    assert(strcmp(buf, "\"D:\\Quoted Path\\file.bin\"") == 0);
}

static void test_tracker_edge_cases(void) {
    char out[256];

    /* Empty and comment-only inputs produce an empty list, not garbage. */
    assert(aria2_sanitize_trackers("", 0, out, sizeof(out)) == 0);
    assert(out[0] == '\0');
    assert(aria2_sanitize_trackers("# only http://a comment\n\n", 26, out, sizeof(out)) == 0);
    assert(out[0] == '\0');

    /* An output buffer that cannot even hold one tracker yields an empty list. */
    assert(aria2_sanitize_trackers("udp://t.example:80/announce", 27, out, 8) == 0);
    assert(out[0] == '\0');

    /* Missing scheme / empty host are rejected. */
    const char *bad = "://empty,udp://,udp:/single-slash,ftp:";
    assert(aria2_sanitize_trackers(bad, strlen(bad), out, sizeof(out)) == 0);

    /* Trailing comma does not produce an empty entry. */
    assert(aria2_sanitize_trackers("udp://a.example:80/announce,", 28, out, sizeof(out)) == 1);
    assert(strcmp(out, "udp://a.example:80/announce") == 0);

    /* Uppercase schemes are accepted cleanly via locale-independent ASCII folding. */
    const char *upper = "UDP://a.example:80/announce\nHTTPS://b.example/announce\n";
    assert(aria2_sanitize_trackers(upper, strlen(upper), out, sizeof(out)) == 2);
    assert(strcmp(out, "UDP://a.example:80/announce,HTTPS://b.example/announce") == 0);
}

static void test_conf_updater_edge_cases(void) {
    char out[512];

    /* A file without a trailing newline gets one inserted before the new key. */
    const char *conf = "dir=D:/Downloads";
    size_t len = aria2_update_conf_key_in_memory(conf, "bt-tracker", "udp://a:80", out, sizeof(out));
    assert(len != (size_t)-1);
    assert(strcmp(out, "dir=D:/Downloads\r\nbt-tracker=udp://a:80\r\n") == 0);

    /* LF-only files keep LF line endings. */
    const char *conf_lf = "dir=D:/Downloads\n";
    len = aria2_update_conf_key_in_memory(conf_lf, "bt-tracker", "udp://a:80", out, sizeof(out));
    assert(len != (size_t)-1);
    assert(strcmp(out, "dir=D:/Downloads\nbt-tracker=udp://a:80\n") == 0);

    /* An empty (or missing) conf still receives exactly one key. */
    len = aria2_update_conf_key_in_memory("", "bt-tracker", "udp://a:80", out, sizeof(out));
    assert(len != (size_t)-1);
    assert(strcmp(out, "bt-tracker=udp://a:80\r\n") == 0);

    /* A quoted existing value is replaced, not merged. */
    const char *conf_q = "bt-tracker=\"udp://old:80\"\r\n";
    len = aria2_update_conf_key_in_memory(conf_q, "bt-tracker", "udp://new:80", out, sizeof(out));
    assert(len != (size_t)-1);
    assert(strcmp(out, "bt-tracker=udp://new:80\r\n") == 0);

    /* A too-small output buffer or empty key reports -1 instead of overflowing. */
    char tiny[8];
    len = aria2_update_conf_key_in_memory(conf, "bt-tracker", "udp://a:80", tiny, sizeof(tiny));
    assert(len == (size_t)-1);
    len = aria2_update_conf_key_in_memory(conf, "", "udp://a:80", out, sizeof(out));
    assert(len == (size_t)-1);

    /* CR-only 文件只按 '\n' 视为一行：bt-tracker 是该行键名，替换整行后以合法 CRLF 收尾。 */
    const char *conf_cr = "bt-tracker=udp://old:80\rdir=D:/dl\r";
    len = aria2_update_conf_key_in_memory(conf_cr, "bt-tracker", "udp://new:80", out, sizeof(out));
    assert(len != (size_t)-1);
    assert(strcmp(out, "bt-tracker=udp://new:80\r\n") == 0);

    /* CR-only 非目标行：行内裸 '\r' 原样保留在行文本内，行尾与追加键统一用 CRLF（无 \r\r\n）。 */
    const char *conf_cr_non_target = "dir=D:/dl\renable-rpc=true\r";
    len = aria2_update_conf_key_in_memory(conf_cr_non_target, "bt-tracker", "udp://a:80", out, sizeof(out));
    assert(len != (size_t)-1);
    assert(strcmp(out, "dir=D:/dl\renable-rpc=true\r\nbt-tracker=udp://a:80\r\n") == 0);
    assert(strstr(out, "\r\r\n") == NULL);

    /* Reject CR/LF in key or new_value to prevent config line injection. */
    assert(aria2_update_conf_key_in_memory(conf, "bt-tracker\n", "udp://a:80", out, sizeof(out)) == (size_t)-1);
    assert(aria2_update_conf_key_in_memory(conf, "bt-tracker", "udp://a:80\nenable-rpc=false", out, sizeof(out)) == (size_t)-1);
}

static void test_json_escape(void) {
    char esc[128];
    assert(aria2_json_escape("my\"sec\\ret\n\t\x7F!", esc, sizeof(esc)) != (size_t)-1);
    assert(strcmp(esc, "my\\\"sec\\\\ret\\n\\t\\u007f!") == 0);

    /* Control characters are RFC 8259 escaped, never dropped or emitted raw. */
    assert(aria2_json_escape("\x01\x02ok", esc, sizeof(esc)) == 14);
    assert(strcmp(esc, "\\u0001\\u0002ok") == 0);

    /* Insufficient space reports -1 and still NUL-terminates. */
    char tiny[4];
    assert(aria2_json_escape("abcdef", tiny, sizeof(tiny)) == (size_t)-1);
    assert(tiny[3] == '\0');
}

static void test_bom_short_buffers(void) {
    char out[512];
    Aria2ConfSettings st;

    /*
     * Every BOM-aware entry point must tolerate inputs shorter than a BOM
     * without reading past the buffer. The C-string callers rely on the
     * short-circuited length test, the raw-buffer caller gets the real length.
     */
    char empty[1] = { '\0' };
    assert(aria2_update_conf_key_in_memory(empty, "bt-tracker", "udp://a:80", out, sizeof(out)) != (size_t)-1);
    assert(strcmp(out, "bt-tracker=udp://a:80\r\n") == 0);

    char one_byte[2] = "\xEF";
    assert(aria2_update_conf_key_in_memory(one_byte, "bt-tracker", "udp://a:80", out, sizeof(out)) != (size_t)-1);
    assert((unsigned char)out[0] == 0xEF);
    assert(strstr(out, "bt-tracker=udp://a:80") != NULL);

    char two_bytes[3] = "\xEF" "\xBB";
    assert(aria2_update_conf_key_in_memory(two_bytes, "bt-tracker", "udp://a:80", out, sizeof(out)) != (size_t)-1);
    assert((unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB);

    /* A complete BOM is skipped when matching line 1, and omitted from output (no BOM written). */
    assert(aria2_update_conf_key_in_memory("\xEF\xBB\xBF" "dir=D:/x\r\n", "bt-tracker", "udp://a:80",
                                           out, sizeof(out)) != (size_t)-1);
    assert(strcmp(out, "dir=D:/x\r\nbt-tracker=udp://a:80\r\n") == 0);

    /* aria2_conf_parse_settings handles short buffers and BOMs safely. */
    aria2_conf_parse_settings("", 0, true, &st);
    assert(st.download_dir[0] == '\0');
    aria2_conf_parse_settings("\xEF", 1, true, &st);
    assert(st.download_dir[0] == '\0');
    aria2_conf_parse_settings("\xEF\xBB", 2, true, &st);
    assert(st.download_dir[0] == '\0');
    const char *bom_dir = "\xEF\xBB\xBF" "dir=D:/x";
    aria2_conf_parse_settings(bom_dir, strlen(bom_dir), true, &st);
    /* 上游不剥 BOM：BOM 粘在首键名 'dir' 前导致该键不被识别（不会读到 "D:/x"）。 */
    assert(st.download_dir[0] == '\0');

    /* And the tracker sanitiser, which is the only length-based caller. */
    assert(aria2_sanitize_trackers("\xEF", 1, out, sizeof(out)) == 0);
    assert(aria2_sanitize_trackers("\xEF\xBB", 2, out, sizeof(out)) == 0);
    assert(aria2_sanitize_trackers("\xEF\xBB\xBF" "udp://a.example:80/x", 22, out, sizeof(out)) == 1);

    /* Direct aria2_has_utf8_bom boundary checks. */
    assert(!aria2_has_utf8_bom(NULL, 3));
    assert(!aria2_has_utf8_bom("\xEF\xBB", 2));
    assert(aria2_has_utf8_bom("\xEF\xBB\xBF", 3));
    assert(!aria2_has_utf8_bom("abc", 3));
}

static void test_tracker_dedup_across_growth(void) {
    /*
     * The de-duplication set doubles as the load factor rises. Growth must not
     * lose or duplicate entries, so exercise a list well past the initial 1024
     * slots, with the duplicates spread across the whole file.
     */
    const size_t unique = 5000;
    size_t cap = unique * 80 * 2;
    char *raw = (char *)malloc(cap);
    char *out = (char *)malloc(cap);
    assert(raw && out);

    /*
     * %zu is a C99 addition the MSVC CRT only accepts from VS2015 onwards and
     * still warns about under /W4, so the index is formatted as unsigned long:
     * this test has to build cleanly with the same compiler as the product.
     */
    size_t pos = 0;
    for (size_t i = 0; i < unique; ++i) {
        pos += (size_t)snprintf(raw + pos, cap - pos, "udp://t%lu.example.org:6969/announce\n",
                                (unsigned long)i);
    }
    /* A second pass of every entry: all of these must be recognised as dups. */
    for (size_t i = 0; i < unique; ++i) {
        pos += (size_t)snprintf(raw + pos, cap - pos, "udp://t%lu.example.org:6969/announce\n",
                                (unsigned long)i);
    }

    size_t n = aria2_sanitize_trackers(raw, pos, out, cap);
    assert(n == unique);

    /* Every kept entry must be unique, and the count of commas must match. */
    size_t commas = 0;
    for (size_t i = 0; out[i]; ++i) {
        if (out[i] == ',') commas++;
    }
    assert(commas + 1 == unique);

    /* Spot-check that the first and last entries survived in order. */
    assert(strncmp(out, "udp://t0.example.org:6969/announce,", 34) == 0);
    assert(strstr(out, ",udp://t4999.example.org:6969/announce") != NULL);
    assert(strstr(out, ",udp://t4999.example.org:6969/announce,udp") == NULL);

    free(raw);
    free(out);
}

static void test_aria2_upstream_semantics(void) {
    Aria2ConfSettings st;

    /* 1. Outer quotes are NOT stripped (matches aria2 OptionParser). */
    const char *q_secret = "rpc-secret=\"abc\"\r\nlog=\"aria2.log\"\r\n";
    aria2_conf_parse_settings(q_secret, strlen(q_secret), true, &st);
    assert(strcmp(st.rpc_secret, "\"abc\"") == 0);
    assert(strcmp(st.log_path, "\"aria2.log\"") == 0);
    assert(st.has_log_key);
    assert(st.has_log);

    /* 2. Empty OPT_ARG boolean means true (enable-rpc= / rpc-secure= / rpc-allow-origin-all=). */
    const char *empty_bools = "enable-rpc=\nrpc-secure=\nrpc-allow-origin-all=\n";
    aria2_conf_parse_settings(empty_bools, strlen(empty_bools), true, &st);
    assert(st.rpc_enabled);
    assert(st.rpc_secure);
    assert(st.rpc_allow_origin_all);
    assert(!st.has_invalid_option);

    /* 3. Non-lowercase or numeric booleans (TRUE / 1) are rejected by aria2 -> has_invalid_option. */
    const char *bad_bool1 = "enable-rpc=TRUE\n";
    aria2_conf_parse_settings(bad_bool1, strlen(bad_bool1), true, &st);
    assert(!st.rpc_enabled);
    assert(st.has_invalid_option);

    const char *bad_bool2 = "enable-rpc=1\n";
    aria2_conf_parse_settings(bad_bool2, strlen(bad_bool2), true, &st);
    assert(!st.rpc_enabled);
    assert(st.has_invalid_option);

    /* 4. Keys are strictly case-sensitive (Enable-RPC is unknown to aria2). */
    const char *upper_key = "Enable-RPC=true\nRPC-Listen-Port=6801\n";
    aria2_conf_parse_settings(upper_key, strlen(upper_key), true, &st);
    assert(!st.rpc_enabled);
    assert(st.rpc_port == ARIA2_CONF_DEFAULT_RPC_PORT);

    /* 5. Explicit log=, log=-, log-level=, save-session=, input-file= presence flags. */
    const char *presence = "log=\nlog-level=warn\nsave-session=\ninput-file=\n";
    aria2_conf_parse_settings(presence, strlen(presence), true, &st);
    assert(st.has_log_key);
    assert(!st.has_log);
    assert(st.has_log_level);
    assert(st.has_save_session_key);
    assert(st.save_session[0] == '\0');
    assert(st.has_input_file_key);
    assert(st.input_file[0] == '\0');

    /* 6. Long bt-tracker= line (> 4 KB) does not disrupt parsing of subsequent keys. */
    static char big_conf[8192];
    size_t p = (size_t)snprintf(big_conf, sizeof(big_conf), "bt-tracker=");
    for (int i = 0; i < 134; ++i) {
        p += (size_t)snprintf(big_conf + p, sizeof(big_conf) - p, "%sudp://t%d.example.org:6969/announce",
                              i ? "," : "", i);
    }
    p += (size_t)snprintf(big_conf + p, sizeof(big_conf) - p, "\nenable-rpc=true\nrpc-listen-port=6805\n");
    aria2_conf_parse_settings(big_conf, p, true, &st);
    assert(st.rpc_enabled);
    assert(st.rpc_port == 6805);

    /* 7. Oversized invalid boolean/port (> ARIA2_CONF_PATH_MAX) flags has_invalid_option. */
    static char huge_bool[ARIA2_CONF_PATH_MAX + 64];
    size_t hb = (size_t)snprintf(huge_bool, sizeof(huge_bool), "enable-rpc=");
    memset(huge_bool + hb, 'x', ARIA2_CONF_PATH_MAX + 16);
    hb += ARIA2_CONF_PATH_MAX + 16;
    huge_bool[hb++] = '\n';
    huge_bool[hb] = '\0';
    aria2_conf_parse_settings(huge_bool, hb, true, &st);
    assert(st.has_invalid_option);
}

static void test_rpc_secret_overflow_flag(void) {
    Aria2ConfSettings st;
    char buf[ARIA2_CONF_PATH_MAX + 128];

    /* 调用方刻意不 memset：解析器自身所有出口都必须初始化 rpc_secret_overflow。 */
    memset(&st, 0xAA, sizeof(st));
    aria2_conf_parse_settings(NULL, 0, true, &st);
    assert(!st.rpc_secret_overflow);

    /* 255 字节（ARIA2_CONF_SECRET_MAX - 1）完整保留且不置溢出标志。 */
    size_t p = (size_t)snprintf(buf, sizeof(buf), "rpc-secret=");
    memset(buf + p, 'x', ARIA2_CONF_SECRET_MAX - 1);
    p += ARIA2_CONF_SECRET_MAX - 1;
    buf[p] = '\0';
    aria2_conf_parse_settings(buf, p, true, &st);
    assert(strlen(st.rpc_secret) == ARIA2_CONF_SECRET_MAX - 1);
    assert(!st.rpc_secret_overflow);
    assert(!st.has_invalid_option);

    /* 256 字节超长：rpc_secret 清空、rpc_secret_overflow=true，且不污染 has_invalid_option。 */
    buf[p++] = 'x';
    buf[p] = '\0';
    aria2_conf_parse_settings(buf, p, true, &st);
    assert(st.rpc_secret[0] == '\0');
    assert(st.rpc_secret_overflow);
    assert(!st.has_invalid_option);

    /* 后续较短 rpc-secret=short 覆盖必须清除溢出标志并写入新值。 */
    size_t n2 = 11;
    memcpy(buf, "rpc-secret=", 11);
    memset(buf + n2, 'y', 256);
    n2 += 256;
    memcpy(buf + n2, "\nrpc-secret=short\n", 18);
    n2 += 18;
    aria2_conf_parse_settings(buf, n2, true, &st);
    assert(strcmp(st.rpc_secret, "short") == 0);
    assert(!st.rpc_secret_overflow);

    /* 超出 val 缓冲（>ARIA2_CONF_PATH_MAX，走 split_rc < 0 分支）同样标记溢出。 */
    size_t h = (size_t)snprintf(buf, sizeof(buf), "rpc-secret=");
    memset(buf + h, 'z', ARIA2_CONF_PATH_MAX + 32);
    h += ARIA2_CONF_PATH_MAX + 32;
    aria2_conf_parse_settings(buf, h, true, &st);
    assert(st.rpc_secret[0] == '\0');
    assert(st.rpc_secret_overflow);
    assert(!st.has_invalid_option);
}

static void test_conf_line_length_and_bom_and_cr(void) {
    Aria2ConfSettings st;

    /* 行长精确边界：line_len == LIMIT-1 接受；line_len == LIMIT / LIMIT+1 整行跳过。
       第一行先置 enable-rpc=false（17 字节），第二行用行尾空格填充到目标 line_len 再换行。 */
    for (int delta = -1; delta <= 1; ++delta) {
        size_t line_len = (size_t)((long)ARIA2_CONF_LINE_MAX_BYTES + delta);
        size_t cap = line_len + 64;
        char *buf = (char *)malloc(cap);
        assert(buf != NULL);

        memcpy(buf, "enable-rpc=false\n", 17);
        size_t pos = 17;
        memcpy(buf + pos, "enable-rpc=true", 15);
        pos += 15;
        memset(buf + pos, ' ', line_len - 15);
        pos += line_len - 15;
        buf[pos++] = '\n';

        aria2_conf_parse_settings(buf, pos, true, &st);
        if (delta == -1) {
            assert(st.rpc_enabled);           /* LIMIT-1：接受 true，覆盖 false */
        } else {
            assert(!st.rpc_enabled);          /* LIMIT / LIMIT+1：整行跳过，保持 false */
        }
        free(buf);
    }

    /* 非首行行首的 U+FEFF (EF BB BF) 属于键名一部分，不能像首 BOM 一样剥掉。 */
    const char *mid_bom = "enable-rpc=false\n" "\xEF\xBB\xBF" "enable-rpc=true\n"
                          "dir=D:/base\n" "\xEF\xBB\xBF" "dir=D:/hijack\n";
    aria2_conf_parse_settings(mid_bom, strlen(mid_bom), true, &st);
    assert(!st.rpc_enabled);
    assert(strcmp(st.download_dir, "D:/base") == 0);

    /* 文件首 BOM 不剥离：首行 enable-rpc 键名带 BOM 前缀而匹配不到，与上游忽略首键一致。 */
    const char *top_bom = "\xEF\xBB\xBF" "enable-rpc=true\n";
    aria2_conf_parse_settings(top_bom, strlen(top_bom), true, &st);
    assert(!st.rpc_enabled);
    assert(!st.has_invalid_option);

    /* CR-only 换行：上游只按 '\n' 切行，整段是一行，值内嵌 '\r' 使布尔值非法。 */
    const char *cr_only = "enable-rpc=false\renable-rpc=true\r";
    aria2_conf_parse_settings(cr_only, strlen(cr_only), true, &st);
    assert(!st.rpc_enabled);
    assert(st.has_invalid_option);

    /* 混合换行中第一行含裸 CR 粘连：rpc-listen-port 值非纯数字判非法，第二行 dir 正常解析。 */
    const char *mixed = "rpc-listen-port=6801\renable-rpc=false\r\ndir=D:/cr\n";
    aria2_conf_parse_settings(mixed, strlen(mixed), true, &st);
    assert(st.has_invalid_option);
    assert(st.rpc_port == ARIA2_CONF_DEFAULT_RPC_PORT);
    assert(!st.rpc_enabled);
    assert(strcmp(st.download_dir, "D:/cr") == 0);
}

static void test_upstream_bom_secret_port_alignment(void) {
    Aria2ConfSettings st;
    char out[1024];

    /* 首行 BOM + enable-rpc=true：管理器与上游 k2p 一致忽略首行键，不置 invalid。 */
    const char *bom_rpc = "\xEF\xBB\xBF" "enable-rpc=true\nrpc-listen-port=7000\n";
    aria2_conf_parse_settings(bom_rpc, strlen(bom_rpc), true, &st);
    assert(!st.rpc_enabled);
    assert(!st.has_invalid_option);
    assert(st.rpc_port == 7000);

    /* 重写器清除输入 BOM：重写后首行键不再粘 BOM，重新解析与上游一致可识别 enable-rpc。 */
    const char *bom_first_other = "\xEF\xBB\xBF" "enable-rpc=true\r\ndir=D:/d\r\n";
    size_t olen = aria2_update_conf_key_in_memory(bom_first_other, "bt-tracker", "udp://t:1",
                                                  out, sizeof(out));
    assert(olen != (size_t)-1 && olen > 0);
    assert(!aria2_has_utf8_bom(out, olen));
    assert(memcmp(out, "\xEF\xBB\xBF", 3) != 0);
    aria2_conf_parse_settings(out, olen, true, &st);
    assert(st.rpc_enabled);
    assert(!st.has_invalid_option);

    /* BOM 在 # 注释行首行：无害、不误判 invalid，后续行正常解析。 */
    const char *bom_comment = "\xEF\xBB\xBF" "# comment http://ignored.example/announce\n"
                              "# another = ignored\nenable-rpc=true\n";
    aria2_conf_parse_settings(bom_comment, strlen(bom_comment), true, &st);
    assert(st.rpc_enabled);
    assert(!st.has_invalid_option);
    assert(st.download_dir[0] == '\0');

    /* CR-only 输入 has_invalid_option=true；重写输出无裸 CR 行分隔（无 \r\r\n，行尾均为 \r\n）。 */
    const char *cr_only = "enable-rpc=true\rrpc-listen-port=7001\r";
    aria2_conf_parse_settings(cr_only, strlen(cr_only), true, &st);
    assert(st.has_invalid_option);
    assert(!st.rpc_enabled);
    assert(st.rpc_port == ARIA2_CONF_DEFAULT_RPC_PORT);

    olen = aria2_update_conf_key_in_memory(cr_only, "bt-tracker", "udp://t:1", out, sizeof(out));
    assert(olen != (size_t)-1 && olen > 0);
    assert(strstr(out, "\r\r\n") == NULL);
    assert(out[olen - 1] == '\n' && out[olen - 2] == '\r');
    /* 输出中每个 '\n' 前恰有一个 '\r'（行尾恰一个 CRLF），追加的 bt-tracker 独占一行。 */
    for (size_t i = 0; i < olen; ++i) {
        if (out[i] == '\n') {
            assert(i > 0 && out[i - 1] == '\r');
        }
    }
    assert(strstr(out, "\nbt-tracker=udp://t:1\r\n") != NULL);

    /* CR-only 目标键被替换时，残留裸 '\r' 一并规范为合法 EOL，输出不含任何裸 '\r'。 */
    olen = aria2_update_conf_key_in_memory("enable-rpc=true\r", "enable-rpc", "false",
                                           out, sizeof(out));
    assert(olen != (size_t)-1);
    assert(strcmp(out, "enable-rpc=false\r\n") == 0);

    /* CRLF / LF 混合正常解析与重写：各行保留自身 EOL，追加行沿用首个 EOL 风格。 */
    const char *mixed_lf_crlf = "enable-rpc=true\r\nrpc-listen-port=7002\ndir=D:/m\r\n";
    aria2_conf_parse_settings(mixed_lf_crlf, strlen(mixed_lf_crlf), true, &st);
    assert(st.rpc_enabled && st.rpc_port == 7002 && !st.has_invalid_option);
    assert(strcmp(st.download_dir, "D:/m") == 0);
    olen = aria2_update_conf_key_in_memory(mixed_lf_crlf, "bt-tracker", "udp://m:1", out, sizeof(out));
    assert(olen != (size_t)-1);
    assert(strcmp(out, "enable-rpc=true\r\nrpc-listen-port=7002\ndir=D:/m\r\nbt-tracker=udp://m:1\r\n") == 0);

    /* 空 rpc-secret：与 setAllowEmpty(false) 对齐置粘性 invalid，后续好密钥不能救回。 */
    aria2_conf_parse_settings("rpc-secret=\n", strlen("rpc-secret=\n"), true, &st);
    assert(st.has_invalid_option);
    assert(st.rpc_secret[0] == '\0');
    assert(!st.rpc_secret_overflow);

    aria2_conf_parse_settings("rpc-secret=\nrpc-secret=goodtok\n",
                              strlen("rpc-secret=\nrpc-secret=goodtok\n"), true, &st);
    assert(st.has_invalid_option);
    assert(strcmp(st.rpc_secret, "goodtok") == 0);
    assert(!st.rpc_secret_overflow);

    /* 空 rpc-secret 的粘性 invalid 不被后续超长 secret overflow 覆盖或清除。 */
    char bigsec[600];
    const char *sec_prefix = "rpc-secret=\nrpc-secret=";
    size_t sec_pre_len = strlen(sec_prefix);
    memcpy(bigsec, sec_prefix, sec_pre_len);
    memset(bigsec + sec_pre_len, 'k', 256);
    bigsec[sec_pre_len + 256] = '\n';
    aria2_conf_parse_settings(bigsec, sec_pre_len + 256 + 1, true, &st);
    assert(st.has_invalid_option);
    assert(st.rpc_secret_overflow);
    assert(st.rpc_secret[0] == '\0');

    /* rpc-listen-port：1024–65535 合法，支持前导 '+'，非法值保持默认端口且置 invalid。 */
    struct { const char *val; bool ok; int port; } pcases[] = {
        {"1023", false, ARIA2_CONF_DEFAULT_RPC_PORT},
        {"1024", true, 1024},
        {"65535", true, 65535},
        {"65536", false, ARIA2_CONF_DEFAULT_RPC_PORT},
        {"+6800", true, 6800},
        {"-6800", false, ARIA2_CONF_DEFAULT_RPC_PORT},
        {"", false, ARIA2_CONF_DEFAULT_RPC_PORT},
        {"6800x", false, ARIA2_CONF_DEFAULT_RPC_PORT},
        {"80", false, ARIA2_CONF_DEFAULT_RPC_PORT},
        {"0", false, ARIA2_CONF_DEFAULT_RPC_PORT},
        {"99999999999999999999999", false, ARIA2_CONF_DEFAULT_RPC_PORT},
    };
    for (size_t i = 0; i < sizeof(pcases) / sizeof(pcases[0]); ++i) {
        char line[128];
        int n = snprintf(line, sizeof(line), "rpc-listen-port=%s\n", pcases[i].val);
        assert(n > 0);
        aria2_conf_parse_settings(line, (size_t)n, true, &st);
        assert(st.has_invalid_option == !pcases[i].ok);
        assert(st.rpc_port == pcases[i].port);
    }

    /* 端口非法的 invalid 标志同样具有粘性：后续合法端口只更新 rpc_port 不复位 invalid。 */
    aria2_conf_parse_settings("rpc-listen-port=80\nrpc-listen-port=7000\n",
                              strlen("rpc-listen-port=80\nrpc-listen-port=7000\n"), true, &st);
    assert(st.has_invalid_option);
    assert(st.rpc_port == 7000);
}

static void test_parse_settings(void) {
    Aria2ConfSettings st;

    /* Without a conf aria2 is launched with --enable-rpc; with one it must be
       asked for explicitly, exactly like aria2 itself. */
    aria2_conf_parse_settings(NULL, 0, true, &st);
    assert(!st.rpc_enabled);
    assert(st.rpc_port == ARIA2_CONF_DEFAULT_RPC_PORT);
    assert(!st.has_log);

    aria2_conf_parse_settings(NULL, 0, false, &st);
    assert(st.rpc_enabled);

    const char *conf =
        "\xEF\xBB\xBF" "# comment\r\n"
        "dir=D:/Downloads\r\n"
        "log=aria2.log\r\n"
        "input-file=aria2.session\r\n"
        "save-session=sessions/aria2.session\r\n"
        "enable-rpc=true\r\n"
        "rpc-secret=s3cr3t\r\n"
        "rpc-listen-port=6801\r\n";
    aria2_conf_parse_settings(conf, strlen(conf), true, &st);
    assert(st.rpc_enabled);
    assert(!st.rpc_secure);
    assert(st.rpc_port == 6801);
    assert(strcmp(st.rpc_secret, "s3cr3t") == 0);
    assert(st.has_log);
    assert(strcmp(st.log_path, "aria2.log") == 0);
    assert(strcmp(st.download_dir, "D:/Downloads") == 0);
    assert(strcmp(st.input_file, "aria2.session") == 0);
    assert(strcmp(st.save_session, "sessions/aria2.session") == 0);

    /* `log=-` means "no log file" and must not be taken as a path. */
    const char *no_log = "log=-\r\nenable-rpc=false\r\n";
    aria2_conf_parse_settings(no_log, strlen(no_log), true, &st);
    assert(!st.has_log);
    assert(!st.rpc_enabled);

    /* A later empty or `-` value must clear an earlier path (last key wins). */
    const char *clear_paths =
        "log=aria2.log\r\n"
        "log=-\r\n"
        "dir=D:/Downloads\r\n"
        "dir=\r\n"
        "input-file=aria2.session\r\n"
        "input-file=\r\n";
    aria2_conf_parse_settings(clear_paths, strlen(clear_paths), true, &st);
    assert(!st.has_log);
    assert(st.log_path[0] == '\0');
    assert(st.download_dir[0] == '\0');
    assert(st.input_file[0] == '\0');

    const char *clear_log_empty = "log=aria2.log\nlog=\n";
    aria2_conf_parse_settings(clear_log_empty, strlen(clear_log_empty), true, &st);
    assert(!st.has_log);
    assert(st.log_path[0] == '\0');

    /* The last occurrence of a key wins, as it does for aria2. */
    const char *dup = "rpc-listen-port=6801\r\nrpc-listen-port=6900\r\n";
    aria2_conf_parse_settings(dup, strlen(dup), true, &st);
    assert(st.rpc_port == 6900);

    /* An out-of-range or malformed port leaves the default in place. */
    const char *bad_port = "rpc-listen-port=70000\r\n";
    aria2_conf_parse_settings(bad_port, strlen(bad_port), true, &st);
    assert(st.rpc_port == ARIA2_CONF_DEFAULT_RPC_PORT);
    const char *signed_port = "rpc-listen-port=+6801\r\n";
    aria2_conf_parse_settings(signed_port, strlen(signed_port), true, &st);
    assert(st.rpc_port == 6801);
    assert(!st.has_invalid_option);
    const char *spaced_port = "rpc-listen-port=\" 6801\"\r\n";
    aria2_conf_parse_settings(spaced_port, strlen(spaced_port), true, &st);
    assert(st.rpc_port == ARIA2_CONF_DEFAULT_RPC_PORT);

    /*
     * Regression: this used to be parsed with a per-line realloc that freed the
     * block realloc had just consumed (a double free), and the value buffer was
     * a fixed 1024 bytes so any longer line was silently dropped. Two lines that
     * each outgrow the previous buffer exercise the exact growth sequence.
     */
    static char big[8192];
    size_t p = 0;
    p += (size_t)snprintf(big + p, sizeof(big) - p, "rpc-secret=");
    for (int i = 0; i < 200; ++i) p += (size_t)snprintf(big + p, sizeof(big) - p, "s");
    p += (size_t)snprintf(big + p, sizeof(big) - p, "\r\ndir=");
    for (int i = 0; i < 400; ++i) p += (size_t)snprintf(big + p, sizeof(big) - p, "d");
    p += (size_t)snprintf(big + p, sizeof(big) - p, "\r\nenable-rpc=true\r\n");

    aria2_conf_parse_settings(big, p, true, &st);
    assert(strlen(st.rpc_secret) == 200);
    assert(strlen(st.download_dir) == 400);
    assert(st.rpc_enabled);

    /*
     * A value that cannot fit its field is dropped, never truncated: a secret
     * one byte past the buffer would silently authenticate every RPC call with
     * the wrong token, whose only symptom is "graceful shutdown stopped working".
     */
    static char huge[ARIA2_CONF_PATH_MAX + 64];
    size_t hp = (size_t)snprintf(huge, sizeof(huge), "rpc-secret=");
    for (size_t i = 0; i < ARIA2_CONF_SECRET_MAX; ++i) huge[hp++] = 'x';  /* exactly too long */
    huge[hp] = '\0';
    aria2_conf_parse_settings(huge, hp, true, &st);
    assert(st.rpc_secret[0] == '\0');

    /* One byte shorter does fit, and is kept intact. */
    huge[hp - 1] = '\0';
    aria2_conf_parse_settings(huge, hp - 1, true, &st);
    assert(strlen(st.rpc_secret) == ARIA2_CONF_SECRET_MAX - 1);

    /* An oversized value past ARIA2_CONF_PATH_MAX must still override and drop
       an earlier value for the same key (not leave the stale earlier value). */
    static char huge_override[ARIA2_CONF_PATH_MAX * 2 + 256];
    size_t ho = (size_t)snprintf(huge_override, sizeof(huge_override),
                                 "rpc-secret=keep_me_not\nlog=old.log\ndir=D:/dl\nrpc-secret=");
    for (size_t i = 0; i < ARIA2_CONF_PATH_MAX + 32; ++i) huge_override[ho++] = 's';
    ho += (size_t)snprintf(huge_override + ho, sizeof(huge_override) - ho, "\nlog=");
    for (size_t i = 0; i < ARIA2_CONF_PATH_MAX + 32; ++i) huge_override[ho++] = 'l';
    huge_override[ho++] = '\n';
    huge_override[ho] = '\0';
    aria2_conf_parse_settings(huge_override, ho, true, &st);
    assert(st.rpc_secret[0] == '\0');
    assert(!st.has_log);
    assert(st.log_path[0] == '\0');
    assert(strcmp(st.download_dir, "D:/dl") == 0);

    /* Oversized log-level= must also clear an earlier has_log_level (last key wins). */
    size_t ll = (size_t)snprintf(huge_override, sizeof(huge_override), "log-level=warn\nlog-level=");
    for (size_t i = 0; i < ARIA2_CONF_PATH_MAX + 32; ++i) huge_override[ll++] = 'z';
    huge_override[ll++] = '\n';
    huge_override[ll] = '\0';
    aria2_conf_parse_settings(huge_override, ll, true, &st);
    assert(!st.has_log_level);

    /*
     * A NUL byte inside the buffer ends the scan: the caller's read length may
     * exceed the text when the file contains embedded NULs, and everything past
     * one is not configuration. This is also what the old strchr-based parser
     * did implicitly.
     */
    const char nul_mid[] = "enable-rpc=false\0enable-rpc=true";
    aria2_conf_parse_settings(nul_mid, sizeof(nul_mid) - 1, true, &st);
    assert(!st.rpc_enabled);

    /* Lines without a trailing newline at end of file are still parsed. */
    const char *no_eol = "enable-rpc=true";
    aria2_conf_parse_settings(no_eol, strlen(no_eol), true, &st);
    assert(st.rpc_enabled);

    /* An over-long line is skipped whole instead of being half-parsed. */
    static char overlong[ARIA2_CONF_LINE_MAX_BYTES + 64];
    memset(overlong, 'k', sizeof(overlong));
    const char *head = "enable-rpc=false\nenable-rpc=true\n";
    size_t head_len = strlen(head);
    memcpy(overlong, head, head_len);
    aria2_conf_parse_settings(overlong, sizeof(overlong), true, &st);
    assert(st.rpc_enabled);

    /* Exact LIMIT-1 vs LIMIT boundaries are covered in
       test_conf_line_length_and_bom_and_cr() without a short valid prefix
       masking the line length (the old test prepended "enable-rpc=true\n"). */
    assert(ARIA2_CONF_LINE_MAX_BYTES == 65536);
}

static void test_bare_keys_ws_and_rewriter_strip(void) {
    Aria2ConfSettings st;
    char out[1024];

    /* 无 '=' 裸键行：上游 util::divide 返回 stripped 键名与空值 ""，交 handler 处理。 */
    aria2_conf_parse_settings("rpc-listen-port\n", strlen("rpc-listen-port\n"), true, &st);
    assert(st.has_invalid_option);
    assert(st.rpc_port == ARIA2_CONF_DEFAULT_RPC_PORT);

    aria2_conf_parse_settings("rpc-listen-port", strlen("rpc-listen-port"), true, &st);
    assert(st.has_invalid_option);

    aria2_conf_parse_settings("rpc-listen-port\t\r\n", strlen("rpc-listen-port\t\r\n"), true, &st);
    assert(st.has_invalid_option);

    aria2_conf_parse_settings("rpc-secret\n", strlen("rpc-secret\n"), true, &st);
    assert(st.has_invalid_option);
    assert(st.rpc_secret[0] == '\0');

    aria2_conf_parse_settings("rpc-secret=goodtok\nrpc-secret\n",
                              strlen("rpc-secret=goodtok\nrpc-secret\n"), true, &st);
    assert(st.has_invalid_option);
    assert(st.rpc_secret[0] == '\0');

    /* 裸 enable-rpc 与 enable-rpc=（OPT_ARG 空值）均置 true 且不置 invalid。 */
    aria2_conf_parse_settings("enable-rpc\n", strlen("enable-rpc\n"), true, &st);
    assert(st.rpc_enabled && !st.has_invalid_option);

    aria2_conf_parse_settings("enable-rpc=false\nenable-rpc\n",
                              strlen("enable-rpc=false\nenable-rpc\n"), true, &st);
    assert(st.rpc_enabled && !st.has_invalid_option);

    aria2_conf_parse_settings("enable-rpc=\n", strlen("enable-rpc=\n"), true, &st);
    assert(st.rpc_enabled && !st.has_invalid_option);

    aria2_conf_parse_settings("rpc-secure\nrpc-allow-origin-all\n",
                              strlen("rpc-secure\nrpc-allow-origin-all\n"), true, &st);
    assert(st.rpc_secure && st.rpc_allow_origin_all && !st.has_invalid_option);

    /* 空 stripped 键（空行、纯空白行、'=value'）跳过；未知裸键与注释行不误伤。 */
    aria2_conf_parse_settings("\n   \n\t\r \n=value\n   =value2\n unknown-bare \n  #comment enable-rpc=true\n",
                              strlen("\n   \n\t\r \n=value\n   =value2\n unknown-bare \n  #comment enable-rpc=true\n"),
                              true, &st);
    assert(!st.has_invalid_option);
    assert(!st.rpc_enabled);

    /* 端口尾部允许 isspace 全集（\v \f 空格 tab 等），但非空白杂质仍拒绝。 */
    const char *ok_ports[] = {
        "rpc-listen-port=6800\v\n",
        "rpc-listen-port=6800\f\n",
        "rpc-listen-port=6800 \v \f\t\r\n",
        "rpc-listen-port=\v6800\n",
        "rpc-listen-port=+6800\f\n",
    };
    for (size_t i = 0; i < sizeof(ok_ports) / sizeof(ok_ports[0]); ++i) {
        aria2_conf_parse_settings(ok_ports[i], strlen(ok_ports[i]), true, &st);
        assert(!st.has_invalid_option);
        assert(st.rpc_port == 6800);
    }
    aria2_conf_parse_settings("rpc-listen-port=6800\vx\n", strlen("rpc-listen-port=6800\vx\n"), true, &st);
    assert(st.has_invalid_option);
    aria2_conf_parse_settings("rpc-listen-port=6800x\n", strlen("rpc-listen-port=6800x\n"), true, &st);
    assert(st.has_invalid_option);

    /* 重写器键名 strip 与 divide 对齐：键名首尾的 '\r' / '\t' 不再漏判残留旧键。 */
    size_t n1 = aria2_update_conf_key_in_memory("bt-tracker=first\nbt-tracker\r=second\n",
                                                "bt-tracker", "udp://new:80", out, sizeof(out));
    assert(n1 != (size_t)-1);
    assert(strcmp(out, "bt-tracker=udp://new:80\n") == 0);

    size_t n2 = aria2_update_conf_key_in_memory("bt-tracker=first\n\rbt-tracker=second\n",
                                                "bt-tracker", "udp://new:80", out, sizeof(out));
    assert(n2 != (size_t)-1);
    assert(strcmp(out, "bt-tracker=udp://new:80\n") == 0);
    assert(strstr(out, "second") == NULL);

    /* 连续多个 BOM：重写输出开头绝不残留任何 BOM，回读首行键正常识别。 */
    const char *double_bom = "\xEF\xBB\xBF\xEF\xBB\xBF" "bt-tracker=old\nenable-rpc=true\n";
    size_t nb = aria2_update_conf_key_in_memory(double_bom, "bt-tracker", "udp://new:80", out, sizeof(out));
    assert(nb != (size_t)-1 && nb > 0);
    assert(!aria2_has_utf8_bom(out, nb));
    assert(strcmp(out, "bt-tracker=udp://new:80\nenable-rpc=true\n") == 0);
    aria2_conf_parse_settings(out, nb, true, &st);
    assert(st.rpc_enabled && !st.has_invalid_option);

    const char *triple_bom = "\xEF\xBB\xBF\xEF\xBB\xBF\xEF\xBB\xBF" "dir=D:/x\n";
    nb = aria2_update_conf_key_in_memory(triple_bom, "bt-tracker", "udp://new:80", out, sizeof(out));
    assert(nb != (size_t)-1 && !aria2_has_utf8_bom(out, nb));
    assert(strcmp(out, "dir=D:/x\nbt-tracker=udp://new:80\n") == 0);
}

int main(void) {
    test_path_normalization();
    test_fnv1a_64();
    test_tracker_sanitizer_and_conf_updater();
    test_tracker_edge_cases();
    test_conf_updater_edge_cases();
    test_json_escape();
    /* Verify aria2_json_escaped_len matches aria2_json_escape across edge inputs. */
    {
        const char *cases[] = {
            "", "plain_token", "a\"b\\c", "ctrl\x01\x1f\x7fok", "\xE4\xB8\xAD\"\\"
        };
        assert(aria2_json_escaped_len(NULL) == 0);
        for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
            char esc_buf[64];
            size_t got = aria2_json_escape(cases[ci], esc_buf, sizeof(esc_buf));
            assert(got == aria2_json_escaped_len(cases[ci]));
        }
    }
    test_bom_short_buffers();
    test_tracker_dedup_across_growth();
    test_aria2_upstream_semantics();
    test_rpc_secret_overflow_flag();
    test_conf_line_length_and_bom_and_cr();
    test_upstream_bom_secret_port_alignment();
    test_parse_settings();
    test_bare_keys_ws_and_rewriter_strip();
    /* T2-09: 连续多 UTF-8 BOM 前缀不应导致首条 tracker 被丢弃。 */
    {
        const char *multi_bom = "\xEF\xBB\xBF\xEF\xBB\xBFudp://t1.example:80/announce\nhttps://t2.example/a\n";
        char out[256];
        size_t n = aria2_sanitize_trackers(multi_bom, strlen(multi_bom), out, sizeof(out));
        assert(n == 2);
        assert(strcmp(out, "udp://t1.example:80/announce,https://t2.example/a") == 0);
    }
    /* Wave 2: T1-01 扩展/设备盘符根目录保留尾斜杠 & T1-02 纯 CR 换行注释不吞下一行。 */
    {
        char p1[32] = "\\\\?\\C:\\";
        aria2_normalize_win_path(p1);
        assert(strcmp(p1, "\\\\?\\C:\\") == 0);
        char p2[32] = "\\\\.\\D:/";
        aria2_normalize_win_path(p2);
        assert(strcmp(p2, "\\\\.\\D:\\") == 0);
        char p3[32] = "\\\\?\\C:\\dir\\";
        aria2_normalize_win_path(p3);
        assert(strcmp(p3, "\\\\?\\C:\\dir") == 0);

        const char *cr_comment = "# comment\rudp://t1.example:80/announce\r# c2\rhttps://t2.example/a\r";
        char out[256];
        size_t n = aria2_sanitize_trackers(cr_comment, strlen(cr_comment), out, sizeof(out));
        assert(n == 2);
        assert(strcmp(out, "udp://t1.example:80/announce,https://t2.example/a") == 0);
    }
    printf("All Aria2Manager unit tests PASSED.\n");
    return 0;
}
