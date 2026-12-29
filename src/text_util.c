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
        if (budget > kept && lines <= (budget - 1 - kept) / LOG_LINE_OVERHEAD_W) break;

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

static size_t utf8_lead_expected_len(unsigned char c) {
    if (c >= 0xC2 && c <= 0xDF) return 2;
    if (c >= 0xE0 && c <= 0xEF) return 3;
    if (c >= 0xF0 && c <= 0xF4) return 4;
    return 0;   /* continuation byte, C0/C1 overlong lead, or F5..FF above U+10FFFF */
}

static bool utf8_first_cont_valid(unsigned char lead, unsigned char b1) {
    if ((b1 & 0xC0) != 0x80) return false;
    if (lead == 0xE0 && b1 < 0xA0) return false;   /* overlong 3-byte */
    if (lead == 0xED && b1 > 0x9F) return false;   /* UTF-8 encoded surrogate U+D800..DFFF */
    if (lead == 0xF0 && b1 < 0x90) return false;   /* overlong 4-byte */
    if (lead == 0xF4 && b1 > 0x8F) return false;   /* above U+10FFFF */
    return true;
}

size_t log_trim_incomplete_utf8_tail(const char *buf, size_t len) {
    if (!buf || len == 0) return 0;

    /*
     * Walk back over the trailing run of continuation bytes to the byte that
     * starts the last (possibly partial or invalid) sequence. UTF-8 sequences
     * are at most 4 bytes long, so a lead followed by more than its expected
     * number of continuations simply has stray continuation bytes after a
     * complete sequence - never trim that complete sequence itself.
     */
    size_t run_start = len;
    while (run_start > 0 && (((unsigned char)buf[run_start - 1]) & 0xC0) == 0x80) {
        run_start--;
    }

    if (run_start == len) {
        /* Ends on a non-continuation byte: ASCII is complete; a lone non-ASCII
           byte at the end is either an incomplete lead or an invalid byte. */
        unsigned char last = (unsigned char)buf[len - 1];
        return (last < 0x80) ? len : (len - 1);
    }
    if (run_start == 0) {
        /* Nothing but continuation bytes: no complete character at all. */
        return 0;
    }

    const size_t lead_idx = run_start - 1;
    const unsigned char lead = (unsigned char)buf[lead_idx];
    if (lead < 0x80) {
        /* Complete ASCII character followed only by stray continuation bytes. */
        return run_start;
    }

    const size_t expected = utf8_lead_expected_len(lead);
    if (expected == 0) {
        return lead_idx;   /* Invalid lead before trailing continuation run */
    }
    if (len - lead_idx < expected) {
        /* Valid lead but too few bytes for the sequence: incomplete tail. */
        return lead_idx;
    }

    /* All bytes in [run_start, len) are continuations; verify the sequence's
       first-continuation range constraints (E0/ED/F0/F4) and continuation bits. */
    for (size_t k = 1; k < expected; ++k) {
        unsigned char b = (unsigned char)buf[lead_idx + k];
        if (k == 1) {
            if (!utf8_first_cont_valid(lead, b)) return lead_idx;
        } else if ((b & 0xC0) != 0x80) {
            return lead_idx;
        }
    }
    /* Complete valid sequence; drop only stray continuations after it. */
    return lead_idx + expected;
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
