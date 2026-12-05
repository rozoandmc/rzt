#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "../third_party/stb_image.h"

#include "image.h"

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_DIM 16384
#define MAX_PIXELS (64u * 1024u * 1024u)
#define MAX_PAYLOAD (64u * 1024u * 1024u)

static int debug_images(void) {
    static int on = -1;
    if (on < 0)
        on = getenv("RZT_DEBUG_IMAGES") ? 1 : 0;
    return on;
}

static int buf_reserve(RzBuf *b, size_t extra) {
    if (b->n + extra + 1 <= b->cap)
        return 1;
    size_t nc = b->cap ? b->cap : 4096;
    while (nc < b->n + extra + 1)
        nc *= 2;
    if (nc > MAX_PAYLOAD)
        return 0;
    char *np = realloc(b->p, nc);
    if (!np)
        return 0;
    b->p = np;
    b->cap = nc;
    return 1;
}

static int buf_add(RzBuf *b, const void *data, size_t n) {
    if (!buf_reserve(b, n))
        return 0;
    memcpy(b->p + b->n, data, n);
    b->n += n;
    b->p[b->n] = 0;
    return 1;
}

static void buf_reset(RzBuf *b) {
    b->n = 0;
    if (b->p)
        b->p[0] = 0;
}

void images_init(Images *im) {
    memset(im, 0, sizeof(*im));
    im->next_id = 1;
    im->next_pid = 1;
}

static void free_image(RzImage *i) {
    free(i->px);
    i->px = NULL;
}

void images_clear(Images *im) {
    for (int i = 0; i < im->nimg; i++)
        free_image(&im->img[i]);
    free(im->img);
    im->img = NULL;
    im->nimg = im->capimg = 0;
    free(im->pl);
    im->pl = NULL;
    im->npl = im->cappl = 0;
    buf_reset(&im->payload);
    im->active = 0;
}

void images_free(Images *im) {
    images_clear(im);
    free(im->payload.p);
    memset(im, 0, sizeof(*im));
}

RzImage *images_find(Images *im, uint32_t id) {
    for (int i = 0; i < im->nimg; i++)
        if (im->img[i].id == id)
            return &im->img[i];
    return NULL;
}

static RzImage *add_image(Images *im, uint32_t id, int w, int h) {
    if (w <= 0 || h <= 0 || w > MAX_DIM || h > MAX_DIM)
        return NULL;
    if ((uint64_t)w * (uint64_t)h > MAX_PIXELS)
        return NULL;
    RzImage *existing = images_find(im, id);
    if (existing)
        free_image(existing);
    RzImage *img = existing;
    if (!img) {
        if (im->nimg == im->capimg) {
            int nc = im->capimg ? im->capimg * 2 : 8;
            RzImage *ni = realloc(im->img, (size_t)nc * sizeof(*ni));
            if (!ni)
                return NULL;
            im->img = ni;
            im->capimg = nc;
        }
        img = &im->img[im->nimg++];
    }
    memset(img, 0, sizeof(*img));
    img->id = id;
    img->w = w;
    img->h = h;
    img->px = malloc((size_t)w * (size_t)h * sizeof(uint32_t));
    if (!img->px) {
        if (img == &im->img[im->nimg - 1])
            im->nimg--;
        return NULL;
    }
    return img;
}

static void remove_placement_at(Images *im, int idx) {
    memmove(&im->pl[idx], &im->pl[idx + 1],
            (size_t)(im->npl - idx - 1) * sizeof(im->pl[0]));
    im->npl--;
}

static void remove_image(Images *im, uint32_t id) {
    for (int i = im->npl - 1; i >= 0; i--)
        if (im->pl[i].image_id == id)
            remove_placement_at(im, i);
    for (int i = 0; i < im->nimg; i++) {
        if (im->img[i].id == id) {
            free_image(&im->img[i]);
            memmove(&im->img[i], &im->img[i + 1],
                    (size_t)(im->nimg - i - 1) * sizeof(im->img[0]));
            im->nimg--;
            break;
        }
    }
}

