/*
 * retro-shot - screenshots.
 *
 *   retro-shot [-w | -s] [-d SECONDS] [-c] [-q] [-o FILE]
 *
 *   (nothing)  the whole screen
 *   -w         the active window, with its frame
 *   -s         drag out a rectangle; a click without dragging takes the
 *              window under the pointer; Escape cancels
 *   -d N       wait N seconds first
 *   -c         also put the picture on the clipboard (image/png, and the
 *              file as text/uri-list) until something else is copied
 *   -q         no notification
 *   -o FILE    where to save; otherwise screenshot_dir from retro.conf
 *              (default ~/Pictures, else ~) as "Screenshot DATE TIME.png"
 *
 * The file name is printed.  The notification shows the picture itself,
 * with "Open" and "Show folder" buttons.  The PNG is written by
 * lib/pngenc.c: no libpng, no external tools.
 */
#include "../lib/retroui.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <X11/cursorfont.h>

static RuiApp *app;
static char saved[1024];
static unsigned note_id;
static int waiting;

/* ------------------------------------------------------------ geometry */

/* the top-level window (the frame) that holds w */
static Window
frame_of(Window w)
{
	Window root, parent, *kids;
	unsigned n;

	while (w && w != app->root) {
		if (!XQueryTree(app->dpy, w, &root, &parent, &kids, &n))
			return None;
		if (kids)
			XFree(kids);
		if (parent == app->root)
			return w;
		w = parent;
	}
	return None;
}

static int
window_rect(Window w, RuiRect *r)
{
	XWindowAttributes wa;

	if (w == None || !XGetWindowAttributes(app->dpy, w, &wa) ||
	    wa.map_state != IsViewable)
		return -1;
	r->x = wa.x;
	r->y = wa.y;
	r->w = wa.width + 2 * wa.border_width;
	r->h = wa.height + 2 * wa.border_width;
	return 0;
}

static void
clip(RuiRect *r)
{
	if (r->x < 0) {
		r->w += r->x;
		r->x = 0;
	}
	if (r->y < 0) {
		r->h += r->y;
		r->y = 0;
	}
	if (r->x + r->w > app->sw)
		r->w = app->sw - r->x;
	if (r->y + r->h > app->sh)
		r->h = app->sh - r->y;
}

static int
active_window(RuiRect *r)
{
	unsigned long *v;
	int n = rui_get_prop32(app, app->root, app->atom[A__NET_ACTIVE_WINDOW],
	    &v), rc = -1;

	if (n > 0 && v[0])
		rc = window_rect(frame_of((Window)v[0]), r);
	free(v);
	return rc;
}

