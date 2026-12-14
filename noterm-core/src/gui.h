#ifndef NOTERM_GUI_H
#define NOTERM_GUI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Windowed front end (SDL3 + SDL3_ttf, loaded at run time).
 *
 * The GUI is driven by the Nolang event loop: it does not own a run loop of
 * its own. Every iteration the caller pumps SDL events (nt_gui_pump), feeds the
 * returned bytes into the same input parser the TUI uses, and asks for a frame
 * (nt_gui_draw). Input is normalised to xterm byte sequences, so tabs, mouse
 * selection, scrollback and paste behave exactly like the TUI build. */

/* 1 when SDL3 and SDL3_ttf could be loaded, 0 otherwise. */
int64_t nt_gui_available(void);

/* Open the window. `cols`/`rows` are the initial grid size. Returns 0 on
 * success, 1 when SDL3 is missing, 2 when the window/renderer cannot be
 * created, 3 when no usable monospace font was found, 4 when already open. */
int64_t nt_gui_open(int64_t cols, int64_t rows, const char *title);

void nt_gui_close(void);

/* Current grid size, derived from the window size and font metrics. */
int64_t nt_gui_rows(void);
int64_t nt_gui_cols(void);

/* Drain pending input into `out` (xterm bytes). Returns the byte count, or -1
 * when the user asked to close the window. Leftover bytes (a paste larger than
 * `cap`) are returned by the next call. */
int64_t nt_gui_pump(char *out, int64_t cap);

/* Draw one frame: `tabs` is '\n'-separated tab labels, `active` the selected
 * one, `status` the status-bar text. Selection coordinates are viewport
 * relative; pass -1 to disable. Returns 0 on success. */
int64_t nt_gui_draw(int64_t sid, const char *tabs, int64_t active,
                    const char *status, int64_t r0, int64_t c0, int64_t r1,
                    int64_t c1);

/* Force a full redraw on the next nt_gui_draw (used after resize / tab switch). */
void nt_gui_invalidate(void);

/* 1 when the front end wants a frame even without new terminal output
 * (used by the headless BMP dump); 0 otherwise. */
int64_t nt_gui_frame_due(void);

#ifdef __cplusplus
}
#endif

#endif