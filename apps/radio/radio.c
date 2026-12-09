// SPDX-License-Identifier: GPL-3.0-or-later
// Radio for the OpenFrame: your stations, and nothing else. One list of the stations you've
// chosen, from a tuner on your network (an HDHomeRun, found by itself: its radio channels) or
// from the internet (Radio Browser's directory, searched by name, or a stream's address typed
// in), each a tap to play. It plays on as you go back to the interface's home screen, and the
// interface's Now Playing shows the station and what it's playing; it stops for AirPlay, and
// carries on after. Stations are kept in stations.txt in its own folder.
//
// It looks and moves as the interface's own screens do (its docs/design.md): the same colours,
// type, buttons and spacing, and the same scrolling, and it draws nothing while nothing moves.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "radio.h"

#ifndef SHAREDIR
#define SHAREDIR "/usr/share/ofapp-radio"
#endif
#define C_WARN 0xf2b33d
#define C_PRESSED_BTN 0x2a6fa8 // the accent, darkened as a pressed button is
#define C_PRESSED_GREY 0x2b3743
#define C_PRESSED_CARD 0x25303b
#define C_DANGER 0xb3403a
#define C_PRESSED_DANGER 0x8c322d

char home_dir[256];
static int wake_fd = -1; // the threads' way of waking the loop

uint64_t now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static double ease_out(double t) { t = t < 0 ? 0 : t > 1 ? 1 : t; return 1 - (1 - t) * (1 - t) * (1 - t); }

static void poke(void) {
	uint64_t one = 1;
	if (write(wake_fd, &one, sizeof one) < 0) {}
}

/* ---- layout (Sprite's: content from 36 px in, a back button 176 x 48 at 16, 16; buttons 48 tall) ---- */

#define MARGIN 36
#define HEAD_Y 12   // under the status bar, as far below it as the header's buttons are in from the sides (BACK_X)
#define TOP 76      // content starts here, 16 below the header (as a field is)
#define CLIP_TOP 66 // scrolled content shows below this
#define BACK_X 12
#define BACK_W 176
#define HEAD_R (W - BACK_X)
#define TITLE_X (BACK_X + 6)
#define BTN_H 48
#define BTN_PAD 24
#define BTN_MIN 160
#define GAP 10
#define CARD_H 72   // a station on the home screen: three a row, four rows (twelve) before it scrolls
#define COLS 3
#define CARD_W3 ((W - 2 * MARGIN - (COLS - 1) * GAP) / COLS)
#define THUMB 52    // its logo, at its left
#define THUMB_R 10
#define RING_W 3     // the ring round the logo of the station played as Radio opens, as the interface's round the startup app
#define RING_PAD 2
#define ROW_H 64    // a row in a list to choose from
#define FOOT 35     // the strip at the bottom, which is the interface's home pill's
#define FIELD_MAX 500 // what can be typed: a search, or an address

/* ---- the stations ---- */

enum { K_TUNER, K_WEB };
struct station {
	int kind;
	char name[128];
	char value[512]; // a tuner's channel number, or a stream's address
	char base[96];   // a tuner's address, as last found
	char own[128];   // a tuner station's name as the tuner gives it (how it's found again, whatever it's called here)
	char hint[512];  // where its logo is, if the directory said as it was added (not kept: it's only for finding the logo)
	uint32_t *thumb; // its logo, as its card shows it, once read
	bool thumb_tried;
	bool first;      // played as Radio opens (one at most), with Now Playing shown
	int slot;        // its place in the grid, row by row, three a row (gaps stay gaps, as on the home screen)
	bool placed;     // where its card's drawn (ax, ay: in the list, before scrolling), moving to where it belongs
	double ax, ay;
};
static struct station *st;
static int n_st;

static void stations_save(void) {
	char p[300], tmp[310];
	snprintf(p, sizeof p, "%s/stations.txt", home_dir);
	snprintf(tmp, sizeof tmp, "%s.new", p);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	fprintf(f, "# Radio's stations: tuner<TAB>name<TAB>channel<TAB>address<TAB>the tuner's name for it<TAB>place, or web<TAB>name<TAB>address<TAB>place (places count along the rows from 0), then <TAB>first for the one played as Radio opens\n");
	for (int i = 0; i < n_st; i++) {
		if (st[i].kind == K_TUNER) fprintf(f, "tuner\t%s\t%s\t%s\t%s\t%d%s\n", st[i].name, st[i].value, st[i].base, st[i].own, st[i].slot, st[i].first ? "\tfirst" : "");
		else fprintf(f, "web\t%s\t%s\t%d%s\n", st[i].name, st[i].value, st[i].slot, st[i].first ? "\tfirst" : "");
	}
	if (fflush(f) == 0 && fsync(fileno(f)) == 0 && fclose(f) == 0) rename(tmp, p);
	else unlink(tmp);
}

// (tabs and line ends out of a name or address: the file's a line each)
static void clean(char *s) { for (; *s; s++) if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' '; }

#define SLOTS_MAX 999

static int station_at(int k) {
	for (int i = 0; i < n_st; i++) if (st[i].slot == k) return i;
	return -1;
}
static int slot_free(void) { // the first place empty
	int k = 0;
	while (k < SLOTS_MAX && station_at(k) >= 0) k++;
	return k;
}

static int station_add(int kind, const char *name, const char *value, const char *base) {
	struct station *ns = realloc(st, (size_t)(n_st + 1) * sizeof *st);
	if (!ns) return -1;
	st = ns;
	int k = slot_free();
	if (k >= SLOTS_MAX) return -1; // (every place taken)
	struct station *s = &st[n_st];
	memset(s, 0, sizeof *s);
	s->kind = kind;
	s->slot = k;
	snprintf(s->name, sizeof s->name, "%s", name);
	snprintf(s->value, sizeof s->value, "%s", value);
	snprintf(s->base, sizeof s->base, "%s", base ? base : "");
	snprintf(s->own, sizeof s->own, "%s", name);
	clean(s->name);
	clean(s->value);
	return n_st++;
}

static void stations_load(void) {
	char p[300], line[1024];
	snprintf(p, sizeof p, "%s/stations.txt", home_dir);
	FILE *f = fopen(p, "r");
	if (!f) return;
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0; // (a line end written elsewhere, \r\n, too)
		if (line[0] == '#' || !line[0]) continue;
		// its fields, an empty one as empty (not run together with the next, as strtok would)
		char *rest = line, *fl[7] = { 0 };
		for (int j = 0; j < 7 && rest; j++) fl[j] = strsep(&rest, "\t");
		char *f1 = fl[0], *f2 = fl[1], *f3 = fl[2], *f4 = fl[3], *f5 = fl[4], *f6 = fl[5], *f7 = fl[6];
		if (!f1 || !f2 || !f3 || !f2[0] || !f3[0]) continue;
		int i = -1;
		const char *place = NULL, *first = NULL;
		if (!strcmp(f1, "tuner")) {
			i = station_add(K_TUNER, f2, f3, f4);
			if (i >= 0 && f5 && f5[0]) snprintf(st[i].own, sizeof st[i].own, "%s", f5);
			place = f6;
			first = f7;
		}
		else if (!strcmp(f1, "web")) { i = station_add(K_WEB, f2, f3, NULL); place = f4; first = f5; }
		if (i < 0) continue;
		st[i].first = first && !strcmp(first, "first");
		for (int j = 0; st[i].first && j < i; j++) st[j].first = false; // (one at most: the last)
		// its place, if it has one and it's not taken (else, after, the first empty)
		char *e;
		long k = place ? strtol(place, &e, 10) : -1;
		st[i].slot = -1;
		if (place && place[0] && !*e && k >= 0 && k < SLOTS_MAX && station_at((int)k) < 0) st[i].slot = (int)k;
	}
	fclose(f);
	for (int i = 0; i < n_st; i++) if (st[i].slot < 0) st[i].slot = slot_free();
}

static int find_station(int kind, const char *value) {
	for (int i = 0; i < n_st; i++) if (st[i].kind == kind && !strcmp(st[i].value, value)) return i;
	return -1;
}

/* ---- the tuner: found on a thread, at the start and as Add opens ---- */

static struct tuner tuner;      // the main thread's copy
static struct tuner tuner_new;  // the thread's, taken once it's done
static pthread_t disc_th;
static atomic_int disc_state;   // 0 idle, 1 looking, 2 done (to be taken)
static bool disc_ever;          // looked at least once

static void *disc_run(void *a) {
	tuner_discover(&tuner_new);
	atomic_store(&disc_state, 2);
	poke();
	return NULL;
}
static void disc_start(void) {
	if (atomic_load(&disc_state)) return;
	atomic_store(&disc_state, 1);
	if (pthread_create(&disc_th, NULL, disc_run, NULL) != 0) atomic_store(&disc_state, 0);
}

