/* noterm GUI front end: an SDL3 window that renders the VT grid.
 *
 * Design notes
 * ------------
 * - SDL3 / SDL3_ttf are loaded with dlopen, so the default `make build` keeps
 *   no external link dependency; only the GUI build links this file.
 * - Input is normalised into the byte sequences a terminal would send, so the
 *   Nolang side keeps using its existing input parser, tab shortcuts, mouse
 *   selection and bracketed paste handling unchanged.
 * - Cells come from nt_screen_cell_info(), which already accounts for the
 *   scrollback offset and the alt screen.
 */
#include "gui.h"

#include "vt.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#define GUI_MARGIN 8
#define GUI_FONT_PT 13.0f
#define GUI_GLYPH_CACHE 8192
#define GUI_INPUT_CAP (1 << 20)
#define GUI_MAX_CPS 512

typedef struct {
    bool (*Init)(SDL_InitFlags);
    void (*Quit)(void);
    SDL_Window *(*CreateWindow)(const char *, int, int, SDL_WindowFlags);
    void (*DestroyWindow)(SDL_Window *);
    SDL_Renderer *(*CreateRenderer)(SDL_Window *, const char *);
    void (*DestroyRenderer)(SDL_Renderer *);
    bool (*SetRenderDrawColor)(SDL_Renderer *, Uint8, Uint8, Uint8, Uint8);
    bool (*RenderClear)(SDL_Renderer *);
    bool (*RenderFillRect)(SDL_Renderer *, const SDL_FRect *);
    bool (*RenderTexture)(SDL_Renderer *, SDL_Texture *, const SDL_FRect *,
                          const SDL_FRect *);
    bool (*RenderPresent)(SDL_Renderer *);
    SDL_Surface *(*RenderReadPixels)(SDL_Renderer *, const SDL_Rect *);
    bool (*SaveBMP)(SDL_Surface *, const char *);
    SDL_Texture *(*CreateTextureFromSurface)(SDL_Renderer *, SDL_Surface *);
    SDL_Texture *(*CreateTexture)(SDL_Renderer *, SDL_PixelFormat,
                                  SDL_TextureAccess, int, int);
    bool (*SetRenderTarget)(SDL_Renderer *, SDL_Texture *);
    void (*DestroyTexture)(SDL_Texture *);
    void (*DestroySurface)(SDL_Surface *);
    bool (*SetTextureColorMod)(SDL_Texture *, Uint8, Uint8, Uint8);
    bool (*PollEvent)(SDL_Event *);
    bool (*WaitEventTimeout)(SDL_Event *, Sint32);
    bool (*GetWindowSizeInPixels)(SDL_Window *, int *, int *);
    bool (*GetWindowSize)(SDL_Window *, int *, int *);
    bool (*SetWindowTitle)(SDL_Window *, const char *);
    bool (*SetWindowSize)(SDL_Window *, int, int);
    bool (*SetWindowMinimumSize)(SDL_Window *, int, int);
    bool (*StartTextInput)(SDL_Window *);
    bool (*StopTextInput)(SDL_Window *);
    char *(*GetClipboardText)(void);
    void (*free)(void *);
    SDL_Keymod (*GetModState)(void);
    Uint64 (*GetTicks)(void);
} SdlApi;

typedef struct {
    bool (*Init)(void);
    void (*Quit)(void);
    TTF_Font *(*OpenFont)(const char *, float);
    TTF_Font *(*OpenFontIndex)(const char *, float, long);
    void (*CloseFont)(TTF_Font *);
    int (*GetFontHeight)(const TTF_Font *);
    int (*GetFontAscent)(const TTF_Font *);
    bool (*FontHasGlyph)(TTF_Font *, Uint32);
    bool (*GetGlyphMetrics)(TTF_Font *, Uint32, int *, int *, int *, int *, int *);
    SDL_Surface *(*RenderGlyph_Blended)(TTF_Font *, Uint32, SDL_Color);
} TtfApi;

typedef struct {
    Uint32 cp;
    SDL_Texture *tex;
    int w, h;
    int minx, miny;
} Glyph;

typedef struct {
    int loaded;
    void *sdl_handle;
    void *ttf_handle;
    SdlApi sdl;
    TtfApi ttf;

    int open;
    int quit;
    SDL_Window *window;
    SDL_Renderer *renderer;
    TTF_Font *mono;
    TTF_Font *cjk;

    float scale;
    int cell_w;
    int cell_h;
    int baseline;
    int tab_h;
    int status_h;

    int logical_w, logical_h;
    int pixel_w, pixel_h;
    int rows, cols;

    int mouse_down;
    int last_px, last_py;
    int alt_active;

    Glyph glyphs[GUI_GLYPH_CACHE];
    char title[256];

    /* NOTERM_GUI_DUMP=<path>: save one frame as BMP and quit. Used by the
     * headless smoke check (SDL_VIDEODRIVER=dummy). */
    char dump_path[512];
    Uint64 started;
    int dump_done;
    int frame_due;

    char input[GUI_INPUT_CAP];
    size_t input_len;
} Gui;

static Gui g;

/* ── library loading ─────────────────────────────────────────────────── */

static void *open_first(const char *const *paths) {
    for (int i = 0; paths[i] != NULL; i++) {
        void *h = dlopen(paths[i], RTLD_NOW | RTLD_LOCAL);
        if (h != NULL) return h;
    }
    return NULL;
}

static void unload(void) {
    if (g.sdl_handle != NULL) dlclose(g.sdl_handle);
    if (g.ttf_handle != NULL) dlclose(g.ttf_handle);
    g.sdl_handle = NULL;
    g.ttf_handle = NULL;
}

