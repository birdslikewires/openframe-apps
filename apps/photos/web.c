// SPDX-License-Identifier: GPL-3.0-or-later
// Photos: its page for a phone or a computer, on the local network, at the OpenFrame's address,
// port 8088. Photos' Phone or computer screen shows the address, a PIN and a QR code holding
// both; the PIN is new each time the screen opens and is only taken while it shows. Getting it
// right gives that browser a cookie that lasts till it's been unused for half an hour, or the
// screen's Disconnect. With it, the page lists the albums and their photos, sends photos to an
// album (a new one, or none), deletes photos and albums, and brings back what's been deleted in
// the last 30 days (trash.c). What it changes, the library sees as it does any change to its
// folders.
//
// It listens only from when the screen first opens till nobody's connected and the screen's
// gone, in threads of their own: one taking connections and one for each (up to 8), at a lower
// priority than the screen's drawing, with one thumbnail made at a time. Plain HTTP: the
// network is the owner's own, the PIN is never sent in the clear but once (the QR code puts it
// after a #, which the browser keeps to itself), and every change needs a header no other site's
// page can send, besides the cookie (SameSite=Strict).
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "photos.h"
#include "page.h" // the page itself, web/index.html, made into page_html[] by build.sh

#define MAX_CONN 8
#define SESS_MAX 8
#define SESS_IDLE_MS (30 * 60 * 1000)
#define MAX_UPLOAD (200LL << 20)
#define WEB_THUMB 240
#define TRIES 5         // wrong PINs before a pause
#define PAUSE_MS 30000

static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t thumbing = PTHREAD_MUTEX_INITIALIZER;
static struct { char tok[33]; uint64_t last; } sess[SESS_MAX];
static char pin[7];
static bool pin_open;
static int fails;
static uint64_t paused_till;
static int lsock = -1;
static pthread_t acc;
static atomic_int conns;
static int wake = -1;

static void wake_main(void) {
	uint64_t one = 1;
	if (wake >= 0 && write(wake, &one, sizeof one) < 0) { /* (woken already) */ }
}

/* ---- changes, for the page to notice: a count of them, and the last few albums renamed, so a page showing one follows it ---- */

#define REN_MAX 8
static atomic_uint changes;
static struct { unsigned n; bool from_page; char from[256], to[256]; } ren[REN_MAX]; // under mx
static unsigned ren_n;

void web_changed(void) { atomic_fetch_add(&changes, 1); }

void web_renamed(const char *from, const char *to, bool from_page) {
	pthread_mutex_lock(&mx);
	unsigned n = ++ren_n;
	ren[n % REN_MAX].n = n;
	ren[n % REN_MAX].from_page = from_page;
	snprintf(ren[n % REN_MAX].from, sizeof ren[0].from, "%s", from);
	snprintf(ren[n % REN_MAX].to, sizeof ren[0].to, "%s", to);
	pthread_mutex_unlock(&mx);
	web_changed();
}

// The next album renamed on the page since *seen (for the screen to follow it), or false
bool web_page_rename(unsigned *seen, char from[256], char to[256]) {
	bool got = false;
	pthread_mutex_lock(&mx);
	for (unsigned n = *seen + 1; n <= ren_n && !got; n++) {
		*seen = n;
		if (ren_n - n >= REN_MAX || ren[n % REN_MAX].n != n || !ren[n % REN_MAX].from_page) continue;
		memcpy(from, ren[n % REN_MAX].from, 256);
		memcpy(to, ren[n % REN_MAX].to, 256);
		got = true;
	}
	pthread_mutex_unlock(&mx);
	return got;
}

static void random_bytes(uint8_t *b, size_t n) {
	size_t got = 0;
	while (got < n) {
		ssize_t r = getrandom(b + got, n - got, 0);
		if (r > 0) got += (size_t)r;
		else if (errno != EINTR) break;
	}
}

/* ---- sessions and the PIN ---- */

static int sessions_locked(void) {
	uint64_t now = now_ms();
	int n = 0;
	for (int i = 0; i < SESS_MAX; i++) {
		if (sess[i].tok[0] && now - sess[i].last > SESS_IDLE_MS) sess[i].tok[0] = 0;
		if (sess[i].tok[0]) n++;
	}
	return n;
}
int web_sessions(void) {
	pthread_mutex_lock(&mx);
	int n = sessions_locked();
	pthread_mutex_unlock(&mx);
	return n;
}
void web_disconnect(void) {
	pthread_mutex_lock(&mx);
	for (int i = 0; i < SESS_MAX; i++) sess[i].tok[0] = 0;
	pthread_mutex_unlock(&mx);
}

// The screen's opened (a new PIN) or closed (none taken)
void web_pin_open(bool open) {
	pthread_mutex_lock(&mx);
	pin_open = open;
	if (open) {
		for (int i = 0; i < 6; i++) {
			uint8_t b;
			do random_bytes(&b, 1); while (b >= 250); // (no digit likelier than another)
			pin[i] = (char)('0' + b % 10);
		}
		pin[6] = 0;
		fails = 0;
	}
	pthread_mutex_unlock(&mx);
}
void web_pin(char out[7]) {
	pthread_mutex_lock(&mx);
	memcpy(out, pin, 7);
	pthread_mutex_unlock(&mx);
}

/* ---- the OpenFrame's address: Ethernet's, or else Wi-Fi's, or any other ---- */

