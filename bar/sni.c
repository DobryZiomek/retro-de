/*
 * retro-bar: tray icons of StatusNotifierItem programs, which retro-dbus
 * watches and announces on retro-bus (see dbus/sni.c).  They sit in the
 * tray after the XEMBED icons and are drawn by the panel itself.
 *
 *   left click     the program's own action (its menu, for ItemIsMenu)
 *   right click    its menu (com.canonical.dbusmenu), else ContextMenu
 *   middle click   SecondaryActivate          wheel   Scroll
 *
 * Items that call themselves Passive are not shown.
 */
#include "bar.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SNI 32

typedef struct Sni {
	unsigned id;
	char status[24], title[128], file[600];
	int has_menu, is_menu;
	Image *img;
	int img_size;
} Sni;

static Sni sni[MAX_SNI];
static int nsni;

static void
sni_free(Sni *s)
{
	image_free(s->img);
	memset(s, 0, sizeof *s);
}

static Sni *
find(unsigned id)
{
	int i;

	for (i = 0; i < nsni; i++)
		if (sni[i].id == id)
			return &sni[i];
	return NULL;
}

static int
shown(const Sni *s)
{
	return strcmp(s->status, "Passive") != 0;
}

/* "ID STATUS TITLE FILE MENU ISMENU" */
static void
update(char *args)
{
	char *f[6] = { "", "", "", "", "", "" };
	unsigned id;
	Sni *s;

	if (rui_bus_fields(args, f, 6) < 4 || !(id = (unsigned)strtoul(f[0],
	    NULL, 10)))
		return;
	if (!(s = find(id))) {
		if (nsni == MAX_SNI)
			return;
		s = &sni[nsni++];
		memset(s, 0, sizeof *s);
		s->id = id;
	}
	rui_strlcpy(s->status, f[1], sizeof s->status);
	rui_strlcpy(s->title, f[2], sizeof s->title);
	if (strcmp(s->file, f[3])) {           /* a new picture */
		rui_strlcpy(s->file, f[3], sizeof s->file);
		image_free(s->img);
		s->img = NULL;
		s->img_size = 0;
	}
	s->has_menu = !strcmp(f[4], "menu");
	s->is_menu = atoi(f[5]);
	bar.dirty = 1;
}

static void
reload(void)
{
	char *ans, *line, *save = NULL;
	int ok = 0, i;

	for (i = 0; i < nsni; i++)
		sni_free(&sni[i]);
	nsni = 0;
	bar.dirty = 1;
	if (rui_bus_fd() < 0 ||
	    !(ans = rui_bus_call("sni", "list", "", 1000, &ok)))
		return;
	if (ok)
		for (line = strtok_r(ans, "\n", &save); line;
		    line = strtok_r(NULL, "\n", &save))
			update(line);
	free(ans);
}

void
sni_bar_init(void)
{
	rui_bus_listen("sni.*");
	rui_bus_listen("bus.join");
	reload();
}

void
sni_bar_event(const RuiBusMsg *m)
{
	if (!strcmp(m->name, "sni.item")) {
		update(m->args);
	} else if (!strcmp(m->name, "sni.remove")) {
		unsigned id = (unsigned)strtoul(m->args, NULL, 10);
		int i;

		for (i = 0; i < nsni; i++) {
			if (sni[i].id != id)
				continue;
			sni_free(&sni[i]);
			memmove(&sni[i], &sni[i + 1], (size_t)(nsni - i - 1) *
			    sizeof sni[0]);
			nsni--;
			bar.dirty = 1;
			break;
		}
	} else if (!strcmp(m->name, "sni.reset") ||
	    (!strcmp(m->name, "bus.join") && !strcmp(m->args, "sni"))) {
		reload();
	}
}

int
sni_count(void)
{
	int i, n = 0;

	for (i = 0; i < nsni; i++)
		n += shown(&sni[i]);
	return n;
}

static Sni *
nth_shown(int k)
{
	int i;

	for (i = 0; i < nsni; i++)
		if (shown(&sni[i]) && k-- == 0)
			return &sni[i];
	return NULL;
}

