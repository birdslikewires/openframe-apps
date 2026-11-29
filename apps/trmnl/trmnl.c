// SPDX-License-Identifier: GPL-3.0-or-later
// TRMNL for the OpenFrame: shows this OpenFrame's TRMNL dashboard full screen, fetching each new screen when TRMNL's refresh rate says, and the next at once on a tap.
//
// A tap fetches the next screen; a long press (a second) is the device's button, doing what its owner chose for it at trmnl.com (special_function): rewind shows the screen before, here, and the rest (identify, guest mode, restarting the playlist, sleep, send to me) are TRMNL's to carry out. Errors go to TRMNL's log for the device (POST /api/log), and every screen too while TRMNL asks for verbose logging.
//
// It's set up as TRMNL's own devices are, by MAC address: until it has a key it shows the address and how to add it at trmnl.com (a BYOD device, model OpenPeak OpenFrame, the address under Developer Perks), and asks TRMNL every half minute (GET /api/setup) until it's there. The key is kept in its own folder ($HOME/trmnl.json); TRMNL forgetting the device (reset_firmware) starts setup again.
//
// A thread of its own talks to TRMNL (libcurl, replies read with jansson) and decodes each screen (WebP, as TRMNL sends the OpenFrame's, or PNG); the main thread only shows what it's handed, in an SDL window (the interface's SDL, through Xwayland). Its own screens were drawn when the package was built (render.py), so it has no fonts: only the MAC address is put together here, a character at a time.
#include <SDL2/SDL.h>
#include <curl/curl.h>
#include <errno.h>
#include <jansson.h>
#include <png.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <webp/decode.h>

#include "screens.h" // render.py's: where the set-up screen's parts go

#define API "https://trmnl.com"
#define MODEL "openframe" // TRMNL's name for the OpenFrame (trmnl.com/api/models): 800x480, its screens as WebP
#ifndef FW_VERSION
#define FW_VERSION "0" // (build.sh gives the package's own, as 26.11.4)
#endif
#define W 800
#define H 480
#define SETUP_EVERY 30        // seconds between asking TRMNL whether the device has been added
#define DEFAULT_REFRESH 900
#define MIN_REFRESH 60
#define TAP_GAP 10            // a tap fetches the next screen at most this often (TRMNL allows 40 requests in 5 minutes), and the button too
#define LONG_PRESS_MS 1000    // held this long, a touch is the button
#define SHARE "/usr/share/ofapp-trmnl"

// What goes to TRMNL's log for the device, kept until it can be sent: errors, and everything while TRMNL asks for verbose logging
#define LOG_KEEP 16
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
static char log_msg[LOG_KEEP][240];
static time_t log_at[LOG_KEEP];
static int log_n;
static bool verbose;

static void vlog(bool error, const char *fmt, va_list ap) {
	char m[240];
	vsnprintf(m, sizeof m, fmt, ap);
	printf("%s\n", m);
	fflush(stdout);
	if (!error && !verbose) return;
	pthread_mutex_lock(&log_mu);
	if (log_n == LOG_KEEP) { // (the oldest goes)
		memmove(log_msg, log_msg + 1, sizeof log_msg[0] * (LOG_KEEP - 1));
		memmove(log_at, log_at + 1, sizeof log_at[0] * (LOG_KEEP - 1));
		log_n--;
	}
	snprintf(log_msg[log_n], sizeof log_msg[0], "%s", m);
	log_at[log_n++] = time(NULL);
	pthread_mutex_unlock(&log_mu);
}
static void logf_(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vlog(false, fmt, ap); va_end(ap); }
static void errf_(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vlog(true, fmt, ap); va_end(ap); }

/* ---- images: 800x480, 32-bit ARGB, as SDL surfaces ---- */

#define MAX_SIDE 4096 // pixels: a screen declaring more isn't decoded (a 16383-pixel WebP would ask for 1 GB)

// A surface for a screen, drawn opaque (TRMNL's WebP may carry alpha, which would otherwise blend over the last screen)
static SDL_Surface *surface(int w, int h) {
	SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
	if (s) SDL_SetSurfaceBlendMode(s, SDL_BLENDMODE_NONE);
	return s;
}
static SDL_Surface *blank(void) { return surface(W, H); }

// A copy of a screen sharing nothing with it (SDL_DuplicateSurface links the two through their blit maps, and they're used on two threads)
static SDL_Surface *copy(SDL_Surface *s) {
	SDL_Surface *d = s ? blank() : NULL;
	if (d) memcpy(d->pixels, s->pixels, (size_t)s->pitch * H);
	return d;
}