/* a rubber band on the screen; 0 chosen, -1 cancelled */
static int
select_rect(RuiRect *r)
{
	Cursor cur = XCreateFontCursor(app->dpy, XC_crosshair);
	XGCValues gv;
	GC gc;
	int x0 = 0, y0 = 0, x1 = 0, y1 = 0, down = 0, drawn = 0, rc = -1;

	gv.function = GXxor;
	gv.foreground = WhitePixel(app->dpy, app->screen) ^
	    BlackPixel(app->dpy, app->screen);
	if (!gv.foreground)
		gv.foreground = ~0UL;
	gv.subwindow_mode = IncludeInferiors;
	gv.line_width = 1;
	gc = XCreateGC(app->dpy, app->root, GCFunction | GCForeground |
	    GCSubwindowMode | GCLineWidth, &gv);
	if (XGrabPointer(app->dpy, app->root, False, ButtonPressMask |
	    ButtonReleaseMask | PointerMotionMask, GrabModeAsync, GrabModeAsync,
	    None, cur, CurrentTime) != GrabSuccess) {
		fprintf(stderr, "retro-shot: cannot grab the pointer\n");
		return -1;
	}
	XGrabKeyboard(app->dpy, app->root, False, GrabModeAsync, GrabModeAsync,
	    CurrentTime);
#define BAND() XDrawRectangle(app->dpy, app->root, gc, \
    x0 < x1 ? x0 : x1, y0 < y1 ? y0 : y1, \
    (unsigned)(x0 < x1 ? x1 - x0 : x0 - x1), \
    (unsigned)(y0 < y1 ? y1 - y0 : y0 - y1))
	for (;;) {
		XEvent ev;

		XNextEvent(app->dpy, &ev);
		if (ev.type == KeyPress &&
		    XLookupKeysym(&ev.xkey, 0) == XK_Escape)
			break;
		if (ev.type == ButtonPress && ev.xbutton.button == Button1) {
			x0 = x1 = ev.xbutton.x_root;
			y0 = y1 = ev.xbutton.y_root;
			down = 1;
		} else if (ev.type == ButtonPress) {
			break;                         /* another button: cancel */
		} else if (ev.type == MotionNotify && down) {
			while (XCheckTypedEvent(app->dpy, MotionNotify, &ev))
				;
			if (drawn)
				BAND();
			x1 = ev.xmotion.x_root;
			y1 = ev.xmotion.y_root;
			BAND();
			drawn = 1;
		} else if (ev.type == ButtonRelease && down) {
			if (drawn)
				BAND();
			x1 = ev.xbutton.x_root;
			y1 = ev.xbutton.y_root;
			if (abs(x1 - x0) < 4 && abs(y1 - y0) < 4) {
				/* a click: the window under it */
				Window rr, child;
				int rx, ry, wx, wy;
				unsigned mask;

				XQueryPointer(app->dpy, app->root, &rr, &child, &rx, &ry, &wx,
				    &wy, &mask);
				if (child == None || window_rect(child, r) < 0) {
					r->x = r->y = 0;
					r->w = app->sw;
					r->h = app->sh;
				}
			} else {
				r->x = x0 < x1 ? x0 : x1;
				r->y = y0 < y1 ? y0 : y1;
				r->w = abs(x1 - x0) + 1;
				r->h = abs(y1 - y0) + 1;
			}
			rc = 0;
			break;
		}
	}
#undef BAND
	XUngrabKeyboard(app->dpy, CurrentTime);
	XUngrabPointer(app->dpy, CurrentTime);
	XFreeGC(app->dpy, gc);
	XFreeCursor(app->dpy, cur);
	XSync(app->dpy, False);
	return rc;
}

/* -------------------------------------------------------------- pixels */

static int
shift_of(unsigned long m)
{
	int s = 0;

	if (!m)
		return 0;
	while (!(m & 1)) {
		m >>= 1;
		s++;
	}
	return s;
}

static unsigned char
chan(unsigned long px, unsigned long mask, int shift)
{
	unsigned long v = (px & mask) >> shift, max = mask >> shift;

	return (unsigned char)(max ? v * 255 / max : 0);
}

static unsigned char *
grab(const RuiRect *r)
{
	XImage *xi = XGetImage(app->dpy, app->root, r->x, r->y, (unsigned)r->w,
	    (unsigned)r->h, AllPlanes, ZPixmap);
	unsigned char *rgb, *o;
	unsigned long rm = app->vis->red_mask, gm = app->vis->green_mask,
	    bm = app->vis->blue_mask;
	int rs = shift_of(rm), gs = shift_of(gm), bs = shift_of(bm), x, y;

	if (!xi)
		return NULL;
	o = rgb = rui_malloc((size_t)r->w * (size_t)r->h * 3);
	for (y = 0; y < r->h; y++)
		for (x = 0; x < r->w; x++) {
			unsigned long px = XGetPixel(xi, x, y);

			if (app->vis->class == TrueColor ||
			    app->vis->class == DirectColor) {
				*o++ = chan(px, rm, rs);
				*o++ = chan(px, gm, gs);
				*o++ = chan(px, bm, bs);
			} else {                       /* a palette: ask the server */
				XColor c;

				c.pixel = px;
				XQueryColor(app->dpy, app->cmap, &c);
				*o++ = (unsigned char)(c.red >> 8);
				*o++ = (unsigned char)(c.green >> 8);
				*o++ = (unsigned char)(c.blue >> 8);
			}
		}
	XDestroyImage(xi);
	return rgb;
}

/* ----------------------------------------------------------- the file */

static void
conf_cb(const char *key, const char *val, void *ud)
{
	if (!strcmp(key, "screenshot_dir"))
		rui_strlcpy(ud, val, 1024);
}

