// SPDX-License-Identifier: GPL-3.0-or-later
// Radio for the OpenFrame: what its parts share. See radio.c for what it does.
#ifndef RADIO_H
#define RADIO_H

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

/* ---- wl.c: the window ---- */
struct pointer_ev { int kind; double x, y; uint32_t ms; }; // kind: 0 motion, 1 press, 2 release
int wl_start(void);                      // connects, maps the window; -1 if it can't
int wl_fd(void);                         // the display's, to poll
void wl_before_poll(void);               // then poll wl_fd() with the rest
bool wl_after_poll(short revents);       // false when the window's closed or the display's gone
uint32_t *wl_frame_begin(void);          // a buffer to draw the whole frame in, or NULL if none's free yet
void wl_frame_end(bool want_next);       // show it
bool wl_frame_due(void);                 // the last frame's been shown (or there's been none): time for the next
bool wl_pointer_next(struct pointer_ev *e); // queued pointer events, in order

/* ---- draw.c ---- */
int draw_init(const char *sharedir);
void fill(uint32_t *fb, int x, int y, int w, int h, uint32_t c);
void fill_round(uint32_t *fb, int x, int y, int w, int h, int r, uint32_t c, int alpha); // alpha 0-255 over what's there
void blit_round(uint32_t *fb, int x, int y, int side, const uint32_t *px, int r, int clip_y0, int clip_y1); // a square picture, its corners rounded
enum { F14, F16, F20, F28, ICON24, ICON40, N_FONTS };
int text_width(int font, const char *s);
// text at x (its left), its line's middle at cy, cut to max_w with "..." (0: no limit); returns its width
int text(uint32_t *fb, int font, const char *s, int x, int cy, uint32_t c, int max_w, int clip_y0, int clip_y1);
int text_right(uint32_t *fb, int font, const char *s, int right, int cy, uint32_t c);
// text wrapped to width w from x, the first line's middle at cy, lines lh apart; returns the lines drawn (draw false: only counts them)
int text_wrap(uint32_t *fb, int font, const char *s, int x, int cy, int w, int lh, uint32_t c, bool draw);
int text_wrap_centred(uint32_t *fb, int font, const char *s, int x, int cy, int w, int lh, uint32_t c);
uint32_t icon_cp(const char *name);      // a Lucide glyph's codepoint (icons.h)

/* ---- player.c: one station at a time, on a thread of its own, to ALSA's default ---- */
enum { P_STOPPED, P_CONNECTING, P_PLAYING, P_FAILED };
void player_init(int wake_fd);           // the main loop's woken through wake_fd (an eventfd) as its state or title changes
void player_play(const char *url, bool tuner); // tuner: an HDHomeRun's channel (it's tried again if the tuner's busy)
void player_stop(void);                  // (its thread waited for a moment, then left to finish by itself)
int player_state(void);
// what the station says is playing (ICY's StreamTitle, as "Artist - Title"), "" if nothing; false if unchanged since last asked
bool player_title(char *out, size_t n, uint64_t *seen);
const char *player_error(void);          // why it failed: one of ERR_* below
// Probing an address before it's added: on a thread too; its answer wakes the loop
void probe_start(const char *url);
int probe_result(char *name, size_t n);  // 0 still going, 1 it plays (its name, if it gave one, else ""), -1 it doesn't
void probe_cancel(void);

/* ---- nowplaying.c: telling the interface what's playing (Now Playing), and being told to stop for something newer ---- */
void np_init(void);
int np_fd(void);
void np_start(const char *station, bool by_itself); // our session starts (or another station's chosen); by_itself: not by a finger (as Radio opens, or is reopened), so it doesn't take over from what's playing
void np_title(const char *title);        // "Artist - Title", or "" for none
void np_beat(void);                      // every few seconds while playing
void np_show(void);                      // Now Playing shown, over everything, till a touch
void np_end(void);                       // we've stopped
bool np_picture(const char *path);       // the station's logo, a PNG file, as its artwork; false if there's none

/* ---- logo.c: stations' logos, made square for Now Playing ---- */
#define LOGO_SIDE 360 // px, as Now Playing shows artwork
bool logo_make(const uint8_t *d, size_t n, const char *path); // a logo (PNG, JPEG, WebP or SVG) to a square PNG at path; false if it can't be used
uint32_t *logo_thumb(const char *path, int side); // a logo logo_make made, shrunk to side x side (0xRRGGBB, malloc'd); NULL if there's none
void tz_country(char cc[3]);             // this OpenFrame's country (ISO code) by its time zone, or ""
int np_told(void);                       // after np_fd() polls readable: 's' stop (something newer's playing), 0 nothing

/* ---- net.c: the HDHomeRun on the network, and Radio Browser's directory ---- */
struct tuner_channel { char number[16]; char name[96]; };
struct tuner {
	bool found;
	char id[16];         // its device ID
	char base[96];       // http://<address>
	char model[64];      // its friendly name, "HDHomeRun CONNECT QUATRO"
	struct tuner_channel *ch; int n; // its radio channels: audio and no video
};
bool tuner_discover(struct tuner *t);    // broadcast for one (the first to answer), and read its lineup; blocks up to about 2 s
void tuner_free(struct tuner *t);
struct found_station { char name[128]; char url[512]; char where[128]; char uuid[48]; char logo[512]; };
// Radio Browser's stations named like q, most listened to first, up to max; -1 if it can't be reached
int directory_search(const char *q, struct found_station **out, int max);
void directory_clicked(const char *uuid); // tells it a station's been chosen, as it asks apps to (its popularity)
// Where a station's logo might be, best first, up to max: the BBC's own for its stations (by name), then the directory's for its stream (url, if not NULL), then for the station by its name (in country, an ISO code, if it's not "")
int directory_logos(const char *name, const char *url, const char *country, char out[][512], int max, bool *reached); // reached: false if the directory couldn't be (no internet, say)
void logo_url_fix(char *u, size_t n);   // a logo's address, as it can be fetched
// An HTTP(S) GET into a malloc'd string, up to max bytes; NULL on failure
char *http_get(const char *url, size_t max, int timeout_ms);
// The same for a file: NULL if it fails, is empty, or is over max
uint8_t *http_get_bin(const char *url, size_t max, int timeout_ms, size_t *n);
// Calls each(key, value) for every string or number in each object of a JSON array, then each(NULL, NULL) after each object
void json_array_walk(const char *js, void (*each)(const char *k, const char *v, void *ctx), void *ctx);

extern char home_dir[256];
uint64_t now_ms(void);

#endif