bool web_address(char *out, size_t n) {
	struct ifaddrs *ifs, *i;
	if (getifaddrs(&ifs) < 0) return false;
	int best = 0;
	char ip[INET_ADDRSTRLEN] = "";
	for (i = ifs; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
		int rank = !strncmp(i->ifa_name, "eth", 3) || !strncmp(i->ifa_name, "en", 2) ? 3 : !strncmp(i->ifa_name, "wl", 2) ? 2 : 1;
		if (rank <= best) continue;
		best = rank;
		inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof ip);
	}
	freeifaddrs(ifs);
	if (!best) return false;
	snprintf(out, n, "http://%s:%d", ip, WEB_PORT);
	return true;
}

/* ---- requests ---- */

struct conn {
	int fd;
	char buf[16384];
	size_t have;
};
struct req {
	char method[8], path[256], query[2048], cookie[512], modified[24], taken[24], source[24];
	long long length;
	bool ours, close, expect;
};

static bool send_all(int fd, const void *p, size_t n) {
	const char *c = p;
	while (n) {
		ssize_t w = send(fd, c, n, MSG_NOSIGNAL);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return false;
		c += w;
		n -= (size_t)w;
	}
	return true;
}

static const char *reason(int code) {
	switch (code) {
	case 200: return "OK";
	case 400: return "Bad Request";
	case 401: return "Unauthorized";
	case 403: return "Forbidden";
	case 404: return "Not Found";
	case 409: return "Conflict";
	case 413: return "Payload Too Large";
	case 415: return "Unsupported Media Type";
	case 429: return "Too Many Requests";
	case 507: return "Insufficient Storage";
	default: return "Error";
	}
}

static bool respond(struct conn *c, int code, const char *type, const void *body, size_t n, const char *extra) {
	char h[1024];
	int hl = snprintf(h, sizeof h,
		"HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nX-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\n%s%s\r\n",
		code, reason(code), type, n, extra ? extra : "", extra && strstr(extra, "Cache-Control") ? "" : "Cache-Control: no-store\r\n");
	return send_all(c->fd, h, (size_t)hl) && (!n || send_all(c->fd, body, n));
}
static bool json(struct conn *c, int code, const char *s) { return respond(c, code, "application/json", s, strlen(s), NULL); }

// The request's line and headers; what follows of its body stays in c->buf
static bool read_req(struct conn *c, struct req *r) {
	memset(r, 0, sizeof *r);
	char *end;
	for (;;) {
		c->buf[c->have] = 0;
		if ((end = strstr(c->buf, "\r\n\r\n"))) break;
		if (c->have >= sizeof c->buf - 1) return false;
		ssize_t n = recv(c->fd, c->buf + c->have, sizeof c->buf - 1 - c->have, 0);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) return false;
		c->have += (size_t)n;
	}
	*end = 0;
	char *line = c->buf, *next = strstr(line, "\r\n");
	if (next) *next = 0;
	char target[2300];
	if (sscanf(line, "%7s %2299s", r->method, target) != 2) return false;
	char *q = strchr(target, '?');
	if (q) { *q = 0; snprintf(r->query, sizeof r->query, "%.2047s", q + 1); }
	snprintf(r->path, sizeof r->path, "%.255s", target);
	for (char *h = next ? next + 2 : NULL; h && *h; h = next ? next + 2 : NULL) {
		next = strstr(h, "\r\n");
		if (next) *next = 0;
		char *v = strchr(h, ':');
		if (!v) continue;
		*v++ = 0;
		while (*v == ' ') v++;
		if (!strcasecmp(h, "Content-Length")) r->length = atoll(v);
		else if (!strcasecmp(h, "Cookie")) snprintf(r->cookie, sizeof r->cookie, "%.511s", v);
		else if (!strcasecmp(h, "X-Photos")) r->ours = true;
		else if (!strcasecmp(h, "X-Modified")) snprintf(r->modified, sizeof r->modified, "%.23s", v);
		else if (!strcasecmp(h, "X-Taken")) snprintf(r->taken, sizeof r->taken, "%.23s", v);
		else if (!strcasecmp(h, "X-Source-Size")) snprintf(r->source, sizeof r->source, "%.23s", v);
		else if (!strcasecmp(h, "Connection") && !strcasecmp(v, "close")) r->close = true;
		else if (!strcasecmp(h, "Expect") && !strcasecmp(v, "100-continue")) r->expect = true;
	}
	// the body's start, to the front
	size_t used = (size_t)(end + 4 - c->buf);
	memmove(c->buf, c->buf + used, c->have - used);
	c->have -= used;
	return true;
}

// Up to n of the body
static ssize_t body_read(struct conn *c, void *dst, size_t n) {
	if (c->have) {
		size_t k = c->have < n ? c->have : n;
		memcpy(dst, c->buf, k);
		memmove(c->buf, c->buf + k, c->have - k);
		c->have -= k;
		return (ssize_t)k;
	}
	for (;;) {
		ssize_t r = recv(c->fd, dst, n, 0);
		if (r < 0 && errno == EINTR) continue;
		return r;
	}
}
// A small body, whole
static bool body_small(struct conn *c, struct req *r, char *out, size_t n) {
	if (r->length < 0 || (size_t)r->length >= n) return false;
	size_t got = 0;
	while (got < (size_t)r->length) {
		ssize_t k = body_read(c, out + got, (size_t)r->length - got);
		if (k <= 0) return false;
		got += (size_t)k;
	}
	out[got] = 0;
	return true;
}

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
// key's value in a query string (or a form body), decoded; false if it isn't there
static bool qget(const char *q, const char *key, char *out, size_t n) {
	size_t kl = strlen(key);
	for (const char *p = q; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
		if (strncmp(p, key, kl) || p[kl] != '=') continue;
		size_t o = 0;
		for (const char *s = p + kl + 1; *s && *s != '&' && o + 1 < n; s++) {
			if (*s == '%' && hexv(s[1]) >= 0 && hexv(s[2]) >= 0) { out[o++] = (char)(hexv(s[1]) << 4 | hexv(s[2])); s += 2; }
			else out[o++] = *s == '+' ? ' ' : *s;
		}
		out[o] = 0;
		return strlen(out) == o; // (no NUL hidden in it)
	}
	out[0] = 0;
	return false;
}

