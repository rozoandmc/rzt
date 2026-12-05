# rzt

`rzt` is a small, GPU-free X11 terminal written in C. It is built around
libvterm, Xlib/Xft and a small amount of custom rendering code, and it aims to
be a practical daily terminal rather than a full xterm clone.

## Features

- X11 only, plain software rendering (no OpenGL/Vulkan).
- Truecolour text, 256-colour palette, bold/italic/underline/reverse.
- Configurable font (any fontconfig pattern) and colours.
- Scrollback with vim-style navigation, line and multi-line selection, and
  copy to the X clipboard.
- Kitty graphics protocol support:
  - direct RGB/RGBA transmission (`f=24`, `f=32`) and PNG (`f=100`),
  - chunked transmissions,
  - file and POSIX shared-memory transmission,
  - Unicode placeholder cells (`U=1`, `U+10EEEE`) as used by modern
    image viewers,
  - per-placement source rectangles as used by Yazi's kitty driver.
- Tested with [Yazi](https://github.com/sxyazi/yazi): image previews render
  and are correctly removed when the selection changes.

## Building

Dependencies: a C11 compiler, `make`, `pkg-config`, and the development
packages for X11, Xft, XRender and fontconfig.

On Debian/Ubuntu:

```sh
sudo apt install build-essential pkg-config libx11-dev libxft-dev \
                 libxrender-dev libfontconfig1-dev
```

Build and install:

```sh
make
sudo make install          # installs to /usr/local/bin/rzt
```

Third-party code is vendored under `third_party/`, so no network access is
needed to build.

## Usage

```sh
rzt                        # start $SHELL
rzt -c ./my.conf           # use a specific config file
rzt -e yazi ~/Pictures     # run a command instead of the shell
rzt -h
```

Environment:

- `RZT_CONFIG` – path to the configuration file.
- Otherwise the first existing file of
  `$XDG_CONFIG_HOME/rzt/rzt.conf` or `~/.config/rzt/rzt.conf` is used.
  If none exists, built-in defaults apply.

For the child process `rzt` sets `TERM=xterm-256color`,
`COLORTERM=truecolor` and `TERM_PROGRAM=rzt`.

## Configuration

The configuration file is a simple `key = value` format. Lines beginning with
`#` are comments. A sample with all supported keys is in
[`rzt.conf`](rzt.conf).

| Key | Meaning |
| --- | --- |
| `font` | Fontconfig pattern, e.g. `JetBrains Mono:size=14`. If it has no `size=`, `font_size` is appended. |
| `font_size` | Font size used when `font` has no size (default 13). |
| `padding` | Inner window padding in pixels. |
| `scrollback` | Number of scrollback lines kept. |
| `cursor_blink` | `true`/`false`. |
| `shell` | Shell (or command) to start. Defaults to `$SHELL`. |
| `url_handler` | Command used to open URLs (default: `xdg-open`, with fallbacks). |
| `foreground`, `fg` | Default foreground colour. |
| `background`, `bg` | Default background colour. |
| `cursor` | Cursor colour. |
| `selection_foreground`, `selfg` | Selected text colour. |
| `selection_background`, `selbg` | Selection background colour. |
| `color0` … `color15` | Override the first 16 ANSI palette entries. |

Colours are `#rgb`, `#rrggbb`, `rgb:rr/gg/bb` or `rrggbb`.

## Copy mode

Press `Ctrl+Shift+Space` to enter copy mode.

| Key | Action |
| --- | --- |
| `h` `j` `k` `l`, arrows | Move the cursor. |
| `w` `b` `e` | Move by word. |
| `0` `$` | Start/end of line. |
| `g` `G` | Top/bottom of scrollback. |
| `Ctrl+u` / `Ctrl+d` | Half page up/down. |
| `v` | Toggle character selection. |
| `V` | Toggle line selection. |
| `y` or `Enter` | Copy selection and leave copy mode. |
| `Esc` or `q` | Leave copy mode. |

A selection made with `v`/`V` is extended with the same movement keys. The
result is written to both `CLIPBOARD` and `PRIMARY`. `Ctrl+Shift+V` pastes the
clipboard.

While in copy mode the terminal shows the scrollback plus the live screen; new
output continues to be collected.

## URLs

- Hold `Ctrl` and left-click a URL to open it.
- Hovering a URL with `Ctrl` held underlines it and shows a hand cursor.
- In copy mode, move the cursor onto a URL and press `o` (or `Enter` on a URL)
  to open it.
- The opener defaults to `xdg-open`; change it with `url_handler` in
  `rzt.conf`. If the configured opener is not available, `rzt` falls back to
  common system handlers (for example `gio open` or an installed browser).

Detected schemes: `https://`, `http://`, `file://`, `ftp://`, `mailto:` and
bare `www.` links. Trailing punctuation is trimmed when it is not part of the
URL.

## Images and Yazi

`rzt` implements enough of the kitty graphics protocol for image previews. It
supports both the direct placement style (`a=p` / `a=T` followed by explicit
placements) and the newer Unicode-placeholder style, and it answers the
capability probes (direct transmission and shared memory) that programs send
before choosing a transport.

Yazi detects the terminal by querying `XTVERSION`. Vendored libvterm normally
reports itself as `libvterm`, which makes Yazi disable image drivers entirely,
so the copy in `third_party/libvterm` is patched to report `rzt` instead. Yazi
then selects its kitty driver and previews work.

## Limitations

- X11 only; there is no Wayland backend.
- No sixel support, no ligatures, no font fallback for emoji beyond what
  fontconfig/Xft provides at startup.
- No tabs, splits, or URL detection.
- Software image scaling is intentionally simple; very large previews can be
  slow.

## Third-party code

- [libvterm](https://github.com/neovim/libvterm) 0.3.3 – MIT licence
  (`third_party/libvterm`).
- [stb_image.h](https://github.com/nothings/stb) – public domain / MIT
  (`third_party/stb_image.h`).

## Licence

MIT.
