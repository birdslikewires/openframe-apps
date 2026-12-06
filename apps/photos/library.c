// SPDX-License-Identifier: GPL-3.0-or-later
// Photos: the owner's photos, in a folder of their own in the OpenFrame's storage
// (/media/internal/photos; what was in /media/internal before it, the old OpenPeak system's
// photos among them, moved in the first time, by trash.c's library_adopt). An album is a folder
// there, one level down; photos in the folder itself are in no album, and every photo is in All
// photos. Each is kept no bigger than the screen (usb.c and web.c see to it as they come in). Nothing here is stored anywhere but the folders: what's known about
// each photo (its date) and its thumbnail are kept in the app's own folder only to save time,
// by a key of its path, size and time, so a change by any other way (copied in over the network,
// say) is just seen, as the folders are watched.
//
// One worker thread decodes: full-screen pictures first, then the thumbnails on screen, then
// dates not yet known, then (unless it's the screensaver) every other thumbnail, to disk only,
// so scrolling later finds them made.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "photos.h"

struct library lib;
static char thumbdir[300], indexpath[300];
bool lib_background = true; // (off as the screensaver)

/* ---- what's known: dates, by key ---- */

struct known { uint64_t key; time_t date; bool exif; struct known *next; };
#define KH 4096
static struct known *ktab[KH];
static bool index_dirty;

static struct known *known_get(uint64_t key) {
	for (struct known *k = ktab[key % KH]; k; k = k->next)
		if (k->key == key) return k;
	return NULL;
}
static void known_set(uint64_t key, time_t date, bool exif) {
	struct known *k = known_get(key);
	if (!k) {
		k = calloc(1, sizeof *k);
		if (!k) return;
		k->key = key;
		k->next = ktab[key % KH];
		ktab[key % KH] = k;
	}
	k->date = date;
	k->exif = exif;
	index_dirty = true;
}

static uint64_t fnv(const char *s, off_t size, time_t mtime) {
	uint64_t h = 1469598103934665603ULL;
	for (; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ULL;
	uint64_t v[2] = { (uint64_t)size, (uint64_t)mtime };
	for (int i = 0; i < 16; i++) h = (h ^ ((uint8_t *)v)[i]) * 1099511628211ULL;
	return h;
}

uint64_t photo_key(const char *rel, off_t size, time_t mtime) { return fnv(rel, size, mtime); }

void lib_init(const char *root, const char *home) {
	snprintf(lib.root, sizeof lib.root, "%s", root);
	snprintf(thumbdir, sizeof thumbdir, "%s/thumbs", home);
	snprintf(indexpath, sizeof indexpath, "%s/index.txt", home);
	mkdir(thumbdir, 0700);
	FILE *f = fopen(indexpath, "re");
	if (!f) return;
	unsigned long long key;
	long long date;
	int exif;
	while (fscanf(f, "%llx %lld %d\n", &key, &date, &exif) == 3) known_set(key, (time_t)date, exif);
	fclose(f);
	index_dirty = false;
}

// What's known of the photos there now (the rest dropped), atomically
void lib_save_index(void) {
	if (!index_dirty) return;
	char tmp[320];
	snprintf(tmp, sizeof tmp, "%s.new", indexpath);
	FILE *f = fopen(tmp, "we");
	if (!f) return;
	for (int i = 0; i < lib.n; i++) {
		struct known *k = known_get(lib.photos[i].key);
		if (k) fprintf(f, "%016llx %lld %d\n", (unsigned long long)k->key, (long long)k->date, k->exif);
	}
	if (fclose(f) == 0 && rename(tmp, indexpath) == 0) index_dirty = false;
}

/* ---- scanning ---- */

static int cmp_name(const void *a, const void *b) {
	return strcasecmp(((const struct album *)a)->name, ((const struct album *)b)->name);
}
static int cmp_date(const void *a, const void *b) {
	const struct photo *p = &lib.photos[*(const int *)a], *q = &lib.photos[*(const int *)b];
	if (p->date != q->date) return p->date < q->date ? -1 : 1;
	return strcmp(p->rel, q->rel);
}

static bool add_photo(struct photo **v, int *n, int *cap, const char *rel, int album, const struct stat *st) {
	if (*n == *cap) {
		int c = *cap ? *cap * 2 : 256;
		struct photo *nv = realloc(*v, (size_t)c * sizeof *nv);
		if (!nv) return false;
		*v = nv;
		*cap = c;
	}
	struct photo *p = &(*v)[(*n)++];
	memset(p, 0, sizeof *p);
	p->rel = strdup(rel);
	p->album = album;
	p->size = st->st_size;
	p->mtime = st->st_mtime;
	p->key = fnv(rel, st->st_size, st->st_mtime);
	struct known *k = known_get(p->key);
	p->date = k ? k->date : st->st_mtime;
	p->dated = k != NULL;
	return p->rel != NULL;
}

// The photos straight in folder dir (rel: its name under the root, "" for the root itself)
static int scan_dir(const char *rel, int album, struct photo **v, int *n, int *cap) {
	char path[1024];
	snprintf(path, sizeof path, "%s%s%s", lib.root, rel[0] ? "/" : "", rel);
	DIR *d = opendir(path);
	if (!d) return 0;
	int found = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (!is_photo_name(de->d_name)) continue;
		struct stat st;
		if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode) || st.st_size == 0) continue;
		char r[1024];
		snprintf(r, sizeof r, "%s%s%s", rel, rel[0] ? "/" : "", de->d_name);
		if (add_photo(v, n, cap, r, album, &st)) found++;
	}
	closedir(d);
	return found;
}