void images_delete(Images *im, char what, uint32_t id) {
    if (debug_images())
        fprintf(stderr, "rzt: image delete what=%c id=%u\n", what, id);
    switch (what) {
    case 'a': /* all placements of image, or all images */
    case 'A': /* all placements and image data */
        if (id)
            remove_image(im, id);
        else
            images_clear(im);
        break;
    case 'i': /* image + placements */
    case 'I': /* image data + placements */
    case 'n':
        remove_image(im, id);
        break;
    case 'p':
    case 'P':
    case 'q':
        if (id) {
            for (int i = im->npl - 1; i >= 0; i--)
                if (im->pl[i].placement_id == id)
                    remove_placement_at(im, i);
        }
        break;
    case 'c':
    case 'C':
        /* delete placements at the cursor: not tracked here, ignored */
        break;
    default:
        break;
    }
}

void images_prune(Images *im, uint64_t oldest_line) {
    for (int i = im->npl - 1; i >= 0; i--)
        if (im->pl[i].line < oldest_line)
            remove_placement_at(im, i);
}

static void add_placement(Images *im, ImageCtx *ctx, RzImage *img,
                          int cols, int rows, int ox, int oy, int z,
                          uint32_t pid, int sx, int sy, int sw, int sh) {
    if (cols <= 0 && rows <= 0) {
        cols = (img->w + ctx->cell_w - 1) / ctx->cell_w;
        rows = (img->h + ctx->cell_h - 1) / ctx->cell_h;
    } else if (cols > 0 && rows <= 0) {
        double pxw = (double)cols * ctx->cell_w;
        rows = (int)ceil((double)img->h * pxw / img->w / ctx->cell_h);
    } else if (cols <= 0 && rows > 0) {
        double pxh = (double)rows * ctx->cell_h;
        cols = (int)ceil((double)img->w * pxh / img->h / ctx->cell_w);
    }
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;
    if (cols > 2000) cols = 2000;
    if (rows > 2000) rows = 2000;
    if (pid == 0)
        pid = im->next_pid++;

    int idx = -1;
    if (pid) {
        for (int i = 0; i < im->npl; i++)
            if (im->pl[i].placement_id == pid) {
                idx = i;
                break;
            }
    }
    if (idx < 0) {
        if (im->npl == im->cappl) {
            int nc = im->cappl ? im->cappl * 2 : 8;
            RzPlacement *np = realloc(im->pl, (size_t)nc * sizeof(*np));
            if (!np)
                return;
            im->pl = np;
            im->cappl = nc;
        }
        idx = im->npl++;
    }
    RzPlacement *p = &im->pl[idx];
    memset(p, 0, sizeof(*p));
    p->image_id = img->id;
    p->placement_id = pid;
    p->line = ctx->line;
    p->col = ctx->col;
    p->cols = cols;
    p->rows = rows;
    p->x = ox;
    p->y = oy;
    p->sx = sx;
    p->sy = sy;
    p->sw = sw;
    p->sh = sh;
    p->z = z;
}

static int b64val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int base64_decode(const char *in, size_t n, RzBuf *out) {
    int acc = 0, bits = 0;
    for (size_t i = 0; i < n; i++) {
        int v = b64val((unsigned char)in[i]);
        if (v < 0)
            continue;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            unsigned char byte = (unsigned char)((acc >> bits) & 0xff);
            if (!buf_add(out, &byte, 1))
                return 0;
        }
    }
    return 1;
}

static unsigned char *read_whole_file(const char *path, size_t *out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < 0 || (uint64_t)st.st_size > MAX_PAYLOAD) {
        close(fd);
        return NULL;
    }
    size_t len = (size_t)st.st_size;
    unsigned char *p = malloc(len ? len : 1);
    if (!p) {
        close(fd);
        return NULL;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t r = read(fd, p + off, len - off);
        if (r <= 0)
            break;
        off += (size_t)r;
    }
    close(fd);
    if (off != len) {
        free(p);
        return NULL;
    }
    *out_len = len;
    return p;
}

