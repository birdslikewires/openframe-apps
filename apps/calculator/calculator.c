// SPDX-License-Identifier: GPL-3.0-or-later
// Calculator for the OpenFrame: a pocket calculator with a tape. The keys are on one side (the
// right, or the left with Left-handed on, from the switch in its tile's sheet: --left), and
// the rest of the screen is the tape, where each number and result goes as a sum's done, so the
// sums can be read back, and any number on it tapped to use it again. The line being typed is
// the tape's last, and each operator feeds it up. The tape's kept as the app's closed (calc.c),
// until it's torn off; for a few seconds after, it can be put back.
//
// It looks and moves as the interface's own screens do (its docs/design.md): the same colours,
// type and corners, and it draws nothing while nothing moves. It keeps the status bar.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <time.h>
#include <unistd.h>

#include "calculator.h"

#ifndef SHAREDIR
#define SHAREDIR "/usr/share/ofapp-calculator"
#endif
#define C_KEY 0x26313c         // a digit's key, a step up from a card
#define C_PRESSED_KEY 0x1d262e
#define C_PRESSED_GREY 0x2b3743
#define C_PRESSED_BTN 0x2a6fa8 // the accent, darkened as a pressed button is
#define C_LINE_PRESSED 0x2b3743

static uint64_t now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static double ease_out(double t) { t = t < 0 ? 0 : t > 1 ? 1 : t; return 1 - (1 - t) * (1 - t) * (1 - t); }

/* ---- layout: the keys 4 x 5, as big as fit above the home pill; the tape the rest ---- */

#define M 12        // in from the sides and down from the bar, as Radio's header is
#define KW 92
#define KH 74       // five rows end at 454 on the screen, 15 px above the home pill (its top at 469), clear of its touch strip (the screen's bottom 20 px)
#define KG 8
#define KP_W (4 * KW + 3 * KG)
#define TW (W - 3 * M - KP_W)  // the tape's width
#define TY M
#define TH (5 * KH + 4 * KG)   // as tall as the keys
#define PAD 16      // inside the tape
#define HEADER 56   // the tape's top: its total, and Tear off; the perforation under it
#define HEAD_H 76   // the line being typed, at the tape's foot
#define HIST_TOP (TY + HEADER + 4)
#define HIST_BOT (TY + TH - HEAD_H)
#define HIST_PAD 6   // under the newest line, above the line being typed
#define LH 34       // a number on the tape
#define RH 46       // a result, with its rule above
#define SUM_GAP 12  // between one sum and the next
#define R 18        // Sprite's corner, at most

static bool left_handed;
static int kp_x, tx; // where the keys and the tape are, by hand

static const struct { char k; const char *label, *glyph; int kind; } keys[5][4] = { // kind: 0 digit, 1 function, 2 operator, 3 equals
	{ { 'C', "AC", NULL, 1 }, { 'B', NULL, "delete", 1 }, { '%', NULL, "percent", 1 }, { '/', NULL, "divide", 2 } },
	{ { '7', "7", NULL, 0 }, { '8', "8", NULL, 0 }, { '9', "9", NULL, 0 }, { '*', NULL, "x", 2 } },
	{ { '4', "4", NULL, 0 }, { '5', "5", NULL, 0 }, { '6', "6", NULL, 0 }, { '-', NULL, "minus", 2 } },
	{ { '1', "1", NULL, 0 }, { '2', "2", NULL, 0 }, { '3', "3", NULL, 0 }, { '+', NULL, "plus", 2 } },
	{ { 'N', "\xc2\xb1", NULL, 0 }, { '0', "0", NULL, 0 }, { '.', ".", NULL, 0 }, { '=', NULL, "equal", 3 } },
};

/* ---- what's touched: the targets the last frame drew ---- */

