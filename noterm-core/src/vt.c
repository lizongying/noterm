/* noterm VT engine: a compact terminal screen model.
 *
 * Handles UTF-8, SGR (16/256/truecolour), cursor movement, erase/insert/delete,
 * scroll regions, alternate screen, scrollback, mouse-mode flags, bracketed
 * paste, window title, CPR/DA replies and OSC 52 clipboard writes.
 *
 * The Nolang layer owns tabs, keyboard shortcuts and the outer UI; this file
 * owns everything that has to be byte-accurate.
 */
#if !defined(__APPLE__)
#define _XOPEN_SOURCE 700
#endif

#include "vt.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NT_DEFAULT (-1)
#define NT_RGB 0x01000000
#define NT_MAX_SCREENS 32
#define NT_MAX_PARAMS 32
#define NT_OSC_MAX 4096

enum {
    ATTR_BOLD = 1 << 0,
    ATTR_DIM = 1 << 1,
    ATTR_ITALIC = 1 << 2,
    ATTR_UNDERLINE = 1 << 3,
    ATTR_BLINK = 1 << 4,
    ATTR_REVERSE = 1 << 5,
    ATTR_HIDDEN = 1 << 6,
    ATTR_STRIKE = 1 << 7,
};

typedef struct {
    uint32_t cp; /* 0 = blank, continuation cells also use 0 with width 0 */
    int32_t fg;
    int32_t bg;
    uint16_t attr;
    uint8_t width; /* 0 continuation, 1 normal, 2 wide */
} NtCell;

typedef struct {
    NtCell *cells;
    int cols;
} NtLine;

typedef struct {
    NtLine *lines;
    int rows;
    int cols;
    int cursor_row;
    int cursor_col;
    int saved_row;
    int saved_col;
} NtGrid;

typedef struct NtScreen {
    NtGrid primary;
    NtGrid alt;
    int use_alt;

    NtLine *sb;
    int sb_cap;
    int sb_len;
    int sb_head;
    int scroll_offset;

    int top;
    int bottom;
    int autowrap;
    int insert_mode;
    int origin_mode;
    int cursor_visible;
    int wrap_pending;
    int dirty;

    int32_t cur_fg;
    int32_t cur_bg;
    uint16_t cur_attr;

    int master_fd;
    char title[256];

    int mouse_mode;
    int bracketed_paste;

    /* parser state */
    int state;
    int params[NT_MAX_PARAMS];
    int nparams;
    int priv;
    int param_cur;
    int param_has;
    char osc[NT_OSC_MAX];
    int osc_len;

    /* incremental UTF-8 */
    uint32_t u8_cp;
    uint32_t u8_min;
    int u8_need;

    /* response buffer for CPR/DA */
    char reply[256];
    int reply_len;
} NtScreen;

static NtScreen *g_screens[NT_MAX_SCREENS];

enum {
    ST_GROUND,
    ST_ESC,
    ST_CSI,
    ST_OSC,
    ST_OSC_ESC,
    ST_DCS,
    ST_DCS_ESC,
    ST_CHARSET,
};

/* ── memory / lines ───────────────────────────────────────────────────── */

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (p == NULL) abort();
    return p;
}

static void *xcalloc(size_t n, size_t sz) {
    void *p = calloc(n ? n : 1, sz ? sz : 1);
    if (p == NULL) abort();
    return p;
}

static NtLine line_new(int cols) {
    NtLine line;
    line.cols = cols;
    line.cells = xcalloc((size_t)cols, sizeof(NtCell));
    for (int i = 0; i < cols; i++) {
        line.cells[i].cp = 0;
        line.cells[i].fg = NT_DEFAULT;
        line.cells[i].bg = NT_DEFAULT;
        line.cells[i].attr = 0;
        line.cells[i].width = 1;
    }
    return line;
}

static void line_free(NtLine *line) {
    free(line->cells);
    line->cells = NULL;
    line->cols = 0;
}

static void line_clear(NtLine *line, int32_t bg) {
    for (int i = 0; i < line->cols; i++) {
        line->cells[i].cp = 0;
        line->cells[i].fg = NT_DEFAULT;
        line->cells[i].bg = bg;
        line->cells[i].attr = 0;
        line->cells[i].width = 1;
    }
}

static void line_resize(NtLine *line, int cols) {
    if (line->cols == cols) return;
    NtCell *cells = xcalloc((size_t)cols, sizeof(NtCell));
    int n = line->cols < cols ? line->cols : cols;
    for (int i = 0; i < cols; i++) {
        if (i < n) {
            cells[i] = line->cells[i];
        } else {
            cells[i].cp = 0;
            cells[i].fg = NT_DEFAULT;
            cells[i].bg = NT_DEFAULT;
            cells[i].attr = 0;
            cells[i].width = 1;
        }
    }
    free(line->cells);
    line->cells = cells;
    line->cols = cols;
}

static void grid_init(NtGrid *g, int rows, int cols) {
    g->rows = rows;
    g->cols = cols;
    g->cursor_row = 0;
    g->cursor_col = 0;
    g->saved_row = 0;
    g->saved_col = 0;
    g->lines = xcalloc((size_t)rows, sizeof(NtLine));
    for (int r = 0; r < rows; r++) g->lines[r] = line_new(cols);
}

static void grid_free(NtGrid *g) {
    for (int r = 0; r < g->rows; r++) line_free(&g->lines[r]);
    free(g->lines);
    g->lines = NULL;
    g->rows = 0;
    g->cols = 0;
}

static void grid_clear(NtGrid *g, int32_t bg) {
    for (int r = 0; r < g->rows; r++) line_clear(&g->lines[r], bg);
    g->cursor_row = 0;
    g->cursor_col = 0;
}

static NtGrid *active_grid(NtScreen *s) {
    return s->use_alt ? &s->alt : &s->primary;
}

/* ── scrollback ring ──────────────────────────────────────────────────── */

static void sb_push(NtScreen *s, NtLine line) {
    if (s->sb_cap <= 0) {
        line_free(&line);
        return;
    }
    if (s->sb_len < s->sb_cap) {
        s->sb[(s->sb_head + s->sb_len) % s->sb_cap] = line;
        s->sb_len++;
        return;
    }
    line_free(&s->sb[s->sb_head]);
    s->sb[s->sb_head] = line;
    s->sb_head = (s->sb_head + 1) % s->sb_cap;
}

static NtLine *sb_line(NtScreen *s, int back) {
    /* back = 1 is the newest scrollback line */
    if (back < 1 || back > s->sb_len) return NULL;
    int idx = s->sb_len - back;
    return &s->sb[(s->sb_head + idx) % s->sb_cap];
}

static NtLine *visible_line(NtScreen *s, int row) {
    if (s->scroll_offset > 0 && row < s->scroll_offset) {
        return sb_line(s, s->scroll_offset - row);
    }
    int gr = row - s->scroll_offset;
    NtGrid *g = active_grid(s);
    if (gr < 0 || gr >= g->rows) return NULL;
    return &g->lines[gr];
}

/* ── cursor / scrolling ───────────────────────────────────────────────── */

static void clamp_cursor(NtScreen *s) {
    NtGrid *g = active_grid(s);
    if (g->cursor_row < 0) g->cursor_row = 0;
    if (g->cursor_row >= g->rows) g->cursor_row = g->rows - 1;
    if (g->cursor_col < 0) g->cursor_col = 0;
    if (g->cursor_col >= g->cols) g->cursor_col = g->cols - 1;
}