static int playing = -1; // the station playing (or trying to), or -1
static bool held;        // stopped for AirPlay, to carry on after

// A tuner's channels found: the one we have taken in, and our tuner stations kept up to date (their address, and their number, if the broadcaster's moved them: by the tuner's name for it)
static bool disc_take(void) {
	if (atomic_load(&disc_state) != 2) return false;
	pthread_join(disc_th, NULL);
	disc_ever = true;
	if (tuner_new.found || !tuner.found) { tuner_free(&tuner); tuner = tuner_new; memset(&tuner_new, 0, sizeof tuner_new); }
	else tuner_free(&tuner_new); // (not found this time: what was found stays, for a moment's absence)
	atomic_store(&disc_state, 0);
	bool changed = false;
	for (int i = 0; tuner.found && i < n_st; i++) {
		if (st[i].kind != K_TUNER) continue;
		if (strcmp(st[i].base, tuner.base)) { snprintf(st[i].base, sizeof st[i].base, "%s", tuner.base); changed = true; }
		bool there = false;
		for (int c = 0; c < tuner.n && !there; c++) there = !strcmp(tuner.ch[c].number, st[i].value) && !strcmp(tuner.ch[c].name, st[i].own);
		for (int c = 0; c < tuner.n && !there; c++)
			if (!strcmp(tuner.ch[c].name, st[i].own)) {
				if (i != playing) { snprintf(st[i].value, sizeof st[i].value, "%s", tuner.ch[c].number); changed = true; }
				there = true;
			}
	}
	if (changed) stations_save();
	return true;
}

/* ---- logos: looked for on a thread, for the stations without one, and kept in logos/ ---- */

struct logo_job { char path[300]; int kind; char name[128]; char url[512]; char hint[512]; bool had, changed; }; // (had: a logo already, looked at again for a new one. changed: made, by the thread)
static struct logo_job *ljobs;
static int n_ljobs;
static pthread_t logo_th;
static atomic_int logo_state; // 0 idle, 1 looking, 2 done (to be taken)
static atomic_int logo_made;  // goes up as each is done, so the loop can see if the one playing has come
static bool logo_again;       // stations added while it looked: another look after
static atomic_bool logo_unreached; // nothing could be reached for one (no internet yet): ...
static uint64_t logo_retry_at;     // ... so another look then
static int logo_wait = 60000;      // (a minute, then longer each time nothing's reached, up to half an hour)
static uint64_t logo_check_at;     // the hourly look for any due (a day on for one with none, a week on for one with one)
#define LOGO_CHECK_MS 3600000

// Named by what it's for: a tuner station by the tuner's name for it, an internet one by its address
static void logo_path(const struct station *s, char *p, size_t n) {
	uint64_t h = (1469598103934665603ULL ^ (uint64_t)s->kind) * 1099511628211ULL;
	for (const char *k = s->kind == K_TUNER ? s->own : s->value; *k; k++) h = (h ^ (uint8_t)*k) * 1099511628211ULL;
	snprintf(p, n, "%s/logos/%016llx.png", home_dir, (unsigned long long)h);
}

// The clock's been set (the OpenFrame has no clock battery: it's far behind till the network's time comes)
static bool clock_set(void) { return time(NULL) > 1767225600; } // (2026)
static bool same_day(time_t a, time_t b) {
	struct tm x, y;
	localtime_r(&a, &x);
	localtime_r(&b, &y);
	return x.tm_year == y.tm_year && x.tm_yday == y.tm_yday;
}

// Worth a look: none looked for yet, none found but not looked for today (an empty file says we looked), or one a week old (the station may have a new one)
static bool logo_wanted(const struct station *s) {
	char p[300];
	struct stat sb;
	logo_path(s, p, sizeof p);
	if (stat(p, &sb) < 0) return true;
	if (!clock_set()) return false;
	time_t now = time(NULL);
	if (sb.st_size == 0) return !same_day(sb.st_mtime, now);
	return now - sb.st_mtime > 7 * 24 * 3600;
}

#define LOGO_TRIES 4 // pictures fetched for a station, at most, before giving up on it

static void *logo_run(void *a) {
	char cc[3];
	tz_country(cc);
	char (*cand)[512] = calloc(8, 512);
	for (int j = 0; cand && j < n_ljobs; j++) {
		struct logo_job *jb = &ljobs[j];
		int n = 0;
		if (jb->hint[0]) snprintf(cand[n++], 512, "%s", jb->hint);
		bool reached;
		n += directory_logos(jb->name, jb->kind == K_WEB ? jb->url : NULL, cc, cand + n, 8 - n, &reached);
		bool made = false, fetched = false;
		for (int c = 0; c < n && c < LOGO_TRIES && !made; c++) {
			size_t len;
			logo_url_fix(cand[c], 512);
			uint8_t *d = http_get_bin(cand[c], 2 << 20, 8000, &len);
			if (d) { fetched = true; made = logo_make(d, len, jb->path); }
			free(d);
		}
		// none: we looked, and won't again till tomorrow (or, one it had already kept, for a week). Unless nothing could be reached (no internet yet, as Radio opens at startup): then it's looked for again soon
		if (made) jb->changed = true;
		else if ((reached || fetched) && jb->had) utimensat(AT_FDCWD, jb->path, NULL, 0);
		else if (reached || fetched) { unlink(jb->path); FILE *f = fopen(jb->path, "w"); if (f) fclose(f); }
		else atomic_store(&logo_unreached, true);
		atomic_fetch_add(&logo_made, 1);
		poke();
	}
	free(cand);
	atomic_store(&logo_state, 2);
	poke();
	return NULL;
}

// first: a station to look for before the rest (just chosen), or -1
static int logo_first = -1;
static void logo_start(int first) {
	if (atomic_load(&logo_state)) { logo_again = true; if (first >= 0) logo_first = first; return; }
	free(ljobs);
	ljobs = NULL;
	n_ljobs = 0;
	for (int k = -1; k < n_st; k++) {
		int i = k < 0 ? first : k;
		if (i < 0 || i >= n_st || (k >= 0 && i == first) || !logo_wanted(&st[i])) continue;
		struct logo_job *nj = realloc(ljobs, (size_t)(n_ljobs + 1) * sizeof *ljobs);
		if (!nj) break;
		ljobs = nj;
		struct logo_job *jb = &ljobs[n_ljobs++];
		logo_path(&st[i], jb->path, sizeof jb->path);
		jb->kind = st[i].kind;
		snprintf(jb->name, sizeof jb->name, "%s", st[i].kind == K_TUNER ? st[i].own : st[i].name);
		snprintf(jb->url, sizeof jb->url, "%s", st[i].kind == K_WEB ? st[i].value : "");
		snprintf(jb->hint, sizeof jb->hint, "%s", st[i].hint);
		struct stat sb;
		jb->had = stat(jb->path, &sb) == 0 && sb.st_size > 0;
		jb->changed = false;
	}
	if (!n_ljobs) return;
	char d[300];
	snprintf(d, sizeof d, "%s/logos", home_dir);
	mkdir(d, 0755);
	atomic_store(&logo_state, 1);
	if (pthread_create(&logo_th, NULL, logo_run, NULL) != 0) atomic_store(&logo_state, 0);
}

static void logos_replaced(void);
static void logo_take(void) {
	if (atomic_load(&logo_state) != 2) return;
	pthread_join(logo_th, NULL);
	atomic_store(&logo_state, 0);
	logos_replaced();
	if (logo_again) { logo_again = false; atomic_store(&logo_unreached, false); int f = logo_first; logo_first = -1; logo_start(f); } // (looked at again now, so no wait)
	else if (atomic_exchange(&logo_unreached, false)) { logo_retry_at = now_ms() + logo_wait; if (logo_wait < 1800000) logo_wait *= 2; } // (the network may be up by then)
	else logo_wait = 60000;
}

/* ---- searching Radio Browser: on a thread ---- */

#define SEARCH_MAX 60
static pthread_t search_th;
static atomic_int search_state; // 0 idle, 1 searching, 2 done (to be taken)
static char search_q[FIELD_MAX + 1], search_shown[FIELD_MAX + 1];
static struct found_station *found, *found_new;
static int n_found = -2, n_found_new; // -2: no search yet, -1: couldn't reach it

static void *search_run(void *a) {
	n_found_new = directory_search(search_q, &found_new, SEARCH_MAX);
	atomic_store(&search_state, 2);
	poke();
	return NULL;
}

static void *click_run(void *a) {
	directory_clicked(a);
	free(a);
	return NULL;
}

/* ---- screens ---- */

enum { S_HOME, S_ADD, S_TUNER, S_SEARCH, S_ADDRESS, S_RENAME, N_SCREENS };
static int screen = S_HOME;
static bool need_frame = true;
static void redraw(void) { need_frame = true; }

