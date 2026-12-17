/*
 * x8proxy - give an X client an 8-bit PseudoColor screen with Sun's colormap on any
 * TrueColor X server.
 *
 * Cedar draws for 8-bit PseudoColor framebuffers whose default colormap has
 * Sun's pixel assignment (white 0, black 1): its raster code stores ink bits as pixel
 * values and it cannot initialise a 24-bit screen.  Rather than a nested X server, this
 * proxy sits between Cedar and the real display and rewrites the protocol, so that
 * Cedar's windows are ordinary top-level windows on the user's desktop:
 *
 *   - connection setup: the screen is presented as depth 8 with one PseudoColor visual
 *     (it keeps the id of the server's TrueColor root visual, so ids need no rewriting),
 *     white pixel 0 and black pixel 1, pixmap formats for depths 1 and 8 only, and a
 *     maximum request length small enough that a 32-bpp PutImage still fits;
 *   - colormaps live in the proxy (256 cells each): CreateColormap, AllocColor,
 *     AllocNamedColor, AllocColorCells, StoreColors, QueryColors... are answered here.
 *     A request handled locally is sent on as a harmless request with the same reply
 *     shape (NoOperation, or GetInputFocus when a reply is due), so their sequence
 *     numbers normally stay aligned, and its reply is replaced by the proxy's (the rare
 *     extra upstream request of the quartz-wm workaround below is mapped back);
 *   - pixel values in window attributes and GCs become the TrueColor pixel of the cell's
 *     colour; GXxor is drawn as GXequiv (white being all ones on the server), so XOR
 *     carets, highlights and copies still swap black and white; plane masks become all-ones;
 *   - depth-8 pixmaps become server-depth pixmaps; PutImage of 8-bit ZPixmap/XYPixmap
 *     data is expanded through the colormap; GetImage replies are mapped back to cells;
 *     GetGeometry and GetImage report depth 8;
 *   - MIT-SHM shared pixmaps can be emulated from the guest segment and expanded on
 *     CopyArea/CopyPlane when X8PROXY_MIT_SHM=1; that experimental path is off by
 *     default, making the direct PutImage path the predictable fallback.
 *     BIG-REQUESTS, RENDER, Composite and GLX are hidden (QueryExtension says absent):
 *     their pixel data and picture formats would bypass the 8-bit illusion.
 *
 * The client's byte order is used on both legs (the server answers in the order the
 * client chose), so one set of accessors serves both directions.
 *
 *   x8proxy [-display host:N] [-n N] [-v]
 * listens on display :N (default: the first free one from 20) and prints ":N" on stdout
 * once it is ready.  It accepts both the usual Unix socket and localhost TCP
 * connections on port 6000+N, because Cedar's old Xlib only speaks TCP X11.
 * It runs until killed (run-cedarcd.sh starts it when needed).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/time.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>
#include <X11/X.h>
#include <X11/Xatom.h>
#include <X11/Xauth.h>
#include <X11/Xlib.h>

static int verbose;
static int idle_exit = 300;  /* -idle: seconds without clients before exiting (0: never) */
static void logf_(const char *fmt, ...)
{
    if (!verbose) return;
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "x8proxy: "); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    va_end(ap);
}
static void die(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "x8proxy: "); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

/* ------------------------------------------------------------------ buffers */
typedef struct { uint8_t *p; size_t n, cap; } buf_t;
static uint8_t *breserve(buf_t *b, size_t n)
{
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 4096;
        b->p = realloc(b->p, b->cap);
        if (!b->p) die("out of memory");
    }
    return b->p + b->n;
}
static void bput(buf_t *b, const void *d, size_t n)
{
    memcpy(breserve(b, n), d, n);
    b->n += n;
}
static void bdrop(buf_t *b, size_t n) { memmove(b->p, b->p + n, b->n - n); b->n -= n; }

/* ------------------------------------------------------------------ tables */
#define MAXTAB 4096
typedef struct { uint32_t id; int v; } idv_t;
typedef struct { idv_t e[MAXTAB]; int n; } idset_t;
static int idget(idset_t *s, uint32_t id, int dflt)
{
    for (int i = 0; i < s->n; i++) if (s->e[i].id == id) return s->e[i].v;
    return dflt;
}
static void idput(idset_t *s, uint32_t id, int v)
{
    for (int i = 0; i < s->n; i++) if (s->e[i].id == id) { s->e[i].v = v; return; }
    if (s->n < MAXTAB) { s->e[s->n].id = id; s->e[s->n].v = v; s->n++; }
}
static void iddel(idset_t *s, uint32_t id)
{
    for (int i = 0; i < s->n; i++) if (s->e[i].id == id) { s->e[i] = s->e[--s->n]; return; }
}

typedef struct cell { uint16_t r, g, b; uint8_t used, writable; uint16_t refs; } cell_t;
typedef struct cmap { uint32_t id; cell_t c[256]; struct cmap *next; } cmap_t;

typedef struct gcst { uint32_t id; uint32_t func, fg, bg; int mono; struct gcst *next; } gcst_t;
/* (mono: made for a depth-1 drawable, a bitmap: its pixels are bits, not colours) */

typedef struct shmseg {
    uint32_t shmid, xshmid;
    uint8_t *mem, *mapbase;
    size_t size, maplen;
    int refs, detached, mapped, filemap;
    struct shmseg *next;
} shmseg_t;
typedef struct shmpix {
    uint32_t id;
    shmseg_t *seg;
    uint32_t w, h, offset;
    int depth;
    size_t rowbytes;
    struct shmpix *next;
} shmpix_t;

typedef struct winstate {
    uint32_t id;
    int transient, fixed, focus_hints_sent, expose_selected, expose_sent;
    uint32_t return_focus;
    uint16_t width, height;
    uint8_t configure[32]; int have_configure;
    uint8_t *hints; size_t nhints;
    uint8_t queue[8][32]; int nqueue;  /* delayed ConfigureNotify events */
    struct winstate *next;
} winstate_t;

enum { RP_NONE, RP_GEOMETRY, RP_GETIMAGE, RP_QUERYEXT, RP_LOCAL, RP_ALLOCNAMED, RP_STORENAMED, RP_WINATTR, RP_BITREV };
typedef struct pend {
    uint16_t seq; int kind;
    uint8_t *local; size_t nlocal;   /* RP_LOCAL: the reply to send instead */
    uint32_t cmap, pixel, flags, depth8, w, h, fmt;
    struct pend *next;
} pend_t;

typedef struct conn {
    int cfd, sfd;
    int msb;                 /* client byte order is MSB first */
    int setup_done_c, setup_done_s;
    buf_t cin, sin, cout, sout;
    uint16_t seq;            /* sequence number of the last client request */
    uint16_t useq;           /* sequence number of the last request sent upstream */
    uint16_t *seqmap;        /* upstream sequence number -> client sequence number */
    pend_t *pend, **pendtail;
    cmap_t *cmaps;
    gcst_t *gcs;
    idset_t pixdepth;        /* pixmap id -> client depth */
    shmseg_t *shmsegs;
    shmpix_t *shmpix;
    int shmop, shmerr;
    uint32_t defcmap, rootwin, rootvis;
    int sdepth, sbpp;        /* server root depth and bits per pixel for it */
    int spad;                /* scanline pad of its images */
    uint32_t smaxreq;        /* the server's maximum request length, in 4-byte units */
    uint32_t rmask, gmask, bmask;
    uint8_t palmem[256][4];  /* default-colormap cells as server image bytes */
    int pal_ok;
    int img_msb;             /* server image byte order */
    int bits_lsb;            /* the server's bitmap bit order is LSBFirst (the client is shown MSBFirst) */
    int big_ok;
    winstate_t *winstates;
    uint32_t focus_win;        /* last top-level window seen in a FocusIn event */
    idset_t toplevel;          /* window id -> nonzero for a root child */
    idset_t mapped;            /* window id -> nonzero while mapped */
    uint32_t last_map_win;     /* most recently mapped top-level window */
    uint64_t last_map_ms;
    uint32_t raise_win;        /* replacement to raise once quartz-wm has finished unmapping its predecessor */
    uint64_t raise_due_ms;
    uint32_t expose_win;       /* corrected dialog due a replayed expose */
    uint64_t expose_due_ms;
    struct conn *next;
} conn_t;

static const char *upstream;   /* real display */
static conn_t *conns;
static Display *wm_dpy;        /* independent upstream connection for quartz-wm compatibility raises */
static int quartz_wm;
static Atom a_wm_transient_for;
static int trace_req;   /* X8PROXY_TRACE: log the proxied protocol */
static int shm_optin;   /* X8PROXY_MIT_SHM: expose the experimental shared-pixmap path */

static uint64_t now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