/* ---- JSON ---- */

struct sb { char *p; size_t n, cap; };
static void sb_add(struct sb *b, const char *fmt, ...) {
	va_list a;
	for (;;) {
		size_t room = b->cap - b->n;
		va_start(a, fmt);
		int k = vsnprintf(b->p ? b->p + b->n : NULL, b->p ? room : 0, fmt, a);
		va_end(a);
		if (k < 0) return;
		if (b->p && (size_t)k < room) { b->n += (size_t)k; return; }
		size_t cap = (b->cap ? b->cap * 2 : 1024) + (size_t)k;
		char *np = realloc(b->p, cap);
		if (!np) return;
		b->p = np;
		b->cap = cap;
	}
}
static void sb_str(struct sb *b, const char *s) {
	sb_add(b, "\"");
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p == '"' || *p == '\\') sb_add(b, "\\%c", *p);
		else if (*p < 0x20) sb_add(b, "\\u%04x", *p);
		else sb_add(b, "%c", *p);
	}
	sb_add(b, "\"");
}

/* ---- what's there ---- */

struct entry { char name[256]; off_t size; time_t mtime; };
static int cmp_entry(const void *a, const void *b) {
	const struct entry *x = a, *y = b;
	return x->mtime < y->mtime ? -1 : x->mtime > y->mtime ? 1 : strcmp(x->name, y->name);
}
// The photos straight in dir, oldest first
static int photos_in(int dir, struct entry **out) {
	*out = NULL;
	DIR *d = fdopendir(dup(dir));
	if (d) rewinddir(d); // (a dup shares where reading's got to)
	if (!d) return 0;
	int n = 0, cap = 0;
	struct entry *v = NULL;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (!is_photo_name(de->d_name)) continue;
		struct stat st;
		if (fstatat(dir, de->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode) || !st.st_size) continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 64;
			struct entry *nv = realloc(v, (size_t)cap * sizeof *v);
			if (!nv) break;
			v = nv;
		}
		snprintf(v[n].name, sizeof v[n].name, "%s", de->d_name);
		v[n].size = st.st_size;
		v[n].mtime = st.st_mtime;
		n++;
	}
	closedir(d);
	qsort(v, (size_t)n, sizeof *v, cmp_entry);
	*out = v;
	return n;
}

static int cmp_str(const void *a, const void *b) { return strcasecmp(*(char *const *)a, *(char *const *)b); }

// "free" and "total": the owner's folder's quota, as statfs gives it (-1 if it can't), what's been deleted counting as free (it's removed to make room for new photos)
static void room_json(struct sb *b) {
	struct statvfs v;
	long long avail = -1, total = -1;
	if (statvfs(lib.root, &v) == 0 && v.f_blocks) {
		total = (long long)v.f_blocks * v.f_frsize;
		avail = (long long)v.f_bavail * v.f_frsize + trash_bytes();
		if (avail > total) avail = total;
	}
	sb_add(b, "\"free\":%lld,\"total\":%lld", avail, total);
}