enum { ASK_NONE, ASK_STATION };
static struct { int kind; int i; } ask;

struct scroller {
	double pos, max;
	struct { double from, to; uint64_t t0; int ms; bool on; } anim;
};
static struct scroller sc[N_SCREENS];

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

enum { T_NONE, T_BACK, T_ADD, T_STOP, T_STATION, T_FROM_TUNER, T_FROM_SEARCH, T_FROM_ADDRESS, T_CHANNEL, T_FOUND, T_FIELD, T_GO, T_KB, T_SCRIM, T_ASK, T_FIRST };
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
static void icon(uint32_t *fb, int font, const char *name, int x, int cy, uint32_t c) {
	uint32_t cp = icon_cp(name);
	if (!cp) return;
	char ic[5] = { 0 };
	if (cp < 0x10000) { ic[0] = (char)(0xe0 | cp >> 12); ic[1] = (char)(0x80 | (cp >> 6 & 0x3f)); ic[2] = (char)(0x80 | (cp & 0x3f)); }
	else { ic[0] = (char)(0xf0 | cp >> 18); ic[1] = (char)(0x80 | (cp >> 12 & 0x3f)); ic[2] = (char)(0x80 | (cp >> 6 & 0x3f)); ic[3] = (char)(0x80 | (cp & 0x3f)); }
	text(fb, font, ic, x, cy, c, 0, 0, H);
}
static void back_button(uint32_t *fb, const char *label) {
	bool p = is_pressed(T_BACK, 0);
	fill_round(fb, BACK_X, HEAD_Y, BACK_W, BTN_H, radius(BTN_H), p ? C_PRESSED_BTN : C_ACCENT, 255);
	icon(fb, ICON24, "chevron-left", BACK_X + 10, HEAD_Y + BTN_H / 2, C_TEXT);
	text(fb, F20, label, BACK_X + (BACK_W - text_width(F20, label)) / 2 + 8, HEAD_Y + BTN_H / 2, C_TEXT, BACK_W - 48, 0, H);
	target(0, 0, BACK_X + BACK_W + 8, HEAD_Y + BTN_H + 8, T_BACK, 0);
}
static void header_title(uint32_t *fb, const char *title, int x, int maxw) {
	text(fb, F28, title, x, HEAD_Y + BTN_H / 2, C_TEXT, maxw, 0, H);
}

/* ---- playing ---- */

static char np_line[512];  // what the station says it's playing
static uint64_t title_seen;
static uint64_t beat_at;
static int last_state = P_STOPPED;

// Now Playing told of a station: its name, what it's playing, and its logo if we have it
static bool logo_sent;
static int logo_seen;
static void np_station(int i, bool by_itself) {
	char p[300];
	np_start(st[i].name, by_itself);
	np_title(np_line);
	logo_path(&st[i], p, sizeof p);
	logo_sent = np_picture(p);
	logo_seen = atomic_load(&logo_made);
}

// Logos made in place of ones kept (looked at again after a week): the cards showing them read them again, and Now Playing's given the new one
static void logos_replaced(void) {
	bool any = false;
	for (int j = 0; j < n_ljobs; j++) {
		if (!ljobs[j].had || !ljobs[j].changed) continue;
		for (int i = 0; i < n_st; i++) {
			char p[300];
			logo_path(&st[i], p, sizeof p);
			if (strcmp(p, ljobs[j].path)) continue;
			free(st[i].thumb);
			st[i].thumb = NULL;
			st[i].thumb_tried = false;
			if (i == playing && !held) logo_sent = np_picture(p);
			any = true;
		}
	}
	if (any) redraw();
}

static bool station_url(int i, char *url, size_t n) {
	struct station *s = &st[i];
	if (s->kind == K_TUNER) {
		// its streams are on port 5004 of its address (its base URL, without a port of its own)
		const char *base = tuner.found ? tuner.base : s->base;
		if (strncmp(base, "http://", 7)) return false;
		int host = (int)strcspn(base + 7, ":/");
		snprintf(url, n, "http://%.*s:5004/auto/v%s", host, base + 7, s->value);
	} else {
		snprintf(url, n, "%s", s->value);
	}
	return true;
}

// The first station, played as Radio opens: tried again for a while if it fails, as at startup the network may not be up yet (Now Playing showing it meanwhile)
static uint64_t tries_until, retry_at;
#define FIRST_TRIES_MS 90000
#define RETRY_MS 3000

// What's playing, kept (its place), for Radio reopened by the interface (for a change of sound output) to carry on with
static void playing_keep(int i) {
	char p[300];
	snprintf(p, sizeof p, "%s/playing.txt", home_dir);
	if (i < 0) { unlink(p); return; }
	FILE *f = fopen(p, "w");
	if (f) { fprintf(f, "%d\n", st[i].slot); fclose(f); }
}

// by_itself: not chosen by a finger (as Radio opens, or is reopened), so it waits while AirPlay plays
static void play_as(int i, bool by_itself) {
	if (i < 0 || i >= n_st) return;
	struct station *s = &st[i];
	char url[700];
	if (!station_url(i, url, sizeof url)) return;
	playing = i;
	held = false;
	tries_until = retry_at = 0; // (the first station's tries are its own: set again after, for it)
	np_line[0] = 0;
	player_play(url, s->kind == K_TUNER);
	last_state = P_CONNECTING; // (a start that's failed already is news)
	np_station(i, by_itself);
	playing_keep(i);
	beat_at = now_ms() + 5000;
	redraw();
}
// Chosen by a finger: its logo looked for now if it's due (not looked for today), so it comes as it plays
static void play(int i) {
	play_as(i, false);
	if (i >= 0 && i < n_st && logo_wanted(&st[i])) logo_start(i);
}

static void stop(void) {
	tries_until = retry_at = 0;
	if (playing < 0) return;
	player_stop();
	last_state = P_STOPPED;
	if (!held) np_end();
	playing = -1;
	held = false;
	np_line[0] = 0;
	playing_keep(-1);
	redraw();
}

// The player's news: its state, and the title as it changes
static void player_news(void) {
	int s = player_state();
	if (player_title(np_line, sizeof np_line, &title_seen) && playing >= 0 && !held) np_title(np_line);
	if (s != last_state) {
		if (s == P_FAILED && playing >= 0 && !held) {
			if (now_ms() < tries_until) retry_at = now_ms() + RETRY_MS; // (the first station, as Radio opened: again in a moment)
			else np_end(); // (nothing playing: Now Playing goes)
		}
		last_state = s;
	}
	redraw();
}

/* ---- the home screen: the stations ---- */

static const char *station_line(int i, uint32_t *c) {
	*c = C_DIM;
	if (i == playing) {
		if (held) return "Stopped for AirPlay";
		int s = player_state();
		if (s == P_CONNECTING || (s == P_FAILED && retry_at)) return "Connecting...";
		if (s == P_FAILED) { *c = C_WARN; return player_error()[0] ? player_error() : "We couldn't play this station."; }
		if (s == P_PLAYING) { if (np_line[0]) { *c = C_TEXT; return np_line; } return "Playing"; }
	}
	return st[i].kind == K_TUNER ? "Tuner" : "Internet"; // (its channel or address: on its sheet)
}

/* A card lifted to move it: it follows the finger, and the others make room where it would go */
static struct {
	int i;              // the station, or -1
	bool moved;         // dragged (not just held): let go, it's put down; else its sheet opens
	double gx, gy;      // where the finger has it
	double fx, fy;      // the finger
	double x0, y0;      // where the finger lifted it
	int to;             // the place it would go
	uint64_t still_at;  // held still till then, unmoved: its sheet instead
} lift = { .i = -1 };
static bool cards_moving;

static void cell_xy(int k, double *x, double *y) {
	*x = MARGIN + (k % COLS) * (CARD_W3 + GAP);
	*y = TOP + (k / COLS) * (CARD_H + GAP);
}

static int rows_used(void) { // down to the last row with a station in it
	int m = -1;
	for (int i = 0; i < n_st; i++) if (st[i].slot > m) m = st[i].slot;
	return m / COLS + 1;
}

// Put down in a place: swapped with what's there, so nothing else moves
static void station_place(int i, int to) {
	if (i < 0 || i >= n_st || to < 0 || to >= SLOTS_MAX || st[i].slot == to) return;
	int o = station_at(to);
	if (o >= 0) st[o].slot = st[i].slot;
	st[i].slot = to;
	stations_save();
	if (playing >= 0) playing_keep(playing); // (it, or the one it swapped with, may be what's playing)
}