static void scroll_up(NtScreen *s, int count) {
    NtGrid *g = active_grid(s);
    int top = s->top;
    int bottom = s->bottom;
    if (top < 0) top = 0;
    if (bottom >= g->rows) bottom = g->rows - 1;
    if (top >= bottom) return;
    if (count > bottom - top + 1) count = bottom - top + 1;

    for (int n = 0; n < count; n++) {
        NtLine moved = g->lines[top];
        memmove(&g->lines[top], &g->lines[top + 1],
                (size_t)(bottom - top) * sizeof(NtLine));
        g->lines[bottom] = line_new(g->cols);
        if (g == &s->primary && top == 0 && bottom == g->rows - 1) {
            sb_push(s, moved);
        } else {
            line_free(&moved);
        }
    }
    s->dirty = 1;
}

static void scroll_down(NtScreen *s, int count) {
    NtGrid *g = active_grid(s);
    int top = s->top;
    int bottom = s->bottom;
    if (top < 0) top = 0;
    if (bottom >= g->rows) bottom = g->rows - 1;
    if (top >= bottom) return;
    if (count > bottom - top + 1) count = bottom - top + 1;

    for (int n = 0; n < count; n++) {
        NtLine moved = g->lines[bottom];
        memmove(&g->lines[top + 1], &g->lines[top],
                (size_t)(bottom - top) * sizeof(NtLine));
        g->lines[top] = line_new(g->cols);
        line_free(&moved);
    }
    s->dirty = 1;
}

static void linefeed(NtScreen *s) {
    NtGrid *g = active_grid(s);
    s->wrap_pending = 0;
    if (g->cursor_row == s->bottom) {
        scroll_up(s, 1);
    } else if (g->cursor_row < g->rows - 1) {
        g->cursor_row++;
    }
}

static void reverse_index(NtScreen *s) {
    NtGrid *g = active_grid(s);
    s->wrap_pending = 0;
    if (g->cursor_row == s->top) {
        scroll_down(s, 1);
    } else if (g->cursor_row > 0) {
        g->cursor_row--;
    }
}

static void move_to(NtScreen *s, int row, int col) {
    NtGrid *g = active_grid(s);
    if (s->origin_mode) row += s->top;
    if (row < 0) row = 0;
    if (row >= g->rows) row = g->rows - 1;
    if (col < 0) col = 0;
    if (col >= g->cols) col = g->cols - 1;
    if (s->origin_mode) {
        if (row < s->top) row = s->top;
        if (row > s->bottom) row = s->bottom;
    }
    g->cursor_row = row;
    g->cursor_col = col;
    s->wrap_pending = 0;
}

/* ── colours / attributes ─────────────────────────────────────────────── */

static int32_t color_rgb(int r, int g, int b) {
    return NT_RGB | ((r & 255) << 16) | ((g & 255) << 8) | (b & 255);
}

/* ── writing cells ────────────────────────────────────────────────────── */

static int wcwidth(uint32_t cp) {
    if (cp == 0) return 0;
    if (cp < 32 || (cp >= 0x7f && cp < 0xa0)) return 0;
    if ((cp >= 0x0300 && cp <= 0x036f) || (cp >= 0x1ab0 && cp <= 0x1aff) ||
        (cp >= 0x1dc0 && cp <= 0x1dff) || (cp >= 0x20d0 && cp <= 0x20ff) ||
        (cp >= 0xfe20 && cp <= 0xfe2f)) {
        return 0;
    }
    if ((cp >= 0x1100 && cp <= 0x115f) || cp == 0x2329 || cp == 0x232a ||
        (cp >= 0x2e80 && cp <= 0x303e) || (cp >= 0x3041 && cp <= 0x33ff) ||
        (cp >= 0x3400 && cp <= 0x4dbf) || (cp >= 0x4e00 && cp <= 0x9fff) ||
        (cp >= 0xa000 && cp <= 0xa4cf) || (cp >= 0xac00 && cp <= 0xd7a3) ||
        (cp >= 0xf900 && cp <= 0xfaff) || (cp >= 0xfe10 && cp <= 0xfe19) ||
        (cp >= 0xfe30 && cp <= 0xfe6f) || (cp >= 0xff00 && cp <= 0xff60) ||
        (cp >= 0xffe0 && cp <= 0xffe6) ||
        (cp >= 0x1f1e6 && cp <= 0x1f1ff) ||
        (cp >= 0x1f300 && cp <= 0x1f64f) ||
        (cp >= 0x1f900 && cp <= 0x1f9ff) ||
        (cp >= 0x20000 && cp <= 0x3fffd)) {
        return 2;
    }
    return 1;
}

static void shift_right(NtLine *line, int from, int count) {
    if (count <= 0) return;
    if (from < 0) from = 0;
    if (from >= line->cols) return;
    if (count > line->cols - from) count = line->cols - from;
    memmove(&line->cells[from + count], &line->cells[from],
            (size_t)(line->cols - from - count) * sizeof(NtCell));
    for (int i = 0; i < count; i++) {
        line->cells[from + i].cp = 0;
        line->cells[from + i].fg = NT_DEFAULT;
        line->cells[from + i].bg = NT_DEFAULT;
        line->cells[from + i].attr = 0;
        line->cells[from + i].width = 1;
    }
}

static void put_cp(NtScreen *s, uint32_t cp) {
    int w = wcwidth(cp);
    if (w == 0) return; /* combining marks are dropped (no cell to attach to) */

    NtGrid *g = active_grid(s);
    if (s->wrap_pending && s->autowrap) {
        g->cursor_col = 0;
        linefeed(s);
    }
    s->wrap_pending = 0;

    if (w == 2 && g->cursor_col == g->cols - 1) {
        if (s->autowrap) {
            g->cursor_col = 0;
            linefeed(s);
        } else {
            w = 1;
        }
    }

    NtLine *line = &g->lines[g->cursor_row];
    if (s->insert_mode) shift_right(line, g->cursor_col, w);

    NtCell *cell = &line->cells[g->cursor_col];
    cell->cp = cp;
    cell->fg = s->cur_fg;
    cell->bg = s->cur_bg;
    cell->attr = s->cur_attr;
    cell->width = (uint8_t)w;

    if (w == 2 && g->cursor_col + 1 < g->cols) {
        NtCell *next = &line->cells[g->cursor_col + 1];
        next->cp = 0;
        next->fg = s->cur_fg;
        next->bg = s->cur_bg;
        next->attr = s->cur_attr;
        next->width = 0;
    }

    g->cursor_col += w;
    if (g->cursor_col >= g->cols) {
        g->cursor_col = g->cols - 1;
        s->wrap_pending = s->autowrap ? 1 : 0;
    }
    s->dirty = 1;
}

static void erase_cells(NtLine *line, int from, int to, int32_t bg) {
    if (from < 0) from = 0;
    if (to > line->cols) to = line->cols;
    for (int i = from; i < to; i++) {
        line->cells[i].cp = 0;
        line->cells[i].fg = NT_DEFAULT;
        line->cells[i].bg = bg;
        line->cells[i].attr = 0;
        line->cells[i].width = 1;
    }
}

/* ── parser helpers ───────────────────────────────────────────────────── */

static int pget(NtScreen *s, int i, int dflt) {
    if (i < 0 || i >= s->nparams) return dflt;
    if (s->params[i] < 0) return dflt;
    return s->params[i];
}

