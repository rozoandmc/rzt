#include "x11.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void die(const char *msg) {
    fprintf(stderr, "rzt: %s\n", msg);
    exit(1);
}

static unsigned long pack_pixel(X11 *x, int r, int g, int b) {
    Visual *v = x->visual;
    unsigned long rm = v->red_mask, gm = v->green_mask, bm = v->blue_mask;
    int rs = 0, gs = 0, bs = 0;
    while (!((rm >> rs) & 1) && rs < 32) rs++;
    while (!((gm >> gs) & 1) && gs < 32) gs++;
    while (!((bm >> bs) & 1) && bs < 32) bs++;
    int rb = 0, gb = 0, bb = 0;
    for (int i = 0; i < 32; i++) {
        rb += (rm >> i) & 1;
        gb += (gm >> i) & 1;
        bb += (bm >> i) & 1;
    }
    if (rb < 8) r >>= (8 - rb); else if (rb > 8) r <<= (rb - 8);
    if (gb < 8) g >>= (8 - gb); else if (gb > 8) g <<= (gb - 8);
    if (bb < 8) b >>= (8 - bb); else if (bb > 8) b <<= (bb - 8);
    return ((unsigned long)r << rs) | ((unsigned long)g << gs) | ((unsigned long)b << bs);
}

static void alloc_xft_color(X11 *x, XftColor *c, Rgb rgb) {
    XRenderColor rc;
    rc.red = (unsigned short)(rgb.r * 257);
    rc.green = (unsigned short)(rgb.g * 257);
    rc.blue = (unsigned short)(rgb.b * 257);
    rc.alpha = 0xffff;
    if (!XftColorAllocValue(x->dpy, x->visual, x->cmap, &rc, c))
        die("cannot allocate colour");
}

XftColor *x11_color(X11 *x, Rgb c) {
    unsigned h = (unsigned)((c.r * 73856093u) ^ (c.g * 19349663u) ^ (c.b * 83492791u)) & 255u;
    for (int i = 0; i < 256; i++) {
        ColCache *e = &x->colcache[(h + i) & 255u];
        if (!e->used) {
            e->used = 1;
            e->rgb = c;
            alloc_xft_color(x, &e->col, c);
            return &e->col;
        }
        if (e->rgb.r == c.r && e->rgb.g == c.g && e->rgb.b == c.b)
            return &e->col;
    }
    static XftColor fallback;
    alloc_xft_color(x, &fallback, c);
    return &fallback;
}

static XftFont *open_font(X11 *x, const char *base, const char *extra) {
    char pat[640];
    snprintf(pat, sizeof(pat), "%s%s", base, extra ? extra : "");
    XftFont *f = XftFontOpenName(x->dpy, x->screen, pat);
    if (!f)
        f = XftFontOpenName(x->dpy, x->screen, "monospace:size=13");
    if (!f)
        die("cannot open font");
    return f;
}