static int get_ctrl(const char *ctrl, size_t n, char key, int *out) {
    for (size_t i = 0; i + 1 < n; i++) {
        if (ctrl[i] != key || ctrl[i + 1] != '=')
            continue;
        size_t j = i + 2;
        int neg = 0;
        if (j < n && (ctrl[j] == '-' || ctrl[j] == '+')) {
            neg = ctrl[j] == '-';
            j++;
        }
        size_t start = j;
        long v = 0;
        while (j < n && ctrl[j] >= '0' && ctrl[j] <= '9') {
            if (v < 100000000L)
                v = v * 10 + (ctrl[j] - '0');
            j++;
        }
        if (j == start)
            return 0;
        *out = (int)(neg ? -v : v);
        return 1;
    }
    return 0;
}

static char get_ctrl_char(const char *ctrl, size_t n, char key) {
    for (size_t i = 0; i + 2 < n; i++) {
        if (ctrl[i] == key && ctrl[i + 1] == '=') {
            if (ctrl[i + 2] == ',')
                return 0;
            return ctrl[i + 2];
        }
    }
    return 0;
}

static uint32_t image_id(Images *im, uint32_t want) {
    if (want == 0)
        return im->next_id++;
    if (want >= im->next_id)
        im->next_id = want + 1;
    return want;
}

static RzImage *decode_image(Images *im, uint32_t want_id, int format, int w,
                             int h, unsigned char *data, size_t len) {
    if (format == 100) {
        int iw = 0, ih = 0, comp = 0;
        unsigned char *rgba = stbi_load_from_memory(data, (int)len,
                                                    &iw, &ih, &comp, 4);
        if (!rgba)
            return NULL;
        if (iw <= 0 || ih <= 0 || iw > MAX_DIM || ih > MAX_DIM ||
            (uint64_t)iw * (uint64_t)ih > MAX_PIXELS) {
            stbi_image_free(rgba);
            return NULL;
        }
        uint32_t id = image_id(im, want_id);
        RzImage *img = add_image(im, id, iw, ih);
        if (!img) {
            stbi_image_free(rgba);
            return NULL;
        }
        for (int i = 0; i < iw * ih; i++) {
            uint32_t r = rgba[i * 4 + 0];
            uint32_t g = rgba[i * 4 + 1];
            uint32_t b = rgba[i * 4 + 2];
            uint32_t a = rgba[i * 4 + 3];
            img->px[i] = r | (g << 8) | (b << 16) | (a << 24);
        }
        stbi_image_free(rgba);
        return img;
    }

    int bpp = (format == 24) ? 3 : 4;
    if (w <= 0 || h <= 0 || w > MAX_DIM || h > MAX_DIM ||
        (uint64_t)w * (uint64_t)h > MAX_PIXELS)
        return NULL;
    size_t need = (size_t)w * (size_t)h * (size_t)bpp;
    if (len < need)
        return NULL;
    uint32_t id = image_id(im, want_id);
    RzImage *img = add_image(im, id, w, h);
    if (!img)
        return NULL;
    for (int i = 0; i < w * h; i++) {
        uint32_t r = data[i * bpp + 0];
        uint32_t g = data[i * bpp + 1];
        uint32_t b = data[i * bpp + 2];
        uint32_t a = bpp == 4 ? data[i * bpp + 3] : 255;
        img->px[i] = r | (g << 8) | (b << 16) | (a << 24);
    }
    return img;
}

static void place_decoded(Images *im, ImageCtx *ctx, RzImage *img) {
    if (!img)
        return;
    if (debug_images())
        fprintf(stderr, "rzt: image id=%u %dx%d action=%c unicode=%d medium=%c\n",
                img->id, img->w, img->h, im->action, im->unicode, im->medium);
    img->unicode = im->unicode;
    if (im->action == 'T' && !im->unicode)
        add_placement(im, ctx, img, im->cols, im->rows, im->ox, im->oy,
                      im->z, im->pid, 0, 0, 0, 0);
}

