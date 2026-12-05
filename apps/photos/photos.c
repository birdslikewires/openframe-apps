// SPDX-License-Identifier: GPL-3.0-or-later
// Photos for the OpenFrame: the owner's photos, kept in the OpenFrame's own storage
// (/media/internal), as albums by folder, with a thumbnail of each, shown full screen and
// swiped through; brought in from a USB stick, and copied out to one; and, as the screensaver,
// a slideshow, the photos crossfading one into the next, oldest first or shuffled.
//
//   photos                 the app
//   photos --screensaver   the slideshow, as the screensaver (the interface starts it so: its manifest's screensaver.args)
//   photos --shuffle       the slideshow in any order, not by date (its manifest's option.shuffle)
//
// Running as the app when the screensaver's due, it's told (SIGUSR1), shows the slideshow, and
// goes back to where it was when it's told that's over (SIGUSR2). It looks and moves as the
// interface's own screens do (its docs/design.md): the same colours, type, buttons and spacing,
// and the same scrolling, and it draws nothing while nothing moves.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "photos.h"
#include "qrcodegen.h"

#ifndef SHAREDIR
#define SHAREDIR "/usr/share/ofapp-photos"
#endif
#define C_WARN 0xf2b33d
#define C_PRESSED_BTN 0x2a6fa8 // the accent, darkened as a pressed button is
#define C_PRESSED_GREY 0x2b3743
#define C_DANGER 0xb3403a
#define C_PRESSED_DANGER 0x8c322d

char home_dir[256];
bool debug;
static bool shuffle_on, started_as_saver;
static int wake_fd = -1; // the worker's and the jobs' way of waking the loop

uint64_t now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static double ease_out(double t) { t = t < 0 ? 0 : t > 1 ? 1 : t; return 1 - (1 - t) * (1 - t) * (1 - t); }
static double ease_io(double t) { t = t < 0 ? 0 : t > 1 ? 1 : t; return t * t * (3 - 2 * t); }

/* ---- layout (Sprite's: content from 36 px in, a back button 176 x 48 at 16, 16; buttons 48 tall) ---- */

#define MARGIN 36
#define HEAD_Y 16
#define HEAD_H 48
#define TOP 84      // content starts here, 20 below the header
#define CLIP_TOP 72 // scrolled content shows below this
#define GAP 12      // between thumbnails: 5 of 136 across 728
#define COLS 5
#define ALBUM_ROW 196 // an album: its cover, name and count, and room below
#define PHOTO_ROW (THUMB + GAP)
#define BACK_X 16
#define BACK_W 176
#define BTN_H 48
#define BTN_PAD 24
#define BTN_MIN 160
#define ROW_H 48
#define ROW_GAP 12

/* ---- screens ---- */

enum { S_ALBUMS, S_ALBUM, S_VIEW, S_PICK, S_IMPORT, S_EXPORT, S_REMOTE };
static int screen = S_ALBUMS;
static bool need_frame = true;

// the album open (-1: All photos), and its photos
static char album_name[256];
static int album_sel = -2; // -2: none open
static int *grid;
static int grid_n;

static void redraw(void) { need_frame = true; }

// Choosing photos in an album, to delete them: by key, which a scan keeps
static bool choosing;
static uint64_t *chosen;
static int n_chosen, cap_chosen;
static bool is_chosen(uint64_t k) { for (int i = 0; i < n_chosen; i++) if (chosen[i] == k) return true; return false; }
static void choose_toggle(uint64_t k) {
	for (int i = 0; i < n_chosen; i++) if (chosen[i] == k) { chosen[i] = chosen[--n_chosen]; return; }
	if (n_chosen == cap_chosen) {
		int cap = cap_chosen ? cap_chosen * 2 : 64;
		uint64_t *nc = realloc(chosen, (size_t)cap * sizeof *nc);
		if (!nc) return;
		chosen = nc;
		cap_chosen = cap;
	}
	chosen[n_chosen++] = k;
}

// The PIN pad deleting asks for (stage 0), or chooses one with (1, then 2 to make sure)
static struct {
	bool on;
	int stage, nd, wrong;
	char d[5], first[5], msg[120];
	uint64_t *keys;
	int n;
	uint64_t paused_till;
} dlg;

/* ---- scrolling, as the interface does it ---- */

struct scroller {
	double pos, max;
	struct { double from, to; uint64_t t0; int ms; bool on; } anim;
};
static struct scroller sc[7]; // one a screen

static double sc_pos(struct scroller *s) {
	if (!s->anim.on) return s->pos;
	uint64_t t = now_ms() - s->anim.t0;
	if (t >= (uint64_t)s->anim.ms) { s->anim.on = false; s->pos = s->anim.to; return s->pos; }
	s->pos = s->anim.from + (s->anim.to - s->anim.from) * ease_out((double)t / s->anim.ms);
	return s->pos;
}
static void sc_anim(struct scroller *s, double to, int ms) {
	s->anim.from = s->pos;
	s->anim.to = to;
	s->anim.t0 = now_ms();
	s->anim.ms = ms;
	s->anim.on = true;
	redraw();
}
static void sc_limit(struct scroller *s, double content_h, double view_h) {
	s->max = content_h > view_h ? content_h - view_h : 0;
	if (!s->anim.on && s->pos > s->max) s->pos = s->max;
}

/* ---- what's touched: the targets the last frame drew ---- */

enum { T_NONE, T_BACK, T_ALBUM, T_PHOTO, T_IMPORT, T_EXPORT, T_PICK, T_DO_ALL, T_DO_ONE, T_TOGGLE, T_REMOTE, T_DISCONNECT, T_CHOOSE, T_CHOOSE_ALL, T_CHOOSE_END, T_DELETE, T_KEY, T_SCRIM };
struct target { int x, y, w, h, id, arg; };
static struct target targets[256];
static int n_targets;
static int pressed = -1; // index into targets

static void target(int x, int y, int w, int h, int id, int arg) {
	if (n_targets < 256 && h > 0) targets[n_targets++] = (struct target){ x, y, w, h, id, arg };
}
static int hit(double x, double y) {
	for (int i = n_targets - 1; i >= 0; i--) {
		struct target *t = &targets[i];
		if (x >= t->x && x < t->x + t->w && y >= t->y && y < t->y + t->h) return i;
	}
	return -1;
}
static bool is_pressed(int id, int arg) { return pressed >= 0 && pressed < n_targets && targets[pressed].id == id && targets[pressed].arg == arg; }

/* ---- drawing pieces ---- */

static int radius(int shorter) { int r = (int)(shorter * 0.2045 + 0.5); return r > 18 ? 18 : r; }

static int button_w(const char *label) {
	int w = text_width(F20, label) + 2 * BTN_PAD;
	return w < BTN_MIN ? BTN_MIN : w;
}
// role: 0 main (accent), 1 other (grey), 2 deleting (red); returns its width
static int button(uint32_t *fb, int x, int y, const char *label, int role, int id, int arg) {
	int w = button_w(label);
	bool p = is_pressed(id, arg);
	uint32_t c = role == 0 ? (p ? C_PRESSED_BTN : C_ACCENT) : role == 2 ? (p ? C_PRESSED_DANGER : C_DANGER) : (p ? C_PRESSED_GREY : C_GREY);
	fill_round(fb, x, y, w, BTN_H, radius(BTN_H), c, 255);
	text(fb, F20, label, x + (w - text_width(F20, label)) / 2, y + BTN_H / 2, C_TEXT, 0, 0, H);
	target(x, y, w, BTN_H, id, arg);
	return w;
}
static void back_button(uint32_t *fb, const char *label) {
	bool p = is_pressed(T_BACK, 0);
	fill_round(fb, BACK_X, HEAD_Y, BACK_W, BTN_H, radius(BTN_H), p ? C_PRESSED_BTN : C_ACCENT, 255);
	char ic[8] = { 0 };
	uint32_t cp = icon_cp("chevron-left");
	if (cp) { // (as UTF-8)
		ic[0] = (char)(0xe0 | cp >> 12); ic[1] = (char)(0x80 | (cp >> 6 & 0x3f)); ic[2] = (char)(0x80 | (cp & 0x3f));
		text(fb, ICON24, ic, BACK_X + 10, HEAD_Y + BTN_H / 2, C_TEXT, 0, 0, H);
	}
	text(fb, F20, label, BACK_X + (BACK_W - text_width(F20, label)) / 2 + 8, HEAD_Y + BTN_H / 2, C_TEXT, BACK_W - 48, 0, H);
	target(0, 0, BACK_X + BACK_W + 8, HEAD_Y + BTN_H + 8, T_BACK, 0);
}
static void icon(uint32_t *fb, int font, const char *name, int x, int cy, uint32_t c) {
	uint32_t cp = icon_cp(name);
	if (!cp) return;
	char ic[5] = { 0 };
	if (cp < 0x10000) { ic[0] = (char)(0xe0 | cp >> 12); ic[1] = (char)(0x80 | (cp >> 6 & 0x3f)); ic[2] = (char)(0x80 | (cp & 0x3f)); }
	else { ic[0] = (char)(0xf0 | cp >> 18); ic[1] = (char)(0x80 | (cp >> 12 & 0x3f)); ic[2] = (char)(0x80 | (cp >> 6 & 0x3f)); ic[3] = (char)(0x80 | (cp & 0x3f)); }
	text(fb, font, ic, x, cy, c, 0, 0, H);
}
static void heading(uint32_t *fb, const char *s, int y) { text(fb, F14, s, MARGIN, y + 7, C_DIM, 0, CLIP_TOP, H); }

