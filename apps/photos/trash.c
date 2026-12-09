// SPDX-License-Identifier: GPL-3.0-or-later
// Photos: deleting a photo, and bringing it back. A photo deleted (on the OpenFrame, or from the
// page on a phone or computer) goes to .deleted in the owner's folder, a folder of its own each,
// with .album saying where it came from, and is removed for good 30 days on. Hidden, so the
// library, the slideshow, export and a network share leave it out. An album whose last photo is
// deleted goes too, and comes back with it.
//
// Its 30 days are counted from .when, written once the clock is known to be right (systemd's
// timesync says so): the OpenFrame has no clock battery, so until then the time can be years out,
// and a photo deleted then would be removed as soon as the clock was put right. One deleted before
// the clock's right gets its .when (and its 30 days) when it is, and nothing's removed till then.
// When there's no room for even that (the owner's folder full), deleting asks to delete for good.
// And when there's no room for a new photo (imported, or sent from a phone), what's been deleted is
// removed for good, the oldest first, as much as it takes (trash_room_for): deleted is fair game.
//
// Used from the main thread and the page's threads alike: everything here is in the file system,
// so they don't share memory, and renames keep each step whole.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "photos.h"

#define KEEP_DAYS 30
static atomic_uint seq;

// The clock's right: systemd-timesyncd has set it from the network since this start
static bool clock_right(void) { return access("/run/systemd/timesync/synchronized", F_OK) == 0; }

// name, in from, moved into dir as want or the first free "want (2)" ...; never over anything there (taken meanwhile: the next). The name it got in out.
bool rename_free(int from, const char *name, int dir, const char *want, char *out, size_t n) {
	for (int tries = 0; tries < 50; tries++) {
		if (!free_name_in(dir, want, out, n)) return false;
		if (renameat2(from, name, dir, out, RENAME_NOREPLACE) == 0) return true;
		if (errno == EINVAL) { // (a file system that can't promise it: checked just before, as near as it can be)
			if (faccessat(dir, out, F_OK, AT_SYMLINK_NOFOLLOW) == 0) continue;
			return renameat(from, name, dir, out) == 0;
		}
		if (errno != EEXIST) return false;
	}
	return false;
}

// A name we'll use: not hidden, no slash or control character, and no longer than max bytes (255 a file system's most; a new album, from the page, 100)
bool safe_name(const char *s, size_t max) {
	size_t n = strlen(s);
	if (!n || n > max || s[0] == '.') return false;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++)
		if (*p < 0x20 || *p == 0x7f || *p == '/') return false;
	return strcmp(s, "lost+found") != 0;
}

int root_open(void) { return open(lib.root, O_RDONLY | O_DIRECTORY | O_CLOEXEC); }

