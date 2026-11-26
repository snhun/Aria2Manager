#include "../src/url_parse.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_start_urls(void) {
    Aria2UrlCommand cmd;

    assert(aria2_parse_url_utf8("aria2://start", &cmd));
    assert(cmd.action == ARIA2_ACTION_START);

    assert(aria2_parse_url_utf8("ARIA2://START/", &cmd));
    assert(cmd.action == ARIA2_ACTION_START);

    assert(aria2_parse_url_utf8("\"aria2://start\"", &cmd));
    assert(cmd.action == ARIA2_ACTION_START);

    assert(aria2_parse_url_utf8("  aria2://start  ", &cmd));
    assert(cmd.action == ARIA2_ACTION_START);

    assert(aria2_parse_url_utf8("aria2://start#top", &cmd));
    assert(cmd.action == ARIA2_ACTION_START);
}

static void test_browse_urls(void) {
    Aria2UrlCommand cmd;

    assert(aria2_parse_url_utf8(
        "aria2://browse/D:/Downloads/My%20Folder/%E6%B5%8B%E8%AF%95%E6%96%87%E4%BB%B6.zip",
        &cmd));
    assert(cmd.action == ARIA2_ACTION_BROWSE);
    assert(strcmp(cmd.target_utf8, "D:\\Downloads\\My Folder\\\xE6\xB5\x8B\xE8\xAF\x95\xE6\x96\x87\xE4\xBB\xB6.zip") == 0);

    assert(aria2_parse_url_utf8("aria2://browse//C%3A/Users/Test/a+b.iso", &cmd));
    assert(cmd.action == ARIA2_ACTION_BROWSE);
    assert(strcmp(cmd.target_utf8, "C:\\Users\\Test\\a+b.iso") == 0);

    assert(aria2_parse_url_utf8("aria2://browse///C:/Users/Test/file.iso#section", &cmd));
    assert(cmd.action == ARIA2_ACTION_BROWSE);
    assert(strcmp(cmd.target_utf8, "C:\\Users\\Test\\file.iso") == 0);

    assert(aria2_parse_url_utf8("aria2://browse?path=E%3A%5CVideo%20Files%5Cclip.mp4#frag", &cmd));
    assert(cmd.action == ARIA2_ACTION_BROWSE);
    assert(strcmp(cmd.target_utf8, "E:\\Video Files\\clip.mp4") == 0);

    assert(aria2_parse_url_utf8("aria2://browse/%5C%5CNAS%5CShare%5Cmovie.mkv", &cmd));
    assert(cmd.action == ARIA2_ACTION_BROWSE);
    assert(strcmp(cmd.target_utf8, "\\\\NAS\\Share\\movie.mkv") == 0);

    /* Triple leading backslash UNC must fold cleanly to \\NAS\Share\file */
    assert(aria2_parse_url_utf8("aria2://browse/%5C%5C%5CNAS%5CShare%5Cmovie.mkv", &cmd));
    assert(cmd.action == ARIA2_ACTION_BROWSE);
    assert(strcmp(cmd.target_utf8, "\\\\NAS\\Share\\movie.mkv") == 0);

    char long_url[1024];
    strcpy(long_url, "aria2://browse/C:/");
    for (int i = 0; i < 30; ++i) {
        strcat(long_url, "subdir_12345/");
    }
    strcat(long_url, "final.bin");
    assert(aria2_parse_url_utf8(long_url, &cmd));
    assert(cmd.action == ARIA2_ACTION_BROWSE);
    assert(strlen(cmd.target_utf8) > 300);
}

static void test_open_and_security_rejection(void) {
    Aria2UrlCommand cmd;

    assert(aria2_parse_url_utf8("aria2://open/C:/Downloads/readme.pdf", &cmd));
    assert(cmd.action == ARIA2_ACTION_OPEN);
    assert(strcmp(cmd.target_utf8, "C:\\Downloads\\readme.pdf") == 0);

    assert(!aria2_parse_url_utf8("http://example.com", &cmd));
    assert(!aria2_parse_url_utf8("aria2://browse/", &cmd));
    assert(!aria2_parse_url_utf8("aria2://unknown/test", &cmd));
    assert(!aria2_parse_url_utf8("aria2://open/C:/evil.exe%00.txt", &cmd));
    /* Reject relative paths, drive-relative paths, traversal, device namespaces, control chars */
    assert(!aria2_parse_url_utf8("aria2://open/aria2c.exe", &cmd));
    assert(!aria2_parse_url_utf8("aria2://open/C:relative.exe", &cmd));
    assert(!aria2_parse_url_utf8("aria2://open/C:/Downloads/../../Windows/System32/calc.exe", &cmd));
    assert(!aria2_parse_url_utf8("aria2://browse/%5C%5C.%5CPhysicalDrive0", &cmd));
    assert(!aria2_parse_url_utf8("aria2://browse/%5C%5C%3F%5CC%3A%5CWindows", &cmd));
    assert(!aria2_parse_url_utf8("aria2://browse/%5C%5CNAS", &cmd));
    assert(!aria2_parse_url_utf8("aria2://open/C:/Downloads/bad%0Aname.txt", &cmd));
}

static void test_conf_parser(void) {
    char val[256];

    assert(aria2_parse_conf_line("dir=D:/Downloads/Aria2\r\n", "dir", val, sizeof(val)));
    assert(strcmp(val, "D:/Downloads/Aria2") == 0);

    assert(aria2_parse_conf_line("  DIR = \"C:\\My Downloads\"  \n", "dir", val, sizeof(val)));
    assert(strcmp(val, "C:\\My Downloads") == 0);

    assert(aria2_parse_conf_line("\xEF\xBB\xBF" "rpc-listen-port=6801\r\n", "rpc-listen-port", val, sizeof(val)));
    assert(strcmp(val, "6801") == 0);

    assert(!aria2_parse_conf_line("# dir=C:/Ignored", "dir", val, sizeof(val)));
    assert(!aria2_parse_conf_line("max-concurrent-downloads=5", "dir", val, sizeof(val)));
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

static void test_json_escape(void) {
    char esc[128];
    assert(aria2_json_escape("my\"sec\\ret\n\x7F!", esc, sizeof(esc)) != (size_t)-1);
    assert(strcmp(esc, "my\\\"sec\\\\ret!") == 0);
}

int main(void) {
    test_start_urls();
    test_browse_urls();
    test_open_and_security_rejection();
    test_conf_parser();
    test_tracker_sanitizer_and_conf_updater();
    test_json_escape();
    printf("All Aria2Manager unit tests PASSED.\n");
    return 0;
}