enum { T_NONE, T_KEY, T_LINE, T_TEAR, T_PUTBACK, T_TOTAL };
struct target { int x, y, w, h, id, arg; };
static struct target targets[96];
static int n_targets;
static int pressed = -1;
static struct target press;
static void target(int x, int y, int w, int h, int id, int arg) {
	if (n_targets < 96 && w > 0 && h > 0) targets[n_targets++] = (struct target){ x, y, w, h, id, arg };
}
static int hit(double x, double y) {
	for (int i = n_targets - 1; i >= 0; i--) {
		struct target *t = &targets[i];
		if (x >= t->x && x < t->x + t->w && y >= t->y && y < t->y + t->h) return i;
	}
	return -1;
}
static bool is_pressed(int id, int arg) { return pressed >= 0 && press.id == id && press.arg == arg; }

/* ---- motion ---- */

static bool need_frame = true;
static void redraw(void) { need_frame = true; }
static double scroll, scroll_max;             // how far back the tape's been scrolled (0: its newest lines)
static struct { double from, to; uint64_t t0; bool on; } scroll_anim;
static struct { double from; uint64_t t0; bool on; } feed;   // new lines feeding up from the head
#define FEED_MS 180
static struct line gone[TAPE_MAX];            // the tape just torn off, on its way up
static int n_gone;
static uint64_t tear_t0, putback_until;
#define TEAR_MS 380
#define PUTBACK_MS 10000
static int flash_k; static uint64_t flash_until; // a key a keyboard pressed, lit for a moment
static uint64_t repeat_at;                    // backspace held

static double scroll_pos(void) {
	if (!scroll_anim.on) return scroll;
	double t = (double)(now_ms() - scroll_anim.t0) / 220;
	if (t >= 1) { scroll_anim.on = false; scroll = scroll_anim.to; return scroll; }
	scroll = scroll_anim.from + (scroll_anim.to - scroll_anim.from) * ease_out(t);
	return scroll;
}
static void scroll_to(double to) {
	scroll_anim.from = scroll_pos();
	scroll_anim.to = to;
	scroll_anim.t0 = now_ms();
	scroll_anim.on = true;
	redraw();
}
static double feed_off(void) {
	if (!feed.on) return 0;
	double t = (double)(now_ms() - feed.t0) / FEED_MS;
	if (t >= 1) { feed.on = false; return 0; }
	return feed.from * (1 - ease_out(t));
}
static bool tearing(void) { return n_gone && now_ms() - tear_t0 < TEAR_MS; }
static bool moving(void) { return scroll_anim.on || feed.on || tearing() || (flash_until && now_ms() < flash_until); }

/* ---- the tape ---- */

static bool starts_sum(const struct line *t, int i) { // a sum's first number, after another sum: a gap above it
	return i > 0 && (t[i].kind == L_NUM || t[i].kind == L_PCT) && !t[i].op;
}
static int line_h(const struct line *t, int i) { return (t[i].kind == L_RESULT ? RH : LH) + (starts_sum(t, i) ? SUM_GAP : 0); }
static int content_h(void) {
	int h = 8 + HIST_PAD;
	for (int i = 0; i < n_tape; i++) h += line_h(tape, i);
	return h;
}

static const char *op_glyph(char op) {
	switch (op) {
	case '+': return "+";
	case '-': return "\xe2\x88\x92";
	case '*': return "\xc3\x97";
	case '/': return "\xc3\xb7";
	case '=': return "=";
	}
	return "";
}

// A box, clipped to the tape's lines (rounded only where it's whole)
static void box_clipped(uint32_t *fb, int x, int y, int w, int h, uint32_t c) {
	if (y >= HIST_TOP && y + h <= HIST_BOT) { fill_round(fb, x, y, w, h, 10, c, 255); return; }
	int y0 = y < HIST_TOP ? HIST_TOP : y, y1 = y + h > HIST_BOT ? HIST_BOT : y + h;
	if (y1 > y0) fill(fb, x, y0, w, y1 - y0, c);
}