// An album's folder ("" the root itself), or -1
int album_open_dir(int root, const char *album) {
	if (!album[0]) return dup(root);
	if (!safe_name(album, 255)) { errno = EINVAL; return -1; }
	return openat(root, album, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

// The first of name, "name (2).ext", "name (3).ext" ... not in dir
bool free_name_in(int dir, const char *want, char *out, size_t n) {
	const char *dot = strrchr(want, '.');
	if (dot == want) dot = NULL;
	int stem = dot ? (int)(dot - want) : (int)strlen(want);
	snprintf(out, n, "%s", want);
	for (int k = 2; k < 10000; k++) {
		if (faccessat(dir, out, F_OK, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT) return true;
		snprintf(out, n, "%.*s (%d)%s", stem, want, k, dot ? dot : "");
	}
	return false;
}

static int deleted_dir(int root, bool make) {
	if (make) mkdirat(root, ".deleted", 0775);
	return openat(root, ".deleted", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

// A photo (a picture file, nothing else) to .deleted. False with errno: ENOSPC or EDQUOT if there's no room to keep it there (ask to delete it for good)
bool trash_photo(const char *album, const char *name) {
	if ((album[0] && !safe_name(album, 255)) || !safe_name(name, 255) || !is_photo_name(name)) { errno = EINVAL; return false; }
	int root = root_open();
	if (root < 0) return false;
	int src = album_open_dir(root, album), del = deleted_dir(root, true);
	bool ok = false;
	int e = 0;
	struct stat st;
	if (src < 0 || del < 0) e = errno;
	else if (fstatat(src, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) e = errno ? errno : EINVAL;
	else {
		char id[64];
		snprintf(id, sizeof id, "%lld-%d-%u", (long long)time(NULL), (int)getpid(), atomic_fetch_add(&seq, 1));
		if (mkdirat(del, id, 0775) != 0) e = errno;
		else {
			int b = openat(del, id, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
			if (b < 0) e = errno;
			else {
				int f = openat(b, ".album", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0664);
				if (f < 0) e = errno;
				else {
					errno = 0;
					ok = write(f, album, strlen(album)) == (ssize_t)strlen(album);
					if (!ok) e = errno ? errno : ENOSPC;
					if (close(f) != 0 && ok) { ok = false; e = errno; }
				}
				if (ok && clock_right()) { // (when it was deleted, if the clock can say)
					char w[24];
					int n = snprintf(w, sizeof w, "%lld", (long long)time(NULL));
					int g = openat(b, ".when", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0664);
					if (g < 0 || write(g, w, (size_t)n) != n) { ok = false; e = errno ? errno : ENOSPC; }
					if (g >= 0) close(g);
				}
				if (ok && renameat2(src, name, b, name, RENAME_NOREPLACE) != 0) { ok = false; e = errno; }
				if (!ok) { unlinkat(b, ".album", 0); unlinkat(b, ".when", 0); }
				close(b);
			}
			if (!ok) unlinkat(del, id, AT_REMOVEDIR);
		}
	}
	if (ok && album[0]) unlinkat(root, album, AT_REMOVEDIR); // (its last photo: the album goes too; otherwise this fails, as it should)
	if (src >= 0) close(src);
	if (del >= 0) close(del);
	close(root);
	if (!ok) errno = e ? e : EIO;
	return ok;
}

// A photo deleted for good, when there's no room to keep it for 30 days (the owner's asked): a picture file only, and its album with it if it was the last
bool delete_for_good(const char *album, const char *name) {
	if ((album[0] && !safe_name(album, 255)) || !safe_name(name, 255) || !is_photo_name(name)) { errno = EINVAL; return false; }
	int root = root_open();
	if (root < 0) return false;
	int src = album_open_dir(root, album);
	struct stat st;
	bool ok = src >= 0 && fstatat(src, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) && unlinkat(src, name, 0) == 0;
	int e = errno;
	if (ok && album[0]) unlinkat(root, album, AT_REMOVEDIR);
	if (src >= 0) close(src);
	close(root);
	errno = e;
	return ok;
}

// One deleted photo's folder: where it came from and its name
static bool batch_read(int del, const char *id, struct trashed *t) {
	int b = openat(del, id, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (b < 0) return false;
	bool ok = false;
	memset(t, 0, sizeof *t);
	snprintf(t->id, sizeof t->id, "%s", id);
	t->when = 0; // (not known yet: the clock wasn't right when it was deleted)
	char w[24];
	int g = openat(b, ".when", O_RDONLY | O_CLOEXEC);
	if (g >= 0) {
		ssize_t k = read(g, w, sizeof w - 1);
		w[k > 0 ? k : 0] = 0;
		t->when = (time_t)strtoll(w, NULL, 10);
		close(g);
	}
	int f = openat(b, ".album", O_RDONLY | O_CLOEXEC);
	if (f >= 0) {
		ssize_t n = read(f, t->album, sizeof t->album - 1);
		t->album[n > 0 ? n : 0] = 0;
		close(f);
		DIR *d = fdopendir(dup(b));
		if (d) rewinddir(d); // (a dup shares where reading's got to)
		if (d) {
			struct dirent *de;
			while ((de = readdir(d)))
				if (de->d_name[0] != '.') {
					struct stat st;
					if (fstatat(b, de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode)) {
						snprintf(t->name, sizeof t->name, "%s", de->d_name);
						t->size = st.st_size;
						t->mtime = st.st_mtime;
						ok = true;
						break;
					}
				}
			closedir(d);
		}
	}
	close(b);
	return ok;
}

static bool safe_id(const char *id) {
	if (!id[0] || strlen(id) > 60) return false;
	for (const char *p = id; *p; p++) if (!((*p >= '0' && *p <= '9') || *p == '-')) return false;
	return true;
}

static void batch_remove(int del, const char *id) {
	int b = openat(del, id, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (b >= 0) {
		DIR *d = fdopendir(dup(b));
		if (d) rewinddir(d); // (a dup shares where reading's got to)
		if (d) {
			struct dirent *de;
			while ((de = readdir(d)))
				if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) unlinkat(b, de->d_name, 0);
			closedir(d);
		}
		close(b);
	}
	unlinkat(del, id, AT_REMOVEDIR);
}

static int cmp_when(const void *a, const void *b) {
	const struct trashed *x = a, *y = b;
	return x->when < y->when ? 1 : x->when > y->when ? -1 : strcmp(y->id, x->id);
}

// What's been deleted, newest first (what's past its 30 days removed first)
int trash_list(struct trashed **out) {
	*out = NULL;
	int root = root_open();
	if (root < 0) return 0;
	int del = deleted_dir(root, false);
	close(root);
	if (del < 0) return 0;
	DIR *d = fdopendir(dup(del));
	if (d) rewinddir(d); // (a dup shares where reading's got to)
	int n = 0, cap = 0;
	struct trashed *v = NULL;
	time_t now = time(NULL);
	bool right = clock_right(); // (nothing's dated or removed till it is)
	if (d) {
		struct dirent *de;
		while ((de = readdir(d))) {
			if (!safe_id(de->d_name)) continue;
			if (n == cap) {
				cap = cap ? cap * 2 : 32;
				struct trashed *nv = realloc(v, (size_t)cap * sizeof *v);
				if (!nv) break;
				v = nv;
			}
			if (!batch_read(del, de->d_name, &v[n])) continue;
			if (!v[n].when && right) { // dated now, its 30 days from now
				int b = openat(del, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
				if (b >= 0) {
					char w[24];
					int k = snprintf(w, sizeof w, "%lld", (long long)now);
					int g = openat(b, ".when", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0664);
					if (g >= 0 && write(g, w, (size_t)k) == k) v[n].when = now;
					if (g >= 0) close(g);
					close(b);
				}
			}
			if (right && v[n].when && now - v[n].when > KEEP_DAYS * 86400) { batch_remove(del, de->d_name); continue; }
			if (!v[n].when) v[n].when = now; // (shown with its 30 days still to come)
			n++;
		}
		closedir(d);
	}
	close(del);
	qsort(v, (size_t)n, sizeof *v, cmp_when);
	*out = v;
	return n;
}

void trash_purge(void) {
	struct trashed *t;
	trash_list(&t);
	free(t);
}

// What's been deleted takes, in bytes: room for new photos too (trash_room_for)
long long trash_bytes(void) {
	struct trashed *t;
	int n = trash_list(&t);
	long long b = 0;
	for (int i = 0; i < n; i++) b += t[i].size;
	free(t);
	return b;
}

// The room left in the owner's folder (its quota's, as statfs gives it), in bytes; -1 if it can't be told
static long long room_left(void) {
	struct statvfs s;
	return statvfs(lib.root, &s) == 0 ? (long long)s.f_bavail * (long long)s.f_frsize : -1;
}

// Room for bytes more, made if need be by removing what's been deleted, the oldest first, till there is.
// False if there still isn't (or nothing's been deleted to remove).
bool trash_room_for(long long bytes) {
	long long have = room_left();
	if (have < 0 || have >= bytes) return true;
	struct trashed *t;
	int n = trash_list(&t); // (newest first)
	int root = root_open(), del = root >= 0 ? deleted_dir(root, false) : -1;
	if (root >= 0) close(root);
	int gone = 0;
	for (int i = n - 1; i >= 0 && del >= 0 && have < bytes; i--, gone++) {
		batch_remove(del, t[i].id);
		have = room_left();
	}
	if (del >= 0) close(del);
	free(t);
	if (gone) fprintf(stderr, "photos: %d deleted photo%s removed for good, to make room\n", gone, gone == 1 ? "" : "s");
	return have >= bytes;
}

// Back where it came from (its album made again if it's gone; a new name if one's taken its place); its new name in name_out
bool trash_restore(const char *id, char *name_out, size_t n) {
	if (!safe_id(id)) return false;
	int root = root_open();
	if (root < 0) return false;
	int del = deleted_dir(root, false);
	bool ok = false;
	struct trashed t;
	if (del >= 0 && batch_read(del, id, &t) && (!t.album[0] || safe_name(t.album, 255))) {
		if (t.album[0]) mkdirat(root, t.album, 0775);
		int dst = album_open_dir(root, t.album), b = openat(del, id, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		char name[300];
		if (dst >= 0 && b >= 0 && rename_free(b, t.name, dst, t.name, name, sizeof name)) {
			ok = true;
			if (name_out) snprintf(name_out, n, "%s", name);
		}
		if (dst >= 0) close(dst);
		if (b >= 0) close(b);
		if (ok) batch_remove(del, id);
	}
	if (del >= 0) close(del);
	close(root);
	return ok;
}

// Removed for good: one, or (id NULL) all of them
void trash_forget(const char *id) {
	if (id && !safe_id(id)) return;
	int root = root_open();
	if (root < 0) return;
	int del = deleted_dir(root, false);
	close(root);
	if (del < 0) return;
	if (id) batch_remove(del, id);
	else {
		DIR *d = fdopendir(dup(del));
		if (d) rewinddir(d); // (a dup shares where reading's got to)
		if (d) {
			struct dirent *de;
			while ((de = readdir(d))) if (safe_id(de->d_name)) batch_remove(del, de->d_name);
			closedir(d);
		}
	}
	close(del);
}

/* ---- albums: deleted whole, or renamed ---- */

// Every photo in an album deleted (each restorable, as one deleted alone); the album goes with its last. How many there were in *n, and how many went.
int trash_album(const char *album, int *n) {
	*n = 0;
	if (!album[0] || !safe_name(album, 255)) return 0;
	int root = root_open();
	if (root < 0) return 0;
	int dir = album_open_dir(root, album);
	close(root);
	if (dir < 0) return 0;
	char **names = NULL;
	int k = 0;
	DIR *d = fdopendir(dup(dir));
	if (d) rewinddir(d); // (a dup shares where reading's got to)
	if (d) {
		struct dirent *de;
		while ((de = readdir(d))) {
			struct stat st;
			if (de->d_name[0] == '.' || !is_photo_name(de->d_name)) continue;
			if (fstatat(dir, de->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode)) continue;
			char **nv = realloc(names, (size_t)(k + 1) * sizeof *nv);
			if (!nv) break;
			names = nv;
			if ((names[k] = strdup(de->d_name))) k++;
		}
		closedir(d);
	}
	close(dir);
	int done = 0, e = 0;
	for (int i = 0; i < k; i++) {
		if (trash_photo(album, names[i])) done++;
		else if (errno == ENOSPC || errno == EDQUOT) e = errno;
		free(names[i]);
	}
	free(names);
	*n = k;
	errno = e; // (ENOSPC or EDQUOT: some couldn't be kept for lack of room)
	return done;
}

// Every photo in an album deleted for good (the owner's asked, there being no room to keep them): how many went
int delete_album_for_good(const char *album) {
	if (!album[0] || !safe_name(album, 255)) return 0;
	int root = root_open();
	if (root < 0) return 0;
	int dir = album_open_dir(root, album);
	close(root);
	if (dir < 0) return 0;
	char **names = NULL;
	int k = 0, done = 0;
	DIR *d = fdopendir(dup(dir));
	if (d) rewinddir(d);
	if (d) {
		struct dirent *de;
		while ((de = readdir(d))) {
			if (de->d_name[0] == '.' || !is_photo_name(de->d_name)) continue;
			char **nv = realloc(names, (size_t)(k + 1) * sizeof *nv);
			if (!nv) break;
			names = nv;
			if ((names[k] = strdup(de->d_name))) k++;
		}
		closedir(d);
	}
	close(dir);
	for (int i = 0; i < k; i++) { done += delete_for_good(album, names[i]); free(names[i]); }
	free(names);
	return done;
}

// An album called something else: false if the name won't do or is taken (errno EEXIST)
bool album_rename(const char *from, const char *to) {
	size_t n = strlen(to);
	if (!safe_name(from, 255) || !safe_name(to, 100) || to[0] == ' ' || to[n - 1] == ' ') { errno = EINVAL; return false; }
	int root = root_open();
	if (root < 0) return false;
	struct stat st;
	bool ok = fstatat(root, from, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode); // (an album: a folder, never a photo)
	if (!ok && !errno) errno = ENOENT;
	if (ok) ok = renameat2(root, from, root, to, RENAME_NOREPLACE) == 0;
	int e = errno;
	if (ok) { // what was deleted from it goes back to it under its new name
		int del = deleted_dir(root, false);
		DIR *d = del >= 0 ? fdopendir(dup(del)) : NULL;
		if (d) rewinddir(d);
		if (d) {
			struct dirent *de;
			while ((de = readdir(d))) {
				if (!safe_id(de->d_name)) continue;
				int b = openat(del, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
				if (b < 0) continue;
				char a[300];
				int f = openat(b, ".album", O_RDONLY | O_CLOEXEC);
				ssize_t k = f >= 0 ? read(f, a, sizeof a - 1) : -1;
				if (f >= 0) close(f);
				if (k >= 0) {
					a[k] = 0;
					if (!strcmp(a, from)) { // (written whole, then put in its place)
						int g = openat(b, ".album.new", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0664);
						bool w = g >= 0 && write(g, to, n) == (ssize_t)n;
						if (g >= 0) close(g);
						if (w) renameat(b, ".album.new", b, ".album");
						else unlinkat(b, ".album.new", 0);
					}
				}
				close(b);
			}
			closedir(d);
		}
		if (del >= 0) close(del);
	}
	close(root);
	errno = e;
	return ok;
}

// Left behind by a copy that didn't finish (Photos stopped, or the power cut, mid-way): hidden .part files ten minutes old or more, in the library's folders, removed
static void parts_sweep_in(int dir, time_t now) {
	DIR *a = fdopendir(dir);
	if (!a) { close(dir); return; }
	rewinddir(a); // (a dup shares where reading's got to)
	struct dirent *e;
	while ((e = readdir(a))) {
		struct stat st;
		if (e->d_name[0] != '.' || !strstr(e->d_name, ".part")) continue;
		if (fstatat(dirfd(a), e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) && now - st.st_mtime > 600) unlinkat(dirfd(a), e->d_name, 0);
	}
	closedir(a);
}
void parts_sweep(void) {
	int root = root_open();
	if (root < 0) return;
	time_t now = time(NULL);
	DIR *d = fdopendir(dup(root));
	if (d) {
		rewinddir(d); // (a dup shares where reading's got to)
		struct dirent *de;
		while ((de = readdir(d)))
			if (de->d_name[0] != '.' && de->d_type == DT_DIR) {
				int dir = openat(root, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
				if (dir >= 0) parts_sweep_in(dir, now);
			}
		closedir(d);
	}
	parts_sweep_in(dup(root), now);
	close(root);
}