// (up: the lifted copy; lit: the one it would swap with)
static void draw_card(uint32_t *fb, int i, int x, int y, bool up, bool lit) {
	struct station *s = &st[i];
	bool on = i == playing && !held, p = lit || (!up && is_pressed(T_STATION, i));
	int r = radius(CARD_H), ct = up ? 0 : CLIP_TOP;
	uint32_t bg = on ? (p ? C_PRESSED_CARD : C_CARD) : up ? C_GREY : p ? C_PRESSED_CARD : C_CARD;
	if (on) {
		fill_round(fb, x, y, CARD_W3, CARD_H, r, C_ACCENT, 255);
		fill_round(fb, x + 2, y + 2, CARD_W3 - 4, CARD_H - 4, r - 2, bg, 255);
	} else {
		fill_round(fb, x, y, CARD_W3, CARD_H, r, bg, 255);
	}
	int lx = x + (CARD_H - THUMB) / 2, ly = y + (CARD_H - THUMB) / 2;
	if (s->first) { // played as Radio opens: an accent ring round its logo, 2 px out, as the interface marks the app that opens at startup
		int o = RING_PAD + RING_W;
		fill_round(fb, lx - o, ly - o, THUMB + 2 * o, THUMB + 2 * o, THUMB_R + o, C_ACCENT, 255);
		fill_round(fb, lx - RING_PAD, ly - RING_PAD, THUMB + 2 * RING_PAD, THUMB + 2 * RING_PAD, THUMB_R + RING_PAD, bg, 255);
	}
	if (!s->thumb && !s->thumb_tried) {
		char path[300];
		logo_path(s, path, sizeof path);
		s->thumb = logo_thumb(path, THUMB);
		s->thumb_tried = true;
	}
	if (s->thumb) blit_round(fb, lx, ly, THUMB, s->thumb, THUMB_R, ct, H);
	else { // none: where it comes from, instead
		fill_round(fb, lx, ly, THUMB, THUMB, THUMB_R, up ? C_CARD : C_BG, 255);
		if (ly + THUMB / 2 - 12 >= ct) icon(fb, ICON24, s->kind == K_TUNER ? "antenna" : "globe", lx + THUMB / 2 - 12, ly + THUMB / 2, C_DIM);
	}
	int tx = lx + THUMB + 12, tw = x + CARD_W3 - 12 - tx;
	text(fb, F20, s->name, tx, y + CARD_H / 2 - 10, C_TEXT, tw, ct, H);
	uint32_t lc;
	const char *line = station_line(i, &lc);
	text(fb, F14, line, tx, y + CARD_H / 2 + 15, lc, tw, ct, H);
}

static void draw_home(uint32_t *fb) {
	struct scroller *s = &sc[S_HOME];
	int rows = rows_used() + (lift.i >= 0 && lift.moved); // (lifted: a row more, to put it in)
	sc_limit(s, rows * (CARD_H + GAP) + FOOT, H - TOP);
	cards_moving = false;
	if (lift.i >= 0 && lift.moved) {
		// near the top or the foot, with more that way: it scrolls
		double v = lift.fy < CLIP_TOP + 30 ? -8 : lift.fy > H - FOOT - 10 ? 8 : 0, p = s->pos + v;
		p = p < 0 ? 0 : p > s->max ? s->max : p;
		if (p != s->pos) { s->pos = p; s->anim.on = false; cards_moving = true; }
		// where it would go: the place under the middle of the card
		double cx = lift.fx - lift.gx + CARD_W3 / 2.0, cy = lift.fy - lift.gy + CARD_H / 2.0 + s->pos;
		int col = (int)((cx - MARGIN + GAP / 2.0) / (CARD_W3 + GAP)), row = (int)floor((cy - TOP + GAP / 2.0) / (CARD_H + GAP));
		col = col < 0 ? 0 : col >= COLS ? COLS - 1 : col;
		row = row < 0 ? 0 : row >= rows ? rows - 1 : row;
		lift.to = row * COLS + col;
	}
	int off = (int)sc_pos(s);
	int over = lift.i >= 0 && lift.moved ? station_at(lift.to) : -1; // what it would swap with
	if (lift.i >= 0 && lift.moved && (over < 0 || over == lift.i)) { // an empty place (or its own): lit
		double tx, ty;
		cell_xy(lift.to, &tx, &ty);
		int x = (int)tx, y = (int)ty - off;
		if (y < H && y + CARD_H > CLIP_TOP) fill_round(fb, x, y, CARD_W3, CARD_H, radius(CARD_H), C_PRESSED_CARD, 255);
	}
	for (int i = 0; i < n_st; i++) {
		struct station *c = &st[i];
		double tx, ty;
		cell_xy(c->slot, &tx, &ty);
		if (!c->placed) { c->ax = tx; c->ay = ty; c->placed = true; }
		else if (i != lift.i) { // (eased there: the others moving aside, or one put down settling)
			c->ax += (tx - c->ax) * 0.3;
			c->ay += (ty - c->ay) * 0.3;
			if (fabs(tx - c->ax) < 0.5 && fabs(ty - c->ay) < 0.5) { c->ax = tx; c->ay = ty; }
			else cards_moving = true;
		}
		if (i == lift.i) { // where it was, faded (unless it's going back there)
			int x = (int)tx, y = (int)ty - off;
			if (lift.to != c->slot && y < H && y + CARD_H > CLIP_TOP) fill_round(fb, x, y, CARD_W3, CARD_H, radius(CARD_H), C_CARD, 90);
			continue;
		}
		int x = (int)lround(c->ax), y = (int)lround(c->ay) - off;
		if (y > H || y + CARD_H < CLIP_TOP) continue;
		draw_card(fb, i, x, y, false, i == over);
		int y0 = y < CLIP_TOP ? CLIP_TOP : y; // (cut at the header, which is drawn over it anyway)
		if (lift.i < 0) target(x, y0, CARD_W3, y + CARD_H - y0, T_STATION, i);
	}
	// the header, over what's scrolled under it (its title as each screen has its own, though the status bar names Radio too)
	fill(fb, 0, 0, W, CLIP_TOP, C_BG);
	header_title(fb, "Radio", TITLE_X, 300);
	int right = HEAD_R;
	right -= button(fb, right - button_w("Add"), HEAD_Y, "Add", playing >= 0 ? 1 : 0, T_ADD, 0) + 20;
	if (playing >= 0 && !held) button(fb, right - button_w("Stop"), HEAD_Y, "Stop", 0, T_STOP, 0);
	if (lift.i >= 0) draw_card(fb, lift.i, (int)lround(lift.fx - lift.gx), (int)lround(lift.fy - lift.gy), true, false); // (over everything, the header too)
	if (!n_st) {
		icon(fb, ICON40, "boom-box", W / 2 - 20, H / 2 - 50, C_DIM);
		const char *t = "No stations yet";
		text(fb, F28, t, (W - text_width(F28, t)) / 2, H / 2 + 10, C_TEXT, 0, 0, H);
		text_wrap_centred(fb, F20, "Tap Add to choose some, from a tuner on your network or from the internet. Touch and hold a station to move it, rename it or remove it.", (W - 560) / 2, H / 2 + 60, 560, 28, C_DIM);
	}
}

/* ---- Add: where from ---- */

static void choice_row(uint32_t *fb, int y, const char *ic, const char *title, const char *sub, int id) {
	bool p = is_pressed(id, 0);
	fill_round(fb, MARGIN, y, W - 2 * MARGIN, CARD_H, radius(CARD_H), p ? C_PRESSED_CARD : C_CARD, 255);
	icon(fb, ICON24, ic, MARGIN + 22, y + CARD_H / 2, C_ACCENT);
	text(fb, F20, title, MARGIN + 66, y + CARD_H / 2 - 10, C_TEXT, W - 2 * MARGIN - 110, 0, H);
	text(fb, F14, sub, MARGIN + 66, y + CARD_H / 2 + 15, C_DIM, W - 2 * MARGIN - 110, 0, H);
	icon(fb, ICON24, "chevron-right", W - MARGIN - 40, y + CARD_H / 2, C_DIM);
	target(MARGIN, y, W - 2 * MARGIN, CARD_H, id, 0);
}

static void draw_add(uint32_t *fb) {
	back_button(fb, "Radio");
	header_title(fb, "Add stations", BACK_X + BACK_W + 20, 400);
	int y = TOP;
	if (tuner.found) {
		char sub[160];
		snprintf(sub, sizeof sub, tuner.n == 1 ? "%s, with 1 radio station" : "%s, with %d radio stations", tuner.model, tuner.n);
		choice_row(fb, y, "antenna", "From your tuner", sub, T_FROM_TUNER);
		y += CARD_H + GAP;
	}
	choice_row(fb, y, "search", "Search", "Stations from around the world, in Radio Browser's directory", T_FROM_SEARCH);
	y += CARD_H + GAP;
	choice_row(fb, y, "link", "By address", "A stream's web address, as a station gives it", T_FROM_ADDRESS);
	y += CARD_H + GAP;
	if (atomic_load(&disc_state) == 1 && !tuner.found) text(fb, F14, "Looking for a tuner on your network...", MARGIN + 2, y + 12, C_DIM, 0, 0, H);
}