int x11_init(X11 *x, Config *cfg) {
    memset(x, 0, sizeof(*x));
    x->dpy = XOpenDisplay(NULL);
    if (!x->dpy)
        die("cannot open display (is DISPLAY set?)");
    x->screen = DefaultScreen(x->dpy);
    x->visual = DefaultVisual(x->dpy, x->screen);
    x->depth = DefaultDepth(x->dpy, x->screen);
    x->cmap = DefaultColormap(x->dpy, x->screen);
    x->max_w = 900;
    x->max_h = 560;

    x->win = XCreateSimpleWindow(x->dpy, RootWindow(x->dpy, x->screen),
                                 0, 0, x->max_w, x->max_h, 0,
                                 BlackPixel(x->dpy, x->screen),
                                 BlackPixel(x->dpy, x->screen));
    XStoreName(x->dpy, x->win, "rzt");

    XClassHint ch = { .res_name = (char *)"rzt", .res_class = (char *)"Rzt" };
    XSetClassHint(x->dpy, x->win, &ch);
    XSizeHints sh;
    memset(&sh, 0, sizeof(sh));
    sh.flags = PSize | PMinSize;
    sh.min_width = 80;
    sh.min_height = 60;
    XSetWMNormalHints(x->dpy, x->win, &sh);

    x->a_wm_delete = XInternAtom(x->dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(x->dpy, x->win, &x->a_wm_delete, 1);
    x->a_utf8 = XInternAtom(x->dpy, "UTF8_STRING", False);
    x->a_targets = XInternAtom(x->dpy, "TARGETS", False);
    x->a_clipboard = XInternAtom(x->dpy, "CLIPBOARD", False);
    x->a_primary = XInternAtom(x->dpy, "PRIMARY", False);
    x->a_text = XInternAtom(x->dpy, "TEXT", False);
    x->a_selprop = XInternAtom(x->dpy, "RZT_SELECTION", False);

    XSelectInput(x->dpy, x->win,
                 ExposureMask | KeyPressMask | KeyReleaseMask |
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                 StructureNotifyMask | FocusChangeMask | PropertyChangeMask);

    XGCValues gcv;
    gcv.graphics_exposures = False;
    x->gc = XCreateGC(x->dpy, x->win, GCGraphicsExposures, &gcv);
    XSetGraphicsExposures(x->dpy, x->gc, False);

    x->cur_text = XCreateFontCursor(x->dpy, XC_xterm);
    x->cur_hand = XCreateFontCursor(x->dpy, XC_hand2);
    XDefineCursor(x->dpy, x->win, x->cur_text);
    x->pointer_hand = 0;

    x->font[0] = open_font(x, cfg->font, NULL);
    x->font[1] = open_font(x, cfg->font, ":weight=bold");
    x->font[2] = open_font(x, cfg->font, ":slant=italic");
    x->font[3] = open_font(x, cfg->font, ":weight=bold:slant=italic");

    XGlyphInfo ext;
    XftTextExtentsUtf8(x->dpy, x->font[0], (const FcChar8 *)"M", 1, &ext);
    x->cw = ext.xOff > 0 ? ext.xOff : x->font[0]->max_advance_width;
    if (x->cw <= 0)
        x->cw = 8;
    x->ch = x->font[0]->ascent + x->font[0]->descent;
    if (x->ch <= 0)
        x->ch = x->font[0]->height;
    x->ascent = x->font[0]->ascent;

    alloc_xft_color(x, &x->fg, cfg->fg);
    alloc_xft_color(x, &x->bg, cfg->bg);
    alloc_xft_color(x, &x->cursor, cfg->cursor);
    alloc_xft_color(x, &x->sel_fg, cfg->sel_fg);
    alloc_xft_color(x, &x->sel_bg, cfg->sel_bg);

    x->bw = x->max_w;
    x->bh = x->max_h;
    x->backbuf = XCreatePixmap(x->dpy, x->win, x->bw, x->bh, x->depth);
    x->draw = XftDrawCreate(x->dpy, x->backbuf, x->visual, x->cmap);
    if (!x->draw)
        die("cannot create Xft draw context");

    XSetLocaleModifiers("");
    x->xim = XOpenIM(x->dpy, NULL, NULL, NULL);
    if (x->xim) {
        x->ic = XCreateIC(x->xim,
                          XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                          XNClientWindow, x->win,
                          XNFocusWindow, x->win,
                          NULL);
    }

    XMapWindow(x->dpy, x->win);
    XFlush(x->dpy);
    return 1;
}

void x11_set_pointer(X11 *x, int hand) {
    hand = hand ? 1 : 0;
    if (x->pointer_hand == hand)
        return;
    x->pointer_hand = hand;
    XDefineCursor(x->dpy, x->win, hand ? x->cur_hand : x->cur_text);
    XFlush(x->dpy);
}

void x11_fini(X11 *x) {
    if (x->clip)
        free(x->clip);
    if (x->ic)
        XDestroyIC(x->ic);
    if (x->xim)
        XCloseIM(x->xim);
    for (int i = 0; i < 4; i++)
        if (x->font[i])
            XftFontClose(x->dpy, x->font[i]);
    if (x->draw)
        XftDrawDestroy(x->draw);
    if (x->backbuf)
        XFreePixmap(x->dpy, x->backbuf);
    if (x->gc)
        XFreeGC(x->dpy, x->gc);
    if (x->dpy)
        XCloseDisplay(x->dpy);
}

void x11_resize(X11 *x, int w, int h) {
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w == x->bw && h == x->bh)
        return;
    if (x->draw)
        XftDrawDestroy(x->draw);
    if (x->backbuf)
        XFreePixmap(x->dpy, x->backbuf);
    x->bw = w;
    x->bh = h;
    x->backbuf = XCreatePixmap(x->dpy, x->win, w, h, x->depth);
    x->draw = XftDrawCreate(x->dpy, x->backbuf, x->visual, x->cmap);
    XSetForeground(x->dpy, x->gc, BlackPixel(x->dpy, x->screen));
    XFillRectangle(x->dpy, x->backbuf, x->gc, 0, 0, w, h);
}

void x11_frame_end(X11 *x) {
    XCopyArea(x->dpy, x->backbuf, x->win, x->gc, 0, 0,
              (unsigned)x->bw, (unsigned)x->bh, 0, 0);
    XFlush(x->dpy);
}

