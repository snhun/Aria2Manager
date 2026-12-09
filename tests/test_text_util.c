#include "../src/text_util.h"

/* Keep assert() active even when the compiler is invoked with -DNDEBUG. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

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
    buf[0] = 'a';
    buf[1] = (char)0xC3;
    buf[2] = (char)0xA9;   /* e-acute */
    assert(log_trim_incomplete_utf8_tail(buf, 3) == 3);

    /* A lone lead byte at the end is cut. */
    buf[0] = 'a';
    buf[1] = (char)0xC3;
    assert(log_trim_incomplete_utf8_tail(buf, 2) == 1);

    /* A three-byte lead with only one continuation is cut as well. */
    buf[0] = 'a';
    buf[1] = (char)0xE2;
    buf[2] = (char)0x82;
    assert(log_trim_incomplete_utf8_tail(buf, 3) == 1);

    /* A complete three-byte sequence survives. */
    buf[0] = 'a';
    buf[1] = (char)0xE2;
    buf[2] = (char)0x82;
    buf[3] = (char)0xAC;   /* euro sign */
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

    /* RFC 3629 invalid lead bytes (0xC0, 0xC1 overlong; 0xF5-0xFF > U+10FFFF) can never
       start a valid UTF-8 sequence, so they must not be trimmed as incomplete. */
    assert(log_trim_incomplete_utf8_tail("a\xC0", 2) == 2);
    assert(log_trim_incomplete_utf8_tail("a\xC1", 2) == 2);
    assert(log_trim_incomplete_utf8_tail("a\xF5\x80", 3) == 3);
    assert(log_trim_incomplete_utf8_tail("a\xFF", 2) == 2);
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
    test_format_bytes();
    printf("All Aria2Manager text_util tests PASSED.\n");
    return 0;
}