static void lib_free(void) {
	for (int i = 0; i < lib.n; i++) free(lib.photos[i].rel);
	for (int i = 0; i < lib.n_albums; i++) free(lib.albums[i].name);
	free(lib.photos);
	free(lib.albums);
	free(lib.by_date);
	lib.photos = NULL;
	lib.albums = NULL;
	lib.by_date = NULL;
	lib.n = lib.n_albums = 0;
}

static void lib_sort(void) {
	free(lib.by_date);
	lib.by_date = malloc((size_t)(lib.n ? lib.n : 1) * sizeof *lib.by_date);
	if (!lib.by_date) return;
	for (int i = 0; i < lib.n; i++) lib.by_date[i] = i;
	qsort(lib.by_date, (size_t)lib.n, sizeof *lib.by_date, cmp_date);
	for (int a = 0; a < lib.n_albums; a++) lib.albums[a].cover = -1;
	for (int j = 0; j < lib.n; j++) { // (the newest of each, last in date order)
		int i = lib.by_date[j];
		if (lib.photos[i].album >= 0) lib.albums[lib.photos[i].album].cover = i;
	}
}

static void dates_queue(void);

void lib_scan(void) {
	lib_free();
	struct photo *v = NULL;
	int n = 0, cap = 0;
	struct album *al = NULL;
	int na = 0;
	scan_dir("", -1, &v, &n, &cap);
	// the albums: folders one level down, not hidden (lost+found isn't one either)
	DIR *d = opendir(lib.root);
	if (d) {
		struct dirent *de;
		char **names = NULL;
		int nn = 0;
		while ((de = readdir(d))) {
			if (de->d_name[0] == '.' || !strcmp(de->d_name, "lost+found")) continue;
			struct stat st;
			if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(st.st_mode)) continue;
			char **nv = realloc(names, (size_t)(nn + 1) * sizeof *nv);
			if (!nv) break;
			names = nv;
			names[nn++] = strdup(de->d_name);
		}
		closedir(d);
		// in name order, so their indexes are
		struct album *tmp = calloc((size_t)(nn ? nn : 1), sizeof *tmp);
		for (int i = 0; tmp && i < nn; i++) tmp[i].name = names[i];
		if (tmp) qsort(tmp, (size_t)nn, sizeof *tmp, cmp_name);
		al = calloc((size_t)(nn ? nn : 1), sizeof *al);
		for (int i = 0; tmp && al && i < nn; i++) {
			if (!tmp[i].name) continue;
			int c = scan_dir(tmp[i].name, na, &v, &n, &cap);
			if (c) { al[na].name = tmp[i].name; al[na].count = c; na++; }
			else free(tmp[i].name);
		}
		if (!tmp || !al) for (int i = 0; i < nn; i++) free(names[i]);
		free(tmp);
		free(names);
	}
	lib.photos = v;
	lib.n = n;
	lib.albums = al;
	lib.n_albums = na;
	lib.gen++;
	lib_sort();
	dates_queue();
}