static int pcount(NtScreen *s) {
    return s->nparams;
}

static void reply_reset(NtScreen *s) {
    s->reply_len = 0;
}

static void reply_puts(NtScreen *s, const char *text) {
    size_t n = strlen(text);
    if (s->reply_len + (int)n >= (int)sizeof(s->reply)) return;
    memcpy(s->reply + s->reply_len, text, n);
    s->reply_len += (int)n;
}

static void reply_flush(NtScreen *s) {
    if (s->reply_len <= 0 || s->master_fd < 0) return;
    const char *p = s->reply;
    int left = s->reply_len;
    while (left > 0) {
        ssize_t n = write(s->master_fd, p, (size_t)left);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        p += n;
        left -= (int)n;
    }
    s->reply_len = 0;
}

static void sgr(NtScreen *s) {
    if (pcount(s) == 0) {
        s->cur_fg = NT_DEFAULT;
        s->cur_bg = NT_DEFAULT;
        s->cur_attr = 0;
        return;
    }
    for (int i = 0; i < pcount(s); i++) {
        int p = pget(s, i, 0);
        switch (p) {
            case 0:
                s->cur_fg = NT_DEFAULT;
                s->cur_bg = NT_DEFAULT;
                s->cur_attr = 0;
                break;
            case 1: s->cur_attr |= ATTR_BOLD; break;
            case 2: s->cur_attr |= ATTR_DIM; break;
            case 3: s->cur_attr |= ATTR_ITALIC; break;
            case 4: s->cur_attr |= ATTR_UNDERLINE; break;
            case 5:
            case 6: s->cur_attr |= ATTR_BLINK; break;
            case 7: s->cur_attr |= ATTR_REVERSE; break;
            case 8: s->cur_attr |= ATTR_HIDDEN; break;
            case 9: s->cur_attr |= ATTR_STRIKE; break;
            case 21:
            case 22:
                s->cur_attr &= (uint16_t)~(ATTR_BOLD | ATTR_DIM);
                break;
            case 23: s->cur_attr &= (uint16_t)~ATTR_ITALIC; break;
            case 24: s->cur_attr &= (uint16_t)~ATTR_UNDERLINE; break;
            case 25: s->cur_attr &= (uint16_t)~ATTR_BLINK; break;
            case 27: s->cur_attr &= (uint16_t)~ATTR_REVERSE; break;
            case 28: s->cur_attr &= (uint16_t)~ATTR_HIDDEN; break;
            case 29: s->cur_attr &= (uint16_t)~ATTR_STRIKE; break;
            case 39: s->cur_fg = NT_DEFAULT; break;
            case 49: s->cur_bg = NT_DEFAULT; break;
            case 38:
            case 48: {
                int32_t col = NT_DEFAULT;
                int mode = (i + 1 < pcount(s)) ? pget(s, i + 1, 0) : -1;
                if (mode == 5 && i + 2 < pcount(s)) {
                    col = pget(s, i + 2, 0) & 255;
                    i += 2;
                } else if (mode == 2 && i + 4 < pcount(s)) {
                    col = color_rgb(pget(s, i + 2, 0), pget(s, i + 3, 0),
                                    pget(s, i + 4, 0));
                    i += 4;
                } else {
                    i += 1;
                }
                if (p == 38) s->cur_fg = col;
                else s->cur_bg = col;
                break;
            }
            default:
                if (p >= 30 && p <= 37) s->cur_fg = p - 30;
                else if (p >= 40 && p <= 47) s->cur_bg = p - 40;
                else if (p >= 90 && p <= 97) s->cur_fg = p - 90 + 8;
                else if (p >= 100 && p <= 107) s->cur_bg = p - 100 + 8;
                break;
        }
    }
}

static void enter_alt(NtScreen *s, int save_cursor) {
    if (s->use_alt) return;
    if (save_cursor) {
        s->primary.saved_row = s->primary.cursor_row;
        s->primary.saved_col = s->primary.cursor_col;
    }
    s->use_alt = 1;
    grid_clear(&s->alt, s->cur_bg);
    s->top = 0;
    s->bottom = s->alt.rows - 1;
    s->wrap_pending = 0;
    s->dirty = 1;
}

static void leave_alt(NtScreen *s, int restore_cursor) {
    if (!s->use_alt) return;
    s->use_alt = 0;
    if (restore_cursor) {
        s->primary.cursor_row = s->primary.saved_row;
        s->primary.cursor_col = s->primary.saved_col;
    }
    s->top = 0;
    s->bottom = s->primary.rows - 1;
    s->wrap_pending = 0;
    s->dirty = 1;
}

static void set_mode(NtScreen *s, int mode, int on) {
    switch (mode) {
        case 4: s->insert_mode = on; break;
        case 6:
            s->origin_mode = on;
            move_to(s, 0, 0);
            break;
        case 7: s->autowrap = on; break;
        case 12: break;
        case 25: s->cursor_visible = on; break;
        case 47:
        case 1047:
            if (on) enter_alt(s, 0);
            else leave_alt(s, 0);
            break;
        case 1049:
            if (on) enter_alt(s, 1);
            else leave_alt(s, 1);
            break;
        case 1000:
        case 1002:
        case 1003:
            s->mouse_mode = on ? mode : 0;
            s->dirty = 1;
            break;
        case 1004: break;
        case 1006: break;
        case 2004:
            s->bracketed_paste = on;
            s->dirty = 1;
            break;
        case 2026: break;
        default: break;
    }
}

static void erase_display(NtScreen *s, int mode) {
    NtGrid *g = active_grid(s);
    if (mode == 3) {
        /* clear scrollback as well */
        for (int i = 0; i < s->sb_len; i++) {
            line_free(&s->sb[(s->sb_head + i) % s->sb_cap]);
        }
        s->sb_len = 0;
        s->sb_head = 0;
        s->scroll_offset = 0;
        mode = 2;
    }
    if (mode == 0) {
        erase_cells(&g->lines[g->cursor_row], g->cursor_col, g->cols, s->cur_bg);
        for (int r = g->cursor_row + 1; r < g->rows; r++) {
            line_clear(&g->lines[r], s->cur_bg);
        }
    } else if (mode == 1) {
        for (int r = 0; r < g->cursor_row; r++) line_clear(&g->lines[r], s->cur_bg);
        erase_cells(&g->lines[g->cursor_row], 0, g->cursor_col + 1, s->cur_bg);
    } else if (mode == 2) {
        grid_clear(g, s->cur_bg);
    }
    s->dirty = 1;
}

static void erase_line(NtScreen *s, int mode) {
    NtGrid *g = active_grid(s);
    NtLine *line = &g->lines[g->cursor_row];
    if (mode == 0) erase_cells(line, g->cursor_col, g->cols, s->cur_bg);
    else if (mode == 1) erase_cells(line, 0, g->cursor_col + 1, s->cur_bg);
    else if (mode == 2) erase_cells(line, 0, g->cols, s->cur_bg);
    s->dirty = 1;
}

static void insert_lines(NtScreen *s, int count) {
    NtGrid *g = active_grid(s);
    if (count < 1) count = 1;
    if (count > s->bottom - g->cursor_row + 1) count = s->bottom - g->cursor_row + 1;
    int top = g->cursor_row;
    int bottom = s->bottom;
    for (int n = 0; n < count; n++) {
        NtLine moved = g->lines[bottom];
        memmove(&g->lines[top + 1], &g->lines[top],
                (size_t)(bottom - top) * sizeof(NtLine));
        g->lines[top] = line_new(g->cols);
        line_free(&moved);
    }
    s->dirty = 1;
}

