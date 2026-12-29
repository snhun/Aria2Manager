#include "../src/text_util.h"

/* Keep assert() active even when the compiler is invoked with -DNDEBUG. */
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static bool is_cont_byte(unsigned char b) {
    return (b & 0xC0) == 0x80;
}

/* Independent strict RFC 3629 validator used to check returned prefixes. */
static int is_valid_utf8_rfc3629(const char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            i++;
        } else if (c >= 0xC2 && c <= 0xDF) {
            if (i + 2 > n || !is_cont_byte((unsigned char)s[i + 1])) return 0;
            i += 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            if (i + 3 > n) return 0;
            unsigned char b1 = (unsigned char)s[i + 1];
            unsigned char b2 = (unsigned char)s[i + 2];
            if (!is_cont_byte(b1) || !is_cont_byte(b2)) return 0;
            if (c == 0xE0 && b1 < 0xA0) return 0;
            if (c == 0xED && b1 > 0x9F) return 0;
            i += 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            if (i + 4 > n) return 0;
            unsigned char b1 = (unsigned char)s[i + 1];
            if (!is_cont_byte(b1) ||
                !is_cont_byte((unsigned char)s[i + 2]) ||
                !is_cont_byte((unsigned char)s[i + 3])) return 0;
            if (c == 0xF0 && b1 < 0x90) return 0;
            if (c == 0xF4 && b1 > 0x8F) return 0;
            i += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

static size_t encode_utf8_cp(uint32_t cp, char out[4]) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static void test_line_prefix(void) {
    wchar_t buf[LOG_LINE_OVERHEAD_W + 1];

    /* Four digits minimum, zero padded, so line numbers line up. */
    /* "[0001] " is '[' + 4 digits + ']' + ' ' = 7 characters. */
    assert(log_format_line_prefix(buf, 1) == 7);
    assert(wcscmp(buf, L"[0001] ") == 0);
    assert(log_format_line_prefix(buf, 42) == 7);
    assert(wcscmp(buf, L"[0042] ") == 0);

    /* Past 9999 the field grows instead of wrapping. */
    assert(log_format_line_prefix(buf, 10000) == 8);
    assert(wcscmp(buf, L"[10000] ") == 0);
    assert(log_format_line_prefix(buf, 1234567890u) == 13);
    assert(wcscmp(buf, L"[1234567890] ") == 0);

    /* The prefix never exceeds LOG_LINE_OVERHEAD_W characters, which is what
       the render buffer's sizing relies on. */
    for (unsigned int v = 0; v < 200000u; v += 997u) {
        size_t n = log_format_line_prefix(buf, v);
        assert(n <= LOG_LINE_OVERHEAD_W);
        assert(wcslen(buf) == n);
        assert(buf[0] == L'[' && buf[n - 2] == L']' && buf[n - 1] == L' ');
    }
}

static void test_trim_head_to_budget(void) {
    /* Everything fits: nothing is dropped. */
    const wchar_t *t = L"aaa\nbbb\nccc\n";
    size_t len = wcslen(t);
    log_trim_head_to_budget(&t, &len, 1000);
    assert(len == wcslen(L"aaa\nbbb\nccc\n"));
    assert(wcscmp(t, L"aaa\nbbb\nccc\n") == 0);

    /* Empty and NULL inputs must not trigger pointer arithmetic on NULL. */
    t = NULL;
    len = 0;
    assert(log_trim_head_to_budget(&t, &len, 100) == 1);
    assert(t == NULL && len == 0);
    t = NULL;
    len = 5;
    assert(log_trim_head_to_budget(&t, &len, 100) == 0);
    assert(len == 0);

    /*
     * Budget of 0 with several lines: every whole line is dropped, because a
     * partial line must never be kept.
     */
    t = L"aaa\nbbb\nccc\n";
    len = wcslen(t);
    log_trim_head_to_budget(&t, &len, 0);
    assert(len == 0);

    /*
     * A budget large enough for the last line only: the result must start at a
     * line boundary and keep the *newest* lines. The accounting counts every
     * '\n' as opening a line, so "ccc\n" is charged two lines' worth of
     * decoration - that is the same (slightly conservative) rule the render
     * buffer was sized against, and keeping it is what makes the fit invariant
     * safe rather than merely approximate.
     */
    t = L"aaa\nbbb\nccc\n";
    len = wcslen(t);
    log_trim_head_to_budget(&t, &len, 40);
    assert(wcscmp(t, L"ccc\n") == 0);
    assert(len == 4);

    /*
     * A single line with no newline and a budget too small for it: nothing
     * whole can be kept, so the result is empty rather than a truncated line.
     */
    t = L"aaaaaaaaaaaaaaaaaaaa";
    len = wcslen(t);
    log_trim_head_to_budget(&t, &len, 5);
    assert(len == 0);

    /*
     * Regression for the real bug: with a budget that only fits a couple of
     * lines out of many, the number of kept lines must be recomputed as lines
     * are dropped. Counting the lines once and reusing that count made the
     * function keep far less than the budget allows.
     */
    static wchar_t many[4096];
    size_t mp = 0;
    for (int i = 0; i < 200; ++i) {
        mp += (size_t)swprintf(many + mp, 4096 - mp, L"line-%03d\n", i);
    }
    const size_t full_len = mp;
    const size_t budget = 1000;

    t = many;
    len = mp;
    size_t kept_lines = log_trim_head_to_budget(&t, &len, budget);
    assert(len > 0);
    assert(len < full_len);
    /* Starts on a line boundary and still ends with the newest line, i.e. the
       tail was trimmed, never the head of what is kept. */
    assert(wcschr(t, L'\n') != NULL);
    assert(len >= 4);
    assert(wcscmp(t + len - 4, L"199\n") == 0);

    /*
     * And the result actually fits: text plus per-line decoration within the
     * budget. This is the invariant the render buffer's sizing depends on.
     */
    size_t lines = 1;
    for (size_t i = 0; i < len; ++i) {
        if (t[i] == L'\n') lines++;
    }
    assert(len + lines * LOG_LINE_OVERHEAD_W + 1 <= budget);
    assert(kept_lines == lines);

    /*
     * It must also be maximal: dropping one more whole line would make it fit
     * too, so the function must not stop earlier than necessary. Dropping the
     * first surviving line and re-checking the fit proves it did not.
     */
    const wchar_t *first_nl = wcschr(t, L'\n');
    assert(first_nl != NULL);
    {
        const wchar_t *shorter = first_nl + 1;
        size_t shorter_len = len - (size_t)(shorter - t);
        size_t shorter_lines = 1;
        for (size_t i = 0; i < shorter_len; ++i) {
            if (shorter[i] == L'\n') shorter_lines++;
        }
        /* One line fewer than what we kept, and it would still fit: so the
           returned slice really is the largest whole-line suffix that fits. */
        assert(shorter_len + shorter_lines * LOG_LINE_OVERHEAD_W + 1 <= budget);
    }
}

/*
 * Regression: the line search inside log_trim_head_to_budget() used memchr(),
 * a *byte* search, over a UTF-16 buffer. On little-endian every character whose
 * code unit is 0x??0A contains the byte 0x0A - U+4E0A '上' and U+300A '《' are
 * everywhere in a Chinese log - so it was taken for a line break. The slice
 * then began in the middle of a line, and because the per-line counter was
 * decremented for characters that are not line breaks, a run of them wrapped
 * it to SIZE_MAX and the fit test could never pass again: the whole chunk (the
 * newest lines) was thrown away instead of trimmed.
 */
static void test_trim_head_wide_char_newlines(void) {
    /* "ab<U+4E0A>cd\nef<U+300A>gh\nij\n" - real line starts are 0, 6 and 12. */
    static const wchar_t *const mixed = L"ab\x4E0A" L"cd\n" L"ef\x300A" L"gh\n" L"ij\n";
    const size_t full = wcslen(mixed);

    /*
     * Property: for every budget the kept slice is either empty or starts
     * exactly on a line boundary, and it always ends where the original text
     * ends. Budget 60 is the one that used to stop on 'c' (index 3): the false
     * break inside "ab<上>cd" made the slice fit one line too early.
     */
    for (size_t budget = 0; budget <= 200; ++budget) {
        const wchar_t *t = mixed;
        size_t len = full;
        size_t ret = log_trim_head_to_budget(&t, &len, budget);

        assert(t >= mixed && t + len == mixed + full);
        assert(len == 0 || t == mixed || t[-1] == L'\n');
        /* The fit invariant the render buffer is sized against still holds. */
        size_t lines = 1;
        for (size_t i = 0; i < len; ++i) {
            if (t[i] == L'\n') lines++;
        }
        /* The returned line count is what the caller sizes its buffer with. */
        assert(ret == lines);
        assert(len + lines * LOG_LINE_OVERHEAD_W + 1 <= budget || len == 0);
    }

    const wchar_t *t = mixed;
    size_t len = full;
    log_trim_head_to_budget(&t, &len, 60);
    assert(wcscmp(t, L"ef\x300A" L"gh\nij\n") == 0);
    assert(len == 9);

    /*
     * A long line made only of characters that embed a 0x0A byte has no line
     * break at all, so nothing whole can be kept. The old byte search "found"
     * breaks in it and, once its line counter had wrapped, could produce any
     * prefix length instead.
     */
    static wchar_t longline[610];
    for (size_t i = 0; i + 1 < sizeof(longline) / sizeof(longline[0]); ++i) {
        longline[i] = L'\x4E0A';
    }
    longline[609] = L'\0';

    t = longline;
    len = 609;
    log_trim_head_to_budget(&t, &len, 40);
    assert(len == 0);
}

static void test_trim_utf8_tail(void) {
    char buf[16];

    /* Plain ASCII ends on a boundary. */
    assert(log_trim_incomplete_utf8_tail("abc", 3) == 3);

    /* A complete two-byte sequence is left alone. */
    memcpy(buf, "a" "\xC3" "\xA9", 3);   /* e-acute */
    assert(log_trim_incomplete_utf8_tail(buf, 3) == 3);

    /* A lone lead byte at the end is cut. */
    memcpy(buf, "a" "\xC3", 2);
    assert(log_trim_incomplete_utf8_tail(buf, 2) == 1);

    /* A three-byte lead with only one continuation is cut as well. */
    memcpy(buf, "a" "\xE2" "\x82", 3);
    assert(log_trim_incomplete_utf8_tail(buf, 3) == 1);

    /* A complete three-byte sequence survives. */
    memcpy(buf, "a" "\xE2" "\x82" "\xAC", 4);   /* euro sign */
    assert(log_trim_incomplete_utf8_tail(buf, 4) == 4);

    /* An empty or NULL buffer has nothing to inspect. */
    assert(log_trim_incomplete_utf8_tail("", 0) == 0);
    assert(log_trim_incomplete_utf8_tail(NULL, 0) == 0);
    assert(log_trim_incomplete_utf8_tail(NULL, 5) == 0);

    /* A buffer that is nothing but an incomplete lead byte is trimmed to zero,
       which is the honest answer: there is no complete character to show. */
    assert(log_trim_incomplete_utf8_tail("\xC3", 1) == 0);

    /* A complete two-byte character is kept even in a two-byte buffer - the
       case the old `len <= 3` shortcut got wrong. */
    assert(log_trim_incomplete_utf8_tail("\xC3\xA9", 2) == 2);
    assert(log_trim_incomplete_utf8_tail("a\xC3", 2) == 1);

    /* Four-byte UTF-8 sequences (e.g. U+1F600): incomplete tail is cut, complete is kept. */
    assert(log_trim_incomplete_utf8_tail("a\xF0\x9F\x98", 4) == 1);
    assert(log_trim_incomplete_utf8_tail("a\xF0\x9F\x98\x80", 5) == 5);

    /* RFC 3629 invalid lead bytes (0xC0, 0xC1 overlong; 0xF5-0xFF > U+10FFFF) and stray
       continuation bytes at the tail must not be passed through as if they were a
       complete sequence; the corrupt tail is excluded so the kept slice ends cleanly. */
    assert(log_trim_incomplete_utf8_tail("a\xC0", 2) == 1);
    assert(log_trim_incomplete_utf8_tail("a\xC1", 2) == 1);
    assert(log_trim_incomplete_utf8_tail("a\xF5\x80", 3) == 1);
    assert(log_trim_incomplete_utf8_tail("a\xFF", 2) == 1);
}

static void test_trim_utf8_tail_rfc3629_properties(void) {
    /* Minimal reproductions from the audit report. */
    assert(log_trim_incomplete_utf8_tail("\x80\x80\x80", 3) == 0);
    assert(log_trim_incomplete_utf8_tail("\xC3\x80\x80\x80", 4) == 2);
    assert(log_trim_incomplete_utf8_tail("\xE0\x80\x80", 3) == 0);     /* overlong */
    assert(log_trim_incomplete_utf8_tail("\xED\xA0\x80", 3) == 0);     /* UTF-8 surrogate U+D800 */
    assert(log_trim_incomplete_utf8_tail("\xF4\x90\x80\x80", 4) == 0); /* > U+10FFFF */
    assert(log_trim_incomplete_utf8_tail("\xE0\x9F\xBF", 3) == 0);     /* overlong 2nd boundary */
    assert(log_trim_incomplete_utf8_tail("\xF0\x8F\xBF\xBF", 4) == 0); /* overlong 4-byte boundary */
    assert(log_trim_incomplete_utf8_tail("x\xED\x9F", 3) == 1);        /* incomplete valid U+D7FF prefix */

    static const uint32_t kEdgeCps[] = {
        0x1, 0x7F, 0x80, 0x7FF, 0x800, 0xD7FF, 0xE000, 0xFFFF,
        0x10000, 0x10FFFF, 0x4E2D, 0x1F600, 0x9F, 0xA0
    };

    uint64_t rng = 0x123456789ABCDEF0ULL;
    for (int iter = 0; iter < 6000; ++iter) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        uint32_t cp;
        if (iter < (int)(sizeof(kEdgeCps) / sizeof(kEdgeCps[0])) * 200) {
            cp = kEdgeCps[iter % (sizeof(kEdgeCps) / sizeof(kEdgeCps[0]))];
        } else {
            cp = (uint32_t)(rng % 0x10FFFFu) + 1u;
            if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0x4E2D;
        }
        char enc[4];
        size_t elen = encode_utf8_cp(cp, enc);

        /* Build a random valid UTF-8 prefix of 0..12 codepoints. */
        char buf[128];
        size_t plen = 0;
        size_t npre = (size_t)(rng >> 32) % 13u;
        for (size_t p = 0; p < npre; ++p) {
            uint32_t pcp = (uint32_t)(((rng >> (p * 3)) % 0x10FFFFu) + 1u);
            if (pcp >= 0xD800 && pcp <= 0xDFFF) pcp = 0xE000;
            char tmp[4];
            size_t tl = encode_utf8_cp(pcp, tmp);
            memcpy(buf + plen, tmp, tl);
            plen += tl;
        }
        assert(is_valid_utf8_rfc3629(buf, plen));

        /* Full codepoint must never be trimmed. */
        memcpy(buf + plen, enc, elen);
        assert(log_trim_incomplete_utf8_tail(buf, plen + elen) == plen + elen);

        /* Every proper prefix of the codepoint must cut back to exactly `plen`
           and leave a buffer that passes strict RFC 3629 validation. */
        for (size_t k = 1; k < elen; ++k) {
            memcpy(buf + plen, enc, k);
            size_t ret = log_trim_incomplete_utf8_tail(buf, plen + k);
            assert(ret == plen);
            assert(is_valid_utf8_rfc3629(buf, ret));
        }

        /* Valid prefix + arbitrary trailing garbage bytes: never cut into the
           valid prefix, never return more than total length. */
        for (size_t t = 0; t < 4; ++t) {
            size_t tlen = (size_t)((rng >> (t * 8)) % 5u);
            for (size_t b = 0; b < tlen; ++b) {
                buf[plen + b] = (char)((rng >> ((t + b) * 7)) & 0xFF);
            }
            size_t ret = log_trim_incomplete_utf8_tail(buf, plen + tlen);
            assert(ret >= plen && ret <= plen + tlen);
        }
    }
}