static void
default_path(char *out, size_t n)
{
	char dir[1024] = "", stamp[64];
	const char *home = getenv("HOME");
	char *conf = rui_config_path("retro.conf");
	struct stat st;
	time_t now = time(NULL);
	struct tm tm;

	rui_conf_parse(conf, conf_cb, dir);
	free(conf);
	if (dir[0] == '~' && dir[1] == '/' && home) {
		char tmp[1024];

		snprintf(tmp, sizeof tmp, "%s%s", home, dir + 1);
		rui_strlcpy(dir, tmp, sizeof dir);
	}
	if (!*dir || stat(dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
		snprintf(dir, sizeof dir, "%s/Pictures", home ? home : "/tmp");
		if (stat(dir, &st) < 0 || !S_ISDIR(st.st_mode))
			rui_strlcpy(dir, home ? home : "/tmp", sizeof dir);
	}
	localtime_r(&now, &tm);
	strftime(stamp, sizeof stamp, "%Y-%m-%d %H-%M-%S", &tm);
	snprintf(out, n, "%.900s/Screenshot %s.png", dir, stamp);
}

/* ---------------------------------------------------------- clipboard */

/* a child keeps serving the picture until something else is copied */
static void
serve_clipboard(const unsigned char *png, size_t len, const char *path)
{
	Display *d;
	Window w;
	Atom clip, targets, img, uri, utf8;
	char *uri_text;
	pid_t pid = fork();

	if (pid != 0)
		return;
	if (fork() != 0)                       /* let init adopt it */
		_exit(0);
	setsid();
	if (!(d = XOpenDisplay(NULL)))
		_exit(1);
	w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
	clip = XInternAtom(d, "CLIPBOARD", False);
	targets = XInternAtom(d, "TARGETS", False);
	img = XInternAtom(d, "image/png", False);
	uri = XInternAtom(d, "text/uri-list", False);
	utf8 = XInternAtom(d, "UTF8_STRING", False);
	uri_text = rui_strdupf("file://%s\r\n", path);
	XSetSelectionOwner(d, clip, w, CurrentTime);
	if (XGetSelectionOwner(d, clip) != w)
		_exit(1);
	for (;;) {
		XEvent ev, re;

		XNextEvent(d, &ev);
		if (ev.type == SelectionClear)
			break;
		if (ev.type != SelectionRequest)
			continue;
		memset(&re, 0, sizeof re);
		re.xselection.type = SelectionNotify;
		re.xselection.requestor = ev.xselectionrequest.requestor;
		re.xselection.selection = ev.xselectionrequest.selection;
		re.xselection.target = ev.xselectionrequest.target;
		re.xselection.time = ev.xselectionrequest.time;
		re.xselection.property = ev.xselectionrequest.property ?
		    ev.xselectionrequest.property : ev.xselectionrequest.target;
		if (re.xselection.target == targets) {
			Atom t[4];

			t[0] = targets;
			t[1] = img;
			t[2] = uri;
			t[3] = utf8;
			XChangeProperty(d, re.xselection.requestor,
			    re.xselection.property, XA_ATOM, 32, PropModeReplace,
			    (unsigned char *)t, 4);
		} else if (re.xselection.target == img &&
		    len / 4 < (size_t)XExtendedMaxRequestSize(d) - 64) {
			XChangeProperty(d, re.xselection.requestor,
			    re.xselection.property, img, 8, PropModeReplace, png,
			    (int)len);
		} else if (re.xselection.target == uri) {
			XChangeProperty(d, re.xselection.requestor,
			    re.xselection.property, uri, 8, PropModeReplace,
			    (unsigned char *)uri_text, (int)strlen(uri_text));
		} else if (re.xselection.target == utf8 ||
		    re.xselection.target == XA_STRING) {
			XChangeProperty(d, re.xselection.requestor,
			    re.xselection.property, re.xselection.target, 8,
			    PropModeReplace, (const unsigned char *)path,
			    (int)strlen(path));
		} else {
			re.xselection.property = None;
		}
		XSendEvent(d, re.xselection.requestor, False, NoEventMask, &re);
		XFlush(d);
	}
	_exit(0);
}

/* ------------------------------------------------------- notification */

static void
on_bus(const RuiBusMsg *m, void *ud)
{
	char *f[2] = { "", "" }, *q, *cmd, *dir, *slash;

	(void)ud;
	if (strcmp(m->kind, "event"))
		return;
	rui_bus_fields(m->args, f, 2);
	if ((unsigned)strtoul(f[0], NULL, 10) != note_id)
		return;
	if (!strcmp(m->name, "notify.action")) {
		if (!strcmp(f[1], "folder")) {
			dir = rui_strdup(saved);
			if ((slash = strrchr(dir, '/')))
				*slash = '\0';
			rui_bus_send("launcher", "open", dir);
			free(dir);
		} else {                           /* open, or a click on it */
			q = rui_shell_quote(saved);
			cmd = rui_strdupf("@open %s", q);
			rui_bus_send("launcher", "run", cmd);
			free(cmd);
			free(q);
		}
		waiting = 0;
	} else if (!strcmp(m->name, "notify.closed")) {
		waiting = 0;
	}
}

static void
notify(const RuiRect *r)
{
	char *body, *args, *ans, *base = strrchr(saved, '/');
	int ok = 0;

	body = rui_strdupf("%s\n%dx%d", base ? base + 1 : saved, r->w, r->h);
	args = rui_strdupf("Screenshot saved\t%s\t\t%s\tlow\t"
	    "default:Open|open:Open|folder:Show folder\tScreenshot\t", body, saved);
	free(body);
	rui_bus_handler(on_bus, NULL);
	rui_bus_listen("notify.*");
	ans = rui_bus_call("notify", "show", args, 2000, &ok);
	free(args);
	if (ans && ok) {
		long long end = rui_now_ms() + 30000;

		note_id = (unsigned)strtoul(ans, NULL, 10);
		waiting = 1;
		/* the buttons need someone to answer them: wait a little */
		while (waiting && rui_bus_fd() >= 0 && rui_now_ms() < end)
			rui_wait(app, 1000);
	}
	free(ans);
}

/* ---------------------------------------------------------------- main */

static void
usage(void)
{
	fprintf(stderr, "usage: retro-shot [-w | -s] [-d seconds] [-c] [-q] "
	    "[-o file]\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	int i, window = 0, sel = 0, delay = 0, quiet = 0, copy = 0;
	const char *out = NULL;
	RuiRect r;
	unsigned char *rgb, *png;
	size_t len;
	FILE *f;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-v")) {
			puts("retro-shot " RUI_VERSION);
			return 0;
		} else if (!strcmp(argv[i], "-w")) {
			window = 1;
		} else if (!strcmp(argv[i], "-s")) {
			sel = 1;
		} else if (!strcmp(argv[i], "-q")) {
			quiet = 1;
		} else if (!strcmp(argv[i], "-c")) {
			copy = 1;
		} else if (!strcmp(argv[i], "-d") && i + 1 < argc) {
			delay = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-o") && i + 1 < argc) {
			out = argv[++i];
		} else {
			usage();
		}
	}
	rui_signals_init();
	app = rui_open("retro-shot");
	if (delay > 0)
		sleep((unsigned)delay);
	r.x = r.y = 0;
	r.w = app->sw;
	r.h = app->sh;
	if (sel && select_rect(&r) < 0) {
		rui_close(app);
		return 1;                          /* cancelled */
	}
	if (window && active_window(&r) < 0)
		fprintf(stderr, "retro-shot: no active window, taking the screen\n");
	clip(&r);
	if (r.w <= 0 || r.h <= 0 || !(rgb = grab(&r))) {
		fprintf(stderr, "retro-shot: cannot read the screen\n");
		rui_close(app);
		return 1;
	}
	png = rui_png_encode(rgb, r.w, r.h, &len);
	free(rgb);
	if (out)
		rui_strlcpy(saved, out, sizeof saved);
	else
		default_path(saved, sizeof saved);
	if (!png || !(f = fopen(saved, "wb")) || fwrite(png, 1, len, f) != len ||
	    fclose(f) != 0) {
		fprintf(stderr, "retro-shot: cannot write %s: %s\n", saved,
		    strerror(errno));
		free(png);
		rui_close(app);
		return 1;
	}
	puts(saved);
	fflush(stdout);
	if (copy)
		serve_clipboard(png, len, saved);
	free(png);
	if (!quiet && rui_settings()->bus)
		notify(&r);
	rui_close(app);
	return 0;
}