static void delete_lines(NtScreen *s, int count) {
    NtGrid *g = active_grid(s);
    if (count < 1) count = 1;
    if (count > s->bottom - g->cursor_row + 1) count = s->bottom - g->cursor_row + 1;
    int top = g->cursor_row;
    int bottom = s->bottom;
    for (int n = 0; n < count; n++) {
        NtLine moved = g->lines[top];
        memmove(&g->lines[top], &g->lines[top + 1],
                (size_t)(bottom - top) * sizeof(NtLine));
        g->lines[bottom] = line_new(g->cols);
        line_free(&moved);
    }
    s->dirty = 1;
}

static void insert_chars(NtScreen *s, int count) {
    NtGrid *g = active_grid(s);
    shift_right(&g->lines[g->cursor_row], g->cursor_col, count);
    s->dirty = 1;
}

static void delete_chars(NtScreen *s, int count) {
    NtGrid *g = active_grid(s);
    NtLine *line = &g->lines[g->cursor_row];
    if (count < 1) count = 1;
    if (count > g->cols - g->cursor_col) count = g->cols - g->cursor_col;
    memmove(&line->cells[g->cursor_col], &line->cells[g->cursor_col + count],
            (size_t)(g->cols - g->cursor_col - count) * sizeof(NtCell));
    erase_cells(line, g->cols - count, g->cols, s->cur_bg);
    s->dirty = 1;
}

static void erase_chars(NtScreen *s, int count) {
    NtGrid *g = active_grid(s);
    if (count < 1) count = 1;
    if (count > g->cols - g->cursor_col) count = g->cols - g->cursor_col;
    erase_cells(&g->lines[g->cursor_row], g->cursor_col, g->cursor_col + count,
                s->cur_bg);
    s->dirty = 1;
}

static void tab_forward(NtScreen *s, int count) {
    NtGrid *g = active_grid(s);
    if (count < 1) count = 1;
    for (int n = 0; n < count; n++) {
        int c = g->cursor_col + 1;
        while (c < g->cols - 1 && !(c % 8 == 0)) c++;
        g->cursor_col = c;
    }
    s->wrap_pending = 0;
}

static void save_cursor(NtScreen *s) {
    NtGrid *g = active_grid(s);
    g->saved_row = g->cursor_row;
    g->saved_col = g->cursor_col;
}

static void restore_cursor(NtScreen *s) {
    NtGrid *g = active_grid(s);
    g->cursor_row = g->saved_row;
    g->cursor_col = g->saved_col;
    clamp_cursor(s);
    s->wrap_pending = 0;
}

static void set_scroll_region(NtScreen *s, int top, int bottom) {
    NtGrid *g = active_grid(s);
    if (top < 0) top = 0;
    if (bottom < 0 || bottom >= g->rows) bottom = g->rows - 1;
    if (top >= bottom) return;
    s->top = top;
    s->bottom = bottom;
    move_to(s, 0, 0);
}

static void handle_csi(NtScreen *s, int final) {
    NtGrid *g = active_grid(s);
    int n = pget(s, 0, 1);
    int m = pget(s, 1, 1);

    switch (final) {
        case 'A':
            g->cursor_row -= (n < 1 ? 1 : n);
            if (g->cursor_row < (s->origin_mode ? s->top : 0)) {
                g->cursor_row = s->origin_mode ? s->top : 0;
            }
            s->wrap_pending = 0;
            break;
        case 'B':
            g->cursor_row += (n < 1 ? 1 : n);
            if (g->cursor_row > (s->origin_mode ? s->bottom : g->rows - 1)) {
                g->cursor_row = s->origin_mode ? s->bottom : g->rows - 1;
            }
            s->wrap_pending = 0;
            break;
        case 'C':
            g->cursor_col += (n < 1 ? 1 : n);
            if (g->cursor_col >= g->cols) g->cursor_col = g->cols - 1;
            s->wrap_pending = 0;
            break;
        case 'D':
            g->cursor_col -= (n < 1 ? 1 : n);
            if (g->cursor_col < 0) g->cursor_col = 0;
            s->wrap_pending = 0;
            break;
        case 'E':
            g->cursor_row += (n < 1 ? 1 : n);
            g->cursor_col = 0;
            if (g->cursor_row >= g->rows) g->cursor_row = g->rows - 1;
            s->wrap_pending = 0;
            break;
        case 'F':
            g->cursor_row -= (n < 1 ? 1 : n);
            g->cursor_col = 0;
            if (g->cursor_row < 0) g->cursor_row = 0;
            s->wrap_pending = 0;
            break;
        case 'G':
            move_to(s, g->cursor_row, (n < 1 ? 1 : n) - 1);
            break;
        case 'd':
            move_to(s, (n < 1 ? 1 : n) - 1, g->cursor_col);
            break;
        case 'e':
            move_to(s, g->cursor_row + (n < 1 ? 1 : n), g->cursor_col);
            break;
        case '`':
            move_to(s, g->cursor_row, (n < 1 ? 1 : n) - 1);
            break;
        case 'H':
        case 'f':
            move_to(s, (n < 1 ? 1 : n) - 1, (m < 1 ? 1 : m) - 1);
            break;
        case 'J': erase_display(s, pget(s, 0, 0)); break;
        case 'K': erase_line(s, pget(s, 0, 0)); break;
        case 'm': sgr(s); break;
        case 'r':
            set_scroll_region(s, (n < 1 ? 1 : n) - 1,
                              (pget(s, 1, g->rows) < 1 ||
                                       pget(s, 1, g->rows) > g->rows
                                   ? g->rows
                                   : pget(s, 1, g->rows)) -
                                  1);
            break;
        case 's': save_cursor(s); break;
        case 'u': restore_cursor(s); break;
        case 'h':
        case 'l':
            if (s->priv == '?') {
                for (int i = 0; i < pcount(s); i++) {
                    set_mode(s, pget(s, i, 0), final == 'h');
                }
            }
            break;
        case 'n':
            if (pget(s, 0, 0) == 6) {
                int row = g->cursor_row + 1;
                int col = g->cursor_col + 1;
                if (s->origin_mode) row -= s->top;
                char buf[64];
                snprintf(buf, sizeof(buf), "\x1b[%d;%dR", row, col);
                reply_reset(s);
                reply_puts(s, buf);
                reply_flush(s);
            } else if (pget(s, 0, 0) == 5) {
                reply_reset(s);
                reply_puts(s, "\x1b[0n");
                reply_flush(s);
            }
            break;
        case 'c':
            if (s->priv != '>') {
                reply_reset(s);
                reply_puts(s, "\x1b[?1;2c");
                reply_flush(s);
            }
            break;
        case '@': insert_chars(s, n); break;
        case 'P': delete_chars(s, n); break;
        case 'X': erase_chars(s, n); break;
        case 'L': insert_lines(s, n); break;
        case 'M': delete_lines(s, n); break;
        case 'S': scroll_up(s, n); break;
        case 'T': scroll_down(s, n); break;
        case 'Z': tab_forward(s, n); break;
        case 'b':
            if (g->cursor_col > 0 && g->lines[g->cursor_row].cols > 0) {
                NtCell last = g->lines[g->cursor_row].cells[g->cursor_col - 1];
                for (int i = 0; i < n; i++) {
                    if (last.cp == 0) break;
                    put_cp(s, last.cp);
                }
            }
            break;
        case 'g':
            /* 0 = clear tab at cursor, 3 = clear all: our tab stops are fixed */
            break;
        case 't':
            /* window manipulation: 22/23 title stack is not implemented */
            break;
        case 'q':
            /* DECSCUSR: cursor style is left to the host terminal */
            break;
        case 'p':
            if (s->priv == '!') {
                s->cur_fg = NT_DEFAULT;
                s->cur_bg = NT_DEFAULT;
                s->cur_attr = 0;
                s->autowrap = 1;
                s->insert_mode = 0;
                s->origin_mode = 0;
                s->top = 0;
                s->bottom = g->rows - 1;
            }
            break;
        default:
            break;
    }
    s->dirty = 1;
}

