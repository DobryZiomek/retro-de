/*
 * retro-dbus: tray icons of programs that only speak StatusNotifierItem
 * (Discord, Telegram, Steam, nm-applet, Electron and Qt programs ...).
 *
 * retro-dbus is their org.kde.StatusNotifierWatcher and also the host:
 * it reads each item's properties, turns the icon into a file (an icon
 * NAME is looked up in the item's IconThemePath, the icon theme and the
 * usual places; an IconPixmap is written out as XPM) and tells retro-bar
 * through retro-bus:
 *
 *   event sni.item    ID STATUS TITLE ICONFILE MENU ITEMISMENU
 *   event sni.remove  ID
 *   sni list                       -> the sni.item lines of all items
 *   sni activate|secondary|context ID X Y
 *   sni scroll ID DELTA
 *   sni menu ID                    -> the item's menu (com.canonical.dbusmenu)
 *                                     as lines: DEPTH ID KIND FLAGS LABEL
 *   sni click ID ITEMID            -> a menu entry was chosen
 *
 * `dbus_tray = off` in retro.conf leaves the watcher name to another host.
 */
#include "dbus.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#define MAX_ITEMS 64
#define MAX_PENDING 64
#define WPATH "/StatusNotifierWatcher"
#define WIFACE "org.kde.StatusNotifierWatcher"
#define IIFACE "org.kde.StatusNotifierItem"
#define MIFACE "com.canonical.dbusmenu"
#define ICON 32

typedef struct Item {
	unsigned id;                       /* 0: free slot                  */
	char owner[64], path[256];
	char title[128], status[24], icon_name[256], att_name[256];
	char theme_path[512], menu[256];
	int item_is_menu;
	char file[600];                    /* what retro-bar shows          */
	unsigned gen;
} Item;

enum { P_PROPS, P_MENU };

typedef struct Pending {
	uint32_t serial;                   /* 0: free                       */
	int kind;
	unsigned item;
	char reply_id[132];                /* the waiting retro-bus call    */
} Pending;

static Conn *watcher;
static Item items[MAX_ITEMS];
static Pending pend[MAX_PENDING];
static unsigned next_id = 1;
static char icon_dir[512];

/* -------------------------------------------------------------- helpers */

static Item *
item_by_id(unsigned id)
{
	int i;

	for (i = 0; i < MAX_ITEMS; i++)
		if (items[i].id && items[i].id == id)
			return &items[i];
	return NULL;
}

static void
call(const char *dest, const char *path, const char *iface,
    const char *member, const char *sig, const DBuf *body, int no_reply,
    int kind, unsigned item, const char *reply_id)
{
	DMsg m;
	int i;

	memset(&m, 0, sizeof m);
	m.type = DM_CALL;
	m.flags = no_reply ? DF_NO_REPLY | DF_NO_AUTO_START : DF_NO_AUTO_START;
	m.dest = rui_strdup(dest);
	m.path = rui_strdup(path);
	m.iface = rui_strdup(iface);
	m.member = rui_strdup(member);
	m.sig = rui_strdup(sig ? sig : "");
	if (body && body->len) {
		m.body = rui_malloc(body->len);
		memcpy(m.body, body->p, body->len);
		m.body_len = body->len;
	}
	bus_send(watcher, &m);
	if (!no_reply) {
		for (i = 0; i < MAX_PENDING && pend[i].serial; i++)
			;
		if (i < MAX_PENDING) {
			pend[i].serial = m.serial;
			pend[i].kind = kind;
			pend[i].item = item;
			rui_strlcpy(pend[i].reply_id, reply_id ? reply_id : "-",
			    sizeof pend[i].reply_id);
		}
	}
	dmsg_free(&m);
}

static void
watcher_signal(const char *member, const char *arg)
{
	DBuf b;

	db_init(&b, 0);
	if (arg)
		db_str(&b, arg);
	bus_signal(watcher, NULL, WPATH, WIFACE, member, arg ? "s" : "", &b);
	db_free(&b);
}

static int
readable(const char *p)
{
	struct stat st;

	return stat(p, &st) == 0 && S_ISREG(st.st_mode) && access(p, R_OK) == 0;
}

