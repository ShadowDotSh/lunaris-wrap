/*
 * lunaris-wrap: run a program inside a desktop-background X11 window.
 *
 * Usage: lunaris-wrap [options] -- command [args...]
 * Every argument after "--" that is exactly "WID" becomes the window ID.
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/shapeconst.h>

#define PROG "lunaris-wrap"
#define DEFAULT_WIDTH 640u
#define DEFAULT_HEIGHT 480u

struct options {
    bool daemonize;
    bool override_redirect;
    bool fullscreen;
    bool no_focus;
    bool ignore_input;
};

/* Set by the X error handler. Xlib's default handler would exit() and
 * orphan the child, so errors are recorded and checked instead. */
static int x_error_seen;

static int on_x_error(Display *dpy, XErrorEvent *ev)
{
    char text[256];

    XGetErrorText(dpy, ev->error_code, text, sizeof text);
    fprintf(stderr, PROG ": X error: %s (request %u.%u)\n", text,
            (unsigned)ev->request_code, (unsigned)ev->minor_code);
    x_error_seen = 1;
    return 0;
}

static void usage(FILE *out)
{
    fputs("Usage: " PROG " [options] -- command [args...]\n"
          "  -d, --daemon             run in the background\n"
          "  -o, --override-redirect  bypass the window manager\n"
          "  -f, --fullscreen         cover the whole default screen\n"
          "  -n, --no-focus           never accept keyboard focus\n"
          "  -i, --ignore-input       let mouse events pass through\n"
          "  -h, --help               show this help\n"
          "An argument equal to \"WID\" is replaced with the window ID.\n",
          out);
}