/* ---- a list to choose from: a tuner's channels, or what a search found ---- */

// A row: its name and a line under it (or none), and a tick if it's one of ours already (a tap adds it, or takes it away)
static void choose_row(uint32_t *fb, int y, const char *name, const char *sub, bool have, int id, int arg) {
	if (y > H || y + ROW_H < CLIP_TOP) return;
	bool p = is_pressed(id, arg);
	int y0 = y < CLIP_TOP ? CLIP_TOP : y;
	if (p) fill(fb, 0, y0, W, y + ROW_H - y0, C_PRESSED_CARD);
	int tw = W - 2 * MARGIN - 56;
	if (sub && sub[0]) {
		text(fb, F20, name, MARGIN, y + 22, C_TEXT, tw, CLIP_TOP, H);
		text(fb, F14, sub, MARGIN, y + 45, C_DIM, tw, CLIP_TOP, H);
	} else {
		text(fb, F20, name, MARGIN, y + ROW_H / 2, C_TEXT, tw, CLIP_TOP, H);
	}
	if (y + ROW_H / 2 - 12 >= CLIP_TOP) icon(fb, ICON24, have ? "check" : "plus", W - MARGIN - 24, y + ROW_H / 2, have ? C_ACCENT : C_DIM);
	if (y + ROW_H < H) fill(fb, MARGIN, y + ROW_H - 1, W - 2 * MARGIN, 1, C_CARD);
	target(0, y0, W, y + ROW_H - y0, id, arg);
}

static void draw_tuner(uint32_t *fb) {
	struct scroller *s = &sc[S_TUNER];
	sc_limit(s, tuner.n * ROW_H + FOOT, H - TOP);
	int off = (int)sc_pos(s);
	for (int c = 0; c < tuner.n; c++) {
		char name[160];
		snprintf(name, sizeof name, "%s", tuner.ch[c].name);
		choose_row(fb, TOP + c * ROW_H - off, name, tuner.ch[c].number, find_station(K_TUNER, tuner.ch[c].number) >= 0, T_CHANNEL, c);
	}
	fill(fb, 0, 0, W, CLIP_TOP, C_BG);
	back_button(fb, "Add");
	header_title(fb, tuner.model, BACK_X + BACK_W + 20, HEAD_R - (BACK_X + BACK_W + 20));
	if (!tuner.n) text_wrap_centred(fb, F20, "This tuner has no radio stations in its channel list. Its own app can scan for them again.", (W - 560) / 2, 220, 560, 28, C_DIM);
}

/* ---- the keyboard (the interface's, drawn here, as Photos draws it), for a search or an address ---- */

#define KB_KEY_H 44 // (as the interface's own, near enough: with the status bar, room for the field's line above it)
#define KB_GAP 5
#define KB_H (5 * KB_KEY_H + 6 * KB_GAP)
#define KB_Y (H - FOOT - KB_H)
enum { K_SHIFT = 1, K_BACK, K_LAYER };
struct kkey { const char *s; int u; }; // a key and its width in half keys; s NULL: a gap
#define K(c) { c, 2 }
static const struct kkey kb_rows[3][5][12] = {
	{ // letters
		{ K("1"), K("2"), K("3"), K("4"), K("5"), K("6"), K("7"), K("8"), K("9"), K("0") },
		{ K("q"), K("w"), K("e"), K("r"), K("t"), K("y"), K("u"), K("i"), K("o"), K("p") },
		{ { NULL, 1 }, K("a"), K("s"), K("d"), K("f"), K("g"), K("h"), K("j"), K("k"), K("l"), { NULL, 1 } },
		{ { "\1", 3 }, K("z"), K("x"), K("c"), K("v"), K("b"), K("n"), K("m"), { "\2", 3 } },
		{ { "\3", 4 }, K("/"), K(":"), { " ", 8 }, K("."), K("-") },
	},
	{ // capitals
		{ K("1"), K("2"), K("3"), K("4"), K("5"), K("6"), K("7"), K("8"), K("9"), K("0") },
		{ K("Q"), K("W"), K("E"), K("R"), K("T"), K("Y"), K("U"), K("I"), K("O"), K("P") },
		{ { NULL, 1 }, K("A"), K("S"), K("D"), K("F"), K("G"), K("H"), K("J"), K("K"), K("L"), { NULL, 1 } },
		{ { "\1", 3 }, K("Z"), K("X"), K("C"), K("V"), K("B"), K("N"), K("M"), { "\2", 3 } },
		{ { "\3", 4 }, K("/"), K(":"), { " ", 8 }, K("."), K("-") },
	},
	{ // the rest
		{ K("1"), K("2"), K("3"), K("4"), K("5"), K("6"), K("7"), K("8"), K("9"), K("0") },
		{ K("!"), K("@"), K("#"), K("$"), K("%"), K("^"), K("&"), K("*"), K("("), K(")") },
		{ K("-"), K("_"), K("="), K("+"), K("["), K("]"), K("{"), K("}"), K("?"), K("|") },
		{ K("~"), K(";"), K("'"), K("\""), K("<"), K(">"), K(","), { "\2", 5 } },
		{ { "\3", 4 }, K("/"), K(":"), { " ", 8 }, K("."), K("_") },
	},
};
#undef K

static char field[FIELD_MAX + 1], field_msg[200];
static bool kb_open;
static enum { SHIFT_OFF, SHIFT_ONCE, SHIFT_LOCK } kb_shift;
static bool kb_syms;
static uint64_t kb_repeat_at;

static void kb_press(const char *k) {
	size_t n = strlen(field);
	field_msg[0] = 0;
	if (k[0] == K_BACK) {
		while (n && ((unsigned char)field[n - 1] & 0xc0) == 0x80) n--;
		if (n) n--;
		field[n] = 0;
	} else if (k[0] == K_SHIFT) {
		kb_shift = kb_shift == SHIFT_OFF ? SHIFT_ONCE : kb_shift == SHIFT_ONCE ? SHIFT_LOCK : SHIFT_OFF;
	} else if (k[0] == K_LAYER) {
		kb_syms = !kb_syms;
		kb_shift = SHIFT_OFF;
	} else if (n + strlen(k) <= FIELD_MAX) {
		strcat(field, k);
		if (kb_shift == SHIFT_ONCE) kb_shift = SHIFT_OFF;
	}
	redraw();
}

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

// The field, with its button beside it (go: its label, role as button()'s), and a line under it; returns the line's middle
static int draw_field(uint32_t *fb, const char *go, int role, const char *hint, bool hint_warn) {
	int fy = HEAD_Y + BTN_H + 16, gw = button_w(go), fw = W - 2 * MARGIN - gw - 12;
	button(fb, W - MARGIN - gw, fy, go, role, T_GO, 0);
	fill_round(fb, MARGIN, fy, fw, BTN_H, radius(BTN_H), kb_open ? C_ACCENT : C_GREY, 255);
	fill_round(fb, MARGIN + 2, fy + 2, fw - 4, BTN_H - 4, radius(BTN_H) - 2, C_CARD, 255);
	const char *shown = field; // (the end of it, if it's longer than the field)
	int room = fw - 28 - 6;
	while (*shown && text_width(F20, shown) > room) { shown++; while (((unsigned char)*shown & 0xc0) == 0x80) shown++; }
	int tw = text(fb, F20, shown, MARGIN + 14, fy + BTN_H / 2, C_TEXT, 0, 0, H);
	if (kb_open) fill(fb, MARGIN + 14 + tw + 2, fy + 12, 2, BTN_H - 24, C_ACCENT);
	target(MARGIN, fy, fw, BTN_H, T_FIELD, 0);
	int ly = fy + BTN_H + 16;
	if (hint && hint[0]) text(fb, F14, hint, MARGIN + 2, ly, hint_warn ? C_WARN : C_DIM, W - 2 * MARGIN, 0, H);
	return ly;
}

static void field_open(int s, const char *start) {
	snprintf(field, sizeof field, "%s", start);
	field_msg[0] = 0;
	kb_open = true;
	kb_shift = SHIFT_OFF;
	kb_syms = false;
	screen = s;
	pressed = -1;
	redraw();
}

/* ---- Search ---- */

#define LIST_TOP (HEAD_Y + BTN_H + 16 + BTN_H + 36) // a search's results: below the field and its line

static void search_go(void) {
	char q[FIELD_MAX + 1];
	snprintf(q, sizeof q, "%s", field);
	char *a = q, *e = q + strlen(q);
	while (*a == ' ') a++;
	while (e > a && e[-1] == ' ') *--e = 0;
	if (!*a || atomic_load(&search_state)) return;
	snprintf(search_q, sizeof search_q, "%s", a);
	atomic_store(&search_state, 1);
	if (pthread_create(&search_th, NULL, search_run, NULL) != 0) { atomic_store(&search_state, 0); return; }
	kb_open = false;
	sc[S_SEARCH].pos = 0;
	redraw();
}