/* an icon NAME: the item's own folder first, then the usual lookups */
static int
find_icon(const Item *it, const char *name, char *out, size_t n)
{
	static const char *const sub[] = { "", "hicolor/22x22/apps/",
		"hicolor/24x24/apps/", "hicolor/32x32/apps/", "hicolor/48x48/apps/",
		"hicolor/scalable/apps/", "hicolor/16x16/apps/",
		"hicolor/22x22/status/", "hicolor/24x24/status/",
		"hicolor/scalable/status/", "22x22/", "24x24/", "32x32/" };
	static const char *const ext[] = { ".png", ".svg", ".xpm" };
	char *p;
	size_t s, e;

	if (!*name)
		return 0;
	if (name[0] == '/') {
		if (!readable(name))
			return 0;
		rui_strlcpy(out, name, n);
		return 1;
	}
	if (*it->theme_path)
		for (s = 0; s < sizeof sub / sizeof sub[0]; s++)
			for (e = 0; e < sizeof ext / sizeof ext[0]; e++) {
				snprintf(out, n, "%s/%s%s%s", it->theme_path, sub[s], name,
				    ext[e]);
				if (readable(out))
					return 1;
			}
	if ((p = rui_icon_lookup(name))) {
		rui_strlcpy(out, p, n);
		free(p);
		return 1;
	}
	return 0;
}

/* IconPixmap a(iiay): the image nearest ICON, ARGB in network order ->
 * ICONxICON RGBA written as XPM; 0 on success */
static int
save_pixmap(DRd *r, const char *path)
{
	uint32_t alen = dr_u32(r);
	size_t start, best_pos = 0, best_len = 0;
	int bw = 0, bh = 0, x, y;
	unsigned char rgba[ICON * ICON * 4];

	dr_align(r, 8);
	start = r->pos;
	if (r->err || alen > r->len - r->pos)
		return -1;
	while (!r->err && r->pos < start + alen) {
		int32_t w, h;
		uint32_t n;

		dr_align(r, 8);
		w = (int32_t)dr_u32(r);
		h = (int32_t)dr_u32(r);
		n = dr_u32(r);
		if (r->err || n > r->len - r->pos)
			return -1;
		if (w > 0 && h > 0 && w <= 1024 && h <= 1024 &&
		    (uint64_t)w * (uint64_t)h * 4 <= n &&
		    (!bw || (bw < ICON && w > bw) || (w >= ICON && w < bw))) {
			bw = w;
			bh = h;
			best_pos = r->pos;
			best_len = n;
		}
		r->pos += n;
	}
	if (!bw)
		return -1;
	(void)best_len;
	/* box-filter it down (or up) to ICON x ICON */
	for (y = 0; y < ICON; y++) {
		int y0 = y * bh / ICON, y1 = (y + 1) * bh / ICON;

		if (y1 <= y0)
			y1 = y0 + 1;
		for (x = 0; x < ICON; x++) {
			int x0 = x * bw / ICON, x1 = (x + 1) * bw / ICON, sx, sy;
			unsigned long rr = 0, g = 0, b = 0, a = 0, cnt = 0;
			unsigned char *o = rgba + ((size_t)y * ICON + (size_t)x) * 4;

			if (x1 <= x0)
				x1 = x0 + 1;
			for (sy = y0; sy < y1 && sy < bh; sy++)
				for (sx = x0; sx < x1 && sx < bw; sx++) {
					const unsigned char *p = r->p + best_pos +
					    ((size_t)sy * (size_t)bw + (size_t)sx) * 4;
					unsigned long pa = p[0];

					rr += (unsigned long)p[1] * pa;
					g += (unsigned long)p[2] * pa;
					b += (unsigned long)p[3] * pa;
					a += pa;
					cnt++;
				}
			o[0] = (unsigned char)(a ? rr / a : 0);
			o[1] = (unsigned char)(a ? g / a : 0);
			o[2] = (unsigned char)(a ? b / a : 0);
			o[3] = (unsigned char)(cnt ? a / cnt : 0);
		}
	}
	return rui_icon_save_xpm(path, ICON, ICON, rgba);
}

