#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const Rgb xterm16[16] = {
    {0x00, 0x00, 0x00}, {0x80, 0x00, 0x00}, {0x00, 0x80, 0x00}, {0x80, 0x80, 0x00},
    {0x00, 0x00, 0x80}, {0x80, 0x00, 0x80}, {0x00, 0x80, 0x80}, {0xc0, 0xc0, 0xc0},
    {0x80, 0x80, 0x80}, {0xff, 0x00, 0x00}, {0x00, 0xff, 0x00}, {0xff, 0xff, 0x00},
    {0x00, 0x00, 0xff}, {0xff, 0x00, 0xff}, {0x00, 0xff, 0xff}, {0xff, 0xff, 0xff},
};

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s))
        s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = 0;
    return s;
}

static int parse_hex(const char *s, Rgb *out) {
    if (*s == '#')
        s++;
    size_t n = strlen(s);
    unsigned r, g, b;
    if (n == 3) {
        if (sscanf(s, "%1x%1x%1x", &r, &g, &b) != 3)
            return 0;
        r = r * 17; g = g * 17; b = b * 17;
    } else if (n == 6) {
        if (sscanf(s, "%2x%2x%2x", &r, &g, &b) != 3)
            return 0;
    } else {
        return 0;
    }
    if (r > 255 || g > 255 || b > 255)
        return 0;
    out->r = (uint8_t)r;
    out->g = (uint8_t)g;
    out->b = (uint8_t)b;
    return 1;
}

static void build_palette(Config *c) {
    memset(c->palette, 0, sizeof(c->palette));
    for (int i = 0; i < 16; i++)
        c->palette[i] = xterm16[i];
    static const int lv[6] = {0, 95, 135, 175, 215, 255};
    int n = 16;
    for (int r = 0; r < 6; r++)
        for (int g = 0; g < 6; g++)
            for (int b = 0; b < 6; b++) {
                c->palette[n].r = (uint8_t)lv[r];
                c->palette[n].g = (uint8_t)lv[g];
                c->palette[n].b = (uint8_t)lv[b];
                n++;
            }
    for (int i = 0; i < 24; i++) {
        uint8_t v = (uint8_t)(8 + i * 10);
        c->palette[232 + i].r = v;
        c->palette[232 + i].g = v;
        c->palette[232 + i].b = v;
    }
}

void config_defaults(Config *c) {
    memset(c, 0, sizeof(*c));
    snprintf(c->font, sizeof(c->font), "monospace:size=13");
    c->font_size = 13;
    c->padding = 6;
    c->scrollback = 2000;
    c->cursor_blink = 0;
    snprintf(c->url_handler, sizeof(c->url_handler), "xdg-open");
    c->fg = (Rgb){0xd4, 0xd4, 0xd8};
    c->bg = (Rgb){0x10, 0x10, 0x14};
    c->cursor = (Rgb){0xe6, 0xe6, 0xea};
    c->sel_bg = (Rgb){0x3b, 0x42, 0x52};
    c->sel_fg = (Rgb){0xec, 0xef, 0xf4};
    build_palette(c);
}

const char *config_path(void) {
    static char buf[1024];
    const char *env = getenv("RZT_CONFIG");
    if (env && *env)
        return env;

    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        snprintf(buf, sizeof(buf), "%s/rzt/rzt.conf", xdg);
        return buf;
    }
    const char *home = getenv("HOME");
    if (home && *home) {
        snprintf(buf, sizeof(buf), "%s/.config/rzt/rzt.conf", home);
        return buf;
    }
    return "rzt.conf";
}

int config_load(Config *c, const char *path) {
    config_defaults(c);
    if (!path)
        path = config_path();

    FILE *f = fopen(path, "r");
    if (!f)
        return 0;

    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        /* Allow '#' as a colour prefix: only treat it as a comment when it is
         * the first non-space character. */
        if (hash) {
            char *p = line;
            while (*p && isspace((unsigned char)*p))
                p++;
            if (hash == p)
                *hash = 0;
        }
        char *s = trim(line);
        if (!*s || *s == ';')
            continue;
        char *eq = strchr(s, '=');
        if (!eq)
            continue;
        *eq = 0;
        char *key = trim(s);
        char *val = trim(eq + 1);
        size_t vl = strlen(val);
        if (vl >= 2 && ((val[0] == '"' && val[vl - 1] == '"') ||
                        (val[0] == '\'' && val[vl - 1] == '\''))) {
            val[vl - 1] = 0;
            val++;
        }

        if (!strcmp(key, "font")) {
            snprintf(c->font, sizeof(c->font), "%s", val);
        } else if (!strcmp(key, "font_size")) {
            c->font_size = atoi(val);
            if (c->font_size < 4)
                c->font_size = 4;
            if (c->font_size > 96)
                c->font_size = 96;
        } else if (!strcmp(key, "padding")) {
            c->padding = atoi(val);
            if (c->padding < 0)
                c->padding = 0;
            if (c->padding > 200)
                c->padding = 200;
        } else if (!strcmp(key, "scrollback")) {
            c->scrollback = atoi(val);
            if (c->scrollback < 0)
                c->scrollback = 0;
            if (c->scrollback > 100000)
                c->scrollback = 100000;
        } else if (!strcmp(key, "shell")) {
            snprintf(c->shell, sizeof(c->shell), "%s", val);
        } else if (!strcmp(key, "url_handler")) {
            if (*val)
                snprintf(c->url_handler, sizeof(c->url_handler), "%s", val);
        } else if (!strcmp(key, "cursor_blink")) {
            c->cursor_blink = !strcmp(val, "true") || !strcmp(val, "1") || !strcmp(val, "yes");
        } else if (!strcmp(key, "foreground") || !strcmp(key, "fg")) {
            parse_hex(val, &c->fg);
        } else if (!strcmp(key, "background") || !strcmp(key, "bg")) {
            parse_hex(val, &c->bg);
        } else if (!strcmp(key, "cursor")) {
            parse_hex(val, &c->cursor);
        } else if (!strcmp(key, "selection_background") || !strcmp(key, "selbg")) {
            parse_hex(val, &c->sel_bg);
        } else if (!strcmp(key, "selection_foreground") || !strcmp(key, "selfg")) {
            parse_hex(val, &c->sel_fg);
        } else if (!strncmp(key, "color", 5)) {
            int idx = atoi(key + 5);
            if (idx >= 0 && idx < 16)
                parse_hex(val, &c->palette[idx]);
        }
    }
    fclose(f);

    if (!strstr(c->font, "size=")) {
        size_t n = strlen(c->font);
        snprintf(c->font + n, sizeof(c->font) - n, ":size=%d", c->font_size);
    }
    return 1;
}