// A thumbnail at x,y (clipped to the scrolled area), or its place while it's made
static void thumb_at(uint32_t *fb, int i, int x, int y) {
	if (y + THUMB <= CLIP_TOP || y >= H) return;
	const struct img *t = thumb_get(i);
	if (t) blit(fb, t, x, y, CLIP_TOP, H);
	else {
		int y0 = y < CLIP_TOP ? CLIP_TOP : y;
		fill(fb, x, y0, THUMB, y + THUMB - y0, C_EMPTY);
		if (thumb_failed(i) && y + THUMB / 2 > CLIP_TOP + 20) icon(fb, ICON24, "image-off", x + THUMB / 2 - 12, y + THUMB / 2, C_DIM);
	}
}

/* ---- USB sticks, and the job ---- */

static struct stick sticks[8];
static int n_sticks;
static int stick_sel = -1;      // the stick import or export is with
static int pick_for = S_IMPORT; // what choosing a stick leads to
static struct source *sources;
static int n_sources;
static struct job job;
static bool job_on;             // started, and its screen not left since
static int job_kind;            // S_IMPORT or S_EXPORT
static uint64_t rescan_at;      // a scan due (after a change in the folders), unless a job runs

static void sticks_update(void) {
	n_sticks = sticks_list(sticks, 8);
	if (stick_sel >= n_sticks) stick_sel = -1;
}

static void sources_load(void) {
	free(sources);
	sources = NULL;
	n_sources = stick_sel >= 0 ? stick_sources(sticks[stick_sel].path, sticks[stick_sel].name, &sources) : 0;
}

/* ---- the slideshow: as the screensaver, or told it is ---- */

#define SS_FIRST_MS 650  // black, then the first photo fades in, once the interface's own black has gone
#define SS_FADE_IN_MS 1000
#define SS_HOLD_MS 8000
#define SS_CROSS_MS 1500

static bool saver;               // showing the slideshow
static int saver_was;            // the screen to go back to (told)
static int *ss_order, ss_n, ss_at;
static struct img ss_a, ss_b;    // full-screen canvases: the one showing, and the next
static bool ss_have_a, ss_have_b, ss_b_asked;
static uint64_t ss_t0;           // the phase's start
static int ss_phase;             // 0 black, 1 fading in, 2 holding, 3 crossfading

static void canvas_from(struct img *c, struct img *pic) { // pic centred on black, full screen
	if (!c->px) { c->px = malloc((size_t)W * H * 4); c->w = W; c->h = H; }
	if (!c->px) return;
	memset(c->px, 0, (size_t)W * H * 4);
	if (pic && pic->px) {
		int x = (W - pic->w) / 2, y = (H - pic->h) / 2;
		for (int r = 0; r < pic->h; r++) memcpy(c->px + (size_t)(y + r) * W + x, pic->px + (size_t)r * pic->w, (size_t)pic->w * 4);
	}
}

static void ss_save_place(int i) {
	char p[300], t[310];
	snprintf(p, sizeof p, "%s/slideshow.txt", home_dir);
	snprintf(t, sizeof t, "%s.new", p);
	FILE *f = fopen(t, "we");
	if (!f) return;
	fprintf(f, "%016llx\n", (unsigned long long)lib.photos[i].key);
	if (fclose(f) == 0) rename(t, p);
}
static uint64_t ss_load_place(void) {
	char p[300];
	unsigned long long k = 0;
	snprintf(p, sizeof p, "%s/slideshow.txt", home_dir);
	FILE *f = fopen(p, "re");
	if (f) { if (fscanf(f, "%llx", &k) != 1) k = 0; fclose(f); }
	return k;
}

static void ss_build(void) {
	free(ss_order);
	ss_n = lib_album_photos(-1, &ss_order);
	if (shuffle_on) {
		srand((unsigned)time(NULL) ^ (unsigned)getpid());
		for (int i = ss_n - 1; i > 0; i--) { int j = rand() % (i + 1), t = ss_order[i]; ss_order[i] = ss_order[j]; ss_order[j] = t; }
		ss_at = 0;
	} else { // on from where it was last time, so it isn't the same few photos every evening
		uint64_t k = ss_load_place();
		ss_at = 0;
		for (int i = 0; i < ss_n; i++) if (lib.photos[ss_order[i]].key == k) { ss_at = (i + 1) % ss_n; break; }
	}
}

static int ss_next_index(void) { return ss_n ? ss_order[(ss_at + 1) % ss_n] : -1; }

static void saver_start(void) {
	saver = true;
	lib_set_background(false);
	ss_build();
	img_free(&ss_a);
	img_free(&ss_b);
	ss_have_a = ss_have_b = ss_b_asked = false;
	ss_phase = 0;
	ss_t0 = now_ms();
	if (ss_n) full_want(ss_order[ss_at]);
	redraw();
}
static void saver_stop(void) {
	saver = false;
	lib_set_background(true);
	img_free(&ss_a);
	img_free(&ss_b);
	free(ss_order);
	ss_order = NULL;
	ss_n = 0;
	redraw();
}

// What the slideshow waits for: the ms till its next step, -1 for nothing but a decode
static int ss_tick(void) {
	if (!ss_n) return -1;
	uint64_t now = now_ms(), t = now - ss_t0;
	struct img pic;
	switch (ss_phase) {
	case 0: // black, till the first's decoded and the moment's come
		if (!ss_have_a && full_take(ss_order[ss_at], &pic)) {
			if (!pic.px) { // (not a picture after all: the next)
				ss_at = (ss_at + 1) % ss_n;
				if (ss_at == 0) { ss_n = 0; return -1; }
				full_want(ss_order[ss_at]);
				return -1;
			}
			canvas_from(&ss_a, &pic);
			img_free(&pic);
			ss_have_a = true;
			ss_save_place(ss_order[ss_at]);
		}
		if (!ss_have_a) return -1;
		if (t < SS_FIRST_MS) return (int)(SS_FIRST_MS - t);
		ss_phase = 1;
		ss_t0 = now;
		redraw();
		return 0;
	case 1:
		if (t >= SS_FADE_IN_MS) { ss_phase = 2; ss_t0 = now; redraw(); }
		else redraw();
		return 0;
	case 2:
		if (!ss_b_asked && ss_n > 1) { full_want(ss_next_index()); ss_b_asked = true; }
		if (ss_b_asked && !ss_have_b && full_take(ss_next_index(), &pic)) {
			if (!pic.px) { // skipped
				ss_at = (ss_at + 1) % ss_n;
				ss_b_asked = false;
				return 0;
			}
			canvas_from(&ss_b, &pic);
			img_free(&pic);
			ss_have_b = true;
		}
		if (t < SS_HOLD_MS) return (int)(SS_HOLD_MS - t);
		if (!ss_have_b) return ss_n > 1 ? -1 : -1;
		ss_phase = 3;
		ss_t0 = now;
		redraw();
		return 0;
	case 3:
		if (t >= SS_CROSS_MS) {
			struct img x = ss_a;
			ss_a = ss_b;
			ss_b = x;
			ss_have_b = ss_b_asked = false;
			ss_at = (ss_at + 1) % ss_n;
			ss_save_place(ss_order[ss_at]);
			ss_phase = 2;
			ss_t0 = now;
		}
		redraw();
		return 0;
	}
	return -1;
}

static void draw_saver(uint32_t *fb) {
	uint64_t t = now_ms() - ss_t0;
	if (!ss_n) {
		memset(fb, 0, (size_t)W * H * 4);
		if (!started_as_saver) text(fb, F20, "Photos you add will show here.", (W - text_width(F20, "Photos you add will show here.")) / 2, H / 2, 0x3a444e, 0, 0, H);
		return;
	}
	switch (ss_phase) {
	case 0: memset(fb, 0, (size_t)W * H * 4); break;
	case 1: blit_fade(fb, NULL, &ss_a, (int)(256 * ease_io((double)t / SS_FADE_IN_MS))); break;
	case 2: memcpy(fb, ss_a.px, (size_t)W * H * 4); break;
	case 3: blit_fade(fb, &ss_a, &ss_b, (int)(256 * ease_io((double)t / SS_CROSS_MS))); break;
	}
}
static bool saver_moving(void) { return saver && (ss_phase == 1 || ss_phase == 3); }

