#include "../src/conf_text.h"

/* Keep assert() active even when the compiler is invoked with -DNDEBUG. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static void test_conf_splitter(void) {
    char key[64];
    char val[256];

    assert(aria2_conf_split_line("  bt-tracker = udp://a:80/announce \r\n", key, sizeof(key), val, sizeof(val)));
    assert(strcmp(key, "bt-tracker") == 0);
    assert(strcmp(val, "udp://a:80/announce") == 0);

    assert(aria2_conf_split_line("log=\"C:\\My Logs\\aria2.log\"", key, sizeof(key), val, sizeof(val)));
    assert(strcmp(key, "log") == 0);
    assert(strcmp(val, "C:\\My Logs\\aria2.log") == 0);

    /* Empty values are legal; blank, comment and key-less lines are not. */
    assert(aria2_conf_split_line("bt-tracker=", key, sizeof(key), val, sizeof(val)));
    assert(strcmp(key, "bt-tracker") == 0);
    assert(val[0] == '\0');

    /* A UTF-8 BOM at the start of a line is skipped, values keep their case. */
    assert(aria2_conf_split_line("\xEF\xBB\xBF" "rpc-listen-port=6801\r\n", key, sizeof(key), val, sizeof(val)));
    assert(strcmp(key, "rpc-listen-port") == 0);
    assert(strcmp(val, "6801") == 0);

    assert(!aria2_conf_split_line("   \t\r\n", key, sizeof(key), val, sizeof(val)));
    assert(!aria2_conf_split_line("   # dir=C:/x", key, sizeof(key), val, sizeof(val)));
    assert(!aria2_conf_split_line("no-equals-sign", key, sizeof(key), val, sizeof(val)));
    assert(!aria2_conf_split_line("=value-without-key", key, sizeof(key), val, sizeof(val)));

    /* Values that do not fit are refused, keys that do not fit likewise. */
    char tiny_key[4];
    assert(!aria2_conf_split_line("enable-rpc=true", tiny_key, sizeof(tiny_key), val, sizeof(val)));
    char tiny_val[4];
    assert(!aria2_conf_split_line("dir=C:/Downloads", key, sizeof(key), tiny_val, sizeof(tiny_val)));

    /* A single pair of wrapping quotes is stripped, inner quotes are kept. */
    assert(aria2_conf_split_line("dir=\"C:/a b\"", key, sizeof(key), val, sizeof(val)));
    assert(strcmp(val, "C:/a b") == 0);
    assert(aria2_conf_split_line("dir=\"\"quoted\"\"", key, sizeof(key), val, sizeof(val)));
    assert(strcmp(val, "\"quoted\"") == 0);
}

static void test_conf_key_equals(void) {
    assert(aria2_conf_key_equals("dir", "dir"));
    assert(aria2_conf_key_equals("DIR", "dir"));
    assert(aria2_conf_key_equals("Rpc-Listen-Port", "rpc-listen-port"));

    /* Length must match exactly: no prefix or suffix matches. */
    assert(!aria2_conf_key_equals("directory", "dir"));
    assert(!aria2_conf_key_equals("dir-extra", "dir"));
    assert(!aria2_conf_key_equals("di", "dir"));
    assert(!aria2_conf_key_equals("", "dir"));
    assert(!aria2_conf_key_equals("dir", ""));
    assert(aria2_conf_key_equals("", ""));
    assert(!aria2_conf_key_equals(NULL, "dir"));
    assert(!aria2_conf_key_equals("dir", NULL));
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
    assert(strcmp(out, "\xEF\xBB\xBF" "bt-tracker=udp://new:80\r\ndir=D:/Downloads\r\n") == 0);

    const char *conf_bom_only = "\xEF\xBB\xBF";
    size_t len4 = aria2_update_conf_key_in_memory(conf_bom_only, "bt-tracker", "udp://new:80", out, sizeof(out));
    assert(len4 != (size_t)-1);
    assert(strcmp(out, "\xEF\xBB\xBF" "bt-tracker=udp://new:80\r\n") == 0);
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

    strcpy(buf, "\"D:\\Quoted Path\\file.bin\"");
    aria2_normalize_win_path(buf);
    assert(strcmp(buf, "D:\\Quoted Path\\file.bin") == 0);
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

    /* A too-small output buffer reports -1 instead of overflowing. */
    char tiny[8];
    len = aria2_update_conf_key_in_memory(conf, "bt-tracker", "udp://a:80", tiny, sizeof(tiny));
    assert(len == (size_t)-1);
}

static void test_json_escape(void) {
    char esc[128];
    assert(aria2_json_escape("my\"sec\\ret\n\x7F!", esc, sizeof(esc)) != (size_t)-1);
    assert(strcmp(esc, "my\\\"sec\\\\ret!") == 0);

    /* Control characters are dropped, not emitted raw. */
    assert(aria2_json_escape("\x01\x02ok", esc, sizeof(esc)) == 2);
    assert(strcmp(esc, "ok") == 0);

    /* Insufficient space reports -1 and still NUL-terminates. */
    char tiny[4];
    assert(aria2_json_escape("abcdef", tiny, sizeof(tiny)) == (size_t)-1);
    assert(tiny[3] == '\0');
}