/* ------------------------------------------------------------------ byte order */
static uint16_t r16(conn_t *c, const uint8_t *p) { return c->msb ? (p[0] << 8 | p[1]) : (p[1] << 8 | p[0]); }
static uint32_t r32(conn_t *c, const uint8_t *p)
{
    return c->msb ? ((uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3])
                  : ((uint32_t)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0]);
}
static void w16(conn_t *c, uint8_t *p, uint16_t v) { if (c->msb) { p[0] = v >> 8; p[1] = v; } else { p[0] = v; p[1] = v >> 8; } }
static void w32(conn_t *c, uint8_t *p, uint32_t v)
{
    if (c->msb) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
    else { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
}

/* Most client requests produce exactly one upstream request.  The quartz-wm
   transient workaround below adds a rare extra one, so keep an upstream-to-client
   sequence map for the replies, errors and events coming back.  Mapping an extra
   request to the client request it follows is enough: it has no reply of its own,
   and an event sequence number only names the most recently processed request. */
static void note_upstream_request(conn_t *c)
{
    c->useq++;
    if (c->seqmap) c->seqmap[c->useq] = c->seq;
}

/* ------------------------------------------------------------------ quartz-wm */
static int ignore_xerror(Display *d, XErrorEvent *e)
{
    (void)d; (void)e;
    return 0;
}
static int property_exists(Display *d, Window w, Atom property)
{
    Atom type;
    int format;
    unsigned long nitems, after;
    unsigned char *data = NULL;
    int exists = 0;
    if (XGetWindowProperty(d, w, property, 0, 0, False, AnyPropertyType,
                           &type, &format, &nitems, &after, &data) == Success)
        exists = type != None;
    if (data) XFree(data);
    return exists;
}
static Window supporting_wm_window(Display *d, Atom property)
{
    Atom type;
    int format;
    unsigned long nitems, after;
    unsigned char *data = NULL;
    Window w = None;
    if (XGetWindowProperty(d, DefaultRootWindow(d), property, 0, 1, False, XA_WINDOW,
                           &type, &format, &nitems, &after, &data) == Success &&
        type == XA_WINDOW && format == 32 && nitems >= 1 && data)
        w = (Window)((long *)data)[0];
    if (data) XFree(data);
    return w;
}
static const char *xlib_display_name(void)
{
    /* libX11 does not accept x8proxy's unix:N spelling; :N names the same local socket.
       Launchd XQuartz paths also end in the transport-independent :N form. */
    const char *colon = strrchr(upstream, ':');
    if (!strncmp(upstream, "unix:", 5) || (upstream[0] == '/' && colon)) return colon;
    return upstream;
}
static Display *open_wm_display(void)
{
    return XOpenDisplay(xlib_display_name());
}
static void init_quartz_compat(void)
{
    const char *force = getenv("X8PROXY_QUARTZ_WM");
    if (force && !strcmp(force, "1")) quartz_wm = 1;
    else if (force && !strcmp(force, "0")) quartz_wm = 0;
    else {
        wm_dpy = open_wm_display();
        if (!wm_dpy) {
            quartz_wm = 0;
        } else {
            XSetErrorHandler(ignore_xerror);
            Window root = DefaultRootWindow(wm_dpy);
            Atom native_origin = XInternAtom(wm_dpy, "_NATIVE_SCREEN_ORIGIN", True);
            Atom supporting = XInternAtom(wm_dpy, "_NET_SUPPORTING_WM_CHECK", True);
            Atom wm_name = XInternAtom(wm_dpy, "_NET_WM_NAME", True);
            Window check = supporting ? supporting_wm_window(wm_dpy, supporting) : None;

            /* quartz-wm does not put _NET_WM_NAME on its supporting-window-manager
               window.  On XQuartz that absence, together with a supporting window and
               the server-specific _NATIVE_SCREEN_ORIGIN property, is the available
               quartz-wm fingerprint; another EWMH-compliant window manager on XQuartz
               normally names its supporting window. */
            quartz_wm = native_origin && property_exists(wm_dpy, root, native_origin) &&
                        check != None && !(wm_name && property_exists(wm_dpy, check, wm_name));
            if (!quartz_wm) {
                XCloseDisplay(wm_dpy);
                wm_dpy = NULL;
            }
        }
    }
    if (quartz_wm && !wm_dpy) {
        wm_dpy = open_wm_display();
        if (wm_dpy) XSetErrorHandler(ignore_xerror);
    }
    if (!wm_dpy) quartz_wm = 0;
    if (quartz_wm) a_wm_transient_for = XInternAtom(wm_dpy, "WM_TRANSIENT_FOR", False);
    logf_("quartz-wm replacement raise %s", quartz_wm ? "enabled" : "disabled");
}

/* quartz-wm swallows a click that activates an unfocused window.  Cedar's
   fixed-size transient dialogs are globally active (their WM_HINTS input flag is
   False), so quartz-wm only sends WM_TAKE_FOCUS and waits for the client to move
   the input focus; until that happens every click is another activation click.
   Let quartz-wm set the input focus for those dialogs directly by inserting a
   corrected WM_HINTS property before they are mapped.  The correction is inserted
   into the proxied request stream: an independent upstream connection would race
   CreateWindow/MapWindow.  Only fixed-size transients are changed, so popups and
   ordinary document windows keep Cedar's global-active focus model. */
static winstate_t *winstate_get(conn_t *c, uint32_t win, int create)
{
    for (winstate_t *w = c->winstates; w; w = w->next) if (w->id == win) return w;
    if (!create) return NULL;
    winstate_t *w = calloc(1, sizeof *w);
    w->id = win;
    w->next = c->winstates; c->winstates = w;
    return w;
}
static void winstate_free(conn_t *c, uint32_t win)
{
    for (winstate_t **pp = &c->winstates; *pp; pp = &(*pp)->next)
        if ((*pp)->id == win) {
            winstate_t *w = *pp; *pp = w->next;
            free(w->hints); free(w);
            return;
        }
}
static void quartz_focus_transient(conn_t *c, uint32_t win)
{
    if (!quartz_wm) return;
    winstate_t *w = winstate_get(c, win, 0);
    if (!w || !w->transient || !w->fixed || w->focus_hints_sent || !w->hints || w->nhints < 8) return;
    uint8_t *hints = malloc(w->nhints);
    memcpy(hints, w->hints, w->nhints);
    if (!(r32(c, hints) & 1) || r32(c, hints + 4) != 0) { free(hints); return; }
    w32(c, hints + 4, 1);   /* InputHint: quartz-wm may set the input focus */

    size_t n = 24 + w->nhints;
    uint8_t *r = calloc(1, n);
    r[0] = 18;   /* ChangeProperty */
    r[1] = PropModeReplace;
    w16(c, r + 2, n / 4);
    w32(c, r + 4, win);
    w32(c, r + 8, XA_WM_HINTS);
    w32(c, r + 12, XA_WM_HINTS);
    r[16] = 32;
    w32(c, r + 20, w->nhints / 4);
    memcpy(r + 24, hints, w->nhints);
    bput(&c->sout, r, n);
    note_upstream_request(c);
    w->focus_hints_sent = 1;
    if (trace_req) fprintf(stderr, "x8proxy: corrected focus hints for dialog %#x\n", win);
    free(hints);
    free(r);
}

/* quartz-wm sets the input focus with RevertToNone.  Without a replacement focus
   request, closing a focused dialog therefore leaves the input focus as None and
   the next click on the owner is another swallowed activation click.  Remember
   the focus that a corrected dialog replaced and put it back when that dialog
   goes away. */
static void quartz_note_focus(conn_t *c, uint32_t win)
{
    if (!quartz_wm || !idget(&c->toplevel, win, 0) || c->focus_win == win) return;
    winstate_t *w = winstate_get(c, win, 0);
    if (w && w->focus_hints_sent && !w->return_focus && c->focus_win)
        w->return_focus = c->focus_win;
    c->focus_win = win;
}

static void quartz_set_input_focus(conn_t *c, uint32_t win)
{
    uint8_t r[12] = {42, 0};   /* SetInputFocus, RevertToNone */
    w16(c, r + 2, sizeof r / 4);
    w32(c, r + 4, win);
    w32(c, r + 8, 0);          /* CurrentTime */
    bput(&c->sout, r, sizeof r);
    note_upstream_request(c);
    c->focus_win = win;
}

/* quartz-wm reparents and configures a transient while Cedar is still
   selecting input on it.  When the real Expose/ConfigureNotify pair arrives before
   that final event-mask selection it is lost, and the confirmation code repaints
   only when its long timeout runs.  Once exposure events have actually been
   selected on a corrected dialog, replay one expose for the whole window. */
static void quartz_expose_dialog(conn_t *c, winstate_t *w)
{
    /* Deliver queued ConfigureNotify events first so the type-22 handler
       can initialise the window tree before the Expose triggers repaint. */
    for (int i = 0; i < w->nqueue; i++) {
        w16(c, w->queue[i] + 2, c->seq);
        bput(&c->cout, w->queue[i], 32);
    }
    if (w->nqueue && trace_req)
        fprintf(stderr, "x8proxy: delivered %d queued configures for dialog %#x\n", w->nqueue, w->id);
    w->nqueue = 0;
    uint8_t e[32] = {12, 0};
    w16(c, e + 2, c->seq);
    w32(c, e + 4, w->id);
    w16(c, e + 8, 0);
    w16(c, e + 10, 0);
    w16(c, e + 12, w->width);
    w16(c, e + 14, w->height);
    w16(c, e + 16, 0);         /* count */
    bput(&c->cout, e, sizeof e);
    w->expose_sent = 1;
    if (trace_req) fprintf(stderr, "x8proxy: replayed expose for dialog %#x\n", w->id);
}

static int change_event_mask(conn_t *c, const uint8_t *q, size_t len, uint32_t *events)
{
    if (len < 16) return 0;
    uint32_t mask = r32(c, q + 8);
    if (!(mask & (1u << 11))) return 0;   /* CWEventMask */
    uint32_t n = __builtin_popcount(mask & ((1u << 11) - 1));
    if (12 + n * 4 + 4 > len) return 0;
    *events = r32(c, q + 12 + n * 4);
    return 1;
}

/* ------------------------------------------------------------------ colours */
static cmap_t *cmap_find(conn_t *c, uint32_t id)
{
    for (cmap_t *m = c->cmaps; m; m = m->next) if (m->id == id) return m;
    return NULL;
}
static cmap_t *cmap_new(conn_t *c, uint32_t id, int allocall)
{
    cmap_t *m = calloc(1, sizeof *m);
    m->id = id;
    if (allocall) for (int i = 0; i < 256; i++) { m->c[i].used = 1; m->c[i].writable = 1; m->c[i].refs = 1; }
    m->next = c->cmaps; c->cmaps = m;
    return m;
}
static void cmap_free(conn_t *c, uint32_t id)
{
    for (cmap_t **pp = &c->cmaps; *pp; pp = &(*pp)->next)
        if ((*pp)->id == id) { cmap_t *m = *pp; *pp = m->next; free(m); return; }
}
static cmap_t *cmap_or_default(conn_t *c, uint32_t id)
{
    cmap_t *m = cmap_find(c, id);
    return m ? m : cmap_find(c, c->defcmap);
}
static uint32_t scale(uint16_t v, uint32_t mask)
{
    if (!mask) return 0;
    int shift = __builtin_ctz(mask), bits = __builtin_popcount(mask);
    return ((uint32_t)(v >> (16 - bits)) << shift) & mask;
}
static uint32_t rgb_pixel(conn_t *c, uint16_t r, uint16_t g, uint16_t b)
{
    return scale(r, c->rmask) | scale(g, c->gmask) | scale(b, c->bmask);
}
/* server pixel for a client pixel (looked up in the default colormap: Cedar draws
   in windows that use it, or in colormaps whose cells it fills the same way) */
static uint32_t spix(conn_t *c, uint32_t p)
{
    cmap_t *m = cmap_find(c, c->defcmap);
    cell_t *e = &m->c[p & 255];
    return rgb_pixel(c, e->r, e->g, e->b);
}
static void palette(conn_t *c)
{
    if (c->pal_ok) return;
    cmap_t *m = cmap_find(c, c->defcmap);
    int n = c->sbpp / 8;
    for (int i = 0; i < 256; i++) {
        uint32_t sp = rgb_pixel(c, m->c[i].r, m->c[i].g, m->c[i].b);
        for (int j = 0; j < n; j++) c->palmem[i][c->img_msb ? n - 1 - j : j] = sp >> (8 * j);
    }
    c->pal_ok = 1;
}
static int alloc_ro(cmap_t *m, uint16_t r, uint16_t g, uint16_t b)
{
    for (int i = 0; i < 256; i++)
        if (m->c[i].used && !m->c[i].writable && m->c[i].r == r && m->c[i].g == g && m->c[i].b == b) { m->c[i].refs++; return i; }
    for (int i = 0; i < 256; i++)
        if (!m->c[i].used) {
            m->c[i].used = 1; m->c[i].writable = 0; m->c[i].refs = 1;
            m->c[i].r = r; m->c[i].g = g; m->c[i].b = b;
            return i;
        }
    /* full: the closest read-only colour */
    int best = -1; long bd = 0;
    for (int i = 0; i < 256; i++) {
        long dr = (long)m->c[i].r - r, dg = (long)m->c[i].g - g, db = (long)m->c[i].b - b;
        long d = dr * dr + dg * dg + db * db;
        if (best < 0 || d < bd) { best = i; bd = d; }
    }
    return best;
}
/* closest cell for a server pixel (GetImage) */
static uint8_t cell_for(conn_t *c, uint32_t sp)
{
    cmap_t *m = cmap_find(c, c->defcmap);
    static uint32_t lastsp = 0xffffffff; static uint8_t last;
    static cmap_t *lastm;
    if (sp == lastsp && m == lastm) return last;
    int best = 0; long bd = -1;
    for (int i = 0; i < 256; i++) {
        if (!m->c[i].used) continue;
        uint32_t q = rgb_pixel(c, m->c[i].r, m->c[i].g, m->c[i].b);
        if (q == sp) { best = i; break; }
        long dr = (long)((q & c->rmask) - (sp & c->rmask)) >> __builtin_ctz(c->rmask);
        long dg = (long)((q & c->gmask) >> __builtin_ctz(c->gmask)) - (long)((sp & c->gmask) >> __builtin_ctz(c->gmask));
        long db = (long)((q & c->bmask) >> __builtin_ctz(c->bmask)) - (long)((sp & c->bmask) >> __builtin_ctz(c->bmask));
        long d = dr * dr + dg * dg + db * db;
        if (bd < 0 || d < bd) { best = i; bd = d; }
    }
    lastsp = sp; last = best; lastm = m;
    return best;
}

/* ------------------------------------------------------------------ GC state */
static gcst_t *gc_get(conn_t *c, uint32_t id)
{
    for (gcst_t *g = c->gcs; g; g = g->next) if (g->id == id) return g;
    gcst_t *g = calloc(1, sizeof *g);
    g->id = id; g->func = 3 /* GXcopy */; g->fg = 0; g->bg = 1;
    g->next = c->gcs; c->gcs = g;
    return g;
}
static void gc_del(conn_t *c, uint32_t id)
{
    for (gcst_t **pp = &c->gcs; *pp; pp = &(*pp)->next)
        if ((*pp)->id == id) { gcst_t *g = *pp; *pp = g->next; free(g); return; }
}
/* XOR drawing.  On the 8-bit screen white is pixel 0 and black pixel 1, so XOR with white
   changes nothing and XOR with black swaps black and white.  The proxy draws white as the
   server's all-ones pixel and black as zero, and under that mapping XOR becomes its
   complement: T(a ^ b) = ~(T(a) ^ T(b)).  So GXxor is sent as GXequiv (and GXequiv as
   GXxor) with the ordinary colour translation: fills, stipples, CopyPlane, text and also
   CopyArea from pixmaps (whose pixels were translated when they were drawn: Cedar's
   caret is such a copy) come out as on the 8-bit screen. */
static uint32_t gc_pix(conn_t *c, gcst_t *g, uint32_t p) { return g->mono ? p : spix(c, p); }
static uint32_t server_func(uint32_t f) { return f == 6 ? 9 : f == 9 ? 6 : f; }
static uint32_t gc_fg(conn_t *c, gcst_t *g) { return gc_pix(c, g, g->fg); }

/* ------------------------------------------------------------------ pending replies */
static pend_t *pend_add(conn_t *c, int kind)
{
    pend_t *p = calloc(1, sizeof *p);
    p->seq = c->seq; p->kind = kind;
    *c->pendtail = p; c->pendtail = &p->next;
    return p;
}
static pend_t *pend_take(conn_t *c, uint16_t seq)
{
    /* replies arrive in order; drop entries whose requests produced no reply (errors) */
    while (c->pend && (int16_t)(c->pend->seq - seq) < 0) {
        pend_t *p = c->pend; c->pend = p->next;
        if (!c->pend) c->pendtail = &c->pend;
        free(p->local); free(p);
    }
    if (c->pend && c->pend->seq == seq) {
        pend_t *p = c->pend; c->pend = p->next;
        if (!c->pend) c->pendtail = &c->pend;
        return p;
    }
    return NULL;
}

/* ------------------------------------------------------------------ requests */
static void put_noop(conn_t *c)
{
    uint8_t r[4] = {127, 0, 0, 0};
    w16(c, r + 2, 1);
    bput(&c->sout, r, 4);
}
static void put_placeholder(conn_t *c)   /* a request with a 32-byte reply: GetInputFocus */
{
    uint8_t r[4] = {43, 0, 0, 0};
    w16(c, r + 2, 1);
    bput(&c->sout, r, 4);
}
static uint8_t *reply_hdr(conn_t *c, size_t extra4, size_t *n)
{
    *n = 32 + extra4 * 4;
    uint8_t *r = calloc(1, *n);
    r[0] = 1;
    w32(c, r + 4, extra4);
    return r;
}

/* rewrite a window/GC value list in place: pixel-valued entries */
static void map_values(conn_t *c, uint8_t *vals, uint32_t mask, const int *pixelbits, int npb, int cmapbit)
{
    int k = 0;
    for (int bit = 0; bit < 32; bit++) {
        if (!(mask & (1u << bit))) continue;
        uint8_t *v = vals + 4 * k++;
        for (int i = 0; i < npb; i++)
            if (bit == pixelbits[i]) w32(c, v, spix(c, r32(c, v)));
        if (bit == cmapbit) {
            uint32_t id = r32(c, v);
            if (id && cmap_find(c, id)) w32(c, v, c->defcmap);
        }
    }
}

static void gc_values(conn_t *c, uint32_t gcid, uint8_t *req, size_t len, size_t off_mask, buf_t *out, int create)
{
    /* CreateGC/ChangeGC: track function and pixels; emit the request with the server's
       foreground (always present when function or foreground changes) */
    gcst_t *g = gc_get(c, gcid);
    uint32_t mask = r32(c, req + off_mask);
    uint8_t *vals = req + off_mask + 4;
    int nv = __builtin_popcount(mask);
    uint32_t v[32]; int k = 0;
    for (int bit = 0; bit < 32; bit++) if (mask & (1u << bit)) v[bit] = r32(c, vals + 4 * k++);
    if (mask & 1) g->func = v[0];
    if (mask & 4) g->fg = v[2];
    if (mask & 8) g->bg = v[3];
    uint32_t nmask = mask;
    if (mask & 1) nmask |= 4 | 8;             /* (the pixels follow the function) */
    if (create) nmask |= 4 | 8;               /* the defaults (0, 1) are client pixels too */
    if ((mask & 1) && !g->mono) v[0] = server_func(v[0]);
    if (mask & 2) v[1] = 0xffffffffu;         /* plane mask */
    if (nmask & 4) v[2] = gc_fg(c, g);
    if (nmask & 8) v[3] = gc_pix(c, g, g->bg);
    int nn = __builtin_popcount(nmask);
    size_t nlen = off_mask + 4 + 4 * nn;
    uint8_t *o = malloc(nlen);
    memcpy(o, req, off_mask + 4);
    w32(c, o + off_mask, nmask);
    k = 0;
    for (int bit = 0; bit < 32; bit++) if (nmask & (1u << bit)) w32(c, o + off_mask + 4 + 4 * k++, v[bit]);
    w16(c, o + 2, nlen / 4);
    bput(out, o, nlen);
    free(o);
    (void)len; (void)nv;
}

static uint8_t bitrev8(uint8_t b)
{
    b = (b & 0xf0) >> 4 | (b & 0x0f) << 4;
    b = (b & 0xcc) >> 2 | (b & 0x33) << 2;
    return (b & 0xaa) >> 1 | (b & 0x55) << 1;
}
static void bitrev(uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = bitrev8(p[i]); }

static int drawable_depth8(conn_t *c, uint32_t d)
{
    int dp = idget(&c->pixdepth, d, 8);   /* windows and unknown drawables: depth 8 */
    return dp == 8;
}

static size_t padded(size_t bits, int pad) { return (bits + pad - 1) / pad * (pad / 8); }

/* Expand 8-bit image data through the default colormap straight into the upstream
   output buffer.  The first strip is the client's request; later strips are extra
   upstream requests mapped to the same client sequence number. */
static int expanded_image(conn_t *c, uint32_t drawable, uint32_t gc, const uint8_t *src, size_t crow,
                          int fmt, int left, uint32_t w, uint32_t h, int16_t dstx, int16_t dsty)
{
    palette(c);
    size_t srow = padded((size_t)w * c->sbpp, c->spad);
    size_t rows = ((size_t)c->smaxreq * 4 - 24) / srow;
    if (!rows) return 0;
    if (rows > h) rows = h;
    int bpp = c->sbpp / 8;
    size_t rowpix = (size_t)w * bpp, rowpad = srow - rowpix;
    for (uint32_t y0 = 0; y0 < h; y0 += rows) {
        uint32_t nr = h - y0 < rows ? h - y0 : (uint32_t)rows;
        size_t data = srow * nr, aligned = (data + 3) & ~(size_t)3;
        size_t n = 24 + aligned;
        if (n / 4 > 0xffff) return 0;
        if (y0) note_upstream_request(c);
        uint8_t *o = breserve(&c->sout, n);
        memset(o, 0, 24);
        o[0] = 72; o[1] = 2;   /* PutImage, ZPixmap */
        w16(c, o + 2, n / 4);
        w32(c, o + 4, drawable);
        w32(c, o + 8, gc);
        w16(c, o + 12, w);
        w16(c, o + 14, nr);
        w16(c, o + 16, dstx);
        w16(c, o + 18, (uint16_t)(dsty + (int)y0));
        o[20] = 0; o[21] = c->sdepth;
        for (uint32_t y = y0; y < y0 + nr; y++) {
            uint8_t *row = o + 24 + (size_t)(y - y0) * srow;
            if (fmt == 2) {   /* ZPixmap */
                const uint8_t *s = src + (size_t)y * crow;
                if (bpp == 4) {
                    for (uint32_t x = 0; x < w; x++) memcpy(row + 4 * x, c->palmem[s[x]], 4);
                } else {
                    uint8_t *d = row;
                    for (uint32_t x = 0; x < w; x++, d += bpp) memcpy(d, c->palmem[s[x]], bpp);
                }
            } else {   /* XYPixmap: 8 bitmaps, most significant plane first */
                uint32_t x = 0;
                for (; x + 8 <= w; x += 8) {
                    /* the eight planes as rows of an 8x8 bit matrix, then its transpose:
                       one byte for every pixel, its bits in the planes' order */
                    uint64_t m = 0;
                    uint32_t bx = x + left;
                    for (int pl = 0; pl < 8; pl++) {
                        const uint8_t *plane = src + ((size_t)pl * h + y) * crow + (bx >> 3);
                        int sh = bx & 7;
                        uint8_t bits = plane[0];
                        if (sh) bits = (bits << sh) | (plane[1] >> (8 - sh));
                        m |= (uint64_t)bits << (56 - 8 * pl);
                    }
                    uint64_t t = (m ^ (m >> 7)) & 0x00aa00aa00aa00aaULL; m ^= t ^ (t << 7);
                    t = (m ^ (m >> 14)) & 0x0000cccc0000ccccULL; m ^= t ^ (t << 14);
                    t = (m ^ (m >> 28)) & 0x00000000f0f0f0f0ULL; m ^= t ^ (t << 28);
                    uint8_t *d = row + (size_t)x * bpp;
                    for (int i = 0; i < 8; i++, d += bpp) {
                        uint8_t px = m >> (56 - 8 * i);
                        memcpy(d, c->palmem[px], bpp);
                    }
                }
                for (; x < w; x++) {
                    uint8_t px = 0;
                    uint32_t bx = x + left;
                    for (int pl = 0; pl < 8; pl++) {
                        const uint8_t *plane = src + ((size_t)pl * h + y) * crow;
                        px |= ((plane[bx >> 3] >> (7 - (bx & 7))) & 1) << (7 - pl);
                    }
                    memcpy(row + (size_t)x * bpp, c->palmem[px], bpp);
                }
            }
            if (rowpad) memset(row + rowpix, 0, rowpad);
        }
        if (aligned != data) memset(o + 24 + data, 0, aligned - data);
        c->sout.n += n;
    }
    return 1;
}

static void put_image(conn_t *c, uint8_t *req, size_t len)
{
    int fmt = req[1];
    uint32_t w = r16(c, req + 12), h = r16(c, req + 14);
    int left = req[20], depth = req[21];
    if (depth != 8 || (fmt != 2 && fmt != 1)) {
        /* XYBitmap, XYPixmap and 1-bit ZPixmap data follow the bitmap bit order */
        if (c->bits_lsb && (fmt == 0 || fmt == 1 || depth == 1) && len > 24) bitrev(req + 24, len - 24);
        bput(&c->sout, req, len);
        return;
    }
    if (!w || !h) { put_noop(c); return; }
    size_t crow = fmt == 2 ? padded((size_t)w * 8, 32) : padded((size_t)w + left, 32);
    if (24 + crow * h * (fmt == 2 ? 1 : 8) > len) {   /* short: the server will say so */
        bput(&c->sout, req, len);
        return;
    }
    if (!expanded_image(c, r32(c, req + 4), r32(c, req + 8), req + 24, crow, fmt, left, w, h,
                        (int16_t)r16(c, req + 16), (int16_t)r16(c, req + 18)))
        put_noop(c);
}

/* MIT-SHM shared pixmaps.  Cedar allocates its raster in guest SysV memory and
   later blits it with CopyArea/CopyPlane; emulate the raster in the server-depth
   surrogate pixmap while satisfying the small protocol locally.  Cedar uses real
   SysV shared memory on Linux by default and the runtime's file-backed arena on
   macOS (or when CEDAR_FILE_SHM=1). */
static uint32_t file32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }   /* the runtime writes host-endian words */