/* ---- the viewer: one photo full screen, swiped through ---- */

static int view_at;               // in grid
static struct { int i; uint64_t key; struct img img; bool here; } vslot[3]; // the one before, this, the one after (by key, which a scan keeps)
static bool overlay = true;       // the back button and its date over it
static double view_dx;            // dragged sideways
static struct { double from, to; uint64_t t0; int ms; bool on; int then; } vanim; // then: -1, 0 or 1, the photo it ends on

static void view_fill(void) {
	for (int k = 0; k < 3; k++) {
		int g = view_at - 1 + k;
		int i = g >= 0 && g < grid_n ? grid[g] : -1;
		uint64_t key = i >= 0 ? lib.photos[i].key : 0;
		if (vslot[k].key != key || i < 0) { img_free(&vslot[k].img); vslot[k].here = false; vslot[k].key = key; }
		vslot[k].i = i;
	}
	static const int order[3] = { 1, 2, 0 }; // (the one showing first)
	for (int o = 0; o < 3; o++)
		if (vslot[order[o]].i >= 0 && !vslot[order[o]].here) full_want(vslot[order[o]].i);
}
static void view_collect(void) {
	for (int k = 0; k < 3; k++)
		if (vslot[k].i >= 0 && !vslot[k].here && full_take(vslot[k].i, &vslot[k].img)) { vslot[k].here = true; redraw(); }
}
static void view_open(int g) {
	view_at = g;
	for (int k = 0; k < 3; k++) { img_free(&vslot[k].img); vslot[k].here = false; vslot[k].i = -1; vslot[k].key = 0; }
	view_dx = 0;
	vanim.on = false;
	overlay = true;
	screen = S_VIEW;
	view_fill();
	redraw();
}
static void view_shift(int d) { // to the next (1) or the one before (-1)
	if (d > 0) {
		img_free(&vslot[0].img);
		vslot[0] = vslot[1];
		vslot[1] = vslot[2];
		memset(&vslot[2], 0, sizeof vslot[2]);
		vslot[2].i = -1;
	} else {
		img_free(&vslot[2].img);
		vslot[2] = vslot[1];
		vslot[1] = vslot[0];
		memset(&vslot[0], 0, sizeof vslot[0]);
		vslot[0].i = -1;
	}
	view_at += d;
	view_fill();
}
static void view_close(void) {
	for (int k = 0; k < 3; k++) { img_free(&vslot[k].img); vslot[k].here = false; vslot[k].i = -1; vslot[k].key = 0; }
	screen = S_ALBUM;
	redraw();
}

static void draw_pic(uint32_t *fb, const struct img *im, int ox) {
	if (!im || !im->px) return;
	int x = ox + (W - im->w) / 2, y = (H - im->h) / 2;
	int x0 = x < 0 ? -x : 0, x1 = x + im->w > W ? W - x : im->w;
	if (x1 <= x0) return;
	for (int r = 0; r < im->h; r++) memcpy(fb + (size_t)(y + r) * W + x + x0, im->px + (size_t)r * im->w + x0, (size_t)(x1 - x0) * 4);
}

static double view_offset(void) {
	if (!vanim.on) return view_dx;
	uint64_t t = now_ms() - vanim.t0;
	if (t >= (uint64_t)vanim.ms) {
		vanim.on = false;
		view_dx = 0;
		if (vanim.then) view_shift(vanim.then);
		return 0;
	}
	return vanim.from + (vanim.to - vanim.from) * ease_out((double)t / vanim.ms);
}

static void date_text(time_t t, char *o, size_t n) {
	struct tm tm;
	gmtime_r(&t, &tm); // (EXIF's local time is kept as it reads)
	strftime(o, n, "%-d %B %Y", &tm);
}

static void draw_view(uint32_t *fb) {
	memset(fb, 0, (size_t)W * H * 4);
	double dx = view_offset();
	const int pitch = W + 24;
	draw_pic(fb, vslot[1].here ? &vslot[1].img : NULL, (int)dx);
	if (dx < 0 && vslot[2].here) draw_pic(fb, &vslot[2].img, (int)dx + pitch);
	if (dx > 0 && vslot[0].here) draw_pic(fb, &vslot[0].img, (int)dx - pitch);
	if (!vslot[1].here && vslot[1].i >= 0 && fabs(dx) < 1) icon(fb, ICON40, "image", W / 2 - 20, H / 2, 0x3a444e);
	if (vslot[1].here && !vslot[1].img.px && fabs(dx) < 1) { // (not a picture we can read)
		icon(fb, ICON40, "image-off", W / 2 - 20, H / 2 - 20, C_DIM);
		const char *t = "We can't show this photo.";
		text(fb, F20, t, (W - text_width(F20, t)) / 2, H / 2 + 30, C_DIM, 0, 0, H);
	}
	target(0, 0, W, H, T_TOGGLE, 0);
	if (overlay && !vanim.on && fabs(dx) < 1) {
		fill_round(fb, 0, 0, W, HEAD_Y + BTN_H + 16, 0, 0, 150);
		back_button(fb, album_sel >= 0 ? lib.albums[album_sel].name : "All photos");
		if (view_at >= 0 && view_at < grid_n) {
			char d[64];
			date_text(lib.photos[grid[view_at]].date, d, sizeof d);
			int dw = button_w("Delete");
			button(fb, W - MARGIN - dw, HEAD_Y, "Delete", 2, T_DELETE, 0);
			text_right(fb, F20, d, W - MARGIN - dw - 24, HEAD_Y + BTN_H / 2, C_TEXT);
		}
	}
}

/* ---- the albums ---- */

static void album_open(int a) {
	album_sel = a;
	snprintf(album_name, sizeof album_name, "%s", a >= 0 ? lib.albums[a].name : "");
	free(grid);
	grid_n = lib_album_photos(a, &grid);
	sc[S_ALBUM].pos = 0;
	sc[S_ALBUM].anim.on = false;
	screen = S_ALBUM;
	redraw();
}

// After a scan: the album that was open found again by name, and the photo shown by its key
static void after_scan(void) {
	uint64_t key = screen == S_VIEW && view_at >= 0 && view_at < grid_n ? lib.photos[grid[view_at]].key : 0;
	if (album_sel != -2) {
		int a = -1;
		if (album_name[0]) {
			a = -3;
			for (int k = 0; k < lib.n_albums; k++) if (!strcmp(lib.albums[k].name, album_name)) a = k;
		}
		if (a == -3) { // gone
			album_sel = -2;
			free(grid); grid = NULL; grid_n = 0;
			if (screen == S_ALBUM || screen == S_VIEW) { view_close(); screen = S_ALBUMS; }
		} else {
			album_sel = a;
			free(grid);
			grid_n = lib_album_photos(a, &grid);
		}
	}
	if (screen == S_VIEW) {
		int g = -1;
		for (int k = 0; k < grid_n; k++) if (lib.photos[grid[k]].key == key) g = k;
		if (g < 0) view_close();
		else { view_at = g; view_fill(); }
	}
	if (saver) { // the slideshow keeps going with the photos there now
		uint64_t k = ss_n && ss_order ? lib.photos[ss_order[ss_at]].key : 0;
		free(ss_order);
		ss_n = lib_album_photos(-1, &ss_order);
		ss_at = 0;
		for (int i = 0; i < ss_n; i++) if (lib.photos[ss_order[i]].key == k) ss_at = i;
		ss_b_asked = ss_have_b = false;
		img_free(&ss_b);
	}
	redraw();
}

static void rescan(void) {
	thumb_want_clear();
	lib_scan();
	lib_watch_start();
	after_scan();
}

static void draw_header_title(uint32_t *fb, const char *title, int x, int maxw) {
	text(fb, F28, title, x, HEAD_Y + BTN_H / 2, C_TEXT, maxw, 0, H);
}