int lib_album_photos(int album, int **out) {
	int *v = malloc((size_t)(lib.n ? lib.n : 1) * sizeof *v), n = 0;
	if (!v) { *out = NULL; return 0; }
	for (int j = 0; j < lib.n; j++) {
		int i = lib.by_date ? lib.by_date[j] : j;
		if (album < 0 || lib.photos[i].album == album) v[n++] = i;
	}
	*out = v;
	return n;
}

void lib_album_renamed(int album, const char *to) {
	static const char *const suffixes[] = { "", "-w" }; // (the screen's, and the page's)
	for (int i = 0; i < lib.n; i++) {
		struct photo *p = &lib.photos[i];
		const char *base = strchr(p->rel, '/');
		if (p->album != album || !base) continue;
		char rel[600], from[400], into[400];
		snprintf(rel, sizeof rel, "%s%s", to, base);
		uint64_t k = fnv(rel, p->size, p->mtime);
		struct known *o = known_get(p->key);
		if (o) known_set(k, o->date, o->exif);
		for (int s = 0; s < 2; s++) {
			thumb_path(p->key, suffixes[s], from, sizeof from);
			thumb_path(k, suffixes[s], into, sizeof into);
			rename(from, into);
		}
	}
}

const char *lib_path(int i, char *buf, size_t n) {
	snprintf(buf, n, "%s/%s", lib.root, lib.photos[i].rel);
	return buf;
}

/* ---- watching the folders ---- */

static int ino = -1;

void lib_watch_start(void) {
	if (ino >= 0) close(ino); // (afresh: albums come and go)
	ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (ino < 0) return;
	uint32_t m = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF;
	inotify_add_watch(ino, lib.root, m);
	char path[1024];
	DIR *d = opendir(lib.root);
	if (!d) return;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.' || de->d_type != DT_DIR) continue;
		snprintf(path, sizeof path, "%s/%s", lib.root, de->d_name);
		inotify_add_watch(ino, path, m);
	}
	closedir(d);
}
int lib_watch_fd(void) { return ino; }
bool lib_watch_changed(void) {
	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	bool any = false;
	ssize_t r;
	while (ino >= 0 && (r = read(ino, buf, sizeof buf)) > 0) {
		for (char *p = buf; p < buf + r;) {
			struct inotify_event *e = (struct inotify_event *)p;
			// (a part-copied file of our own, or a hidden one, isn't a change worth a scan)
			if (!e->len || e->name[0] != '.') any = true;
			p += sizeof *e + e->len;
		}
	}
	return any;
}

/* ---- the worker ---- */

enum { J_FULL, J_THUMB, J_DATE, J_BACK };
struct jobq { int kind; uint64_t key; char *path; struct jobq *next; };
struct result { int kind; uint64_t key; struct img img; bool ok; time_t date; bool exif; struct result *next; };

static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qcond = PTHREAD_COND_INITIALIZER;
static struct jobq *q_full, *q_thumb, *q_date, *q_back;
static struct result *results;
static int wake;

static void q_push(struct jobq **q, int kind, uint64_t key, const char *path, bool front) {
	struct jobq *j = calloc(1, sizeof *j);
	if (!j) return;
	j->kind = kind;
	j->key = key;
	j->path = strdup(path);
	if (!j->path) { free(j); return; }
	if (front || !*q) { j->next = *q; *q = j; }
	else { struct jobq *t = *q; while (t->next) t = t->next; t->next = j; }
}
static void q_drop(struct jobq **q) {
	while (*q) { struct jobq *j = *q; *q = j->next; free(j->path); free(j); }
}

static void post(struct result *r) {
	pthread_mutex_lock(&qlock);
	r->next = results;
	results = r;
	pthread_mutex_unlock(&qlock);
	uint64_t one = 1;
	if (write(wake, &one, sizeof one) < 0) { /* (it's woken already) */ }
}

static void thumb_file(uint64_t key, char *buf, size_t n) { snprintf(buf, n, "%s/%016llx.jpg", thumbdir, (unsigned long long)key); }
// (the page's are bigger, with a suffix: "-w")
void thumb_path(uint64_t key, const char *suffix, char *buf, size_t n) { snprintf(buf, n, "%s/%016llx%s.jpg", thumbdir, (unsigned long long)key, suffix); }