// A decoded image at the screen's size (scaled if TRMNL's isn't), or NULL
static SDL_Surface *fit(SDL_Surface *s) {
	if (!s) return NULL;
	if (s->w == W && s->h == H) return s;
	SDL_Surface *d = blank();
	if (d) SDL_BlitScaled(s, NULL, d, NULL);
	SDL_FreeSurface(s);
	return d;
}

static SDL_Surface *decode_webp(const unsigned char *b, size_t n) {
	int w, h;
	if (!WebPGetInfo(b, n, &w, &h) || w > MAX_SIDE || h > MAX_SIDE) return NULL;
	SDL_Surface *s = surface(w, h);
	if (!s) return NULL;
	// (ARGB8888 is BGRA in memory, little-endian)
	if (!WebPDecodeBGRAInto(b, n, s->pixels, (size_t)s->pitch * h, s->pitch)) { SDL_FreeSurface(s); return NULL; }
	return fit(s);
}

static SDL_Surface *decode_png(png_imagep img) {
	img->format = PNG_FORMAT_BGRA;
	if (img->width > MAX_SIDE || img->height > MAX_SIDE) { png_image_free(img); return NULL; }
	SDL_Surface *s = surface(img->width, img->height);
	if (!s) { png_image_free(img); return NULL; }
	if (!png_image_finish_read(img, NULL, s->pixels, s->pitch, NULL)) { SDL_FreeSurface(s); return NULL; }
	return s;
}

static SDL_Surface *decode(const unsigned char *b, size_t n) {
	if (n > 12 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WEBP", 4)) return decode_webp(b, n);
	png_image img = { .version = PNG_IMAGE_VERSION };
	if (n > 8 && !png_sig_cmp(b, 0, 8) && png_image_begin_read_from_memory(&img, b, n)) return fit(decode_png(&img));
	errf_("a screen in a format this doesn't read (%zu bytes)", n);
	return NULL;
}

static SDL_Surface *load_png(const char *name) {
	char p[256];
	snprintf(p, sizeof p, SHARE "/%s", name);
	png_image img = { .version = PNG_IMAGE_VERSION };
	if (!png_image_begin_read_from_file(&img, p)) { logf_("can't read %s", p); return NULL; }
	return decode_png(&img);
}

// The set-up screen for this address, with a note under it (a file name, or NULL)
static SDL_Surface *setup_screen(const char *mac, const char *note) {
	SDL_Surface *s = load_png("setup.png"), *chars = load_png("mac-chars.png");
	if (!s || !chars) { SDL_FreeSurface(chars); return s; }
	for (int i = 0; mac[i]; i++) {
		const char *c = strchr(MAC_CHARS, mac[i]);
		if (!c) continue;
		SDL_Rect from = { (int)(c - MAC_CHARS) * MAC_CELL_W, 0, MAC_CELL_W, MAC_CELL_H }, to = { MAC_X + i * MAC_CELL_W, MAC_Y, 0, 0 };
		SDL_BlitSurface(chars, &from, s, &to);
	}
	SDL_FreeSurface(chars);
	if (note) {
		SDL_Surface *n = load_png(note);
		SDL_Rect to = { 0, NOTE_Y, 0, 0 };
		if (n) SDL_BlitSurface(n, NULL, s, &to);
		SDL_FreeSurface(n);
	}
	return s;
}

/* ---- handing screens to the window ---- */

static Uint32 ev_screen;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tap_cond; // (on the monotonic clock: main sets it up)
enum { WOKE_TIME, WOKE_TAP, WOKE_BUTTON };
static int woke; // (what wait_for brings it back for, other than the time)

static void show(SDL_Surface *s) {
	if (!s) return;
	SDL_Event e = { .type = ev_screen };
	e.user.data1 = s;
	if (SDL_PushEvent(&e) != 1) SDL_FreeSurface(s);
}

// Wait so many seconds, or less for a tap or the button; what it was
static int wait_for(int secs) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t); // (not the wall clock, which NTP moves after a start)
	t.tv_sec += secs;
	pthread_mutex_lock(&mu);
	while (woke == WOKE_TIME && pthread_cond_timedwait(&tap_cond, &mu, &t) != ETIMEDOUT) {}
	int w = woke;
	woke = WOKE_TIME;
	pthread_mutex_unlock(&mu);
	return w;
}