static void draw_albums(uint32_t *fb) {
	struct scroller *s = &sc[S_ALBUMS];
	int tiles = lib.n ? lib.n_albums + 1 : 0;
	int rows = (tiles + COLS - 1) / COLS;
	sc_limit(s, rows * ALBUM_ROW, H - TOP);
	int off = (int)sc_pos(s);
	for (int k = 0; k < tiles; k++) {
		int a = k - 1; // -1: All photos, first
		int x = MARGIN + (k % COLS) * (THUMB + GAP), y = TOP + (k / COLS) * ALBUM_ROW - off;
		if (y > H || y + ALBUM_ROW < CLIP_TOP) continue;
		int cover = a < 0 ? (lib.n ? lib.by_date[lib.n - 1] : -1) : lib.albums[a].cover;
		thumb_at(fb, cover, x, y);
		if (is_pressed(T_ALBUM, a)) {
			int y0 = y < CLIP_TOP ? CLIP_TOP : y;
			fill_round(fb, x, y0, THUMB, y + THUMB - y0, 0, 0xffffff, 51);
		}
		char count[32];
		int n = a < 0 ? lib.n : lib.albums[a].count;
		snprintf(count, sizeof count, n == 1 ? "1 photo" : "%d photos", n);
		text(fb, F16, a < 0 ? "All photos" : lib.albums[a].name, x, y + THUMB + 18, C_TEXT, THUMB, CLIP_TOP, H);
		text(fb, F14, count, x, y + THUMB + 38, C_DIM, THUMB, CLIP_TOP, H);
		int ty = y < CLIP_TOP ? CLIP_TOP : y;
		target(x - GAP / 2, ty, THUMB + GAP, y + THUMB + 48 - ty, T_ALBUM, a);
	}
	// the header, over what's scrolled under it
	fill(fb, 0, 0, W, CLIP_TOP, C_BG);
	draw_header_title(fb, "Photos", MARGIN, 300);
	int right = W - MARGIN;
	if (!job_on) { // a phone or computer: an icon button
		bool p = is_pressed(T_REMOTE, 0);
		fill_round(fb, right - BTN_H, HEAD_Y, BTN_H, BTN_H, radius(BTN_H), p ? C_PRESSED_GREY : C_GREY, 255);
		icon(fb, ICON24, "monitor-smartphone", right - BTN_H + 12, HEAD_Y + BTN_H / 2, C_TEXT);
		target(right - BTN_H, HEAD_Y, BTN_H, BTN_H, T_REMOTE, 0);
		right -= BTN_H + 20;
	}
	if (n_sticks && !job_on) {
		int we = lib.n ? button_w("Export") : 0, wi = button_w("Import");
		if (we) { button(fb, right - we, HEAD_Y, "Export", 1, T_EXPORT, 0); right -= we + 20; }
		button(fb, right - wi, HEAD_Y, "Import", 1, T_IMPORT, 0);
	} else if (!job_on && lib.n) {
		text_right(fb, F14, "Plug in a USB stick to import or export photos.", right, HEAD_Y + BTN_H / 2, C_DIM);
	}
	if (!lib.n) { // nothing yet
		icon(fb, ICON40, "images", W / 2 - 20, 190, C_DIM);
		const char *t = "No photos yet";
		text(fb, F28, t, (W - text_width(F28, t)) / 2, 250, C_TEXT, 0, 0, H);
		const char *h = n_sticks ? "Tap Import to bring in the photos on the USB stick. Each folder on it becomes an album."
		                         : "Plug in a USB stick with photos on it, and we'll bring them in. Or send them from a phone or computer, with the button at the top right.";
		text_wrap_centred(fb, F20, h, (W - 560) / 2, 300, 560, 28, C_DIM);
	}
}

static void draw_album(uint32_t *fb) {
	struct scroller *s = &sc[S_ALBUM];
	int rows = (grid_n + COLS - 1) / COLS;
	sc_limit(s, rows * PHOTO_ROW + 8, H - TOP);
	int off = (int)sc_pos(s);
	int first = (off - (TOP - CLIP_TOP)) / PHOTO_ROW;
	if (first < 0) first = 0;
	for (int k = first * COLS; k < grid_n; k++) {
		int x = MARGIN + (k % COLS) * (THUMB + GAP), y = TOP + (k / COLS) * PHOTO_ROW - off;
		if (y >= H) break;
		thumb_at(fb, grid[k], x, y);
		if (choosing && y + THUMB > CLIP_TOP) { // a ring, filled once it's chosen
			bool on = is_chosen(lib.photos[grid[k]].key);
			if (on) { // and a frame
				fill(fb, x, y < CLIP_TOP ? CLIP_TOP : y, 4, y + THUMB - (y < CLIP_TOP ? CLIP_TOP : y), C_ACCENT);
				fill(fb, x + THUMB - 4, y < CLIP_TOP ? CLIP_TOP : y, 4, y + THUMB - (y < CLIP_TOP ? CLIP_TOP : y), C_ACCENT);
				if (y >= CLIP_TOP) fill(fb, x, y, THUMB, 4, C_ACCENT);
				fill(fb, x, y + THUMB - 4, THUMB, 4, C_ACCENT);
			}
			if (y + 6 >= CLIP_TOP) {
				fill_round(fb, x + THUMB - 34, y + 8, 26, 26, 13, 0xffffff, 255);
				fill_round(fb, x + THUMB - 32, y + 10, 22, 22, 11, on ? C_ACCENT : 0x202830, on ? 255 : 200);
				if (on) icon(fb, ICON24, "check", x + THUMB - 33, y + 21, 0xffffff);
			}
		}
		if (is_pressed(T_PHOTO, k)) {
			int y0 = y < CLIP_TOP ? CLIP_TOP : y;
			fill_round(fb, x, y0, THUMB, y + THUMB - y0, 0, 0xffffff, 51);
		}
		int ty = y < CLIP_TOP ? CLIP_TOP : y;
		if (y + THUMB > CLIP_TOP) target(x, ty, THUMB, y + THUMB - ty, T_PHOTO, k);
	}
	fill(fb, 0, 0, W, CLIP_TOP, C_BG);
	if (choosing) { // Cancel, how many, Choose all and Delete
		int cw = button(fb, BACK_X, HEAD_Y, "Cancel", 1, T_CHOOSE_END, 0);
		char t[32];
		snprintf(t, sizeof t, n_chosen == 1 ? "1 chosen" : "%d chosen", n_chosen);
		int dw = button_w("Delete"), aw = button_w("Choose all");
		draw_header_title(fb, t, BACK_X + cw + 20, W - MARGIN - dw - aw - 40 - (BACK_X + cw + 20));
		button(fb, W - MARGIN - dw - 20 - aw, HEAD_Y, "Choose all", 1, T_CHOOSE_ALL, 0);
		if (n_chosen) button(fb, W - MARGIN - dw, HEAD_Y, "Delete", 2, T_DELETE, 0);
		else fill_round(fb, W - MARGIN - dw, HEAD_Y, dw, BTN_H, radius(BTN_H), C_DANGER, 90), text(fb, F20, "Delete", W - MARGIN - dw + (dw - text_width(F20, "Delete")) / 2, HEAD_Y + BTN_H / 2, 0x8b97a3, 0, 0, H);
		return;
	}
	back_button(fb, "Photos");
	char count[32];
	snprintf(count, sizeof count, grid_n == 1 ? "1 photo" : "%d photos", grid_n);
	int cw = text_width(F16, count), bw = grid_n ? button_w("Choose") : 0;
	draw_header_title(fb, album_sel >= 0 ? lib.albums[album_sel].name : "All photos", BACK_X + BACK_W + 20, W - MARGIN - (BACK_X + BACK_W + 20) - cw - bw - 40);
	text_right(fb, F16, count, W - MARGIN - (bw ? bw + 20 : 0), HEAD_Y + BTN_H / 2, C_DIM);
	if (bw) button(fb, W - MARGIN - bw, HEAD_Y, "Choose", 1, T_CHOOSE, 0);
}

/* ---- choosing a stick, importing, exporting ---- */

static void draw_pick(uint32_t *fb) {
	back_button(fb, "Photos");
	draw_header_title(fb, "Which USB stick?", BACK_X + BACK_W + 20, 500);
	for (int k = 0; k < n_sticks; k++) {
		int y = TOP + k * (ROW_H + 4);
		if (is_pressed(T_PICK, k)) fill_round(fb, MARGIN - 12, y, W - 2 * MARGIN + 24, ROW_H, radius(ROW_H), 0xffffff, 51);
		icon(fb, ICON24, "usb", MARGIN, y + ROW_H / 2, C_TEXT);
		text(fb, F20, sticks[k].name, MARGIN + 40, y + ROW_H / 2, C_TEXT, W - 2 * MARGIN - 40, 0, H);
		target(MARGIN - 12, y, W - 2 * MARGIN + 24, ROW_H, T_PICK, k);
	}
}

static const char *job_error_text(int e, bool exporting) {
	switch (e) {
	case ERR_FULL: return "The OpenFrame is full. We stopped before it ran out of room.";
	case ERR_STICKFULL: return "The USB stick is full. We stopped before it ran out of room.";
	case ERR_GONE: return exporting ? "The USB stick was taken out before we'd finished. Some photos may not have been copied." : "The USB stick was taken out before we'd finished.";
	case ERR_BUSY: return "Another app is using the USB stick. Please try again in a moment.";
	case ERR_LOCKED: return "We can't write to this USB stick. If it has a lock switch, slide it off and try again.";
	case ERR_KIND: return "We can only copy onto USB sticks formatted as exFAT, FAT32 or NTFS.";
	case ERR_NOSERVICE: return "Copying to a USB stick needs the OpenFrame's latest update.";
	case ERR_REPLUG: return "Please take the USB stick out and put it back in, then try again.";
	default: return exporting ? "Something went wrong copying to the USB stick." : "Something went wrong copying the photos.";
	}
}

