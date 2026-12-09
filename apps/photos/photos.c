// SPDX-License-Identifier: GPL-3.0-or-later
// Photos for the OpenFrame: the owner's photos, kept in the OpenFrame's own storage
// (/media/internal/photos) at the screen's size, as albums by folder, with a thumbnail of each, shown full screen and
// swiped through; brought in from a USB stick, and copied out to one; and, as the screensaver,
// a slideshow, the photos crossfading one into the next: the albums, order and time each photo
// shows the owner's choice, on the app's Slideshow screen (kept in slideshow-choices.txt in its own folder).
//
//   photos                 the app
//   photos --screensaver   the slideshow, as the screensaver (the interface starts it so: its manifest's screensaver.args)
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
#include <sys/statvfs.h>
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
static bool started_as_saver;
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
#define HEAD_Y 12   // under the status bar, as far below it as the header's buttons are in from the sides (BACK_X)
#define HEAD_H 48
#define TOP 76      // content starts here, 16 below the header
#define CLIP_TOP 66 // scrolled content shows below this
#define GAP 12      // between thumbnails: 5 of 136 across 728
#define COLS 5
#define ALBUM_ROW 196 // an album: its cover, name and count, and room below
#define PHOTO_ROW (THUMB + GAP)
#define BACK_X 12
#define BACK_W 176
#define HEAD_R (W - BACK_X) // the header's right edge: as far in as it is down
#define TITLE_X (BACK_X + 6) // the albums screen's title: a little further in, as bare text looks further out than a button's edge
#define BTN_H 48
#define FOOT 35 // the strip at the bottom that's the home pill's (its touch begins 445 down): lists scroll their last row clear of it
#define BTN_PAD 24
#define BTN_MIN 160
#define ROW_H 48
#define ROW_GAP 12

/* ---- screens ---- */

enum { S_ALBUMS, S_ALBUM, S_VIEW, S_PICK, S_IMPORT, S_EXPORT, S_REMOTE, S_RENAME, S_SLIDES, N_SCREENS };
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

// A question over the screen, as the interface's one dialog asks it: deleting photos, an album's
// sheet (held), and deleting an album
enum { ASK_NONE, ASK_PHOTOS, ASK_SHEET, ASK_ALBUM, ASK_FULL, ASK_FULL_ALBUM }; // (FULL: no room to keep them for 30 days, so for good?)
static struct {
	int kind;
	uint64_t *keys; // ASK_PHOTOS: the photos
	int n;          // how many photos
	char album[256];
} ask;

/* ---- scrolling, as the interface does it ---- */

struct scroller {
	double pos, max;
	struct { double from, to; uint64_t t0; int ms; bool on; } anim;
};
static struct scroller sc[N_SCREENS]; // one a screen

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

enum { T_NONE, T_BACK, T_ALBUM, T_PHOTO, T_IMPORT, T_EXPORT, T_PICK, T_DO_ALL, T_DO_ONE, T_TOGGLE, T_REMOTE, T_DISCONNECT, T_CHOOSE, T_CHOOSE_ALL, T_CHOOSE_END, T_DELETE, T_SCRIM, T_ASK, T_KB, T_SAVE, T_SLIDES, T_ORDER, T_STEP, T_SS_PICK };
struct target { int x, y, w, h, id, arg; };
static struct target targets[256];
static int n_targets;
static int pressed = -1; // index into targets, as it was touched (-1: nothing pressed)
static struct target press; // what that was: the frame's targets are made again as it's drawn, so it's known by this, not by where it was in them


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
static bool is_pressed(int id, int arg) { return pressed >= 0 && press.id == id && press.arg == arg; }

/* ---- drawing pieces ---- */

static int radius(int shorter) { int r = (int)(shorter * 0.2045 + 0.5); return r > 18 ? 18 : r; }

static int button_w(const char *label) {
	int w = text_width(F20, label) + 2 * BTN_PAD;
	return w < BTN_MIN ? BTN_MIN : w;
}
// role: 0 main (accent), 1 other (grey), 2 deleting (red), 3 main but not yet (faded, and not touchable); returns its width
static int button(uint32_t *fb, int x, int y, const char *label, int role, int id, int arg) {
	int w = button_w(label);
	if (role == 3) {
		fill_round(fb, x, y, w, BTN_H, radius(BTN_H), C_ACCENT, 90);
		text(fb, F20, label, x + (w - text_width(F20, label)) / 2, y + BTN_H / 2, C_DIM, 0, 0, H);
		return w;
	}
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
#define SS_CROSS_MS 1500

// The owner's choices for it: which albums (none: All photos), in what order, and how long each photo shows
enum { ORDER_OLDEST, ORDER_NEWEST, ORDER_SHUFFLE };
static const int ss_steps[] = { 5, 10, 15, 20, 30, 60, 120, 300 }; // seconds
static struct { int order, secs; char **albums; int n; } ssc = { ORDER_OLDEST, 10, NULL, 0 };

static void ssc_path(char *p, size_t n) { snprintf(p, n, "%s/slideshow-choices.txt", home_dir); }
static void ssc_load(void) {
	char p[300], line[300];
	ssc_path(p, sizeof p);
	FILE *f = fopen(p, "re");
	if (!f) return;
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		if (!strncmp(line, "order=", 6)) ssc.order = !strcmp(line + 6, "newest") ? ORDER_NEWEST : !strcmp(line + 6, "shuffle") ? ORDER_SHUFFLE : ORDER_OLDEST;
		else if (!strncmp(line, "seconds=", 8)) {
			int v = atoi(line + 8);
			for (size_t i = 0; i < sizeof ss_steps / sizeof *ss_steps; i++) if (ss_steps[i] == v) ssc.secs = v;
		} else if (!strncmp(line, "album=", 6) && line[6]) {
			char **nv = realloc(ssc.albums, (size_t)(ssc.n + 1) * sizeof *nv);
			if (!nv) break;
			ssc.albums = nv;
			if ((ssc.albums[ssc.n] = strdup(line + 6))) ssc.n++;
		}
	}
	fclose(f);
}
static void ssc_save(void) {
	char p[300], t[310];
	ssc_path(p, sizeof p);
	snprintf(t, sizeof t, "%s.new", p);
	FILE *f = fopen(t, "we");
	if (!f) return;
	fprintf(f, "order=%s\nseconds=%d\n", ssc.order == ORDER_NEWEST ? "newest" : ssc.order == ORDER_SHUFFLE ? "shuffle" : "oldest", ssc.secs);
	for (int i = 0; i < ssc.n; i++) fprintf(f, "album=%s\n", ssc.albums[i]);
	if (fclose(f) == 0) rename(t, p);
}
static int ssc_find(const char *name) { for (int i = 0; i < ssc.n; i++) if (!strcmp(ssc.albums[i], name)) return i; return -1; }
static void ssc_forget(const char *name) { // (an album that's gone, or chosen again)
	int i = ssc_find(name);
	if (i < 0) return;
	free(ssc.albums[i]);
	ssc.albums[i] = ssc.albums[--ssc.n];
}
static void ssc_toggle(const char *name);
static void ssc_add(const char *name) { if (ssc_find(name) < 0) ssc_toggle(name); } // (chosen, whatever was there before)
static void ssc_toggle(const char *name) {
	if (ssc_find(name) >= 0) ssc_forget(name);
	else {
		char **nv = realloc(ssc.albums, (size_t)(ssc.n + 1) * sizeof *nv);
		if (!nv) return;
		ssc.albums = nv;
		if ((ssc.albums[ssc.n] = strdup(name))) ssc.n++;
	}
}
// The albums chosen that are still there (none: All photos)
static int ssc_chosen_here(void) {
	int k = 0;
	for (int a = 0; a < lib.n_albums; a++) k += ssc_find(lib.albums[a].name) >= 0;
	return k;
}
static void secs_text(int v, char *o, size_t n) {
	if (v < 60) snprintf(o, n, "%d seconds", v);
	else snprintf(o, n, v == 60 ? "1 minute" : "%d minutes", v / 60);
}

