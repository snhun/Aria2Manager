#ifndef ARIA2_CONF_TEXT_H
#define ARIA2_CONF_TEXT_H

#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Longest single conf line the parser will consider; bounds the line buffer. */
#define ARIA2_CONF_LINE_MAX_BYTES   (64 * 1024)
/* Longest path-like value kept from the file. Matches the converter in
   aria2_proc.c, which refuses anything at or beyond this size. */
#define ARIA2_CONF_PATH_MAX         2048
#define ARIA2_CONF_SECRET_MAX       256
#define ARIA2_CONF_DEFAULT_RPC_PORT 6800
/* Largest aria2.conf that is parsed or rewritten. One limit for both readers:
   the cache and the tracker rewriter used to spell it separately. */
#define ARIA2_CONF_MAX_BYTES        (512 * 1024)

/*
 * The subset of aria2.conf this manager cares about, decoded into plain char
 * strings. Paths stay exactly as written in the file: resolving them against
 * the program folder is an OS concern and belongs to aria2_proc.c, which keeps
 * this parser portable (and therefore unit-testable off Windows).
 */
typedef struct Aria2ConfSettings {
    bool rpc_enabled;
    bool rpc_secure;
    int  rpc_port;
    char rpc_secret[ARIA2_CONF_SECRET_MAX];
    bool has_log;                             /* the file declared a log target */
    char log_path[ARIA2_CONF_PATH_MAX];       /* as written, may be relative */
    char download_dir[ARIA2_CONF_PATH_MAX];
    char input_file[ARIA2_CONF_PATH_MAX];
} Aria2ConfSettings;

/*
 * Scan `len` bytes of aria2.conf text into `out`. `conf_exists` only decides the
 * defaults: without a file aria2 is launched with --enable-rpc, so RPC counts as
 * enabled; with one it must be asked for explicitly, as aria2 itself requires.
 *
 * Later occurrences of a key win, a value that does not fit its field is dropped
 * rather than truncated (a half path or half secret silently misbehaves), and a
 * line longer than ARIA2_CONF_LINE_MAX_BYTES is skipped whole.
 */
void aria2_conf_parse_settings(const char *text, size_t len, bool conf_exists,
                               Aria2ConfSettings *out);

/* Normalize a decoded Windows path (slashes, drive prefix, quotes, UNC). */
void aria2_normalize_win_path(char *path);

/*
 * Split one aria2.conf line into its trimmed key and value.
 * Skips a UTF-8 BOM, surrounding blanks, a trailing CR/LF and one pair of
 * wrapping double quotes. Returns false for blank/comment/malformed lines.
 */
bool aria2_conf_split_line(const char *line, char *out_key, size_t key_cap,
                           char *out_val, size_t val_cap);

/*
 * Same, for a line that is not NUL-terminated (a slice of a larger buffer).
 * The input is never written to, so callers can parse a whole file in place.
 */
bool aria2_conf_split_line_n(const char *line, size_t line_len,
                             char *out_key, size_t key_cap,
                             char *out_val, size_t val_cap);

/* Case-insensitive, exact-length comparison of two aria2.conf keys. */
bool aria2_conf_key_equals(const char *key, const char *name);

/* Sanitize a raw tracker list into a clean comma-separated string. */
size_t aria2_sanitize_trackers(const char *raw, size_t raw_len, char *out_buf, size_t out_cap);

/* Update or insert `key=new_value` in an aria2.conf text buffer. */
size_t aria2_update_conf_key_in_memory(const char *conf_text, const char *key,
                                       const char *new_value, char *out_buf, size_t out_cap);

/* Escape a UTF-8 string for safe embedding inside a JSON double-quoted string literal. */
size_t aria2_json_escape(const char *src, char *dst, size_t dst_cap);

#ifdef __cplusplus
}
#endif

#endif /* ARIA2_CONF_TEXT_H */
