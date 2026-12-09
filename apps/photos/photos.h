// SPDX-License-Identifier: GPL-3.0-or-later
// Photos for the OpenFrame: what its parts share. See photos.c for what it does.
#ifndef PHOTOS_H
#define PHOTOS_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define W 800
#define FULL_H 480 // the whole screen: a photo, the slideshow
extern int win_h;  // the window's height (wl.c): under the status bar, or the whole screen while a photo or the slideshow shows
#define H win_h
#define THUMB 136 // a thumbnail's side, as the grids show it

// Sprite's colours (its docs/design.md)
#define C_BG 0x131920
#define C_RAIL 0x0d1217
#define C_CARD 0x1c242c
#define C_TEXT 0xe8edf2
#define C_DIM 0x8b97a3
#define C_ACCENT 0x3d9be9
#define C_GREY 0x3a4a5a
#define C_EMPTY 0x232d38 // a thumbnail not drawn yet

/* ---- an image in memory: XRGB8888, as the screen ---- */
struct img {
	int w, h;
	uint32_t *px;
};
void img_free(struct img *i);

/* ---- wl.c: the window ---- */
struct pointer_ev { int kind; double x, y; uint32_t ms; }; // kind: 0 motion, 1 press, 2 release
int wl_start(bool full);                 // connects, maps the window (full: the whole screen from the start); -1 if it can't
void wl_want_full(bool full);            // the whole screen, or back under the status bar: win_h changes once the interface says so
bool wl_settled(void);                   // what was last asked for (wl_want_full) has been answered: time to draw
bool wl_resized(void);                   // win_h has changed since this was last asked
void wl_pill(bool shown);                // the interface's home pill over the window, or away (with nothing of ours over a photo)
int wl_fd(void);                         // the display's, to poll
void wl_before_poll(void);               // then poll wl_fd() with the rest
bool wl_after_poll(short revents);       // false when the window's closed or the display's gone
uint32_t *wl_frame_begin(void);          // a buffer to draw the whole frame in, or NULL if none's free yet
void wl_frame_end(bool want_next);       // show it; want_next: a frame callback, for the next frame of something moving
bool wl_frame_due(void);                 // the last frame's been shown (or there's been none): time for the next
bool wl_pointer_next(struct pointer_ev *e); // queued pointer events, in order

/* ---- draw.c ---- */
int draw_init(const char *sharedir);
void fill(uint32_t *fb, int x, int y, int w, int h, uint32_t c);
void fill_round(uint32_t *fb, int x, int y, int w, int h, int r, uint32_t c, int alpha); // alpha 0-255 over what's there
void blit(uint32_t *fb, const struct img *s, int x, int y, int clip_y0, int clip_y1); // whole image at x,y, rows outside clip_y0..clip_y1 left out
void blit_fade(uint32_t *fb, const struct img *a, const struct img *b, int t256); // two full-screen pictures, b over a at t256/256 (a or b may be NULL: black)
enum { F14, F16, F20, F28, ICON24, ICON40, N_FONTS };
int text_width(int font, const char *s);
// text at x (its left), its line's middle at cy, cut to max_w with "..." (0: no limit); returns its width
int text(uint32_t *fb, int font, const char *s, int x, int cy, uint32_t c, int max_w, int clip_y0, int clip_y1);
int text_right(uint32_t *fb, int font, const char *s, int right, int cy, uint32_t c);
// text wrapped to width w from x, the first line's middle at cy, lines lh apart; returns the lines drawn (draw false: only counts them)
int text_wrap(uint32_t *fb, int font, const char *s, int x, int cy, int w, int lh, uint32_t c, bool draw);
int text_wrap_centred(uint32_t *fb, int font, const char *s, int x, int cy, int w, int lh, uint32_t c);
uint32_t icon_cp(const char *name);      // a Lucide glyph's codepoint (icons.h)

/* ---- image.c: decoding, at the size it's needed ---- */
struct meta { time_t date; int orient; bool from_exif; long long src_size; }; // src_size: the size of the photo it was made from, if we made it smaller
#define KEEP_W 800 // photos are kept no bigger than the screen
#define KEEP_H 480
#define KEEP_QUALITY 90
bool is_photo_name(const char *name);
// The picture fitted inside fw x fh (never enlarged), turned as its EXIF says
bool img_load_fit(const char *path, int fw, int fh, struct img *out);
// A square of side n from its middle, filling it
bool img_load_square(const char *path, int n, struct img *out);
bool img_meta(const char *path, struct meta *m); // its date (EXIF's, when it has one) and turn
bool img_meta_at(int dir, const char *name, struct meta *m);
bool img_too_big(const char *path);
bool img_size(const char *path, int *w, int *h); // (as shown, turned; false if it can't be read)     // bigger than the screen, as it shows
bool img_shrink_to(const char *path, int out_fd, time_t taken, long long src_size); // fitted to the screen, as a JPEG with its date in its EXIF and the size of the photo it came from in its XMP
bool jpeg_with_exif(int in_fd, int out_fd, time_t taken, long long src_size); // a JPEG small enough already, with that EXIF added
bool jpeg_save(const char *path, const struct img *i, int quality);
bool jpeg_load_plain(const char *path, struct img *out); // a thumbnail we saved