static void api_state(struct conn *c) {
	int root = root_open();
	if (root < 0) { json(c, 500, "{}"); return; }
	struct sb b = { 0 };
	sb_add(&b, "{\"albums\":[");
	// the albums, by name
	char **names = NULL;
	int nn = 0, cap = 0;
	DIR *d = fdopendir(dup(root));
	if (d) rewinddir(d); // (a dup shares where reading's got to)
	if (d) {
		struct dirent *de;
		while ((de = readdir(d))) {
			struct stat st;
			if (!safe_name(de->d_name, 255) || fstatat(root, de->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(st.st_mode)) continue;
			if (nn == cap) {
				cap = cap ? cap * 2 : 32;
				char **nv = realloc(names, (size_t)cap * sizeof *names);
				if (!nv) break;
				names = nv;
			}
			names[nn++] = strdup(de->d_name);
		}
		closedir(d);
	}
	qsort(names, (size_t)nn, sizeof *names, cmp_str);
	bool first = true;
	for (int k = 0; k < nn; k++) {
		int a = names[k] ? album_open_dir(root, names[k]) : -1;
		if (a >= 0) {
			struct entry *e;
			int n = photos_in(a, &e);
			sb_add(&b, "%s{\"name\":", first ? "" : ",");
			sb_str(&b, names[k]);
			sb_add(&b, ",\"count\":%d,\"cover\":", n);
			sb_str(&b, n ? e[n - 1].name : "");
			sb_add(&b, "}");
			first = false;
			free(e);
			close(a);
		}
		free(names[k]);
	}
	free(names);
	struct entry *e;
	int n = photos_in(root, &e);
	sb_add(&b, "],\"loose\":{\"count\":%d,\"cover\":", n);
	sb_str(&b, n ? e[n - 1].name : "");
	free(e);
	struct trashed *t;
	int nt = trash_list(&t);
	free(t);
	sb_add(&b, "},\"deleted\":%d,", nt);
	room_json(&b);
	sb_add(&b, "}");
	close(root);
	json(c, 200, b.p ? b.p : "{}");
	free(b.p);
}

static void api_photos(struct conn *c, const char *album) {
	int root = root_open(), dir = root >= 0 ? album_open_dir(root, album) : -1;
	if (dir < 0) { json(c, 404, "{\"error\":\"gone\"}"); if (root >= 0) close(root); return; }
	struct entry *e;
	int n = photos_in(dir, &e);
	struct sb b = { 0 };
	sb_add(&b, "{\"photos\":[");
	for (int i = 0; i < n; i++) {
		sb_add(&b, "%s{\"name\":", i ? "," : "");
		sb_str(&b, e[i].name);
		sb_add(&b, ",\"size\":%lld,\"mtime\":%lld}", (long long)e[i].size, (long long)e[i].mtime);
	}
	sb_add(&b, "]}");
	json(c, 200, b.p);
	free(b.p);
	free(e);
	close(dir);
	close(root);
}

static bool send_file(struct conn *c, int f, const char *type, const char *extra) {
	struct stat st;
	if (fstat(f, &st) < 0) { close(f); return false; }
	char h[700];
	int hl = snprintf(h, sizeof h, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\nX-Content-Type-Options: nosniff\r\n%s\r\n", type, (long long)st.st_size, extra ? extra : "");
	bool ok = send_all(c->fd, h, (size_t)hl);
	off_t off = 0;
	while (ok && off < st.st_size) {
		ssize_t k = sendfile(c->fd, f, &off, (size_t)(st.st_size - off) > (1 << 20) ? (1 << 20) : (size_t)(st.st_size - off));
		if (k < 0 && errno == EINTR) continue;
		if (k <= 0) ok = false;
	}
	close(f);
	return ok;
}

static const char *type_of(const char *name) {
	const char *e = strrchr(name, '.');
	return e && !strcasecmp(e, ".png") ? "image/png" : "image/jpeg";
}

// Where a photo is: in an album (album, name), or deleted (id); its path from the root, for its thumbnail's key, in rel
static int photo_open(struct req *r, char *rel, size_t reln, char *name, size_t namen, bool *gone) {
	char album[256], id[64];
	*gone = false;
	int root = root_open();
	if (root < 0) return -1;
	int f = -1;
	if (qget(r->query, "deleted", id, sizeof id)) {
		struct trashed *t;
		int n = trash_list(&t);
		for (int i = 0; i < n; i++)
			if (!strcmp(t[i].id, id)) {
				snprintf(rel, reln, ".deleted/%s/%s", t[i].id, t[i].name);
				snprintf(name, namen, "%s", t[i].name);
				f = openat(root, rel, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
			}
		free(t);
	} else {
		qget(r->query, "album", album, sizeof album);
		qget(r->query, "name", name, namen);
		if ((!album[0] || safe_name(album, 255)) && safe_name(name, 255) && is_photo_name(name)) {
			snprintf(rel, reln, "%s%s%s", album, album[0] ? "/" : "", name);
			f = openat(root, rel, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
		}
	}
	close(root);
	struct stat st;
	if (f >= 0 && (fstat(f, &st) || !S_ISREG(st.st_mode))) { close(f); f = -1; }
	if (f < 0) *gone = true;
	return f;
}

static void api_photo(struct conn *c, struct req *r) {
	char rel[600], name[256];
	bool gone;
	int f = photo_open(r, rel, sizeof rel, name, sizeof name, &gone);
	if (f < 0) { json(c, 404, "{\"error\":\"gone\"}"); return; }
	send_file(c, f, type_of(name), "Cache-Control: private, max-age=3600\r\n");
}

static void api_thumb(struct conn *c, struct req *r) {
	char rel[600], name[256];
	bool gone;
	int f = photo_open(r, rel, sizeof rel, name, sizeof name, &gone);
	if (f < 0) { json(c, 404, "{\"error\":\"gone\"}"); return; }
	struct stat st;
	fstat(f, &st);
	close(f);
	char tf[400];
	thumb_path(photo_key(rel, st.st_size, st.st_mtime), "-w", tf, sizeof tf);
	int t = open(tf, O_RDONLY | O_CLOEXEC);
	if (t < 0) { // made now, one at a time, at the page's size
		pthread_mutex_lock(&thumbing);
		t = open(tf, O_RDONLY | O_CLOEXEC);
		if (t < 0) {
			char path[1200], tmp[420];
			struct img im;
			snprintf(path, sizeof path, "%s/%s", lib.root, rel);
			if (img_load_square(path, WEB_THUMB, &im)) {
				snprintf(tmp, sizeof tmp, "%s.web", tf);
				if (jpeg_save(tmp, &im, 82)) rename(tmp, tf);
				img_free(&im);
				t = open(tf, O_RDONLY | O_CLOEXEC);
			}
		}
		pthread_mutex_unlock(&thumbing);
	}
	if (t < 0) { json(c, 415, "{\"error\":\"kind\"}"); return; }
	send_file(c, t, "image/jpeg", "Cache-Control: private, max-age=86400\r\n");
}

// A photo sent from the page: what it is from its first bytes (an iPhone's converted photo may still be called .heic)
// "2015:08:01 12:00:00", as EXIF has it, to the time it says (0 if it isn't one)
static time_t taken_time(const char *s) {
	struct tm tm = { 0 };
	if (sscanf(s, "%4d:%2d:%2d %2d:%2d:%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) return 0;
	if (tm.tm_year < 1900 || tm.tm_year > 2200 || tm.tm_mon < 1 || tm.tm_mon > 12 || tm.tm_mday < 1 || tm.tm_mday > 31) return 0;
	tm.tm_year -= 1900;
	tm.tm_mon -= 1;
	return timegm(&tm);
}

// There already: a photo called name (or its .jpg), or "name (2)" and on as rename_free gives them, of this size or made smaller from one
static bool there_already(int dir, const char *name, long long size) {
	char alt[300];
	const char *dot = strrchr(name, '.');
	snprintf(alt, sizeof alt, "%.*s.jpg", dot ? (int)(dot - name) : (int)strlen(name), name);
	for (int a = 0; a < 2; a++) {
		const char *want = a ? alt : name;
		if (a && !strcmp(alt, name)) break;
		const char *wd = strrchr(want, '.');
		int stem = wd ? (int)(wd - want) : (int)strlen(want);
		for (int k = 1; k < 10000; k++) { // (up to the first name that's free, as rename_free stops there)
			char n[320];
			if (k == 1) snprintf(n, sizeof n, "%s", want);
			else snprintf(n, sizeof n, "%.*s (%d)%s", stem, want, k, wd ? wd : "");
			struct stat st;
			struct meta m;
			if (fstatat(dir, n, &st, AT_SYMLINK_NOFOLLOW) != 0) break;
			if (!S_ISREG(st.st_mode)) continue;
			if (st.st_size == size || (img_meta_at(dir, n, &m) && m.src_size == size)) return true;
		}
	}
	return false;
}

// A photo sent: kept no bigger than the screen. The page makes it so before it's sent, as a JPEG
// with no EXIF, saying when it was taken (X-Taken) and how big it was (X-Source-Size), which go in
// an EXIF of ours; one that's still too big (a browser that couldn't) is made smaller here.
static void api_upload(struct conn *c, struct req *r) {
	char album[256], want[256];
	qget(r->query, "album", album, sizeof album);
	qget(r->query, "name", want, sizeof want);
	char *base = strrchr(want, '/') ? strrchr(want, '/') + 1 : want;
	while (*base == '.') base++;
	if ((album[0] && !safe_name(album, 255)) || !safe_name(base, 180)) { r->close = true; json(c, 400, "{\"error\":\"name\"}"); return; }
	if (r->length <= 0 || r->length > MAX_UPLOAD) { r->close = true; json(c, 413, "{\"error\":\"size\"}"); return; }
	uint8_t head[8];
	size_t hn = 0;
	while (hn < sizeof head && (long long)hn < r->length) {
		ssize_t k = body_read(c, head + hn, sizeof head - hn);
		if (k <= 0) { r->close = true; return; }
		hn += (size_t)k;
	}
	bool jpg = hn >= 3 && head[0] == 0xff && head[1] == 0xd8 && head[2] == 0xff;
	bool png = hn >= 8 && !memcmp(head, "\x89PNG\r\n\x1a\n", 8);
	if (!jpg && !png) { r->close = true; json(c, 415, "{\"error\":\"kind\"}"); return; }
	long long source = atoll(r->source);
	if (source <= 0) source = r->length;
	time_t taken = taken_time(r->taken);
	// its name, with the ending of what it is
	char name[200], stem[190];
	char *dot = strrchr(base, '.');
	bool keep = dot && dot != base && (png ? !strcasecmp(dot, ".png") : !strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg"));
	snprintf(stem, sizeof stem, "%.*s", dot && dot != base ? (int)(dot - base) : 180, base);
	snprintf(name, sizeof name, "%s%s", stem, keep ? dot : png ? ".png" : ".jpg");
	trash_room_for(r->length + 320 * 1024); // (the photo as sent, then as it's kept, before the first goes, and its album)
	int root = root_open();
	if (root < 0) { r->close = true; json(c, 500, "{}"); return; }
	if (album[0]) mkdirat(root, album, 0775);
	int dir = album_open_dir(root, album);
	close(root);
	if (dir < 0) { r->close = true; json(c, 500, "{\"error\":\"album\"}"); return; }
	if (there_already(dir, name, source)) { // not sent again
		close(dir);
		r->close = true; // (the rest of its body isn't read)
		json(c, 200, "{\"skipped\":true}");
		return;
	}
	// the body, to a .part of its own
	char part[64], part2[64];
	static atomic_uint seq;
	unsigned q = atomic_fetch_add(&seq, 1);
	snprintf(part, sizeof part, ".upload-%u.part%s", q, png ? ".png" : ".jpg"); // (hidden from the library; the decoder knows a PNG by its ending)
	snprintf(part2, sizeof part2, ".upload-%u-2.part.jpg", q);
	unlinkat(dir, part, 0);
	unlinkat(dir, part2, 0);
	int f = openat(dir, part, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0664);
	if (f < 0) { int e = errno; close(dir); r->close = true; json(c, e == ENOSPC || e == EDQUOT ? 507 : 500, e == ENOSPC || e == EDQUOT ? "{\"error\":\"full\"}" : "{}"); return; }
	char *buf = malloc(1 << 16);
	long long left = r->length - (long long)hn;
	int err = 0;
	if (!buf || write(f, head, hn) != (ssize_t)hn) err = errno ? errno : EIO;
	while (!err && left > 0) {
		ssize_t k = body_read(c, buf, left > (1 << 16) ? (1 << 16) : (size_t)left);
		if (k <= 0) { err = EPIPE; break; }
		for (ssize_t o = 0; o < k && !err;) {
			ssize_t w = write(f, buf + o, (size_t)(k - o));
			if (w < 0 && errno == EINTR) continue;
			if (w <= 0) err = w < 0 ? errno : EIO;
			else o += w;
		}
		left -= k;
	}
	free(buf);
	// then kept as it is, given our EXIF, or made smaller here
	const char *kept = part;
	bool made_jpeg = false;
	if (!err) {
		char path[128];
		snprintf(path, sizeof path, "/proc/self/fd/%d/%s", dir, part); // (for the decoder, which opens by name: by the folder we have open, whatever it's called now)
		int pw, ph;
		bool readable = img_size(path, &pw, &ph), big = readable && (pw > KEEP_W || ph > KEEP_H);
		if (!readable) err = EINVAL; // (not a picture we can read: not kept)
		else if (big || (jpg && (taken || r->source[0]))) {
			int g = openat(dir, part2, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0664);
			if (g < 0) err = errno;
			else {
				if (big) {
					struct meta m;
					if (!taken && img_meta(path, &m) && m.from_exif) taken = m.date;
					if (!img_shrink_to(path, g, taken, source)) err = errno ? errno : EINVAL; // (one big decode at a time: image.c sees to it)
					made_jpeg = true;
				} else if (!jpeg_with_exif(f, g, taken, source)) err = errno ? errno : EIO;
				if (close(g) != 0 && !err) err = errno;
				if (!err) { unlinkat(dir, part, 0); kept = part2; }
				else unlinkat(dir, part2, 0);
			}
		}
	}
	close(f);
	if (!err) {
		f = openat(dir, kept, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
		if (f < 0) err = errno;
		else {
			fchmod(f, 0664);
			long long ms = atoll(r->modified);
			if (ms > 0) {
				struct timespec ts[2] = { { ms / 1000, (ms % 1000) * 1000000 }, { ms / 1000, (ms % 1000) * 1000000 } };
				futimens(f, ts);
			}
			if (fsync(f) != 0) err = errno;
			if (close(f) != 0 && !err) err = errno;
		}
	}
	char final[300];
	if (made_jpeg && png) snprintf(name, sizeof name, "%s.jpg", stem);
	if (!err && !rename_free(dir, kept, dir, name, final, sizeof final)) err = errno ? errno : EEXIST; // (never over a photo that's taken the name meanwhile)
	if (err) {
		unlinkat(dir, part, 0);
		unlinkat(dir, part2, 0);
		r->close = true;
		if (err == ENOSPC || err == EDQUOT) json(c, 507, "{\"error\":\"full\"}");
		else if (err == EINVAL) json(c, 415, "{\"error\":\"kind\"}"); // (not a picture we can read after all)
		else if (err != EPIPE) json(c, 500, "{\"error\":\"write\"}");
	} else {
		struct sb b = { 0 };
		sb_add(&b, "{\"name\":");
		sb_str(&b, final);
		sb_add(&b, "}");
		json(c, 200, b.p);
		free(b.p);
	}
	close(dir);
}

// An album's photos deleted (forever: for good, the owner having been asked, as there was no room to keep them); 507 if some couldn't be kept for lack of room
static void api_delete_album(struct conn *c, const char *album, bool forever) {
	int n = 0, done = forever ? delete_album_for_good(album) : trash_album(album, &n);
	bool full = !forever && (errno == ENOSPC || errno == EDQUOT);
	char s[64];
	snprintf(s, sizeof s, full ? "{\"deleted\":%d,\"error\":\"full\"}" : "{\"deleted\":%d}", done);
	json(c, full ? 507 : forever || done == n ? 200 : 500, s);
}

static void api_deleted(struct conn *c) {
	struct trashed *t;
	int n = trash_list(&t);
	struct sb b = { 0 };
	sb_add(&b, "{\"items\":[");
	for (int i = 0; i < n; i++) {
		sb_add(&b, "%s{\"id\":", i ? "," : "");
		sb_str(&b, t[i].id);
		sb_add(&b, ",\"album\":");
		sb_str(&b, t[i].album);
		sb_add(&b, ",\"name\":");
		sb_str(&b, t[i].name);
		sb_add(&b, ",\"when\":%lld}", (long long)t[i].when);
	}
	sb_add(&b, "]}");
	json(c, 200, b.p);
	free(b.p);
	free(t);
}

// What's changed: a count that goes up with each change, and the last few renames ({n, from, to}, n counting them)
static void api_changes(struct conn *c) {
	struct sb b = { 0 };
	sb_add(&b, "{\"v\":%u,\"renames\":[", atomic_load(&changes));
	pthread_mutex_lock(&mx);
	bool first = true;
	for (unsigned n = ren_n > REN_MAX ? ren_n - REN_MAX + 1 : 1; n <= ren_n; n++, first = false) {
		sb_add(&b, "%s{\"n\":%u,\"from\":", first ? "" : ",", n);
		sb_str(&b, ren[n % REN_MAX].from);
		sb_add(&b, ",\"to\":");
		sb_str(&b, ren[n % REN_MAX].to);
		sb_add(&b, "}");
	}
	pthread_mutex_unlock(&mx);
	sb_add(&b, "],");
	room_json(&b); // (so the page's bar follows the room left as it changes)
	sb_add(&b, "}");
	json(c, 200, b.p ? b.p : "{}");
	free(b.p);
}

// Our cookie's value in a Cookie header, pt= as a whole name (not the end of another's, such as xpt=)
static const char *cookie_pt(const char *h) {
	for (const char *p = h; (p = strstr(p, "pt=")); p++)
		if (p == h || p[-1] == ' ' || p[-1] == ';') return p + 3;
	return NULL;
}

static bool authed(struct req *r, bool use) { // use: it counts as using the page (asking what's changed doesn't, so a page left open still lets go after half an hour)
	const char *p = cookie_pt(r->cookie);
	if (!p) return false;
	char tok[33];
	snprintf(tok, sizeof tok, "%.32s", p);
	if (strlen(tok) != 32) return false;
	bool ok = false;
	pthread_mutex_lock(&mx);
	sessions_locked();
	for (int i = 0; i < SESS_MAX && !ok; i++)
		if (sess[i].tok[0] && !memcmp(sess[i].tok, tok, 32)) { if (use) sess[i].last = now_ms(); ok = true; }
	pthread_mutex_unlock(&mx);
	return ok;
}

static void api_login(struct conn *c, struct req *r) {
	char body[128], got[16];
	if (!body_small(c, r, body, sizeof body)) { r->close = true; json(c, 400, "{}"); return; }
	qget(body, "pin", got, sizeof got);
	pthread_mutex_lock(&mx);
	uint64_t now = now_ms();
	const char *err = NULL;
	char tok[33] = "";
	if (now < paused_till) err = "paused";
	else if (!pin_open) err = "closed";
	else {
		int diff = strlen(got) != 6;
		for (int i = 0; i < 6; i++) diff |= got[i] ^ pin[i];
		if (diff) {
			err = "wrong";
			if (++fails >= TRIES) { fails = 0; paused_till = now + PAUSE_MS; }
		} else {
			uint8_t b[16];
			random_bytes(b, sizeof b);
			for (int i = 0; i < 16; i++) snprintf(tok + i * 2, 3, "%02x", b[i]);
			int slot = 0; // (a free one, or the one unused longest)
			for (int i = 0; i < SESS_MAX; i++) {
				if (!sess[i].tok[0]) { slot = i; break; }
				if (sess[i].last < sess[slot].last) slot = i;
			}
			memcpy(sess[slot].tok, tok, 33);
			sess[slot].last = now;
			fails = 0;
		}
	}
	pthread_mutex_unlock(&mx);
	if (err) {
		char s[64];
		snprintf(s, sizeof s, "{\"error\":\"%s\"}", err);
		json(c, err[0] == 'p' ? 429 : 403, s);
		return;
	}
	char cookie[128];
	snprintf(cookie, sizeof cookie, "Set-Cookie: pt=%s; Path=/; HttpOnly; SameSite=Strict\r\n", tok);
	respond(c, 200, "application/json", "{}", 2, cookie);
	wake_main();
}

static void api_logout(struct conn *c, struct req *r) {
	const char *p = cookie_pt(r->cookie);
	pthread_mutex_lock(&mx);
	for (int i = 0; p && i < SESS_MAX; i++)
		if (sess[i].tok[0] && !strncmp(sess[i].tok, p, 32)) sess[i].tok[0] = 0;
	pthread_mutex_unlock(&mx);
	respond(c, 200, "application/json", "{}", 2, "Set-Cookie: pt=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict\r\n");
	wake_main();
}

static void handle(struct conn *c, struct req *r) {
	bool get = !strcmp(r->method, "GET"), post = !strcmp(r->method, "POST");
	if (get && !strcmp(r->path, "/")) {
		respond(c, 200, "text/html; charset=utf-8", page_html, sizeof page_html - 1,
			"Content-Security-Policy: default-src 'self'; img-src 'self' blob:; style-src 'unsafe-inline'; script-src 'unsafe-inline'; frame-ancestors 'none'\r\n");
		return;
	}
	if (strncmp(r->path, "/api/", 5)) { r->close = r->length > 0; json(c, 404, "{}"); return; }
	if (post && !r->ours) { r->close = true; json(c, 403, "{}"); return; } // (only our page sends the header)
	if (post && !strcmp(r->path, "/api/login")) { api_login(c, r); return; }
	bool asking = get && !strcmp(r->path, "/api/changes");
	if (!authed(r, !asking)) { r->close = r->length > 0; json(c, 401, "{}"); return; }
	if (r->expect && r->length > 0 && !send_all(c->fd, "HTTP/1.1 100 Continue\r\n\r\n", 25)) { r->close = true; return; }
	char a[256], b[256];
	if (asking) api_changes(c);
	else if (get && !strcmp(r->path, "/api/state")) api_state(c);
	else if (get && !strcmp(r->path, "/api/photos")) { qget(r->query, "album", a, sizeof a); api_photos(c, a); }
	else if (get && !strcmp(r->path, "/api/thumb")) api_thumb(c, r);
	else if (get && !strcmp(r->path, "/api/photo")) api_photo(c, r);
	else if (get && !strcmp(r->path, "/api/deleted")) api_deleted(c);
	else if (post && !strcmp(r->path, "/api/upload")) api_upload(c, r);
	else if (post && !strcmp(r->path, "/api/logout")) api_logout(c, r);
	else if (post && r->length > 0) { r->close = true; json(c, 400, "{}"); } // (the rest take no body)
	else if (post && !strcmp(r->path, "/api/album")) {
		qget(r->query, "name", a, sizeof a);
		int root = root_open();
		bool ok = safe_name(a, 100) && root >= 0 && (mkdirat(root, a, 0775) == 0 || errno == EEXIST);
		if (root >= 0) close(root);
		json(c, ok ? 200 : 400, ok ? "{}" : "{\"error\":\"name\"}");
	} else if (post && !strcmp(r->path, "/api/delete")) {
		char forever[4];
		qget(r->query, "album", a, sizeof a);
		qget(r->query, "name", b, sizeof b);
		qget(r->query, "forever", forever, sizeof forever);
		if (forever[0] == '1' ? delete_for_good(a, b) : trash_photo(a, b)) json(c, 200, "{}");
		else if (errno == ENOSPC || errno == EDQUOT) json(c, 507, "{\"error\":\"full\"}"); // (no room to keep it: the page asks to delete it for good)
		else json(c, 404, "{}");
	} else if (post && !strcmp(r->path, "/api/delete-album")) {
		char forever[4];
		qget(r->query, "album", a, sizeof a);
		qget(r->query, "forever", forever, sizeof forever);
		if (!a[0]) json(c, 400, "{}");
		else api_delete_album(c, a, forever[0] == '1');
	} else if (post && !strcmp(r->path, "/api/rename")) {
		qget(r->query, "album", a, sizeof a);
		qget(r->query, "to", b, sizeof b);
		if (album_rename(a, b)) {
			web_renamed(a, b, true);
			wake_main(); // (the screen moves its thumbnails, and follows it)
			json(c, 200, "{}");
		} else json(c, errno == EEXIST ? 409 : errno == ENOENT ? 404 : 400, errno == EEXIST ? "{\"error\":\"taken\"}" : "{\"error\":\"name\"}");
	} else if (post && !strcmp(r->path, "/api/restore")) {
		qget(r->query, "id", a, sizeof a);
		json(c, trash_restore(a, b, sizeof b) ? 200 : 404, "{}");
	} else if (post && !strcmp(r->path, "/api/forget")) {
		qget(r->query, "id", a, sizeof a);
		trash_forget(a[0] ? a : NULL);
		json(c, 200, "{}");
	} else json(c, 404, "{}");
	if (post) web_changed(); // (counted once it's done, for other pages to notice)
}

static void *conn_main(void *arg) {
	struct conn *c = malloc(sizeof *c);
	int fd = (int)(intptr_t)arg;
	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10); // (the screen first)
	if (c) {
		c->fd = fd;
		c->have = 0;
		struct timeval tv = { 30, 0 };
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
		struct req r;
		while (read_req(c, &r)) {
			if (debug) fprintf(stderr, "photos: web %s %s\n", r.method, r.path);
			handle(c, &r);
			if (r.close) { // what's still coming read and dropped, for a while, so the answer isn't lost as it closes
				shutdown(fd, SHUT_WR);
				struct timeval one = { 1, 0 };
				setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &one, sizeof one);
				uint64_t till = now_ms() + 5000;
				while (now_ms() < till && recv(fd, c->buf, sizeof c->buf, 0) > 0) {}
				break;
			}
		}
		free(c);
	}
	close(fd);
	atomic_fetch_sub(&conns, 1);
	return NULL;
}

static void *acceptor(void *arg) {
	for (;;) {
		int fd = accept4(lsock, NULL, NULL, SOCK_CLOEXEC);
		if (fd < 0) {
			if (errno == EINTR || errno == ECONNABORTED) continue;
			if (errno == EINVAL || errno == EBADF) break; // (stopped)
			usleep(100000);
			continue;
		}
		if (atomic_load(&conns) >= MAX_CONN) { close(fd); continue; }
		atomic_fetch_add(&conns, 1);
		pthread_t t;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		pthread_attr_setstacksize(&at, 256 * 1024);
		if (pthread_create(&t, &at, conn_main, (void *)(intptr_t)fd)) { close(fd); atomic_fetch_sub(&conns, 1); }
		pthread_attr_destroy(&at);
	}
	return NULL;
}

// Listening, from now (false if the port couldn't be had)
bool web_start(int wake_fd) {
	wake = wake_fd;
	if (lsock >= 0) return true;
	int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (s < 0) return false;
	int one = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(WEB_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
	if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 16) < 0) { close(s); return false; }
	lsock = s;
	if (pthread_create(&acc, NULL, acceptor, NULL)) { close(s); lsock = -1; return false; }
	if (debug) fprintf(stderr, "photos: web listening on %d\n", WEB_PORT);
	return true;
}
bool web_listening(void) { return lsock >= 0; }

// Now and then: no longer listening once nobody's connected and the screen's gone
void web_tick(void) {
	if (lsock < 0) return;
	pthread_mutex_lock(&mx);
	bool idle = !pin_open && !sessions_locked();
	pthread_mutex_unlock(&mx);
	if (!idle) return;
	shutdown(lsock, SHUT_RDWR);
	pthread_join(acc, NULL);
	close(lsock);
	lsock = -1;
	if (debug) fprintf(stderr, "photos: web stopped\n");
}
