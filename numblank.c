/*
 * numblank - use the Num Lock key as an on/off switch for your monitors.
 *
 *   Num Lock OFF  ->  screens go black and the monitors power down.
 *   Num Lock ON   ->  screens come straight back.
 *
 * X11 (Xorg) only.  Needs libX11 and libXext (DPMS, SYNC).  Uses no CPU while
 * the screens are on: it sleeps until the X server reports a Num Lock change.
 *
 * Safety rules:
 *   - Screens only go dark when Num Lock is switched off with a key.  A
 *     program changing Num Lock (the desktop restoring it at login, numlockx,
 *     a VM syncing lights) never blanks them, and neither does start-up.
 *   - Num Lock on, by any means, always brings the screens back.
 *   - On exit (normal, Ctrl+C, logout, kill) it turns the screens back on.
 *   - If it dies hard, the X server removes the black window by itself and
 *     any key or mouse movement wakes the monitors, as usual.
 *   - It never grabs the keyboard or mouse, and only one copy runs at a time.
 *
 * SPDX-License-Identifier: MIT
 */
#define _DEFAULT_SOURCE
#include <X11/Xlib.h>
#include <X11/XKBlib.h>
#include <X11/extensions/dpms.h>
#include <X11/extensions/sync.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>

#define VERSION "1.0.0"

/* Timings, in milliseconds. */
#define SETTLE_MS     250   /* Num Lock must stay off this long (ignores glitches) */
#define KEYS_MAX_MS   3000  /* wait up to this long for keys to be let go, since
                               releasing a key would wake the monitors again */
#define KEYS_POLL_MS  50
#define WATCH_MS      1000  /* while dark, check this often that monitors stay off */
#define WAKE_GRACE_MS 10000 /* if mouse/keys wake the monitors, show the hint and
                               power down again after this much quiet */

enum { AWAKE, PENDING, DARK };

static const char *hint_lines[] = {
    "Num Lock is off, so the screens are dark.",
    "Press Num Lock to turn them back on.",
};
#define HINT_LINES (int)(sizeof hint_lines / sizeof hint_lines[0])

static volatile sig_atomic_t got_signal;
static int verbose;

static Display *dpy;
static Window root, overlay;
static GC gc;
static XFontStruct *font;
static int root_w, root_h;

static int xkb_event;
static unsigned int numlock_mask;
static int numlock_on;
static int lock_by_key;       /* was the latest lock-key change made with a key? */

static int have_dpms, we_enabled_dpms;
static int have_idle;
static XSyncCounter idle_counter;

