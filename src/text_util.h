#ifndef ARIA2_TEXT_UTIL_H
#define ARIA2_TEXT_UTIL_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure text helpers shared by the log window.
 *
 * They live in their own module for one reason: they are the part of the log
 * viewer that can be wrong without being obvious. A truncation or an off-by-one
 * here shows up as "the newest lines vanished" or a corrupted tail, which is
 * exactly what a unit test should catch - and it can only be tested off Windows
 * if it does not drag the window procedure along.
 */

/*
 * Worst-case per-line growth when a chunk is rendered: format_line_prefix emits
 * '[' + at most LOG_PREFIX_MAX_DIGITS digits + ']' + ' ', and a bare LF becomes
 * CRLF for one more character. LOG_LINE_OVERHEAD_W is derived from
 * LOG_PREFIX_MAX_DIGITS so the two cannot drift apart; under-sizing it would
 * let the render buffer overflow.
 */
#define LOG_PREFIX_MAX_DIGITS   10
#define LOG_LINE_OVERHEAD_W     (LOG_PREFIX_MAX_DIGITS + 4)

/*
 * Drop whole leading lines until the text plus its per-line decoration fits
 * `budget` characters. Callers pass text that starts at a line boundary, so the
 * result never splits a codepoint or a line.
 *
 * Linear in the chunk: the line count and the trim position advance together.
 * Rescanning from the start for every dropped line (an earlier shape) was
 * O(lines^2) over a 64 KB chunk.
 *
 * Returns the number of lines left (1 + the '\n' count of the kept text), the
 * figure the caller sizes its render buffer with, so it need not recount.
 */
size_t log_trim_head_to_budget(const wchar_t **text, size_t *len, size_t budget);

/*
 * Trim a UTF-8 log chunk tail so it does not end in the middle of a codepoint
 * or with trailing malformed bytes (stray continuation runs, overlong forms,
 * UTF-8-encoded surrogates, or sequences above U+10FFFF).
 * Only the tail is inspected and trimmed: interior bytes and complete valid
 * trailing codepoints are never dropped. For a well-formed UTF-8 prefix followed
 * by the first k (1 <= k < L) bytes of an L-byte codepoint, returns exactly the
 * prefix length; for a buffer ending in a complete codepoint, returns `len`.
 * Returns the usable length (never larger than `len`).
 */
size_t log_trim_incomplete_utf8_tail(const char *buf, size_t len);

/*
 * Format "[0001] " into `dst`, which must hold at least
 * LOG_LINE_OVERHEAD_W + 1 wide characters. Returns the number of characters
 * written, excluding the terminator.
 */
size_t log_format_line_prefix(wchar_t *dst, unsigned int line_num);

/*
 * Format a byte count as "12.3 MB" into `buf`. Always NUL-terminates.
 */
void log_format_bytes(wchar_t *buf, size_t cap, uint64_t bytes);

#ifdef __cplusplus
}
#endif

#endif /* ARIA2_TEXT_UTIL_H */