static uint8_t *cedar_file_shm_map(uint32_t shmid, size_t *sz, uint8_t **basep, size_t *lenp)
{
    const char *tmp = getenv("TMPDIR");
    char dir[600], p[700];
    snprintf(dir, sizeof dir, "%s/.cedar-shm.%u", tmp && *tmp ? tmp : "/tmp", (unsigned)getuid());
    snprintf(p, sizeof p, "%s/%d", dir, (int)shmid);   /* runtime/sol_syscall.c's shm_path */
    uint8_t meta[16];
    int fd = open(p, O_RDONLY);
    if (fd < 0) return MAP_FAILED;
    ssize_t n = read(fd, meta, sizeof meta);
    close(fd);
    if (n != (ssize_t)sizeof meta || file32(meta) != 0x47534d31u) return MAP_FAILED;
    uint32_t size = file32(meta + 4), base = file32(meta + 8), arena = file32(meta + 12);
    if (!size || !base || !arena) return MAP_FAILED;
    snprintf(p, sizeof p, "%s/arena.%u", dir, arena);
    fd = open(p, O_RDWR);
    if (fd < 0) return MAP_FAILED;
    long pg = sysconf(_SC_PAGESIZE);
    if (pg <= 0) pg = 4096;
    uint64_t lo = (uint64_t)base & ~((uint64_t)pg - 1);
    size_t edge = (size_t)(base - lo), len = size + edge;
    uint8_t *mem = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)lo);
    close(fd);
    if (mem == MAP_FAILED) return MAP_FAILED;
    *sz = size;
    *basep = mem;
    *lenp = len;
    return mem + edge;
}