/* Returns the index of the command in argv. Exits on help or misuse. */
static int parse_args(int argc, char **argv, struct options *opt)
{
    static const struct option longopts[] = {
        {"daemon",            no_argument, NULL, 'd'},
        {"override-redirect", no_argument, NULL, 'o'},
        {"fullscreen",        no_argument, NULL, 'f'},
        {"no-focus",          no_argument, NULL, 'n'},
        {"ignore-input",      no_argument, NULL, 'i'},
        {"help",              no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    int c;

    /* "+" stops at the first non-option, so argv is never reordered. */
    while ((c = getopt_long(argc, argv, "+dofnih", longopts, NULL)) != -1) {
        switch (c) {
        case 'd': opt->daemonize = true; break;
        case 'o': opt->override_redirect = true; break;
        case 'f': opt->fullscreen = true; break;
        case 'n': opt->no_focus = true; break;
        case 'i': opt->ignore_input = true; break;
        case 'h': usage(stdout); exit(EXIT_SUCCESS);
        default:  usage(stderr); exit(EXIT_FAILURE);
        }
    }

    /* getopt consumes "--", so it must be the element just before optind. */
    if (optind < 1 || optind >= argc || strcmp(argv[optind - 1], "--") != 0) {
        usage(stderr);
        exit(EXIT_FAILURE);
    }
    return optind;
}

/* Standard double fork. Must run before XOpenDisplay(): forked processes
 * would otherwise share one X socket and corrupt the protocol stream. */
static int daemonize(void)
{
    pid_t pid = fork();

    if (pid < 0) { perror(PROG ": fork"); return -1; }
    if (pid > 0) _exit(EXIT_SUCCESS);

    if (setsid() < 0) { perror(PROG ": setsid"); return -1; }

    /* The second fork drops session leadership, so no controlling
     * terminal can ever be acquired. */
    pid = fork();
    if (pid < 0) { perror(PROG ": fork"); return -1; }
    if (pid > 0) _exit(EXIT_SUCCESS);

    if (chdir("/") < 0) { perror(PROG ": chdir"); return -1; }

    int fd = open("/dev/null", O_RDWR);
    if (fd < 0) { perror(PROG ": open /dev/null"); return -1; }
    if (dup2(fd, STDIN_FILENO) < 0 || dup2(fd, STDOUT_FILENO) < 0 ||
        dup2(fd, STDERR_FILENO) < 0) {
        perror(PROG ": dup2");
        return -1;
    }
    if (fd > STDERR_FILENO)
        close(fd);
    return 0;
}

static int set_atom_property(Display *dpy, Window win, const char *name,
                             char **values, int count)
{
    Atom atoms[4];
    Atom property = XInternAtom(dpy, name, False);

    if (property == None || count > 4 ||
        !XInternAtoms(dpy, values, count, False, atoms))
        return -1;
    XChangeProperty(dpy, win, property, XA_ATOM, 32, PropModeReplace,
                    (const unsigned char *)atoms, count);
    return 0;
}

/* Name, class and EWMH hints. i3 ignores these for override-redirect
 * windows, but compositors (e.g. picom rules) and other WMs read them. */
static int set_hints(Display *dpy, Window win, bool no_focus)
{
    char *type[] = {"_NET_WM_WINDOW_TYPE_DESKTOP"};
    char *state[] = {"_NET_WM_STATE_BELOW", "_NET_WM_STATE_STICKY",
                     "_NET_WM_STATE_SKIP_TASKBAR", "_NET_WM_STATE_SKIP_PAGER"};
    char res_name[] = PROG, res_class[] = "LunarisWrap";

    if (!XStoreName(dpy, win, PROG))
        return -1;

    XClassHint *class_hint = XAllocClassHint();
    if (!class_hint) return -1;
    class_hint->res_name = res_name;
    class_hint->res_class = res_class;
    XSetClassHint(dpy, win, class_hint);
    XFree(class_hint);

    if (no_focus) {
        /* ICCCM: input = False asks the WM never to give us focus. */
        XWMHints *wm_hints = XAllocWMHints();
        if (!wm_hints) return -1;
        wm_hints->flags = InputHint;
        wm_hints->input = False;
        XSetWMHints(dpy, win, wm_hints);
        XFree(wm_hints);
    }

    if (set_atom_property(dpy, win, "_NET_WM_WINDOW_TYPE", type, 1) < 0 ||
        set_atom_property(dpy, win, "_NET_WM_STATE", state, 4) < 0)
        return -1;
    return 0;
}

/* Make the window click-through with an EMPTY input shape. Note that
 * passing None to XFixesSetWindowShapeRegion would do the opposite: it
 * removes any custom shape and restores input over the whole window.
 * Child windows (mpv's) are clipped by this shape too. */
static int make_click_through(Display *dpy, Window win)
{
    int event_base, error_base, major = 0, minor = 0;

    if (!XFixesQueryExtension(dpy, &event_base, &error_base) ||
        !XFixesQueryVersion(dpy, &major, &minor) || major < 2) {
        fputs(PROG ": XFixes 2.0 or newer is required\n", stderr);
        return -1;
    }

    XserverRegion empty = XFixesCreateRegion(dpy, NULL, 0);
    if (empty == None) return -1;
    XFixesSetWindowShapeRegion(dpy, win, ShapeInput, 0, 0, empty);
    XFixesDestroyRegion(dpy, empty);
    return 0;
}

static Window create_window(Display *dpy, const struct options *opt)
{
    int screen = DefaultScreen(dpy);
    unsigned int width = DEFAULT_WIDTH, height = DEFAULT_HEIGHT;

    if (opt->fullscreen) {
        width = (unsigned int)DisplayWidth(dpy, screen);
        height = (unsigned int)DisplayHeight(dpy, screen);
    }

    /* override_redirect is set at creation so i3 never manages (and so
     * never tiles, decorates or focuses) the window. */
    XSetWindowAttributes attr = {
        .background_pixel = BlackPixel(dpy, screen),
        .override_redirect = opt->override_redirect ? True : False,
    };

    x_error_seen = 0;
    Window win = XCreateWindow(dpy, RootWindow(dpy, screen), 0, 0,
                               width, height, 0, CopyFromParent, InputOutput,
                               CopyFromParent,
                               CWBackPixel | CWOverrideRedirect, &attr);

    if (set_hints(dpy, win, opt->no_focus) < 0 ||
        (opt->ignore_input && make_click_through(dpy, win) < 0))
        goto fail;

    /* Map, then drop to the bottom of the stack. An unmanaged window must
     * do this itself, or it would sit on top of everything. */
    XLowerWindow(dpy, win);
    XMapWindow(dpy, win);
    XLowerWindow(dpy, win);

    /* Round-trip: surfaces errors and ensures the window exists on the
     * server before the child tries to use its ID. */
    XSync(dpy, False);
    if (!x_error_seen)
        return win;

fail:
    XDestroyWindow(dpy, win);
    return None;
}

/* Runs in the forked child. Makes no Xlib calls and never returns. */
static void run_child(char **cmd, Window win, const sigset_t *old_mask)
{
    static char wid[32];

    snprintf(wid, sizeof wid, "%lu", (unsigned long)win);
    for (char **arg = cmd; *arg; arg++)
        if (strcmp(*arg, "WID") == 0)
            *arg = wid;

    if (sigprocmask(SIG_SETMASK, old_mask, NULL) < 0) {
        perror(PROG ": sigprocmask");
        _exit(EXIT_FAILURE);
    }
    execvp(cmd[0], cmd);
    perror(PROG ": execvp");
    _exit(127);
}

/* Wait for the child, handling signals synchronously. The signals in set
 * are blocked, so they stay pending until sigwait() collects them; no code
 * runs asynchronously and there are no races. Returns an exit status. */
static int monitor_child(pid_t child, const sigset_t *set)
{
    bool stopping = false;

    for (;;) {
        int sig, status;
        int err = sigwait(set, &sig);

        if (err != 0) {
            fprintf(stderr, PROG ": sigwait: %s\n", strerror(err));
            kill(child, SIGKILL);
            while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
                ;
            return EXIT_FAILURE;
        }

        if (sig == SIGCHLD) {
            /* SIGCHLD also reports stop/continue, so check for an exit. */
            pid_t r = waitpid(child, &status, WNOHANG);
            if (r == 0)
                continue;
            if (r < 0) {
                perror(PROG ": waitpid");
                return EXIT_FAILURE;
            }
            if (stopping)
                return EXIT_SUCCESS;
            if (WIFEXITED(status))
                return WEXITSTATUS(status);
            return 128 + WTERMSIG(status);
        }

        /* SIGINT/SIGTERM: ask politely. A second one forces the issue, so
         * a child that ignores SIGTERM cannot hang us forever. The loop
         * continues until SIGCHLD confirms the child is gone. */
        if (kill(child, stopping ? SIGKILL : SIGTERM) < 0 && errno != ESRCH)
            perror(PROG ": kill");
        kill(child, SIGCONT); /* a stopped child must run to exit */
        stopping = true;
    }
}

int main(int argc, char **argv)
{
    struct options opt = {0};

    /* 1. Arguments */
    char **cmd = argv + parse_args(argc, argv, &opt);

    /* 2. Daemonize, before any X connection exists */
    if (opt.daemonize && daemonize() < 0)
        return EXIT_FAILURE;

    /* 3. Display */
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, PROG ": cannot open display \"%s\"\n",
                XDisplayName(NULL));
        return EXIT_FAILURE;
    }
    XSetErrorHandler(on_x_error);

    int status = EXIT_FAILURE;
    Window win = None;

    /* The child must not inherit the X socket across exec. */
    if (fcntl(ConnectionNumber(dpy), F_SETFD, FD_CLOEXEC) < 0) {
        perror(PROG ": fcntl");
        goto cleanup;
    }

    /* 4. Window */
    win = create_window(dpy, &opt);
    if (win == None) {
        fputs(PROG ": failed to create window\n", stderr);
        goto cleanup;
    }

    /* Block before forking, so an early child exit is not lost. An
     * inherited SIG_IGN for SIGCHLD would auto-reap, so reset it. */
    struct sigaction dfl = {.sa_handler = SIG_DFL};
    sigset_t set, old_mask;

    if (sigemptyset(&dfl.sa_mask) < 0 ||
        sigaction(SIGCHLD, &dfl, NULL) < 0 ||
        sigemptyset(&set) < 0 || sigaddset(&set, SIGINT) < 0 ||
        sigaddset(&set, SIGTERM) < 0 || sigaddset(&set, SIGCHLD) < 0 ||
        sigprocmask(SIG_BLOCK, &set, &old_mask) < 0) {
        perror(PROG ": signal setup");
        goto cleanup;
    }

    /* 5. Fork */
    pid_t child = fork();
    if (child < 0) {
        perror(PROG ": fork");
        goto cleanup;
    }
    if (child == 0)
        run_child(cmd, win, &old_mask); /* 7 */

    /* 6. Monitor */
    status = monitor_child(child, &set);

cleanup:
    if (win != None)
        XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return status;
}