static int load_libs(void) {
    if (g.loaded < 0) return 0;
    if (g.loaded > 0) return 1;
#if defined(__APPLE__)
    static const char *const sdl_paths[] = {
        "/opt/homebrew/lib/libSDL3.dylib", "/usr/local/lib/libSDL3.dylib",
        "libSDL3.0.dylib", "libSDL3.dylib", NULL,
    };
    static const char *const ttf_paths[] = {
        "/opt/homebrew/lib/libSDL3_ttf.dylib",
        "/usr/local/lib/libSDL3_ttf.dylib", "libSDL3_ttf.0.dylib",
        "libSDL3_ttf.dylib", NULL,
    };
#else
    static const char *const sdl_paths[] = {
        "libSDL3.so.0", "libSDL3.so", "/usr/lib/libSDL3.so.0",
        "/usr/lib/x86_64-linux-gnu/libSDL3.so.0",
        "/usr/lib/aarch64-linux-gnu/libSDL3.so.0", NULL,
    };
    static const char *const ttf_paths[] = {
        "libSDL3_ttf.so.0", "libSDL3_ttf.so",
        "/usr/lib/x86_64-linux-gnu/libSDL3_ttf.so.0",
        "/usr/lib/aarch64-linux-gnu/libSDL3_ttf.so.0", NULL,
    };
#endif
    g.sdl_handle = open_first(sdl_paths);
    if (g.sdl_handle == NULL) {
        fprintf(stderr, "noterm: cannot load SDL3 (%s)\n", dlerror());
        g.loaded = -1;
        return 0;
    }
    g.ttf_handle = open_first(ttf_paths);
    if (g.ttf_handle == NULL) {
        fprintf(stderr, "noterm: cannot load SDL3_ttf (%s)\n", dlerror());
        unload();
        g.loaded = -1;
        return 0;
    }

/* A missing symbol downgrades the build to "GUI unavailable" instead of
 * crashing at run time. */
#define LOAD_SDL(name)                                                       \
    do {                                                                     \
        *(void **)(&g.sdl.name) = dlsym(g.sdl_handle, "SDL_" #name);         \
        if (g.sdl.name == NULL) {                                            \
            fprintf(stderr, "noterm: missing symbol SDL_%s\n", #name);       \
            unload();                                                        \
            g.loaded = -1;                                                   \
            return 0;                                                        \
        }                                                                    \
    } while (0)

#define LOAD_TTF(name)                                                       \
    do {                                                                     \
        *(void **)(&g.ttf.name) = dlsym(g.ttf_handle, "TTF_" #name);         \
        if (g.ttf.name == NULL) {                                            \
            fprintf(stderr, "noterm: missing symbol TTF_%s\n", #name);       \
            unload();                                                        \
            g.loaded = -1;                                                   \
            return 0;                                                        \
        }                                                                    \
    } while (0)

    LOAD_SDL(Init);
    LOAD_SDL(Quit);
    LOAD_SDL(CreateWindow);
    LOAD_SDL(DestroyWindow);
    LOAD_SDL(CreateRenderer);
    LOAD_SDL(DestroyRenderer);
    LOAD_SDL(SetRenderDrawColor);
    LOAD_SDL(RenderClear);
    LOAD_SDL(RenderFillRect);
    LOAD_SDL(RenderTexture);
    LOAD_SDL(RenderPresent);
    LOAD_SDL(RenderReadPixels);
    LOAD_SDL(SaveBMP);
    LOAD_SDL(CreateTextureFromSurface);
    LOAD_SDL(CreateTexture);
    LOAD_SDL(SetRenderTarget);
    LOAD_SDL(DestroyTexture);
    LOAD_SDL(DestroySurface);
    LOAD_SDL(SetTextureColorMod);
    LOAD_SDL(PollEvent);
    LOAD_SDL(WaitEventTimeout);
    LOAD_SDL(GetWindowSizeInPixels);
    LOAD_SDL(GetWindowSize);
    LOAD_SDL(SetWindowTitle);
    LOAD_SDL(SetWindowSize);
    LOAD_SDL(SetWindowMinimumSize);
    LOAD_SDL(StartTextInput);
    LOAD_SDL(StopTextInput);
    LOAD_SDL(GetClipboardText);
    LOAD_SDL(free);
    LOAD_SDL(GetModState);
    LOAD_SDL(GetTicks);

    LOAD_TTF(Init);
    LOAD_TTF(Quit);
    LOAD_TTF(OpenFont);
    LOAD_TTF(CloseFont);
    LOAD_TTF(GetFontHeight);
    LOAD_TTF(GetFontAscent);
    LOAD_TTF(FontHasGlyph);
    LOAD_TTF(GetGlyphMetrics);
    LOAD_TTF(RenderGlyph_Blended);
#undef LOAD_SDL
#undef LOAD_TTF

    /* Optional: newer SDL3_ttf dropped TTF_OpenFontIndex in favour of
     * TTF_OpenFont. Keep the face index when the symbol is there. */
    *(void **)(&g.ttf.OpenFontIndex) = dlsym(g.ttf_handle, "TTF_OpenFontIndex");

    g.loaded = 1;
    return 1;
}

/* ── fonts and metrics ───────────────────────────────────────────────── */

static TTF_Font *open_font(const char *const *paths, float size) {
    for (int i = 0; paths[i] != NULL; i++) {
        TTF_Font *f = g.ttf.OpenFontIndex != NULL
                          ? g.ttf.OpenFontIndex(paths[i], size, 0)
                          : g.ttf.OpenFont(paths[i], size);
        if (f != NULL) return f;
    }
    return NULL;
}

static int open_fonts(void) {
#if defined(__APPLE__)
    static const char *const mono_paths[] = {
        "/System/Library/Fonts/Menlo.ttc",
        "/System/Library/Fonts/SFNSMono.ttf",
        "/System/Library/Fonts/Monaco.ttf",
        "/System/Library/Fonts/Supplemental/Andale Mono.ttf", NULL,
    };
    static const char *const cjk_paths[] = {
        "/System/Library/Fonts/PingFang.ttc",
        "/System/Library/Fonts/Hiragino Sans GB.ttc",
        "/System/Library/Fonts/STHeiti Light.ttc",
        "/System/Library/Fonts/Songti.ttc",
        "/System/Library/Fonts/Supplemental/Arial Unicode.ttf", NULL,
    };
#else
    static const char *const mono_paths[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
        "/usr/share/fonts/opentype/noto/NotoSansMono-Regular.ttf", NULL,
    };
    static const char *const cjk_paths[] = {
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
        "/usr/share/fonts/truetype/arphic/uming.ttc", NULL,
    };
#endif
    float size = GUI_FONT_PT * (g.scale > 0 ? g.scale : 1.0f);
    g.mono = open_font(mono_paths, size);
    if (g.mono == NULL) return 0;
    g.cjk = open_font(cjk_paths, size);
    return 1;
}

static void compute_metrics(void) {
    int adv = 0, minx = 0, maxx = 0, miny = 0, maxy = 0;
    float s = g.scale > 0 ? g.scale : 1.0f;
    g.ttf.GetGlyphMetrics(g.mono, 'M', &minx, &maxx, &miny, &maxy, &adv);
    int fh = g.ttf.GetFontHeight(g.mono);
    int asc = g.ttf.GetFontAscent(g.mono);
    if (adv <= 0) adv = (int)(GUI_FONT_PT * s * 0.6f);
    if (fh <= 0) fh = (int)(GUI_FONT_PT * s * 1.3f);
    if (asc <= 0) asc = fh * 4 / 5;

    int pad = (int)(2 * s);
    g.cell_w = adv;
    g.cell_h = fh + pad * 2;
    g.baseline = pad + asc;
    g.tab_h = g.cell_h + (int)(8 * s);
    g.status_h = g.cell_h + (int)(4 * s);
}

static void update_scale(void) {
    int lw = 0, lh = 0, pw = 0, ph = 0;
    g.sdl.GetWindowSize(g.window, &lw, &lh);
    g.sdl.GetWindowSizeInPixels(g.window, &pw, &ph);
    if (lw <= 0) lw = pw;
    if (lh <= 0) lh = ph;
    g.logical_w = lw;
    g.logical_h = lh;
    g.pixel_w = pw;
    g.pixel_h = ph;
    g.scale = (lw > 0 && pw > 0) ? (float)pw / (float)lw : 1.0f;
    if (g.scale <= 0) g.scale = 1.0f;
}

static void update_grid(void) {
    int margin = (int)(GUI_MARGIN * g.scale);
    int avail_w = g.pixel_w - margin * 2;
    int avail_h = g.pixel_h - margin * 2 - g.tab_h - g.status_h;
    int cols = avail_w / (g.cell_w > 0 ? g.cell_w : 1);
    int rows = avail_h / (g.cell_h > 0 ? g.cell_h : 1);
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;
    g.cols = cols;
    g.rows = rows;
}

/* ── input queue ─────────────────────────────────────────────────────── */

static void queue_bytes(const char *data, size_t len) {
    if (len == 0) return;
    if (len > GUI_INPUT_CAP) {
        data += len - GUI_INPUT_CAP;
        len = GUI_INPUT_CAP;
    }
    if (g.input_len + len > GUI_INPUT_CAP) {
        size_t drop = g.input_len + len - GUI_INPUT_CAP;
        memmove(g.input, g.input + drop, g.input_len - drop);
        g.input_len -= drop;
    }
    memcpy(g.input + g.input_len, data, len);
    g.input_len += len;
}

static void queue_str(const char *s) { queue_bytes(s, strlen(s)); }

static void queue_csi_mod(char final, int mod) {
    if (mod <= 1) {
        char b[3] = {0x1b, '[', final};
        queue_bytes(b, 3);
        return;
    }
    char b[16];
    int n = snprintf(b, sizeof(b), "\x1b[1;%d%c", mod, final);
    queue_bytes(b, (size_t)n);
}

static void queue_tilde(int code, int mod) {
    char b[32];
    int n;
    if (mod <= 1) {
        n = snprintf(b, sizeof(b), "\x1b[%d~", code);
    } else {
        n = snprintf(b, sizeof(b), "\x1b[%d;%d~", code, mod);
    }
    queue_bytes(b, (size_t)n);
}

static void paste_from_clipboard(void) {
    char *text = g.sdl.GetClipboardText();
    if (text == NULL) return;
    queue_str("\x1b[200~");
    queue_bytes(text, strlen(text));
    queue_str("\x1b[201~");
    g.sdl.free(text);
}

/* ── key mapping ─────────────────────────────────────────────────────── */

static void handle_keydown(const SDL_KeyboardEvent *k) {
    SDL_Keymod m = k->mod;
    int ctrl = (m & SDL_KMOD_CTRL) != 0;
    int alt = (m & SDL_KMOD_ALT) != 0;
    int shift = (m & SDL_KMOD_SHIFT) != 0;
    int gui = (m & SDL_KMOD_GUI) != 0;
    SDL_Keycode key = k->key;

    g.alt_active = alt;

    if (gui) {
        /* macOS shortcuts: normalize into the byte stream the Nolang side
         * already understands, so key handling stays in one place. */
        if (key == SDLK_V) {
            paste_from_clipboard();
            return;
        }
        if (key == SDLK_Q) {
            g.quit = 1;
            return;
        }
        if (key == SDLK_N || key == SDLK_W) {
            char b = (key == SDLK_N) ? 14 : 23; /* Ctrl+N / Ctrl+W */
            queue_bytes(&b, 1);
            return;
        }
        if (key >= SDLK_1 && key <= SDLK_9) {
            char seq[2] = { 0x1b, (char)('1' + (key - SDLK_1)) };
            queue_bytes(seq, 2); /* ESC + digit: switch tab */
            return;
        }
        return; /* other Cmd shortcuts belong to the system */
    }

    if (ctrl && shift && key == SDLK_V) {
        paste_from_clipboard();
        return;
    }

    if (ctrl && !alt) {
        if (key >= SDLK_A && key <= SDLK_Z) {
            char b = (char)(key - SDLK_A + 1);
            queue_bytes(&b, 1);
            return;
        }
        switch (key) {
        case SDLK_SPACE:
        case SDLK_2:
        case SDLK_AT: {
            char b = 0;
            queue_bytes(&b, 1);
            return;
        }
        case SDLK_LEFTBRACKET: {
            char b = 0x1b;
            queue_bytes(&b, 1);
            return;
        }
        case SDLK_BACKSLASH: {
            char b = 0x1c;
            queue_bytes(&b, 1);
            return;
        }
        case SDLK_RIGHTBRACKET: {
            char b = 0x1d;
            queue_bytes(&b, 1);
            return;
        }
        case SDLK_SLASH:
        case SDLK_MINUS: {
            char b = 0x1f;
            queue_bytes(&b, 1);
            return;
        }
        default:
            break;
        }
    }

    if (alt && !ctrl && ((key >= SDLK_A && key <= SDLK_Z) ||
                         (key >= SDLK_0 && key <= SDLK_9))) {
        char b = 0x1b;
        queue_bytes(&b, 1);
        if (key <= SDLK_Z) {
            char c = (char)((shift ? 'A' : 'a') + (key - SDLK_A));
            queue_bytes(&c, 1);
        } else {
            char c = (char)('0' + (key - SDLK_0));
            queue_bytes(&c, 1);
        }
        return;
    }

    int mod = 1 + (shift ? 1 : 0) + (alt ? 2 : 0) + (ctrl ? 4 : 0);

    switch (key) {
    case SDLK_RETURN:
    case SDLK_KP_ENTER: {
        char b = '\r';
        queue_bytes(&b, 1);
        return;
    }
    case SDLK_BACKSPACE: {
        char b = 0x7f;
        queue_bytes(&b, 1);
        return;
    }
    case SDLK_TAB:
        if (shift) {
            queue_str("\x1b[Z");
        } else {
            char b = '\t';
            queue_bytes(&b, 1);
        }
        return;
    case SDLK_ESCAPE: {
        char b = 0x1b;
        queue_bytes(&b, 1);
        return;
    }
    case SDLK_LEFT:
        queue_csi_mod('D', mod);
        return;
    case SDLK_RIGHT:
        queue_csi_mod('C', mod);
        return;
    case SDLK_UP:
        queue_csi_mod('A', mod);
        return;
    case SDLK_DOWN:
        queue_csi_mod('B', mod);
        return;
    case SDLK_HOME:
        queue_csi_mod('H', mod);
        return;
    case SDLK_END:
        queue_csi_mod('F', mod);
        return;
    case SDLK_PAGEUP:
        queue_tilde(5, mod);
        return;
    case SDLK_PAGEDOWN:
        queue_tilde(6, mod);
        return;
    case SDLK_INSERT:
        queue_tilde(2, mod);
        return;
    case SDLK_DELETE:
        queue_tilde(3, mod);
        return;
    case SDLK_F1:
    case SDLK_F2:
    case SDLK_F3:
    case SDLK_F4: {
        char b[3] = {0x1b, 'O', (char)('P' + (key - SDLK_F1))};
        queue_bytes(b, 3);
        return;
    }
    case SDLK_F5:
    case SDLK_F6:
    case SDLK_F7:
    case SDLK_F8:
    case SDLK_F9:
    case SDLK_F10:
    case SDLK_F11:
    case SDLK_F12: {
        static const int codes[8] = {15, 17, 18, 19, 20, 21, 23, 24};
        queue_tilde(codes[key - SDLK_F5], mod);
        return;
    }
    default:
        return;
    }
}

/* ── colours ─────────────────────────────────────────────────────────── */

typedef struct {
    Uint8 r, g, b;
} Rgb;

static const Rgb ANSI16[16] = {
    {0x1e, 0x1e, 0x2e}, {0xe0, 0x5c, 0x5c}, {0x7e, 0xc6, 0x7e},
    {0xe0, 0xc5, 0x6a}, {0x6a, 0x9f, 0xe0}, {0xc0, 0x86, 0xe0},
    {0x5f, 0xc6, 0xc6}, {0xd0, 0xd0, 0xd8}, {0x6c, 0x6c, 0x80},
    {0xff, 0x7b, 0x72}, {0x9b, 0xe8, 0x8a}, {0xf2, 0xd6, 0x7a},
    {0x8a, 0xbe, 0xff}, {0xd6, 0xa0, 0xff}, {0x8a, 0xe0, 0xe0},
    {0xff, 0xff, 0xff},
};

static Rgb xterm256(int idx) {
    if (idx < 16) return ANSI16[idx];
    if (idx < 232) {
        int i = idx - 16;
        static const int steps[6] = {0, 95, 135, 175, 215, 255};
        Rgb c = {(Uint8)steps[i / 36], (Uint8)steps[(i / 6) % 6],
                 (Uint8)steps[i % 6]};
        return c;
    }
    int v = 8 + (idx - 232) * 10;
    Rgb c = {(Uint8)v, (Uint8)v, (Uint8)v};
    return c;
}

static Rgb resolve(int32_t c, Rgb def) {
    if (c == -1) return def;
    if ((c & 0x01000000) != 0) {
        Rgb rgb = {(Uint8)((c >> 16) & 255), (Uint8)((c >> 8) & 255),
                   (Uint8)(c & 255)};
        return rgb;
    }
    if (c >= 0 && c < 256) return xterm256(c);
    return def;
}

static Rgb fade(Rgb c, float f) {
    Rgb o = {(Uint8)(c.r * f), (Uint8)(c.g * f), (Uint8)(c.b * f)};
    return o;
}

/* ── glyph cache ─────────────────────────────────────────────────────── */

static TTF_Font *font_for(Uint32 cp) {
    if (g.ttf.FontHasGlyph(g.mono, cp)) return g.mono;
    if (g.cjk != NULL && g.ttf.FontHasGlyph(g.cjk, cp)) return g.cjk;
    return g.mono; /* draw .notdef rather than a hole */
}

static Glyph *glyph_for(Uint32 cp) {
    if (cp == 0) return NULL;
    unsigned h = (cp * 2654435761u) % GUI_GLYPH_CACHE;
    for (int i = 0; i < GUI_GLYPH_CACHE; i++) {
        Glyph *gl = &g.glyphs[(h + (unsigned)i) % GUI_GLYPH_CACHE];
        if (gl->cp == cp) return gl;
        if (gl->tex == NULL) break;
    }

    TTF_Font *font = font_for(cp);
    SDL_Color white = {255, 255, 255, 255};
    SDL_Surface *surf = g.ttf.RenderGlyph_Blended(font, cp, white);
    if (surf == NULL) return NULL;
    SDL_Texture *tex = g.sdl.CreateTextureFromSurface(g.renderer, surf);
    int w = surf->w, hgt = surf->h;
    g.sdl.DestroySurface(surf);
    if (tex == NULL) return NULL;

    int minx = 0, maxx = 0, miny = 0, maxy = 0, adv = 0;
    g.ttf.GetGlyphMetrics(font, cp, &minx, &maxx, &miny, &maxy, &adv);

    for (int i = 0; i < GUI_GLYPH_CACHE; i++) {
        Glyph *slot = &g.glyphs[(h + (unsigned)i) % GUI_GLYPH_CACHE];
        if (slot->tex == NULL) {
            slot->cp = cp;
            slot->tex = tex;
            slot->w = w;
            slot->h = hgt;
            slot->minx = minx;
            slot->miny = miny;
            return slot;
        }
    }
    g.sdl.DestroyTexture(tex);
    return NULL;
}

/* ── drawing helpers ─────────────────────────────────────────────────── */

static void fill_rect(int x, int y, int w, int h, Rgb c) {
    if (w <= 0 || h <= 0) return;
    SDL_FRect r = {(float)x, (float)y, (float)w, (float)h};
    g.sdl.SetRenderDrawColor(g.renderer, c.r, c.g, c.b, 255);
    g.sdl.RenderFillRect(g.renderer, &r);
}

static int utf8_next(const char *s, size_t len, size_t *i, Uint32 *cp) {
    if (*i >= len) return 0;
    unsigned char c = (unsigned char)s[*i];
    if (c < 0x80) {
        *cp = c;
        *i += 1;
        return 1;
    }
    int need;
    Uint32 v;
    if ((c & 0xE0) == 0xC0) {
        need = 1;
        v = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        need = 2;
        v = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        need = 3;
        v = c & 0x07;
    } else {
        *cp = '?';
        *i += 1;
        return 1;
    }
    if (*i + (size_t)need >= len) {
        *cp = '?';
        *i += 1;
        return 1;
    }
    for (int k = 1; k <= need; k++) {
        unsigned char cc = (unsigned char)s[*i + (size_t)k];
        if ((cc & 0xC0) != 0x80) {
            *cp = '?';
            *i += 1;
            return 1;
        }
        v = (v << 6) | (cc & 0x3F);
    }
    *i += (size_t)need + 1;
    *cp = v;
    return 1;
}

static int decode_cps(const char *text, Uint32 *out, int cap) {
    size_t len = strlen(text);
    size_t i = 0;
    int n = 0;
    Uint32 cp = 0;
    while (i < len && n < cap && utf8_next(text, len, &i, &cp)) out[n++] = cp;
    return n;
}

static void draw_cp(Uint32 cp, int x, int y, Rgb color) {
    Glyph *gl = glyph_for(cp);
    if (gl == NULL) return;
    g.sdl.SetTextureColorMod(gl->tex, color.r, color.g, color.b);
    SDL_FRect dst = {(float)(x + gl->minx), (float)(y + gl->miny),
                     (float)gl->w, (float)gl->h};
    g.sdl.RenderTexture(g.renderer, gl->tex, NULL, &dst);
}

/* Draws cps[from..to) one cell per codepoint. */
static void draw_cps(const Uint32 *cps, int from, int to, int x, int y, Rgb c) {
    for (int i = from; i < to; i++) {
        if (cps[i] != ' ') draw_cp(cps[i], x, y, c);
        x += g.cell_w;
    }
}

/* ── mouse ───────────────────────────────────────────────────────────── */

static void cell_at(float lx, float ly, int *col, int *row) {
    float s = g.scale > 0 ? g.scale : 1.0f;
    int margin = (int)(GUI_MARGIN * s);
    int px = (int)(lx * s);
    int py = (int)(ly * s);
    int c = (px - margin) / (g.cell_w > 0 ? g.cell_w : 1) + 1;
    int r = (py - margin - g.tab_h) / (g.cell_h > 0 ? g.cell_h : 1) + 2;
    if (c < 1) c = 1;
    if (r < 1) r = 1;
    if (r > g.rows + 2) r = g.rows + 2;
    if (c > g.cols) c = g.cols;
    *col = c;
    *row = r;
}

static void emit_mouse(int b, int x, int y, int release) {
    char buf[48];
    int n = snprintf(buf, sizeof(buf), "\x1b[<%d;%d;%d%c", b, x, y,
                     release ? 'm' : 'M');
    queue_bytes(buf, (size_t)n);
}

static void handle_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        g.quit = 1;
        return;
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        update_scale();
        update_grid();
        return;
    case SDL_EVENT_KEY_DOWN:
        if (!e->key.repeat) handle_keydown(&e->key);
        return;
    case SDL_EVENT_KEY_UP:
        if (e->key.key == SDLK_LALT || e->key.key == SDLK_RALT) {
            g.alt_active = 0;
        } else if ((e->key.mod & SDL_KMOD_ALT) == 0) {
            g.alt_active = 0;
        }
        return;
    case SDL_EVENT_TEXT_INPUT: {
        SDL_Keymod m = g.sdl.GetModState();
        if (g.alt_active ||
            (m & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI))) {
            return;
        }
        queue_str(e->text.text);
        return;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        if (e->button.button != SDL_BUTTON_LEFT) return;
        int x, y;
        cell_at(e->button.x, e->button.y, &x, &y);
        g.mouse_down = 1;
        g.last_px = x;
        g.last_py = y;
        emit_mouse(0, x, y, 0);
        return;
    }
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (e->button.button != SDL_BUTTON_LEFT || !g.mouse_down) return;
        int x, y;
        cell_at(e->button.x, e->button.y, &x, &y);
        g.mouse_down = 0;
        emit_mouse(0, x, y, 1);
        return;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        if (!g.mouse_down) return;
        int x, y;
        cell_at(e->motion.x, e->motion.y, &x, &y);
        if (x == g.last_px && y == g.last_py) return;
        g.last_px = x;
        g.last_py = y;
        emit_mouse(32, x, y, 0);
        return;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
        int x, y;
        cell_at(e->wheel.mouse_x, e->wheel.mouse_y, &x, &y);
        int steps = (int)(e->wheel.y > 0 ? e->wheel.y : -e->wheel.y);
        if (steps < 1) steps = 1;
        if (steps > 6) steps = 6;
        int b = e->wheel.y > 0 ? 64 : 65;
        for (int i = 0; i < steps; i++) emit_mouse(b, x, y, 0);
        return;
    }
    default:
        return;
    }
}

