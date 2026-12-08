#include "term.h"

#include <X11/keysym.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

/* ------------------------------------------------------------------ */
/* kitty unicode placeholders                                          */
/* ------------------------------------------------------------------ */

#define PLACEHOLDER 0x10EEEEu

/* Kitty's fixed mapping of combining diacritics to placeholder row/column
 * indices, as used by Yazi's kitty driver.  Sorted for binary search. */
static const uint32_t diacritics[297] = {
#include "diacritics.inc"
};

static int diacritic_index(uint32_t cp) {
    int lo = 0, hi = 296;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (diacritics[mid] == cp)
            return mid;
        if (diacritics[mid] < cp)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

/* Decode a placeholder cell.  The foreground colour carries the image id. */
static int placeholder_cell(VTermScreenCell *c, uint32_t *id, int *row, int *col) {
    if (c->chars[0] != PLACEHOLDER || c->chars[1] == 0 || c->chars[2] == 0)
        return 0;
    int r = diacritic_index(c->chars[1]);
    int q = diacritic_index(c->chars[2]);
    if (r < 0 || q < 0)
        return 0;
    if (VTERM_COLOR_IS_DEFAULT_FG(&c->fg) || VTERM_COLOR_IS_INDEXED(&c->fg))
        return 0;
    *id = ((uint32_t)c->fg.rgb.red << 16) |
          ((uint32_t)c->fg.rgb.green << 8) |
          (uint32_t)c->fg.rgb.blue;
    *row = r;
    *col = q;
    return 1;
}

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static uint64_t view_top(Term *t) {
    return t->total_lines - (uint64_t)t->view_offset;
}

static void mark_all(Term *t) {
    t->dirty_all = 1;
}

static void mark_row(Term *t, int r) {
    if (r >= 0 && r < t->rows && t->dirty)
        t->dirty[r] = 1;
}

static void write_ctx(void *u, const char *s, size_t n) {
    Term *t = u;
    size_t off = 0;
    while (off < n && t->pty >= 0) {
        ssize_t w = write(t->pty, s + off, n - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (w == 0)
            break;
        off += (size_t)w;
    }
}

static void vt_output(const char *s, size_t n, void *u) {
    write_ctx(u, s, n);
}

static void default_cell(VTermScreenCell *c) {
    memset(c, 0, sizeof(*c));
    c->width = 1;
    c->fg.type = VTERM_COLOR_DEFAULT_FG;
    c->bg.type = VTERM_COLOR_DEFAULT_BG;
}

static SbLine *sb_at(Term *t, int idx) {
    if (!t->sb || t->sb_cap <= 0 || idx < 0 || idx >= t->sb_len)
        return NULL;
    return &t->sb[(t->sb_start + idx) % t->sb_cap];
}

static int term_cell(Term *t, uint64_t line, int col, VTermScreenCell *out) {
    if ((int64_t)line >= (int64_t)t->total_lines) {
        int r = (int)(line - t->total_lines);
        if (r >= 0 && r < t->rows && col >= 0 && col < t->cols) {
            if (vterm_screen_get_cell(t->screen, (VTermPos){ r, col }, out))
                return 1;
        }
    } else if (t->sb_len > 0 &&
               line + (uint64_t)t->sb_len >= t->total_lines) {
        uint64_t idx = line - (t->total_lines - (uint64_t)t->sb_len);
        SbLine *l = sb_at(t, (int)idx);
        if (l && col >= 0 && col < l->cols) {
            *out = l->cells[col];
            return 1;
        }
    }
    default_cell(out);
    return 0;
}

static int line_cols(Term *t, uint64_t line) {
    if (line < t->total_lines && t->sb_len > 0 &&
        line + (uint64_t)t->sb_len >= t->total_lines) {
        uint64_t idx = line - (t->total_lines - (uint64_t)t->sb_len);
        SbLine *l = sb_at(t, (int)idx);
        if (l)
            return l->cols;
    }
    return t->cols;
}

static int line_last_nonblank(Term *t, uint64_t line) {
    int lc = line_cols(t, line);
    for (int c = lc - 1; c >= 0; c--) {
        VTermScreenCell cell;
        term_cell(t, line, c, &cell);
        if (cell.width == 0)
            continue;
        if (cell.chars[0] != 0 && cell.chars[0] != ' ')
            return c;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* libvterm callbacks                                                  */
/* ------------------------------------------------------------------ */

static int cb_damage(VTermRect rect, void *u) {
    Term *t = u;
    if (t->view_offset > 0) {
        mark_all(t);
    } else {
        for (int r = rect.start_row; r < rect.end_row; r++)
            mark_row(t, r);
    }
    return 1;
}

static int cb_movecursor(VTermPos pos, VTermPos oldpos, int visible, void *u) {
    Term *t = u;
    mark_row(t, oldpos.row);
    mark_row(t, pos.row);
    t->cursor = pos;
    t->cursor_visible = visible;
    return 1;
}

static int cb_settermprop(VTermProp prop, VTermValue *val, void *u) {
    Term *t = u;
    switch (prop) {
    case VTERM_PROP_CURSORVISIBLE:
        t->cursor_visible = val->boolean;
        mark_all(t);
        break;
    case VTERM_PROP_CURSORSHAPE:
        t->cursor_shape = val->number;
        mark_all(t);
        break;
    case VTERM_PROP_ALTSCREEN:
        if (t->alt_screen != val->boolean) {
            t->alt_screen = val->boolean;
            images_clear(&t->images);
            t->view_offset = 0;
            t->sel_active = 0;
            t->dragging = 0;
            t->hover_active = 0;
            t->hover_url[0] = 0;
            if (t->alt_screen && t->copy_mode) {
                t->copy_mode = 0;
                t->pending_g = 0;
            }
            mark_all(t);
        }
        break;
    case VTERM_PROP_MOUSE:
        t->mouse_mode = val->number;
        break;
    case VTERM_PROP_REVERSE:
        t->global_reverse = val->boolean;
        mark_all(t);
        break;
    case VTERM_PROP_TITLE: {
        VTermStringFragment *f = &val->string;
        if (f->initial)
            t->title_len = 0;
        if (f->len > 0 && t->title_len + (int)f->len < (int)sizeof(t->title) - 1) {
            memcpy(t->title + t->title_len, f->str, f->len);
            t->title_len += (int)f->len;
            t->title[t->title_len] = 0;
        }
        if (f->final)
            x11_set_title(t->x, t->title);
        break;
    }
    default:
        break;
    }
    return 1;
}

static int cb_bell(void *u) {
    Term *t = u;
    XBell(t->x->dpy, 100);
    return 1;
}

static int cb_resize(int rows, int cols, void *u) {
    (void)rows;
    (void)cols;
    mark_all(u);
    return 1;
}

static void sb_clear_all(Term *t) {
    if (t->sb) {
        for (int i = 0; i < t->sb_len; i++) {
            SbLine *l = sb_at(t, i);
            free(l->cells);
        }
    }
    free(t->sb);
    t->sb = NULL;
    t->sb_cap = t->sb_len = t->sb_start = 0;
    t->total_lines = 0;
    t->view_offset = 0;
}

static int cb_sb_clear(void *u) {
    Term *t = u;
    sb_clear_all(t);
    images_clear(&t->images);
    mark_all(t);
    return 1;
}

static int cb_sb_pushline(int cols, const VTermScreenCell *cells, void *u) {
    Term *t = u;
    if (t->alt_screen)
        return 1;
    if (t->cfg->scrollback > 0) {
        if (!t->sb) {
            t->sb_cap = t->cfg->scrollback;
            t->sb = calloc((size_t)t->sb_cap, sizeof(SbLine));
            if (!t->sb)
                t->sb_cap = 0;
        }
        if (t->sb_cap > 0) {
            if (t->sb_len == t->sb_cap) {
                SbLine *old = sb_at(t, 0);
                if (old)
                    free(old->cells);
                t->sb_start = (t->sb_start + 1) % t->sb_cap;
                t->sb_len--;
            }
            int idx = (t->sb_start + t->sb_len) % t->sb_cap;
            SbLine *l = &t->sb[idx];
            memset(l, 0, sizeof(*l));
            l->cells = malloc((size_t)cols * sizeof(VTermScreenCell));
            if (l->cells) {
                memcpy(l->cells, cells, (size_t)cols * sizeof(VTermScreenCell));
                l->cols = cols;
                t->sb_len++;
            }
        }
    }
    t->total_lines++;
    if (t->view_offset > 0)
        t->view_offset++;
    return 1;
}

static int cb_sb_popline(int cols, VTermScreenCell *cells, void *u) {
    Term *t = u;
    if (t->alt_screen)
        return 0;
    if (t->sb_len <= 0)
        return 0;
    SbLine *l = sb_at(t, t->sb_len - 1);
    if (!l)
        return 0;
    for (int i = 0; i < cols; i++)
        default_cell(&cells[i]);
    int n = l->cols < cols ? l->cols : cols;
    memcpy(cells, l->cells, (size_t)n * sizeof(VTermScreenCell));
    free(l->cells);
    l->cells = NULL;
    t->sb_len--;
    if (t->total_lines > 0)
        t->total_lines--;
    if (t->view_offset > 0)
        t->view_offset--;
    return 1;
}

static int fb_apc(VTermStringFragment frag, void *u) {
    Term *t = u;
    if (frag.initial)
        t->apc_len = 0;
    if (!t->apc) {
        t->apc_cap = 8192;
        t->apc = malloc(t->apc_cap);
        if (!t->apc)
            return 1;
    }
    size_t need = t->apc_len + frag.len + 1;
    if (need > t->apc_cap) {
        size_t nc = t->apc_cap;
        while (nc < need)
            nc *= 2;
        char *np = realloc(t->apc, nc);
        if (!np) {
            t->apc_len = 0;
            return 1;
        }
        t->apc = np;
        t->apc_cap = nc;
    }
    if (frag.len) {
        memcpy(t->apc + t->apc_len, frag.str, frag.len);
        t->apc_len += frag.len;
    }
    if (frag.final) {
        VTermPos pos = { 0, 0 };
        vterm_state_get_cursorpos(t->state, &pos);
        ImageCtx ctx;
        ctx.cell_w = t->x->cw;
        ctx.cell_h = t->x->ch;
        ctx.line = t->total_lines + (uint64_t)pos.row;
        ctx.col = pos.col;
        ctx.write = write_ctx;
        ctx.u = t;
        images_apc(&t->images, &ctx, t->apc, t->apc_len);
        t->apc_len = 0;
        mark_all(t);
    }
    return 1;
}

static int fb_csi(const char *leader, const long args[], int argcount,
                  const char *intermed, char command, void *u) {
    Term *t = u;
    if (intermed && intermed[0])
        return 0;
    int a0 = argcount > 0 ? (int)CSI_ARG_OR(args[0], 0) : 0;
    char buf[128];
    int n = -1;

    if (command == 't') {
        if (a0 == 14)
            n = snprintf(buf, sizeof(buf), "\x1b[4;%d;%dt",
                         t->rows * t->x->ch, t->cols * t->x->cw);
        else if (a0 == 16)
            n = snprintf(buf, sizeof(buf), "\x1b[6;%d;%dt",
                         t->x->ch, t->x->cw);
        else if (a0 == 18)
            n = snprintf(buf, sizeof(buf), "\x1b[8;%d;%dt", t->rows, t->cols);
    } else if (command == 'c') {
        if (leader && leader[0] == '?')
            n = snprintf(buf, sizeof(buf), "\x1b[?1;2c");
        else if (leader && leader[0] == '>')
            n = snprintf(buf, sizeof(buf), "\x1b[>0;1;0c");
        else
            n = snprintf(buf, sizeof(buf), "\x1b[?1;2c");
    } else if (command == 'n') {
        if (a0 == 6) {
            VTermPos p;
            vterm_state_get_cursorpos(t->state, &p);
            n = snprintf(buf, sizeof(buf), "\x1b[%d;%dR", p.row + 1, p.col + 1);
        } else if (a0 == 5) {
            n = snprintf(buf, sizeof(buf), "\x1b[0n");
        }
    }
    if (n <= 0)
        return 0;
    write_ctx(t, buf, (size_t)n);
    return 1;
}

static int fb_unhandled(const char *a, size_t b, VTermStringFragment c, void *u) {
    (void)a; (void)b; (void)c; (void)u;
    return 0;
}

static int fb_osc(int command, VTermStringFragment frag, void *u) {
    (void)command; (void)frag; (void)u;
    return 0;
}

static const VTermScreenCallbacks screen_cbs = {
    .damage = cb_damage,
    .movecursor = cb_movecursor,
    .settermprop = cb_settermprop,
    .bell = cb_bell,
    .resize = cb_resize,
    .sb_pushline = cb_sb_pushline,
    .sb_popline = cb_sb_popline,
    .sb_clear = cb_sb_clear,
};

static const VTermStateFallbacks state_fallbacks = {
    .control = NULL,
    .csi = fb_csi,
    .osc = fb_osc,
    .dcs = fb_unhandled,
    .apc = fb_apc,
    .pm = NULL,
    .sos = NULL,
};

/* ------------------------------------------------------------------ */
/* colours and text                                                    */
/* ------------------------------------------------------------------ */

static Rgb resolve_color(Term *t, VTermColor *c, int fg) {
    if (fg ? VTERM_COLOR_IS_DEFAULT_FG(c) : VTERM_COLOR_IS_DEFAULT_BG(c))
        return fg ? t->cfg->fg : t->cfg->bg;
    if (VTERM_COLOR_IS_INDEXED(c))
        return t->cfg->palette[c->indexed.idx];
    return (Rgb){ c->rgb.red, c->rgb.green, c->rgb.blue };
}

static int is_selected(Term *t, uint64_t line, int col) {
    if (!t->sel_active)
        return 0;
    uint64_t a = t->anchor_line, b = t->sel_line;
    int ac = t->anchor_col, bc = t->sel_col;
    if (a > b || (a == b && ac > bc)) {
        uint64_t tl = a; a = b; b = tl;
        int tc = ac; ac = bc; bc = tc;
    }
    if (t->sel_linewise)
        return line >= a && line <= b;
    if (line < a || line > b)
        return 0;
    if (a == b)
        return col >= ac && col <= bc;
    if (line == a)
        return col >= ac;
    if (line == b)
        return col <= bc;
    return 1;
}

static void cell_colors(Term *t, VTermScreenCell *c, uint64_t line, int col,
                        Rgb *fg, Rgb *bg) {
    Rgb f = resolve_color(t, &c->fg, 1);
    Rgb b = resolve_color(t, &c->bg, 0);
    int rev = c->attrs.reverse ^ t->global_reverse;
    if (c->attrs.conceal)
        f = b;
    if (rev) {
        Rgb tmp = f;
        f = b;
        b = tmp;
    }
    if (is_selected(t, line, col)) {
        f = t->cfg->sel_fg;
        b = t->cfg->sel_bg;
    }
    *fg = f;
    *bg = b;
}

static int utf8_encode(uint32_t cp, char *o) {
    if (cp < 0x80) {
        o[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (char)(0xc0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xe0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        o[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    }
    o[0] = (char)(0xf0 | (cp >> 18));
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
    o[3] = (char)(0x80 | (cp & 0x3f));
    return 4;
}

static int same_rgb(Rgb a, Rgb b) {
    return a.r == b.r && a.g == b.g && a.b == b.b;
}

/* ------------------------------------------------------------------ */
/* URL detection                                                       */
/* ------------------------------------------------------------------ */

static int url_char(int c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') ||
           c == '-' || c == '.' || c == '_' || c == '~' || c == ':' ||
           c == '/' || c == '?' || c == '#' || c == '[' || c == ']' ||
           c == '@' || c == '!' || c == '$' || c == '&' || c == '\'' ||
           c == '(' || c == ')' || c == '*' || c == '+' || c == ',' ||
           c == ';' || c == '%' || c == '=';
}

static int url_scheme(const char *s, size_t len, size_t i, size_t *start) {
    static const char *schemes[] = {
        "https://", "http://", "file://", "ftp://", "mailto:", NULL
    };
    for (int k = 0; schemes[k]; k++) {
        size_t n = strlen(schemes[k]);
        if (i + n <= len && memcmp(s + i, schemes[k], n) == 0) {
            *start = i;
            return 1;
        }
    }
    if (i + 4 <= len && memcmp(s + i, "www.", 4) == 0) {
        if (i == 0 || (!isalnum((unsigned char)s[i - 1]) && s[i - 1] != '_' && s[i - 1] != '/')) {
            *start = i;
            return 1;
        }
    }
    return 0;
}

static size_t url_trim_end(const char *s, size_t start, size_t end) {
    while (end > start) {
        unsigned char c = (unsigned char)s[end - 1];
        if (c == '.' || c == ',' || c == ';' || c == ':' || c == '!' ||
            c == '?' || c == '\'' || c == '"' )
            end--;
        else if (c == ')' || c == ']' || c == '}' || c == '>') {
            unsigned char open = (c == ')') ? '(' : (c == ']') ? '[' : (c == '}') ? '{' : '<';
            int bal = 0;
            for (size_t i = start; i < end; i++) {
                if ((unsigned char)s[i] == open) bal++;
                if ((unsigned char)s[i] == c) bal--;
            }
            if (bal < 0)
                end--;
            else
                break;
        } else {
            break;
        }
    }
    return end;
}

static void build_line_text(Term *t, uint64_t line, char *buf, size_t bufsz,
                            int *col_at_byte, int *byte_at_col) {
    size_t n = 0;
    int cols = t->cols;
    for (int c = 0; c <= cols; c++)
        byte_at_col[c] = (int)n;
    for (int col = 0; col < cols;) {
        VTermScreenCell cell;
        term_cell(t, line, col, &cell);
        int w = cell.width > 0 ? cell.width : 1;
        int start_byte = (int)n;
        if (cell.width == 0) {
            byte_at_col[col] = (int)n;
            col++;
            continue;
        }
        if (cell.chars[0] == 0 || cell.chars[0] == PLACEHOLDER) {
            if (n + 1 < bufsz) {
                buf[n] = ' ';
                col_at_byte[n] = col;
                n++;
            }
        } else {
            for (int k = 0; k < VTERM_MAX_CHARS_PER_CELL && cell.chars[k]; k++) {
                char tmp[4];
                int len = utf8_encode(cell.chars[k], tmp);
                if (n + (size_t)len >= bufsz)
                    break;
                for (int j = 0; j < len; j++) {
                    buf[n] = tmp[j];
                    col_at_byte[n] = col;
                    n++;
                }
            }
        }
        for (int j = 0; j < w && col + j <= cols; j++)
            byte_at_col[col + j] = start_byte;
        col += w;
        for (int j = col; j <= cols; j++)
            byte_at_col[j] = (int)n;
    }
    if (n >= bufsz)
        n = bufsz ? bufsz - 1 : 0;
    buf[n] = 0;
    col_at_byte[n] = cols > 0 ? cols - 1 : 0;
}

static int find_url_at(Term *t, uint64_t line, int col,
                       char *out, size_t outsz, int *c0, int *c1) {
    size_t bufsz = (size_t)t->cols * 4 + 8;
    char *buf = malloc(bufsz);
    int *col_at_byte = malloc((bufsz + 1) * sizeof(int));
    int *byte_at_col = malloc(((size_t)t->cols + 2) * sizeof(int));
    int found = 0;
    if (!buf || !col_at_byte || !byte_at_col)
        goto done;

    build_line_text(t, line, buf, bufsz, col_at_byte, byte_at_col);
    size_t len = strlen(buf);
    int b = byte_at_col[col < 0 ? 0 : (col >= t->cols ? t->cols - 1 : col)];
    if (b < 0) b = 0;
    if ((size_t)b > len) b = (int)len;

    for (size_t i = 0; i < len; ) {
        size_t start = 0;
        if (!url_scheme(buf, len, i, &start)) {
            i++;
            continue;
        }
        size_t end = start;
        while (end < len && url_char((unsigned char)buf[end]))
            end++;
        end = url_trim_end(buf, start, end);
        if (end > start && b >= (int)start && b < (int)end) {
            size_t ulen = end - start;
            if (ulen >= outsz)
                ulen = outsz - 1;
            memcpy(out, buf + start, ulen);
            out[ulen] = 0;
            if (strncmp(out, "www.", 4) == 0) {
                char *tmp = malloc(ulen + 9);
                if (tmp) {
                    snprintf(tmp, ulen + 9, "https://%s", out);
                    snprintf(out, outsz, "%s", tmp);
                    free(tmp);
                }
            }
            *c0 = col_at_byte[start];
            *c1 = col_at_byte[end > start ? end - 1 : start];
            found = 1;
            goto done;
        }
        i = end > start ? end : start + 1;
    }

done:
    free(buf);
    free(col_at_byte);
    free(byte_at_col);
    return found;
}

static void open_url(Term *t, const char *url) {
    if (!url || !*url)
        return;
    const char *handler = t->cfg->url_handler[0] ? t->cfg->url_handler : "xdg-open";
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2)
                close(devnull);
        }
        execlp(handler, handler, url, (char *)NULL);
        /* Fallbacks for systems without the configured handler (e.g. no xdg-open). */
        if (strcmp(handler, "xdg-open") != 0)
            execlp("xdg-open", "xdg-open", url, (char *)NULL);
        execlp("gio", "gio", "open", url, (char *)NULL);
        execlp("sensible-browser", "sensible-browser", url, (char *)NULL);
        execlp("x-www-browser", "x-www-browser", url, (char *)NULL);
        execlp("firefox", "firefox", url, (char *)NULL);
        execlp("chromium", "chromium", url, (char *)NULL);
        _exit(127);
    }
}

static int hover_is_url_col(Term *t, uint64_t line, int col) {
    return t->hover_active && line == t->hover_line && col >= t->hover_c0 && col <= t->hover_c1;
}

static void update_hover(Term *t, uint64_t line, int col, int ctrl) {
    char url[2048];
    int c0 = 0, c1 = 0;
    int active = 0;
    if (ctrl && find_url_at(t, line, col, url, sizeof(url), &c0, &c1)) {
        active = 1;
        if (!t->hover_active || t->hover_line != line || t->hover_c0 != c0 ||
            t->hover_c1 != c1 || strcmp(t->hover_url, url) != 0) {
            snprintf(t->hover_url, sizeof(t->hover_url), "%s", url);
            t->hover_line = line;
            t->hover_c0 = c0;
            t->hover_c1 = c1;
            t->hover_active = 1;
            mark_all(t);
        }
    }
    if (!active && t->hover_active) {
        t->hover_active = 0;
        t->hover_url[0] = 0;
        mark_all(t);
    }
    x11_set_pointer(t->x, t->hover_active);
}

static uint32_t utf8_decode(const unsigned char *s, size_t n, size_t *i) {
    unsigned c = s[(*i)++];
    if (c < 0x80)
        return c;
    int extra;
    uint32_t cp;
    if ((c & 0xe0) == 0xc0) {
        extra = 1;
        cp = c & 0x1f;
    } else if ((c & 0xf0) == 0xe0) {
        extra = 2;
        cp = c & 0x0f;
    } else if ((c & 0xf8) == 0xf0) {
        extra = 3;
        cp = c & 0x07;
    } else {
        return 0xfffd;
    }
    for (int k = 0; k < extra; k++) {
        if (*i >= n) {
            *i = n;
            return 0xfffd;
        }
        unsigned cc = s[(*i)++];
        if ((cc & 0xc0) != 0x80)
            return 0xfffd;
        cp = (cp << 6) | (cc & 0x3f);
    }
    return cp;
}

static void draw_row_bg(Term *t, int d, int sel_pass) {
    uint64_t id = view_top(t) + (uint64_t)d;
    int pad = t->cfg->padding;
    int start = -1;
    Rgb run = { 0, 0, 0 };
    int run_sel = 0;

    for (int col = 0; col <= t->cols; col++) {
        int fill = 0;
        Rgb bg = t->cfg->bg;
        int sel = 0;
        if (col < t->cols) {
            VTermScreenCell c;
            term_cell(t, id, col, &c);
            Rgb fg;
            cell_colors(t, &c, id, col, &fg, &bg);
            sel = is_selected(t, id, col);
            if (sel)
                fill = sel_pass;
            else
                fill = !sel_pass && !same_rgb(bg, t->cfg->bg);
        }
        if (start >= 0 && (!fill || sel != run_sel || !same_rgb(bg, run))) {
            x11_fill(t->x, pad + start * t->x->cw, pad + d * t->x->ch,
                     (col - start) * t->x->cw, t->x->ch,
                     x11_color(t->x, run));
            start = -1;
        }
        if (fill && start < 0) {
            start = col;
            run = bg;
            run_sel = sel;
        }
    }
}

static void draw_row_text(Term *t, int d) {
    uint64_t id = view_top(t) + (uint64_t)d;
    int pad = t->cfg->padding;
    int baseline = pad + d * t->x->ch + t->x->ascent;
    int col = 0;

    while (col < t->cols) {
        VTermScreenCell c;
        term_cell(t, id, col, &c);
        if (c.width == 0) {
            col++;
            continue;
        }
        Rgb fg, bg;
        cell_colors(t, &c, id, col, &fg, &bg);
        int fi = (c.attrs.bold ? 1 : 0) | (c.attrs.italic ? 2 : 0);
        int hovered = hover_is_url_col(t, id, col);
        int attr = (c.attrs.underline & 3) | (c.attrs.strike ? 8 : 0) |
                   (c.attrs.conceal ? 16 : 0) | (hovered ? 1 : 0);
        int start = col;
        int n = 0;
        int width = 0;
        char *buf = t->textbuf;

        while (col < t->cols) {
            VTermScreenCell c2;
            term_cell(t, id, col, &c2);
            if (c2.width == 0) {
                col++;
                continue;
            }
            Rgb f2, b2;
            cell_colors(t, &c2, id, col, &f2, &b2);
            int fi2 = (c2.attrs.bold ? 1 : 0) | (c2.attrs.italic ? 2 : 0);
            int hovered2 = hover_is_url_col(t, id, col);
            int attr2 = (c2.attrs.underline & 3) | (c2.attrs.strike ? 8 : 0) |
                        (c2.attrs.conceal ? 16 : 0) | (hovered2 ? 1 : 0);
            if (!same_rgb(f2, fg) || fi2 != fi || attr2 != attr)
                break;
            if (c2.attrs.conceal || c2.chars[0] == 0 ||
                c2.chars[0] == PLACEHOLDER) {
                if (n + 1 < (int)t->textcap)
                    buf[n++] = ' ';
            } else {
                for (int k = 0; k < VTERM_MAX_CHARS_PER_CELL && c2.chars[k]; k++) {
                    if (n + 4 >= (int)t->textcap)
                        break;
                    n += utf8_encode(c2.chars[k], buf + n);
                }
            }
            int adv = c2.width > 0 ? c2.width : 1;
            col += adv;
            width += adv;
        }

        x11_text(t->x, fi, x11_color(t->x, fg),
                 pad + start * t->x->cw, baseline, buf, n);
        if ((attr & 3) && !(attr & 16)) {
            int uy = baseline + 1;
            if (uy >= pad + (d + 1) * t->x->ch)
                uy = pad + (d + 1) * t->x->ch - 1;
            x11_fill(t->x, pad + start * t->x->cw, uy,
                     width * t->x->cw, 1, x11_color(t->x, fg));
        }
        if ((attr & 8) && !(attr & 16)) {
            int sy = baseline - t->x->ascent / 2;
            x11_fill(t->x, pad + start * t->x->cw, sy,
                     width * t->x->cw, 1, x11_color(t->x, fg));
        }
    }
}

static RzImage *term_find_image(Term *t, uint32_t id) {
    for (int i = 0; i < t->images.nimg; i++)
        if (t->images.img[i].id == id)
            return &t->images.img[i];
    return NULL;
}

static void draw_images(Term *t) {
    int pad = t->cfg->padding;
    uint64_t top = view_top(t);
    for (int i = 0; i < t->images.npl; i++) {
        RzPlacement *p = &t->images.pl[i];
        int64_t d = (int64_t)p->line - (int64_t)top;
        if (d + p->rows <= 0 || d >= t->rows)
            continue;
        RzImage *img = term_find_image(t, p->image_id);
        if (!img)
            continue;
        int dx = pad + p->col * t->x->cw + p->x;
        int dy = pad + (int)d * t->x->ch + p->y;
        int dw = p->cols * t->x->cw;
        int dh = p->rows * t->x->ch;
        if (p->sw > 0 && p->sh > 0) {
            int sx = p->sx, sy = p->sy;
            int sw = p->sw, sh = p->sh;
            if (sx < 0) sx = 0;
            if (sy < 0) sy = 0;
            if (sx + sw > img->w) sw = img->w - sx;
            if (sy + sh > img->h) sh = img->h - sy;
            if (sw > 0 && sh > 0)
                x11_image_part(t->x, img->px, img->w, img->h,
                               sx, sy, sw, sh, dx, dy, dw, dh, t->cfg->bg);
        } else {
            x11_image(t->x, img->px, img->w, img->h, dx, dy, dw, dh,
                      t->cfg->bg);
        }
    }
}

typedef struct {
    uint32_t id;
    int rows, cols;
} PGrid;

static int scan_grids(Term *t, PGrid *g, int max) {
    int ng = 0;
    uint64_t top = view_top(t);
    for (int d = 0; d < t->rows; d++) {
        uint64_t line = top + (uint64_t)d;
        for (int c = 0; c < t->cols; c++) {
            VTermScreenCell cell;
            uint32_t id;
            int r, q;
            if (!term_cell(t, line, c, &cell))
                continue;
            if (!placeholder_cell(&cell, &id, &r, &q))
                continue;
            int i;
            for (i = 0; i < ng; i++)
                if (g[i].id == id)
                    break;
            if (i == ng) {
                if (ng >= max)
                    continue;
                g[ng].id = id;
                g[ng].rows = 0;
                g[ng].cols = 0;
                ng++;
            }
            if (r + 1 > g[i].rows)
                g[i].rows = r + 1;
            if (q + 1 > g[i].cols)
                g[i].cols = q + 1;
            RzImage *img = images_find(&t->images, id);
            if (img && img->unicode) {
                if (r + 1 > img->urows)
                    img->urows = r + 1;
                if (q + 1 > img->ucols)
                    img->ucols = q + 1;
                if (img->urows > g[i].rows)
                    g[i].rows = img->urows;
                if (img->ucols > g[i].cols)
                    g[i].cols = img->ucols;
            }
        }
    }
    return ng;
}

static int screen_has_placeholder(Term *t) {
    uint64_t top = view_top(t);
    for (int d = 0; d < t->rows; d++) {
        uint64_t line = top + (uint64_t)d;
        for (int c = 0; c < t->cols; c++) {
            VTermScreenCell cell;
            uint32_t id;
            int r, q;
            if (term_cell(t, line, c, &cell) &&
                placeholder_cell(&cell, &id, &r, &q))
                return 1;
        }
    }
    return 0;
}

static void draw_placeholders(Term *t) {
    PGrid g[32];
    int ng = scan_grids(t, g, 32);
    if (!ng)
        return;
    int pad = t->cfg->padding;
    uint64_t top = view_top(t);
    for (int d = 0; d < t->rows; d++) {
        uint64_t line = top + (uint64_t)d;
        for (int c = 0; c < t->cols; c++) {
            VTermScreenCell cell;
            uint32_t id;
            int r, q;
            if (!term_cell(t, line, c, &cell))
                continue;
            if (!placeholder_cell(&cell, &id, &r, &q))
                continue;
            int gi;
            for (gi = 0; gi < ng; gi++)
                if (g[gi].id == id)
                    break;
            if (gi == ng || g[gi].rows < 1 || g[gi].cols < 1)
                continue;
            RzImage *img = images_find(&t->images, id);
            if (!img || !img->unicode)
                continue;
            int left = (int)((int64_t)img->w * q / g[gi].cols);
            int right = (int)((int64_t)img->w * (q + 1) / g[gi].cols);
            int top_px = (int)((int64_t)img->h * r / g[gi].rows);
            int bot_px = (int)((int64_t)img->h * (r + 1) / g[gi].rows);
            if (right <= left) right = left + 1;
            if (bot_px <= top_px) bot_px = top_px + 1;
            if (right > img->w) right = img->w;
            if (bot_px > img->h) bot_px = img->h;
            x11_image_part(t->x, img->px, img->w, img->h,
                           left, top_px, right - left, bot_px - top_px,
                           pad + c * t->x->cw, pad + d * t->x->ch,
                           t->x->cw, t->x->ch, t->cfg->bg);
        }
    }
}

static void draw_cursor(Term *t) {
    uint64_t id;
    int col;
    if (t->copy_mode) {
        id = t->sel_line;
        col = t->sel_col;
    } else {
        if (!t->cursor_visible)
            return;
        id = t->total_lines + (uint64_t)t->cursor.row;
        col = t->cursor.col;
    }
    int64_t d = (int64_t)id - (int64_t)view_top(t);
    if (d < 0 || d >= t->rows || col < 0 || col >= t->cols)
        return;
    VTermScreenCell c;
    term_cell(t, id, col, &c);
    int w = c.width > 0 ? c.width : 1;
    int px = t->cfg->padding + col * t->x->cw;
    int py = t->cfg->padding + (int)d * t->x->ch;
    XftColor *cc = x11_color(t->x, t->cfg->cursor);
    int shape = t->copy_mode ? VTERM_PROP_CURSORSHAPE_BLOCK : t->cursor_shape;
    if (shape == VTERM_PROP_CURSORSHAPE_UNDERLINE) {
        x11_fill(t->x, px, py + t->x->ch - 2, w * t->x->cw, 2, cc);
    } else if (shape == VTERM_PROP_CURSORSHAPE_BAR_LEFT) {
        x11_fill(t->x, px, py, 2, t->x->ch, cc);
    } else {
        x11_fill(t->x, px, py, w * t->x->cw, t->x->ch, cc);
        if (c.chars[0] && c.chars[0] != PLACEHOLDER && !c.attrs.conceal) {
            char buf[64];
            int n = 0;
            for (int k = 0; k < VTERM_MAX_CHARS_PER_CELL && c.chars[k]; k++)
                n += utf8_encode(c.chars[k], buf + n);
            int fi = (c.attrs.bold ? 1 : 0) | (c.attrs.italic ? 2 : 0);
            x11_text(t->x, fi, x11_color(t->x, t->cfg->bg), px,
                     py + t->x->ascent, buf, n);
        }
    }
}

static void draw_all(Term *t) {
    x11_fill(t->x, 0, 0, t->x->bw, t->x->bh, &t->x->bg);
    for (int d = 0; d < t->rows; d++)
        draw_row_bg(t, d, 0);
    draw_images(t);
    draw_placeholders(t);
    for (int d = 0; d < t->rows; d++)
        draw_row_bg(t, d, 1);
    for (int d = 0; d < t->rows; d++)
        draw_row_text(t, d);
    draw_cursor(t);
}

/* ------------------------------------------------------------------ */
/* copy mode                                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    char *p;
    size_t n, cap;
} TBuf;

static void tb_reserve(TBuf *b, size_t extra) {
    if (b->n + extra + 1 <= b->cap)
        return;
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->n + extra + 1)
        nc *= 2;
    char *np = realloc(b->p, nc);
    if (!np)
        return;
    b->p = np;
    b->cap = nc;
}

static void tb_add(TBuf *b, const char *s, size_t n) {
    tb_reserve(b, n);
    if (b->n + n + 1 > b->cap)
        return;
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void tb_putc(TBuf *b, char c) {
    tb_add(b, &c, 1);
}

static void tb_utf8(TBuf *b, uint32_t cp) {
    char tmp[4];
    int n = utf8_encode(cp, tmp);
    tb_add(b, tmp, (size_t)n);
}

static void tb_trim_end(TBuf *b) {
    while (b->n > 0 && (b->p[b->n - 1] == ' ' || b->p[b->n - 1] == '\t'))
        b->n--;
    if (b->p)
        b->p[b->n] = 0;
}

static void append_cell_text(TBuf *b, VTermScreenCell *c) {
    if (c->width == 0)
        return;
    if (c->chars[0] == 0 || c->chars[0] == PLACEHOLDER) {
        tb_putc(b, ' ');
        return;
    }
    for (int k = 0; k < VTERM_MAX_CHARS_PER_CELL && c->chars[k]; k++)
        tb_utf8(b, c->chars[k]);
}

static char *selection_text(Term *t, size_t *outlen) {
    TBuf b = { 0 };
    uint64_t a = t->anchor_line, z = t->sel_line;
    int ac = t->anchor_col, zc = t->sel_col;
    if (a > z || (a == z && ac > zc)) {
        uint64_t tl = a; a = z; z = tl;
        int tc = ac; ac = zc; zc = tc;
    }

    for (uint64_t l = a; l <= z; l++) {
        int lc = line_cols(t, l);
        if (t->sel_linewise) {
            int end = line_last_nonblank(t, l);
            for (int col = 0; col <= end && col < lc;) {
                VTermScreenCell c;
                term_cell(t, l, col, &c);
                append_cell_text(&b, &c);
                col += c.width > 0 ? c.width : 1;
            }
            tb_trim_end(&b);
        } else {
            int c0 = (l == a) ? ac : 0;
            int c1 = (l == z) ? zc : lc - 1;
            if (c0 < 0) c0 = 0;
            if (c1 >= lc) c1 = lc - 1;
            for (int col = c0; col <= c1 && col < lc;) {
                VTermScreenCell c;
                term_cell(t, l, col, &c);
                append_cell_text(&b, &c);
                col += c.width > 0 ? c.width : 1;
            }
            tb_trim_end(&b);
        }
        if (l < z)
            tb_putc(&b, '\n');
    }
    *outlen = b.n;
    if (!b.p) {
        b.p = malloc(1);
        if (b.p)
            b.p[0] = 0;
    }
    return b.p;
}

static int copy_selection(Term *t) {
    if (!t->sel_active)
        return 0;
    size_t len = 0;
    char *s = selection_text(t, &len);
    if (!s)
        return 0;
    x11_copy(t->x, s, len);
    free(s);
    return 1;
}

static void ensure_visible(Term *t) {
    int maxoff = t->sb_len;
    if (t->sel_line >= t->total_lines) {
        t->view_offset = 0;
    } else {
        uint64_t top = t->total_lines - (uint64_t)t->view_offset;
        if (t->sel_line < top) {
            t->view_offset = (int)(t->total_lines - t->sel_line);
        } else if (t->sel_line >= top + (uint64_t)t->rows) {
            uint64_t nt = t->sel_line - (uint64_t)t->rows + 1;
            t->view_offset = (int)(t->total_lines - nt);
        }
    }
    if (t->view_offset < 0)
        t->view_offset = 0;
    if (t->view_offset > maxoff)
        t->view_offset = maxoff;
}

static void cursor_to(Term *t, uint64_t line, int col) {
    uint64_t maxline = t->total_lines + (uint64_t)t->rows - 1;
    if (line > maxline)
        line = maxline;
    t->sel_line = line;
    int lc = line_cols(t, line);
    if (col < 0)
        col = 0;
    if (col >= lc)
        col = lc > 0 ? lc - 1 : 0;
    t->sel_col = col;
    ensure_visible(t);
    mark_all(t);
}

static void enter_copy(Term *t) {
    t->copy_mode = 1;
    t->sel_active = 0;
    t->sel_linewise = 0;
    t->pending_g = 0;
    t->sel_line = t->total_lines + (uint64_t)t->cursor.row;
    t->sel_col = t->cursor.col;
    ensure_visible(t);
    mark_all(t);
}

static void exit_copy(Term *t) {
    t->copy_mode = 0;
    t->sel_active = 0;
    t->sel_linewise = 0;
    t->dragging = 0;
    t->pending_g = 0;
    t->view_offset = 0;
    mark_all(t);
}

static int cell_class(Term *t, uint64_t line, int col) {
    VTermScreenCell c;
    if (!term_cell(t, line, col, &c))
        return 0;
    if (c.width == 0)
        return 0;
    if (c.chars[0] == 0 || c.chars[0] == ' ' || c.chars[0] == '\t')
        return 0;
    if (c.chars[0] == '_' || iswalnum((wint_t)c.chars[0]))
        return 1;
    return 2;
}

static void move_line(Term *t, int delta) {
    int64_t l = (int64_t)t->sel_line + delta;
    uint64_t maxline = t->total_lines + (uint64_t)t->rows - 1;
    if (l < 0) l = 0;
    if ((uint64_t)l > maxline) l = (int64_t)maxline;
    cursor_to(t, (uint64_t)l, t->sel_col);
}

static void move_col(Term *t, int delta) {
    cursor_to(t, t->sel_line, t->sel_col + delta);
}

static void word_forward(Term *t) {
    uint64_t l = t->sel_line;
    int c = t->sel_col;
    uint64_t maxline = t->total_lines + (uint64_t)t->rows - 1;
    for (int guard = 0; guard < 1000000; guard++) {
        int lc = line_cols(t, l);
        if (c + 1 < lc) {
            c++;
        } else {
            if (l >= maxline)
                break;
            l++;
            c = 0;
        }
        int cls = cell_class(t, l, c);
        int prev = c > 0 ? cell_class(t, l, c - 1) : 0;
        if (cls == 1 && prev != 1)
            break;
    }
    cursor_to(t, l, c);
}

static void word_backward(Term *t) {
    uint64_t l = t->sel_line;
    int c = t->sel_col;
    for (int guard = 0; guard < 1000000; guard++) {
        if (c > 0) {
            c--;
        } else {
            if (l == 0)
                break;
            l--;
            c = line_cols(t, l) - 1;
        }
        int cls = cell_class(t, l, c);
        int prev = c > 0 ? cell_class(t, l, c - 1) : 0;
        if (cls == 1 && prev != 1)
            break;
    }
    cursor_to(t, l, c);
}

static void word_end(Term *t) {
    uint64_t l = t->sel_line;
    int c = t->sel_col;
    uint64_t maxline = t->total_lines + (uint64_t)t->rows - 1;
    for (int guard = 0; guard < 1000000; guard++) {
        int lc = line_cols(t, l);
        if (c + 1 < lc) {
            c++;
        } else {
            if (l >= maxline)
                break;
            l++;
            c = 0;
        }
        int cls = cell_class(t, l, c);
        int next = (c + 1 < line_cols(t, l)) ? cell_class(t, l, c + 1) : 0;
        if (cls == 1 && next != 1)
            break;
    }
    cursor_to(t, l, c);
}

static void line_start(Term *t, int smart) {
    int c = 0;
    if (smart) {
        int lc = line_cols(t, t->sel_line);
        while (c < lc && cell_class(t, t->sel_line, c) == 0)
            c++;
    }
    cursor_to(t, t->sel_line, c);
}

static void line_end(Term *t) {
    cursor_to(t, t->sel_line, line_last_nonblank(t, t->sel_line));
}

static int copy_key(Term *t, KeySym ks, unsigned state) {
    int ctrl = state & ControlMask;

    if (ctrl) {
        switch (ks) {
        case XK_u: move_line(t, -(t->rows / 2)); return 1;
        case XK_d: move_line(t, t->rows / 2); return 1;
        case XK_b: move_line(t, -(t->rows - 2)); return 1;
        case XK_f: move_line(t, t->rows - 2); return 1;
        case XK_y: term_scroll(t, 1); return 1;
        case XK_e: term_scroll(t, -1); return 1;
        case XK_g: t->pending_g = 0; return 1;
        default: return 1;
        }
    }

    if (t->pending_g && ks != XK_g)
        t->pending_g = 0;

    switch (ks) {
    case XK_Escape:
    case XK_q:
        exit_copy(t);
        return 1;
    case XK_h:
    case XK_Left:
        move_col(t, -1);
        return 1;
    case XK_l:
    case XK_Right:
        move_col(t, 1);
        return 1;
    case XK_j:
    case XK_Down:
        move_line(t, 1);
        return 1;
    case XK_k:
    case XK_Up:
        move_line(t, -1);
        return 1;
    case XK_0:
    case XK_Home:
        line_start(t, 0);
        return 1;
    case XK_asciicircum:
        line_start(t, 1);
        return 1;
    case XK_dollar:
    case XK_End:
        line_end(t);
        return 1;
    case XK_w:
        word_forward(t);
        return 1;
    case XK_b:
        word_backward(t);
        return 1;
    case XK_e:
        word_end(t);
        return 1;
    case XK_g:
        if (t->pending_g) {
            t->pending_g = 0;
            cursor_to(t, 0, 0);
        } else {
            t->pending_g = 1;
        }
        return 1;
    case XK_G:
        cursor_to(t, t->total_lines + (uint64_t)t->rows - 1, 0);
        line_end(t);
        return 1;
    case XK_v:
        if (t->sel_active && !t->sel_linewise) {
            t->sel_active = 0;
        } else {
            t->sel_active = 1;
            t->sel_linewise = 0;
            t->anchor_line = t->sel_line;
            t->anchor_col = t->sel_col;
        }
        mark_all(t);
        return 1;
    case XK_V:
        t->sel_active = 1;
        t->sel_linewise = 1;
        t->anchor_line = t->sel_line;
        t->anchor_col = t->sel_col;
        mark_all(t);
        return 1;
    case XK_y:
        if (!t->sel_active) {
            t->sel_active = 1;
            t->sel_linewise = 1;
            t->anchor_line = t->sel_line;
            t->anchor_col = 0;
        }
        copy_selection(t);
        t->sel_active = 0;
        exit_copy(t);
        return 1;
    case XK_o:
        {
            char url[2048];
            int c0 = 0, c1 = 0;
            if (find_url_at(t, t->sel_line, t->sel_col, url, sizeof(url), &c0, &c1))
                open_url(t, url);
            return 1;
        }
    case XK_Return:
        if (t->sel_active) {
            copy_selection(t);
            t->sel_active = 0;
            exit_copy(t);
            return 1;
        } else {
            char url[2048];
            int c0 = 0, c1 = 0;
            if (find_url_at(t, t->sel_line, t->sel_col, url, sizeof(url), &c0, &c1)) {
                open_url(t, url);
                return 1;
            }
            exit_copy(t);
            return 1;
        }
    case XK_Page_Up:
        move_line(t, -(t->rows - 2));
        return 1;
    case XK_Page_Down:
        move_line(t, t->rows - 2);
        return 1;
    default:
        return 1;
    }
}

void term_scroll(Term *t, int lines) {
    t->view_offset += lines;
    if (t->view_offset < 0)
        t->view_offset = 0;
    if (t->view_offset > t->sb_len)
        t->view_offset = t->sb_len;
    mark_all(t);
}

/* ------------------------------------------------------------------ */
/* init / spawn / resize                                               */
/* ------------------------------------------------------------------ */

static int calc_rows(Term *t, int h) {
    int rows = (h - 2 * t->cfg->padding) / t->x->ch;
    return rows < 1 ? 1 : rows;
}

static int calc_cols(Term *t, int w) {
    int cols = (w - 2 * t->cfg->padding) / t->x->cw;
    return cols < 1 ? 1 : cols;
}

static void apply_colors(Term *t) {
    VTermColor f, b;
    vterm_color_rgb(&f, t->cfg->fg.r, t->cfg->fg.g, t->cfg->fg.b);
    vterm_color_rgb(&b, t->cfg->bg.r, t->cfg->bg.g, t->cfg->bg.b);
    vterm_state_set_default_colors(t->state, &f, &b);
    for (int i = 0; i < 256; i++) {
        VTermColor c;
        vterm_color_rgb(&c, t->cfg->palette[i].r, t->cfg->palette[i].g,
                        t->cfg->palette[i].b);
        vterm_state_set_palette_color(t->state, i, &c);
    }
    vterm_state_set_bold_highbright(t->state, 1);
}

static int spawn_shell(Term *t) {
    const char *shell = t->cfg->shell[0] ? t->cfg->shell : getenv("SHELL");
    if (!shell || !*shell)
        shell = "/bin/sh";
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_row = (unsigned short)t->rows;
    ws.ws_col = (unsigned short)t->cols;
    ws.ws_xpixel = (unsigned short)(t->cols * t->x->cw);
    ws.ws_ypixel = (unsigned short)(t->rows * t->x->ch);
    int master = -1;
    pid_t pid = forkpty(&master, NULL, NULL, &ws);
    if (pid < 0)
        return 0;
    if (pid == 0) {
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        setenv("TERM_PROGRAM", "rzt", 1);
        setenv("TERM_PROGRAM_VERSION", "0.1", 1);
        if (t->cfg->shell_is_command)
            execl("/bin/sh", "/bin/sh", "-c", shell, (char *)NULL);
        else
            execl(shell, shell, (char *)NULL);
        _exit(127);
    }
    t->pty = master;
    t->pid = pid;
    return 1;
}

int term_init(Term *t, Config *cfg, X11 *x) {
    memset(t, 0, sizeof(*t));
    t->cfg = cfg;
    t->x = x;
    t->pty = -1;
    t->win_w = x->bw;
    t->win_h = x->bh;
    t->rows = calc_rows(t, t->win_h);
    t->cols = calc_cols(t, t->win_w);
    t->cursor_visible = 1;
    t->cursor_shape = VTERM_PROP_CURSORSHAPE_BLOCK;
    t->focused = 1;
    t->dirty = calloc((size_t)t->rows, 1);
    t->textcap = (size_t)t->cols * 32 + 64;
    t->textbuf = malloc(t->textcap);
    images_init(&t->images);

    t->vt = vterm_new(t->rows, t->cols);
    if (!t->vt)
        return 0;
    vterm_set_utf8(t->vt, 1);
    t->state = vterm_obtain_state(t->vt);
    t->screen = vterm_obtain_screen(t->vt);
    vterm_screen_set_callbacks(t->screen, &screen_cbs, t);
    vterm_screen_enable_altscreen(t->screen, 1);
    vterm_screen_enable_reflow(t->screen, 0);
    vterm_screen_set_damage_merge(t->screen, VTERM_DAMAGE_ROW);
    vterm_screen_set_unrecognised_fallbacks(t->screen, &state_fallbacks, t);
    vterm_screen_reset(t->screen, 1);
    apply_colors(t);

    if (!spawn_shell(t))
        return 0;
    vterm_output_set_callback(t->vt, vt_output, t);
    mark_all(t);
    return 1;
}

void term_free(Term *t) {
    if (t->pid > 0) {
        kill(-t->pid, SIGHUP);
        kill(t->pid, SIGHUP);
    }
    if (t->pty >= 0)
        close(t->pty);
    if (t->vt)
        vterm_free(t->vt);
    for (int i = 0; i < t->sb_len; i++) {
        SbLine *l = sb_at(t, i);
        if (l)
            free(l->cells);
    }
    free(t->sb);
    free(t->dirty);
    free(t->apc);
    free(t->textbuf);
    images_free(&t->images);
}

void term_resize(Term *t, int w, int h) {
    t->win_w = w;
    t->win_h = h;
    int rows = calc_rows(t, h);
    int cols = calc_cols(t, w);
    if (rows == t->rows && cols == t->cols)
        return;

    t->rows = rows;
    t->cols = cols;
    free(t->dirty);
    t->dirty = calloc((size_t)rows, 1);
    t->textcap = (size_t)cols * 32 + 64;
    char *nb = realloc(t->textbuf, t->textcap);
    if (nb)
        t->textbuf = nb;
    vterm_set_size(t->vt, rows, cols);
    if (t->pty >= 0) {
        struct winsize ws;
        memset(&ws, 0, sizeof(ws));
        ws.ws_row = (unsigned short)rows;
        ws.ws_col = (unsigned short)cols;
        ws.ws_xpixel = (unsigned short)(cols * t->x->cw);
        ws.ws_ypixel = (unsigned short)(rows * t->x->ch);
        ioctl(t->pty, TIOCSWINSZ, &ws);
    }
    if (t->view_offset > t->sb_len)
        t->view_offset = t->sb_len;
    mark_all(t);
}

void term_feed(Term *t, const char *data, size_t len) {
    if (len == 0)
        return;
    vterm_input_write(t->vt, data, len);
    vterm_screen_flush_damage(t->screen);
}

void term_redraw_all(Term *t) {
    mark_all(t);
}

void term_render(Term *t) {
    uint64_t oldest = t->total_lines - (uint64_t)t->sb_len;
    images_prune(&t->images, oldest);

    int full = t->dirty_all || t->images.npl > 0 || !t->dirty ||
               (t->images.nimg > 0 && screen_has_placeholder(t));
    if (full) {
        draw_all(t);
        t->dirty_all = 0;
        if (t->dirty)
            memset(t->dirty, 0, (size_t)t->rows);
    } else {
        for (int d = 0; d < t->rows; d++) {
            if (!t->dirty[d])
                continue;
            x11_fill(t->x, 0, t->cfg->padding + d * t->x->ch,
                     t->x->bw, t->x->ch, &t->x->bg);
            draw_row_bg(t, d, 0);
            draw_row_bg(t, d, 1);
            draw_row_text(t, d);
        }
        memset(t->dirty, 0, (size_t)t->rows);
        draw_cursor(t);
    }
    x11_frame_end(t->x);
}

/* ------------------------------------------------------------------ */
/* input                                                               */
/* ------------------------------------------------------------------ */

static VTermKey map_key(KeySym ks) {
    switch (ks) {
    case XK_Return:
    case XK_KP_Enter: return VTERM_KEY_ENTER;
    case XK_Tab:
    case XK_ISO_Left_Tab: return VTERM_KEY_TAB;
    case XK_BackSpace: return VTERM_KEY_BACKSPACE;
    case XK_Escape: return VTERM_KEY_ESCAPE;
    case XK_Up: return VTERM_KEY_UP;
    case XK_Down: return VTERM_KEY_DOWN;
    case XK_Left: return VTERM_KEY_LEFT;
    case XK_Right: return VTERM_KEY_RIGHT;
    case XK_Insert:
    case XK_KP_Insert: return VTERM_KEY_INS;
    case XK_Delete:
    case XK_KP_Delete: return VTERM_KEY_DEL;
    case XK_Home:
    case XK_KP_Home: return VTERM_KEY_HOME;
    case XK_End:
    case XK_KP_End: return VTERM_KEY_END;
    case XK_Prior:
    case XK_KP_Prior: return VTERM_KEY_PAGEUP;
    case XK_Next:
    case XK_KP_Next: return VTERM_KEY_PAGEDOWN;
    default: break;
    }
    if (ks >= XK_F1 && ks <= XK_F12)
        return VTERM_KEY_FUNCTION((int)(ks - XK_F1 + 1));
    return VTERM_KEY_NONE;
}

static VTermModifier key_mods(unsigned state) {
    VTermModifier m = VTERM_MOD_NONE;
    if (state & ShiftMask) m |= VTERM_MOD_SHIFT;
    if (state & ControlMask) m |= VTERM_MOD_CTRL;
    if (state & Mod1Mask) m |= VTERM_MOD_ALT;
    return m;
}

void term_key(Term *t, XKeyEvent *ev) {
    KeySym ks = NoSymbol;
    char buf[128];
    int n = x11_lookup_key(t->x, ev, buf, sizeof(buf), &ks);
    unsigned st = ev->state;
    int ctrl = (st & ControlMask) != 0;
    int shift = (st & ShiftMask) != 0;

    if (ctrl && shift && ks == XK_space) {
        if (!t->alt_screen)
            enter_copy(t);
        return;
    }
    if (ctrl && shift && (ks == XK_v || ks == XK_V)) {
        x11_request_paste(t->x, 0);
        return;
    }
    if (shift && ks == XK_Insert) {
        x11_request_paste(t->x, 0);
        return;
    }
    if (shift && ks == XK_Page_Up) {
        term_scroll(t, t->rows - 2);
        return;
    }
    if (shift && ks == XK_Page_Down) {
        term_scroll(t, -(t->rows - 2));
        return;
    }

    if (t->copy_mode) {
        if (copy_key(t, ks, st))
            return;
    }

    VTermKey key = map_key(ks);
    if (key != VTERM_KEY_NONE) {
        vterm_keyboard_key(t->vt, key, key_mods(st));
        return;
    }

    if (n > 0) {
        /* X has already resolved shift/ctrl into the produced bytes, so only
         * pass ALT (which libvterm encodes as an ESC prefix). */
        VTermModifier m = (st & Mod1Mask) ? VTERM_MOD_ALT : VTERM_MOD_NONE;
        const unsigned char *p = (const unsigned char *)buf;
        size_t i = 0, len = (size_t)n;
        while (i < len) {
            uint32_t cp = utf8_decode(p, len, &i);
            vterm_keyboard_unichar(t->vt, cp, m);
        }
    }
}

void term_paste(Term *t, const char *s, size_t len) {
    if (!s || len == 0)
        return;
    vterm_keyboard_start_paste(t->vt);
    write_ctx(t, s, len);
    vterm_keyboard_end_paste(t->vt);
}

static void mouse_cell(Term *t, int x, int y, uint64_t *line, int *col) {
    int c = (x - t->cfg->padding) / t->x->cw;
    int r = (y - t->cfg->padding) / t->x->ch;
    if (c < 0) c = 0;
    if (c >= t->cols) c = t->cols - 1;
    if (r < 0) r = 0;
    if (r >= t->rows) r = t->rows - 1;
    *col = c;
    *line = view_top(t) + (uint64_t)r;
}

void term_button(Term *t, XButtonEvent *ev, int pressed) {
    uint64_t line;
    int col;
    mouse_cell(t, ev->x, ev->y, &line, &col);

    if (ev->button == Button4 || ev->button == Button5) {
        if (t->mouse_mode != VTERM_PROP_MOUSE_NONE && !t->copy_mode) {
            int r = (int)(line - t->total_lines);
            if (r < 0) r = 0;
            if (r >= t->rows) r = t->rows - 1;
            vterm_mouse_move(t->vt, r, col, key_mods(ev->state));
            vterm_mouse_button(t->vt, ev->button == Button4 ? 4 : 5, true,
                               key_mods(ev->state));
            vterm_mouse_button(t->vt, ev->button == Button4 ? 4 : 5, false,
                               key_mods(ev->state));
        } else {
            term_scroll(t, ev->button == Button4 ? 3 : -3);
        }
        return;
    }

    /* Ctrl+left-click opens a URL, even when an app enables mouse reporting. */
    if (ev->button == Button1 && pressed && (ev->state & ControlMask)) {
        char url[2048];
        int c0 = 0, c1 = 0;
        if (find_url_at(t, line, col, url, sizeof(url), &c0, &c1)) {
            open_url(t, url);
            return;
        }
    }

    if (t->mouse_mode != VTERM_PROP_MOUSE_NONE && !t->copy_mode) {
        int r = (int)(line - t->total_lines);
        if (r < 0) r = 0;
        if (r >= t->rows) r = t->rows - 1;
        vterm_mouse_move(t->vt, r, col, key_mods(ev->state));
        if (ev->button >= 1 && ev->button <= 3)
            vterm_mouse_button(t->vt, ev->button, pressed, key_mods(ev->state));
        return;
    }

    if (ev->button != Button1)
        return;

    if (pressed) {
        t->dragging = 1;
        t->sel_active = 1;
        t->sel_linewise = 0;
        t->sel_line = line;
        t->sel_col = col;
        t->anchor_line = line;
        t->anchor_col = col;
        if (t->copy_mode)
            ensure_visible(t);
        else
            mark_all(t);
    } else {
        if (t->dragging) {
            if (t->sel_active &&
                (t->sel_line != t->anchor_line ||
                 t->sel_col != t->anchor_col))
                copy_selection(t);
            t->sel_active = 0;
            t->dragging = 0;
            mark_all(t);
        }
    }
}

void term_motion(Term *t, XMotionEvent *ev) {
    uint64_t line;
    int col;
    mouse_cell(t, ev->x, ev->y, &line, &col);

    if (t->mouse_mode != VTERM_PROP_MOUSE_NONE && !t->copy_mode) {
        if (t->mouse_mode == VTERM_PROP_MOUSE_MOVE ||
            (ev->state & (Button1Mask | Button2Mask | Button3Mask))) {
            int r = (int)(line - t->total_lines);
            if (r < 0) r = 0;
            if (r >= t->rows) r = t->rows - 1;
            vterm_mouse_move(t->vt, r, col, key_mods(ev->state));
        }
        update_hover(t, line, col, 0);
        return;
    }

    update_hover(t, line, col, (ev->state & ControlMask) != 0);

    if (!t->dragging)
        return;
    t->sel_line = line;
    t->sel_col = col;
    if (t->copy_mode)
        ensure_visible(t);
    else
        mark_all(t);
}

void term_focus(Term *t, int in) {
    t->focused = in;
    if (in) {
        if (t->x->ic)
            XSetICFocus(t->x->ic);
        vterm_state_focus_in(t->state);
    } else {
        if (t->x->ic)
            XUnsetICFocus(t->x->ic);
        vterm_state_focus_out(t->state);
    }
    mark_all(t);
}

void term_set_clipboard_text(Term *t, const char *s, size_t len) {
    x11_copy(t->x, s, len);
}