// The status of the job, or what's to do: a line, and a bar while it runs; returns where the rows start
static int draw_job_status(uint32_t *fb, int y, bool exporting) {
	char s[200];
	if (job_on && !job.finished) {
		if (job.state == JOB_FINISHING) snprintf(s, sizeof s, "Finishing. Please don't take the USB stick out yet.");
		else if (!job.total) snprintf(s, sizeof s, exporting ? "Getting ready..." : "Looking at the USB stick...");
		else snprintf(s, sizeof s, "%s... %d of %d", exporting ? "Exporting" : "Importing", job.done, job.total);
		text(fb, F20, s, MARGIN, y + 14, C_TEXT, W - 2 * MARGIN, 0, H);
		int bw = W - 2 * MARGIN;
		fill_round(fb, MARGIN, y + 40, bw, 8, 4, C_GREY, 255);
		int f = job.total ? (int)((long long)bw * job.done / job.total) : 0;
		if (job.state == JOB_FINISHING) f = bw;
		if (f >= 8) fill_round(fb, MARGIN, y + 40, f, 8, 4, C_ACCENT, 255);
		return -1;
	}
	if (job_on && job.finished) {
		if (job.error) {
			int lines = text_wrap(fb, F20, job_error_text(job.error, exporting), MARGIN, y + 14, W - 2 * MARGIN, 28, C_WARN, true);
			return y + 14 + lines * 28 + 8;
		}
		int here = job.done - job.copied;
		if (!job.copied && here) snprintf(s, sizeof s, "Every photo was there already, so there was nothing to copy.");
		else if (exporting && here) snprintf(s, sizeof s, "Exported %d photo%s, and %d %s there already. You can take the USB stick out now.", job.copied, job.copied == 1 ? "" : "s", here, here == 1 ? "was" : "were");
		else if (exporting) snprintf(s, sizeof s, "Exported %d photo%s. You can take the USB stick out now.", job.copied, job.copied == 1 ? "" : "s");
		else if (here) snprintf(s, sizeof s, "Imported %d photo%s. %d %s there already.", job.copied, job.copied == 1 ? "" : "s", here, here == 1 ? "was" : "were");
		else snprintf(s, sizeof s, "Imported %d photo%s.", job.copied, job.copied == 1 ? "" : "s");
		int lines = text_wrap(fb, F20, s, MARGIN, y + 14, W - 2 * MARGIN, 28, C_TEXT, true);
		return y + 14 + lines * 28 + 8;
	}
	return y;
}

// The header of a stick's screen, over what's scrolled under it (no back button while a job runs)
static void stick_header(uint32_t *fb, const char *verb, bool running) {
	fill(fb, 0, 0, W, CLIP_TOP, C_BG);
	char t[300];
	snprintf(t, sizeof t, "%s %s", verb, stick_sel >= 0 ? sticks[stick_sel].name : "USB stick");
	if (running) draw_header_title(fb, t, MARGIN, W - 2 * MARGIN);
	else {
		back_button(fb, "Photos");
		draw_header_title(fb, t, BACK_X + BACK_W + 20, W - MARGIN - (BACK_X + BACK_W + 20));
	}
}

// A row: its name, its count, and its button
static void source_row(uint32_t *fb, int y, const char *name, int n, const char *verb, int arg) {
	char c[32];
	snprintf(c, sizeof c, n == 1 ? "1 photo" : "%d photos", n);
	int bw = button_w(verb);
	text(fb, F20, name, MARGIN, y + ROW_H / 2, C_TEXT, W - 2 * MARGIN - bw - 140, CLIP_TOP, H);
	text_right(fb, F16, c, W - MARGIN - bw - 20, y + ROW_H / 2, C_DIM);
	button(fb, W - MARGIN - bw, y, verb, 1, T_DO_ONE, arg);
}

static void draw_import(uint32_t *fb) {
	bool running = job_on && !job.finished;
	struct scroller *s = &sc[S_IMPORT];
	int off = running ? 0 : (int)sc_pos(s);
	int y = draw_job_status(fb, TOP - off, false);
	if (y >= 0 && !n_sources) {
		text_wrap(fb, F20, "There are no photos on this USB stick that we can show. We can show JPEG and PNG pictures.", MARGIN, y + 14, W - 2 * MARGIN, 28, C_DIM, true);
	} else if (y >= 0) {
		int total = 0;
		for (int k = 0; k < n_sources; k++) total += sources[k].count;
		int cy = y;
		text_wrap(fb, F16, "Each folder becomes an album. Photos already on the OpenFrame are left out.", MARGIN, cy + 10, W - 2 * MARGIN, 22, C_DIM, true);
		cy += 32;
		char all[64];
		snprintf(all, sizeof all, total == 1 ? "Import 1 photo" : "Import all %d photos", total);
		button(fb, MARGIN, cy, all, 0, T_DO_ALL, 0);
		cy += BTN_H + 28;
		heading(fb, "FOLDERS ON THE USB STICK", cy);
		cy += 14 + ROW_GAP;
		for (int k = 0; k < n_sources; k++, cy += ROW_H + ROW_GAP)
			if (cy + ROW_H > CLIP_TOP && cy < H) source_row(fb, cy, sources[k].loose ? "Photos in no album" : sources[k].name, sources[k].count, "Import", k);
		sc_limit(s, cy + off - TOP + 8, H - TOP);
	}
	stick_header(fb, "Import from", running);
}

static void draw_export(uint32_t *fb) {
	bool running = job_on && !job.finished;
	struct scroller *s = &sc[S_EXPORT];
	int off = running ? 0 : (int)sc_pos(s);
	int y = draw_job_status(fb, TOP - off, true);
	if (y >= 0) {
		int cy = y;
		int lines = text_wrap(fb, F16, "We copy your photos into a folder called OpenFrame Photos on the USB stick, with a folder for each album. Photos already there are left out.", MARGIN, cy + 10, W - 2 * MARGIN, 22, C_DIM, true);
		cy += 10 + lines * 22;
		char all[64];
		snprintf(all, sizeof all, lib.n == 1 ? "Export 1 photo" : "Export all %d photos", lib.n);
		button(fb, MARGIN, cy, all, 0, T_DO_ALL, 0);
		cy += BTN_H + 28;
		heading(fb, "ALBUMS", cy);
		cy += 14 + ROW_GAP;
		int loose = 0;
		for (int i = 0; i < lib.n; i++) loose += lib.photos[i].album < 0;
		for (int k = loose ? -1 : 0; k < lib.n_albums; k++, cy += ROW_H + ROW_GAP)
			if (cy + ROW_H > CLIP_TOP && cy < H) source_row(fb, cy, k < 0 ? "Photos in no album" : lib.albums[k].name, k < 0 ? loose : lib.albums[k].count, "Export", k);
		sc_limit(s, cy + off - TOP + 8, H - TOP);
	}
	stick_header(fb, "Export to", running);
}


/* ---- a phone or computer: the address, the PIN and a QR code holding both ---- */

static char remote_url[80];
static bool remote_net, remote_failed, qr_ok;
static uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];
static int remote_conns = -1;

static void remote_open(void) {
	remote_failed = !web_start(wake_fd);
	web_pin_open(true);
	remote_net = web_address(remote_url, sizeof remote_url);
	char pin[7], full[128];
	web_pin(pin);
	snprintf(full, sizeof full, "%s/#pin=%s", remote_url, pin);
	uint8_t tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];
	qr_ok = remote_net && qrcodegen_encodeText(full, tmp, qr, qrcodegen_Ecc_MEDIUM, 1, 10, qrcodegen_Mask_AUTO, true);
	remote_conns = web_sessions();
	screen = S_REMOTE;
	pressed = -1;
	redraw();
}
static void remote_close(void) { web_pin_open(false); }