static void test_bom_short_buffers(void) {
    char out[512];
    char key[64];
    char val[256];

    /*
     * Every BOM-aware entry point must tolerate inputs shorter than a BOM
     * without reading past the buffer. The C-string callers rely on the
     * short-circuited length test, the raw-buffer caller gets the real length.
     */
    char empty[1] = { '\0' };
    assert(aria2_update_conf_key_in_memory(empty, "bt-tracker", "udp://a:80", out, sizeof(out)) != (size_t)-1);
    assert(strcmp(out, "bt-tracker=udp://a:80\r\n") == 0);

    char one_byte[2] = { (char)0xEF, '\0' };
    assert(aria2_update_conf_key_in_memory(one_byte, "bt-tracker", "udp://a:80", out, sizeof(out)) != (size_t)-1);
    assert((unsigned char)out[0] == 0xEF);
    assert(strstr(out, "bt-tracker=udp://a:80") != NULL);

    char two_bytes[3] = { (char)0xEF, (char)0xBB, '\0' };
    assert(aria2_update_conf_key_in_memory(two_bytes, "bt-tracker", "udp://a:80", out, sizeof(out)) != (size_t)-1);
    assert((unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB);

    /* A complete BOM is still recognised and preserved exactly once. */
    assert(aria2_update_conf_key_in_memory("\xEF\xBB\xBF" "dir=D:/x\r\n", "bt-tracker", "udp://a:80",
                                           out, sizeof(out)) != (size_t)-1);
    assert(strcmp(out, "\xEF\xBB\xBF" "dir=D:/x\r\nbt-tracker=udp://a:80\r\n") == 0);

    /* The per-line splitter follows the same rule. */
    assert(!aria2_conf_split_line("", key, sizeof(key), val, sizeof(val)));
    assert(!aria2_conf_split_line("\xEF", key, sizeof(key), val, sizeof(val)));
    assert(!aria2_conf_split_line("\xEF\xBB", key, sizeof(key), val, sizeof(val)));
    assert(aria2_conf_split_line("\xEF\xBB\xBF" "dir=D:/x", key, sizeof(key), val, sizeof(val)));
    assert(strcmp(key, "dir") == 0 && strcmp(val, "D:/x") == 0);

    /* And the tracker sanitiser, which is the only length-based caller. */
    assert(aria2_sanitize_trackers("\xEF", 1, out, sizeof(out)) == 0);
    assert(aria2_sanitize_trackers("\xEF\xBB", 2, out, sizeof(out)) == 0);
    assert(aria2_sanitize_trackers("\xEF\xBB\xBF" "udp://a.example:80/x", 22, out, sizeof(out)) == 1);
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

    size_t pos = 0;
    for (size_t i = 0; i < unique; ++i) {
        pos += (size_t)snprintf(raw + pos, cap - pos, "udp://t%zu.example.org:6969/announce\n", i);
    }
    /* A second pass of every entry: all of these must be recognised as dups. */
    for (size_t i = 0; i < unique; ++i) {
        pos += (size_t)snprintf(raw + pos, cap - pos, "udp://t%zu.example.org:6969/announce\n", i);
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

static void test_long_values(void) {
    /*
     * The parser used to hand the splitter a fixed 1024 byte value buffer. The
     * splitter refuses values that do not fit (it never truncates), so every
     * line longer than that was silently ignored - a realistic `bt-tracker=`
     * list is already several KB. The buffer is now sized per line; this pins
     * the contract the parser relies on.
     */
    static char line[8192];
    static char val[8192];
    char key[64];

    size_t p = 0;
    p += (size_t)snprintf(line + p, sizeof(line) - p, "bt-tracker=");
    for (int i = 0; i < 134; ++i) {
        p += (size_t)snprintf(line + p, sizeof(line) - p, "%sudp://t%d.example.org:6969/announce",
                              i ? "," : "", i);
    }
    assert(p > 4096);
    assert(aria2_conf_split_line(line, key, sizeof(key), val, sizeof(val)));
    assert(strcmp(key, "bt-tracker") == 0);
    assert(strlen(val) == p - strlen("bt-tracker="));

    /* A buffer that is genuinely too small must still be refused, not clipped. */
    char tiny[64];
    assert(!aria2_conf_split_line(line, key, sizeof(key), tiny, sizeof(tiny)));
}

int main(void) {
    test_path_normalization();
    test_conf_splitter();
    test_conf_key_equals();
    test_tracker_sanitizer_and_conf_updater();
    test_tracker_edge_cases();
    test_conf_updater_edge_cases();
    test_json_escape();
    test_bom_short_buffers();
    test_tracker_dedup_across_growth();
    test_long_values();
    printf("All Aria2Manager unit tests PASSED.\n");
    return 0;
}