static bool saver;               // showing the slideshow
static int saver_was;            // the screen to go back to (told)
static int *ss_order, ss_n, ss_at;
static struct img ss_a, ss_b;    // full-screen canvases: the one showing, and the next
static bool ss_have_a, ss_have_b, ss_b_asked;
static uint64_t ss_t0;           // the phase's start
static int ss_phase;             // 0 black, 1 fading in, 2 holding, 3 crossfading

static void canvas_from(struct img *c, struct img *pic) { // pic centred on black, full screen
	if (!c->px) { c->px = malloc((size_t)W * FULL_H * 4); c->w = W; c->h = FULL_H; }
	if (!c->px) return;
	memset(c->px, 0, (size_t)W * FULL_H * 4);
	if (pic && pic->px) {
		int x = (W - pic->w) / 2, y = (FULL_H - pic->h) / 2;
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

// The photos it shows, in the order chosen (all of them, if no album chosen is still there)
static int ss_collect(int **out) {
	int *v = malloc((size_t)(lib.n ? lib.n : 1) * sizeof *v), n = 0;
	bool *pick = calloc((size_t)(lib.n_albums ? lib.n_albums : 1), sizeof *pick);
	if (!v || !pick) { free(v); free(pick); *out = NULL; return 0; }
	bool all = !ssc_chosen_here();
	for (int a = 0; a < lib.n_albums; a++) pick[a] = ssc_find(lib.albums[a].name) >= 0;
	for (int j = 0; j < lib.n; j++) {
		int d = ssc.order == ORDER_NEWEST ? lib.n - 1 - j : j, i = lib.by_date ? lib.by_date[d] : d;
		if (all || (lib.photos[i].album >= 0 && pick[lib.photos[i].album])) v[n++] = i;
	}
	free(pick);
	*out = v;
	return n;
}

static void ss_shuffle(void) {
	static bool seeded;
	if (!seeded) { srand((unsigned)time(NULL) ^ (unsigned)getpid()); seeded = true; }
	for (int i = ss_n - 1; i > 0; i--) { int j = rand() % (i + 1), t = ss_order[i]; ss_order[i] = ss_order[j]; ss_order[j] = t; }
}

static void ss_build(void) {
	free(ss_order);
	ss_n = ss_collect(&ss_order);
	if (ssc.order == ORDER_SHUFFLE) {
		ss_shuffle();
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

// While fading, the next frame's callback wakes us; this wait is only a backstop (a 0 spun the loop flat out till the frame came, a whole core with music playing)
#define SS_STEP_MS 16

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
		return SS_STEP_MS;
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
		if (t < (uint64_t)ssc.secs * 1000) return (int)((uint64_t)ssc.secs * 1000 - t);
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
		return SS_STEP_MS;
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
			button(fb, HEAD_R - dw, HEAD_Y, "Delete", 2, T_DELETE, 0);
			text_right(fb, F20, d, HEAD_R - dw - 24, HEAD_Y + BTN_H / 2, C_TEXT);
		}
	}
}

/* ---- the albums ---- */

static void album_open(int a) {
	if (a < -1 || a >= lib.n_albums) return; // (a tap on what was there before a scan: nothing)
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
		ss_n = ss_collect(&ss_order);
		if (ssc.order == ORDER_SHUFFLE) ss_shuffle();
		ss_at = 0;
		for (int i = 0; i < ss_n; i++) if (lib.photos[ss_order[i]].key == k) ss_at = i;
		ss_b_asked = ss_have_b = false;
		img_free(&ss_b);
	}
	redraw();
}

static bool room_check(void);
static void touch_forget(void);
static void rescan(void) {
	touch_forget(); // (what was where on the screen may not be now: a press or a hold under way does nothing)
	thumb_want_clear();
	lib_scan();
	lib_watch_start();
	room_check();
	after_scan();
	web_changed(); // (a page open on a phone or computer asks, and shows it too)
}

static void draw_header_title(uint32_t *fb, const char *title, int x, int maxw) {
	text(fb, F28, title, x, HEAD_Y + BTN_H / 2, C_TEXT, maxw, 0, H);
}

// How much of the owner's folder's quota is used (statfs gives its limit as the folder's size): checked now and then, and shown in the albums screen's corner as "178 of 256 MB used" over a bar, the part used in blue (amber once there's no room for another photo)
#define PHOTO_KB 160 // about what a photo kept at the screen's size takes (800 by 480, at quality 90)
static struct { bool known, full; int used; char line[64]; } room; // (used: of 1000)
static uint64_t room_at;
static void size_text(long long b, char *o, size_t n) {
	if (b >= 1000000000LL) snprintf(o, n, "%.1f GB", b / 1e9);
	else snprintf(o, n, "%lld MB", b / 1000000);
}
// The room, again: true if what's shown of it has changed
static bool room_check(void) {
	struct statvfs v;
	typeof(room) r = { 0 };
	if (statvfs(lib.root, &v) == 0 && v.f_blocks) {
		long long avail = (long long)v.f_bavail * v.f_frsize, total = (long long)v.f_blocks * v.f_frsize;
		char a[24], t[24];
		size_text(total - avail, a, sizeof a);
		size_text(total, t, sizeof t);
		const char *au = strchr(a, ' '), *tu = strchr(t, ' ');
		if (!strcmp(au, tu)) snprintf(r.line, sizeof r.line, "%.*s of %s used", (int)(au - a), a, t);
		else snprintf(r.line, sizeof r.line, "%s of %s used", a, t);
		r.known = true;
		r.full = avail < PHOTO_KB * 1000;
		r.used = (int)(1000 - avail * 1000 / total);
	}
	bool changed = memcmp(&r, &room, sizeof r) != 0;
	room = r;
	return changed;
}
#define ROOM_PAD 12
#define ROOM_H (ROOM_PAD + 18 + 8 + 8 + ROOM_PAD) // its line, a gap, the bar
static void draw_room(uint32_t *fb) {
	if (!room.known) return;
	int w = text_width(F14, room.line) + 2 * ROOM_PAD, x = HEAD_R - w, y = H - 16 - ROOM_H;
	fill_round(fb, x, y, w, ROOM_H, 12, C_CARD, 255);
	text(fb, F14, room.line, x + ROOM_PAD, y + ROOM_PAD + 9, room.full ? C_WARN : C_DIM, 0, 0, H);
	int bx = x + ROOM_PAD, by = y + ROOM_PAD + 26, bw = w - 2 * ROOM_PAD;
	fill_round(fb, bx, by, bw, 8, 4, C_GREY, 255);
	int uw = room.used * bw / 1000;
	if (uw > 0) fill_round(fb, bx, by, uw < 8 ? 8 : uw, 8, 4, room.full ? C_WARN : C_ACCENT, 255);
}