/* ── OSC / title / clipboard ──────────────────────────────────────────── */

static int b64_val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int base64_decode(const char *src, int len, char *out, int cap) {
    int v = 0, bits = 0, n = 0;
    for (int i = 0; i < len; i++) {
        int c = (unsigned char)src[i];
        if (c == '=' || c == '\n' || c == '\r' || c == ' ') continue;
        int d = b64_val(c);
        if (d < 0) continue;
        v = (v << 6) | d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n < cap) out[n++] = (char)((v >> bits) & 255);
        }
    }
    return n;
}

static int base64_encode(const char *src, int len, char *out, int cap) {
    static const char *tbl =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int n = 0;
    for (int i = 0; i < len; i += 3) {
        int a = (unsigned char)src[i];
        int b = (i + 1 < len) ? (unsigned char)src[i + 1] : 0;
        int c = (i + 2 < len) ? (unsigned char)src[i + 2] : 0;
        if (n + 4 > cap) break;
        out[n++] = tbl[a >> 2];
        out[n++] = tbl[((a & 3) << 4) | (b >> 4)];
        out[n++] = (i + 1 < len) ? tbl[((b & 15) << 2) | (c >> 6)] : '=';
        out[n++] = (i + 2 < len) ? tbl[c & 63] : '=';
    }
    return n;
}

static void osc_dispatch(NtScreen *s) {
    if (s->osc_len <= 0) return;
    char *body = s->osc;
    body[s->osc_len] = '\0';

    int sep = -1;
    for (int i = 0; i < s->osc_len; i++) {
        if (body[i] == ';') {
            sep = i;
            break;
        }
    }
    int code = 0;
    if (sep > 0) {
        for (int i = 0; i < sep; i++) {
            if (body[i] < '0' || body[i] > '9') break;
            code = code * 10 + (body[i] - '0');
        }
    } else if (sep < 0) {
        for (int i = 0; i < s->osc_len; i++) {
            if (body[i] < '0' || body[i] > '9') break;
            code = code * 10 + (body[i] - '0');
        }
    }

    if ((code == 0 || code == 2) && sep >= 0) {
        int n = s->osc_len - sep - 1;
        if (n < 0) n = 0;
        if (n > (int)sizeof(s->title) - 1) n = (int)sizeof(s->title) - 1;
        memcpy(s->title, body + sep + 1, (size_t)n);
        s->title[n] = '\0';
        s->dirty = 1;
    } else if (code == 52 && sep >= 0) {
        /* OSC 52 ; <selection> ; <base64> */
        int start = sep + 1;
        int semi = -1;
        for (int i = start; i < s->osc_len; i++) {
            if (body[i] == ';') {
                semi = i;
                break;
            }
        }
        int data_start = (semi >= 0) ? semi + 1 : start;
        if (data_start < s->osc_len && body[data_start] == '?') return;
        char *buf = xmalloc((size_t)(s->osc_len - data_start) + 1);
        int n = base64_decode(body + data_start, s->osc_len - data_start, buf,
                               s->osc_len - data_start + 1);
        if (n > 0) nt_clipboard_copy(buf, n);
        free(buf);
    }
}

static void osc_put(NtScreen *s, uint8_t b) {
    if (s->osc_len < NT_OSC_MAX - 1) s->osc[s->osc_len++] = (char)b;
}

/* ── UTF-8 ────────────────────────────────────────────────────────────── */

static void utf8_byte(NtScreen *s, uint8_t b) {
    if (s->u8_need == 0) {
        if (b < 0x80) {
            put_cp(s, b);
        } else if ((b & 0xe0) == 0xc0) {
            s->u8_cp = b & 0x1f;
            s->u8_min = 0x80;
            s->u8_need = 1;
        } else if ((b & 0xf0) == 0xe0) {
            s->u8_cp = b & 0x0f;
            s->u8_min = 0x800;
            s->u8_need = 2;
        } else if ((b & 0xf8) == 0xf0) {
            s->u8_cp = b & 0x07;
            s->u8_min = 0x10000;
            s->u8_need = 3;
        } else {
            put_cp(s, 0xfffd);
        }
        return;
    }
    if ((b & 0xc0) != 0x80) {
        s->u8_need = 0;
        put_cp(s, 0xfffd);
        utf8_byte(s, b);
        return;
    }
    s->u8_cp = (s->u8_cp << 6) | (uint32_t)(b & 0x3f);
    s->u8_need--;
    if (s->u8_need == 0) {
        uint32_t cp = s->u8_cp;
        if (cp < s->u8_min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
            cp = 0xfffd;
        }
        put_cp(s, cp);
    }
}

/* ── input parser ─────────────────────────────────────────────────────── */