static bool search_take(void) {
	if (atomic_load(&search_state) != 2) return false;
	pthread_join(search_th, NULL);
	free(found);
	found = n_found_new > 0 ? found_new : NULL;
	if (n_found_new <= 0) free(found_new);
	found_new = NULL;
	n_found = n_found_new;
	snprintf(search_shown, sizeof search_shown, "%s", search_q);
	atomic_store(&search_state, 0);
	return true;
}

static void draw_search(uint32_t *fb) {
	struct scroller *s = &sc[S_SEARCH];
	bool busy = atomic_load(&search_state) != 0;
	if (!kb_open && n_found > 0) {
		sc_limit(s, n_found * ROW_H + FOOT, H - LIST_TOP);
		int off = (int)sc_pos(s);
		for (int i = 0; i < n_found; i++)
			choose_row(fb, LIST_TOP + i * ROW_H - off, found[i].name, found[i].where, find_station(K_WEB, found[i].url) >= 0, T_FOUND, i);
		fill(fb, 0, 0, W, LIST_TOP, C_BG);
	}
	back_button(fb, "Add");
	header_title(fb, "Search", BACK_X + BACK_W + 20, 400);
	char hint[400];
	bool warn = false;
	if (busy) snprintf(hint, sizeof hint, "Searching...");
	else if (n_found == -1) { snprintf(hint, sizeof hint, "We couldn't reach Radio Browser. Please try again in a moment."); warn = true; }
	else if (n_found == 0) snprintf(hint, sizeof hint, "Nothing found for \"%.200s\". Try part of its name.", search_shown);
	else if (n_found > 0 && !kb_open) snprintf(hint, sizeof hint, "Tap a station to add it. The most listened to come first.");
	else snprintf(hint, sizeof hint, "A station's name, or part of it, such as Classic or BBC.");
	draw_field(fb, "Search", field[0] && !busy ? 0 : 3, hint, warn);
	if (kb_open) draw_keyboard(fb);
}

/* ---- By address ---- */

static bool probing;

static void address_go(void) {
	if (probing) return;
	char *a = field;
	while (*a == ' ') a++;
	size_t n = strlen(a);
	while (n && a[n - 1] == ' ') a[--n] = 0;
	if (strncasecmp(a, "http://", 7) && strncasecmp(a, "https://", 8)) {
		snprintf(field_msg, sizeof field_msg, "An address starts with http:// or https://.");
		redraw();
		return;
	}
	if (find_station(K_WEB, a) >= 0) {
		snprintf(field_msg, sizeof field_msg, "That station's in your list already.");
		redraw();
		return;
	}
	memmove(field, a, n + 1);
	probing = true;
	kb_open = false;
	probe_start(field);
	redraw();
}

// The address played: it's added, under the name it gives itself, else its server's
static void probe_news(void) {
	if (!probing) return;
	char name[128];
	int r = probe_result(name, sizeof name);
	if (!r) return;
	probing = false;
	if (r < 0) {
		snprintf(field_msg, sizeof field_msg, "We couldn't play anything at that address. Please check it and try again.");
		kb_open = true;
		redraw();
		return;
	}
	if (!name[0]) {
		const char *h = strstr(field, "://");
		h = h ? h + 3 : field;
		snprintf(name, sizeof name, "%.*s", (int)strcspn(h, "/:?"), h);
	}
	int ni = station_add(K_WEB, name, field, NULL);
	stations_save();
	logo_start(-1);
	screen = S_HOME;
	pressed = -1;
	if (ni >= 0) { // (to it, if it's below what shows)
		double x, y, p = sc[S_HOME].pos;
		cell_xy(st[ni].slot, &x, &y);
		if (y + CARD_H > p + H - FOOT) sc_anim(&sc[S_HOME], y + CARD_H + GAP + FOOT - H, 400);
		else if (y < p + TOP) sc_anim(&sc[S_HOME], y - TOP, 400);
	}
	redraw();
}

static void draw_address(uint32_t *fb) {
	back_button(fb, "Add");
	header_title(fb, "By address", BACK_X + BACK_W + 20, 400);
	const char *hint = probing ? "Checking the address..." : field_msg[0] ? field_msg : "The address of the stream itself, such as http://example.com:8000/live.mp3";
	draw_field(fb, "Add", field[0] && !probing ? 0 : 3, hint, field_msg[0] != 0 && !probing);
	if (kb_open) draw_keyboard(fb);
}

/* ---- a station's sheet (touched and held): renaming or removing it ---- */

#define CARD_W 580 // (three buttons across)
#define SW_W 72     // a switch, as the interface's are
#define SW_H 38

static void draw_switch(uint32_t *fb, int x, int y, bool on) {
	fill_round(fb, x, y, SW_W, SW_H, SW_H / 2, on ? C_ACCENT : 0x2f3237, 255); // (off, as the interface's switches are on a card)
	int k = SW_H - 8;
	fill_round(fb, on ? x + SW_W - 4 - k : x + 4, y + 4, k, k, k / 2, 0xffffff, 255);
}
#define CARD_PAD 24
#define CARD_GAP 18

static void draw_ask(uint32_t *fb) {
	fill_round(fb, 0, 0, W, H, 0, 0x000000, 153);
	target(0, 0, W, H, T_SCRIM, 0);
	if (ask.i < 0 || ask.i >= n_st) return;
	// where it comes from, which the card leaves out
	char body[700];
	struct station *a = &st[ask.i];
	if (a->kind == K_TUNER) snprintf(body, sizeof body, "From the tuner, on %s.", a->value);
	else snprintf(body, sizeof body, "From %s", a->value);
	int lines = text_wrap(fb, F20, body, 0, 0, CARD_W - 2 * CARD_PAD, 28, C_DIM, false);
	// three lines at most (an address can be long), ending in ... (first near enough, by the share that fits, then a few characters at a time)
	for (size_t len = strlen(body), first = 1; lines > 3 && len > 8; first = 0) {
		len = first ? len * 3 / (size_t)lines : len - 4;
		while (len && (body[len] & 0xc0) == 0x80) len--; // (not part way through a character)
		snprintf(body + len, sizeof body - len, "...");
		lines = text_wrap(fb, F20, body, 0, 0, CARD_W - 2 * CARD_PAD, 28, C_DIM, false);
	}
	// then a switch: played as Radio opens (as the interface's own sheet has Open at startup)
	int nw = CARD_W - 2 * CARD_PAD - SW_W - 24, rh = SW_H;
	int ch = CARD_PAD + 36 + CARD_GAP + lines * 28 + CARD_GAP + rh + CARD_GAP + BTN_H + CARD_PAD;
	int x0 = (W - CARD_W) / 2, y0 = (H - ch) / 2;
	fill_round(fb, x0, y0, CARD_W, ch, 18, C_CARD, 255);
	target(x0, y0, CARD_W, ch, T_NONE, 0);
	text(fb, F28, st[ask.i].name, x0 + CARD_PAD, y0 + CARD_PAD + 18, C_TEXT, CARD_W - 2 * CARD_PAD, 0, H);
	text_wrap(fb, F20, body, x0 + CARD_PAD, y0 + CARD_PAD + 36 + CARD_GAP + 14, CARD_W - 2 * CARD_PAD, 28, C_DIM, true);
	int ry = y0 + CARD_PAD + 36 + CARD_GAP + lines * 28 + CARD_GAP;
	text(fb, F20, "Play when Radio opens", x0 + CARD_PAD, ry + rh / 2, C_TEXT, nw, 0, H);
	draw_switch(fb, x0 + CARD_W - CARD_PAD - SW_W, ry + (rh - SW_H) / 2, a->first);
	target(x0, ry - CARD_GAP / 2, CARD_W, rh + CARD_GAP, T_FIRST, 0); // (the whole row)
	// Rename, the likelier, bottom right with Cancel to its left; Remove apart, bottom left
	int by = y0 + ch - CARD_PAD - BTN_H, w2 = button_w("Rename"), w1 = button_w("Cancel");
	button(fb, x0 + CARD_W - CARD_PAD - w2, by, "Rename", 0, T_ASK, 2);
	button(fb, x0 + CARD_W - CARD_PAD - w2 - 12 - w1, by, "Cancel", 1, T_ASK, 0);
	button(fb, x0 + CARD_PAD, by, "Remove", 2, T_ASK, 1);
}

/* ---- Rename ---- */

static int renaming = -1;