static void
announce(Item *it)
{
	char *line = rui_strdupf("%u\t%s\t%s\t%s\t%s\t%d", it->id, it->status,
	    it->title, it->file, *it->menu ? "menu" : "", it->item_is_menu);
	char *p;

	for (p = line; *p; p++)                /* no newlines inside fields */
		if (*p == '\n')
			*p = ' ';
	rui_bus_emit("sni.item", line);
	free(line);
}

static void
item_remove(Item *it)
{
	char buf[16];

	snprintf(buf, sizeof buf, "%u", it->id);
	if (*it->file && !strncmp(it->file, icon_dir, strlen(icon_dir)))
		unlink(it->file);
	watcher_signal("StatusNotifierItemUnregistered", it->owner);
	memset(it, 0, sizeof *it);
	rui_bus_emit("sni.remove", buf);
}

static void
fetch(Item *it)
{
	DBuf b;

	db_init(&b, 0);
	db_str(&b, IIFACE);
	call(it->owner, it->path, "org.freedesktop.DBus.Properties", "GetAll",
	    "s", &b, 0, P_PROPS, it->id, NULL);
	db_free(&b);
}

/* --------------------------------------------------------- properties */

static void
got_props(Item *it, const DMsg *m)
{
	DRd r;
	uint32_t n;
	size_t start;
	int have_pix = 0, have_att_pix = 0;
	size_t pix_pos = 0, att_pos = 0;
	char path[600], val[512];

	if (strcmp(m->sig, "a{sv}"))
		return;
	dr_init(&r, m->body, m->body_len, m->big);
	n = dr_u32(&r);
	dr_align(&r, 8);
	start = r.pos;
	it->item_is_menu = 0;
	it->menu[0] = it->att_name[0] = '\0';
	while (!r.err && r.pos < start + n) {
		const char *key, *vs;

		dr_align(&r, 8);
		key = dr_str(&r);
		vs = dr_sig(&r);
		if (r.err)
			break;
		if (!strcmp(vs, "a(iiay)")) {
			if (!strcmp(key, "IconPixmap")) {
				pix_pos = r.pos;
				have_pix = 1;
			} else if (!strcmp(key, "AttentionIconPixmap")) {
				att_pos = r.pos;
				have_att_pix = 1;
			}
			dr_skip(&r, &vs);
			continue;
		}
		if (strchr("sobiu", vs[0]) && !vs[1]) {
			if (dr_value_text(&r, &vs, val, sizeof val) < 0)
				break;
			if (!strcmp(key, "Title"))
				rui_strlcpy(it->title, val, sizeof it->title);
			else if (!strcmp(key, "Id") && !*it->title)
				rui_strlcpy(it->title, val, sizeof it->title);
			else if (!strcmp(key, "Status"))
				rui_strlcpy(it->status, val, sizeof it->status);
			else if (!strcmp(key, "IconName"))
				rui_strlcpy(it->icon_name, val, sizeof it->icon_name);
			else if (!strcmp(key, "AttentionIconName"))
				rui_strlcpy(it->att_name, val, sizeof it->att_name);
			else if (!strcmp(key, "IconThemePath"))
				rui_strlcpy(it->theme_path, val, sizeof it->theme_path);
			else if (!strcmp(key, "Menu") && strcmp(val, "/"))
				rui_strlcpy(it->menu, val, sizeof it->menu);
			else if (!strcmp(key, "ItemIsMenu"))
				it->item_is_menu = atoi(val) != 0;
		} else {
			dr_skip(&r, &vs);
		}
	}
	/* the picture: attention first when it asks for it */
	if (*it->file && !strncmp(it->file, icon_dir, strlen(icon_dir)))
		unlink(it->file);
	it->file[0] = '\0';
	if (!strcmp(it->status, "NeedsAttention")) {
		if (find_icon(it, it->att_name, path, sizeof path))
			rui_strlcpy(it->file, path, sizeof it->file);
		else if (have_att_pix) {
			DRd p = r;

			p.err = 0;
			p.pos = att_pos;
			snprintf(path, sizeof path, "%s/%u-%u.xpm", icon_dir, it->id,
			    ++it->gen);
			if (save_pixmap(&p, path) == 0)
				rui_strlcpy(it->file, path, sizeof it->file);
		}
	}
	if (!*it->file && find_icon(it, it->icon_name, path, sizeof path))
		rui_strlcpy(it->file, path, sizeof it->file);
	if (!*it->file && have_pix) {
		DRd p = r;

		p.err = 0;
		p.pos = pix_pos;
		snprintf(path, sizeof path, "%s/%u-%u.xpm", icon_dir, it->id,
		    ++it->gen);
		if (save_pixmap(&p, path) == 0)
			rui_strlcpy(it->file, path, sizeof it->file);
	}
	if (!*it->status)
		rui_strlcpy(it->status, "Active", sizeof it->status);
	announce(it);
}

