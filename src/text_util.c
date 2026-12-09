#include "text_util.h"

#include <stdio.h>

/*
 * Bounded wide formatting. The product targets Windows, where _snwprintf is the
 * CRT's own bounded formatter; the tests build on a POSIX host, where the
 * equivalent is swprintf. Wrapping it here keeps one spelling in the helpers
 * below and keeps the Windows binary on the same CRT entry points it already
 * used (swprintf would drag in the whole wide-printf machinery).
 */
#ifdef _WIN32
#define TEXT_UTIL_SNWPRINTF _snwprintf
#else
#define TEXT_UTIL_SNWPRINTF swprintf
#endif

/*
 * Pure helpers for the log window. Nothing here touches Win32, so the unit
 * tests can exercise the exact code the product runs - a re-implementation in
 * the test would only prove the test agrees with itself.
 */

size_t log_trim_head_to_budget(const wchar_t **text, size_t *len, size_t budget) {
    if (!text || !len) return 0;

    const wchar_t *base = *text;
    const size_t total = *len;
    if (total == 0) return 1;
    if (!base) {
        *len = 0;
        return 0;
    }
    size_t lines = 1;

    for (size_t i = 0; i < total; ++i) {
        if (base[i] == L'\n') lines++;
    }

    /*
     * `cut` advances one line at a time and `lines` is decremented with it, so
     * the fit test never needs to recount. The loop stops at the first position
     * where the remainder fits, which is the smallest amount of text that
     * satisfies the budget.
     */
    size_t cut = 0;
    while (cut < total) {
        const size_t kept = total - cut;
        if (kept + lines * LOG_LINE_OVERHEAD_W + 1 <= budget) break;

        /*
         * Scanned as wide characters on purpose. memchr() matches the single
         * byte 0x0A, which on little-endian also occurs inside every UTF-16
         * unit of the form 0x??0A - U+4E0A '上' and U+300A '《' are two that
         * appear all over a Chinese log. A hit there cut the text in the middle
         * of a line and decremented the line counter for a character that is
         * not a line break; once the counter ran past zero it wrapped to
         * SIZE_MAX, the fit test could never pass again, and the whole chunk -
         * the newest lines - was discarded instead of trimmed.
         */
        const wchar_t *nl = NULL;
        for (const wchar_t *q = base + cut; q < base + total; ++q) {
            if (*q == L'\n') {
                nl = q;
                break;
            }
        }
        if (!nl) {
            /* One over-long line with no break: nothing whole can be kept. */
            cut = total;
            break;
        }
        cut = (size_t)(nl - base) + 1;
        lines--;
    }

    *text = base + cut;
    *len = total - cut;
    return lines;
}

size_t log_trim_incomplete_utf8_tail(const char *buf, size_t len) {
    /*
     * No length shortcut here: a two-byte buffer can perfectly well end in the
     * middle of a sequence ("a" + a lead byte), and the old `len <= 3` guard
     * let exactly that through. Only an empty buffer has nothing to inspect.
     */
    if (!buf || len == 0) return 0;

    size_t back = 0;
    while (back < 3 && back < len) {
        unsigned char c = (unsigned char)buf[len - 1 - back];
        if ((c & 0x80) == 0) {
            return len;   /* ASCII: the buffer ends on a boundary */
        }
        if ((c & 0xC0) != 0x80) {
            /* A lead byte (RFC 3629): how long a sequence does it start? */
            size_t expected = 1;
            if (c >= 0xC2 && c <= 0xDF) expected = 2;
            else if (c >= 0xE0 && c <= 0xEF) expected = 3;
            else if (c >= 0xF0 && c <= 0xF4) expected = 4;
            else return len;   /* overlong (0xC0-0xC1) or >U+10FFFF (0xF5-0xFF): invalid lead */

            size_t actual = back + 1;   /* continuation bytes seen + the lead */
            return (actual < expected) ? (len - actual) : len;
        }
        back++;
    }
    return len;
}

size_t log_format_line_prefix(wchar_t *dst, unsigned int line_num) {
    if (!dst) return 0;

    wchar_t digits[LOG_PREFIX_MAX_DIGITS];
    int n = 0;
    unsigned int v = line_num;

    do {
        digits[n++] = (wchar_t)(L'0' + (v % 10U));
        v /= 10U;
    } while (v != 0U && n < LOG_PREFIX_MAX_DIGITS);
    while (n < 4) {
        digits[n++] = L'0';
    }

    size_t o = 0;
    dst[o++] = L'[';
    while (n > 0) {
        dst[o++] = digits[--n];
    }
    dst[o++] = L']';
    dst[o++] = L' ';
    dst[o] = L'\0';
    return o;
}

void log_format_bytes(wchar_t *buf, size_t cap, uint64_t bytes) {
    if (!buf || cap == 0) return;
    if (bytes < 1024ULL) {
        TEXT_UTIL_SNWPRINTF(buf, cap, L"%llu B", (unsigned long long)bytes);
    } else if (bytes < 1024ULL * 1024ULL) {
        TEXT_UTIL_SNWPRINTF(buf, cap, L"%llu.%llu KB",
                   (unsigned long long)(bytes / 1024ULL),
                   (unsigned long long)((bytes % 1024ULL) * 10ULL / 1024ULL));
    } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
        TEXT_UTIL_SNWPRINTF(buf, cap, L"%llu.%llu MB",
                   (unsigned long long)(bytes / (1024ULL * 1024ULL)),
                   (unsigned long long)((bytes >> 10) % 1024ULL * 10ULL / 1024ULL));
    } else {
        TEXT_UTIL_SNWPRINTF(buf, cap, L"%llu.%llu GB",
                   (unsigned long long)(bytes / (1024ULL * 1024ULL * 1024ULL)),
                   (unsigned long long)((bytes >> 20) % 1024ULL * 10ULL / 1024ULL));
    }
    buf[cap - 1] = L'\0';
}