static void finish_transmission(Images *im, ImageCtx *ctx) {
    int format = im->format ? im->format : 32;
    if (im->medium == 'f' || im->medium == 't') {
        if (im->payload.n == 0)
            return;
        char *path = strndup(im->payload.p, im->payload.n);
        if (!path)
            return;
        size_t len = 0;
        unsigned char *data = read_whole_file(path, &len);
        if (im->medium == 't')
            unlink(path);
        free(path);
        if (!data)
            return;
        RzImage *img = decode_image(im, im->id, format, im->w, im->h, data, len);
        free(data);
        place_decoded(im, ctx, img);
    } else if (im->medium == 's') {
        if (im->payload.n == 0)
            return;
        /* The payload is the base64 encoding of the shm object name. */
        RzBuf raw = {0};
        if (!base64_decode(im->payload.p ? im->payload.p : "", im->payload.n, &raw)) {
            free(raw.p);
            return;
        }
        char *name = malloc(raw.n + 1);
        if (!name) {
            free(raw.p);
            return;
        }
        memcpy(name, raw.p ? raw.p : "", raw.n);
        name[raw.n] = 0;
        free(raw.p);
        int fd = shm_open(name, O_RDONLY, 0);
        free(name);
        if (fd < 0)
            return;
        struct stat st;
        if (fstat(fd, &st) < 0 || st.st_size <= 0 ||
            (uint64_t)st.st_size > MAX_PAYLOAD) {
            close(fd);
            return;
        }
        size_t len = (size_t)st.st_size;
        unsigned char *data = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if (data == MAP_FAILED)
            return;
        RzImage *img = decode_image(im, im->id, format, im->w, im->h, data, len);
        munmap(data, len);
        place_decoded(im, ctx, img);
    } else {
        /* direct: base64 in the payload */
        RzBuf raw = {0};
        if (!base64_decode(im->payload.p ? im->payload.p : "", im->payload.n, &raw)) {
            free(raw.p);
            return;
        }
        RzImage *img = decode_image(im, im->id, format, im->w, im->h,
                                    (unsigned char *)raw.p, raw.n);
        free(raw.p);
        place_decoded(im, ctx, img);
    }
    buf_reset(&im->payload);
    im->active = 0;
}

static void start_transmission(Images *im, char action) {
    buf_reset(&im->payload);
    im->active = 1;
    im->action = action;
    im->format = 0;
    im->medium = 'd';
    im->id = im->pid = 0;
    im->w = im->h = im->cols = im->rows = im->ox = im->oy = im->z = 0;
    im->no_cursor = 0;
    im->unicode = 0;
}

