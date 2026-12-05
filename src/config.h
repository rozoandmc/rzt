#ifndef RZT_CONFIG_H
#define RZT_CONFIG_H

#include <stdint.h>

typedef struct {
    uint8_t r, g, b;
} Rgb;

typedef struct {
    char font[256];
    int  font_size;
    int  padding;
    int  scrollback;
    char shell[512];
    int  shell_is_command;
    char url_handler[256];
    Rgb  fg, bg, cursor, sel_fg, sel_bg;
    Rgb  palette[256];
    int  cursor_blink;
} Config;

void config_defaults(Config *c);
int  config_load(Config *c, const char *path);
const char *config_path(void);

#endif