static void draw_rename(uint32_t *fb) {
	back_button(fb, "Radio");
	header_title(fb, "Rename", BACK_X + BACK_W + 20, 400);
	if (renaming < 0 || renaming >= n_st) return;
	struct station *r = &st[renaming];
	char hint[300];
	if (field_msg[0]) snprintf(hint, sizeof hint, "%s", field_msg);
	else if (r->kind == K_TUNER && strcmp(r->name, r->own)) snprintf(hint, sizeof hint, "The tuner calls it %.120s, on %.20s.", r->own, r->value);
	else if (r->kind == K_TUNER) snprintf(hint, sizeof hint, "From the tuner, on %.20s.", r->value);
	else snprintf(hint, sizeof hint, "From %.250s", r->value);
	draw_field(fb, "Save", field[0] ? 0 : 3, hint, field_msg[0] != 0);
	if (kb_open) draw_keyboard(fb);
}

static void rename_go(void) {
	if (renaming < 0 || renaming >= n_st) return;
	char *a = field;
	while (*a == ' ') a++;
	size_t n = strlen(a);
	while (n && a[n - 1] == ' ') a[--n] = 0;
	if (!n) { snprintf(field_msg, sizeof field_msg, "A station needs a name."); redraw(); return; }
	struct station *r = &st[renaming];
	snprintf(r->name, sizeof r->name, "%s", a);
	clean(r->name);
	stations_save();
	if (renaming == playing && !held && (player_state() != P_FAILED || retry_at)) np_station(renaming, false); // (Now Playing, under its new name: unless it's failed, and Now Playing's gone)
	renaming = -1;
	screen = S_HOME;
	pressed = -1;
	redraw();
}

static void station_remove(int i) {
	if (i < 0 || i >= n_st) return;
	if (i == playing) stop();
	// its logo, unless another station has the same one (it's known by the tuner's name for the channel, or the address)
	char lp[300], o[300];
	logo_path(&st[i], lp, sizeof lp);
	bool shared = false;
	for (int j = 0; j < n_st && !shared; j++) if (j != i) { logo_path(&st[j], o, sizeof o); shared = !strcmp(o, lp); }
	if (!shared) unlink(lp);
	free(st[i].thumb);
	memmove(&st[i], &st[i + 1], (size_t)(n_st - i - 1) * sizeof *st);
	n_st--;
	if (playing > i) playing--;
	stations_save();
}

/* ---- the frame ---- */

static bool moving(void) { return sc[screen].anim.on || (screen == S_HOME && cards_moving); }

static void draw(uint32_t *fb) {
	n_targets = 0;
	fill(fb, 0, 0, W, H, C_BG);
	switch (screen) {
	case S_HOME: draw_home(fb); break;
	case S_ADD: draw_add(fb); break;
	case S_TUNER: draw_tuner(fb); break;
	case S_SEARCH: draw_search(fb); break;
	case S_ADDRESS: draw_address(fb); break;
	case S_RENAME: draw_rename(fb); break;
	}
	if (ask.kind) draw_ask(fb);
}

/* ---- touch ---- */

#define DRAG_PX 12
#define HOLD_MS 400 // (the interface's long press)
static struct {
	bool down, dragging;
	double x0, y0, x, y, start_pos;
	double vy[4], vt[4]; int nv;
	uint64_t hold_at;
} touch;

static void go(int s) { screen = s; pressed = -1; redraw(); }

static bool scrolls(void) {
	if (ask.kind) return false;
	return screen == S_HOME || screen == S_TUNER || (screen == S_SEARCH && !kb_open && n_found > 0);
}

static void tap(struct target *t) {
	switch (t->id) {
	case T_BACK:
		if (screen == S_ADD || screen == S_RENAME) go(S_HOME);
		else { if (screen == S_ADDRESS) { probe_cancel(); probing = false; } go(S_ADD); }
		break;
	case T_ADD:
		disc_start(); // (again: a tuner switched on since, or moved)
		go(S_ADD);
		break;
	case T_STOP: stop(); break;
	case T_STATION:
		if (t->arg == playing && !held && player_state() != P_FAILED) break; // (playing already: Stop's at the top)
		play(t->arg);
		break;
	case T_FROM_TUNER: sc[S_TUNER].pos = 0; go(S_TUNER); break;
	case T_FROM_SEARCH: field_open(S_SEARCH, search_shown); break;
	case T_FROM_ADDRESS: field_open(S_ADDRESS, "http://"); break;
	case T_CHANNEL: {
		if (t->arg >= tuner.n) break;
		struct tuner_channel *c = &tuner.ch[t->arg];
		int i = find_station(K_TUNER, c->number);
		if (i >= 0) station_remove(i);
		else { station_add(K_TUNER, c->name, c->number, tuner.base); stations_save(); logo_start(-1); }
		redraw();
		break;
	}
	case T_FOUND: {
		if (t->arg >= n_found) break;
		struct found_station *f = &found[t->arg];
		int i = find_station(K_WEB, f->url);
		if (i >= 0) station_remove(i);
		else {
			int ni = station_add(K_WEB, f->name, f->url, NULL);
			if (ni >= 0) snprintf(st[ni].hint, sizeof st[ni].hint, "%s", f->logo);
			stations_save();
			logo_start(-1);
			// (Radio Browser asks apps to say when a station's chosen: how it knows which are listened to)
			char *u = strdup(f->uuid);
			pthread_t ct;
			if (u && pthread_create(&ct, NULL, click_run, u) == 0) pthread_detach(ct);
			else free(u);
		}
		redraw();
		break;
	}
	case T_FIELD: kb_open = true; redraw(); break;
	case T_GO: if (screen == S_SEARCH) search_go(); else if (screen == S_RENAME) rename_go(); else address_go(); break;
	case T_SCRIM: ask.kind = ASK_NONE; redraw(); break;
	case T_FIRST: // (one at most: on here, it's off on any other)
		if (!ask.kind || ask.i < 0 || ask.i >= n_st) break; // (the sheet gone already: a tap from before it was drawn again)
		{
			bool on = !st[ask.i].first;
			for (int i = 0; i < n_st; i++) st[i].first = false;
			st[ask.i].first = on;
		}
		stations_save();
		redraw();
		break;
	case T_ASK:
		if (!ask.kind) break; // (gone already, as above)
		if (t->arg == 1) station_remove(ask.i);
		ask.kind = ASK_NONE;
		if (t->arg == 2 && ask.i >= 0 && ask.i < n_st) { renaming = ask.i; field_open(S_RENAME, st[ask.i].name); }
		redraw();
		break;
	}
}

static void kb_down(int arg) {
	const struct kkey *k = kb_key(arg / 16, arg % 16);
	if (!k || !k->s) return;
	kb_press(k->s);
	kb_repeat_at = k->s[0] == K_BACK ? now_ms() + 500 : 0;
}

static void pointer(const struct pointer_ev *e) {
	double x = e->x, y = e->y;
	if (e->kind == 1) {
		touch.down = true;
		touch.dragging = false;
		touch.x0 = touch.x = x;
		touch.y0 = touch.y = y;
		touch.nv = 0;
		if (scrolls()) { sc[screen].pos = sc_pos(&sc[screen]); sc[screen].anim.on = false; touch.start_pos = sc[screen].pos; }
		pressed = hit(x, y);
		if (pressed >= 0) press = targets[pressed];
		if (pressed >= 0 && targets[pressed].id == T_KB) kb_down(targets[pressed].arg);
		touch.hold_at = pressed >= 0 && targets[pressed].id == T_STATION && !ask.kind ? now_ms() + HOLD_MS : 0;
		redraw();
		return;
	}
	if (!touch.down) return;
	if (lift.i >= 0) { // a card lifted: it follows the finger, and nothing scrolls but by the edges
		if (!lift.moved && hypot(x - lift.x0, y - lift.y0) > DRAG_PX) { lift.moved = true; lift.still_at = 0; }
		if (lift.moved) { lift.fx = x; lift.fy = y; } // (till then it stays put, not shaking with the finger's small movements, as the home screen's tiles do)
		if (e->kind != 2) { if (lift.moved) redraw(); return; }
		touch.down = false;
		touch.hold_at = 0;
		int i = lift.i;
		if (lift.moved) { // put down where it was going, settling there from where it's let go
			st[i].ax = lift.fx - lift.gx;
			st[i].ay = lift.fy - lift.gy + sc_pos(&sc[S_HOME]);
			lift.i = -1;
			station_place(i, lift.to);
		} else { // let go without moving: its sheet
			lift.i = -1;
			ask.kind = ASK_STATION;
			ask.i = i;
		}
		pressed = -1;
		redraw();
		return;
	}
	if (touch.nv == 4) { memmove(touch.vy, touch.vy + 1, 3 * sizeof *touch.vy); memmove(touch.vt, touch.vt + 1, 3 * sizeof *touch.vt); touch.nv = 3; }
	touch.vy[touch.nv] = y; touch.vt[touch.nv] = e->ms; touch.nv++;
	touch.x = x;
	touch.y = y;
	if (e->kind == 0) {
		if (!touch.dragging && scrolls() && fabs(y - touch.y0) > DRAG_PX) {
			touch.dragging = true;
			touch.start_pos = sc[screen].pos = sc_pos(&sc[screen]); // (from where it is now: it may have come to scroll since the finger went down, results arriving, say)
			sc[screen].anim.on = false;
			pressed = -1;
			touch.hold_at = kb_repeat_at = 0;
			touch.y0 = y;
		}
		if (touch.dragging) {
			struct scroller *s = &sc[screen];
			double p = touch.start_pos - (y - touch.y0);
			if (p < 0) p /= 3;
			if (p > s->max) p = s->max + (p - s->max) / 3;
			s->pos = p;
			redraw();
		}
		return;
	}
	// let go
	touch.down = false;
	touch.hold_at = kb_repeat_at = 0;
	double v = 0;
	if (touch.nv >= 2) {
		double dt = touch.vt[touch.nv - 1] - touch.vt[0];
		if (dt > 0 && dt < 150) v = (touch.vy[touch.nv - 1] - touch.vy[0]) / dt;
	}
	if (touch.dragging) {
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
		int h = hit(x, y);
		if (t.id != T_KB && h >= 0 && targets[h].id == t.id && targets[h].arg == t.arg) tap(&t);
	}
	pressed = -1;
	redraw();
}