static void draw_albums(uint32_t *fb) {
	struct scroller *s = &sc[S_ALBUMS];
	int tiles = lib.n ? lib.n_albums + 1 : 0;
	int rows = (tiles + COLS - 1) / COLS;
	sc_limit(s, rows * ALBUM_ROW + (lib.n && room.known ? ROOM_H : 0), H - TOP); // (room to scroll the last labels clear of the corner)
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
	if (lib.n) draw_room(fb);
	// the header, over what's scrolled under it
	fill(fb, 0, 0, W, CLIP_TOP, C_BG);
	draw_header_title(fb, "Photos", TITLE_X, 300);
	int right = HEAD_R;
	if (!job_on) { // a phone or computer: an icon button
		bool p = is_pressed(T_REMOTE, 0);
		fill_round(fb, right - BTN_H, HEAD_Y, BTN_H, BTN_H, radius(BTN_H), p ? C_PRESSED_GREY : C_GREY, 255);
		icon(fb, ICON24, "monitor-smartphone", right - BTN_H + 12, HEAD_Y + BTN_H / 2, C_TEXT);
		target(right - BTN_H, HEAD_Y, BTN_H, BTN_H, T_REMOTE, 0);
		right -= BTN_H + 20;
		if (lib.n) right -= button(fb, right - button_w("Slideshow"), HEAD_Y, "Slideshow", 1, T_SLIDES, 0) + 20;
	}
	if (n_sticks && !job_on) {
		int we = lib.n ? button_w("Export") : 0, wi = button_w("Import");
		if (we) { button(fb, right - we, HEAD_Y, "Export", 1, T_EXPORT, 0); right -= we + 20; }
		button(fb, right - wi, HEAD_Y, "Import", 1, T_IMPORT, 0);
	} else if (!job_on && lib.n) {
		text_right(fb, F14, "Plug in a USB stick to import or export photos.", right, HEAD_Y + BTN_H / 2, C_DIM);
	}
	if (!lib.n) { // nothing yet
		icon(fb, ICON40, "images", W / 2 - 20, H / 2 - 50, C_DIM);
		const char *t = "No photos yet";
		text(fb, F28, t, (W - text_width(F28, t)) / 2, H / 2 + 10, C_TEXT, 0, 0, H);
		const char *h = n_sticks ? "Tap Import to bring in the photos on the USB stick. Each folder on it becomes an album."
		                         : "Plug in a USB stick with photos on it, and we'll bring them in. Or send them from a phone or computer, with the button at the top right.";
		text_wrap_centred(fb, F20, h, (W - 560) / 2, H / 2 + 60, 560, 28, C_DIM);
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
		draw_header_title(fb, t, BACK_X + cw + 20, HEAD_R - dw - aw - 40 - (BACK_X + cw + 20));
		button(fb, HEAD_R - dw - 20 - aw, HEAD_Y, "Choose all", 1, T_CHOOSE_ALL, 0);
		if (n_chosen) button(fb, HEAD_R - dw, HEAD_Y, "Delete", 2, T_DELETE, 0);
		else fill_round(fb, HEAD_R - dw, HEAD_Y, dw, BTN_H, radius(BTN_H), C_DANGER, 90), text(fb, F20, "Delete", HEAD_R - dw + (dw - text_width(F20, "Delete")) / 2, HEAD_Y + BTN_H / 2, 0x8b97a3, 0, 0, H);
		return;
	}
	back_button(fb, "Photos");
	char count[32];
	snprintf(count, sizeof count, grid_n == 1 ? "1 photo" : "%d photos", grid_n);
	int cw = text_width(F16, count), bw = grid_n ? button_w("Choose") : 0;
	draw_header_title(fb, album_sel >= 0 ? lib.albums[album_sel].name : "All photos", BACK_X + BACK_W + 20, HEAD_R - (BACK_X + BACK_W + 20) - cw - bw - 40);
	text_right(fb, F16, count, HEAD_R - (bw ? bw + 20 : 0), HEAD_Y + BTN_H / 2, C_DIM);
	if (bw) button(fb, HEAD_R - bw, HEAD_Y, "Choose", 1, T_CHOOSE, 0);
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
		int here = job.done - job.copied - job.unreadable;
		if (job.unreadable && !exporting) { // (said first: some weren't brought in)
			if (job.copied) snprintf(s, sizeof s, "Imported %d photo%s, but %d couldn't be read, so %s left out.", job.copied, job.copied == 1 ? "" : "s", job.unreadable, job.unreadable == 1 ? "it was" : "they were");
			else snprintf(s, sizeof s, job.unreadable == 1 ? "%d photo couldn't be read, so it was left out." : "%d photos couldn't be read, so they were left out.", job.unreadable);
		} else if (!job.copied && here) snprintf(s, sizeof s, "Every photo was there already, so there was nothing to copy.");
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
	if (running) draw_header_title(fb, t, BACK_X, HEAD_R - BACK_X);
	else {
		back_button(fb, "Photos");
		draw_header_title(fb, t, BACK_X + BACK_W + 20, HEAD_R - (BACK_X + BACK_W + 20));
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
		sc_limit(s, cy + off - TOP + FOOT, H - TOP);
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
		sc_limit(s, cy + off - TOP + FOOT, H - TOP);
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
	draw_header_title(fb, "Phone or computer", BACK_X + BACK_W + 20, HEAD_R - (BACK_X + BACK_W + 20));
	if (remote_failed) {
		text_wrap(fb, F20, "We couldn't start the page for phones and computers. Please close Photos and open it again.", MARGIN, TOP + 30, W - 2 * MARGIN, 28, C_WARN, true);
		return;
	}
	if (!remote_net || !qr_ok) {
		icon(fb, ICON40, "wifi-off", W / 2 - 20, H / 2 - 50, C_DIM);
		text_wrap_centred(fb, F20, "The OpenFrame isn't on a network. Once it's connected, in Settings under Network, the address to go to shows here.", (W - 560) / 2, H / 2 + 10, 560, 28, C_DIM);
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

/* ---- deleting on the OpenFrame, and an album's sheet ---- */

// The photos with these keys to .deleted (trash.c), then the library again; the viewer goes on to the next
static void ask_full(uint64_t *keys, int n);
static void delete_now(uint64_t *keys, int n, bool forever) {
	uint64_t next = 0;
	bool viewing = screen == S_VIEW;
	if (viewing && view_at >= 0 && view_at < grid_n) {
		if (view_at + 1 < grid_n) next = lib.photos[grid[view_at + 1]].key;
		else if (view_at > 0) next = lib.photos[grid[view_at - 1]].key;
	}
	int done = 0, n_full = 0;
	uint64_t *full = malloc((size_t)n * sizeof *full); // (those there was no room to keep)
	for (int k = 0; k < n; k++)
		for (int i = 0; i < lib.n; i++) {
			if (lib.photos[i].key != keys[k]) continue;
			char album[256], name[256];
			const char *rel = lib.photos[i].rel, *slash = strchr(rel, '/');
			snprintf(album, sizeof album, "%.*s", slash ? (int)(slash - rel) : 0, rel);
			snprintf(name, sizeof name, "%s", slash ? slash + 1 : rel);
			if (forever ? delete_for_good(album, name) : trash_photo(album, name)) done++;
			else if (!forever && full && (errno == ENOSPC || errno == EDQUOT)) full[n_full++] = keys[k];
			break;
		}
	if (debug) fprintf(stderr, "photos: deleted %d of %d%s\n", done, n, forever ? " for good" : "");
	choosing = false;
	n_chosen = 0;
	rescan();
	if (viewing && next && album_sel != -2) // (after_scan closed the viewer, as the photo shown has gone: the next one instead)
		for (int g = 0; g < grid_n; g++) if (lib.photos[grid[g]].key == next) { view_open(g); break; }
	if (n_full) ask_full(full, n_full);
	free(full);
	redraw();
}

static void ask_close(void) {
	free(ask.keys);
	ask.keys = NULL;
	ask.kind = ASK_NONE;
	redraw();
}
static void ask_photos(uint64_t *keys, int n) {
	ask_close();
	if (!(ask.keys = malloc((size_t)n * sizeof *keys))) return;
	memcpy(ask.keys, keys, (size_t)n * sizeof *keys);
	ask.n = n;
	ask.kind = ASK_PHOTOS;
	pressed = -1;
	redraw();
}
static void ask_full(uint64_t *keys, int n) {
	ask_photos(keys, n);
	ask.kind = ASK_FULL;
}
static void ask_album(int kind, int a) {
	ask_close();
	snprintf(ask.album, sizeof ask.album, "%s", lib.albums[a].name);
	ask.n = lib.albums[a].count;
	ask.kind = kind;
	pressed = -1;
	redraw();
}

// The card (Sprite's dialog): its title, its text, and its buttons at the right, the main one last
#define CARD_W 460
#define CARD_PAD 24
#define CARD_GAP 18
static void draw_ask(uint32_t *fb) {
	fill_round(fb, 0, 0, W, H, 0, 0x000000, 153);
	target(0, 0, W, H, T_SCRIM, 0);
	char title[300], body[400];
	const char *b1 = NULL, *b2 = NULL; // b1 left of b2, the main one
	int r1 = 1, r2 = 2, a1 = 0, a2 = 1; // their roles, and what they do (T_ASK's arg: 0 cancel, 1 delete, 2 rename, 3 delete the album, asked first)
	if (ask.kind == ASK_PHOTOS) {
		snprintf(title, sizeof title, ask.n == 1 ? "Delete this photo?" : "Delete these %d photos?", ask.n);
		snprintf(body, sizeof body, "You can restore %s for 30 days, from a phone or computer.", ask.n == 1 ? "it" : "them");
		b1 = "Cancel"; b2 = "Delete";
	} else if (ask.kind == ASK_SHEET) {
		snprintf(title, sizeof title, "%s", ask.album);
		snprintf(body, sizeof body, ask.n == 1 ? "1 photo" : "%d photos", ask.n);
		b1 = "Delete"; r1 = 2; a1 = 3;
		b2 = "Rename"; r2 = 0; a2 = 2;
	} else if (ask.kind == ASK_FULL || ask.kind == ASK_FULL_ALBUM) {
		snprintf(title, sizeof title, "Delete for good?");
		if (ask.kind == ASK_FULL_ALBUM) snprintf(body, sizeof body, "There's no room on the OpenFrame to keep the rest of %s in Recently deleted, so it can't be restored later.", ask.album);
		else snprintf(body, sizeof body, ask.n == 1 ? "There's no room on the OpenFrame to keep this photo in Recently deleted, so it can't be restored later." : "There's no room on the OpenFrame to keep these %d photos in Recently deleted, so they can't be restored later.", ask.n);
		b1 = "Cancel"; b2 = "Delete for good"; a2 = 4;
	} else {
		snprintf(title, sizeof title, "Delete this album?");
		snprintf(body, sizeof body, ask.n == 1 ? "%s and its photo can be restored for 30 days, from a phone or computer." : "%s and its %d photos can be restored for 30 days, from a phone or computer.", ask.album, ask.n);
		b1 = "Cancel"; b2 = "Delete";
	}
	int lines = text_wrap(fb, F20, body, 0, 0, CARD_W - 2 * CARD_PAD, 28, C_DIM, false);
	int ch = CARD_PAD + 36 + CARD_GAP + lines * 28 + CARD_GAP + BTN_H + CARD_PAD;
	int x0 = (W - CARD_W) / 2, y0 = (H - ch) / 2;
	fill_round(fb, x0, y0, CARD_W, ch, 18, C_CARD, 255);
	target(x0, y0, CARD_W, ch, T_NONE, 0); // (a tap on the card isn't one outside it)
	text(fb, F28, title, x0 + CARD_PAD, y0 + CARD_PAD + 18, C_TEXT, CARD_W - 2 * CARD_PAD, 0, H);
	text_wrap(fb, F20, body, x0 + CARD_PAD, y0 + CARD_PAD + 36 + CARD_GAP + 14, CARD_W - 2 * CARD_PAD, 28, C_DIM, true);
	int by = y0 + ch - CARD_PAD - BTN_H, w2 = button_w(b2), w1 = button_w(b1);
	button(fb, x0 + CARD_W - CARD_PAD - w2, by, b2, r2, T_ASK, a2);
	button(fb, x0 + CARD_W - CARD_PAD - w2 - 12 - w1, by, b1, r1, T_ASK, a1);
}

static void rename_open(const char *album);
static void ask_answer(int a) {
	if (a == 0) { ask_close(); return; }
	if ((a == 1 && ask.kind == ASK_PHOTOS) || (a == 4 && ask.kind == ASK_FULL)) {
		uint64_t *keys = ask.keys;
		int n = ask.n;
		bool forever = ask.kind == ASK_FULL;
		ask.keys = NULL;
		ask_close();
		delete_now(keys, n, forever);
		free(keys);
	} else if ((a == 1 && ask.kind == ASK_ALBUM) || (a == 4 && ask.kind == ASK_FULL_ALBUM)) {
		char album[256];
		snprintf(album, sizeof album, "%s", ask.album);
		bool forever = ask.kind == ASK_FULL_ALBUM;
		ask_close();
		int n = 0, done = forever ? delete_album_for_good(album) : trash_album(album, &n);
		bool no_room = !forever && (errno == ENOSPC || errno == EDQUOT);
		if (debug) fprintf(stderr, "photos: deleted the album%s, %d of %d\n", forever ? " for good" : "", done, n);
		rescan();
		int left = -1;
		for (int k = 0; k < lib.n_albums; k++) if (!strcmp(lib.albums[k].name, album)) left = k;
		if (no_room && left >= 0) ask_album(ASK_FULL_ALBUM, left); // (what's left of it, there being no room to keep it)
		else if (ssc_find(album) >= 0) { ssc_forget(album); ssc_save(); }
	} else if (a == 2) {
		char album[256];
		snprintf(album, sizeof album, "%s", ask.album);
		ask_close();
		rename_open(album);
	} else if (a == 3) { // from the sheet: asked first
		ask.kind = ASK_ALBUM;
		pressed = -1;
		redraw();
	}
}

/* ---- renaming an album: a field, and a keyboard (the interface's, drawn here) ---- */

#define KB_KEY_H 44 // (as Radio's, under the status bar)
#define KB_GAP 5
#define KB_H (5 * KB_KEY_H + 6 * KB_GAP)
#define KB_Y (H - FOOT - KB_H)
#define NAME_MAX_LEN 100
enum { K_SHIFT = 1, K_BACK, K_LAYER }; // special keys, as their "text"
struct kkey { const char *s; int u; }; // a key and its width in half keys; s NULL: a gap
#define K(c) { c, 2 }
static const struct kkey kb_rows[3][5][12] = {
	{ // letters
		{ K("1"), K("2"), K("3"), K("4"), K("5"), K("6"), K("7"), K("8"), K("9"), K("0") },
		{ K("q"), K("w"), K("e"), K("r"), K("t"), K("y"), K("u"), K("i"), K("o"), K("p") },
		{ { NULL, 1 }, K("a"), K("s"), K("d"), K("f"), K("g"), K("h"), K("j"), K("k"), K("l"), { NULL, 1 } },
		{ { "\1", 3 }, K("z"), K("x"), K("c"), K("v"), K("b"), K("n"), K("m"), { "\2", 3 } },
		{ { "\3", 4 }, K(","), { " ", 10 }, K("."), K("-") },
	},
	{ // capitals
		{ K("1"), K("2"), K("3"), K("4"), K("5"), K("6"), K("7"), K("8"), K("9"), K("0") },
		{ K("Q"), K("W"), K("E"), K("R"), K("T"), K("Y"), K("U"), K("I"), K("O"), K("P") },
		{ { NULL, 1 }, K("A"), K("S"), K("D"), K("F"), K("G"), K("H"), K("J"), K("K"), K("L"), { NULL, 1 } },
		{ { "\1", 3 }, K("Z"), K("X"), K("C"), K("V"), K("B"), K("N"), K("M"), { "\2", 3 } },
		{ { "\3", 4 }, K(","), { " ", 10 }, K("."), K("-") },
	},
	{ // the rest (no slash: a name can't have one)
		{ K("1"), K("2"), K("3"), K("4"), K("5"), K("6"), K("7"), K("8"), K("9"), K("0") },
		{ K("!"), K("@"), K("#"), K("$"), K("%"), K("^"), K("&"), K("*"), K("("), K(")") },
		{ K("-"), K("_"), K("="), K("+"), K("["), K("]"), K("{"), K("}"), K("\\"), K("|") },
		{ K("`"), K("~"), K(";"), K(":"), K("'"), K("\""), K("<"), K(">"), { "\2", 4 } },
		{ { "\3", 4 }, K("?"), { " ", 10 }, K("."), K(",") },
	},
};
#undef K

static char rn_from[256], rn_text[NAME_MAX_LEN + 1], rn_start[NAME_MAX_LEN + 1], rn_msg[200]; // (rn_start: what it began as, so Save waits for something typed)
static enum { SHIFT_OFF, SHIFT_ONCE, SHIFT_LOCK } kb_shift;
static bool kb_syms;
static uint64_t kb_repeat_at; // backspace held: when it next rubs out

static void rename_open(const char *album) {
	snprintf(rn_from, sizeof rn_from, "%s", album);
	snprintf(rn_text, sizeof rn_text, "%.*s", NAME_MAX_LEN, album);
	size_t cut = strlen(rn_text); // (a long name cut short: at the start of a character, not in one)
	if (cut < strlen(album)) {
		while (cut > 0 && ((unsigned char)album[cut] & 0xc0) == 0x80) cut--;
		rn_text[cut] = 0;
	}
	snprintf(rn_start, sizeof rn_start, "%s", rn_text);
	rn_msg[0] = 0;
	kb_shift = SHIFT_OFF;
	kb_syms = false;
	screen = S_RENAME;
	pressed = -1;
	redraw();
}

// What's typed will do: why not, in why (or "")
static bool rename_ok(char *why, size_t n) {
	why[0] = 0;
	if (!rn_text[0] || !strcmp(rn_text, rn_from) || !strcmp(rn_text, rn_start)) return false; // (nothing typed yet: Save does nothing)
	if (rn_text[0] == '.') { snprintf(why, n, "A name can't start with a dot."); return false; }
	if (rn_text[0] == ' ' || rn_text[strlen(rn_text) - 1] == ' ') { snprintf(why, n, "A name can't start or end with a space."); return false; }
	if (!strcmp(rn_text, "lost+found")) { snprintf(why, n, "Please choose another name."); return false; }
	for (int a = 0; a < lib.n_albums; a++)
		if (!strcmp(lib.albums[a].name, rn_text)) { snprintf(why, n, "There's already an album called %s.", rn_text); return false; }
	return safe_name(rn_text, NAME_MAX_LEN);
}

static void rename_save(void) {
	char why[200];
	if (!rename_ok(why, sizeof why)) return;
	int a = -1;
	for (int k = 0; k < lib.n_albums; k++) if (!strcmp(lib.albums[k].name, rn_from)) a = k;
	if (!album_rename(rn_from, rn_text)) {
		snprintf(rn_msg, sizeof rn_msg, errno == EEXIST ? "There's already a folder called %s on the OpenFrame." : "We couldn't rename the album. Please try again.", rn_text);
		redraw();
		return;
	}
	if (a >= 0) lib_album_renamed(a, rn_text);
	if (ssc_find(rn_from) >= 0) { ssc_forget(rn_from); ssc_add(rn_text); ssc_save(); }
	web_renamed(rn_from, rn_text, false);
	rescan();
	screen = S_ALBUMS;
	pressed = -1;
	redraw();
}

static void kb_press(const char *k) {
	size_t n = strlen(rn_text);
	rn_msg[0] = 0;
	if (k[0] == K_BACK) {
		while (n && ((unsigned char)rn_text[n - 1] & 0xc0) == 0x80) n--; // (a whole character)
		if (n) n--;
		rn_text[n] = 0;
	} else if (k[0] == K_SHIFT) {
		kb_shift = kb_shift == SHIFT_OFF ? SHIFT_ONCE : kb_shift == SHIFT_ONCE ? SHIFT_LOCK : SHIFT_OFF;
	} else if (k[0] == K_LAYER) {
		kb_syms = !kb_syms;
		kb_shift = SHIFT_OFF;
	} else if (n + strlen(k) <= NAME_MAX_LEN) {
		strcat(rn_text, k);
		if (kb_shift == SHIFT_ONCE) kb_shift = SHIFT_OFF;
	}
	redraw();
}

// The keyboard's keys, as drawn: where each is, for the touch
static const struct kkey *kb_key(int r, int i) {
	const struct kkey *row = kb_rows[kb_syms ? 2 : kb_shift ? 1 : 0][r];
	return row[i].u ? &row[i] : NULL;
}

static void draw_keyboard(uint32_t *fb) {
	fill(fb, 0, KB_Y, W, H - KB_Y, 0x050709);
	for (int r = 0; r < 5; r++) {
		int nk = 0, units = 0;
		for (const struct kkey *k; (k = kb_key(r, nk)); nk++) units += k->u;
		double unit = (double)(W - 2 * KB_GAP - (nk - 1) * KB_GAP) / units;
		double x = KB_GAP;
		int y = KB_Y + KB_GAP + r * (KB_KEY_H + KB_GAP);
		for (int i = 0; i < nk; i++) {
			const struct kkey *k = kb_key(r, i);
			int kx = (int)(x + 0.5), kw = (int)(x + k->u * unit + 0.5) - kx;
			x += k->u * unit + KB_GAP;
			if (!k->s) continue;
			int arg = r * 16 + i;
			bool on = k->s[0] == K_SHIFT && kb_shift != SHIFT_OFF, p = is_pressed(T_KB, arg);
			fill_round(fb, kx, y, kw, KB_KEY_H, radius(KB_KEY_H), p ? (on ? C_PRESSED_BTN : C_PRESSED_GREY) : on ? C_ACCENT : C_GREY, 255);
			int cy = y + KB_KEY_H / 2;
			if (k->s[0] == K_SHIFT) icon(fb, ICON24, kb_shift == SHIFT_LOCK ? "arrow-big-up-dash" : "arrow-big-up", kx + kw / 2 - 12, cy, C_TEXT);
			else if (k->s[0] == K_BACK) icon(fb, ICON24, "delete", kx + kw / 2 - 12, cy, C_TEXT);
			else if (k->s[0] == K_LAYER) text(fb, F20, kb_syms ? "abc" : "#+=", kx + (kw - text_width(F20, kb_syms ? "abc" : "#+=")) / 2, cy, C_TEXT, 0, 0, H);
			else if (k->s[0] != ' ') text(fb, F20, k->s, kx + (kw - text_width(F20, k->s)) / 2, cy, C_TEXT, 0, 0, H);
			target(kx - KB_GAP / 2, y - KB_GAP / 2, kw + KB_GAP, KB_KEY_H + KB_GAP, T_KB, arg);
		}
	}
}

static void draw_rename(uint32_t *fb) {
	back_button(fb, "Photos");
	char t[300];
	snprintf(t, sizeof t, "A new name for %s", rn_from);
	draw_header_title(fb, t, BACK_X + BACK_W + 20, HEAD_R - (BACK_X + BACK_W + 20));
	char why[200];
	bool ok = rename_ok(why, sizeof why);
	int fy = HEAD_Y + BTN_H + 16, sw = button_w("Save"), fw = W - 2 * MARGIN - sw - 12;
	button(fb, W - MARGIN - sw, fy, "Save", ok ? 0 : 3, T_SAVE, 0);
	fill_round(fb, MARGIN, fy, fw, BTN_H, radius(BTN_H), C_ACCENT, 255);
	fill_round(fb, MARGIN + 2, fy + 2, fw - 4, BTN_H - 4, radius(BTN_H) - 2, C_CARD, 255);
	const char *shown = rn_text; // (the end of it, if it's longer than the field)
	int room = fw - 28 - 6;
	while (*shown && text_width(F20, shown) > room) { shown++; while (((unsigned char)*shown & 0xc0) == 0x80) shown++; }
	int tw = text(fb, F20, shown, MARGIN + 14, fy + BTN_H / 2, C_TEXT, 0, 0, H);
	fill(fb, MARGIN + 14 + tw + 2, fy + 12, 2, BTN_H - 24, C_ACCENT);
	const char *hint = rn_msg[0] ? rn_msg : why[0] ? why : "Up to 100 characters. The album's photos stay as they are.";
	text(fb, F14, hint, MARGIN + 2, fy + BTN_H + 16, rn_msg[0] || why[0] ? C_WARN : C_DIM, W - 2 * MARGIN, 0, H);
	draw_keyboard(fb);
}

// An album renamed on the page: its thumbnails and dates moved (before the scan that would lose them), the slideshow's choice and the screen following it
static void renamed_on_page(const char *from, const char *to) {
	int a = -1;
	for (int k = 0; k < lib.n_albums; k++) if (!strcmp(lib.albums[k].name, from)) a = k;
	if (a >= 0) lib_album_renamed(a, to);
	if (ssc_find(from) >= 0) { ssc_forget(from); ssc_add(to); ssc_save(); }
	if (album_sel >= 0 && !strcmp(album_name, from)) snprintf(album_name, sizeof album_name, "%s", to);
	if (ask.kind == ASK_SHEET || ask.kind == ASK_ALBUM) { if (!strcmp(ask.album, from)) ask_close(); }
	if (screen == S_RENAME && !strcmp(rn_from, from)) { screen = S_ALBUMS; pressed = -1; }
	if (job_on && !job.finished) rescan_at = now_ms(); // (not while a job reads the library: once it's done)
	else rescan();
}

/* ---- the slideshow's choices ---- */

static void draw_slides(uint32_t *fb) {
	struct scroller *s = &sc[S_SLIDES];
	int off = (int)sc_pos(s), y = TOP - off;
	int lines = text_wrap(fb, F16, "When Photos is the screensaver, chosen in Settings under Display, this is what it shows.", MARGIN, y + 10, W - 2 * MARGIN, 22, C_DIM, y + 10 > CLIP_TOP);
	y += 10 + lines * 22 + 16;
	// the order: three buttons, the one chosen in the accent
	if (y + ROW_H > CLIP_TOP) {
		text(fb, F20, "Order", MARGIN, y + ROW_H / 2, C_TEXT, 0, CLIP_TOP, H);
		static const char *const names[] = { "Oldest first", "Newest first", "Shuffled" };
		int x = W - MARGIN;
		for (int k = 2; k >= 0; k--) {
			x -= button_w(names[k]);
			button(fb, x, y, names[k], ssc.order == k ? 0 : 1, T_ORDER, k);
			x -= 12;
		}
	}
	y += ROW_H + ROW_GAP;
	// how long each shows: a stepper
	if (y + ROW_H > CLIP_TOP) {
		text(fb, F20, "Each photo shows for", MARGIN, y + ROW_H / 2, C_TEXT, 0, CLIP_TOP, H);
		int bw = BTN_H + 8, lw = 140, x = W - MARGIN - bw;
		bool p = is_pressed(T_STEP, 1);
		fill_round(fb, x, y, bw, BTN_H, radius(BTN_H), p ? C_PRESSED_GREY : C_GREY, 255);
		icon(fb, ICON24, "plus", x + bw / 2 - 12, y + BTN_H / 2, C_TEXT);
		target(x, y, bw, BTN_H, T_STEP, 1);
		char v[32];
		secs_text(ssc.secs, v, sizeof v);
		x -= lw;
		text(fb, F20, v, x + (lw - text_width(F20, v)) / 2, y + BTN_H / 2, C_TEXT, 0, CLIP_TOP, H);
		x -= bw;
		p = is_pressed(T_STEP, -1);
		fill_round(fb, x, y, bw, BTN_H, radius(BTN_H), p ? C_PRESSED_GREY : C_GREY, 255);
		icon(fb, ICON24, "minus", x + bw / 2 - 12, y + BTN_H / 2, C_TEXT);
		target(x, y, bw, BTN_H, T_STEP, -1);
	}
	y += ROW_H + 28;
	heading(fb, "PHOTOS FROM", y);
	y += 14 + ROW_GAP;
	// All photos, then each album: a ring, filled when it's chosen
	bool all = !ssc_chosen_here();
	for (int k = -1; k < lib.n_albums; k++, y += ROW_H + 4) {
		if (y + ROW_H <= CLIP_TOP || y >= H) continue;
		bool on = k < 0 ? all : ssc_find(lib.albums[k].name) >= 0;
		if (is_pressed(T_SS_PICK, k)) fill_round(fb, MARGIN - 12, y, W - 2 * MARGIN + 24, ROW_H, radius(ROW_H), 0xffffff, 51);
		fill_round(fb, MARGIN, y + 11, 26, 26, 13, on ? C_ACCENT : C_DIM, 255);
		if (!on) fill_round(fb, MARGIN + 2, y + 13, 22, 22, 11, C_BG, 255);
		if (on) icon(fb, ICON24, "check", MARGIN + 1, y + ROW_H / 2, 0xffffff);
		char c[32];
		int n = k < 0 ? lib.n : lib.albums[k].count;
		snprintf(c, sizeof c, n == 1 ? "1 photo" : "%d photos", n);
		text(fb, F20, k < 0 ? "All photos" : lib.albums[k].name, MARGIN + 40, y + ROW_H / 2, C_TEXT, W - 2 * MARGIN - 40 - 140, CLIP_TOP, H);
		text_right(fb, F16, c, W - MARGIN, y + ROW_H / 2, C_DIM);
		int ty = y < CLIP_TOP ? CLIP_TOP : y;
		target(MARGIN - 12, ty, W - 2 * MARGIN + 24, y + ROW_H - ty, T_SS_PICK, k);
	}
	sc_limit(s, y + off - TOP + FOOT, H - TOP);
	fill(fb, 0, 0, W, CLIP_TOP, C_BG);
	back_button(fb, "Photos");
	draw_header_title(fb, "Slideshow", BACK_X + BACK_W + 20, HEAD_R - (BACK_X + BACK_W + 20));
}

static void ss_choose(int k) { // All photos (-1), or an album on or off
	if (k < 0) { for (int i = 0; i < ssc.n; i++) free(ssc.albums[i]); ssc.n = 0; }
	else if (k < lib.n_albums) {
		for (int i = ssc.n - 1; i >= 0; i--) { // (those no longer there, forgotten, so they don't come back with a new album of the name)
			bool here = false;
			for (int a = 0; a < lib.n_albums; a++) here |= !strcmp(lib.albums[a].name, ssc.albums[i]);
			if (!here) ssc_forget(ssc.albums[i]);
		}
		ssc_toggle(lib.albums[k].name);
	}
	ssc_save();
	redraw();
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
		case S_RENAME: draw_rename(fb); break;
		case S_SLIDES: draw_slides(fb); break;
		}
	}
	if (ask.kind) draw_ask(fb);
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
	uint64_t hold_at; // held on an album till then: its sheet
} touch;
#define HOLD_MS 400 // (the interface's long press)
static void touch_forget(void) { pressed = -1; touch.hold_at = 0; redraw(); } // (and drawn again, so the targets are where things are now)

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
		if (screen == S_VIEW && view_at >= 0 && view_at < grid_n) ask_photos(&lib.photos[grid[view_at]].key, 1);
		else if (screen == S_ALBUM && n_chosen) ask_photos(chosen, n_chosen);
		break;
	case T_ASK: ask_answer(t->arg); break;
	case T_SCRIM: ask_close(); break; // (outside the card: as Cancel)
	case T_SAVE: rename_save(); break;
	case T_SLIDES: sc[S_SLIDES].pos = 0; sc[S_SLIDES].anim.on = false; go(S_SLIDES); break;
	case T_ORDER: ssc.order = t->arg; ssc_save(); redraw(); break;
	case T_STEP: {
		int n = (int)(sizeof ss_steps / sizeof *ss_steps), i = 0;
		while (i < n - 1 && ss_steps[i] != ssc.secs) i++;
		i += t->arg;
		ssc.secs = ss_steps[i < 0 ? 0 : i > n - 1 ? n - 1 : i];
		ssc_save();
		redraw();
		break;
	}
	case T_SS_PICK: ss_choose(t->arg); break;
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

static bool scrolls(void) { return !ask.kind && (screen == S_ALBUMS || screen == S_ALBUM || screen == S_IMPORT || screen == S_EXPORT || screen == S_SLIDES); }

// A key acts as it's pressed; backspace again and again while it's held
static void kb_down(int arg) {
	const struct kkey *k = kb_key(arg / 16, arg % 16);
	if (!k || !k->s) return;
	kb_press(k->s);
	kb_repeat_at = k->s[0] == K_BACK ? now_ms() + 500 : 0;
}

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
		if (pressed >= 0) press = targets[pressed];
		if (pressed >= 0 && targets[pressed].id == T_TOGGLE) pressed = -1; // (no highlight over a photo)
		if (pressed >= 0 && targets[pressed].id == T_KB) kb_down(targets[pressed].arg);
		touch.hold_at = pressed >= 0 && targets[pressed].id == T_ALBUM && targets[pressed].arg >= 0 && !ask.kind ? now_ms() + HOLD_MS : 0;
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
			bool side = screen == S_VIEW && !ask.kind && fabs(x - touch.x0) > DRAG_PX && !vanim.on;
			bool down = scrolls() && fabs(y - touch.y0) > DRAG_PX;
			if (side || down) {
				touch.dragging = true;
				touch.horizontal = side;
				if (pressed >= 0) { pressed = -1; }
				touch.hold_at = kb_repeat_at = 0;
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
	touch.hold_at = kb_repeat_at = 0;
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
		struct target t = press;
		pressed = -1;
		if (t.id != T_KB && hit(x, y) >= 0 && targets[hit(x, y)].id == t.id && targets[hit(x, y)].arg == t.arg) tap(&t);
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
	if (job.finished && !job.noticed) { // (once: this runs on every wake, a thumbnail's included)
		job.noticed = true;
		if (job_kind == S_IMPORT && job.copied) rescan_at = now_ms();
		sticks_update();
	}
}

int main(int argc, char **argv) {
	umask(002); // (what's made in the owner's folder, the group media may change too; its folders get the setgid bit from theirs, as the sandbox won't let us set it)
	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--screensaver")) started_as_saver = true;
	const char *h = getenv("HOME");
	snprintf(home_dir, sizeof home_dir, "%s", h && h[0] ? h : "/tmp");
	const char *root = getenv("PHOTOS_ROOT");
	char dp[300];
	snprintf(dp, sizeof dp, "%s/debug", home_dir);
	debug = access(dp, F_OK) == 0;
	ssc_load();
	// signals as events: told it's the screensaver (USR1) and that it's over (USR2), and asked to stop
	sigset_t sigs;
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGUSR1);
	sigaddset(&sigs, SIGUSR2);
	sigaddset(&sigs, SIGCONT); // (it still carries on: blocked, it only comes here too)
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGINT);
	sigprocmask(SIG_BLOCK, &sigs, NULL); // (before the threads, which inherit it)
	signal(SIGPIPE, SIG_IGN);
	int sfd = signalfd(-1, &sigs, SFD_CLOEXEC | SFD_NONBLOCK);
	wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (draw_init(SHAREDIR) < 0) return 1;
	if (wl_start(started_as_saver) < 0) { fprintf(stderr, "photos: no display\n"); return 1; }
	// black at once, as the screensaver (the interface's black over it lifts once it's shown)
	if (started_as_saver) {
		uint32_t *fb = wl_frame_begin();
		if (fb) { memset(fb, 0, (size_t)W * H * 4); wl_frame_end(false); }
	}
	// the library: a folder of its own in the owner's (the old OpenPeak system's pictures are put there by openframe-linux's media merge; Photos moves nothing in)
	char lib_dir[256];
	snprintf(lib_dir, sizeof lib_dir, "%s/photos", root && root[0] ? root : "/media/internal");
	mkdir(lib_dir, 0775);
	lib_init(lib_dir, home_dir);
	parts_sweep();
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
		// the whole screen for a photo and the slideshow, else under the status bar: drawn at the size the interface gives
		wl_want_full(saver || screen == S_VIEW);
		// the home pill comes and goes with the back button over a photo: away while it's only the photo
		wl_pill(!(screen == S_VIEW && !overlay && !ask.kind));
		if (wl_resized()) need_frame = true;
		// draw, if something's changed and the last frame's been shown (and at the size asked for)
		if (need_frame && wl_frame_due() && wl_settled()) {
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
		if (!saver && screen == S_ALBUMS) { int t = room_at > now ? (int)(room_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		if (touch.hold_at) { int t = touch.hold_at > now ? (int)(touch.hold_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		if (kb_repeat_at) { int t = kb_repeat_at > now ? (int)(kb_repeat_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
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
			static unsigned ren_seen;
			char from[256], to[256];
			while (web_page_rename(&ren_seen, from, to)) renamed_on_page(from, to);
		}
		if (p[2].revents & POLLIN) {
			struct signalfd_siginfo si;
			while (read(sfd, &si, sizeof si) == sizeof si) {
				if (si.ssi_signo == SIGUSR1 && !saver) {
					if (screen == S_REMOTE) { remote_close(); screen = S_ALBUMS; } // (the PIN's only taken while it shows)
					if (ask.kind) ask_close();
					saver_was = screen;
					saver_start();
					// black now, whether or not the last frame's been shown (it's hidden till now)
					uint32_t *fb = wl_frame_begin();
					if (fb) { memset(fb, 0, (size_t)W * H * 4); wl_frame_end(false); }
				} else if (si.ssi_signo == SIGUSR2 && saver && !started_as_saver) {
					saver_stop();
					screen = saver_was;
					if (screen == S_VIEW) view_fill();
				} else if (si.ssi_signo == SIGCONT && saver) {
					// let go on after being held still (Sprite pauses the screensaver while the screen's
					// off): the picture showing gets its full time again, rather than giving way the
					// moment the screen lights. A fade that was under way just finishes.
					if (ss_phase == 2) ss_t0 = now_ms();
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
		if (!saver && screen == S_ALBUMS && now >= room_at) { room_at = now + 2000; if (room_check()) redraw(); }
		if (!saver && now >= prune_at) { prune_at = now + 3600000; thumbs_prune(); lib_save_index(); trash_purge(); }
		if (touch.hold_at && now >= touch.hold_at) { // held on an album: its sheet, and nothing more from this touch
			touch.hold_at = 0;
			if (touch.down && pressed >= 0 && press.id == T_ALBUM && press.arg >= 0 && press.arg < lib.n_albums) {
				ask_album(ASK_SHEET, press.arg);
				pressed = -1;
			}
		}
		if (kb_repeat_at && now >= kb_repeat_at) {
			if (touch.down && screen == S_RENAME) { kb_press((const char[]){ K_BACK, 0 }); kb_repeat_at = now + 60; }
			else kb_repeat_at = 0;
		}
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