static void feed_byte(NtScreen *s, uint8_t b) {
    switch (s->state) {
        case ST_GROUND:
            if (b == 0x1b) {
                s->state = ST_ESC;
            } else if (b < 0x20) {
                switch (b) {
                    case 0x07: break; /* BEL */
                    case 0x08: {
                        NtGrid *g = active_grid(s);
                        if (g->cursor_col > 0) g->cursor_col--;
                        s->wrap_pending = 0;
                        s->dirty = 1;
                        break;
                    }
                    case 0x09: tab_forward(s, 1); break;
                    case 0x0a:
                    case 0x0b:
                    case 0x0c: linefeed(s); break;
                    case 0x0d: {
                        active_grid(s)->cursor_col = 0;
                        s->wrap_pending = 0;
                        s->dirty = 1;
                        break;
                    }
                    default: break;
                }
            } else if (b == 0x7f) {
                /* DEL: ignored */
            } else {
                utf8_byte(s, b);
            }
            break;

        case ST_ESC:
            if (b == '[') {
                s->state = ST_CSI;
                s->nparams = 1;
                s->params[0] = -1;
                s->priv = 0;
                s->param_cur = -1;
            } else if (b == ']') {
                s->state = ST_OSC;
                s->osc_len = 0;
            } else if (b == 'P' || b == '^' || b == '_') {
                s->state = ST_DCS;
            } else if (b == '(' || b == ')' || b == '*' || b == '+') {
                s->state = ST_CHARSET;
            } else {
                s->state = ST_GROUND;
                switch (b) {
                    case '7': save_cursor(s); break;
                    case '8': restore_cursor(s); break;
                    case 'D': linefeed(s); break;
                    case 'E': {
                        active_grid(s)->cursor_col = 0;
                        linefeed(s);
                        break;
                    }
                    case 'M': reverse_index(s); break;
                    case 'c': {
                        s->cur_fg = NT_DEFAULT;
                        s->cur_bg = NT_DEFAULT;
                        s->cur_attr = 0;
                        s->autowrap = 1;
                        s->insert_mode = 0;
                        s->origin_mode = 0;
                        s->top = 0;
                        s->bottom = active_grid(s)->rows - 1;
                        grid_clear(active_grid(s), NT_DEFAULT);
                        s->dirty = 1;
                        break;
                    }
                    case '\\': break;
                    default: break;
                }
            }
            break;

        case ST_CSI:
            if (b >= 0x40 && b <= 0x7e) {
                s->state = ST_GROUND;
                if (s->nparams > 0) {
                    s->params[s->nparams - 1] = s->param_cur;
                }
                handle_csi(s, b);
            } else if (b == '?' || b == '>' || b == '!' || b == '=') {
                if (s->nparams == 1 && s->params[0] < 0) s->priv = b;
            } else if (b >= '0' && b <= '9') {
                if (s->param_cur < 0) s->param_cur = 0;
                if (s->param_cur < 1000000) {
                    s->param_cur = s->param_cur * 10 + (b - '0');
                }
            } else if (b == ';' || b == ':') {
                if (s->nparams < NT_MAX_PARAMS) {
                    s->params[s->nparams - 1] = s->param_cur;
                    s->nparams++;
                    s->params[s->nparams - 1] = -1;
                }
                s->param_cur = -1;
            } else if (b >= 0x20 && b <= 0x2f) {
                /* intermediate byte */
            } else if (b == 0x1b) {
                s->state = ST_ESC;
            }
            break;

        case ST_OSC:
            if (b == 0x07) {
                osc_dispatch(s);
                s->state = ST_GROUND;
            } else if (b == 0x1b) {
                s->state = ST_OSC_ESC;
            } else {
                osc_put(s, b);
            }
            break;

        case ST_OSC_ESC:
            if (b == '\\') {
                osc_dispatch(s);
                s->state = ST_GROUND;
            } else {
                osc_put(s, 0x1b);
                osc_put(s, b);
                s->state = ST_OSC;
            }
            break;

        case ST_DCS:
            if (b == 0x1b) s->state = ST_DCS_ESC;
            break;

        case ST_DCS_ESC:
            s->state = (b == '\\') ? ST_GROUND : ST_DCS;
            break;

        case ST_CHARSET:
            s->state = ST_GROUND;
            break;

        default:
            s->state = ST_GROUND;
            break;
    }
}

/* ── render ───────────────────────────────────────────────────────────── */

static int emit(char *out, int cap, int pos, const char *s) {
    size_t n = strlen(s);
    if (pos + (int)n > cap) return -1;
    memcpy(out + pos, s, n);
    return pos + (int)n;
}

static int emit_fmt(char *out, int cap, int pos, const char *fmt, int a) {
    char buf[128];
    int n = snprintf(buf, sizeof(buf), fmt, a);
    if (n < 0 || pos + n > cap) return -1;
    memcpy(out + pos, buf, (size_t)n);
    return pos + n;
}

static int encode_utf8(uint32_t cp, char *out) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xc0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xe0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        out[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    }
    out[0] = (char)(0xf0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
    out[3] = (char)(0x80 | (cp & 0x3f));
    return 4;
}

static int style_code(char *buf, size_t cap, int32_t fg, int32_t bg,
                      uint16_t attr) {
    size_t n = (size_t)snprintf(buf, cap, "\x1b[0");
    if (attr & ATTR_BOLD) n += (size_t)snprintf(buf + n, cap - n, ";1");
    if (attr & ATTR_DIM) n += (size_t)snprintf(buf + n, cap - n, ";2");
    if (attr & ATTR_ITALIC) n += (size_t)snprintf(buf + n, cap - n, ";3");
    if (attr & ATTR_UNDERLINE) n += (size_t)snprintf(buf + n, cap - n, ";4");
    if (attr & ATTR_BLINK) n += (size_t)snprintf(buf + n, cap - n, ";5");
    if (attr & ATTR_REVERSE) n += (size_t)snprintf(buf + n, cap - n, ";7");
    if (attr & ATTR_HIDDEN) n += (size_t)snprintf(buf + n, cap - n, ";8");
    if (attr & ATTR_STRIKE) n += (size_t)snprintf(buf + n, cap - n, ";9");
    if (fg != NT_DEFAULT) {
        if (fg & NT_RGB) {
            n += (size_t)snprintf(buf + n, cap - n, ";38;2;%d;%d;%d",
                                  (fg >> 16) & 255, (fg >> 8) & 255, fg & 255);
        } else if (fg < 8) {
            n += (size_t)snprintf(buf + n, cap - n, ";3%d", fg);
        } else if (fg < 16) {
            n += (size_t)snprintf(buf + n, cap - n, ";9%d", fg - 8);
        } else {
            n += (size_t)snprintf(buf + n, cap - n, ";38;5;%d", fg);
        }
    }
    if (bg != NT_DEFAULT) {
        if (bg & NT_RGB) {
            n += (size_t)snprintf(buf + n, cap - n, ";48;2;%d;%d;%d",
                                  (bg >> 16) & 255, (bg >> 8) & 255, bg & 255);
        } else if (bg < 8) {
            n += (size_t)snprintf(buf + n, cap - n, ";4%d", bg);
        } else if (bg < 16) {
            n += (size_t)snprintf(buf + n, cap - n, ";10%d", bg - 8);
        } else {
            n += (size_t)snprintf(buf + n, cap - n, ";48;5;%d", bg);
        }
    }
    n += (size_t)snprintf(buf + n, cap - n, "m");
    return (int)n;
}

static int in_selection(int r, int c, int r0, int c0, int r1, int c1) {
    if (r0 < 0 || r1 < 0) return 0;
    if (r0 > r1 || (r0 == r1 && c0 > c1)) {
        int tr = r0, tc = c0;
        r0 = r1;
        c0 = c1;
        r1 = tr;
        c1 = tc;
    }
    if (r < r0 || r > r1) return 0;
    if (r == r0 && c < c0) return 0;
    if (r == r1 && c > c1) return 0;
    return 1;
}

/* ── public API ───────────────────────────────────────────────────────── */

static NtScreen *screen_at(int64_t id) {
    if (id < 0 || id >= NT_MAX_SCREENS) return NULL;
    return g_screens[id];
}