// One line of the tape, its top at y (its gap above included); fade 0-255 towards the card, as it's torn away
static void draw_line(uint32_t *fb, const struct line *t, int i, int y, unsigned fade, bool live) {
	if (starts_sum(t, i)) y += SUM_GAP;
	const struct line *l = &t[i];
	int h = l->kind == L_RESULT ? RH : LH;
	int x0 = tx + PAD, x1 = tx + TW - PAD;
	bool num = l->kind == L_NUM || l->kind == L_PCT || l->kind == L_RESULT;
	if (live && num) {
		int y0 = y + (l->kind == L_RESULT ? 10 : 0), hh = h - (l->kind == L_RESULT ? 10 : 0);
		if (is_pressed(T_LINE, i)) box_clipped(fb, tx + 6, y0, TW - 12, hh, C_LINE_PRESSED);
		int cy0 = y0 < HIST_TOP ? HIST_TOP : y0, cy1 = y0 + hh > HIST_BOT ? HIST_BOT : y0 + hh;
		target(tx, cy0, TW, cy1 - cy0, T_LINE, i);
	}
	uint32_t text_c = blend(C_TEXT, C_CARD, fade), dim_c = blend(C_DIM, C_CARD, fade), acc_c = blend(C_ACCENT, C_CARD, fade);
	char s[96];
	switch (l->kind) {
	case L_NUM:
	case L_PCT: {
		int cy = y + LH / 2;
		text(fb, F24, op_glyph(l->op), x0, cy, dim_c, 0, HIST_TOP, HIST_BOT);
		fmt_typed(l->val, s, sizeof s - 1);
		int right = x1;
		if (l->kind == L_PCT) right -= text(fb, F24, "%", x1 - text_width(F24, "%"), cy, dim_c, 0, HIST_TOP, HIST_BOT) + 2;
		num_right(fb, F24, s, right, cy, text_c, HIST_TOP, HIST_BOT);
		break;
	}
	case L_RESULT: {
		int ry = y + 5;
		if (ry >= HIST_TOP && ry < HIST_BOT) fill(fb, x0, ry, x1 - x0, 1, blend(C_GREY, C_CARD, fade));
		int cy = y + 10 + (RH - 10) / 2;
		text(fb, F24, "=", x0, cy, acc_c, 0, HIST_TOP, HIST_BOT);
		fmt_value(l->val, s, sizeof s);
		num_right(fb, F24, s, x1, cy, acc_c, HIST_TOP, HIST_BOT);
		break;
	}
	case L_ERROR:
		text(fb, F20, error_text(l->val), x1 - text_width(F20, error_text(l->val)), y + LH / 2, blend(C_WARN, C_CARD, fade), 0, HIST_TOP, HIST_BOT);
		break;
	case L_CLEARED:
		text(fb, F20, "Cleared", x1 - text_width(F20, "Cleared"), y + LH / 2, dim_c, 0, HIST_TOP, HIST_BOT);
		break;
	}
}

static void perforation(uint32_t *fb, int y, uint32_t c) {
	for (int x = tx + PAD; x < tx + TW - PAD; x += 12) fill(fb, x, y, x + 6 < tx + TW - PAD ? 6 : tx + TW - PAD - x, 2, c);
}