void x11_fill(X11 *x, int px, int py, int w, int h, XftColor *c) {
    if (w <= 0 || h <= 0)
        return;
    XftDrawRect(x->draw, c, px, py, (unsigned)w, (unsigned)h);
}

void x11_text(X11 *x, int font_idx, XftColor *c, int px, int baseline,
              const char *s, int len) {
    if (len <= 0)
        return;
    XftDrawStringUtf8(x->draw, c, x->font[font_idx & 3],
                      px, baseline, (const FcChar8 *)s, len);
}

static void sample(const uint32_t *px, int w, int h, double fx, double fy,
                   double *r, double *g, double *b, double *a) {
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    if (fx > w - 1) fx = w - 1;
    if (fy > h - 1) fy = h - 1;
    int x0 = (int)fx, y0 = (int)fy;
    int x1 = x0 + 1 < w ? x0 + 1 : x0;
    int y1 = y0 + 1 < h ? y0 + 1 : y0;
    double tx = fx - x0, ty = fy - y0;
    double acc[4] = {0, 0, 0, 0};
    static const double wgt[4] = {0, 0, 0, 0};
    (void)wgt;
    int xs[2] = {x0, x1};
    int ys[2] = {y0, y1};
    for (int j = 0; j < 2; j++) {
        for (int i = 0; i < 2; i++) {
            uint32_t v = px[ys[j] * w + xs[i]];
            double wa = ((i == 0) ? 1 - tx : tx) * ((j == 0) ? 1 - ty : ty);
            acc[0] += (double)((v >> 0) & 0xff) * wa;
            acc[1] += (double)((v >> 8) & 0xff) * wa;
            acc[2] += (double)((v >> 16) & 0xff) * wa;
            acc[3] += (double)((v >> 24) & 0xff) * wa;
        }
    }
    *r = acc[0];
    *g = acc[1];
    *b = acc[2];
    *a = acc[3];
}