static void *worker(void *arg) {
	for (;;) {
		pthread_mutex_lock(&qlock);
		struct jobq **q;
		while (!*(q = q_full ? &q_full : q_thumb ? &q_thumb : q_date ? &q_date : (lib_background && q_back) ? &q_back : &q_full))
			pthread_cond_wait(&qcond, &qlock);
		struct jobq *j = *q;
		*q = j->next;
		pthread_mutex_unlock(&qlock);
		struct result *r = calloc(1, sizeof *r);
		char tf[400];
		uint64_t t0 = now_ms();
		if (r) {
			r->kind = j->kind;
			r->key = j->key;
			switch (j->kind) {
			case J_FULL:
				r->ok = img_load_fit(j->path, W, H, &r->img);
				if (debug) fprintf(stderr, "photos: full screen decoded in %llu ms\n", (unsigned long long)(now_ms() - t0));
				break;
			case J_THUMB:
			case J_BACK:
				thumb_file(j->key, tf, sizeof tf);
				if (access(tf, F_OK) == 0) {
					if (j->kind == J_BACK) { free(r); r = NULL; break; } // made already
					r->ok = jpeg_load_plain(tf, &r->img);
					if (r->ok) break;
				}
				r->ok = img_load_square(j->path, THUMB, &r->img);
				if (r->ok) jpeg_save(tf, &r->img, 85);
				if (debug) fprintf(stderr, "photos: thumbnail made in %llu ms\n", (unsigned long long)(now_ms() - t0));
				if (j->kind == J_BACK) img_free(&r->img); // (to disk only)
				break;
			case J_DATE: {
				struct meta m;
				r->ok = img_meta(j->path, &m);
				r->date = m.date;
				r->exif = m.from_exif;
				break;
			}
			}
			if (r) post(r);
		}
		free(j->path);
		free(j);
	}
	return arg;
}

void worker_start(int wake_fd) {
	wake = wake_fd;
	pthread_t t;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	pthread_create(&t, &a, worker, NULL);
	pthread_attr_destroy(&a);
}

/* ---- thumbnails in memory: the latest few hundred, by key ---- */

#define TCAP 240
struct tent { uint64_t key; int state; struct img img; uint64_t used; }; // state: 1 asked for, 2 here, 3 couldn't be made
static struct tent tents[TCAP * 2];
static uint64_t tick;
static struct { uint64_t key; struct img img; bool ok, here; } fulls[3];

static struct tent *tent_find(uint64_t key, bool make) {
	for (int i = 0; i < TCAP * 2; i++)
		if (tents[i].state && tents[i].key == key) return &tents[i];
	if (!make) return NULL;
	struct tent *free_t = NULL, *old = NULL;
	int here = 0;
	for (int i = 0; i < TCAP * 2; i++) {
		if (!tents[i].state) { if (!free_t) free_t = &tents[i]; continue; }
		if (tents[i].state == 2) { here++; if (!old || tents[i].used < old->used) old = &tents[i]; }
	}
	if (here >= TCAP && old) { img_free(&old->img); old->state = 0; if (!free_t) free_t = old; }
	if (!free_t) return NULL;
	memset(free_t, 0, sizeof *free_t);
	free_t->key = key;
	return free_t;
}

const struct img *thumb_get(int i) {
	if (i < 0 || i >= lib.n) return NULL;
	struct photo *p = &lib.photos[i];
	struct tent *t = tent_find(p->key, true);
	if (!t) return NULL;
	t->used = ++tick;
	if (t->state == 2) return &t->img;
	if (t->state == 0) {
		char path[1024];
		t->state = 1;
		pthread_mutex_lock(&qlock);
		q_push(&q_thumb, J_THUMB, p->key, lib_path(i, path, sizeof path), false);
		pthread_cond_signal(&qcond);
		pthread_mutex_unlock(&qlock);
	}
	return NULL;
}
bool thumb_failed(int i) {
	struct tent *t = i >= 0 && i < lib.n ? tent_find(lib.photos[i].key, false) : NULL;
	return t && t->state == 3;
}

void thumb_want_clear(void) {
	pthread_mutex_lock(&qlock);
	for (struct jobq *j = q_thumb; j; j = j->next) {
		struct tent *t = tent_find(j->key, false);
		if (t && t->state == 1) t->state = 0;
	}
	q_drop(&q_thumb);
	pthread_mutex_unlock(&qlock);
}

