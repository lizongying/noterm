#ifndef NOTERM_VT_H
#define NOTERM_VT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Screen capability / state bits returned by nt_screen_flags(). */
#define NT_FLAG_MOUSE 1
#define NT_FLAG_BRACKETED_PASTE 2
#define NT_FLAG_ALT_SCREEN 4
#define NT_FLAG_CURSOR_VISIBLE 8
#define NT_FLAG_SCROLLED 16

/* Create a screen; returns a slot id in [0, 32) or -1. */
int64_t nt_screen_new(int64_t rows, int64_t cols, int64_t scrollback);
void nt_screen_free(int64_t id);

/* Resize the visible grid (scrollback lines keep their original width). */
void nt_screen_resize(int64_t id, int64_t rows, int64_t cols);

/* Feed PTY output into the VT parser. `data` is raw bytes, not NUL-terminated. */
void nt_screen_feed(int64_t id, const char *data, int64_t len);
void nt_screen_feed_str(int64_t id, const char *data, int64_t len);

/* Master fd used to answer CPR / DA / OSC colour queries. */
void nt_screen_set_master(int64_t id, int64_t fd);

/* Render the visible grid (plus scrollback when scrolled) into `out`.
 * `top_row` is the 1-based terminal row where the grid starts.
 * Selection coordinates are viewport-relative (0-based); pass -1 to disable.
 * Returns the number of bytes written, or -1 when `cap` is too small. */
int64_t nt_screen_render(int64_t id, int64_t top_row, int64_t r0, int64_t c0,
                         int64_t r1, int64_t c1, char *out, int64_t cap);

int64_t nt_screen_cursor_row(int64_t id);
int64_t nt_screen_cursor_col(int64_t id);

/* One visible cell, for pixel renderers (the GUI front end). `fg`/`bg` use the
 * same encoding as nt_screen_render: -1 = default, 0x01000000 | RGB = true
 * colour, 0..15 = ANSI, 16..255 = xterm-256 index. Returns 0 on success, -1 on
 * a bad screen / row / col. */
typedef struct {
    uint32_t cp;
    int32_t fg;
    int32_t bg;
    uint16_t attr;
    uint8_t width;
} NtCellInfo;

int64_t nt_screen_cell_info(int64_t id, int64_t row, int64_t col, NtCellInfo *out);

/* Scroll the scrollback view; positive delta scrolls up (into history).
 * Returns the new offset from the bottom. */
int64_t nt_screen_scroll(int64_t id, int64_t delta);
int64_t nt_screen_scroll_offset(int64_t id);
void nt_screen_scroll_reset(int64_t id);

/* Copy a viewport range to the system clipboard as plain text.
 * Returns the number of characters copied. */
int64_t nt_screen_copy_to_clipboard(int64_t id, int64_t r0, int64_t c0,
                                    int64_t r1, int64_t c1);

/* Copy the current window title (OSC 0/2) into `out`, NUL-terminated. */
int64_t nt_screen_title(int64_t id, char *out, int64_t cap);

int64_t nt_screen_flags(int64_t id);

/* Returns 1 when the screen changed since the last call, then clears the flag. */
int64_t nt_screen_dirty(int64_t id);

int64_t nt_screen_rows(int64_t id);
int64_t nt_screen_cols(int64_t id);

/* Parse an SGR mouse report (ESC [ < b ; x ; y M/m). Returns 0 when the input
 * is not a complete SGR mouse report, otherwise a packed value:
 *   bit 0      always 1
 *   bits 1-8   button / flags
 *   bits 9-24  x (1-based terminal column)
 *   bits 25-40 y (1-based terminal row)
 *   bit 41     1 = release ('m'), 0 = press/motion ('M') */
int64_t nt_mouse_parse(const char *data, int64_t len);

/* Copy src[start..end) into dst. Returns the byte count, or -1 on bad input.
 * Used by the input path to forward a slice of the read buffer without
 * touching individual bytes from Nolang. */
int64_t nt_bytes_copy(char *dst, int64_t cap, const char *src, int64_t start,
                      int64_t end);

/* System clipboard helpers. Return bytes copied / read, or -1 on failure. */
int64_t nt_clipboard_copy(const char *data, int64_t len);
int64_t nt_clipboard_paste(char *out, int64_t cap);

#ifdef __cplusplus
}
#endif

#endif