static void draw_tape(uint32_t *fb) {
	fill_round(fb, tx, TY, TW, TH, R, C_CARD, 255);
	uint64_t now = now_ms();

	// its top: Tear off (Put back, for a while after), and the total of its results, when there's more than one
	bool putback = putback_until && now < putback_until;
	const char *lab = putback ? "Put back" : "Tear off";
	int bw = 14 + 20 + 8 + text_width(F20, lab) + 16, bh = 40, bx = tx + TW - PAD + 4 - bw, by = TY + 8;
	bool can = putback || n_tape > 0;
	int id = putback ? T_PUTBACK : T_TEAR;
	bool p = is_pressed(id, 0);
	uint32_t bc = putback ? (p ? C_PRESSED_BTN : C_ACCENT) : (p ? C_PRESSED_GREY : C_GREY);
	if (can) { // (nothing to tear off: no button)
		fill_round(fb, bx, by, bw, bh, R, bc, 255);
		icon(fb, ICON20, putback ? "undo-2" : "scissors", bx + 14 + 10, by + bh / 2, C_TEXT);
		text(fb, F20, lab, bx + 14 + 20 + 8, by + bh / 2, C_TEXT, 0, 0, H);
		target(bx - 6, TY, bw + 12, HEADER, id, 0);
	}
	char tot[96];
	if (results_total(tot, sizeof tot, NULL, 0) >= 2) {
		int x0 = tx + PAD, room = bx - 12 - x0;
		int lw = text_width(F16, "Total") + 8;
		int font = num_width(F20, tot) <= room - lw ? F20 : F16;
		int lcy = by + bh / 2 + baseline(font) - baseline(F16); // ("Total" on the number's baseline, not centred beside it)
		if (num_width(font, tot) <= room - lw) {
			bool tp = is_pressed(T_TOTAL, 0);
			if (tp) fill_round(fb, x0 - 8, by, lw + num_width(font, tot) + 16, bh, R, C_LINE_PRESSED, 255);
			text(fb, F16, "Total", x0, lcy, C_DIM, 0, 0, H);
			num_right(fb, font, tot, x0 + lw + num_width(font, tot), by + bh / 2, C_TEXT, 0, H);
			target(tx, TY, x0 + lw + num_width(font, tot) + 8 - tx, HEADER, T_TOTAL, 0);
		}
	}

	// the perforation it tears along (lit as it's torn)
	double tt = tearing() ? (double)(now - tear_t0) / TEAR_MS : 1;
	perforation(fb, TY + HEADER, tt < 1 ? blend(C_ACCENT, C_GREY, (unsigned)(255 * ease_out(tt))) : C_GREY);

	// its lines, newest at the bottom, scrolled back as far as asked
	int view = HIST_BOT - HIST_TOP;
	scroll_max = content_h() > view ? content_h() - view : 0;
	double sp = scroll_pos();
	int y = HIST_BOT - HIST_PAD + (int)lround(sp + feed_off());
	for (int i = n_tape - 1; i >= 0 && y > HIST_TOP; i--) {
		int h = line_h(tape, i);
		if (y - h < HIST_BOT) draw_line(fb, tape, i, y - h, 0, true);
		y -= h;
	}
	// lines scrolled up under the perforation fade into the paper, rather than being cut off
	for (int j = 0; j < 14; j++) {
		unsigned a = 255 - j * 255 / 14;
		for (int x = tx + 4; x < tx + TW - 4; x++) fb[(HIST_TOP + j) * W + x] = blend(fb[(HIST_TOP + j) * W + x], C_CARD, a);
	}
	// what was torn off, on its way up and out, fading
	if (tearing()) {
		double e = ease_out(tt);
		int yy = HIST_BOT - HIST_PAD - (int)(e * (view + 24));
		for (int i = n_gone - 1; i >= 0 && yy > HIST_TOP; i--) {
			int h = line_h(gone, i);
			if (yy - h < HIST_BOT) draw_line(fb, gone, i, yy - h, (unsigned)(255 * e), false);
			yy -= h;
		}
	} else if (!n_tape) {
		text_wrap_centred(fb, F20, "Your sums go on this tape.\nTap a number to use it again.", tx + PAD, HIST_TOP + view / 2 - 14, TW - 2 * PAD, 28, C_DIM);
	}

	// the line being typed: its operator, and the number (the total so far, dim, until one's typed)
	fill(fb, tx + PAD, HIST_BOT, TW - 2 * PAD, 1, C_GREY);
	int cy = HIST_BOT + HEAD_H / 2;
	char s[96];
	uint32_t c = C_TEXT;
	if (cs.entry[0]) fmt_typed(cs.entry, s, sizeof s);
	else if (cs.have_acc) { fmt_value(cs.acc, s, sizeof s); if (!cs.done) c = C_DIM; }
	else { snprintf(s, sizeof s, "0"); c = C_DIM; }
	int ow = cs.op ? text(fb, F32, op_glyph(cs.op), tx + PAD, cy, C_ACCENT, 0, 0, H) + 12 : 0;
	int room = TW - 2 * PAD - ow, font = F32;
	while (font > F20 && num_width(font, s) > room) font--;
	num_right(fb, font, s, tx + TW - PAD, cy, c, 0, H);
}