/* ---- library.c: the owner's photos in /media/internal/photos ---- */
struct photo {
	char *rel;      // its path under the library, "Holiday/IMG_1.jpg" or "IMG_2.jpg"
	int album;      // its album's index, or -1: loose, in the library's own folder (where the old OpenPeak system's photos land)
	off_t size;
	time_t mtime;
	time_t date;    // when it was taken, as EXIF says, else its file's time
	bool dated;     // date is EXIF's, or known to have none (read)
	uint64_t key;   // its thumbnail's name: path, size and time
};
struct album { char *name; int count; int cover; }; // cover: the newest photo's index in lib.photos
struct library {
	char root[256];
	struct photo *photos; int n;
	struct album *albums; int n_albums;
	int *by_date; // every photo, oldest first
	uint64_t gen; // counts rescans
};
extern struct library lib;
void lib_init(const char *root, const char *home);
void lib_scan(void);                     // the folders read again (quick: what's known about each photo is kept)
int lib_album_photos(int album, int **out); // an album's photos (album -1: all), oldest first; out is malloc'd
const char *lib_path(int i, char *buf, size_t n); // the photo's full path
void lib_watch_start(void);              // inotify: a change in the folders, and the main loop's woken to scan again
int lib_watch_fd(void);
bool lib_watch_changed(void);            // drains it; true if anything changed
// Thumbnails: made by the worker thread, kept on disk in $HOME/thumbs, and the latest in memory
const struct img *thumb_get(int i);      // the photo's thumbnail if it's in memory, else NULL and it's asked for
void thumb_want_clear(void);             // the ones asked for are no longer wanted (scrolled away): asked again as they're drawn
void worker_start(int wake_fd);          // its results wake the main loop through wake_fd (an eventfd)
// A full-screen picture, decoded by the worker: asked for, then taken once it's there
void full_want(int i);
bool full_take(int i, struct img *out);
void lib_save_index(void);
int worker_collect(bool *resorted);      // the worker's results taken in: true if what's shown may have changed; *resorted if the dates have (all known now)
bool thumb_failed(int i);                // its thumbnail couldn't be made (not a picture after all)
void lib_set_background(bool on);        // every thumbnail made in the background (not as the screensaver)
void thumbs_prune(void);                 // those of photos no longer there, removed
void lib_album_renamed(int album, const char *to); // before it's scanned again: its photos' thumbnails and dates kept, under their new keys

/* ---- usb.c: USB drives, importing and exporting ---- */
struct stick { char name[256]; char path[512]; };
int sticks_list(struct stick *out, int max); // the USB drives mounted (read-only) under /media/music
int sticks_watch_fd(void);               // /proc/self/mountinfo, which polls as mounts change
struct source { char name[256]; int count; bool loose; }; // what's on a drive: an album to be, by folder
int stick_sources(const char *path, const char *label, struct source **out); // its photos grouped as they'd be imported
// A job (import or export) runs on a thread of its own; its progress is read by the main loop
struct job {
	volatile int done, total;   // files
	volatile int copied;        // of done, copied (not there already)
	volatile int unreadable;    // of done, left out: they couldn't be read (or weren't whole)
	volatile int state;         // JOB_*
	volatile int error;         // ERR_*
	volatile bool finished;
	bool noticed;               // (the main thread's) its finish seen to, once
	char stick[256], path[512];
	char only[256];             // one source or album, or "" for everything
	bool only_loose;
	int *ids, n_ids;            // exporting: the photos to go
	int wake_fd;
};
enum { JOB_RUNNING, JOB_FINISHING, JOB_DONE };
enum { ERR_NONE, ERR_FULL, ERR_GONE, ERR_READ, ERR_WRITE, ERR_BUSY, ERR_LOCKED, ERR_KIND, ERR_NOSERVICE, ERR_REPLUG, ERR_STICKFULL };
void import_start(struct job *j);
void export_start(struct job *j);

/* ---- photos.c ---- */
/* ---- deleting and bringing back (trash.c) ---- */
struct trashed { char id[64]; char album[256]; char name[256]; time_t when; off_t size; time_t mtime; };
bool safe_name(const char *s, size_t max);
int root_open(void);
int album_open_dir(int root, const char *album);
bool free_name_in(int dir, const char *want, char *out, size_t n);
bool trash_photo(const char *album, const char *name);
int trash_list(struct trashed **out);
void trash_purge(void);
bool trash_room_for(long long bytes); // room for that many bytes more, removing what's been deleted (oldest first) if need be
long long trash_bytes(void);          // what's been deleted takes: room for new photos too
#define PHOTO_BYTES 80000 // about what a photo kept at the screen's size takes (800 by 480 at quality 90: camera photos came to 60 KB at 640 by 480), to count the room in photos
bool trash_restore(const char *id, char *name_out, size_t n);
void trash_forget(const char *id);
int trash_album(const char *album, int *n);
int delete_album_for_good(const char *album);
bool delete_for_good(const char *album, const char *name);
bool rename_free(int from, const char *name, int dir, const char *want, char *out, size_t n);
void parts_sweep(void);
bool album_rename(const char *from, const char *to);

/* ---- the page for a phone or computer (web.c) ---- */
#define WEB_PORT 8088
bool web_start(int wake_fd);
bool web_listening(void);
void web_tick(void);
void web_pin_open(bool open);
void web_pin(char out[7]);
int web_sessions(void);
void web_disconnect(void);
bool web_address(char *out, size_t n);
void web_changed(void);                  // what the page shows may have changed (it asks every few seconds)
void web_renamed(const char *from, const char *to, bool from_page); // an album renamed: a page showing it follows it
bool web_page_rename(unsigned *seen, char from[256], char to[256]); // the next renamed on the page since *seen

/* ---- the library's keys and thumbnails, for the page ---- */
uint64_t photo_key(const char *rel, off_t size, time_t mtime);
void thumb_path(uint64_t key, const char *suffix, char *buf, size_t n);

extern char home_dir[256];
extern bool debug; // timings to stderr (the journal), while a file called debug is in the app's own folder
uint64_t now_ms(void);

#endif