static uint8_t *cedar_shm_map(uint32_t shmid, size_t *sz, uint8_t **basep, size_t *lenp, int *filemap)
{
    uint8_t *p = shmat((int)shmid, NULL, 0);
    if (p != (void *)-1) {
        struct shmid_ds ds;
        *sz = shmctl((int)shmid, IPC_STAT, &ds) == 0 ? ds.shm_segsz : 0;
        if (*sz) {
            *basep = p;
            *lenp = *sz;
            *filemap = 0;
            return p;
        }
        shmdt(p);
    }
    p = cedar_file_shm_map(shmid, sz, basep, lenp);
    *filemap = p != MAP_FAILED;
    return p;
}

static shmseg_t *shmseg_find_xid(conn_t *c, uint32_t xid)
{
    for (shmseg_t *s = c->shmsegs; s; s = s->next) if (s->xshmid == xid) return s;
    return NULL;
}
static shmseg_t *shmseg_get(conn_t *c, uint32_t xshmid, uint32_t shmid)
{
    shmseg_t *s;
    for (s = c->shmsegs; s; s = s->next) if (s->shmid == shmid && !s->detached) {
        if (!s->xshmid) s->xshmid = xshmid;
        s->refs++;
        return s;
    }
    s = calloc(1, sizeof *s);
    s->shmid = shmid;
    s->xshmid = xshmid;
    s->refs = 1;
    s->mem = cedar_shm_map(shmid, &s->size, &s->mapbase, &s->maplen, &s->filemap);
    s->mapped = s->mem != MAP_FAILED;
    if (!s->mapped) { free(s); return NULL; }
    if (s->size < 64 || s->size > 64 * 1024 * 1024) {
        if (s->filemap) munmap(s->mapbase, s->maplen);
        else shmdt(s->mem);
        free(s);
        return NULL;
    }
    s->next = c->shmsegs;
    c->shmsegs = s;
    return s;
}
static void shmseg_release(conn_t *c, shmseg_t *s)
{
    if (!s || --s->refs > 0) return;
    shmseg_t **pp = &c->shmsegs;
    while (*pp && *pp != s) pp = &(*pp)->next;
    if (*pp) *pp = s->next;
    if (s->filemap) munmap(s->mapbase, s->maplen);
    else shmdt(s->mem);
    free(s);
}
static shmpix_t *shmpix_find(conn_t *c, uint32_t id)
{
    for (shmpix_t *p = c->shmpix; p; p = p->next) if (p->id == id) return p;
    return NULL;
}
static void shmpix_free(conn_t *c, uint32_t id)
{
    shmpix_t **pp = &c->shmpix;
    while (*pp) {
        shmpix_t *p = *pp;
        if (p->id == id) {
            *pp = p->next;
            shmseg_release(c, p->seg);
            free(p);
            return;
        }
        pp = &p->next;
    }
}

static void shm_error(conn_t *c, uint8_t err, uint8_t minor, uint32_t value)
{
    uint8_t e[32] = {0};
    e[1] = err;
    w16(c, e + 2, c->seq);
    w32(c, e + 4, value);
    e[10] = c->shmop;
    e[11] = minor;
    bput(&c->cout, e, sizeof e);
    put_noop(c);
}

static int clip_shared_copy(shmpix_t *sp, int *sx, int *sy, int *dx, int *dy, int *w, int *h)
{
    if (*sx < 0) { *w += *sx; *dx -= *sx; *sx = 0; }
    if (*sy < 0) { *h += *sy; *dy -= *sy; *sy = 0; }
    if (*sx + *w > (int)sp->w) *w = (int)sp->w - *sx;
    if (*sy + *h > (int)sp->h) *h = (int)sp->h - *sy;
    if (*dx < 0) { int d = -*dx; *sx += d; *w -= d; *dx = 0; }
    if (*dy < 0) { int d = -*dy; *sy += d; *h -= d; *dy = 0; }
    return *w > 0 && *h > 0;
}

static void copy_shm_area(conn_t *c, shmpix_t *sp, uint8_t *req)
{
    int sx = (int16_t)r16(c, req + 16), sy = (int16_t)r16(c, req + 18);
    int dx = (int16_t)r16(c, req + 20), dy = (int16_t)r16(c, req + 22);
    int w = r16(c, req + 24), h = r16(c, req + 26);
    if (!clip_shared_copy(sp, &sx, &sy, &dx, &dy, &w, &h)) { put_noop(c); return; }
    const uint8_t *src = sp->seg->mem + sp->offset + (size_t)sy * sp->rowbytes + sx;
    if (!expanded_image(c, r32(c, req + 8), r32(c, req + 12), src, sp->rowbytes, 2, 0, w, h, dx, dy))
        put_noop(c);
}

static void copy_shm_plane(conn_t *c, shmpix_t *sp, uint8_t *req)
{
    int sx = (int16_t)r16(c, req + 16), sy = (int16_t)r16(c, req + 18);
    int dx = (int16_t)r16(c, req + 20), dy = (int16_t)r16(c, req + 22);
    int w = r16(c, req + 24), h = r16(c, req + 26);
    if (!clip_shared_copy(sp, &sx, &sy, &dx, &dy, &w, &h)) { put_noop(c); return; }
    gcst_t *g = NULL;
    uint32_t gcid = r32(c, req + 12);
    for (gcst_t *x = c->gcs; x; x = x->next) if (x->id == gcid) { g = x; break; }
    uint8_t fg = g ? g->fg : 1, bg = g ? g->bg : 0;
    int plane1 = r32(c, req + 28) == 1;
    uint8_t *tmp = malloc((size_t)w * h);
    if (!tmp) { put_noop(c); return; }
    for (int y = 0; y < h; y++) {
        const uint8_t *row = sp->seg->mem + sp->offset + (size_t)(sy + y) * sp->rowbytes;
        uint8_t *out = tmp + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            int bx = sx + x;
            out[x] = plane1 && ((row[bx >> 3] >> (7 - (bx & 7))) & 1) ? fg : bg;
        }
    }
    if (!expanded_image(c, r32(c, req + 8), gcid, tmp, w, 2, 0, w, h, dx, dy))
        put_noop(c);
    free(tmp);
}

/* handle a MIT-SHM request; nonzero means it was consumed locally */
static int shm_request(conn_t *c, uint8_t *req, size_t len)
{
    if (!c->shmop || req[0] != c->shmop) return 0;
    uint8_t minor = req[1];
    if (minor == 0) {   /* QueryVersion */
        pend_t *p = pend_add(c, RP_LOCAL);
        p->local = reply_hdr(c, 0, &p->nlocal);
        p->local[1] = 1;   /* shared pixmaps */
        w16(c, p->local + 8, 1);
        w16(c, p->local + 10, 2);
        put_placeholder(c);
        return 1;
    }
    if (minor == 1 && len >= 16) {   /* Attach */
        uint32_t xid = r32(c, req + 4), shmid = r32(c, req + 8);
        if (!shmseg_get(c, xid, shmid)) shm_error(c, c->shmerr, minor, shmid);
        else put_noop(c);
        return 1;
    }
    if (minor == 2 && len >= 8) {   /* Detach */
        uint32_t xid = r32(c, req + 4);
        shmseg_t *s = shmseg_find_xid(c, xid);
        if (!s) shm_error(c, c->shmerr, minor, xid);
        else {
            s->detached = 1;
            shmseg_release(c, s);
            put_noop(c);
        }
        return 1;
    }
    if (minor == 5 && len >= 28) {   /* CreatePixmap */
        uint32_t pid = r32(c, req + 4), xshmid = r32(c, req + 20), off = r32(c, req + 24);
        uint32_t w = r16(c, req + 12), h = r16(c, req + 14);
        int depth = req[16];
        shmseg_t *s = shmseg_find_xid(c, xshmid);
        size_t rowbytes = depth == 8 ? padded((size_t)w * 8, 32) : padded((size_t)w, 32);
        if (!s || s->detached || (depth != 8 && depth != 1) || !w || !h ||
            (uint64_t)off + (uint64_t)rowbytes * h > s->size) {
            shm_error(c, 12 /* BadImplementation */, minor, xshmid);
            return 1;
        }
        shmpix_free(c, pid);
        shmpix_t *p = calloc(1, sizeof *p);
        p->id = pid;
        p->seg = s;
        p->w = w; p->h = h; p->offset = off; p->depth = depth;
        p->rowbytes = rowbytes;
        s->refs++;
        p->next = c->shmpix;
        c->shmpix = p;
        idput(&c->pixdepth, pid, depth);

        /* the first upstream request already accounts for the client's sequence;
           make it the server-depth surrogate pixmap, then add the no-op that
           represents the consumed SHMCreatePixmap itself */
        uint8_t cp[16];
        memset(cp, 0, sizeof cp);
        cp[0] = 53;   /* CreatePixmap */
        cp[1] = c->sdepth;
        w16(c, cp + 2, 4);
        w32(c, cp + 4, pid);
        w32(c, cp + 8, r32(c, req + 8));
        w16(c, cp + 12, w);
        w16(c, cp + 14, h);
        bput(&c->sout, cp, sizeof cp);
        note_upstream_request(c);
        put_noop(c);
        return 1;
    }
    /* PutImage/GetImage are not implemented by Cedar's XlShmPixmaps. */
    shm_error(c, 12 /* BadImplementation */, minor, 0);
    return 1;
}