/* ------------------------------------------------------------- menus */

static void
strip_mnemonic(const char *in, char *out, size_t n)
{
	size_t k = 0;

	for (; *in && k + 1 < n; in++) {
		if (*in == '_' && in[1] == '_') {
			out[k++] = '_';
			in++;
		} else if (*in != '_' && *in != '\t' && *in != '\n') {
			out[k++] = *in;
		}
	}
	out[k] = '\0';
}

/* one (ia{sv}av) node; appends the visible children as lines */
static void
menu_node(DRd *r, int depth, char **out, size_t *len, size_t *cap, int top)
{
	int32_t id;
	uint32_t n;
	size_t start;
	char label[256] = "", type[32] = "", toggle[32] = "", line[400];
	int enabled = 1, visible = 1, state = 0, submenu = 0;

	if (depth > 16)
		return;
	dr_align(r, 8);
	id = (int32_t)dr_u32(r);
	n = dr_u32(r);
	dr_align(r, 8);
	start = r->pos;
	while (!r->err && r->pos < start + n) {
		const char *key, *vs;
		char val[256];

		dr_align(r, 8);
		key = dr_str(r);
		vs = dr_sig(r);
		if (r->err)
			return;
		if (strchr("sbiu", vs[0]) && !vs[1]) {
			if (dr_value_text(r, &vs, val, sizeof val) < 0)
				return;
			if (!strcmp(key, "label"))
				strip_mnemonic(val, label, sizeof label);
			else if (!strcmp(key, "type"))
				rui_strlcpy(type, val, sizeof type);
			else if (!strcmp(key, "enabled"))
				enabled = atoi(val) != 0;
			else if (!strcmp(key, "visible"))
				visible = atoi(val) != 0;
			else if (!strcmp(key, "toggle-type"))
				rui_strlcpy(toggle, val, sizeof toggle);
			else if (!strcmp(key, "toggle-state"))
				state = atoi(val);
			else if (!strcmp(key, "children-display"))
				submenu = !strcmp(val, "submenu");
		} else if (dr_skip(r, &vs) < 0) {
			return;
		}
	}
	r->pos = start + n;
	n = dr_u32(r);                         /* av: the children */
	start = r->pos;
	if (r->err)
		return;
	if (!top && visible) {
		size_t l;

		snprintf(line, sizeof line, "%d\t%ld\t%s\t%s%s\t%s\n", depth,
		    (long)id, !strcmp(type, "separator") ? "sep" : (submenu || n) ?
		    "sub" : "item", enabled ? "" : "d", *toggle && state == 1 ? "c" :
		    "", label);
		l = strlen(line);
		if (*len + l + 1 > *cap) {
			*cap = (*len + l + 1) * 2;
			*out = rui_realloc(*out, *cap);
		}
		memcpy(*out + *len, line, l + 1);
		*len += l;
	}
	while (!r->err && r->pos < start + n) {
		const char *vs = dr_sig(r);

		if (r->err || strcmp(vs, "(ia{sv}av)"))
			return;
		if (visible)
			menu_node(r, top ? depth : depth + 1, out, len, cap, 0);
		else {
			const char *s2 = vs;

			dr_skip(r, &s2);
		}
	}
}