static void wake(int why) {
	pthread_mutex_lock(&mu);
	woke = why;
	pthread_cond_signal(&tap_cond);
	pthread_mutex_unlock(&mu);
}

/* ---- talking to TRMNL ---- */

struct buf { unsigned char *d; size_t n; };

static size_t grow(char *p, size_t size, size_t n, void *ctx) {
	struct buf *b = ctx;
	size_t add = size * n;
	if (b->n + add > 8 << 20) return 0; // (no screen is this big)
	unsigned char *d = realloc(b->d, b->n + add + 1);
	if (!d) return 0;
	memcpy(d + b->n, p, add);
	b->d = d;
	b->n += add;
	b->d[b->n] = 0;
	return add;
}

// GET a URL (or POST to it, with a body), with headers ("Name: value", NULL-terminated); the reply's body and HTTP status, or false. HTTPS only. Redirects are followed only for screens (follow): the API's calls carry the device's key, which mustn't go on to another host.
static bool request(const char *url, const char *const *headers, const char *post, bool follow, struct buf *out, long *status) {
	*out = (struct buf){ 0 };
	if (status) *status = 0;
	CURL *c = curl_easy_init();
	if (!c) return false;
	struct curl_slist *hl = NULL;
	for (int i = 0; headers && headers[i]; i++) hl = curl_slist_append(hl, headers[i]);
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_HTTPHEADER, hl);
	curl_easy_setopt(c, CURLOPT_USERAGENT, "OpenFrame-TRMNL/" FW_VERSION);
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, follow ? 1L : 0L);
	curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
	curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https");
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, grow);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
	if (post) curl_easy_setopt(c, CURLOPT_POSTFIELDS, post);
	CURLcode r = curl_easy_perform(c);
	if (r != CURLE_OK) errf_("%s: %s", url, curl_easy_strerror(r));
	else if (status) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, status);
	curl_slist_free_all(hl);
	curl_easy_cleanup(c);
	if (r != CURLE_OK) { free(out->d); *out = (struct buf){ 0 }; }
	return r == CURLE_OK;
}

// A call to TRMNL's API: its JSON reply (TRMNL answers errors with JSON too), or NULL if it couldn't be reached or read
static json_t *api(const char *path, const char *const *headers) {
	char url[256];
	snprintf(url, sizeof url, API "/api/%s", path);
	struct buf b;
	long code;
	if (!request(url, headers, NULL, false, &b, &code)) return NULL;
	json_error_t err;
	json_t *j = json_loadb((const char *)b.d, b.n, 0, &err);
	if (!j) errf_("%s: HTTP %ld, not JSON (%s)", path, code, err.text);
	free(b.d);
	return j;
}

static const char *jstr(json_t *j, const char *k) { return json_string_value(json_object_get(j, k)); }
// A whole number from a reply, however it's sent (a number, or text, as TRMNL's documented examples have refresh_rate), kept within a day either way so nothing overflows
static long jint(json_t *j, const char *k, long def) {
	json_t *v = json_object_get(j, k);
	double d;
	if (json_is_integer(v)) d = (double)json_integer_value(v);
	else if (json_is_real(v)) d = json_real_value(v);
	else if (json_is_string(v) && *json_string_value(v)) {
		char *end;
		d = strtod(json_string_value(v), &end);
		if (*end) return def;
	} else return def;
	return d != d ? def : d < -86400 ? -86400 : d > 86400 ? 86400 : (long)d;
}

// What's kept for TRMNL's log, sent to it ({"logs": [{"message", "created_at"}...]}), and forgotten once it has it
static void post_logs(const char *id_h, const char *key_h) {
	pthread_mutex_lock(&log_mu);
	int n = log_n;
	json_t *logs = json_array();
	for (int i = 0; i < n; i++) json_array_append_new(logs, json_pack("{s:s, s:I}", "message", log_msg[i], "created_at", (json_int_t)log_at[i]));
	pthread_mutex_unlock(&log_mu);
	if (!n) { json_decref(logs); return; }
	json_t *body = json_pack("{s:o}", "logs", logs);
	char *text = json_dumps(body, JSON_COMPACT);
	json_decref(body);
	const char *h[] = { id_h, key_h, "Content-Type: application/json", NULL };
	struct buf b = { 0 };
	long code = 0;
	bool sent = text && request(API "/api/log", h, text, false, &b, &code);
	free(text);
	free(b.d);
	if (!sent || code < 200 || code > 299) return; // (kept for next time: TRMNL hasn't them)
	pthread_mutex_lock(&log_mu); // (what came meanwhile stays)
	memmove(log_msg, log_msg + n, sizeof log_msg[0] * (log_n - n));
	memmove(log_at, log_at + n, sizeof log_at[0] * (log_n - n));
	log_n -= n;
	pthread_mutex_unlock(&log_mu);
}