static void draw_keys(uint32_t *fb) {
	uint64_t now = now_ms();
	for (int r = 0; r < 5; r++)
		for (int k = 0; k < 4; k++) {
			int x = kp_x + k * (KW + KG), y = TY + r * (KH + KG);
			char key = keys[r][k].k;
			int kind = keys[r][k].kind;
			bool p = is_pressed(T_KEY, key) || (flash_k == key && now < flash_until);
			bool waiting = kind == 2 && cs.op == key && !cs.entry[0]; // (the operator that's waiting for its number)
			uint32_t bg, fg = C_TEXT;
			if (kind == 0) bg = p ? C_PRESSED_KEY : C_KEY;
			else if (kind == 3 || waiting) bg = p ? C_PRESSED_BTN : C_ACCENT;
			else { bg = p ? C_PRESSED_GREY : C_GREY; if (kind == 2) fg = C_ACCENT; }
			fill_round(fb, x, y, KW, KH, R, bg, 255);
			if (keys[r][k].glyph) icon(fb, ICON28, keys[r][k].glyph, x + KW / 2, y + KH / 2, fg);
			else {
				int f = kind == 1 ? F24 : F32;
				text(fb, f, keys[r][k].label, x + (KW - text_width(f, keys[r][k].label)) / 2, y + KH / 2, fg, 0, 0, H);
			}
			target(x - KG / 2, y - KG / 2, KW + KG, KH + KG, T_KEY, key); // (the gaps too: a near miss still counts)
		}
}

static void draw(uint32_t *fb) {
	n_targets = 0;
	fill(fb, 0, 0, W, H, C_BG);
	draw_tape(fb);
	draw_keys(fb);
}

/* ---- doing things ---- */

static void key(int k) {
	int before = n_tape;
	int added = calc_key(k);
	if (added > 0) {
		tape_save();
		int h = 0;
		for (int i = n_tape - added; i < n_tape; i++) if (i >= 0) h += line_h(tape, i);
		if (n_tape - before < added) h = 0; // (the oldest went to make room: no feed, as everything moved)
		if (scroll_pos() > 1) scroll_to(0); // scrolled back: down to it
		else { feed.from = h; feed.t0 = now_ms(); feed.on = h > 0; }
	}
	redraw();
}

static void tear(void) {
	if (!n_tape) return;
	memcpy(gone, tape, (size_t)n_tape * sizeof *tape);
	n_gone = n_tape;
	tape_tear();
	scroll = 0;
	scroll_anim.on = feed.on = false;
	tear_t0 = now_ms();
	putback_until = tear_t0 + PUTBACK_MS;
	redraw();
}

static void put_back(void) {
	putback_until = 0;
	n_gone = 0;
	if (tape_put_back()) tape_save();
	redraw();
}

static void tap(const struct target *t) {
	switch (t->id) {
	case T_LINE:
		if (t->arg >= 0 && t->arg < n_tape) calc_use(tape[t->arg].val);
		break;
	case T_TOTAL: {
		char tot[96];
		if (results_total(NULL, 0, tot, sizeof tot) >= 2) calc_use(tot);
		break;
	}
	case T_TEAR: tear(); break;
	case T_PUTBACK: put_back(); break;
	}
	redraw();
}