/* ── public API ──────────────────────────────────────────────────────── */

int64_t nt_gui_available(void) { return load_libs() ? 1 : 0; }

int64_t nt_gui_open(int64_t cols, int64_t rows, const char *title) {
    if (g.open) return 4;
    if (!load_libs()) return 1;
    if (!g.sdl.Init(SDL_INIT_VIDEO)) return 2;

    g.window = g.sdl.CreateWindow(title != NULL ? title : "noterm",
                                  (int)(cols * 8 + 32), (int)(rows * 16 + 64),
                                  SDL_WINDOW_RESIZABLE |
                                      SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (g.window == NULL) {
        g.sdl.Quit();
        return 2;
    }
    g.renderer = g.sdl.CreateRenderer(g.window, NULL);
    if (g.renderer == NULL) {
        /* The dummy video driver has no accelerated renderer. */
        g.renderer = g.sdl.CreateRenderer(g.window, "software");
    }
    if (g.renderer == NULL) {
        g.sdl.DestroyWindow(g.window);
        g.window = NULL;
        g.sdl.Quit();
        return 2;
    }
    update_scale();
    if (!g.ttf.Init() || !open_fonts()) {
        g.sdl.DestroyRenderer(g.renderer);
        g.sdl.DestroyWindow(g.window);
        g.renderer = NULL;
        g.window = NULL;
        g.ttf.Quit();
        g.sdl.Quit();
        return 3;
    }
    compute_metrics();
    update_grid();

    int margin = (int)(GUI_MARGIN * g.scale);
    int w = margin * 2 + (int)cols * g.cell_w;
    int h = margin * 2 + g.tab_h + g.status_h + (int)rows * g.cell_h;
    g.sdl.SetWindowSize(g.window, w, h);
    g.sdl.SetWindowMinimumSize(g.window, w / 2, h / 2);

    g.sdl.StartTextInput(g.window);

    g.open = 1;
    g.quit = 0;
    g.input_len = 0;
    g.dump_done = 0;
    g.frame_due = 0;
    g.started = g.sdl.GetTicks();
    g.dump_path[0] = '\0';
    g.title[0] = '\0';
    const char *dump = getenv("NOTERM_GUI_DUMP");
    if (dump != NULL && dump[0] != '\0') {
        snprintf(g.dump_path, sizeof(g.dump_path), "%s", dump);
    }
    update_scale();
    update_grid();
    return 0;
}

void nt_gui_close(void) {
    if (!g.open) return;
    for (int i = 0; i < GUI_GLYPH_CACHE; i++) {
        if (g.glyphs[i].tex != NULL) g.sdl.DestroyTexture(g.glyphs[i].tex);
        g.glyphs[i].tex = NULL;
        g.glyphs[i].cp = 0;
    }
    if (g.mono != NULL) g.ttf.CloseFont(g.mono);
    if (g.cjk != NULL) g.ttf.CloseFont(g.cjk);
    g.mono = NULL;
    g.cjk = NULL;
    if (g.window != NULL) g.sdl.StopTextInput(g.window);
    if (g.renderer != NULL) g.sdl.DestroyRenderer(g.renderer);
    if (g.window != NULL) g.sdl.DestroyWindow(g.window);
    g.renderer = NULL;
    g.window = NULL;
    g.ttf.Quit();
    g.sdl.Quit();
    g.open = 0;
}

int64_t nt_gui_rows(void) {
    if (!g.open) return 0;
    update_grid();
    return g.rows;
}

int64_t nt_gui_cols(void) {
    if (!g.open) return 0;
    update_grid();
    return g.cols;
}

int64_t nt_gui_pump(char *out, int64_t cap) {
    if (!g.open || out == NULL || cap <= 0) return 0;

    /* Block briefly when idle, mirroring the TUI's 10 ms poll, so the event
     * loop does not spin at 100% CPU. */
    if (g.input_len == 0 && !g.quit) {
        SDL_Event first;
        if (g.sdl.WaitEventTimeout(&first, 10)) handle_event(&first);
    }
    SDL_Event e;
    while (g.sdl.PollEvent(&e)) handle_event(&e);
    if (g.quit) return -1;

    if (g.dump_path[0] != '\0' && !g.dump_done &&
        g.sdl.GetTicks() - g.started >= 700) {
        g.frame_due = 1;
    }

    size_t n = g.input_len;
    if (n > (size_t)cap) n = (size_t)cap;
    if (n > 0) {
        memcpy(out, g.input, n);
        memmove(g.input, g.input + n, g.input_len - n);
        g.input_len -= n;
    }
    return (int64_t)n;
}

void nt_gui_invalidate(void) {}

int64_t nt_gui_frame_due(void) { return g.frame_due ? 1 : 0; }

int64_t nt_gui_draw(int64_t sid, const char *tabs, int64_t active,
                    const char *status, int64_t r0, int64_t c0, int64_t r1,
                    int64_t c1) {
    if (!g.open || g.renderer == NULL) return -1;
    update_scale();
    update_grid();

    /* Off-screen target for the headless BMP dump; harmless otherwise. */
    int dump_now = g.frame_due && g.dump_path[0] != '\0' && !g.dump_done;
    SDL_Texture *dump_target = NULL;
    if (dump_now) {
        dump_target = g.sdl.CreateTexture(g.renderer, SDL_PIXELFORMAT_ARGB8888,
                                          SDL_TEXTUREACCESS_TARGET,
                                          g.pixel_w, g.pixel_h);
        if (dump_target == NULL || !g.sdl.SetRenderTarget(g.renderer, dump_target)) {
            if (dump_target != NULL) g.sdl.DestroyTexture(dump_target);
            dump_target = NULL;
            dump_now = 0;
        }
    }

    Rgb bg_default = {0x0d, 0x11, 0x17};
    Rgb fg_default = {0xe6, 0xed, 0xf3};

    g.sdl.SetRenderDrawColor(g.renderer, bg_default.r, bg_default.g,
                             bg_default.b, 255);
    g.sdl.RenderClear(g.renderer);

    int margin = (int)(GUI_MARGIN * g.scale);
    int grid_x = margin;
    int grid_y = margin + g.tab_h;

    /* ── tab bar: the caller passes the same line the TUI shows, so clicks
     *    map through the same tab hit-test. ── */
    fill_rect(0, 0, g.pixel_w, g.tab_h, (Rgb){0x12, 0x16, 0x1f});
    if (tabs != NULL && tabs[0] != '\0') {
        Uint32 cps[GUI_MAX_CPS];
        int ncp = decode_cps(tabs, cps, GUI_MAX_CPS);
        int ty = (g.tab_h - g.cell_h) / 2 + (int)(2 * g.scale);

        int mark = -1;
        for (int i = 0; i + 2 < ncp; i++) {
            if (cps[i] == ' ' && cps[i + 1] == '*' && cps[i + 2] == ' ') {
                mark = i;
                break;
            }
        }
        int start = -1;
        if (mark > 0) {
            for (int k = mark - 1; k >= 0; k--) {
                if (cps[k] == ' ' && k + 2 < ncp && cps[k + 2] == ':' &&
                    cps[k + 1] >= '1' && cps[k + 1] <= '9') {
                    start = k;
                    break;
                }
            }
        }
        int end = mark >= 0 ? mark + 3 : ncp;
        if (start < 0) start = 0;

        if (mark >= 0) {
            int x0 = grid_x + start * g.cell_w;
            fill_rect(x0, 0, (end - start) * g.cell_w, g.tab_h,
                      (Rgb){0x1a, 0x22, 0x30});
            fill_rect(x0, g.tab_h - (int)(2 * g.scale),
                      (end - start) * g.cell_w, (int)(2 * g.scale),
                      (Rgb){0x7e, 0xe7, 0x87});
        }
        Rgb dim = {0x8b, 0x94, 0x9e};
        draw_cps(cps, 0, start, grid_x, ty, dim);
        draw_cps(cps, start, end, grid_x + start * g.cell_w, ty,
                 mark >= 0 ? fg_default : dim);
        draw_cps(cps, end, ncp, grid_x + end * g.cell_w, ty, dim);
    }
    fill_rect(0, g.tab_h - 1, g.pixel_w, 1, (Rgb){0x22, 0x28, 0x33});

    /* ── grid backgrounds ── */
    int has_sel = r0 >= 0 && c0 >= 0 && r1 >= 0 && c1 >= 0;
    int lo_r = 0, lo_c = 0, hi_r = 0, hi_c = 0;
    if (has_sel) {
        if (r0 < r1 || (r0 == r1 && c0 <= c1)) {
            lo_r = (int)r0;
            lo_c = (int)c0;
            hi_r = (int)r1;
            hi_c = (int)c1;
        } else {
            lo_r = (int)r1;
            lo_c = (int)c1;
            hi_r = (int)r0;
            hi_c = (int)c0;
        }
    }

    for (int r = 0; r < g.rows; r++) {
        int y = grid_y + r * g.cell_h;
        int run_x = grid_x;
        Rgb run_bg = bg_default;
        int run_len = 0;
        for (int c = 0; c < g.cols; c++) {
            NtCellInfo ci;
            int ok = nt_screen_cell_info(sid, r, c, &ci) == 0;
            uint16_t attr = ok ? ci.attr : 0;
            Rgb bg = ok ? resolve(ci.bg, bg_default) : bg_default;
            if (has_sel && r >= lo_r && r <= hi_r && (r > lo_r || c >= lo_c) &&
                (r < hi_r || c <= hi_c)) {
                attr ^= 0x20;
            }
            if ((attr & 0x20) != 0) {
                bg = ok ? resolve(ci.fg, fg_default) : fg_default;
            }
            if (run_len > 0 && (bg.r != run_bg.r || bg.g != run_bg.g ||
                                bg.b != run_bg.b)) {
                fill_rect(run_x, y, run_len * g.cell_w, g.cell_h, run_bg);
                run_len = 0;
            }
            if (run_len == 0) {
                run_x = grid_x + c * g.cell_w;
                run_bg = bg;
            }
            run_len++;
        }
        if (run_len > 0) {
            fill_rect(run_x, y, run_len * g.cell_w, g.cell_h, run_bg);
        }
    }

    /* ── glyphs and decorations ── */
    for (int r = 0; r < g.rows; r++) {
        int y = grid_y + r * g.cell_h;
        for (int c = 0; c < g.cols; c++) {
            NtCellInfo ci;
            if (nt_screen_cell_info(sid, r, c, &ci) != 0) continue;
            uint16_t attr = ci.attr;
            if (has_sel && r >= lo_r && r <= hi_r && (r > lo_r || c >= lo_c) &&
                (r < hi_r || c <= hi_c)) {
                attr ^= 0x20;
            }
            Rgb fg = resolve(ci.fg, fg_default);
            if ((attr & 0x20) != 0) fg = resolve(ci.bg, bg_default);
            if ((attr & 0x02) != 0) fg = fade(fg, 0.6f);
            if ((attr & 0x40) != 0) fg = resolve(ci.bg, bg_default);
            if (ci.cp == 0) continue;

            int x = grid_x + c * g.cell_w;
            Glyph *gl = glyph_for(ci.cp);
            if (gl == NULL) continue;
            int gx = ci.width == 2 ? x + (g.cell_w * 2 - gl->w) / 2 : x + gl->minx;
            int gy = y + g.baseline + gl->miny;
            g.sdl.SetTextureColorMod(gl->tex, fg.r, fg.g, fg.b);
            SDL_FRect dst = {(float)gx, (float)gy, (float)gl->w, (float)gl->h};
            g.sdl.RenderTexture(g.renderer, gl->tex, NULL, &dst);
            if ((attr & 0x01) != 0) {
                SDL_FRect d2 = {(float)(gx + (int)(g.scale > 0 ? g.scale : 1)),
                                (float)gy, (float)gl->w, (float)gl->h};
                g.sdl.RenderTexture(g.renderer, gl->tex, NULL, &d2);
            }
            if ((attr & 0x08) != 0) {
                fill_rect(x, y + g.baseline + (int)(2 * g.scale), g.cell_w,
                          (int)(g.scale > 0 ? g.scale : 1), fg);
            }
            if ((attr & 0x80) != 0) {
                fill_rect(x, y + g.baseline - g.cell_h / 3, g.cell_w,
                          (int)(g.scale > 0 ? g.scale : 1), fg);
            }
        }
    }

    /* ── cursor ── */
    int flags = (int)nt_screen_flags(sid);
    if ((flags & NT_FLAG_CURSOR_VISIBLE) != 0 &&
        (flags & NT_FLAG_SCROLLED) == 0) {
        int cr = (int)nt_screen_cursor_row(sid);
        int cc = (int)nt_screen_cursor_col(sid);
        if (cr >= 0 && cr < g.rows && cc >= 0 && cc < g.cols) {
            fill_rect(grid_x + cc * g.cell_w, grid_y + cr * g.cell_h, g.cell_w,
                      g.cell_h, fg_default);
        }
    }

    /* ── status bar ── */
    int status_y = g.pixel_h - margin - g.status_h;
    fill_rect(0, status_y, g.pixel_w, g.status_h + margin,
              (Rgb){0x12, 0x16, 0x1f});
    if (status != NULL && status[0] != '\0') {
        Uint32 cps[GUI_MAX_CPS];
        int ncp = decode_cps(status, cps, GUI_MAX_CPS);
        draw_cps(cps, 0, ncp, grid_x, status_y + (int)(2 * g.scale),
                 (Rgb){0x8b, 0x94, 0x9e});
    }

    if (dump_now) {
        g.frame_due = 0;
        g.dump_done = 1;
        SDL_Surface *shot = g.sdl.RenderReadPixels(g.renderer, NULL);
        if (shot != NULL) {
            Uint8 *px = (Uint8 *)shot->pixels;
            if (shot->format == SDL_PIXELFORMAT_ARGB8888 && px != NULL) {
                for (int i = 0; i < shot->w * shot->h; i++) px[i * 4 + 3] = 255;
            }
            g.sdl.SaveBMP(shot, g.dump_path);
            g.sdl.DestroySurface(shot);
        }
        g.sdl.SetRenderTarget(g.renderer, NULL);
        g.sdl.DestroyTexture(dump_target);
        g.quit = 1;
    } else if (g.frame_due) {
        g.frame_due = 0;
    }

    g.sdl.RenderPresent(g.renderer);

    char t[256];
    if (nt_screen_title(sid, t, (int64_t)sizeof(t)) > 0 &&
        strcmp(t, g.title) != 0) {
        snprintf(g.title, sizeof(g.title), "%s", t);
        g.sdl.SetWindowTitle(g.window, g.title);
    }
    (void)active;
    return 0;
}