/* ---- this OpenFrame, and what it keeps ---- */

// The Wi-Fi signal, in dBm, as TRMNL's dashboard shows it: the kernel's own level for wlan0, if that's where the network goes (the default route's); on Ethernet, which TRMNL has no way to say, -30, as strong as Wi-Fi gets in practice
static int rssi(void) {
	char line[256], iface[32] = "";
	FILE *f = fopen("/proc/net/route", "r");
	if (f) {
		unsigned long dest;
		while (fgets(line, sizeof line, f))
			if (sscanf(line, "%31s %lx", iface, &dest) == 2 && dest == 0) break;
			else iface[0] = 0;
		fclose(f);
	}
	if (strncmp(iface, "wlan", 4)) return -30;
	int level = -30;
	f = fopen("/proc/net/wireless", "r");
	if (!f) return level;
	size_t n = strlen(iface);
	while (fgets(line, sizeof line, f)) {
		char *p = line + strspn(line, " ");
		float link, lv;
		if (!strncmp(p, iface, n) && p[n] == ':' && sscanf(p + n + 1, "%*s %f %f", &link, &lv) == 2) { level = (int)lv; break; }
	}
	fclose(f);
	return level < -120 || level > 0 ? -30 : level;
}

// An interface's MAC address, in capitals, or false
static bool iface_mac(const char *iface, char *out, size_t n) {
	char p[64], a[32] = "";
	snprintf(p, sizeof p, "/sys/class/net/%s/address", iface);
	FILE *f = fopen(p, "r");
	if (!f) return false;
	if (!fgets(a, sizeof a, f)) a[0] = 0;
	fclose(f);
	a[strcspn(a, "\n")] = 0;
	for (char *c = a; *c; c++) if (*c >= 'a' && *c <= 'f') *c -= 32;
	if (strlen(a) != 17 || !strcmp(a, "00:00:00:00:00:00")) return false;
	snprintf(out, n, "%s", a);
	return true;
}

// Its MAC address, as TRMNL knows a device by: the one it was set up with, if it's one of this OpenFrame's; else the Wi-Fi card's, burned into the card, else Ethernet's (which OpenBeak's firmware keeps the same for the unit). Opened as it starts, the Wi-Fi card can come after Ethernet, so for its first 20 s it waits for the address it was set up with or the card's before taking Ethernet's.
static bool mac_address(const char *saved, char *out, size_t n) {
	for (int t = 0;; t++) {
		char w[24] = "", e[24] = "";
		bool hw = iface_mac("wlan0", w, sizeof w), he = iface_mac("eth0", e, sizeof e);
		if (saved[0] && ((hw && !strcmp(w, saved)) || (he && !strcmp(e, saved)))) { snprintf(out, n, "%s", saved); return true; }
		if (hw && (!saved[0] || t >= 20)) { snprintf(out, n, "%s", w); return true; }
		if (he && t >= 20) { snprintf(out, n, "%s", e); return true; }
		if (t >= 20 && !hw && !he) return false;
		sleep(1);
	}
}

static char state_path[512];
static char api_key[128], friendly_id[32];

// The address the key in the folder was given for, if there's one
static void state_mac(char *out, size_t n) {
	out[0] = 0;
	json_t *j = json_load_file(state_path, 0, NULL);
	if (j && jstr(j, "mac")) snprintf(out, n, "%s", jstr(j, "mac"));
	json_decref(j);
}

static void state_load(const char *mac) {
	api_key[0] = friendly_id[0] = 0;
	json_t *j = json_load_file(state_path, 0, NULL);
	if (!j) return;
	const char *m = jstr(j, "mac"), *k = jstr(j, "api_key"), *f = jstr(j, "friendly_id");
	if (m && k && !strcmp(m, mac)) { // (a key for another address, the folder moved, say: set up again)
		snprintf(api_key, sizeof api_key, "%s", k);
		snprintf(friendly_id, sizeof friendly_id, "%s", f ? f : "");
	}
	json_decref(j);
}