static void
got_menu(const char *reply_id, const DMsg *m)
{
	DRd r;
	char *out = rui_malloc(256);
	size_t len = 0, cap = 256;

	out[0] = '\0';
	if (m->type != DM_RETURN || strcmp(m->sig, "u(ia{sv}av)")) {
		rui_bus_reply(reply_id, 0, "no menu");
		free(out);
		return;
	}
	dr_init(&r, m->body, m->body_len, m->big);
	dr_u32(&r);                            /* revision */
	menu_node(&r, 0, &out, &len, &cap, 1);
	while (len && out[len - 1] == '\n')
		out[--len] = '\0';
	rui_bus_reply(reply_id, 1, out);
	free(out);
}

/* ------------------------------------------------------ the watcher */

static const char watcher_xml[] =
    "<node>\n <interface name=\"org.kde.StatusNotifierWatcher\">\n"
    "  <method name=\"RegisterStatusNotifierItem\"><arg direction=\"in\" "
    "type=\"s\"/></method>\n"
    "  <method name=\"RegisterStatusNotifierHost\"><arg direction=\"in\" "
    "type=\"s\"/></method>\n"
    "  <property name=\"RegisteredStatusNotifierItems\" type=\"as\" "
    "access=\"read\"/>\n"
    "  <property name=\"IsStatusNotifierHostRegistered\" type=\"b\" "
    "access=\"read\"/>\n"
    "  <property name=\"ProtocolVersion\" type=\"i\" access=\"read\"/>\n"
    "  <signal name=\"StatusNotifierItemRegistered\"><arg type=\"s\"/>"
    "</signal>\n"
    "  <signal name=\"StatusNotifierItemUnregistered\"><arg type=\"s\"/>"
    "</signal>\n"
    "  <signal name=\"StatusNotifierHostRegistered\"/>\n"
    " </interface>\n</node>\n";

static void
prop_value(DBuf *b, const char *name)
{
	int i;

	if (!strcmp(name, "RegisteredStatusNotifierItems")) {
		size_t mark;

		db_sig(b, "as");
		mark = db_array_begin(b, 4);
		for (i = 0; i < MAX_ITEMS; i++)
			if (items[i].id) {
				char *s = rui_strdupf("%s%s", items[i].owner, items[i].path);

				db_str(b, s);
				free(s);
			}
		db_array_end(b, mark);
	} else if (!strcmp(name, "IsStatusNotifierHostRegistered")) {
		db_variant_bool(b, 1);
	} else {
		db_sig(b, "i");
		db_i32(b, 0);
	}
}

static void
register_item(Conn *c, DMsg *m)
{
	const char *svc, *owner;
	char path[256] = "/StatusNotifierItem", bus[256];
	DRd r;
	Item *it = NULL;
	int i;

	dr_init(&r, m->body, m->body_len, m->big);
	svc = strcmp(m->sig, "s") ? "" : dr_str(&r);
	if (svc[0] == '/') {                   /* a path: the caller is the bus */
		rui_strlcpy(path, svc, sizeof path);
		rui_strlcpy(bus, m->sender, sizeof bus);
	} else {
		const char *slash = strchr(svc, '/');

		rui_strlcpy(bus, svc, sizeof bus);
		if (slash) {
			bus[slash - svc] = '\0';
			rui_strlcpy(path, slash, sizeof path);
		}
	}
	if (!*bus || !(owner = bus_owner(bus)) || !valid_path(path)) {
		bus_error(c, m, "org.freedesktop.DBus.Error.InvalidArgs",
		    "no such item");
		return;
	}
	bus_reply(c, m, "", NULL);
	for (i = 0; i < MAX_ITEMS; i++)        /* registered again: refresh */
		if (items[i].id && !strcmp(items[i].owner, owner) &&
		    !strcmp(items[i].path, path))
			it = &items[i];
	if (!it) {
		for (i = 0; i < MAX_ITEMS && items[i].id; i++)
			;
		if (i == MAX_ITEMS)
			return;
		it = &items[i];
		memset(it, 0, sizeof *it);
		it->id = next_id++;
		rui_strlcpy(it->owner, owner, sizeof it->owner);
		rui_strlcpy(it->path, path, sizeof it->path);
		{
			char *s = rui_strdupf("%s%s", owner, path);

			watcher_signal("StatusNotifierItemRegistered", s);
			free(s);
		}
	}
	fetch(it);
}

