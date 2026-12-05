#include "config.h"
#include "term.h"
#include "x11.h"

#include <X11/Xutil.h>
#include <errno.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t got_sigchld = 0;
static volatile sig_atomic_t got_signal = 0;

static void on_chld(int sig) {
    (void)sig;
    got_sigchld = 1;
}

static void on_signal(int sig) {
    (void)sig;
    got_signal = 1;
}

static void usage(FILE *out) {
    fprintf(out,
            "rzt - a small X11 terminal\n"
            "\n"
            "usage: rzt [-c config] [-e command ...]\n"
            "\n"
            "  -c FILE    read configuration from FILE\n"
            "  -e CMD...  run CMD instead of an interactive shell\n"
            "  -h         show this help\n"
            "  -v         show version\n");
}

int main(int argc, char **argv) {
    setlocale(LC_CTYPE, "");

    char *conf = NULL;
    char *run = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-c") && i + 1 < argc) {
            conf = argv[++i];
        } else if (!strcmp(argv[i], "-e")) {
            size_t total = 0;
            for (int j = i + 1; j < argc; j++)
                total += strlen(argv[j]) + 1;
            run = malloc(total + 1);
            if (!run) {
                fprintf(stderr, "rzt: out of memory\n");
                return 1;
            }
            run[0] = 0;
            for (int j = i + 1; j < argc; j++) {
                if (j > i + 1)
                    strcat(run, " ");
                strcat(run, argv[j]);
            }
            break;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) {
            printf("rzt 0.1\n");
            return 0;
        } else {
            fprintf(stderr, "rzt: unknown option '%s'\n", argv[i]);
            usage(stderr);
            return 1;
        }
    }

    Config cfg;
    int loaded = config_load(&cfg, conf);
    if (conf && !loaded) {
        fprintf(stderr, "rzt: cannot read config '%s'\n", conf);
        return 1;
    }
    if (run) {
        snprintf(cfg.shell, sizeof(cfg.shell), "%s", run);
        cfg.shell_is_command = 1;
        free(run);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sa.sa_handler = on_chld;
    sigaction(SIGCHLD, &sa, NULL);

    X11 x;
    if (!x11_init(&x, &cfg)) {
        fprintf(stderr, "rzt: cannot initialise X11\n");
        return 1;
    }

    Term t;
    if (!term_init(&t, &cfg, &x)) {
        fprintf(stderr, "rzt: cannot initialise terminal\n");
        x11_fini(&x);
        return 1;
    }

    int xfd = ConnectionNumber(x.dpy);
    int running = 1;

    while (running && !t.quit && !x.quit) {
        while (XPending(x.dpy)) {
            XEvent ev;
            XNextEvent(x.dpy, &ev);
            if (XFilterEvent(&ev, x.win))
                continue;
            switch (ev.type) {
            case Expose:
                if (ev.xexpose.count == 0)
                    term_redraw_all(&t);
                break;
            case ConfigureNotify: {
                int w = ev.xconfigure.width;
                int h = ev.xconfigure.height;
                x11_resize(&x, w, h);
                term_resize(&t, w, h);
                term_redraw_all(&t);
                break;
            }
            case ClientMessage:
                if ((Atom)ev.xclient.data.l[0] == x.a_wm_delete)
                    t.quit = 1;
                break;
            case KeyPress:
                term_key(&t, &ev.xkey);
                break;
            case ButtonPress:
                term_button(&t, &ev.xbutton, 1);
                break;
            case ButtonRelease:
                term_button(&t, &ev.xbutton, 0);
                break;
            case MotionNotify:
                term_motion(&t, &ev.xmotion);
                break;
            case FocusIn:
                term_focus(&t, 1);
                break;
            case FocusOut:
                term_focus(&t, 0);
                break;
            case SelectionRequest:
                x11_selection_request(&x, &ev);
                break;
            case SelectionNotify: {
                char *data = NULL;
                size_t len = 0;
                if (x11_selection_notify(&x, &ev, &data, &len)) {
                    if (data) {
                        term_paste(&t, data, len);
                        free(data);
                    }
                }
                break;
            }
            default:
                break;
            }
        }

        int dirty = t.dirty_all;
        if (!dirty && t.dirty)
            dirty = memchr(t.dirty, 1, (size_t)t.rows) != NULL;
        if (dirty)
            term_render(&t);

        if (got_signal) {
            running = 0;
            break;
        }

        struct pollfd fds[2];
        fds[0].fd = xfd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        fds[1].fd = t.pty;
        fds[1].events = POLLIN;
        fds[1].revents = 0;
        int pr = poll(fds, 2, 200);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pr > 0 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            char buf[65536];
            ssize_t n = read(t.pty, buf, sizeof(buf));
            if (n > 0) {
                term_feed(&t, buf, (size_t)n);
            } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                running = 0;
                break;
            }
        }

        if (got_sigchld) {
            got_sigchld = 0;
            int status = 0;
            pid_t p = waitpid(t.pid, &status, WNOHANG);
            if (p == t.pid)
                running = 0;
        }
    }

    term_free(&t);
    x11_fini(&x);
    return 0;
}
