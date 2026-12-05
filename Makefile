CC      ?= cc
CFLAGS  ?= -O2 -g
PREFIX  ?= /usr/local

PKGS     = x11 xft fontconfig xrender
CFLAGS  += -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
           $(shell pkg-config --cflags $(PKGS)) \
           -Ithird_party/libvterm/include -Ithird_party/libvterm/src -Isrc
LDLIBS  += $(shell pkg-config --libs $(PKGS)) -lutil -lm

SRCS := $(wildcard src/*.c) $(wildcard third_party/libvterm/src/*.c)
OBJS := $(addprefix build/,$(notdir $(SRCS:.c=.o)))
VPATH := src:third_party/libvterm/src

all: rzt

rzt: $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

build/%.o: %.c
	@mkdir -p build
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

-include $(OBJS:.o=.d)

clean:
	rm -rf build rzt

install: rzt
	install -Dm755 rzt $(DESTDIR)$(PREFIX)/bin/rzt

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/rzt

.PHONY: all clean install uninstall
