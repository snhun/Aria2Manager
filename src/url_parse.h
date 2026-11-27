#ifndef ARIA2_URL_PARSE_H
#define ARIA2_URL_PARSE_H

#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum Aria2UrlAction {
    ARIA2_ACTION_NONE = 0,
    ARIA2_ACTION_START,
    ARIA2_ACTION_BROWSE,
    ARIA2_ACTION_OPEN
} Aria2UrlAction;

typedef struct Aria2UrlCommand {
    Aria2UrlAction action;
    char target_utf8[4096]; /* Decoded, normalized Windows path (UTF-8) */
} Aria2UrlCommand;

/* Parse an aria2:// URL (UTF-8) into an Aria2UrlCommand. */
bool aria2_parse_url_utf8(const char *url, Aria2UrlCommand *out_cmd);

/* Decode percent-encoded UTF-8 string into dst (NUL-terminated). */
size_t aria2_percent_decode(const char *src, size_t src_len, char *dst, size_t dst_cap, bool query_mode);

/* Normalize a decoded Windows path (slashes, drive prefix, quotes, UNC). */
void aria2_normalize_win_path(char *path);

/*
 * Split one aria2.conf line into its trimmed key and value.
 * Skips a UTF-8 BOM, surrounding blanks, a trailing CR/LF and one pair of
 * wrapping double quotes. Returns false for blank/comment/malformed lines.
 */
bool aria2_conf_split_line(const char *line, char *out_key, size_t key_cap,
                           char *out_val, size_t val_cap);

/* Parse a key=value line from aria2.conf and copy the value of `target_key`. */
bool aria2_parse_conf_line(const char *line, const char *target_key, char *out_val, size_t out_cap);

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

#endif /* ARIA2_URL_PARSE_H */