static double trace_t0;
static double trace_now(void)
{
    struct timeval tv; gettimeofday(&tv, NULL);
    double t = tv.tv_sec + tv.tv_usec / 1e6;
    if (!trace_t0) trace_t0 = t;
    return t - trace_t0;
}
static void handle_request(conn_t *c, uint8_t *q, size_t len)
{
    uint8_t op = q[0];
    c->seq++;
    note_upstream_request(c);
    if (op >= 78 && op <= 97) c->pal_ok = 0;   /* colormap operations can change the default map */
    if (trace_req) {
        /* drawing requests carry the GC at +8 (+12 for CopyArea/CopyPlane) */
        uint32_t gcid = (op >= 64 && op <= 77) ? r32(c, q + 8) : (op == 62 || op == 63) ? r32(c, q + 12) : 0;
        gcst_t *g = NULL;
        for (gcst_t *x = c->gcs; gcid && x; x = x->next) if (x->id == gcid) g = x;
        fprintf(stderr, "x8proxy: %9.3f req %u seq %u len %zu sub %u", trace_now(), op, (unsigned)(c->seq & 0xffff), len, q[1]);
        if (len >= 8 && ((op >= 2 && op <= 15) || op == 18 || op == 19 || op == 20 || op == 25 || op == 42))
            fprintf(stderr, " win %#x", r32(c, q + 4));
        if (len >= 12 && (op == 18 || op == 19 || op == 20)) fprintf(stderr, " atom %u", r32(c, q + 8));
        if (op == 2 && len >= 12) {
            uint32_t events = 0;
            fprintf(stderr, " mask %#x", r32(c, q + 8));
            if (change_event_mask(c, q, len, &events)) fprintf(stderr, " events %#x", events);
        }
        if (op == 62 || op == 63) fprintf(stderr, " src %#x (depth %d) dst %#x", r32(c, q + 4), idget(&c->pixdepth, r32(c, q + 4), 8), r32(c, q + 8));
        if (g) fprintf(stderr, " gc %#x func %u fg %u bg %u", gcid, g->func, g->fg, g->bg);
        fputc('\n', stderr);
    }

    /* Track root children for the quartz-wm compatibility raise.  Cedar replaces
       directory windows rather than redrawing them: it maps the replacement and unmaps
       its predecessor a few milliseconds later. */
    uint32_t refocus = 0;
    if (op == 1 && len >= 12) {   /* CreateWindow */
        uint32_t win = r32(c, q + 4), parent = r32(c, q + 8);
        winstate_free(c, win);
        winstate_t *w = winstate_get(c, win, 1);
        if (len >= 20) {
            w->width = r16(c, q + 16);
            w->height = r16(c, q + 18);
        }
        if (len >= 36) {
            uint32_t mask = r32(c, q + 28);
            if (mask & (1u << 11)) {   /* CWEventMask */
                uint32_t n = __builtin_popcount(mask & ((1u << 11) - 1));
                if (32 + n * 4 + 4 <= len && (r32(c, q + 32 + n * 4) & (1u << 15)))
                    w->expose_selected = 1;   /* ExposureMask */
            }
        }
        if (parent == c->rootwin) idput(&c->toplevel, win, 1);
        else { iddel(&c->toplevel, win); iddel(&c->mapped, win); }
    } else if (op == 4 && len >= 8) {   /* DestroyWindow */
        uint32_t win = r32(c, q + 4);
        winstate_t *w = winstate_get(c, win, 0);
        if (quartz_wm && w && w->focus_hints_sent && c->focus_win == win &&
            w->return_focus && idget(&c->mapped, w->return_focus, 0))
            refocus = w->return_focus;
        winstate_free(c, win);
        iddel(&c->toplevel, win);
        iddel(&c->mapped, win);
        if (c->last_map_win == win) c->last_map_win = 0;
        if (c->raise_win == win) c->raise_win = 0;
    } else if (op == 7 && len >= 12) {   /* ReparentWindow */
        uint32_t win = r32(c, q + 4), parent = r32(c, q + 8);
        if (parent == c->rootwin) idput(&c->toplevel, win, 1);
        else { iddel(&c->toplevel, win); iddel(&c->mapped, win); }
    } else if (op == 8 && len >= 8) {   /* MapWindow */
        uint32_t win = r32(c, q + 4);
        if (idget(&c->toplevel, win, 0)) {
            idput(&c->mapped, win, 1);
            c->last_map_win = win;
            c->last_map_ms = now_ms();
        }
    } else if (op == 10 && len >= 8) {   /* UnmapWindow */
        uint32_t win = r32(c, q + 4);
        uint64_t now = now_ms();
        winstate_t *w = winstate_get(c, win, 0);
        if (quartz_wm && w && w->focus_hints_sent && c->focus_win == win &&
            w->return_focus && idget(&c->mapped, w->return_focus, 0))
            refocus = w->return_focus;
        if (idget(&c->toplevel, win, 0)) idput(&c->mapped, win, 0);
        if (quartz_wm && idget(&c->toplevel, win, 0) &&
            c->last_map_win && c->last_map_win != win &&
            now - c->last_map_ms <= 100 &&
            idget(&c->mapped, c->last_map_win, 0)) {
            c->raise_win = c->last_map_win;
            c->raise_due_ms = now + 20;
        }
        if (c->last_map_win == win) c->last_map_win = 0;
    }

    if (shm_request(c, q, len)) return;
    if ((op == 62 && len >= 28) || (op == 63 && len >= 32)) {
        shmpix_t *sp = shmpix_find(c, r32(c, q + 4));
        if (sp) {
            if (op == 62 && sp->depth == 8) copy_shm_area(c, sp, q);
            else if (op == 63 && sp->depth == 1) copy_shm_plane(c, sp, q);
            else put_noop(c);
            return;
        }
    }

    switch (op) {
    case 18: {   /* ChangeProperty */
        if (len >= 24) {
            uint32_t win = r32(c, q + 4), prop = r32(c, q + 8);
            uint32_t n32 = r32(c, q + 20);
            const uint8_t *data = q + 24;
            if (prop == XA_WM_HINTS && q[16] == 32 && n32 >= 2 && len >= 24 + n32 * 4) {
                winstate_t *w = winstate_get(c, win, 1);
                free(w->hints);
                w->nhints = n32 * 4;
                w->hints = malloc(w->nhints);
                memcpy(w->hints, data, w->nhints);
                w->focus_hints_sent = 0;
            } else if (prop == XA_WM_NORMAL_HINTS && q[16] == 32 && n32 >= 9 && len >= 24 + n32 * 4) {
                winstate_t *w = winstate_get(c, win, 1);
                uint32_t fl = r32(c, data);
                uint32_t minw = r32(c, data + 20), minh = r32(c, data + 24);
                uint32_t maxw = r32(c, data + 28), maxh = r32(c, data + 32);
                w->fixed = (fl & 0x30) == 0x30 && minw && minw == maxw && minh == maxh;
            } else if (prop == a_wm_transient_for) {
                winstate_get(c, win, 1)->transient = 1;
            }
            if (prop == XA_WM_HINTS || prop == XA_WM_NORMAL_HINTS || prop == a_wm_transient_for) {
                bput(&c->sout, q, len);
                quartz_focus_transient(c, win);
                return;
            }
        }
        break;
    }
    case 1: {   /* CreateWindow */
        if (q[1] == 8) q[1] = 0;
        static const int pb[] = {1, 3, 8};   /* background, border, backing pixel */
        map_values(c, q + 32, r32(c, q + 28), pb, 3, 13);
        bput(&c->sout, q, len);
        return;
    }
    case 2: {   /* ChangeWindowAttributes */
        static const int pb[] = {1, 3, 8};
        uint32_t win = len >= 8 ? r32(c, q + 4) : 0;
        uint32_t mask = len >= 12 ? r32(c, q + 8) : 0;
        uint32_t events = 0;
        change_event_mask(c, q, len, &events);
        winstate_t *w = winstate_get(c, win, 0);
        if (w && (events & (1u << 15))) w->expose_selected = 1;   /* ExposureMask */
        int expose = quartz_wm && w && w->focus_hints_sent && w->expose_selected &&
                     !w->expose_sent && idget(&c->mapped, win, 0);
        map_values(c, q + 12, mask, pb, 3, 13);
        bput(&c->sout, q, len);
        if (expose && !c->expose_win) {
            /* Let the short burst of post-map initialisation requests finish first. */
            c->expose_win = win;
            c->expose_due_ms = now_ms() + 30;
            if (trace_req) fprintf(stderr, "x8proxy: scheduled expose replay for dialog %#x\n", win);
        }
        return;
    }
    case 4: pend_add(c, RP_WINATTR); break;
    case 14: pend_add(c, RP_GEOMETRY); break;
    case 53:    /* CreatePixmap */
        idput(&c->pixdepth, r32(c, q + 4), q[1]);
        if (q[1] == 8) q[1] = c->sdepth;
        break;
    case 54: {  /* FreePixmap */
        uint32_t pid = r32(c, q + 4);
        iddel(&c->pixdepth, pid);
        shmpix_free(c, pid);
        break;
    }
    case 55: {  /* CreateGC */
        uint32_t id = r32(c, q + 4);
        gc_del(c, id);
        /* a GC for a bitmap (cursor shapes, stipples, clip masks) draws bits: its pixels
           and function are not translated (Cedar draws its cursors this way) */
        gc_get(c, id)->mono = idget(&c->pixdepth, r32(c, q + 8), 8) == 1;
        gc_values(c, id, q, len, 12, &c->sout, 1);
        return;
    }
    case 56:    /* ChangeGC */
        gc_values(c, r32(c, q + 4), q, len, 8, &c->sout, 0);
        return;
    case 57: {  /* CopyGC */
        gcst_t *s = gc_get(c, r32(c, q + 4)), *d = gc_get(c, r32(c, q + 8));
        uint32_t m = r32(c, q + 12);
        if (m & 1) d->func = s->func;
        if (m & 4) d->fg = s->fg;
        if (m & 8) d->bg = s->bg;
        break;
    }
    case 60: gc_del(c, r32(c, q + 4)); break;   /* FreeGC */
    case 72: put_image(c, q, len); return;
    case 73: {  /* GetImage */
        uint32_t d = r32(c, q + 4);
        if (drawable_depth8(c, d)) {
            pend_t *p = pend_add(c, RP_GETIMAGE);
            p->fmt = q[1]; p->w = r16(c, q + 12); p->h = r16(c, q + 14);
            p->pixel = r32(c, q + 16);   /* client plane mask */
            q[1] = 2;
            w32(c, q + 16, 0xffffffffu);
        } else if (c->bits_lsb && (q[1] == 1 || idget(&c->pixdepth, d, 8) == 1)) {
            pend_add(c, RP_BITREV);   /* bitmap data comes back in the server's bit order */
        }
        break;
    }
    case 78: {  /* CreateColormap */
        uint32_t id = r32(c, q + 4);
        cmap_free(c, id);
        cmap_new(c, id, q[1] == 1);
        put_noop(c);
        return;
    }
    case 79: cmap_free(c, r32(c, q + 4)); put_noop(c); return;   /* FreeColormap */
    case 80: {  /* CopyColormapAndFree */
        cmap_t *src = cmap_or_default(c, r32(c, q + 8));
        cmap_t *n = cmap_new(c, r32(c, q + 4), 0);
        memcpy(n->c, src->c, sizeof n->c);
        put_noop(c);
        return;
    }
    case 81: case 82: put_noop(c); return;   /* Install/UninstallColormap */
    case 84: {  /* AllocColor */
        cmap_t *m = cmap_or_default(c, r32(c, q + 4));
        uint16_t r = r16(c, q + 8), g = r16(c, q + 10), b = r16(c, q + 12);
        int px = alloc_ro(m, r, g, b);
        pend_t *p = pend_add(c, RP_LOCAL);
        p->local = reply_hdr(c, 0, &p->nlocal);
        w16(c, p->local + 8, m->c[px].r); w16(c, p->local + 10, m->c[px].g); w16(c, p->local + 12, m->c[px].b);
        w32(c, p->local + 16, px);
        put_placeholder(c);
        return;
    }
    case 85: {  /* AllocNamedColor -> LookupColor on the server's default colormap */
        pend_t *p = pend_add(c, RP_ALLOCNAMED);
        p->cmap = r32(c, q + 4);
        q[0] = 92;
        w32(c, q + 4, c->defcmap);
        break;
    }
    case 86: {  /* AllocColorCells */
        cmap_t *m = cmap_or_default(c, r32(c, q + 4));
        int ncol = r16(c, q + 8), nplanes = r16(c, q + 10);
        pend_t *p = pend_add(c, RP_LOCAL);
        if (nplanes > 0) {
            /* contiguous planes are not modelled: grant none (BadAlloc via an empty reply) */
            uint8_t e[32] = {0, 11 /* BadAlloc */};
            w16(c, e + 2, c->seq);
            e[10] = 86;
            p->local = malloc(32); memcpy(p->local, e, 32); p->nlocal = 32;
            put_placeholder(c);
            return;
        }
        int got[256], n = 0;
        for (int i = 255; i >= 0 && n < ncol; i--)
            if (!m->c[i].used) got[n++] = i;
        if (n < ncol) {
            uint8_t e[32] = {0, 11};
            w16(c, e + 2, c->seq);
            e[10] = 86;
            p->local = malloc(32); memcpy(p->local, e, 32); p->nlocal = 32;
        } else {
            for (int i = 0; i < n; i++) { cell_t *e = &m->c[got[i]]; e->used = 1; e->writable = 1; e->refs = 1; }
            p->local = reply_hdr(c, n, &p->nlocal);
            w16(c, p->local + 8, n); w16(c, p->local + 10, 0);
            for (int i = 0; i < n; i++) w32(c, p->local + 32 + 4 * i, got[i]);
        }
        put_placeholder(c);
        return;
    }
    case 87: {  /* AllocColorPlanes: not modelled */
        pend_t *p = pend_add(c, RP_LOCAL);
        uint8_t e[32] = {0, 11};
        w16(c, e + 2, c->seq);
        e[10] = 87;
        p->local = malloc(32); memcpy(p->local, e, 32); p->nlocal = 32;
        put_placeholder(c);
        return;
    }
    case 88: {  /* FreeColors */
        cmap_t *m = cmap_or_default(c, r32(c, q + 4));
        for (size_t o = 12; o + 4 <= len; o += 4) {
            uint32_t px = r32(c, q + o) & 255;
            if (px > 1 && m->c[px].refs && --m->c[px].refs == 0) m->c[px].used = 0;
        }
        put_noop(c);
        return;
    }
    case 89: {  /* StoreColors */
        cmap_t *m = cmap_or_default(c, r32(c, q + 4));
        for (size_t o = 8; o + 12 <= len; o += 12) {
            uint32_t px = r32(c, q + o) & 255;
            int fl = q[o + 10];
            if (fl & 1) m->c[px].r = r16(c, q + o + 4);
            if (fl & 2) m->c[px].g = r16(c, q + o + 6);
            if (fl & 4) m->c[px].b = r16(c, q + o + 8);
            m->c[px].used = 1;
        }
        put_noop(c);
        return;
    }
    case 90: {  /* StoreNamedColor -> LookupColor */
        pend_t *p = pend_add(c, RP_STORENAMED);
        p->cmap = r32(c, q + 4); p->pixel = r32(c, q + 8); p->flags = q[1];
        /* LookupColor: cmap, name length, pad, name */
        uint16_t nl = r16(c, q + 12);
        uint8_t *o = calloc(1, 12 + ((nl + 3) & ~3u));
        o[0] = 92;
        w16(c, o + 2, (12 + ((nl + 3) & ~3u)) / 4);
        w32(c, o + 4, c->defcmap);
        w16(c, o + 8, nl);
        memcpy(o + 12, q + 16, nl);
        bput(&c->sout, o, 12 + ((nl + 3) & ~3u));
        free(o);
        return;
    }
    case 91: {  /* QueryColors */
        cmap_t *m = cmap_or_default(c, r32(c, q + 4));
        int n = (len - 8) / 4;
        pend_t *p = pend_add(c, RP_LOCAL);
        p->local = reply_hdr(c, n * 2, &p->nlocal);
        w16(c, p->local + 8, n);
        for (int i = 0; i < n; i++) {
            cell_t *e = &m->c[r32(c, q + 8 + 4 * i) & 255];
            uint8_t *d = p->local + 32 + 8 * i;
            w16(c, d, e->r); w16(c, d + 2, e->g); w16(c, d + 4, e->b);
        }
        put_placeholder(c);
        return;
    }
    case 92:    /* LookupColor */
        if (cmap_find(c, r32(c, q + 4))) w32(c, q + 4, c->defcmap);
        break;
    case 98: {  /* QueryExtension */
        uint16_t nl = r16(c, q + 4);
        pend_t *p = pend_add(c, RP_QUERYEXT);
        if (nl == 7 && !memcmp(q + 8, "MIT-SHM", 7)) {
            if (shm_optin) p->flags = 2;   /* expose it, but use our opcode */
            else p->flags = 1;
        }
        else if ((nl == 12 && !memcmp(q + 8, "BIG-REQUESTS", 12)) ||
                 (nl == 6 && !memcmp(q + 8, "RENDER", 6)) || (nl == 9 && !memcmp(q + 8, "Composite", 9)) ||
                 (nl == 3 && !memcmp(q + 8, "GLX", 3)))
            p->flags = 1;
        break;
    }
    }
    bput(&c->sout, q, len);
    if (refocus) quartz_set_input_focus(c, refocus);
}