static void blit_region(X11 *x, const uint32_t *px, int iw, int ih,
                        int sx0, int sy0, int sw, int sh,
                        int dx, int dy, int dw, int dh, Rgb bg) {
    if (!px || iw <= 0 || ih <= 0 || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
        return;
    int x0 = dx < 0 ? 0 : dx;
    int y0 = dy < 0 ? 0 : dy;
    int x1 = dx + dw > x->bw ? x->bw : dx + dw;
    int y1 = dy + dh > x->bh ? x->bh : dy + dh;
    if (x1 <= x0 || y1 <= y0)
        return;
    int w = x1 - x0, h = y1 - y0;

    unsigned char *pixels = calloc((size_t)w * (size_t)h, 4);
    if (!pixels)
        return;
    XImage *im = XCreateImage(x->dpy, x->visual, (unsigned)x->depth,
                              ZPixmap, 0, (char *)pixels, (unsigned)w,
                              (unsigned)h, 32, w * 4);
    if (!im) {
        free(pixels);
        return;
    }
    uint32_t *dst = (uint32_t *)im->data;
    int exact = (sw == dw && sh == dh);
    for (int y = 0; y < h; y++) {
        int oy = y + y0 - dy;
        double fy = exact ? (double)(sy0 + oy)
                          : sy0 + ((oy + 0.5) * sh / dh - 0.5);
        if (fy < sy0) fy = sy0;
        if (fy > sy0 + sh - 1) fy = sy0 + sh - 1;
        for (int xx = 0; xx < w; xx++) {
            int ox = xx + x0 - dx;
            double fx = exact ? (double)(sx0 + ox)
                              : sx0 + ((ox + 0.5) * sw / dw - 0.5);
            if (fx < sx0) fx = sx0;
            if (fx > sx0 + sw - 1) fx = sx0 + sw - 1;
            double r, g, b, a;
            sample(px, iw, ih, fx, fy, &r, &g, &b, &a);
            if (a < 255.0) {
                double ia = a / 255.0;
                r = r * ia + bg.r * (1 - ia);
                g = g * ia + bg.g * (1 - ia);
                b = b * ia + bg.b * (1 - ia);
            }
            int ir = (int)(r + 0.5), ig = (int)(g + 0.5), ib = (int)(b + 0.5);
            if (ir > 255) ir = 255;
            if (ig > 255) ig = 255;
            if (ib > 255) ib = 255;
            dst[y * w + xx] = (uint32_t)pack_pixel(x, ir, ig, ib);
        }
    }
    XPutImage(x->dpy, x->backbuf, x->gc, im, 0, 0, x0, y0,
              (unsigned)w, (unsigned)h);
    XDestroyImage(im);
}

void x11_image(X11 *x, const uint32_t *px, int iw, int ih,
               int dx, int dy, int dw, int dh, Rgb bg) {
    blit_region(x, px, iw, ih, 0, 0, iw, ih, dx, dy, dw, dh, bg);
}

void x11_image_part(X11 *x, const uint32_t *px, int iw, int ih,
                    int sx, int sy, int sw, int sh,
                    int dx, int dy, int dw, int dh, Rgb bg) {
    blit_region(x, px, iw, ih, sx, sy, sw, sh, dx, dy, dw, dh, bg);
}

void x11_set_title(X11 *x, const char *title) {
    if (!title)
        return;
    XStoreName(x->dpy, x->win, title);
    XChangeProperty(x->dpy, x->win,
                    XInternAtom(x->dpy, "_NET_WM_NAME", False),
                    x->a_utf8, 8, PropModeReplace,
                    (const unsigned char *)title, (int)strlen(title));
}

void x11_copy(X11 *x, const char *data, size_t len) {
    free(x->clip);
    x->clip = malloc(len + 1);
    if (!x->clip) {
        x->clip_len = 0;
        return;
    }
    memcpy(x->clip, data, len);
    x->clip[len] = 0;
    x->clip_len = len;
    XSetSelectionOwner(x->dpy, x->a_clipboard, x->win, CurrentTime);
    XSetSelectionOwner(x->dpy, x->a_primary, x->win, CurrentTime);
    XFlush(x->dpy);
}

int x11_selection_request(X11 *x, XEvent *ev) {
    XSelectionRequestEvent *req = &ev->xselectionrequest;
    XSelectionEvent sev;
    memset(&sev, 0, sizeof(sev));
    sev.type = SelectionNotify;
    sev.display = req->display;
    sev.requestor = req->requestor;
    sev.selection = req->selection;
    sev.target = req->target;
    sev.time = req->time;
    sev.property = None;

    Atom prop = req->property ? req->property : req->target;
    if (req->target == x->a_targets) {
        Atom list[] = { x->a_targets, x->a_utf8, x->a_text, XA_STRING };
        XChangeProperty(x->dpy, req->requestor, prop, XA_ATOM, 32,
                        PropModeReplace, (unsigned char *)list,
                        (int)(sizeof(list) / sizeof(list[0])));
        sev.property = prop;
    } else if (req->target == x->a_utf8 || req->target == x->a_text ||
               req->target == XA_STRING) {
        if (x->clip && x->clip_len > 0) {
            XChangeProperty(x->dpy, req->requestor, prop, req->target, 8,
                            PropModeReplace, (unsigned char *)x->clip,
                            (int)x->clip_len);
            sev.property = prop;
        }
    }
    XSendEvent(x->dpy, req->requestor, False, 0, (XEvent *)&sev);
    XFlush(x->dpy);
    return 1;
}

void x11_request_paste(X11 *x, int primary) {
    x->paste_pending = primary ? 2 : 1;
    XConvertSelection(x->dpy, primary ? x->a_primary : x->a_clipboard,
                      x->a_utf8, x->a_selprop, x->win, CurrentTime);
    XFlush(x->dpy);
}

int x11_selection_notify(X11 *x, XEvent *ev, char **out, size_t *outlen) {
    XSelectionEvent *n = &ev->xselection;
    if (!x->paste_pending)
        return 0;
    if (n->selection != x->a_clipboard && n->selection != x->a_primary)
        return 0;
    x->paste_pending = 0;
    *out = NULL;
    *outlen = 0;
    if (n->property == None)
        return 1;

    Atom type;
    int format;
    unsigned long nitems = 0, after = 0;
    unsigned char *data = NULL;
    if (XGetWindowProperty(x->dpy, x->win, n->property, 0, 0x1fffff, False,
                           AnyPropertyType, &type, &format, &nitems, &after,
                           &data) != Success)
        return 1;
    if (data && nitems > 0) {
        size_t bytes = nitems * (format / 8);
        char *s = malloc(bytes + 1);
        if (s) {
            memcpy(s, data, bytes);
            s[bytes] = 0;
            *out = s;
            *outlen = bytes;
        }
    }
    if (data)
        XFree(data);
    XDeleteProperty(x->dpy, x->win, n->property);
    return 1;
}

int x11_lookup_key(X11 *x, XKeyEvent *ev, char *buf, int buflen, KeySym *ks) {
    *ks = NoSymbol;
    if (x->ic) {
        Status st = 0;
        int n = Xutf8LookupString(x->ic, ev, buf, buflen, ks, &st);
        if (st == XBufferOverflow)
            return 0;
        return n;
    }
    KeySym k;
    int n = XLookupString(ev, buf, buflen, &k, NULL);
    *ks = k;
    return n;
}

int x11_is_alt(X11 *x, unsigned int state) {
    (void)x;
    return (state & Mod1Mask) != 0;
}