static void
watcher_fn(Conn *c, DMsg *m)
{
	int i;

	if (m->type == DM_RETURN || m->type == DM_ERROR) {
		for (i = 0; i < MAX_PENDING; i++) {
			Pending p = pend[i];
			Item *it;

			if (!p.serial || p.serial != m->reply_serial)
				continue;
			pend[i].serial = 0;
			it = item_by_id(p.item);
			if (p.kind == P_PROPS && it && m->type == DM_RETURN)
				got_props(it, m);
			else if (p.kind == P_MENU)
				got_menu(p.reply_id, m);
			return;
		}
		return;
	}
	if (m->type == DM_SIGNAL) {
		if (m->iface && !strcmp(m->iface, "org.freedesktop.DBus") &&
		    !strcmp(m->member, "NameOwnerChanged") && !strcmp(m->sig, "sss")) {
			DRd r;
			const char *name, *old, *now;

			dr_init(&r, m->body, m->body_len, m->big);
			name = dr_str(&r);
			old = dr_str(&r);
			now = dr_str(&r);
			if (!r.err && name[0] == ':' && *old && !*now)
				for (i = 0; i < MAX_ITEMS; i++)
					if (items[i].id && !strcmp(items[i].owner, name))
						item_remove(&items[i]);
		} else if (m->iface && !strcmp(m->iface, IIFACE) && m->sender) {
			for (i = 0; i < MAX_ITEMS; i++)
				if (items[i].id && !strcmp(items[i].owner, m->sender) &&
				    (!m->path || !strcmp(items[i].path, m->path)))
					fetch(&items[i]);
		}
		return;
	}
	if (m->member && !strcmp(m->member, "Introspect")) {
		DBuf b;

		db_init(&b, 0);
		db_str(&b, watcher_xml);
		bus_reply(c, m, "s", &b);
		db_free(&b);
	} else if (m->member && !strcmp(m->member, "Ping")) {
		bus_reply(c, m, "", NULL);
	} else if (m->member && !strcmp(m->member, "RegisterStatusNotifierItem")) {
		register_item(c, m);
	} else if (m->member && !strcmp(m->member, "RegisterStatusNotifierHost")) {
		bus_reply(c, m, "", NULL);
		watcher_signal("StatusNotifierHostRegistered", NULL);
	} else if (m->member && !strcmp(m->member, "Get") &&
	    !strcmp(m->sig, "ss")) {
		DRd r;
		DBuf b;
		const char *prop;

		dr_init(&r, m->body, m->body_len, m->big);
		dr_str(&r);
		prop = dr_str(&r);
		db_init(&b, 0);
		prop_value(&b, prop);
		bus_reply(c, m, "v", &b);
		db_free(&b);
	} else if (m->member && !strcmp(m->member, "GetAll")) {
		static const char *const props[] = { "RegisteredStatusNotifierItems",
			"IsStatusNotifierHostRegistered", "ProtocolVersion" };
		DBuf b;
		size_t mark, k;

		db_init(&b, 0);
		mark = db_array_begin(&b, 8);
		for (k = 0; k < 3; k++) {
			db_pad(&b, 8);
			db_str(&b, props[k]);
			prop_value(&b, props[k]);
		}
		db_array_end(&b, mark);
		bus_reply(c, m, "a{sv}", &b);
		db_free(&b);
	} else {
		bus_error(c, m, "org.freedesktop.DBus.Error.UnknownMethod",
		    "no such method");
	}
}

/* ------------------------------------------------ calls from the panel */