/* ------------------------------------------------------------------ server packets */
static void fix_getimage(conn_t *c, pend_t *p, uint8_t *r, size_t len, buf_t *out)
{
    uint32_t w = p->w, h = p->h;
    uint32_t sline = ((w * c->sbpp + 31) / 32) * 4;
    uint32_t cline = (w + 3) & ~3u;
    size_t n8 = (size_t)cline * h;
    if (p->fmt == 1) {   /* XYPixmap requested: return the planes the mask selects */
        uint32_t bl = ((w + 31) / 32) * 4;
        int planes = __builtin_popcount(p->pixel & 255);
        size_t nn = 32 + (size_t)bl * h * planes;
        uint8_t *o = calloc(1, nn);
        memcpy(o, r, 32);
        o[1] = 8;
        w32(c, o + 4, (nn - 32) / 4);
        int k = 0;
        for (int pl = 7; pl >= 0; pl--) {
            if (!(p->pixel & (1u << pl))) continue;
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++) {
                    const uint8_t *s = r + 32 + (size_t)y * sline + x * (c->sbpp / 8);
                    uint32_t sp = c->sbpp == 32 ? (c->img_msb ? (uint32_t)s[0] << 24 | s[1] << 16 | s[2] << 8 | s[3]
                                                              : (uint32_t)s[3] << 24 | s[2] << 16 | s[1] << 8 | s[0])
                                                : (c->img_msb ? s[0] << 8 | s[1] : s[1] << 8 | s[0]);
                    if ((cell_for(c, sp) >> pl) & 1) o[32 + (size_t)k * bl * h + y * bl + (x >> 3)] |= 0x80 >> (x & 7);
                }
            k++;
        }
        bput(out, o, nn);
        free(o);
        return;
    }
    uint8_t *o = calloc(1, 32 + n8);
    memcpy(o, r, 32);
    o[1] = 8;
    w32(c, o + 4, n8 / 4);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *s = r + 32 + (size_t)y * sline + x * (c->sbpp / 8);
            if (32 + (size_t)y * sline + (x + 1) * (c->sbpp / 8) > len) break;
            uint32_t sp = c->sbpp == 32 ? (c->img_msb ? (uint32_t)s[0] << 24 | s[1] << 16 | s[2] << 8 | s[3]
                                                      : (uint32_t)s[3] << 24 | s[2] << 16 | s[1] << 8 | s[0])
                                        : (c->img_msb ? s[0] << 8 | s[1] : s[1] << 8 | s[0]);
            o[32 + (size_t)y * cline + x] = cell_for(c, sp) & p->pixel;
        }
    bput(out, o, 32 + n8);
    free(o);
}