// A keyboard's key (evdev's code), as a calculator's key
static int from_keyboard(uint32_t code, bool shift) {
	static const struct { uint32_t code; char k, shifted; } map[] = {
		{ KEY_0, '0', 0 }, { KEY_1, '1', 0 }, { KEY_2, '2', 0 }, { KEY_3, '3', 0 }, { KEY_4, '4', 0 },
		{ KEY_5, '5', '%' }, { KEY_6, '6', 0 }, { KEY_7, '7', 0 }, { KEY_8, '8', '*' }, { KEY_9, '9', 0 },
		{ KEY_KP0, '0', '0' }, { KEY_KP1, '1', '1' }, { KEY_KP2, '2', '2' }, { KEY_KP3, '3', '3' }, { KEY_KP4, '4', '4' },
		{ KEY_KP5, '5', '5' }, { KEY_KP6, '6', '6' }, { KEY_KP7, '7', '7' }, { KEY_KP8, '8', '8' }, { KEY_KP9, '9', '9' },
		{ KEY_DOT, '.', 0 }, { KEY_KPDOT, '.', '.' }, { KEY_KPCOMMA, '.', '.' },
		{ KEY_EQUAL, '=', '+' }, { KEY_KPPLUS, '+', '+' }, { KEY_MINUS, '-', 0 }, { KEY_KPMINUS, '-', '-' },
		{ KEY_KPASTERISK, '*', '*' }, { KEY_SLASH, '/', 0 }, { KEY_KPSLASH, '/', '/' },
		{ KEY_ENTER, '=', '=' }, { KEY_KPENTER, '=', '=' }, { KEY_KPEQUAL, '=', '=' },
		{ KEY_BACKSPACE, 'B', 'B' }, { KEY_ESC, 'C', 'C' }, { KEY_DELETE, 'C', 'C' },
	};
	for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
		if (map[i].code == code) return shift ? map[i].shifted : map[i].k;
	return 0;
}

/* ---- touch ---- */

#define DRAG_PX 12
static struct {
	bool down, dragging, in_tape;
	double y0, start;
	double lx, ly; // where it was last
	double vy[4], vt[4]; int nv;
} touch;

static bool in_history(double x, double y) { return x >= tx && x < tx + TW && y >= HIST_TOP && y < HIST_BOT; }

static void pointer(const struct pointer_ev *e) {
	double x = e->x, y = e->y;
	if (e->kind == 1) {
		touch.down = true;
		touch.dragging = false;
		touch.in_tape = in_history(x, y) && !tearing();
		touch.y0 = y;
		touch.lx = x;
		touch.ly = y;
		touch.nv = 0;
		if (touch.in_tape) { touch.start = scroll = scroll_pos(); scroll_anim.on = false; }
		pressed = hit(x, y);
		if (pressed >= 0) press = targets[pressed];
		if (pressed >= 0 && press.id == T_KEY) { // a key works as it's touched, for quick typing
			key(press.arg);
			repeat_at = press.arg == 'B' ? now_ms() + 500 : 0;
		}
		redraw();
		return;
	}
	if (!touch.down) return;
	if (touch.nv == 4) { memmove(touch.vy, touch.vy + 1, 3 * sizeof *touch.vy); memmove(touch.vt, touch.vt + 1, 3 * sizeof *touch.vt); touch.nv = 3; }
	touch.vy[touch.nv] = y; touch.vt[touch.nv] = e->ms; touch.nv++;
	if (e->kind == 0 && pressed >= 0 && press.id == T_KEY) {
		// A finger on a key that's suddenly on another, far off: two quick taps, the second
		// within the interface's bridge for a resistive panel's bounce, which joins them into one
		// touch. The second's a press of its own.
		int h = hit(x, y);
		if (h >= 0 && targets[h].id == T_KEY && targets[h].arg != press.arg && hypot(x - touch.lx, y - touch.ly) > KW / 2) {
			pressed = h;
			press = targets[h];
			key(press.arg);
			repeat_at = press.arg == 'B' ? now_ms() + 500 : 0;
		}
		touch.lx = x;
		touch.ly = y;
		return;
	}
	if (e->kind == 0) {
		if (!touch.dragging && touch.in_tape && fabs(y - touch.y0) > DRAG_PX) {
			touch.dragging = true;
			touch.y0 = y;
			touch.start = scroll = scroll_pos();
			pressed = -1;
		}
		if (touch.dragging) { // down shows older lines
			double p = touch.start + (y - touch.y0);
			if (p < 0) p /= 3;
			if (p > scroll_max) p = scroll_max + (p - scroll_max) / 3;
			scroll = p;
			redraw();
		}
		return;
	}
	// let go
	touch.down = false;
	repeat_at = 0;
	if (touch.dragging) {
		double v = 0;
		if (touch.nv >= 2) {
			double dt = touch.vt[touch.nv - 1] - touch.vt[0];
			if (dt > 0 && dt < 150) v = (touch.vy[touch.nv - 1] - touch.vy[0]) / dt;
		}
		if (scroll < 0) scroll_to(0);
		else if (scroll > scroll_max) scroll_to(scroll_max);
		else if (fabs(v) > 0.05) { double to = scroll + v * 300; scroll_to(to < 0 ? 0 : to > scroll_max ? scroll_max : to); }
	} else if (pressed >= 0 && press.id != T_KEY) {
		int h = hit(x, y);
		if (h >= 0 && targets[h].id == press.id && targets[h].arg == press.arg) { struct target t = press; pressed = -1; tap(&t); }
	}
	pressed = -1;
	redraw();
}

