#ifndef RZT_X11_H
#define RZT_X11_H

#include <X11/Xlib.h>
#include <X11/Xft/Xft.h>
#include <stdint.h>

#include "config.h"

typedef struct {
    Rgb rgb;
    XftColor col;
    int used;
} ColCache;

typedef struct {
    Display *dpy;
    int screen;
    Window win;
    Visual *visual;
    int depth;
    Colormap cmap;
    GC gc;
    Pixmap backbuf;
    int bw, bh;
    XftDraw *draw;
    XftFont *font[4];
    int cw, ch, ascent;
    int max_w, max_h;
    int pointer_hand;
    Cursor cur_text;
    Cursor cur_hand;

    XftColor fg, bg, cursor, sel_fg, sel_bg;

    Atom a_wm_delete, a_utf8, a_targets, a_clipboard, a_primary, a_text, a_selprop;
    char *clip;
    size_t clip_len;
    int paste_pending;

    ColCache colcache[256];

    XIM xim;
    XIC ic;

    int quit;
} X11;

int  x11_init(X11 *x, Config *cfg);
void x11_fini(X11 *x);
void x11_resize(X11 *x, int w, int h);
void x11_frame_end(X11 *x);
void x11_fill(X11 *x, int px, int py, int w, int h, XftColor *c);
XftColor *x11_color(X11 *x, Rgb c);
void x11_text(X11 *x, int font_idx, XftColor *c, int px, int baseline,
              const char *s, int len);
void x11_image(X11 *x, const uint32_t *px, int iw, int ih,
               int dx, int dy, int dw, int dh, Rgb bg);
void x11_image_part(X11 *x, const uint32_t *px, int iw, int ih,
                    int sx, int sy, int sw, int sh,
                    int dx, int dy, int dw, int dh, Rgb bg);
void x11_set_title(X11 *x, const char *title);
void x11_copy(X11 *x, const char *data, size_t len);
int  x11_selection_request(X11 *x, XEvent *ev);
int  x11_selection_notify(X11 *x, XEvent *ev, char **out, size_t *outlen);
void x11_request_paste(X11 *x, int primary);
int  x11_lookup_key(X11 *x, XKeyEvent *ev, char *buf, int buflen, KeySym *ks);
int  x11_is_alt(X11 *x, unsigned int state);
void x11_set_pointer(X11 *x, int hand);

#endif
