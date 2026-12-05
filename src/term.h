#ifndef RZT_TERM_H
#define RZT_TERM_H

#include <stdint.h>
#include <sys/types.h>
#include <X11/Xlib.h>
#include <vterm.h>

#include "config.h"
#include "image.h"
#include "x11.h"

typedef struct {
    VTermScreenCell *cells;
    int cols;
} SbLine;

typedef struct Term {
    Config *cfg;
    X11 *x;

    VTerm *vt;
    VTermScreen *screen;
    VTermState *state;

    int pty;
    pid_t pid;

    int rows, cols;
    int win_w, win_h;

    /* scrollback: line ids are monotonic.  The screen occupies ids
     * [total_lines, total_lines+rows).  Scrollback occupies the ids before. */
    uint64_t total_lines;
    SbLine *sb;
    int sb_cap, sb_len, sb_start;
    int view_offset;

    VTermPos cursor;
    int cursor_visible;
    int cursor_shape;
    int alt_screen;
    int mouse_mode;
    int global_reverse;
    int focused;

    /* copy/visual mode */
    int copy_mode;
    int sel_active;
    int sel_linewise;
    int dragging;
    uint64_t sel_line;
    int sel_col;
    uint64_t anchor_line;
    int anchor_col;
    int pending_g;

    /* URL hover */
    char hover_url[2048];
    uint64_t hover_line;
    int hover_c0, hover_c1;
    int hover_active;

    unsigned char *dirty;
    int dirty_all;

    char *apc;
    size_t apc_len, apc_cap;
    char *textbuf;
    size_t textcap;

    char title[512];
    int title_len;

    Images images;
    int quit;
} Term;

int  term_init(Term *t, Config *cfg, X11 *x);
void term_free(Term *t);
void term_resize(Term *t, int w, int h);
void term_feed(Term *t, const char *data, size_t len);
void term_render(Term *t);
void term_key(Term *t, XKeyEvent *ev);
void term_button(Term *t, XButtonEvent *ev, int pressed);
void term_motion(Term *t, XMotionEvent *ev);
void term_focus(Term *t, int in);
void term_scroll(Term *t, int lines);
void term_paste(Term *t, const char *s, size_t len);
void term_redraw_all(Term *t);
void term_set_clipboard_text(Term *t, const char *s, size_t len);

#endif