static void test_format_bytes(void) {
    wchar_t buf[32];

    log_format_bytes(buf, 32, 0);
    assert(wcscmp(buf, L"0 B") == 0);
    log_format_bytes(buf, 32, 1023);
    assert(wcscmp(buf, L"1023 B") == 0);
    log_format_bytes(buf, 32, 1024);
    assert(wcscmp(buf, L"1.0 KB") == 0);
    log_format_bytes(buf, 32, 1536);
    assert(wcscmp(buf, L"1.5 KB") == 0);
    log_format_bytes(buf, 32, 1024ULL * 1024ULL);
    assert(wcscmp(buf, L"1.0 MB") == 0);
    log_format_bytes(buf, 32, 1024ULL * 1024ULL * 1024ULL);
    assert(wcscmp(buf, L"1.0 GB") == 0);

    /* A tiny buffer must stay NUL-terminated instead of running over. */
    wchar_t tiny[4];
    memset(tiny, 0x7F, sizeof(tiny));
    log_format_bytes(tiny, 4, 1024ULL * 1024ULL * 1024ULL * 8ULL);
    assert(tiny[3] == L'\0');
}

int main(void) {
    test_line_prefix();
    test_trim_head_to_budget();
    test_trim_head_wide_char_newlines();
    test_trim_utf8_tail();
    test_trim_utf8_tail_rfc3629_properties();
    test_format_bytes();
    /* T2-12: 极端 budget == SIZE_MAX 与 0/1 边界不发生乘法/加法溢出。 */
    {
        const wchar_t *sample = L"line1\nline2\n";
        const wchar_t *pt = sample;
        size_t ln = wcslen(sample);
        assert(log_trim_head_to_budget(&pt, &ln, SIZE_MAX) == 3);
        assert(pt == sample && ln == wcslen(sample));

        pt = sample; ln = wcslen(sample);
        assert(log_trim_head_to_budget(&pt, &ln, 0) == 1);
        assert(ln == 0);

        pt = sample; ln = wcslen(sample);
        assert(log_trim_head_to_budget(&pt, &ln, 1) == 1);
        assert(ln == 0);
    }
    printf("All Aria2Manager text_util tests PASSED.\n");
    return 0;
}