int64_t nt_screen_new(int64_t rows, int64_t cols, int64_t scrollback) {
    if (rows < 1) rows = 1;
    if (rows > 1000) rows = 1000;
    if (cols < 1) cols = 1;
    if (cols > 2000) cols = 2000;
    if (scrollback < 0) scrollback = 0;
    if (scrollback > 200000) scrollback = 200000;

    int slot = -1;
    for (int i = 0; i < NT_MAX_SCREENS; i++) {
        if (g_screens[i] == NULL) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return -1;

    NtScreen *s = xcalloc(1, sizeof(NtScreen));
    grid_init(&s->primary, (int)rows, (int)cols);
    grid_init(&s->alt, (int)rows, (int)cols);
    s->sb_cap = (int)scrollback;
    s->sb = s->sb_cap ? xcalloc((size_t)s->sb_cap, sizeof(NtLine)) : NULL;
    s->sb_len = 0;
    s->sb_head = 0;
    s->scroll_offset = 0;
    s->top = 0;
    s->bottom = (int)rows - 1;
    s->autowrap = 1;
    s->cursor_visible = 1;
    s->cur_fg = NT_DEFAULT;
    s->cur_bg = NT_DEFAULT;
    s->cur_attr = 0;
    s->master_fd = -1;
    s->state = ST_GROUND;
    s->dirty = 1;
    g_screens[slot] = s;
    return slot;
}

void nt_screen_free(int64_t id) {
    NtScreen *s = screen_at(id);
    if (s == NULL) return;
    grid_free(&s->primary);
    grid_free(&s->alt);
    for (int i = 0; i < s->sb_len; i++) {
        NtLine *l = &s->sb[(s->sb_head + i) % s->sb_cap];
        line_free(l);
    }
    free(s->sb);
    free(s);
    g_screens[id] = NULL;
}

void nt_screen_set_master(int64_t id, int64_t fd) {
    NtScreen *s = screen_at(id);
    if (s != NULL) s->master_fd = (int)fd;
}

void nt_screen_feed(int64_t id, const char *data, int64_t len) {
    NtScreen *s = screen_at(id);
    if (s == NULL || data == NULL || len <= 0) return;
    for (int64_t i = 0; i < len; i++) {
        feed_byte(s, (uint8_t)data[i]);
    }
    s->dirty = 1;
}

void nt_screen_feed_str(int64_t id, const char *data, int64_t len) {
    nt_screen_feed(id, data, len);
}

void nt_screen_resize(int64_t id, int64_t rows, int64_t cols) {
    NtScreen *s = screen_at(id);
    if (s == NULL) return;
    if (rows < 1) rows = 1;
    if (rows > 1000) rows = 1000;
    if (cols < 1) cols = 1;
    if (cols > 2000) cols = 2000;
    int nr = (int)rows;
    int nc = (int)cols;

    for (int pass = 0; pass < 2; pass++) {
        NtGrid *g = pass == 0 ? &s->primary : &s->alt;
        for (int r = 0; r < g->rows; r++) line_resize(&g->lines[r], nc);
        if (nr > g->rows) {
            NtLine *lines = xcalloc((size_t)nr, sizeof(NtLine));
            memcpy(lines, g->lines, (size_t)g->rows * sizeof(NtLine));
            for (int r = g->rows; r < nr; r++) lines[r] = line_new(nc);
            free(g->lines);
            g->lines = lines;
            g->rows = nr;
        } else if (nr < g->rows) {
            g->cols = nc;
            while (g->cursor_row >= nr && g->rows > 0) {
                NtLine moved = g->lines[0];
                memmove(&g->lines[0], &g->lines[1],
                        (size_t)(g->rows - 1) * sizeof(NtLine));
                g->lines[g->rows - 1] = line_new(nc);
                if (pass == 0) {
                    sb_push(s, moved);
                } else {
                    line_free(&moved);
                }
                g->cursor_row--;
                g->saved_row--;
            }
            for (int r = nr; r < g->rows; r++) line_free(&g->lines[r]);
            g->rows = nr;
        }
        g->cols = nc;
        if (g->cursor_row >= g->rows) g->cursor_row = g->rows - 1;
        if (g->cursor_col >= g->cols) g->cursor_col = g->cols - 1;
        if (g->cursor_row < 0) g->cursor_row = 0;
        if (g->cursor_col < 0) g->cursor_col = 0;
        if (g->saved_row >= g->rows) g->saved_row = g->rows - 1;
        if (g->saved_col >= g->cols) g->saved_col = g->cols - 1;
        if (g->saved_row < 0) g->saved_row = 0;
        if (g->saved_col < 0) g->saved_col = 0;
    }
    s->top = 0;
    s->bottom = active_grid(s)->rows - 1;
    s->scroll_offset = 0;
    s->wrap_pending = 0;
    s->dirty = 1;
}

int64_t nt_screen_render(int64_t id, int64_t top_row, int64_t r0, int64_t c0,
                         int64_t r1, int64_t c1, char *out, int64_t cap) {
    NtScreen *s = screen_at(id);
    if (s == NULL || out == NULL || cap <= 0) return -1;
    NtGrid *g = active_grid(s);
    int pos = 0;
    char sgr_buf[160];
    int last_fg = 0x7fffffff, last_bg = 0x7fffffff;
    int last_attr = 0xffff;

    for (int r = 0; r < g->rows; r++) {
        pos = emit_fmt(out, (int)cap, pos, "\x1b[%d;1H", (int)(top_row + r));
        if (pos < 0) return -1;
        NtLine *line = visible_line(s, r);
        int cols = line ? line->cols : 0;
        last_fg = 0x7fffffff;
        last_bg = 0x7fffffff;
        last_attr = 0xffff;
        for (int c = 0; c < g->cols; c++) {
            int32_t fg = NT_DEFAULT, bg = NT_DEFAULT;
            uint16_t attr = 0;
            uint32_t cp = 0;
            if (line != NULL && c < cols) {
                NtCell *cell = &line->cells[c];
                if (cell->width == 0) continue; /* wide-char continuation */
                cp = cell->cp;
                fg = cell->fg;
                bg = cell->bg;
                attr = cell->attr;
            }
            if (in_selection(r, c, (int)r0, (int)c0, (int)r1, (int)c1)) {
                attr ^= ATTR_REVERSE;
            }
            if (fg != last_fg || bg != last_bg || attr != last_attr) {
                int n = style_code(sgr_buf, sizeof(sgr_buf), fg, bg, attr);
                if (pos + n > (int)cap) return -1;
                memcpy(out + pos, sgr_buf, (size_t)n);
                pos += n;
                last_fg = fg;
                last_bg = bg;
                last_attr = attr;
            }
            if (cp == 0) {
                if (pos + 1 > (int)cap) return -1;
                out[pos++] = ' ';
            } else {
                char u8[4];
                int n = encode_utf8(cp, u8);
                if (pos + n > (int)cap) return -1;
                memcpy(out + pos, u8, (size_t)n);
                pos += n;
            }
        }
        pos = emit(out, (int)cap, pos, "\x1b[0m\x1b[K");
        if (pos < 0) return -1;
    }
    pos = emit(out, (int)cap, pos, "\x1b[0m");
    return pos < 0 ? -1 : pos;
}

int64_t nt_screen_cursor_row(int64_t id) {
    NtScreen *s = screen_at(id);
    if (s == NULL) return 0;
    return active_grid(s)->cursor_row;
}

int64_t nt_screen_cursor_col(int64_t id) {
    NtScreen *s = screen_at(id);
    if (s == NULL) return 0;
    return active_grid(s)->cursor_col;
}

int64_t nt_screen_cell_info(int64_t id, int64_t row, int64_t col, NtCellInfo *out) {
    NtScreen *s = screen_at(id);
    if (s == NULL || out == NULL) return -1;
    NtGrid *g = active_grid(s);
    if (row < 0 || row >= g->rows || col < 0 || col >= g->cols) return -1;
    out->cp = 0;
    out->fg = NT_DEFAULT;
    out->bg = NT_DEFAULT;
    out->attr = 0;
    out->width = 1;
    NtLine *line = visible_line(s, (int)row);
    if (line == NULL || (int)col >= line->cols) return 0;
    NtCell *cell = &line->cells[col];
    out->cp = cell->cp;
    out->fg = cell->fg;
    out->bg = cell->bg;
    out->attr = cell->attr;
    out->width = cell->width;
    return 0;
}

int64_t nt_screen_scroll(int64_t id, int64_t delta) {
    NtScreen *s = screen_at(id);
    if (s == NULL) return 0;
    s->scroll_offset += (int)delta;
    if (s->scroll_offset > s->sb_len) s->scroll_offset = s->sb_len;
    if (s->scroll_offset < 0) s->scroll_offset = 0;
    s->dirty = 1;
    return s->scroll_offset;
}

int64_t nt_screen_scroll_offset(int64_t id) {
    NtScreen *s = screen_at(id);
    return s == NULL ? 0 : s->scroll_offset;
}

void nt_screen_scroll_reset(int64_t id) {
    NtScreen *s = screen_at(id);
    if (s == NULL) return;
    if (s->scroll_offset != 0) {
        s->scroll_offset = 0;
        s->dirty = 1;
    }
}

int64_t nt_screen_copy_to_clipboard(int64_t id, int64_t r0, int64_t c0,
                                    int64_t r1, int64_t c1) {
    NtScreen *s = screen_at(id);
    if (s == NULL) return 0;
    NtGrid *g = active_grid(s);
    if (r0 > r1 || (r0 == r1 && c0 > c1)) {
        int tr = (int)r0, tc = (int)c0;
        r0 = r1;
        c0 = c1;
        r1 = tr;
        c1 = tc;
    }
    if (r0 < 0) r0 = 0;
    if (r1 >= g->rows) r1 = g->rows - 1;
    if (r1 < r0) return 0;
    int maxlen = (int)(r1 - r0 + 1) * (g->cols + 1) + 1;
    char *buf = xmalloc((size_t)maxlen);
    int n = 0;
    for (int r = (int)r0; r <= (int)r1; r++) {
        NtLine *line = visible_line(s, r);
        int start = (r == (int)r0) ? (int)c0 : 0;
        int end = (r == (int)r1) ? (int)c1 : g->cols - 1;
        if (start < 0) start = 0;
        if (end >= g->cols) end = g->cols - 1;
        int last = start - 1;
        for (int c = start; c <= end; c++) {
            if (line == NULL || c >= line->cols) continue;
            if (line->cells[c].cp != 0) last = c;
        }
        for (int c = start; c <= last; c++) {
            if (line == NULL || c >= line->cols) continue;
            if (line->cells[c].width == 0) continue;
            uint32_t cp = line->cells[c].cp;
            if (cp == 0) cp = ' ';
            char u8[4];
            int k = encode_utf8(cp, u8);
            if (n + k < maxlen) {
                memcpy(buf + n, u8, (size_t)k);
                n += k;
            }
        }
        if (r < (int)r1) buf[n++] = '\n';
    }
    int64_t copied = nt_clipboard_copy(buf, n);
    free(buf);
    return copied > 0 ? copied : (int64_t)n;
}

int64_t nt_screen_title(int64_t id, char *out, int64_t cap) {
    NtScreen *s = screen_at(id);
    if (s == NULL || out == NULL || cap <= 0) return 0;
    size_t n = strlen(s->title);
    if ((int64_t)n >= cap) n = (size_t)cap - 1;
    memcpy(out, s->title, n);
    out[n] = '\0';
    return (int64_t)n;
}

int64_t nt_screen_flags(int64_t id) {
    NtScreen *s = screen_at(id);
    if (s == NULL) return 0;
    int f = 0;
    if (s->mouse_mode) f |= NT_FLAG_MOUSE;
    if (s->bracketed_paste) f |= NT_FLAG_BRACKETED_PASTE;
    if (s->use_alt) f |= NT_FLAG_ALT_SCREEN;
    if (s->cursor_visible) f |= NT_FLAG_CURSOR_VISIBLE;
    if (s->scroll_offset > 0) f |= NT_FLAG_SCROLLED;
    return f;
}

int64_t nt_screen_dirty(int64_t id) {
    NtScreen *s = screen_at(id);
    if (s == NULL) return 0;
    int d = s->dirty;
    s->dirty = 0;
    return d;
}

int64_t nt_screen_rows(int64_t id) {
    NtScreen *s = screen_at(id);
    return s == NULL ? 0 : active_grid(s)->rows;
}

int64_t nt_screen_cols(int64_t id) {
    NtScreen *s = screen_at(id);
    return s == NULL ? 0 : active_grid(s)->cols;
}

/* ── byte buffers ─────────────────────────────────────────────────────── */

int64_t nt_bytes_copy(char *dst, int64_t cap, const char *src, int64_t start,
                      int64_t end) {
    if (dst == NULL || src == NULL || cap <= 0) return -1;
    if (start < 0) start = 0;
    if (end < start) end = start;
    int64_t n = end - start;
    if (n > cap) n = cap;
    if (n > 0) memcpy(dst, src + start, (size_t)n);
    return n;
}

/* ── mouse ────────────────────────────────────────────────────────────── */

int64_t nt_mouse_parse(const char *data, int64_t len) {
    if (data == NULL || len < 6) return 0;
    if ((uint8_t)data[0] != 0x1b || data[1] != '[' || data[2] != '<') return 0;
    int64_t i = 3;
    int vals[3] = {0, 0, 0};
    for (int k = 0; k < 3; k++) {
        int any = 0;
        while (i < len && data[i] >= '0' && data[i] <= '9') {
            vals[k] = vals[k] * 10 + (data[i] - '0');
            i++;
            any = 1;
        }
        if (!any) return 0;
        if (k < 2) {
            if (i >= len || data[i] != ';') return 0;
            i++;
        }
    }
    if (i >= len) return 0;
    char final = data[i];
    if (final != 'M' && final != 'm') return 0;
    int64_t v = 1;
    v |= ((int64_t)(vals[0] & 0xff)) << 1;
    v |= ((int64_t)(vals[1] & 0xffff)) << 9;
    v |= ((int64_t)(vals[2] & 0xffff)) << 25;
    if (final == 'm') v |= (int64_t)1 << 41;
    return v;
}

/* ── clipboard ────────────────────────────────────────────────────────── */

int64_t nt_clipboard_copy(const char *data, int64_t len) {
    if (data == NULL || len <= 0) return 0;

#ifdef __APPLE__
    const char *cmd = "pbcopy";
#else
    const char *cmd = "wl-copy 2>/dev/null || xclip -selection clipboard 2>/dev/null";
#endif
    FILE *p = popen(cmd, "w");
    if (p != NULL) {
        size_t wrote = fwrite(data, 1, (size_t)len, p);
        int rc = pclose(p);
        if (rc == 0 && wrote == (size_t)len) return len;
    }

    /* Fallback: OSC 52 to the host terminal. */
    int cap = (int)((len + 2) / 3 * 4 + 16);
    char *enc = xmalloc((size_t)cap);
    int n = base64_encode(data, (int)len, enc, cap);
    char *seq = xmalloc((size_t)n + 16);
    int m = snprintf(seq, (size_t)n + 16, "\x1b]52;c;%.*s\x07", n, enc);
    if (m > 0) {
        ssize_t w = write(STDOUT_FILENO, seq, (size_t)m);
        (void)w;
    }
    free(seq);
    free(enc);
    return len;
}

int64_t nt_clipboard_paste(char *out, int64_t cap) {
    if (out == NULL || cap <= 1) return -1;
#ifdef __APPLE__
    const char *cmd = "pbpaste";
#else
    const char *cmd = "wl-paste --no-newline 2>/dev/null || xclip -selection clipboard -o 2>/dev/null";
#endif
    FILE *p = popen(cmd, "r");
    if (p == NULL) return -1;
    size_t n = fread(out, 1, (size_t)cap - 1, p);
    pclose(p);
    out[n] = '\0';
    return (int64_t)n;
}