int
sni_bus_call(const RuiBusMsg *m)
{
	char *f[4] = { "", "", "", "" }, *args;
	Item *it;
	DBuf b;
	int i, nf;

	if (strcmp(m->kind, "call") || strcmp(m->service, "sni"))
		return 0;
	if (!watcher) {
		rui_bus_reply(m->id, 0, "no tray watcher");
		return 1;
	}
	if (!strcmp(m->name, "list")) {
		size_t len = 0, cap = 256;
		char *out = rui_malloc(cap);

		out[0] = '\0';
		for (i = 0; i < MAX_ITEMS; i++) {
			char *line;
			size_t l;

			if (!items[i].id)
				continue;
			line = rui_strdupf("%s%u\t%s\t%s\t%s\t%s\t%d", len ? "\n" : "",
			    items[i].id, items[i].status, items[i].title, items[i].file,
			    *items[i].menu ? "menu" : "", items[i].item_is_menu);
			l = strlen(line);
			if (len + l + 1 > cap)
				out = rui_realloc(out, cap = (len + l + 1) * 2);
			memcpy(out + len, line, l + 1);
			len += l;
			free(line);
		}
		rui_bus_reply(m->id, 1, out);
		free(out);
		return 1;
	}
	args = rui_strdup(m->args);
	nf = rui_bus_fields(args, f, 4);
	it = nf ? item_by_id((unsigned)strtoul(f[0], NULL, 10)) : NULL;
	if (!it) {
		rui_bus_reply(m->id, 0, "no such item");
		free(args);
		return 1;
	}
	db_init(&b, 0);
	if (!strcmp(m->name, "activate") || !strcmp(m->name, "secondary") ||
	    !strcmp(m->name, "context")) {
		db_i32(&b, atoi(f[1]));
		db_i32(&b, atoi(f[2]));
		call(it->owner, it->path, IIFACE, m->name[0] == 'a' ? "Activate" :
		    m->name[0] == 's' ? "SecondaryActivate" : "ContextMenu", "ii", &b,
		    1, 0, 0, NULL);
		rui_bus_reply(m->id, 1, "");
	} else if (!strcmp(m->name, "scroll")) {
		db_i32(&b, atoi(f[1]));
		db_str(&b, "vertical");
		call(it->owner, it->path, IIFACE, "Scroll", "is", &b, 1, 0, 0, NULL);
		rui_bus_reply(m->id, 1, "");
	} else if (!strcmp(m->name, "menu")) {
		if (!*it->menu) {
			rui_bus_reply(m->id, 0, "no menu");
		} else {
			DBuf a;
			size_t mark;

			/* let it fill the menu in, then ask for all of it */
			db_init(&a, 0);
			db_i32(&a, 0);
			call(it->owner, it->menu, MIFACE, "AboutToShow", "i", &a, 1, 0, 0,
			    NULL);
			db_free(&a);
			db_i32(&b, 0);
			db_i32(&b, -1);
			mark = db_array_begin(&b, 4);
			db_array_end(&b, mark);
			call(it->owner, it->menu, MIFACE, "GetLayout", "iias", &b, 0,
			    P_MENU, it->id, m->id);
		}
	} else if (!strcmp(m->name, "click")) {
		db_i32(&b, atoi(f[1]));
		db_str(&b, "clicked");
		db_sig(&b, "i");
		db_i32(&b, 0);
		db_u32(&b, (uint32_t)time(NULL));
		call(it->owner, it->menu, MIFACE, "Event", "isvu", &b, 1, 0, 0, NULL);
		rui_bus_reply(m->id, 1, "");
	} else {
		rui_bus_reply(m->id, 0, "no such method");
	}
	db_free(&b);
	free(args);
	return 1;
}

void
sni_init(void)
{
	char *bus = rui_bus_path(), *slash = strrchr(bus, '/');

	if (slash)
		*slash = '\0';
	snprintf(icon_dir, sizeof icon_dir, "%s/sni-%ld", slash ? bus : "/tmp",
	    (long)getpid());
	free(bus);
	mkdir(icon_dir, 0700);
	watcher = bus_builtin(watcher_fn);
	if (bus_own(watcher, WIFACE) < 0) {
		watcher = NULL;                    /* someone else is the watcher */
		rmdir(icon_dir);
		return;
	}
	bus_add_match(watcher, "type='signal',sender='org.freedesktop.DBus',"
	    "interface='org.freedesktop.DBus',member='NameOwnerChanged'");
	bus_add_match(watcher, "type='signal',interface='" IIFACE "'");
	rui_bus_claim("sni");
	rui_bus_emit("sni.reset", "");
}

/* removes the icon files on exit */
void
sni_shutdown(void)
{
	int i;

	for (i = 0; i < MAX_ITEMS; i++)
		if (items[i].id && *items[i].file &&
		    !strncmp(items[i].file, icon_dir, strlen(icon_dir)))
			unlink(items[i].file);
	if (*icon_dir)
		rmdir(icon_dir);
}