static void draw_remote(uint32_t *fb) {
	back_button(fb, "Photos");
	draw_header_title(fb, "Phone or computer", BACK_X + BACK_W + 20, W - MARGIN - (BACK_X + BACK_W + 20));
	if (remote_failed) {
		text_wrap(fb, F20, "We couldn't start the page for phones and computers. Please close Photos and open it again.", MARGIN, TOP + 30, W - 2 * MARGIN, 28, C_WARN, true);
		return;
	}
	if (!remote_net || !qr_ok) {
		icon(fb, ICON40, "wifi-off", W / 2 - 20, 190, C_DIM);
		text_wrap_centred(fb, F20, "The OpenFrame isn't on a network. Once it's connected, in Settings under Network, the address to go to shows here.", (W - 560) / 2, 250, 560, 28, C_DIM);
		return;
	}
	// the code, black on white, with its quiet border
	int n = qrcodegen_getSize(qr), box = 232, scale = (box - 24) / n, size = n * scale, ox = MARGIN + (box - size) / 2, oy = TOP + 8 + (box - size) / 2;
	fill_round(fb, MARGIN, TOP + 8, box, box, 10, 0xffffff, 255);
	for (int y = 0; y < n; y++)
		for (int x = 0; x < n; x++)
			if (qrcodegen_getModule(qr, x, y)) fill(fb, ox + x * scale, oy + y * scale, scale, scale, 0x000000);
	int cx = MARGIN + box + 36, cwid = W - MARGIN - cx;
	char pin[7], ps[8];
	web_pin(pin);
	snprintf(ps, sizeof ps, "%.3s %.3s", pin, pin + 3);
	text_wrap(fb, F20, "Scan the code with your phone's camera.", cx, TOP + 22, cwid, 28, C_TEXT, true);
	text_wrap(fb, F16, "Or, on a computer on the same network, go to", cx, TOP + 80, cwid, 22, C_DIM, true);
	text(fb, F28, remote_url + 7, cx, TOP + 118, C_TEXT, cwid, 0, H); // (without http://, which browsers add)
	text(fb, F16, "and enter this PIN", cx, TOP + 158, C_DIM, cwid, 0, H);
	text(fb, F28, ps, cx, TOP + 196, C_TEXT, cwid, 0, H);
	int y = TOP + 262;
	remote_conns = web_sessions();
	if (remote_conns > 0) {
		char t[64];
		snprintf(t, sizeof t, remote_conns == 1 ? "A phone or computer is connected." : "%d phones or computers are connected.", remote_conns);
		int dw = button_w("Disconnect");
		text(fb, F20, t, MARGIN, y + BTN_H / 2, C_TEXT, W - 2 * MARGIN - dw - 20, 0, H);
		button(fb, W - MARGIN - dw, y, "Disconnect", 1, T_DISCONNECT, 0);
	} else text_wrap(fb, F16, "Once it's connected, you can leave this screen. It stays connected until it's been left for half an hour.", MARGIN, y + 12, W - 2 * MARGIN, 22, C_DIM, true);
}

/* ---- deleting on the OpenFrame: with the owner's PIN ---- */

// The photos with these keys to .deleted (trash.c), then the library again; the viewer goes on to the next
static void delete_now(uint64_t *keys, int n) {
	uint64_t next = 0;
	bool viewing = screen == S_VIEW;
	if (viewing && view_at >= 0 && view_at < grid_n) {
		if (view_at + 1 < grid_n) next = lib.photos[grid[view_at + 1]].key;
		else if (view_at > 0) next = lib.photos[grid[view_at - 1]].key;
	}
	int done = 0;
	for (int k = 0; k < n; k++)
		for (int i = 0; i < lib.n; i++) {
			if (lib.photos[i].key != keys[k]) continue;
			char album[256], name[256];
			const char *rel = lib.photos[i].rel, *slash = strchr(rel, '/');
			snprintf(album, sizeof album, "%.*s", slash ? (int)(slash - rel) : 0, rel);
			snprintf(name, sizeof name, "%s", slash ? slash + 1 : rel);
			done += trash_photo(album, name);
			break;
		}
	if (debug) fprintf(stderr, "photos: deleted %d of %d\n", done, n);
	choosing = false;
	n_chosen = 0;
	rescan();
	if (viewing && next && album_sel != -2) // (after_scan closed the viewer, as the photo shown has gone: the next one instead)
		for (int g = 0; g < grid_n; g++) if (lib.photos[grid[g]].key == next) { view_open(g); break; }
	redraw();
}

static void dlg_open(uint64_t *keys, int n) {
	free(dlg.keys);
	memset(&dlg, 0, sizeof dlg);
	dlg.keys = malloc((size_t)n * sizeof *keys);
	if (!dlg.keys) return;
	memcpy(dlg.keys, keys, (size_t)n * sizeof *keys);
	dlg.n = n;
	char p[5];
	dlg.stage = delete_pin_get(p) ? 0 : 1;
	dlg.on = true;
	pressed = -1;
	redraw();
}
static void dlg_close(void) {
	free(dlg.keys);
	dlg.keys = NULL;
	dlg.on = false;
	redraw();
}

static void dlg_key(int k) { // 0-9, 10 rub out, 11 cancel
	if (k == 11) { dlg_close(); return; }
	if (now_ms() < dlg.paused_till) return;
	if (k == 10) { if (dlg.nd) dlg.d[--dlg.nd] = 0; redraw(); return; }
	if (dlg.nd >= 4) return;
	dlg.d[dlg.nd++] = (char)('0' + k);
	dlg.d[dlg.nd] = 0;
	redraw();
	if (dlg.nd < 4) return;
	char p[5];
	if (dlg.stage == 0) {
		if (delete_pin_get(p) && !strcmp(p, dlg.d)) { uint64_t *keys = dlg.keys; int n = dlg.n; dlg.keys = NULL; dlg_close(); delete_now(keys, n); free(keys); return; }
		if (++dlg.wrong >= 5) { dlg.wrong = 0; dlg.paused_till = now_ms() + 30000; snprintf(dlg.msg, sizeof dlg.msg, "That was wrong a few times. Please wait half a minute."); }
		else snprintf(dlg.msg, sizeof dlg.msg, "That's not the PIN. Please try again.");
	} else if (dlg.stage == 1) {
		memcpy(dlg.first, dlg.d, 5);
		dlg.stage = 2;
		dlg.msg[0] = 0;
	} else if (!strcmp(dlg.first, dlg.d)) {
		delete_pin_set(dlg.d);
		uint64_t *keys = dlg.keys;
		int n = dlg.n;
		dlg.keys = NULL;
		dlg_close();
		delete_now(keys, n);
		free(keys);
		return;
	} else {
		dlg.stage = 1;
		snprintf(dlg.msg, sizeof dlg.msg, "Those didn't match. Please choose a PIN again.");
	}
	dlg.nd = 0;
	memset(dlg.d, 0, sizeof dlg.d);
}

#define PAD_W 360
#define PAD_H 416
#define KEY_W 96
#define KEY_H 52
static void draw_dialog(uint32_t *fb) {
	fill_round(fb, 0, 0, W, H, 0, 0x000000, 170);
	target(0, 0, W, H, T_SCRIM, 0);
	int x0 = (W - PAD_W) / 2, y0 = (H - PAD_H) / 2;
	fill_round(fb, x0, y0, PAD_W, PAD_H, 18, C_CARD, 255);
	char t[80];
	if (dlg.stage == 0) snprintf(t, sizeof t, dlg.n == 1 ? "Delete this photo?" : "Delete these %d photos?", dlg.n);
	else snprintf(t, sizeof t, dlg.stage == 1 ? "Choose a PIN for deleting" : "Enter the new PIN again");
	text(fb, F20, t, x0 + (PAD_W - text_width(F20, t)) / 2, y0 + 30, C_TEXT, PAD_W - 32, 0, H);
	const char *sub = dlg.msg[0] ? dlg.msg
		: dlg.stage == 0 ? (dlg.n == 1 ? "Enter the PIN. You can restore it for 30 days, from a phone or computer." : "Enter the PIN. You can restore them for 30 days, from a phone or computer.")
		: dlg.stage == 1 ? "We'll ask for it before photos are deleted here."
		: "";
	text_wrap_centred(fb, F14, sub, x0 + 24, y0 + 60, PAD_W - 48, 20, dlg.msg[0] ? C_WARN : C_DIM);
	for (int i = 0; i < 4; i++) { // the digits so far
		int cx = x0 + PAD_W / 2 - 66 + i * 44;
		fill_round(fb, cx - 2, y0 + 112, 20, 20, 10, i < dlg.nd ? C_TEXT : 0x3a4a5a, 255);
	}
	bool paused = now_ms() < dlg.paused_till;
	for (int r = 0; r < 4; r++)
		for (int c = 0; c < 3; c++) {
			int k = r < 3 ? r * 3 + c + 1 : c == 0 ? 11 : c == 1 ? 0 : 10;
			int kx = x0 + (PAD_W - 3 * KEY_W - 20) / 2 + c * (KEY_W + 10), ky = y0 + 152 + r * (KEY_H + 10);
			bool p = is_pressed(T_KEY, k);
			if (k != 11) fill_round(fb, kx, ky, KEY_W, KEY_H, radius(KEY_H), p ? C_PRESSED_GREY : C_GREY, paused && k != 10 ? 110 : 255);
			else if (p) fill_round(fb, kx, ky, KEY_W, KEY_H, radius(KEY_H), C_PRESSED_GREY, 255);
			if (k == 10) icon(fb, ICON24, "delete", kx + KEY_W / 2 - 12, ky + KEY_H / 2, C_TEXT);
			else {
				char l[8];
				snprintf(l, sizeof l, k == 11 ? "Cancel" : "%d", k);
				int f = k == 11 ? F20 : F28;
				text(fb, f, l, kx + (KEY_W - text_width(f, l)) / 2, ky + KEY_H / 2, C_TEXT, 0, 0, H);
			}
			target(kx, ky, KEY_W, KEY_H, T_KEY, k);
		}
	if (paused) redraw(); // (till the pause is over: kept up to date; cheap, as nothing else moves)
}

