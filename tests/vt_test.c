/* Unit tests for the noterm VT engine. No terminal required. */
#include "../noterm-core/src/vt.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failures = 0;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);   \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static int render_contains(int64_t s, const char *needle) {
    static char buf[262144];
    int64_t n = nt_screen_render(s, 1, -1, -1, -1, -1, buf, sizeof(buf));
    if (n <= 0) return 0;
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

static void test_basic(void) {
    int64_t s = nt_screen_new(3, 10, 100);
    CHECK(s >= 0, "screen_new");
    nt_screen_feed(s, "hello", 5);
    CHECK(nt_screen_cursor_row(s) == 0, "cursor row after hello");
    CHECK(nt_screen_cursor_col(s) == 5, "cursor col after hello");
    CHECK(render_contains(s, "hello"), "render contains hello");
    nt_screen_feed(s, "\r\nworld", 7);
    CHECK(nt_screen_cursor_row(s) == 1, "cursor row after CRLF");
    CHECK(render_contains(s, "world"), "render contains world");
    nt_screen_free(s);
}

static void test_wrap_and_scroll(void) {
    int64_t s = nt_screen_new(3, 5, 100);
    nt_screen_feed(s, "1234567890", 10);
    CHECK(nt_screen_cursor_row(s) == 1, "wrap moves to next row");
    CHECK(render_contains(s, "12345"), "first wrapped line");
    CHECK(render_contains(s, "67890"), "second wrapped line");
    for (int i = 0; i < 6; i++) {
        nt_screen_feed(s, "\r\nx", 3);
    }
    int64_t off = nt_screen_scroll(s, 2);
    CHECK(off == 2, "scroll offset");
    CHECK(render_contains(s, "x"), "scrollback has content");
    nt_screen_scroll_reset(s);
    CHECK(nt_screen_scroll(s, 0) == 0, "scroll reset");
    nt_screen_free(s);
}

static void test_sgr_and_erase(void) {
    int64_t s = nt_screen_new(2, 10, 10);
    nt_screen_feed(s, "\x1b[1;31mred", 10);
    CHECK(render_contains(s, ";1;31m") || render_contains(s, ";31;1m") ||
              render_contains(s, ";1;31"),
          "bold red emitted");
    nt_screen_feed(s, "\x1b[2J", 4);
    CHECK(!render_contains(s, "red"), "erase clears text");
    nt_screen_free(s);
}

static void test_utf8(void) {
    int64_t s = nt_screen_new(2, 10, 10);
    const char *cjk = "\xe4\xb8\xad";
    nt_screen_feed(s, cjk, 3);
    CHECK(nt_screen_cursor_col(s) == 2, "CJK occupies two cells");
    CHECK(render_contains(s, cjk), "CJK rendered");
    nt_screen_free(s);
}

static void test_alt_screen(void) {
    int64_t s = nt_screen_new(2, 10, 10);
    nt_screen_feed(s, "primary", 7);
    nt_screen_feed(s, "\x1b[?1049h", 8);
    CHECK((nt_screen_flags(s) & NT_FLAG_ALT_SCREEN) != 0, "alt flag");
    nt_screen_feed(s, "alt", 3);
    CHECK(render_contains(s, "alt"), "alt content");
    nt_screen_feed(s, "\x1b[?1049l", 8);
    CHECK((nt_screen_flags(s) & NT_FLAG_ALT_SCREEN) == 0, "alt flag cleared");
    CHECK(render_contains(s, "primary"), "primary restored");
    nt_screen_free(s);
}

static void test_cpr(void) {
    int fds[2];
    CHECK(pipe(fds) == 0, "pipe");
    int64_t s = nt_screen_new(2, 10, 10);
    nt_screen_set_master(s, fds[1]);
    nt_screen_feed(s, "\x1b[6n", 4);
    char buf[64];
    ssize_t n = read(fds[0], buf, sizeof(buf) - 1);
    CHECK(n > 0, "CPR reply");
    if (n > 0) {
        buf[n] = '\0';
        CHECK(strstr(buf, "\x1b[1;1R") != NULL, "CPR value");
    }
    close(fds[0]);
    close(fds[1]);
    nt_screen_free(s);
}

static void test_resize(void) {
    int64_t s = nt_screen_new(5, 10, 10);
    nt_screen_feed(s, "abcdefghij", 10);
    nt_screen_resize(s, 3, 6);
    CHECK(nt_screen_rows(s) == 3, "rows after shrink");
    CHECK(nt_screen_cols(s) == 6, "cols after shrink");
    nt_screen_resize(s, 8, 20);
    CHECK(nt_screen_rows(s) == 8, "rows after grow");
    CHECK(nt_screen_cols(s) == 20, "cols after grow");
    nt_screen_free(s);
}

static void test_mouse(void) {
    int64_t v = nt_mouse_parse("\x1b[<0;10;5M", 11);
    CHECK(v != 0, "mouse parse valid");
    CHECK(((v >> 1) & 0xff) == 0, "mouse button");
    CHECK(((v >> 9) & 0xffff) == 10, "mouse x");
    CHECK(((v >> 25) & 0xffff) == 5, "mouse y");
    CHECK(((v >> 41) & 1) == 0, "mouse press");
    int64_t w = nt_mouse_parse("\x1b[<65;3;2m", 11);
    CHECK(((w >> 1) & 0xff) == 65, "wheel button");
    CHECK(((w >> 41) & 1) == 1, "mouse release");
    CHECK(nt_mouse_parse("hello", 5) == 0, "non-mouse rejected");
}

int main(void) {
    test_basic();
    test_wrap_and_scroll();
    test_sgr_and_erase();
    test_utf8();
    test_alt_screen();
    test_cpr();
    test_resize();
    test_mouse();
    if (failures == 0) {
        printf("vt_test: all tests passed\n");
        return 0;
    }
    fprintf(stderr, "vt_test: %d failure(s)\n", failures);
    return 1;
}