/* ---- the loop ---- */

int main(int argc, char **argv) {
	const char *h = getenv("HOME");
	snprintf(home_dir, sizeof home_dir, "%s", h && h[0] ? h : "/tmp");
	stations_load();
	sigset_t sigs;
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGINT);
	sigprocmask(SIG_BLOCK, &sigs, NULL); // (before the threads, which inherit it)
	signal(SIGPIPE, SIG_IGN);
	int sfd = signalfd(-1, &sigs, SFD_CLOEXEC | SFD_NONBLOCK);
	wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (draw_init(SHAREDIR) < 0) return 1;
	if (wl_start() < 0) { fprintf(stderr, "radio: no display\n"); return 1; }
	player_init(wake_fd);
	np_init();
	disc_start();
	logo_start(-1);
	logo_check_at = now_ms() + LOGO_CHECK_MS;
	// Reopened by the interface (the sound's output changed, say): on with what was playing, if anything was, behind what's showing (nothing, if nothing was).
	// Opened: its first station, at once, and Now Playing showing it. Either tried again for a while if it fails, as it was started by itself.
	int resume = -1;
	const char *re = getenv("SPRITE_REOPENED");
	bool reopened = re && !strcmp(re, "1");
	if (reopened) {
		char p[300];
		snprintf(p, sizeof p, "%s/playing.txt", home_dir);
		FILE *f = fopen(p, "r");
		int k;
		if (f) { if (fscanf(f, "%d", &k) == 1) resume = station_at(k); fclose(f); }
	}
	if (resume >= 0) {
		play_as(resume, true);
		if (playing == resume) tries_until = now_ms() + FIRST_TRIES_MS;
	} else if (reopened) {
		playing_keep(-1);
	} else {
		playing_keep(-1); // (anything kept is from before it was closed)
		for (int i = 0; i < n_st; i++)
			if (st[i].first) {
				play_as(i, true);
				if (playing == i) { np_show(); tries_until = now_ms() + FIRST_TRIES_MS; }
				break;
			}
	}
	for (;;) {
		if (need_frame && wl_frame_due()) {
			uint32_t *fb = wl_frame_begin();
			if (fb) {
				need_frame = false;
				draw(fb);
				wl_frame_end(true);
				if (moving()) need_frame = true;
			}
		}
		int timeout = -1;
		uint64_t now = now_ms();
		if (need_frame && wl_frame_due()) timeout = 16;
		if (touch.hold_at) { int t = touch.hold_at > now ? (int)(touch.hold_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		if (lift.still_at) { int t = lift.still_at > now ? (int)(lift.still_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		{ int t = logo_check_at > now ? (int)(logo_check_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		if (kb_repeat_at) { int t = kb_repeat_at > now ? (int)(kb_repeat_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		if (playing >= 0 && !held) { int t = beat_at > now ? (int)(beat_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		if (retry_at) { int t = retry_at > now ? (int)(retry_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		if (logo_retry_at) { int t = logo_retry_at > now ? (int)(logo_retry_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		wl_before_poll();
		struct pollfd p[4] = { { wl_fd(), POLLIN, 0 }, { wake_fd, POLLIN, 0 }, { sfd, POLLIN, 0 }, { np_fd(), POLLIN, 0 } };
		if (poll(p, 4, timeout) < 0 && errno != EINTR) p[0].revents = 0;
		if (!wl_after_poll(p[0].revents)) break;
		struct pointer_ev e;
		while (wl_pointer_next(&e)) pointer(&e);
		if (p[1].revents & POLLIN) {
			uint64_t v;
			if (read(wake_fd, &v, sizeof v) < 0) {}
			if (playing >= 0) player_news();
			if (disc_take()) redraw();
			if (search_take()) redraw();
			logo_take();
			int made = atomic_load(&logo_made);
			static int thumbs_seen;
			if (made != thumbs_seen) { // a logo's come: the cards without one look again
				thumbs_seen = made;
				for (int i = 0; i < n_st; i++) if (!st[i].thumb) st[i].thumb_tried = false;
				redraw();
			}
			if (made != logo_seen) { // and the playing station's, if it hadn't one
				logo_seen = made;
				if (playing >= 0 && !held && !logo_sent) {
					char p[300];
					logo_path(&st[playing], p, sizeof p);
					logo_sent = np_picture(p);
				}
			}
			probe_news();
		}
		if (p[2].revents & POLLIN) {
			struct signalfd_siginfo si;
			if (read(sfd, &si, sizeof si) == sizeof si) break;
		}
		if (p[3].revents & POLLIN) {
			int told = np_told();
			if (told == 'p' && playing >= 0 && !held) { // AirPlay's started: stopped for it (the tuner let go), till it's over
				player_stop();
				held = true;
				np_line[0] = 0;
				redraw();
			} else if (told == 'r' && playing >= 0 && held) {
				play_as(playing, true); // (by itself: should AirPlay have started again meanwhile, it waits again)
			}
		}
		now = now_ms();
		if (playing >= 0 && !held && now >= beat_at) {
			beat_at = now + 5000;
			if (player_state() != P_FAILED || retry_at) np_beat();
		}
		if (retry_at && now >= retry_at) { // the first station again, the network up by now perhaps (and the tuner's address found, if it's moved)
			retry_at = 0;
			char url[700];
			if (playing >= 0 && !held && player_state() == P_FAILED && station_url(playing, url, sizeof url)) { player_play(url, st[playing].kind == K_TUNER); last_state = P_CONNECTING; }
		}
		if (logo_retry_at && now >= logo_retry_at) { logo_retry_at = 0; logo_start(-1); }
		if (now >= logo_check_at) { logo_check_at = now + LOGO_CHECK_MS; logo_start(-1); } // (any due: a day on for one with none, a week on for one with one)
		if (touch.hold_at && now >= touch.hold_at) { // held on a station: it's lifted, to move it (or, held still, its sheet)
			touch.hold_at = 0;
			if (touch.down && pressed >= 0 && press.id == T_STATION && press.arg >= 0 && press.arg < n_st) {
				int i = press.arg;
				double cx, cy;
				cell_xy(st[i].slot, &cx, &cy);
				lift.i = i;
				lift.to = st[i].slot;
				lift.moved = false;
				lift.gx = touch.x - cx;
				lift.gy = touch.y - (cy - sc_pos(&sc[S_HOME]));
				lift.fx = lift.x0 = touch.x;
				lift.fy = lift.y0 = touch.y;
				lift.still_at = now + 500;
				pressed = -1;
				redraw();
			}
		}
		if (lift.still_at && now >= lift.still_at) { // held still: its sheet, the finger still down (letting go does nothing more)
			lift.still_at = 0;
			if (lift.i >= 0 && !lift.moved) {
				ask.kind = ASK_STATION;
				ask.i = lift.i;
				lift.i = -1;
				redraw();
			}
		}
		if (kb_repeat_at && now >= kb_repeat_at) {
			if (touch.down && kb_open) { kb_press((const char[]){ K_BACK, 0 }); kb_repeat_at = now + 60; }
			else kb_repeat_at = 0;
		}
	}
	probe_cancel();
	if (playing >= 0) { player_stop(); if (!held) np_end(); }
	// gone without exit()'s tidying up: a station's or an address's thread may still be in a name lookup, and FFmpeg's TLS taken down under it would crash on the way out
	fflush(NULL);
	_exit(0);
}