static void handle_server_packet(conn_t *c, uint8_t *r, size_t len)
{
    uint16_t useq = r16(c, r + 2);
    uint16_t seq = c->seqmap ? c->seqmap[useq] : useq;
    w16(c, r + 2, seq);
    if (trace_req) {
        if (r[0] == 0) fprintf(stderr, "x8proxy: %9.3f error %u seq %u major %u value %#x\n", trace_now(), r[1], seq, r[10], r32(c, r + 4));
        else if (r[0] == 1) fprintf(stderr, "x8proxy: %9.3f reply seq %u len %zu\n", trace_now(), seq, len);
        else if ((r[0] & 0x7f) == 4 || (r[0] & 0x7f) == 5)
            fprintf(stderr, "x8proxy: %9.3f event %u%s seq %u time %#x root %#x evwin %#x child %#x\n", trace_now(), r[0] & 0x7f,
                     (r[0] & 0x80) ? " (sent)" : "", seq, r32(c, r + 4), r32(c, r + 8), r32(c, r + 12), r32(c, r + 16));
        else fprintf(stderr, "x8proxy: %9.3f event %u%s seq %u win %#x %#x\n", trace_now(), r[0] & 0x7f,
                     (r[0] & 0x80) ? " (sent)" : "", seq, r32(c, r + 4), r32(c, r + 8));
    }
    if (r[0] == 0) {   /* error */
        pend_t *p = pend_take(c, seq);
        if (p && p->kind == RP_LOCAL) { bput(&c->cout, p->local, p->nlocal); free(p->local); free(p); return; }
        if (p && (p->kind == RP_ALLOCNAMED)) r[10] = 85;
        if (p && (p->kind == RP_STORENAMED)) r[10] = 90;
        if (p) { free(p->local); free(p); }
        bput(&c->cout, r, len);
        return;
    }
    if (r[0] != 1) {   /* event */
        if ((r[0] & 0x7f) == 9 && len >= 8) quartz_note_focus(c, r32(c, r + 4));   /* FocusIn */
        if ((r[0] & 0x7f) == 22 && len >= 32) {   /* ConfigureNotify */
            winstate_t *w = winstate_get(c, r32(c, r + 8), 0);
            if (!w || !w->focus_hints_sent) w = winstate_get(c, r32(c, r + 4), 0);
            if (w && w->focus_hints_sent && !w->expose_sent) {
                /* quartz-wm reparenting generates multiple rounds of ConfigureNotify
                   before the dialog's initialisation completes.  Queue them for
                   ordered delivery after the burst, so window tree initialisation
                   happens correctly but without interleaving Expose events that
                   deadlock PCR's cross-process expose synchronisation. */
                if (w->nqueue < 8) {
                    memcpy(w->queue[w->nqueue], r, 32);
                    w->nqueue++;
                }
                memcpy(w->configure, r, 32);
                w->have_configure = 1;
                if (trace_req) fprintf(stderr, "x8proxy: queued configure %d for dialog %#x\n", w->nqueue, w->id);
                return;
            }
        }
        if ((r[0] & 0x7f) == 12 && len >= 32) {   /* Expose */
            winstate_t *w = winstate_get(c, r32(c, r + 4), 0);
            if (w && w->focus_hints_sent && !w->expose_sent) {
                /* Suppress early Expose events; one clean expose is replayed
                   after the queued ConfigureNotify events are delivered. */
                if (trace_req) fprintf(stderr, "x8proxy: suppressed early expose for dialog %#x\n", w->id);
                return;
            }
        }
        bput(&c->cout, r, len);
        return;
    }
    pend_t *p = pend_take(c, seq);
    if (!p) { bput(&c->cout, r, len); return; }
    switch (p->kind) {
    case RP_LOCAL:
        w16(c, p->local + 2, seq);
        bput(&c->cout, p->local, p->nlocal);
        break;
    case RP_GEOMETRY:
        if (r[1] != 1) r[1] = 8;
        bput(&c->cout, r, len);
        break;
    case RP_WINATTR:
        bput(&c->cout, r, len);
        break;
    case RP_GETIMAGE:
        fix_getimage(c, p, r, len, &c->cout);
        break;
    case RP_BITREV:
        if (len > 32) bitrev(r + 32, len - 32);
        bput(&c->cout, r, len);
        break;
    case RP_QUERYEXT:
        if (p->flags == 1) { r[8] = 0; r[9] = 0; r[10] = 0; r[11] = 0; }
        else if (p->flags == 2 && r[8]) {
            if (!c->shmop) {
                c->shmop = r[9];
                c->shmerr = r[11];
            } else r[9] = c->shmop;
        }
        bput(&c->cout, r, len);
        break;
    case RP_ALLOCNAMED: {   /* LookupColor reply: exact rgb at 8, visual rgb at 14 */
        cmap_t *m = cmap_or_default(c, p->cmap);
        uint16_t er = r16(c, r + 8), eg = r16(c, r + 10), eb = r16(c, r + 12);
        int px = alloc_ro(m, er, eg, eb);
        uint8_t o[32] = {1};
        w16(c, o + 2, seq);
        w32(c, o + 8, px);
        w16(c, o + 12, er); w16(c, o + 14, eg); w16(c, o + 16, eb);
        w16(c, o + 18, m->c[px].r); w16(c, o + 20, m->c[px].g); w16(c, o + 22, m->c[px].b);
        bput(&c->cout, o, 32);
        break;
    }
    case RP_STORENAMED: {   /* no reply for the client */
        cmap_t *m = cmap_or_default(c, p->cmap);
        cell_t *e = &m->c[p->pixel & 255];
        if (p->flags & 1) e->r = r16(c, r + 8);
        if (p->flags & 2) e->g = r16(c, r + 10);
        if (p->flags & 4) e->b = r16(c, r + 12);
        e->used = 1;
        break;
    }
    default:
        bput(&c->cout, r, len);
    }
    free(p->local); free(p);
}

/* ------------------------------------------------------------------ setup */
static void rewrite_setup(conn_t *c, uint8_t *s, size_t len)
{
    if (s[0] != 1) { bput(&c->cout, s, len); return; }
    uint16_t vlen = r16(c, s + 24);
    uint16_t maxreq = r16(c, s + 26);
    c->smaxreq = maxreq;
    int nscreens = s[28], nformats = s[29];
    c->img_msb = s[30] == 1;
    /* Bitmaps: Cedar builds its 1-bit images (cursors, icons, stipples) in Sun's
       bit order, most significant bit first, whatever the server says.  Present
       MSBFirst and reverse the bits of 1-bit image data for an LSBFirst server. */
    c->bits_lsb = s[31] == 0;
    s[31] = 1;
    /* ...and the image byte order MSBFirst too: Cedar's X library swaps the
       16-bit words of some bitmaps (the text caret) to the byte order it is shown, and
       with MSBFirst bit and byte order 1-bit data is one plain stream of bytes, which
       per-byte bit reversal turns into the LSBFirst/LSBFirst stream the server wants.
       (8-bit pixel data, all the client sees otherwise, has no byte order.)  A server
       with mixed orders keeps its byte order. */
    if (c->bits_lsb == !c->img_msb) s[30] = 1;
    size_t off = 40 + ((vlen + 3) & ~3u);
    uint8_t *fmts = s + off;
    off += 8 * nformats;
    uint8_t *scr = s + off;
    c->rootwin = r32(c, scr);
    c->defcmap = r32(c, scr + 4);
    c->rootvis = r32(c, scr + 32);
    c->sdepth = scr[38];
    int ndepths = scr[39];
    c->sbpp = 32; c->spad = 32;
    for (int i = 0; i < nformats; i++) if (fmts[8 * i] == c->sdepth) { c->sbpp = fmts[8 * i + 1]; c->spad = fmts[8 * i + 2]; }
    uint8_t *d = scr + 40;
    for (int i = 0; i < ndepths; i++) {
        int nv = r16(c, d + 2);
        for (int v = 0; v < nv; v++) {
            uint8_t *vis = d + 8 + 24 * v;
            if (r32(c, vis) == c->rootvis) {
                c->rmask = r32(c, vis + 8); c->gmask = r32(c, vis + 12); c->bmask = r32(c, vis + 16);
                if (vis[4] != 4 && vis[4] != 5) die("the display's root visual is not TrueColor/DirectColor (class %d)", vis[4]);
            }
        }
        d += 8 + 24 * nv;
    }
    if (!c->rmask) die("root visual not found in the setup");
    /* build the new setup: same header and vendor, formats 1 and 8, one screen */
    buf_t o = {0};
    bput(&o, s, 40 + ((vlen + 3) & ~3u));
    uint8_t f[16] = {0};
    int nf = 0;
    for (int i = 0; i < nformats; i++) if (fmts[8 * i] == 1) { memcpy(f, fmts + 8 * i, 8); nf = 1; }
    f[8 * nf] = 8; f[8 * nf + 1] = 8; f[8 * nf + 2] = 32; nf++;
    bput(&o, f, 8 * nf);
    o.p[29] = nf;
    o.p[28] = 1;
    uint32_t mr = c->sbpp / 8 ? 0xfff0 / (c->sbpp / 8) : 0x3ffc;
    if (mr > maxreq) mr = maxreq;
    w16(c, o.p + 26, mr);
    uint8_t ns[40];
    memcpy(ns, scr, 40);
    w32(c, ns + 8, 0);     /* white pixel */
    w32(c, ns + 12, 1);    /* black pixel */
    w16(c, ns + 28, 1); w16(c, ns + 30, 1);   /* min/max installed maps */
    ns[38] = 8;            /* root depth */
    ns[39] = 2;            /* depths: 1 (no visuals), 8 (PseudoColor) */
    bput(&o, ns, 40);
    uint8_t d1[8] = {1, 0, 0, 0, 0, 0, 0, 0};
    bput(&o, d1, 8);
    uint8_t d8[8 + 24] = {8, 0};
    w16(c, d8 + 2, 1);
    w32(c, d8 + 8, c->rootvis);
    d8[12] = 3;            /* PseudoColor */
    d8[13] = 8;            /* bits per rgb */
    w16(c, d8 + 14, 256);
    bput(&o, d8, sizeof d8);
    w16(c, o.p + 6, (o.n - 8) / 4);
    bput(&c->cout, o.p, o.n);
    free(o.p);
    (void)nscreens;
    /* the default colormap: Sun's assignment */
    cmap_t *m = cmap_new(c, c->defcmap, 0);
    m->c[0] = (cell_t){0xffff, 0xffff, 0xffff, 1, 0, 1};
    m->c[1] = (cell_t){0, 0, 0, 1, 0, 1};
    logf_("server depth %d bpp %d masks %06x/%06x/%06x, root visual %#x, default colormap %#x",
          c->sdepth, c->sbpp, c->rmask, c->gmask, c->bmask, c->rootvis, c->defcmap);
}

/* ------------------------------------------------------------------ connections */
static int connect_upstream(const char *dpy, uint8_t **aname, int *anl, uint8_t **adata, int *adl)
{
    const char *colon = strrchr(dpy, ':');
    if (!colon) die("bad display %s", dpy);
    int num = atoi(colon + 1);
    char host[256] = "";
    snprintf(host, sizeof host, "%.*s", (int)(colon - dpy), dpy);
    int fd;
    char hostname[256];
    gethostname(hostname, sizeof hostname);
    const char *afamily_addr = hostname;
    unsigned short family = FamilyLocal;
    if (!host[0] || !strcmp(host, "unix") || host[0] == '/') {
        struct sockaddr_un sa = {.sun_family = AF_UNIX};
        if (host[0] == '/') snprintf(sa.sun_path, sizeof sa.sun_path, "%s", host);   /* launchd (XQuartz) */
        else snprintf(sa.sun_path, sizeof sa.sun_path, "/tmp/.X11-unix/X%d", num);
        if (host[0] == '/') {
            /* "/private/tmp/com.apple.launchd.XXX/org.xquartz:0" */
            snprintf(sa.sun_path, sizeof sa.sun_path, "%s", dpy);
        }
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) die("cannot connect to %s: %s", dpy, strerror(errno));
    } else {
        struct addrinfo hints = {.ai_socktype = SOCK_STREAM}, *ai;
        char port[16];
        snprintf(port, sizeof port, "%d", 6000 + num);
        if (getaddrinfo(host, port, &hints, &ai)) die("cannot resolve %s", host);
        fd = socket(ai->ai_family, SOCK_STREAM, 0);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) < 0) die("cannot connect to %s: %s", dpy, strerror(errno));
        int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        freeaddrinfo(ai);
        family = FamilyInternet;
        afamily_addr = host;
    }
    char nbuf[16];
    snprintf(nbuf, sizeof nbuf, "%d", num);
    Xauth *xa = XauGetBestAuthByAddr(family, strlen(afamily_addr), afamily_addr, strlen(nbuf), nbuf, 0, NULL, NULL);
    if (!xa && family == FamilyInternet)
        xa = XauGetBestAuthByAddr(FamilyLocal, strlen(hostname), hostname, strlen(nbuf), nbuf, 0, NULL, NULL);
    *aname = NULL; *adata = NULL; *anl = *adl = 0;
    if (xa) {
        *anl = xa->name_length; *aname = malloc(*anl + 1); memcpy(*aname, xa->name, *anl);
        *adl = xa->data_length; *adata = malloc(*adl + 1); memcpy(*adata, xa->data, *adl);
        XauDisposeAuth(xa);
    }
    return fd;
}