/* draws the shown items from slot `first` on, slots of sz pixels */
void
sni_draw(RuiSurf *s, int first, int sz)
{
	int k, y = bar.r_tray.y + (bar.r_tray.h - sz) / 2;

	for (k = 0; k < sni_count(); k++) {
		Sni *it = nth_shown(k);
		int x = bar.r_tray.x + 2 + (first + k) * (sz + 2);

		if (!it->img && it->file[0] && it->img_size != sz) {
			it->img = image_load_size(bar.app, it->file, sz);
			it->img_size = sz;             /* do not retry a bad file */
		}
		if (it->img)
			image_draw(bar.app, it->img, s->buf, x + (sz - it->img->w) / 2,
			    y + (sz - it->img->h) / 2);
		else
			rui_bevel(s, x + 2, y + 2, sz - 4, sz - 4, RUI_RAISED_THIN);
		if (!strcmp(it->status, "NeedsAttention"))
			rui_fill(s, x + sz - 5, y + 1, 4, 4, RUI_C_ALERT);
	}
}

/* the item's menu, built from the lines "DEPTH ID KIND FLAGS LABEL" */
static void
show_menu(const Sni *it, int x, int y)
{
	char args[32], *ans, *line, *save = NULL;
	RuiMenu *stack[17], *root;
	RuiMenuItem *last = NULL;
	const RuiMenuItem *chosen;
	int ok = 0, depth = 0;

	snprintf(args, sizeof args, "%u", it->id);
	if (!(ans = rui_bus_call("sni", "menu", args, 2000, &ok)) || !ok) {
		free(ans);
		return;
	}
	root = stack[0] = rui_menu_new();
	for (line = strtok_r(ans, "\n", &save); line;
	    line = strtok_r(NULL, "\n", &save)) {
		char *f[5] = { "", "", "", "", "" };
		int d;

		if (rui_bus_fields(line, f, 5) < 5)
			continue;
		d = atoi(f[0]);
		if (d < 0 || d > 15)
			continue;
		if (d > depth && last && last->sub)    /* into the submenu */
			stack[++depth] = last->sub;
		while (d < depth)
			depth--;
		if (d != depth)
			continue;
		if (!strcmp(f[2], "sep")) {
			rui_menu_add_sep(stack[depth]);
			last = NULL;
		} else if (!strcmp(f[2], "sub")) {
			last = rui_menu_add_sub(stack[depth], f[4], rui_menu_new());
		} else {
			last = rui_menu_add(stack[depth], f[4], NULL, atoi(f[1]));
		}
		if (last) {
			last->disabled = strchr(f[3], 'd') != NULL;
			last->checked = strchr(f[3], 'c') != NULL;
		}
	}
	free(ans);
	if (root->n) {
		chosen = rui_menu_popup(bar.app, root, x, bar.top ? bar.y + bar.h : y,
		    bar.top ? 0 : RUI_MENU_UPWARD);
		if (chosen && !chosen->sub && !chosen->separator) {
			snprintf(args, sizeof args, "%u\t%d", it->id, chosen->id);
			rui_bus_send("sni", "click", args);
		}
	}
	rui_menu_free(root);
}

/* a click on the k-th shown item */
void
sni_click(int k, XButtonEvent *e)
{
	Sni *it = nth_shown(k);
	char args[64];

	if (!it)
		return;
	snprintf(args, sizeof args, "%u\t%d\t%d", it->id, e->x_root,
	    bar.top ? bar.y + bar.h : bar.y);
	switch (e->button) {
	case Button1:
		if (it->is_menu && it->has_menu)
			show_menu(it, e->x_root, bar.y);
		else
			rui_bus_send("sni", "activate", args);
		break;
	case Button2:
		rui_bus_send("sni", "secondary", args);
		break;
	case Button3:
		if (it->has_menu)
			show_menu(it, e->x_root, bar.y);
		else
			rui_bus_send("sni", "context", args);
		break;
	case Button4:
	case Button5:
		snprintf(args, sizeof args, "%u\t%d", it->id,
		    e->button == Button4 ? -120 : 120);
		rui_bus_send("sni", "scroll", args);
		break;
	default:
		break;
	}
}

/* the title of the item under slot k, for tooltips and tests */
const char *
sni_title(int k)
{
	Sni *it = nth_shown(k);

	return it ? it->title : NULL;
}

void
sni_shutdown_bar(void)
{
	int i;

	for (i = 0; i < nsni; i++)
		sni_free(&sni[i]);
	nsni = 0;
}