static void state_save(const char *mac) {
	char tmp[520];
	snprintf(tmp, sizeof tmp, "%s.new", state_path);
	json_t *j = api_key[0] ? json_pack("{s:s, s:s, s:s}", "mac", mac, "api_key", api_key, "friendly_id", friendly_id) : json_object();
	if (j && !json_dump_file(j, tmp, 0)) rename(tmp, state_path);
	json_decref(j);
}

/* ---- the thread that talks to TRMNL ---- */

static void *worker(void *arg) {
	(void)arg;
	char mac[24], saved[24];
	state_mac(saved, sizeof saved);
	while (!mac_address(saved, mac, sizeof mac)) { // (no network card yet: say so, and look again now and then)
		show(load_png("no-mac.png"));
		sleep(SETUP_EVERY);
	}
	state_load(mac);
	char id_h[64], key_h[192], refresh_h[48], rssi_h[24], shown[256] = "";
	snprintf(id_h, sizeof id_h, "ID: %s", mac);
	int refresh = DEFAULT_REFRESH, woke_for = WOKE_TIME, fails = 0;
	SDL_Surface *now_s = NULL, *before_s = NULL; // copies of the screen showing and the one before it, for rewind
	for (;;) {
		if (!api_key[0]) {
			const char *h[] = { id_h, "Model: " MODEL, "FW-Version: " FW_VERSION, "Width: 800", "Height: 480", NULL };
			json_t *r = api("setup", h);
			const char *note = r ? "note-trouble.png" : "note-offline.png";
			if (r && jint(r, "status", 0) == 200 && jstr(r, "api_key")) {
				snprintf(api_key, sizeof api_key, "%s", jstr(r, "api_key"));
				snprintf(friendly_id, sizeof friendly_id, "%s", jstr(r, "friendly_id") ? jstr(r, "friendly_id") : "");
				state_save(mac);
				logf_("set up as %s", friendly_id);
				json_decref(r);
				shown[0] = 0;
				continue;
			}
			if (r) {
				logf_("setup: %ld %s", jint(r, "status", 0), jstr(r, "message") ? jstr(r, "message") : "");
				if (jint(r, "status", 0) == 404) note = NULL; // (not added yet: the screen says what to do)
				json_decref(r);
			}
			show(setup_screen(mac, note));
			wait_for(SETUP_EVERY);
			continue;
		}

		snprintf(key_h, sizeof key_h, "Access-Token: %s", api_key);
		snprintf(refresh_h, sizeof refresh_h, "Refresh-Rate: %d", refresh);
		snprintf(rssi_h, sizeof rssi_h, "RSSI: %d", rssi());
		// mains powered, as TRMNL's firmware says it (its request_headers.cpp): on USB power and full, at the 4.2 V it reports with no battery; never the low-battery screen
		// the button: "true" asks TRMNL to do what its owner chose for it, as the firmware's button does (as Special-Function: TRMNL's server doesn't see the firmware's special_function, a header name with an underscore, which web servers commonly drop)
		bool button = woke_for == WOKE_BUTTON;
		const char *h[] = { id_h, key_h, refresh_h, rssi_h, "Model: " MODEL, "FW-Version: " FW_VERSION, "Width: 800", "Height: 480",
			"USB-Connected: true", "Percent-Charged: 100", "Battery-Voltage: 4.2", verbose ? "Log-Level: debug" : "Log-Level: info",
			button ? "Special-Function: true" : NULL, NULL };
		json_t *r = api("display", h);
		int next = MIN_REFRESH;
		if (r && json_is_true(json_object_get(r, "reset_firmware"))) {
			errf_("TRMNL no longer knows this device: %s", jstr(r, "error") ? jstr(r, "error") : "");
			api_key[0] = 0;
			state_save(mac);
			json_decref(r);
			wait_for(SETUP_EVERY); // (not straight back: a server that gives a key and then refuses it would have it spin)
			continue;
		}
		if (!r) {
			// TRMNL not reached (or not making sense): if nothing's shown yet, say so rather than a blank screen, and try again sooner at first (after a start, the clock isn't set until NTP, and TLS fails till it is)
			if (!now_s && !fails) show(load_png("offline.png"));
			next = ++fails <= 6 ? 10 : MIN_REFRESH;
		} else {
			fails = 0;
			long rr = jint(r, "refresh_rate", refresh); // (the button's reply has none: as it was)
			next = rr < MIN_REFRESH ? MIN_REFRESH : rr > 86400 ? 86400 : (int)rr;
			const char *url = jstr(r, "image_url"), *name = jstr(r, "filename"), *action = button ? jstr(r, "action") : NULL;
			const char *vl = jstr(r, "verbose_logging");
			if (vl) verbose = !strcmp(vl, "debug");
			if (button) logf_("button: TRMNL says %s (its special_function %s)", action ? action : "nothing to do", jstr(r, "special_function") ? jstr(r, "special_function") : "none");
			if (action && !strcmp(action, "rewind")) {
				// the screen before, kept here (TRMNL's firmware keeps it too)
				if (before_s) {
					SDL_Surface *t = now_s;
					now_s = before_s;
					before_s = t;
					show(copy(now_s));
					shown[0] = 0; // (so the next screen is fetched whatever its name)
				}
			} else if (action && (!strcmp(action, "sleep") || !strcmp(action, "send_to_me"))) {
				// nothing new to show: a long pause (its refresh rate), or the screen on its way by email
			} else if (jint(r, "status", 0) == 202) {
				show(load_png("unclaimed.png"));
				shown[0] = 0;
			} else if (url) {
				// (the same name is the same screen: nothing to fetch)
				if (!name || strcmp(name, shown)) {
					struct buf b;
					long code;
					SDL_Surface *s = request(url, NULL, NULL, true, &b, &code) && code / 100 == 2 ? decode(b.d, b.n) : NULL;
					free(b.d);
					if (s) {
						SDL_FreeSurface(before_s);
						before_s = now_s;
						now_s = copy(s);
						show(s);
						snprintf(shown, sizeof shown, "%s", name ? name : "");
					} else {
						errf_("couldn't show screen %s", name ? name : "?");
						next = MIN_REFRESH;
					}
				}
				logf_("screen %s, next in %d s", name ? name : "?", next);
			} else {
				errf_("display: nothing to show (status %ld)", jint(r, "status", 0));
				next = MIN_REFRESH; // (not a whole refresh for an error)
			}
			json_decref(r);
			post_logs(id_h, key_h);
		}
		refresh = next;
		woke_for = wait_for(next);
	}
	return NULL;
}