static int phase = AWAKE;
static long long phase_since, next_tick, woke_at;
static int hint_on, hint_x, hint_y;        /* where the hint is centred */
static int hint_l, hint_t, hint_w, hint_h; /* area last drawn */

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static void say(const char *fmt, ...)
{
    char stamp[16];
    time_t t = time(NULL);
    va_list ap;

    strftime(stamp, sizeof stamp, "%H:%M:%S", localtime(&t));
    fprintf(stderr, "numblank %s: ", stamp);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* Never let a protocol error kill us: log it and carry on. */
static int on_x_error(Display *d, XErrorEvent *e)
{
    char text[160];

    XGetErrorText(d, e->error_code, text, sizeof text);
    say("ignored X error: %s (request %d.%d)", text, e->request_code, e->minor_code);
    return 0;
}

static void on_signal(int sig)
{
    got_signal = sig;
}

/* ---------- monitors (DPMS) and idle time (SYNC) ---------- */

static int monitors_on_now(void)
{
    CARD16 level = DPMSModeOn;
    BOOL enabled = False;

    if (!DPMSInfo(dpy, &level, &enabled))
        return 1;
    return !enabled || level == DPMSModeOn;
}

static void monitors_off(void)
{
    CARD16 level;
    BOOL enabled = False;

    if (!have_dpms || !DPMSInfo(dpy, &level, &enabled))
        return;
    if (!enabled) {               /* user had DPMS off; borrow it while dark */
        DPMSEnable(dpy);
        we_enabled_dpms = 1;
    }
    DPMSForceLevel(dpy, DPMSModeOff);
    XSync(dpy, False);
}

static void monitors_on(void)
{
    CARD16 level;
    BOOL enabled = False;

    if (!have_dpms)
        return;
    if (!DPMSInfo(dpy, &level, &enabled) || enabled)
        DPMSForceLevel(dpy, DPMSModeOn);
    if (we_enabled_dpms) {        /* put the user's setting back */
        DPMSDisable(dpy);
        we_enabled_dpms = 0;
    }
    XSync(dpy, False);
}

static void find_idle_counter(void)
{
    int ev, err, major, minor, n, i;
    XSyncSystemCounter *list;

    if (!XSyncQueryExtension(dpy, &ev, &err) || !XSyncInitialize(dpy, &major, &minor))
        return;
    list = XSyncListSystemCounters(dpy, &n);
    for (i = 0; list && i < n; i++) {
        if (!strcmp(list[i].name, "IDLETIME")) {
            idle_counter = list[i].counter;
            have_idle = 1;
        }
    }
    if (list)
        XSyncFreeSystemCounterList(list);
}

/* Milliseconds since the last key press or mouse movement, server-wide. */
static long long idle_ms(long long fallback)
{
    XSyncValue v;

    if (!have_idle || !XSyncQueryCounter(dpy, idle_counter, &v))
        return fallback;
    return ((long long)XSyncValueHigh32(v) << 32) | (unsigned int)XSyncValueLow32(v);
}

static int any_key_down(void)
{
    char keys[32];
    int i;

    XQueryKeymap(dpy, keys);
    for (i = 0; i < 32; i++)
        if (keys[i])
            return 1;
    return 0;
}

/* ---------- the black window and its hint ---------- */

static void hint_clear(void)
{
    if (hint_w)
        XClearArea(dpy, overlay, hint_l, hint_t, hint_w, hint_h, False);
    hint_w = hint_on = 0;
}

static void hint_draw(int cx, int cy)
{
    int i, w = 0, lh, h, l, t;

    hint_clear();
    hint_on = 1;
    hint_x = cx;
    hint_y = cy;
    if (!font)
        return;
    lh = font->ascent + font->descent + 6;
    for (i = 0; i < HINT_LINES; i++) {
        int lw = XTextWidth(font, hint_lines[i], strlen(hint_lines[i]));
        if (lw > w)
            w = lw;
    }
    h = lh * HINT_LINES;
    l = cx - w / 2;
    t = cy - h / 2;
    if (l + w > root_w) l = root_w - w;
    if (t + h > root_h) t = root_h - h;
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    for (i = 0; i < HINT_LINES; i++) {
        int len = strlen(hint_lines[i]);
        int lw = XTextWidth(font, hint_lines[i], len);
        XDrawString(dpy, overlay, gc, l + (w - lw) / 2,
                    t + i * lh + font->ascent, hint_lines[i], len);
    }
    hint_l = l;
    hint_t = t;
    hint_w = w;
    hint_h = h;
}

/* Show the hint where the mouse pointer is, which is where people look. */
static void hint_at_pointer(void)
{
    Window r, c;
    int rx = root_w / 2, ry = root_h / 2, wx, wy;
    unsigned int mask;

    XQueryPointer(dpy, root, &r, &c, &rx, &ry, &wx, &wy, &mask);
    hint_draw(rx, ry);
}

static void make_overlay(void)
{
    static const char *font_names[] = {
        "-*-helvetica-bold-r-normal--25-*-100-100-p-*-iso8859-1",
        "-*-helvetica-bold-r-normal--24-*-*-*-p-*-iso8859-1",
        "10x20", "9x15", "fixed", NULL,
    };
    int scr = DefaultScreen(dpy);
    XSetWindowAttributes a;
    XColor grey, exact, none = { 0 };
    char zero = 0;
    Pixmap bit;
    int i;

    bit = XCreateBitmapFromData(dpy, root, &zero, 1, 1);
    a.cursor = XCreatePixmapCursor(dpy, bit, bit, &none, &none, 0, 0); /* invisible */
    XFreePixmap(dpy, bit);

    a.override_redirect = True;   /* window manager leaves it alone */
    a.background_pixel = BlackPixel(dpy, scr);
    /* Selecting clicks means they stop here instead of reaching hidden windows. */
    a.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask;
    overlay = XCreateWindow(dpy, root, 0, 0, root_w, root_h, 0, CopyFromParent,
                            InputOutput, CopyFromParent,
                            CWOverrideRedirect | CWBackPixel | CWCursor | CWEventMask, &a);
    XStoreName(dpy, overlay, "numblank");

    gc = XCreateGC(dpy, overlay, 0, NULL);
    if (XAllocNamedColor(dpy, DefaultColormap(dpy, scr), "gray55", &grey, &exact))
        XSetForeground(dpy, gc, grey.pixel);
    else
        XSetForeground(dpy, gc, WhitePixel(dpy, scr));
    for (i = 0; font_names[i] && !font; i++)
        font = XLoadQueryFont(dpy, font_names[i]);
    if (font)
        XSetFont(dpy, gc, font->fid);
}

/* ---------- state changes ---------- */

static void go_dark(long long now)
{
    XMoveResizeWindow(dpy, overlay, 0, 0, root_w, root_h);
    XMapRaised(dpy, overlay);
    hint_clear();
    monitors_off();
    phase = DARK;
    phase_since = now;
    woke_at = 0;
    next_tick = now + WATCH_MS;
    say("Num Lock off: screens off");
}

static void go_awake(const char *why)
{
    if (phase == DARK) {
        XUnmapWindow(dpy, overlay);
        hint_clear();
        monitors_on();
        say("%s: screens on", why);
    }
    phase = AWAKE;
}

static void numlock_changed(int on, long long now)
{
    if (on == numlock_on)
        return;
    numlock_on = on;
    if (on) {
        go_awake("Num Lock on");
    } else if (phase == AWAKE) {
        phase = PENDING;
        phase_since = now;
        next_tick = now + SETTLE_MS;
    }
}

static void tick(long long now)
{
    if (phase == PENDING) {
        /* By now the X server has told us what caused the change. */
        if (!lock_by_key) {
            phase = AWAKE;
            say("Num Lock was switched off by a program, not the key: screens stay on");
        } else if (now - phase_since >= KEYS_MAX_MS || !any_key_down()) {
            go_dark(now);
        } else {
            next_tick = now + KEYS_POLL_MS;
        }
        return;
    }
    if (phase != DARK)
        return;
    next_tick = now + WATCH_MS;
    if (!have_dpms)
        return;
    if (monitors_on_now()) {
        /* Something woke them: mouse, keyboard or another program. */
        if (!woke_at) {
            woke_at = now;
            XRaiseWindow(dpy, overlay);
            hint_at_pointer();
            if (verbose)
                say("monitors woken; powering down again after %d s of quiet",
                    WAKE_GRACE_MS / 1000);
        } else {
            long long quiet = now - woke_at;
            long long idle = idle_ms(quiet);
            if (idle < quiet)
                quiet = idle;
            if (quiet >= WAKE_GRACE_MS) {
                hint_clear();
                monitors_off();
                woke_at = 0;
            }
        }
    } else if (woke_at) {
        woke_at = 0;
        hint_clear();
    }
}

/* ---------- Num Lock (XKB) ---------- */

static int read_numlock(void)
{
    unsigned int state = 0;

    if (XkbGetIndicatorState(dpy, XkbUseCoreKbd, &state) != Success)
        return numlock_on;
    return (state & numlock_mask) != 0;
}

/* Find which keyboard light is Num Lock and ask to be told when it changes. */
static void watch_numlock(void)
{
    static int warned;
    Atom name = XInternAtom(dpy, "Num Lock", False);
    int idx = -1;
    Bool lit;

    numlock_mask = 0;
    if (XkbGetNamedIndicator(dpy, name, &idx, &lit, NULL, NULL) && idx >= 0 && idx < 32)
        numlock_mask = 1u << idx;
    if (!numlock_mask) {
        numlock_mask = 1u << 1;   /* the usual position */
        if (!warned++)
            say("keyboard has no light named \"Num Lock\"; assuming the usual one");
    }
    XkbSelectEventDetails(dpy, XkbUseCoreKbd, XkbIndicatorStateNotify,
                          XkbAllIndicatorsMask, numlock_mask);
}

static void handle_event(XEvent *ev, long long now)
{
    if (ev->type == xkb_event) {
        XkbEvent *xe = (XkbEvent *)ev;
        switch (xe->any.xkb_type) {
        case XkbStateNotify:          /* keycode 0 means a program did it */
            if (xe->state.changed & XkbModifierLockMask)
                lock_by_key = xe->state.keycode != 0;
            break;
        case XkbIndicatorStateNotify:
            numlock_changed((xe->indicators.state & numlock_mask) != 0, now);
            break;
        case XkbNewKeyboardNotify:
        case XkbNamesNotify:          /* keyboard map reloaded: look again */
            watch_numlock();
            numlock_changed(read_numlock(), now);
            break;
        }
        return;
    }
    switch (ev->type) {
    case ConfigureNotify:             /* monitors added/removed/resized */
        if (ev->xconfigure.window == root) {
            root_w = ev->xconfigure.width;
            root_h = ev->xconfigure.height;
            XMoveResizeWindow(dpy, overlay, 0, 0, root_w, root_h);
        }
        break;
    case Expose:
        if (ev->xexpose.window == overlay && ev->xexpose.count == 0 && hint_on)
            hint_draw(hint_x, hint_y);
        break;
    }
}

/* ---------- main ---------- */

static void usage(FILE *f)
{
    fprintf(f,
        "numblank " VERSION " - Num Lock off turns your screens off, Num Lock on turns them on.\n"
        "\n"
        "usage: numblank [-v] [-h] [-V]\n"
        "  -v  verbose: also log every time the monitors are woken while dark\n"
        "  -h  this help\n"
        "  -V  version\n"
        "\n"
        "It runs quietly in the background. Messages go to standard error\n"
        "(for autostarted programs that is usually ~/.xsession-errors).\n");
}

int main(int argc, char **argv)
{
    static const int stop_signals[] = { SIGTERM, SIGINT, SIGQUIT, SIGHUP };
    const char *session = getenv("XDG_SESSION_TYPE");
    const char *wayland = getenv("WAYLAND_DISPLAY");
    int i, opcode, xkb_error, major = XkbMajorVersion, minor = XkbMinorVersion, dummy;
    struct sigaction sa, old;
    sigset_t block, wait_mask;
    Atom lock;
    int xfd;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose")) {
            verbose = 1;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(argv[i], "-V") || !strcmp(argv[i], "--version")) {
            puts("numblank " VERSION);
            return 0;
        } else {
            usage(stderr);
            return 2;
        }
    }

    if ((session && !strcmp(session, "wayland")) || (wayland && *wayland)) {
        say("this is a Wayland session; numblank only works on X11 (Xorg). Not starting.");
        return 1;
    }
    if (!(dpy = XOpenDisplay(NULL))) {
        say("cannot connect to the X display (is DISPLAY set?). Not starting.");
        return 1;
    }
    XSetErrorHandler(on_x_error);
    root = DefaultRootWindow(dpy);
    root_w = DisplayWidth(dpy, DefaultScreen(dpy));
    root_h = DisplayHeight(dpy, DefaultScreen(dpy));

    if (!XkbQueryExtension(dpy, &opcode, &xkb_event, &xkb_error, &major, &minor)) {
        say("the X server has no XKB keyboard extension, so Num Lock can't be read. Not starting.");
        return 1;
    }
    have_dpms = DPMSQueryExtension(dpy, &dummy, &dummy) && DPMSCapable(dpy);
    if (!have_dpms)
        say("this display can't power monitors down (no DPMS); screens will only go black");
    find_idle_counter();

    make_overlay();

    /* Only one copy per display.  The X server drops the claim if we die. */
    lock = XInternAtom(dpy, "_NUMBLANK_RUNNING", False);
    XGrabServer(dpy);
    if (XGetSelectionOwner(dpy, lock) != None) {
        XUngrabServer(dpy);
        XCloseDisplay(dpy);
        say("already running on this display; nothing to do");
        return 0;
    }
    XSetSelectionOwner(dpy, lock, overlay, CurrentTime);
    XUngrabServer(dpy);
    XFlush(dpy);

    XSelectInput(dpy, root, StructureNotifyMask);
    watch_numlock();
    XkbSelectEventDetails(dpy, XkbUseCoreKbd, XkbStateNotify,
                          XkbAllStateComponentsMask, XkbModifierLockMask);
    XkbSelectEventDetails(dpy, XkbUseCoreKbd, XkbNewKeyboardNotify,
                          XkbAllNewKeyboardEventsMask, XkbAllNewKeyboardEventsMask);
    XkbSelectEventDetails(dpy, XkbUseCoreKbd, XkbNamesNotify,
                          XkbAllNamesMask, XkbIndicatorNamesMask);
    numlock_on = read_numlock();
    say("started (Num Lock is %s)", numlock_on ? "on" : "off");

    /* Stop cleanly on these.  They are blocked except while waiting in
     * pselect(), so there is no gap where one can be missed. */
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sigemptyset(&block);
    for (i = 0; i < (int)(sizeof stop_signals / sizeof stop_signals[0]); i++) {
        sigaction(stop_signals[i], NULL, &old);
        if (stop_signals[i] == SIGHUP && old.sa_handler == SIG_IGN)
            continue;             /* started with nohup: keep ignoring hangups */
        sa.sa_handler = on_signal;
        sigaction(stop_signals[i], &sa, NULL);
        sigaddset(&block, stop_signals[i]);
    }
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);  /* a closed log pipe must not kill us */
    sigprocmask(SIG_BLOCK, &block, &wait_mask);
    for (i = 0; i < (int)(sizeof stop_signals / sizeof stop_signals[0]); i++)
        sigdelset(&wait_mask, stop_signals[i]);   /* even if inherited blocked */

    xfd = ConnectionNumber(dpy);
    while (!got_signal) {
        struct timespec ts, *tp = NULL;
        long long now;
        fd_set fds;

        while (XPending(dpy)) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            handle_event(&ev, now_ms());
        }
        now = now_ms();
        if (phase != AWAKE && now >= next_tick)
            tick(now);
        if (XPending(dpy))            /* round trips above may have queued events */
            continue;

        if (phase != AWAKE) {
            long long wait = next_tick - now_ms();
            if (wait < 0)
                wait = 0;
            ts.tv_sec = wait / 1000;
            ts.tv_nsec = (wait % 1000) * 1000000L;
            tp = &ts;
        }
        FD_ZERO(&fds);
        FD_SET(xfd, &fds);
        if (pselect(xfd + 1, &fds, NULL, NULL, tp, &wait_mask) < 0 && errno != EINTR) {
            say("select failed: %s", strerror(errno));
            break;
        }
    }

    go_awake("exiting");
    XCloseDisplay(dpy);
    if (got_signal)
        say("stopped (signal %d)", (int)got_signal);
    return 0;
}