// Asked for, unless it is already (or is here); up to three at once (the one showing, the next, one more), the oldest that's here making way
void full_want(int i) {
	if (i < 0 || i >= lib.n) return;
	uint64_t key = lib.photos[i].key;
	int s = -1;
	for (int k = 0; k < 3; k++) if (fulls[k].key == key) return;
	for (int k = 0; k < 3 && s < 0; k++) if (!fulls[k].key) s = k;
	for (int k = 0; k < 3 && s < 0; k++) if (fulls[k].here) s = k;
	if (s < 0) s = 0; // (all three still coming: the first's result is dropped when it comes)
	img_free(&fulls[s].img);
	fulls[s].key = key;
	fulls[s].here = false;
	fulls[s].ok = false;
	char path[1024];
	pthread_mutex_lock(&qlock);
	q_push(&q_full, J_FULL, key, lib_path(i, path, sizeof path), false);
	pthread_cond_signal(&qcond);
	pthread_mutex_unlock(&qlock);
}

// True once it's decoded (out->px NULL if it couldn't be): the picture's then the caller's
bool full_take(int i, struct img *out) {
	if (i < 0 || i >= lib.n) return false;
	for (int s = 0; s < 3; s++)
		if (fulls[s].key == lib.photos[i].key && fulls[s].here) {
			*out = fulls[s].img;
			memset(&fulls[s], 0, sizeof fulls[s]);
			return true;
		}
	return false;
}

/* ---- dates not yet known ---- */

static int dating; // queued

static void dates_queue(void) {
	char path[1024];
	pthread_mutex_lock(&qlock);
	q_drop(&q_date);
	dating = 0;
	for (int i = 0; i < lib.n; i++)
		if (!lib.photos[i].dated) { q_push(&q_date, J_DATE, lib.photos[i].key, lib_path(i, path, sizeof path), false); dating++; }
	// and every thumbnail, made to disk while nothing else is asked for
	q_drop(&q_back);
	for (int j = lib.n - 1; j >= 0; j--) { // (newest first: the albums' covers among them)
		int i = lib.by_date ? lib.by_date[j] : j;
		q_push(&q_back, J_BACK, lib.photos[i].key, lib_path(i, path, sizeof path), false);
	}
	pthread_cond_signal(&qcond);
	pthread_mutex_unlock(&qlock);
}

// The worker's results, taken in: true if anything shown may have changed (redraw); *resort if the dates have
int worker_collect(bool *resorted) {
	pthread_mutex_lock(&qlock);
	struct result *r = results;
	results = NULL;
	pthread_mutex_unlock(&qlock);
	int changed = 0;
	bool dated = false;
	while (r) {
		struct result *next = r->next;
		if (r->kind == J_THUMB) {
			struct tent *t = tent_find(r->key, false);
			if (t && t->state == 1) {
				t->state = r->ok ? 2 : 3;
				t->img = r->img;
				r->img.px = NULL;
				changed = 1;
			}
		} else if (r->kind == J_FULL) {
			for (int s = 0; s < 3; s++)
				if (fulls[s].key == r->key && !fulls[s].here) {
					fulls[s].here = true;
					fulls[s].ok = r->ok;
					fulls[s].img = r->img;
					r->img.px = NULL;
					changed = 1;
					break;
				}
		} else if (r->kind == J_DATE) {
			for (int i = 0; i < lib.n; i++)
				if (lib.photos[i].key == r->key) {
					lib.photos[i].dated = true;
					if (r->ok) { lib.photos[i].date = r->date; known_set(r->key, r->exif ? r->date : lib.photos[i].mtime, r->exif); }
					break;
				}
			dated = true;
			dating--;
		}
		img_free(&r->img);
		free(r);
		r = next;
	}
	*resorted = false;
	if (dated && dating <= 0) { // all of them: sorted again once, rather than shuffling as they come
		lib_sort();
		lib_save_index();
		*resorted = true;
		changed = 1;
	}
	return changed;
}

void lib_set_background(bool on) {
	pthread_mutex_lock(&qlock);
	lib_background = on;
	pthread_cond_signal(&qcond);
	pthread_mutex_unlock(&qlock);
}

// Thumbnails on disk for photos no longer there: removed now and then
void thumbs_prune(void) {
	DIR *d = opendir(thumbdir);
	if (!d) return;
	struct dirent *de;
	while ((de = readdir(d))) {
		unsigned long long k;
		if (sscanf(de->d_name, "%16llx.jpg", &k) != 1) continue;
		bool keep = false;
		for (int i = 0; i < lib.n && !keep; i++) keep = lib.photos[i].key == k;
		if (!keep) unlinkat(dirfd(d), de->d_name, 0);
	}
	closedir(d);
}