static void conn_close(conn_t *c)
{
    close(c->cfd); close(c->sfd);
    for (conn_t **pp = &conns; *pp; pp = &(*pp)->next) if (*pp == c) { *pp = c->next; break; }
    while (c->cmaps) { cmap_t *m = c->cmaps; c->cmaps = m->next; free(m); }
    while (c->gcs) { gcst_t *g = c->gcs; c->gcs = g->next; free(g); }
    while (c->pend) { pend_t *p = c->pend; c->pend = p->next; free(p->local); free(p); }
    while (c->shmpix) shmpix_free(c, c->shmpix->id);
    while (c->shmsegs) {
        shmseg_t *s = c->shmsegs;
        c->shmsegs = s->next;
        if (s->filemap) munmap(s->mapbase, s->maplen);
        else shmdt(s->mem);
        free(s);
    }
    while (c->winstates) { winstate_t *w = c->winstates; c->winstates = w->next; free(w->hints); free(w); }
    free(c->cin.p); free(c->sin.p); free(c->cout.p); free(c->sout.p);
    free(c->seqmap);
    free(c);
    logf_("client gone");
}

static int accept_client(int lfd, int tcp)
{
    int fd = accept(lfd, NULL, NULL);
    if (fd < 0) return 0;
    if (tcp) { int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); }
    conn_t *c = calloc(1, sizeof *c);
    c->seqmap = calloc(65536, sizeof *c->seqmap);
    c->cfd = fd; c->sfd = -1;
    c->pendtail = &c->pend;
    c->next = conns; conns = c;
    logf_("client connected");
    return 1;
}

static void process_client(conn_t *c)
{
    for (;;) {
        if (!c->setup_done_c) {
            if (c->cin.n < 12) return;
            c->msb = c->cin.p[0] == 'B';
            uint16_t nl = r16(c, c->cin.p + 6), dl = r16(c, c->cin.p + 8);
            size_t need = 12 + ((nl + 3) & ~3u) + ((dl + 3) & ~3u);
            if (c->cin.n < need) return;
            /* replace the client's authorisation with the real display's */
            uint8_t *an, *ad; int anl, adl;
            c->sfd = connect_upstream(upstream, &an, &anl, &ad, &adl);
            uint8_t h[12];
            memcpy(h, c->cin.p, 12);
            w16(c, h + 6, anl); w16(c, h + 8, adl);
            bput(&c->sout, h, 12);
            uint8_t pad[4] = {0};
            if (anl) bput(&c->sout, an, anl);
            bput(&c->sout, pad, (4 - anl % 4) % 4);
            if (adl) bput(&c->sout, ad, adl);
            bput(&c->sout, pad, (4 - adl % 4) % 4);
            free(an); free(ad);
            bdrop(&c->cin, need);
            c->setup_done_c = 1;
            continue;
        }
        if (c->cin.n < 4) return;
        size_t len = (size_t)r16(c, c->cin.p + 2) * 4;
        if (len == 0) die("client used BIG-REQUESTS, which this proxy hides");
        if (c->cin.n < len) return;
        uint8_t *q = malloc(len);
        memcpy(q, c->cin.p, len);
        bdrop(&c->cin, len);
        handle_request(c, q, len);
        free(q);
    }
}

static void process_server(conn_t *c)
{
    for (;;) {
        if (!c->setup_done_s) {
            if (c->sin.n < 8) return;
            size_t need = 8 + (size_t)r16(c, c->sin.p + 6) * 4;
            if (c->sin.n < need) return;
            uint8_t *s = malloc(need);
            memcpy(s, c->sin.p, need);
            bdrop(&c->sin, need);
            rewrite_setup(c, s, need);
            free(s);
            c->setup_done_s = 1;
            continue;
        }
        if (c->sin.n < 32) return;
        size_t len = 32;
        if (c->sin.p[0] == 1) len += (size_t)r32(c, c->sin.p + 4) * 4;
        else if ((c->sin.p[0] & 0x7f) == 35) len += (size_t)r32(c, c->sin.p + 4) * 4;   /* GenericEvent */
        if (c->sin.n < len) return;
        uint8_t *r = malloc(len);
        memcpy(r, c->sin.p, len);
        bdrop(&c->sin, len);
        handle_server_packet(c, r, len);
        free(r);
    }
}

static int flush_buf(int fd, buf_t *b)
{
    while (b->n) {
        ssize_t k = write(fd, b->p, b->n);
        if (k < 0) { if (errno == EAGAIN || errno == EINTR) return 0; return -1; }
        bdrop(b, k);
    }
    return 0;
}

static void run_due_raises(void)
{
    if (!quartz_wm || !wm_dpy) return;
    uint64_t now = now_ms();
    for (conn_t *c = conns; c; c = c->next) {
        if (c->expose_win && c->expose_due_ms <= now) {
            uint32_t win = c->expose_win;
            c->expose_win = 0;
            winstate_t *w = winstate_get(c, win, 0);
            if (w && !w->expose_sent && idget(&c->mapped, win, 0)) quartz_expose_dialog(c, w);
        }
        if (!c->raise_win || c->raise_due_ms > now) continue;
        uint32_t win = c->raise_win;
        c->raise_win = 0;
        if (!idget(&c->toplevel, win, 0) || !idget(&c->mapped, win, 0)) continue;
        XRaiseWindow(wm_dpy, win);
        XSync(wm_dpy, False);
        logf_("raised replacement window %#x for quartz-wm", win);
    }
}

/* the listening socket, removed when the proxy is stopped */
static char sockpath[108];
static void on_term(int sig)
{
    if (sockpath[0]) unlink(sockpath);
    signal(sig, SIG_DFL);
    raise(sig);
}
/* a unix socket file that nobody accepts connections on */
static int stale_socket(const char *path)
{
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) return 0;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    int r = connect(s, (struct sockaddr *)&a, sizeof a), e = errno;
    close(s);
    return r < 0 && (e == ECONNREFUSED || e == ENOENT);
}

int main(int argc, char **argv)
{
    int num = -1;
    upstream = getenv("DISPLAY");
    trace_req = getenv("X8PROXY_TRACE") != NULL;
    shm_optin = getenv("X8PROXY_MIT_SHM") != NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-display") && i + 1 < argc) upstream = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) num = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "-idle") && i + 1 < argc) idle_exit = atoi(argv[++i]);
        else die("usage: x8proxy [-display host:N] [-n N] [-idle SECONDS] [-v]");
    }
    if (!upstream) die("no DISPLAY");
    init_quartz_compat();
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term); signal(SIGINT, on_term); signal(SIGHUP, on_term);
    mkdir("/tmp/.X11-unix", 01777);
    int lfd = -1, tfd = -1;
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    for (int n = num >= 0 ? num : 20; n < 100; n++) {
        char lock[64];
        snprintf(sa.sun_path, sizeof sa.sun_path, "/tmp/.X11-unix/X%d", n);
        snprintf(lock, sizeof lock, "/tmp/.X%d-lock", n);
        /* a display in use has a lock file (an X server) or a socket someone listens on;
           a socket nobody answers on was left by a proxy that died, and is reused */
        if (access(lock, F_OK) == 0 || (access(sa.sun_path, F_OK) == 0 && !stale_socket(sa.sun_path))) {
            if (num >= 0) die("display :%d is already in use", n);
            continue;
        }
        unlink(sa.sun_path);
        int ufd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (bind(ufd, (struct sockaddr *)&sa, sizeof sa) < 0) {
            close(ufd);
            if (num >= 0) die("cannot listen on %s: %s", sa.sun_path, strerror(errno));
            continue;
        }

        int xfd = socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(xfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in ta = {.sin_family = AF_INET, .sin_port = htons(6000 + n), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        if (bind(xfd, (struct sockaddr *)&ta, sizeof ta) < 0) {
            int e = errno;
            close(xfd); close(ufd); unlink(sa.sun_path);
            if (num >= 0) die("cannot listen on TCP port %d: %s", 6000 + n, strerror(e));
            continue;
        }
        chmod(sa.sun_path, 0777);   /* like an X server: any local user may connect */
        num = n;
        lfd = ufd;
        tfd = xfd;
        snprintf(sockpath, sizeof sockpath, "%s", sa.sun_path);
        break;
    }
    if (num < 0) die("no free display/localhost-TCP pair between :20 and :99");
    if (listen(lfd, 16) < 0 || listen(tfd, 16) < 0) die("listen: %s", strerror(errno));
    printf(":%d\n", num);
    fflush(stdout);
    logf_("display :%d (unix socket and TCP port %d) -> %s", num, 6000 + num, upstream);
    int served = 0;
    for (;;) {
        struct pollfd pf[2 + 2 * 64];
        conn_t *cs[64];
        int n = 0, nc = 0;
        pf[n++] = (struct pollfd){lfd, POLLIN, 0};
        pf[n++] = (struct pollfd){tfd, POLLIN, 0};
        for (conn_t *c = conns; c && nc < 64; c = c->next) {
            cs[nc++] = c;
            pf[n++] = (struct pollfd){c->cfd, POLLIN | (c->cout.n ? POLLOUT : 0), 0};
            pf[n++] = (struct pollfd){c->sfd, (c->sfd >= 0 ? POLLIN : 0) | (c->sout.n ? POLLOUT : 0), 0};
        }
        /* Cedar has quit: once it has been connected and no client is left for
           idle_exit seconds (default 300; 0 = never), the proxy goes too */
        int timeout = (served && !conns && idle_exit > 0) ? idle_exit * 1000 : -1;
        uint64_t now = now_ms();
        for (conn_t *c = conns; c; c = c->next) {
            uint64_t due = 0;
            if (c->raise_win) due = c->raise_due_ms;
            if (c->expose_win && (!due || c->expose_due_ms < due)) due = c->expose_due_ms;
            if (!due) continue;
            int wait = due <= now ? 0 : (int)(due - now);
            if (timeout < 0 || wait < timeout) timeout = wait;
        }
        int pr = poll(pf, n, timeout);
        if (pr < 0) { if (errno == EINTR) continue; die("poll: %s", strerror(errno)); }
        run_due_raises();
        if (pr == 0 && served && !conns) {
            logf_("no clients for %d s: exiting", idle_exit);
            unlink(sa.sun_path);
            exit(0);
        }
        if ((pf[0].revents & POLLIN) && accept_client(lfd, 0)) served = 1;
        if ((pf[1].revents & POLLIN) && accept_client(tfd, 1)) served = 1;
        for (int i = 0; i < nc; i++) {
            conn_t *c = cs[i];
            struct pollfd *pc = &pf[2 + 2 * i], *ps = &pf[3 + 2 * i];
            uint8_t tmp[65536];
            int dead = 0;
            if (pc->revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t k = read(c->cfd, tmp, sizeof tmp);
                if (k <= 0) dead = 1; else { bput(&c->cin, tmp, k); process_client(c); }
            }
            if (!dead && c->sfd >= 0 && (ps->revents & (POLLIN | POLLHUP | POLLERR))) {
                ssize_t k = read(c->sfd, tmp, sizeof tmp);
                if (k <= 0) dead = 1; else { bput(&c->sin, tmp, k); process_server(c); }
            }
            if (!dead && c->sfd >= 0 && flush_buf(c->sfd, &c->sout) < 0) dead = 1;
            if (!dead && flush_buf(c->cfd, &c->cout) < 0) dead = 1;
            if (dead) conn_close(c);
        }
    }
}