int main(int argc, char **argv) {
	(void)argc; (void)argv;
	snprintf(state_path, sizeof state_path, "%s/trmnl.json", getenv("HOME") ? getenv("HOME") : ".");
	curl_global_init(CURL_GLOBAL_DEFAULT);
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(&tap_cond, &ca);
	if (SDL_Init(SDL_INIT_VIDEO) != 0) { logf_("SDL: %s", SDL_GetError()); return 1; }
	ev_screen = SDL_RegisterEvents(1);
	SDL_Window *win = SDL_CreateWindow("TRMNL", 0, 0, W, H, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_BORDERLESS);
	if (!win) { logf_("SDL: %s", SDL_GetError()); return 1; }
	SDL_ShowCursor(SDL_DISABLE);
	SDL_Surface *cur = NULL;
	pthread_t t;
	pthread_create(&t, NULL, worker, NULL);
	Uint32 last_tap = SDL_GetTicks(), down_at = 0; // (as if just tapped: the tap that opened it, on its tile, reaches it too)
	SDL_Event e;
	while (SDL_WaitEvent(&e)) {
		if (e.type == SDL_QUIT) break;
		if (e.type == ev_screen) {
			SDL_FreeSurface(cur);
			cur = e.user.data1;
		} else if (e.type == SDL_MOUSEBUTTONDOWN) { // (a touch, as SDL gives it: through Xwayland, the touch screen is a pointer)
			down_at = SDL_GetTicks();
			continue;
		} else if (e.type == SDL_MOUSEBUTTONUP) {
			Uint32 now = SDL_GetTicks();
			bool held = down_at && now - down_at >= LONG_PRESS_MS;
			down_at = 0;
			if (now - last_tap >= TAP_GAP * 1000) {
				last_tap = now;
				wake(held ? WOKE_BUTTON : WOKE_TAP);
			}
			continue;
		} else if (e.type != SDL_WINDOWEVENT) continue;
		SDL_Surface *ws = SDL_GetWindowSurface(win);
		if (!ws) continue;
		if (cur) SDL_BlitScaled(cur, NULL, ws, NULL);
		else SDL_FillRect(ws, NULL, SDL_MapRGB(ws->format, 255, 255, 255));
		SDL_UpdateWindowSurface(win);
	}
	return 0; // (the thread goes with the process)
}