/* ---- the frame ---- */

static bool moving(void) {
	if (saver) return saver_moving();
	if (screen == S_VIEW) return vanim.on;
	return sc[screen].anim.on;
}

static void draw(uint32_t *fb) {
	n_targets = 0;
	if (saver) { draw_saver(fb); return; }
	if (screen == S_VIEW) draw_view(fb);
	else {
		fill(fb, 0, 0, W, H, C_BG);
		switch (screen) {
		case S_ALBUMS: draw_albums(fb); break;
		case S_ALBUM: draw_album(fb); break;
		case S_PICK: draw_pick(fb); break;
		case S_IMPORT: draw_import(fb); break;
		case S_EXPORT: draw_export(fb); break;
		case S_REMOTE: draw_remote(fb); break;
		}
	}
	if (dlg.on) draw_dialog(fb);
}

/* ---- touch ---- */

#define DRAG_PX 12
#define TURN_PX 60
#define FLICK 0.4 // px/ms
static struct {
	bool down, dragging, horizontal;
	double x0, y0, x, y, start_pos;
	uint64_t t0;
	double vx[4], vy[4], vt[4]; int nv; // the last few moves, for a flick's speed
} touch;

static void go(int s) { screen = s; pressed = -1; redraw(); }

static void start_job(int kind, const char *only, bool loose) {
	free(job.ids);
	memset(&job, 0, sizeof job);
	job.wake_fd = wake_fd;
	snprintf(job.stick, sizeof job.stick, "%s", sticks[stick_sel].name);
	snprintf(job.path, sizeof job.path, "%s", sticks[stick_sel].path);
	snprintf(job.only, sizeof job.only, "%s", only ? only : "");
	job.only_loose = loose;
	job_on = true;
	job_kind = kind;
	thumb_want_clear();
	if (kind == S_IMPORT) import_start(&job);
	else { // what's to go, worked out here, where the library's changed (the job only reads the photos it's given; no scan while it runs)
		int a = -1, *ids, n = 0;
		if (only && only[0]) for (int k = 0; k < lib.n_albums; k++) if (!strcmp(lib.albums[k].name, only)) a = k;
		int all = lib_album_photos(-1, &ids);
		for (int k = 0; k < all; k++) {
			int al = lib.photos[ids[k]].album;
			if (loose ? al < 0 : !(only && only[0]) || al == a) ids[n++] = ids[k];
		}
		job.ids = ids;
		job.n_ids = n;
		export_start(&job);
	}
	redraw();
}

static void to_stick_screen(int kind) {
	sticks_update();
	if (!n_sticks) return;
	if (n_sticks > 1) { pick_for = kind; go(S_PICK); return; }
	stick_sel = 0;
	job_on = false;
	sc[kind].pos = 0;
	if (kind == S_IMPORT) sources_load();
	go(kind);
}

static void tap(struct target *t) {
	switch (t->id) {
	case T_BACK:
		if (job_on && !job.finished) return;
		if (screen == S_VIEW) view_close();
		else if (screen == S_ALBUM) { album_sel = -2; choosing = false; go(S_ALBUMS); }
		else if (screen == S_REMOTE) { remote_close(); go(S_ALBUMS); }
		else { if (job_on && job.finished) rescan_at = 1; job_on = false; go(S_ALBUMS); }
		break;
	case T_ALBUM: album_open(t->arg); break;
	case T_PHOTO:
		if (choosing) { if (t->arg < grid_n) choose_toggle(lib.photos[grid[t->arg]].key); redraw(); }
		else view_open(t->arg);
		break;
	case T_REMOTE: remote_open(); break;
	case T_DISCONNECT: web_disconnect(); redraw(); break;
	case T_CHOOSE: choosing = true; n_chosen = 0; redraw(); break;
	case T_CHOOSE_END: choosing = false; n_chosen = 0; redraw(); break;
	case T_CHOOSE_ALL:
		for (int g = 0; g < grid_n; g++) if (!is_chosen(lib.photos[grid[g]].key)) choose_toggle(lib.photos[grid[g]].key);
		redraw();
		break;
	case T_DELETE:
		if (screen == S_VIEW && view_at >= 0 && view_at < grid_n) dlg_open(&lib.photos[grid[view_at]].key, 1);
		else if (screen == S_ALBUM && n_chosen) dlg_open(chosen, n_chosen);
		break;
	case T_KEY: dlg_key(t->arg); break;
	case T_IMPORT: to_stick_screen(S_IMPORT); break;
	case T_EXPORT: to_stick_screen(S_EXPORT); break;
	case T_PICK:
		stick_sel = t->arg;
		job_on = false;
		sc[pick_for].pos = 0;
		if (pick_for == S_IMPORT) sources_load();
		go(pick_for);
		break;
	case T_DO_ALL: start_job(screen, NULL, false); break;
	case T_DO_ONE:
		if (screen == S_IMPORT && t->arg < n_sources) start_job(S_IMPORT, sources[t->arg].loose ? "" : sources[t->arg].name, sources[t->arg].loose);
		else if (screen == S_EXPORT) start_job(S_EXPORT, t->arg < 0 ? "" : lib.albums[t->arg].name, t->arg < 0);
		break;
	case T_TOGGLE: overlay = !overlay; redraw(); break;
	}
}

static bool scrolls(void) { return !dlg.on && (screen == S_ALBUMS || screen == S_ALBUM || screen == S_IMPORT || screen == S_EXPORT); }

static void pointer(const struct pointer_ev *e) {
	if (saver) return; // (the interface keeps touches from the screensaver)
	double x = e->x, y = e->y;
	if (e->kind == 1) {
		touch.down = true;
		touch.dragging = touch.horizontal = false;
		touch.x0 = touch.x = x;
		touch.y0 = touch.y = y;
		touch.t0 = e->ms;
		touch.nv = 0;
		if (scrolls()) { sc[screen].pos = sc_pos(&sc[screen]); sc[screen].anim.on = false; touch.start_pos = sc[screen].pos; }
		pressed = hit(x, y);
		if (pressed >= 0 && targets[pressed].id == T_TOGGLE) pressed = -1; // (no highlight over a photo)
		redraw();
		return;
	}
	if (!touch.down) return;
	// the last few positions, for a flick
	if (touch.nv == 4) { memmove(touch.vx, touch.vx + 1, 3 * sizeof *touch.vx); memmove(touch.vy, touch.vy + 1, 3 * sizeof *touch.vy); memmove(touch.vt, touch.vt + 1, 3 * sizeof *touch.vt); touch.nv = 3; }
	touch.vx[touch.nv] = x; touch.vy[touch.nv] = y; touch.vt[touch.nv] = e->ms; touch.nv++;
	touch.x = x;
	touch.y = y;
	if (e->kind == 0) {
		if (!touch.dragging) {
			bool side = screen == S_VIEW && !dlg.on && fabs(x - touch.x0) > DRAG_PX && !vanim.on;
			bool down = scrolls() && fabs(y - touch.y0) > DRAG_PX;
			if (side || down) {
				touch.dragging = true;
				touch.horizontal = side;
				if (pressed >= 0) { pressed = -1; }
				touch.x0 = x; touch.y0 = y; // (from here, so it doesn't jump by the 12 px)
			}
		}
		if (touch.dragging && touch.horizontal) {
			double dx = x - touch.x0;
			bool edge = (dx > 0 && view_at == 0) || (dx < 0 && view_at == grid_n - 1);
			view_dx = edge ? dx / 3 : dx;
			redraw();
		} else if (touch.dragging) {
			struct scroller *s = &sc[screen];
			double p = touch.start_pos - (y - touch.y0);
			if (p < 0) p /= 3;
			if (p > s->max) p = s->max + (p - s->max) / 3;
			s->pos = p;
			redraw();
		}
		return;
	}
	// released
	touch.down = false;
	double v = 0, vxs = 0;
	if (touch.nv >= 2) {
		double dt = touch.vt[touch.nv - 1] - touch.vt[0];
		if (dt > 0 && dt < 150) { v = (touch.vy[touch.nv - 1] - touch.vy[0]) / dt; vxs = (touch.vx[touch.nv - 1] - touch.vx[0]) / dt; }
	}
	if (touch.dragging && touch.horizontal) {
		int d = 0;
		if ((view_dx < -TURN_PX || vxs < -FLICK) && view_at < grid_n - 1) d = 1;
		else if ((view_dx > TURN_PX || vxs > FLICK) && view_at > 0) d = -1;
		vanim.from = view_dx;
		vanim.to = d ? -d * (W + 24.0) : 0;
		vanim.t0 = now_ms();
		vanim.ms = 180;
		vanim.then = d;
		vanim.on = true;
		view_dx = 0;
		redraw();
	} else if (touch.dragging) {
		struct scroller *s = &sc[screen];
		if (s->pos < 0) sc_anim(s, 0, 180);
		else if (s->pos > s->max) sc_anim(s, s->max, 180);
		else if (fabs(v) > 0.05) {
			double to = s->pos - v * 300;
			sc_anim(s, to < 0 ? 0 : to > s->max ? s->max : to, 600);
		}
	} else if (pressed >= 0) {
		struct target t = targets[pressed];
		pressed = -1;
		if (hit(x, y) >= 0 && targets[hit(x, y)].id == t.id && targets[hit(x, y)].arg == t.arg) tap(&t);
		redraw();
	} else if (screen == S_VIEW) {
		int h = hit(x, y);
		if (h >= 0) tap(&targets[h]);
	}
	if (pressed >= 0) { pressed = -1; redraw(); }
}