/* ---- the loop ---- */

int main(int argc, char **argv) {
	calc_init();
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--check")) return calc_check();
		if (!strcmp(argv[i], "--left")) left_handed = true;
	}
	kp_x = left_handed ? M : W - M - KP_W;
	tx = left_handed ? M + KP_W + M : M;
	const char *h = getenv("HOME");
	calc_load(h && h[0] ? h : "/tmp");
	sigset_t sigs;
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGINT);
	sigprocmask(SIG_BLOCK, &sigs, NULL);
	int sfd = signalfd(-1, &sigs, SFD_CLOEXEC | SFD_NONBLOCK);
	if (draw_init(SHAREDIR) < 0) return 1;
	if (wl_start() < 0) { fprintf(stderr, "calculator: no display\n"); return 1; }
	for (;;) {
		if (need_frame && wl_frame_due()) {
			uint32_t *fb = wl_frame_begin();
			if (fb) {
				need_frame = false;
				draw(fb);
				wl_frame_end();
				if (moving()) need_frame = true;
			}
		}
		uint64_t now = now_ms();
		int timeout = -1;
		if (need_frame && wl_frame_due()) timeout = 16;
		if (repeat_at) { int t = repeat_at > now ? (int)(repeat_at - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		if (putback_until) { int t = putback_until > now ? (int)(putback_until - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		if (flash_until) { int t = flash_until > now ? (int)(flash_until - now) : 0; if (timeout < 0 || t < timeout) timeout = t; }
		wl_before_poll();
		struct pollfd p[2] = { { wl_fd(), POLLIN, 0 }, { sfd, POLLIN, 0 } };
		if (poll(p, 2, timeout) < 0 && errno != EINTR) p[0].revents = 0;
		if (!wl_after_poll(p[0].revents)) break;
		struct pointer_ev e;
		while (wl_pointer_next(&e)) pointer(&e);
		struct key_ev k;
		while (wl_key_next(&k)) {
			int c = from_keyboard(k.key, k.shift);
			if (!c) continue;
			key(c);
			flash_k = c;
			flash_until = now_ms() + 150;
		}
		if (p[1].revents & POLLIN) {
			struct signalfd_siginfo si;
			if (read(sfd, &si, sizeof si) == sizeof si) break;
		}
		now = now_ms();
		if (repeat_at && now >= repeat_at) {
			if (touch.down && pressed >= 0 && press.id == T_KEY && press.arg == 'B') { key('B'); repeat_at = now + 80; }
			else repeat_at = 0;
		}
		if (putback_until && now >= putback_until) { putback_until = 0; n_gone = 0; tape_forget_torn(); redraw(); }
		if (flash_until && now >= flash_until) { flash_until = 0; redraw(); }
	}
	state_save();
	return 0;
}