void images_apc(Images *im, ImageCtx *ctx, const char *data, size_t len) {
    if (len < 2 || data[0] != 'G')
        return;
    const char *ctrl = data + 1;
    const char *semi = memchr(ctrl, ';', len - 1);
    size_t ctrl_len = semi ? (size_t)(semi - ctrl) : len - 1;
    const char *payload = semi ? semi + 1 : ctrl + ctrl_len;
    size_t payload_len = semi ? (size_t)(data + len - payload) : 0;

    int v;
    char action = get_ctrl_char(ctrl, ctrl_len, 'a');
    int more = 0;
    if (get_ctrl(ctrl, ctrl_len, 'm', &v))
        more = v;

    if (debug_images())
        fprintf(stderr, "rzt: APC a=%c more=%d ctrl=%.*s\n",
                action ? action : '?', more,
                (int)(ctrl_len > 300 ? 300 : ctrl_len), ctrl);

    if (action == 'q') {
        uint32_t id = 0;
        int iv;
        if (get_ctrl(ctrl, ctrl_len, 'i', &iv))
            id = (uint32_t)iv;
        char resp[64];
        int n = snprintf(resp, sizeof(resp), "\x1b_Gi=%u;OK\x1b\\", id);
        if (ctx->write)
            ctx->write(ctx->u, resp, (size_t)n);
        return;
    }

    if (action == 'd') {
        char what = get_ctrl_char(ctrl, ctrl_len, 'd');
        uint32_t id = 0, pid = 0;
        int iv;
        if (get_ctrl(ctrl, ctrl_len, 'i', &iv))
            id = (uint32_t)iv;
        if (get_ctrl(ctrl, ctrl_len, 'p', &iv))
            pid = (uint32_t)iv;
        if (!what)
            what = (id || pid) ? 'i' : 'a';
        /* Yazi's kitty driver deletes individual placements with
         * `a=d,d=i,i=<id>,p=<placement id>`. */
        if (debug_images())
            fprintf(stderr, "rzt: delete parsed what=%c id=%u pid=%u\n",
                    what ? what : '?', id, pid);
        if (pid)
            images_delete(im, 'p', pid);
        else if (what == 'p' || what == 'P' || what == 'q')
            images_delete(im, what, pid);
        else
            images_delete(im, what, id);
        return;
    }

    if (action == 'p') {
        int iv, sx = 0, sy = 0, sw = 0, sh = 0;
        uint32_t id = 0, pid = 0;
        if (get_ctrl(ctrl, ctrl_len, 'i', &iv))
            id = (uint32_t)iv;
        if (get_ctrl(ctrl, ctrl_len, 'p', &iv))
            pid = (uint32_t)iv;
        im->cols = im->rows = im->ox = im->oy = im->z = 0;
        get_ctrl(ctrl, ctrl_len, 'c', &im->cols);
        get_ctrl(ctrl, ctrl_len, 'r', &im->rows);
        get_ctrl(ctrl, ctrl_len, 'x', &sx);
        get_ctrl(ctrl, ctrl_len, 'y', &sy);
        get_ctrl(ctrl, ctrl_len, 'w', &sw);
        get_ctrl(ctrl, ctrl_len, 'h', &sh);
        get_ctrl(ctrl, ctrl_len, 'X', &im->ox);
        get_ctrl(ctrl, ctrl_len, 'Y', &im->oy);
        get_ctrl(ctrl, ctrl_len, 'z', &im->z);
        im->pid = pid;
        RzImage *img = images_find(im, id);
        if (img)
            add_placement(im, ctx, img, im->cols, im->rows, im->ox, im->oy,
                          im->z, pid, sx, sy, sw, sh);
        return;
    }

    if (action != 't' && action != 'T') {
        /* A transmission without an action is the continuation of an
         * existing chunk sequence; anything else is unknown. */
        if (!im->active)
            return;
    }

    if (!im->active) {
        if (action == 't' || action == 'T')
            start_transmission(im, action);
        else
            im->active = 1;
    }

    if (im->payload.n == 0) {
        /* remember control from the first chunk */
        get_ctrl(ctrl, ctrl_len, 'f', &im->format);
        get_ctrl(ctrl, ctrl_len, 's', &im->w);
        get_ctrl(ctrl, ctrl_len, 'v', &im->h);
        get_ctrl(ctrl, ctrl_len, 'c', &im->cols);
        get_ctrl(ctrl, ctrl_len, 'r', &im->rows);
        get_ctrl(ctrl, ctrl_len, 'x', &im->ox);
        get_ctrl(ctrl, ctrl_len, 'y', &im->oy);
        get_ctrl(ctrl, ctrl_len, 'z', &im->z);
        get_ctrl(ctrl, ctrl_len, 'U', &im->unicode);
        int iv;
        if (get_ctrl(ctrl, ctrl_len, 'i', &iv))
            im->id = (uint32_t)iv;
        if (get_ctrl(ctrl, ctrl_len, 'p', &iv))
            im->pid = (uint32_t)iv;
        char med = get_ctrl_char(ctrl, ctrl_len, 't');
        if (med)
            im->medium = med;
    }

    if (payload_len) {
        if (get_ctrl_char(ctrl, ctrl_len, 't') == 's' && im->payload.n == 0) {
            /* shm payload is a plain name, not base64 */
            buf_add(&im->payload, payload, payload_len);
        } else if (im->medium == 'f' || im->medium == 't') {
            buf_add(&im->payload, payload, payload_len);
        } else {
            buf_add(&im->payload, payload, payload_len);
        }
    }

    if (more)
        return;
    finish_transmission(im, ctx);
}