/* ---- the loop ---- */

static void on_job_progress(void) {
	if (!job_on) return;
	redraw();
	if (job.finished) {
		if (job_kind == S_IMPORT && job.copied) rescan_at = now_ms();
		sticks_update();
	}
}

int main(int argc, char **argv) {
	umask(002); // (what's made in the owner's folder, the group media may change too; its folders get the setgid bit from theirs, as the sandbox won't let us set it)
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--screensaver")) started_as_saver = true;
		else if (!strcmp(argv[i], "--shuffle")) shuffle_on = true;
	}
	const char *h = getenv("HOME");
	snprintf(home_dir, sizeof home_dir, "%s", h && h[0] ? h : "/tmp");
	const char *root = getenv("PHOTOS_ROOT");
	char dp[300];
	snprintf(dp, sizeof dp, "%s/debug", home_dir);
	debug = access(dp, F_OK) == 0;
	// signals as events: told it's the screensaver (USR1) and that it's over (USR2), and asked to stop
	sigset_t sigs;
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGUSR1);
	sigaddset(&sigs, SIGUSR2);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGINT);
	sigprocmask(SIG_BLOCK, &sigs, NULL); // (before the threads, which inherit it)
	signal(SIGPIPE, SIG_IGN);
	int sfd = signalfd(-1, &sigs, SFD_CLOEXEC | SFD_NONBLOCK);
	wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (draw_init(SHAREDIR) < 0) return 1;
	if (wl_start() < 0) { fprintf(stderr, "photos: no display\n"); return 1; }
	// black at once, as the screensaver (the interface's black over it lifts once it's shown)
	if (started_as_saver) {
		uint32_t *fb = wl_frame_begin();
		if (fb) { memset(fb, 0, (size_t)W * H * 4); wl_frame_end(false); }
	}
	lib_init(root && root[0] ? root : "/media/internal", home_dir);
	lib_scan();
	lib_watch_start();
	worker_start(wake_fd);
	sticks_update();
	if (started_as_saver) {
		saver_start();
		if (!ss_n) { usleep(400000); return 0; } // nothing to show: the interface's flip clock shows instead
	}
	uint64_t prune_at = now_ms() + 60000, web_at = 0;
	if (!started_as_saver) trash_purge(); // (what's been deleted 30 days)
	struct { bool on; int frames; uint64_t t0, slowest; } mo = { 0 }; // (debug: how smoothly something moved)
	int mfd = sticks_watch_fd();
	for (;;) {
		// draw, if something's changed and the last frame's been shown
		if (need_frame && wl_frame_due()) {
			uint32_t *fb = wl_frame_begin();
			if (fb) {
				need_frame = false;
				if (screen != S_VIEW && !saver) thumb_want_clear(); // (only what's on screen now is asked for)
				uint64_t d0 = now_ms();
				draw(fb);
				wl_frame_end(true);
				bool m = moving();
				if (m) need_frame = true;
				if (debug) {
					uint64_t d = now_ms() - d0;
					if (m && !mo.on) { mo.on = true; mo.frames = 0; mo.t0 = d0; mo.slowest = 0; }
					if (mo.on) {
						mo.frames++;
						if (d > mo.slowest) mo.slowest = d;
						if (!m) {
							uint64_t t = now_ms() - mo.t0;
							fprintf(stderr, "photos: %s moved %d frames in %llu ms (%.1f a second), slowest drawn in %llu ms\n", saver ? "slideshow" : "screen", mo.frames, (unsigned long long)t, t ? mo.frames * 1000.0 / t : 0, (unsigned long long)mo.slowest);
							mo.on = false;
						}
					}
				}
			}
		}
		int timeout = -1;
		uint64_t now = now_ms();
		if (saver) { int t = ss_tick(); if (t >= 0 && (timeout < 0 || t < timeout)) timeout = t; }
		if (need_frame && wl_frame_due() && timeout != 0) timeout = 16; // (a buffer to come back)
		if (rescan_at && !(job_on && !job.finished)) {
			int t = rescan_at > now ? (int)(rescan_at - now) : 0;
			if (timeout < 0 || t < timeout) timeout = t;
		}
		if (!saver) { int t = prune_at > now ? (int)(prune_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		if (web_listening()) { // (now and then: who's still connected, and whether it can stop)
			if (!web_at) web_at = now + 15000;
			int t = web_at > now ? (int)(web_at - now) : 0;
			if (timeout < 0 || t < timeout) timeout = t;
		}
		wl_before_poll();
		struct pollfd p[5] = {
			{ wl_fd(), POLLIN, 0 }, { wake_fd, POLLIN, 0 }, { sfd, POLLIN, 0 }, { lib_watch_fd(), POLLIN, 0 }, { mfd, POLLPRI, 0 },
		};
		if (poll(p, 5, timeout) < 0 && errno != EINTR) { p[0].revents = 0; }
		if (!wl_after_poll(p[0].revents)) break;
		struct pointer_ev e;
		while (wl_pointer_next(&e)) pointer(&e);
		if (p[1].revents & POLLIN) {
			uint64_t v;
			if (read(wake_fd, &v, sizeof v) < 0) {}
			bool resorted;
			if (worker_collect(&resorted)) {
				if (resorted) after_scan();
				if (screen == S_VIEW) view_collect();
				redraw();
			}
			on_job_progress();
			if (screen == S_REMOTE) redraw(); // (someone's connected, or gone)
		}
		if (p[2].revents & POLLIN) {
			struct signalfd_siginfo si;
			while (read(sfd, &si, sizeof si) == sizeof si) {
				if (si.ssi_signo == SIGUSR1 && !saver) {
					if (screen == S_REMOTE) { remote_close(); screen = S_ALBUMS; } // (the PIN's only taken while it shows)
					if (dlg.on) dlg_close();
					saver_was = screen;
					saver_start();
					// black now, whether or not the last frame's been shown (it's hidden till now)
					uint32_t *fb = wl_frame_begin();
					if (fb) { memset(fb, 0, (size_t)W * H * 4); wl_frame_end(false); }
				} else if (si.ssi_signo == SIGUSR2 && saver && !started_as_saver) {
					saver_stop();
					screen = saver_was;
					if (screen == S_VIEW) view_fill();
				} else if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) {
					lib_save_index();
					return 0;
				}
			}
		}
		if (p[3].revents & POLLIN && lib_watch_changed()) rescan_at = now_ms() + 1500;
		if (p[4].revents & (POLLPRI | POLLERR)) { // a drive in or out
			char drain[4096];
			lseek(mfd, 0, SEEK_SET);
			while (read(mfd, drain, sizeof drain) > 0) {} // (read through, or it stays ready)
			sticks_update();
			if ((screen == S_IMPORT || screen == S_EXPORT || screen == S_PICK) && !(job_on && !job.finished)) {
				bool there = false;
				for (int k = 0; k < n_sticks; k++) if (stick_sel >= 0 && !strcmp(sticks[k].name, job.stick[0] ? job.stick : sticks[stick_sel].name)) there = true;
				if (!there || screen == S_PICK) { job_on = false; go(S_ALBUMS); }
			}
			redraw();
		}
		now = now_ms();
		if (rescan_at && now >= rescan_at && !(job_on && !job.finished)) { rescan_at = 0; rescan(); }
		if (!saver && now >= prune_at) { prune_at = now + 3600000; thumbs_prune(); lib_save_index(); trash_purge(); }
		if (web_at && now >= web_at) {
			web_at = 0;
			web_tick();
			if (screen == S_REMOTE) redraw();
		}
		if (saver && ss_n == 0 && started_as_saver) break;
	}
	lib_save_index();
	return 0;
}
