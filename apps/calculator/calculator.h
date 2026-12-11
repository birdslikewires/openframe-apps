// SPDX-License-Identifier: GPL-3.0-or-later
// Calculator for the OpenFrame: what its parts share. See calculator.c for what it does.
#ifndef CALCULATOR_H
#define CALCULATOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define W 800
#define H 440 // the window, under the interface's status bar (bar=yes), which it keeps at the top

// Sprite's colours (its docs/design.md)
#define C_BG 0x131920
#define C_RAIL 0x0d1217
#define C_CARD 0x1c242c
#define C_TEXT 0xe8edf2
#define C_DIM 0x8b97a3
#define C_ACCENT 0x3d9be9
#define C_GREY 0x3a4a5a
#define C_WARN 0xf2b33d

/* ---- wl.c: the window ---- */
struct pointer_ev { int kind; double x, y; uint32_t ms; }; // kind: 0 motion, 1 press, 2 release
struct key_ev { uint32_t key; bool shift; };                 // a key pressed on a keyboard (evdev's code)
int wl_start(void);                      // connects, maps the window; -1 if it can't
int wl_fd(void);                         // the display's, to poll
void wl_before_poll(void);               // then poll wl_fd() with the rest
bool wl_after_poll(short revents);       // false when the window's closed or the display's gone
uint32_t *wl_frame_begin(void);          // a buffer to draw the whole frame in, or NULL if none's free yet
void wl_frame_end(void);                 // show it
bool wl_frame_due(void);                 // the last frame's been shown (or there's been none): time for the next
bool wl_pointer_next(struct pointer_ev *e); // queued pointer events, in order
bool wl_key_next(struct key_ev *e);      // queued key presses, in order

/* ---- draw.c ---- */
int draw_init(const char *sharedir);
uint32_t blend(uint32_t under, uint32_t over, unsigned a); // over on under at a/255
void fill(uint32_t *fb, int x, int y, int w, int h, uint32_t c);
void fill_round(uint32_t *fb, int x, int y, int w, int h, int r, uint32_t c, int alpha); // alpha 0-255 over what's there
enum { F16, F20, F24, F28, F32, ICON20, ICON28, N_FONTS };
int text_width(int font, const char *s);
int baseline(int font);                  // how far below a line's middle its baseline is, as text() places it
// text at x (its left), its line's middle at cy, cut to max_w with "..." (0: no limit), shown only between rows clip_y0 and clip_y1; returns its width
int text(uint32_t *fb, int font, const char *s, int x, int cy, uint32_t c, int max_w, int clip_y0, int clip_y1);
int text_right(uint32_t *fb, int font, const char *s, int right, int cy, uint32_t c);
// text wrapped to width w from x, each line centred, the first line's middle at cy, lines lh apart; returns the lines drawn
int text_wrap_centred(uint32_t *fb, int font, const char *s, int x, int cy, int w, int lh, uint32_t c);
// A number, its digits each in a cell as wide as the widest, so a column of them lines up; ends at right
int num_width(int font, const char *s);
void num_right(uint32_t *fb, int font, const char *s, int right, int cy, uint32_t c, int clip_y0, int clip_y1);
uint32_t icon_cp(const char *name);      // a Lucide glyph's codepoint (icons.h)
void icon(uint32_t *fb, int font, const char *name, int cx, int cy, uint32_t c); // centred on cx

/* ---- calc.c: the sums, and the tape they go on ---- */
#define DIGITS 12 // what's typed, and what's shown: twelve significant digits
enum { L_NUM, L_PCT, L_RESULT, L_ERROR, L_CLEARED };
struct line {
	int kind;
	char op;        // L_NUM, L_PCT: 0 for a sum's first number, else '+', '-', '*' or '/'
	char val[64];   // the number, in full (L_RESULT: as worked out, before it's rounded to be shown); L_ERROR: "div0" or "big"
};
#define TAPE_MAX 500 // lines kept: the oldest go past this
extern struct line tape[TAPE_MAX];
extern int n_tape;
// The sum being done: what's typed so far ("" for nothing; a "-" in front for a negative), the
// total so far (have_acc), the operator waiting for the next number (0 none), and whether the
// last key finished the sum (= or %), when the total is its result
struct calc { char entry[40]; char acc[64]; bool have_acc; char op; bool done; };
extern struct calc cs;
void calc_init(void);
// A key: '0'-'9', '.', '+', '-', '*', '/', '=', '%', 'C' (AC), 'B' (backspace), 'N' (plus or minus). Returns the lines it put on the tape.
int calc_key(int k);
void calc_use(const char *val);          // a number from the tape, as if it had been typed
// The tape's results added up (an adding machine's grand total): as shown, and in full; returns how many there are
int results_total(char *shown, size_t n, char *full, size_t fn);
// For showing: a number typed (as typed, with commas) or worked out (rounded to DIGITS, commas, at most two places kept where it had them); a minus as U+2212
void fmt_typed(const char *entry, char *out, size_t n);
void fmt_value(const char *val, char *out, size_t n);
const char *error_text(const char *code);
void tape_tear(void);                    // the tape torn off: kept a while, in case
bool tape_put_back(void);                // ... and put back, before what's been added since
void tape_forget_torn(void);
bool calc_load(const char *dir);
void tape_save(void);                    // (each change to the tape: written as it happens)
void state_save(void);                   // the sum being done (as the app's closed, or started again)
int calc_check(void);                    // the sums checked (calculator --check); 0 if all's well

#endif
