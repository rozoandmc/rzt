#ifndef RZT_IMAGE_H
#define RZT_IMAGE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t id;
    int w, h;
    int unicode; /* placed with U+10EEEE placeholder cells */
    int ucols, urows; /* largest placeholder grid seen for this image */
    uint32_t *px; /* RGBA, R in byte 0, A in byte 3 */
} RzImage;

typedef struct {
    uint32_t image_id;
    uint32_t placement_id;
    uint64_t line; /* absolute scrollback line id of the anchor cell */
    int col;
    int cols, rows; /* cell rectangle */
    int x, y;       /* pixel offsets inside the anchor cell */
    int sx, sy, sw, sh; /* source rectangle in image pixels (0 = whole) */
    int z;
} RzPlacement;

typedef struct {
    char *p;
    size_t n, cap;
} RzBuf;

typedef struct {
    RzImage *img;
    int nimg, capimg;
    RzPlacement *pl;
    int npl, cappl;
    uint32_t next_id, next_pid;

    /* chunked transmission state */
    int active;
    int action, format, medium;
    uint32_t id, pid;
    int w, h, cols, rows, ox, oy, z, no_cursor;
    int unicode;
    RzBuf payload;
} Images;

typedef struct {
    int cell_w, cell_h;
    uint64_t line;
    int col;
    void (*write)(void *u, const char *s, size_t n);
    void *u;
} ImageCtx;

void images_init(Images *im);
void images_free(Images *im);
RzImage *images_find(Images *im, uint32_t id);
void images_apc(Images *im, ImageCtx *ctx, const char *data, size_t len);
void images_delete(Images *im, char what, uint32_t id);
void images_clear(Images *im);
void images_prune(Images *im, uint64_t oldest_line);

#endif
