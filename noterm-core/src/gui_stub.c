/* Stub front end used when SDL3 is not part of the build.
 *
 * Keeping the symbols identical to gui.c means main.no can declare one set of
 * externals and be linked against either library. */
#include "gui.h"

int64_t nt_gui_available(void) { return 0; }

int64_t nt_gui_open(int64_t cols, int64_t rows, const char *title) {
    (void)cols;
    (void)rows;
    (void)title;
    return 1;
}

void nt_gui_close(void) {}

int64_t nt_gui_rows(void) { return 0; }

int64_t nt_gui_cols(void) { return 0; }

int64_t nt_gui_pump(char *out, int64_t cap) {
    (void)out;
    (void)cap;
    return -1;
}

void nt_gui_invalidate(void) {}

int64_t nt_gui_frame_due(void) { return 0; }

int64_t nt_gui_draw(int64_t sid, const char *tabs, int64_t active,
                    const char *status, int64_t r0, int64_t c0, int64_t r1,
                    int64_t c1) {
    (void)sid;
    (void)tabs;
    (void)active;
    (void)status;
    (void)r0;
    (void)c0;
    (void)r1;
    (void)c1;
    return -1;
}