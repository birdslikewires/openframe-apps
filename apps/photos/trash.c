// SPDX-License-Identifier: GPL-3.0-or-later
// Photos: deleting a photo, and bringing it back. A photo deleted (on the OpenFrame, or from the
// page on a phone or computer) goes to .deleted in the owner's folder, a folder of its own each,
// with .album saying where it came from, and is removed for good 30 days on. Hidden, so the
// library, the slideshow, export and a network share leave it out. An album whose last photo is
// deleted goes too, and comes back with it.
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
#include <time.h>
#include <unistd.h>

#include "photos.h"

#define KEEP_DAYS 30
static atomic_uint seq;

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

bool trash_photo(const char *album, const char *name) {
	if ((album[0] && !safe_name(album, 255)) || !safe_name(name, 255)) return false;
	int root = root_open();
	if (root < 0) return false;
	int src = album_open_dir(root, album), del = deleted_dir(root, true);
	bool ok = false;
	if (src >= 0 && del >= 0) {
		char id[64];
		snprintf(id, sizeof id, "%lld-%d-%u", (long long)time(NULL), (int)getpid(), atomic_fetch_add(&seq, 1));
		if (mkdirat(del, id, 0775) == 0) {
			int b = openat(del, id, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
			if (b >= 0) {
				int f = openat(b, ".album", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0664);
				if (f >= 0) {
					ok = write(f, album, strlen(album)) == (ssize_t)strlen(album);
					close(f);
				}
				if (ok) ok = renameat(src, name, b, name) == 0;
				if (!ok) unlinkat(b, ".album", 0);
				close(b);
			}
			if (!ok) unlinkat(del, id, AT_REMOVEDIR);
		}
	}
	if (ok && album[0]) unlinkat(root, album, AT_REMOVEDIR); // (its last photo: the album goes too; otherwise this fails, as it should)
	if (src >= 0) close(src);
	if (del >= 0) close(del);
	close(root);
	return ok;
}

// One deleted photo's folder: where it came from and its name
static bool batch_read(int del, const char *id, struct trashed *t) {
	int b = openat(del, id, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (b < 0) return false;
	bool ok = false;
	memset(t, 0, sizeof *t);
	snprintf(t->id, sizeof t->id, "%s", id);
	t->when = (time_t)strtoll(id, NULL, 10);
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
	if (d) {
		struct dirent *de;
		while ((de = readdir(d))) {
			if (!safe_id(de->d_name)) continue;
			if (now - (time_t)strtoll(de->d_name, NULL, 10) > KEEP_DAYS * 86400) { batch_remove(del, de->d_name); continue; }
			if (n == cap) {
				cap = cap ? cap * 2 : 32;
				struct trashed *nv = realloc(v, (size_t)cap * sizeof *v);
				if (!nv) break;
				v = nv;
			}
			if (batch_read(del, de->d_name, &v[n])) n++;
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
		if (dst >= 0 && b >= 0 && free_name_in(dst, t.name, name, sizeof name) && renameat(b, t.name, dst, name) == 0) {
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

/* ---- the library's own folder, in the owner's ---- */

// A folder that's photos more than anything else (hidden files aside)
static bool mostly_photos(int base, const char *name) {
	int fd = openat(base, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	DIR *d = fd >= 0 ? fdopendir(fd) : NULL;
	if (!d) { if (fd >= 0) close(fd); return false; }
	int photos = 0, others = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		struct stat st;
		if (de->d_name[0] == '.' || fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode)) continue;
		if (is_photo_name(de->d_name)) photos++;
		else others++;
	}
	closedir(d);
	return photos && photos >= others;
}

// The first time Photos runs with its own folder (lib_dir, in from): the folder made, and the
// photos already in the owner's folder moved into it, loose ones and folders of them, with
// what's been deleted. They were put there before Photos had a folder of its own, or came over
// from the old OpenPeak system. Moved, not copied, so their paths in the library (and so their
// thumbnails) stay the same. Anything else is left where it is.
void library_adopt(const char *from, const char *lib_dir) {
	const char *name = strrchr(lib_dir, '/');
	int base = open(from, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (!name || base < 0) { if (base >= 0) close(base); return; }
	name++;
	if (mkdirat(base, name, 0775) != 0) { close(base); return; } // (there already: done before)
	int to = openat(base, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	char **names = NULL;
	int n = 0;
	DIR *d = to >= 0 ? fdopendir(dup(base)) : NULL;
	if (d) rewinddir(d); // (a dup shares where reading's got to)
	if (d) {
		struct dirent *de;
		while ((de = readdir(d))) {
			const char *e = de->d_name;
			struct stat st;
			if (!strcmp(e, name) || fstatat(base, e, &st, AT_SYMLINK_NOFOLLOW)) continue;
			bool take = !strcmp(e, ".deleted") ? S_ISDIR(st.st_mode)
				: e[0] == '.' || !strcmp(e, "lost+found") ? false
				: S_ISREG(st.st_mode) ? is_photo_name(e)
				: S_ISDIR(st.st_mode) && mostly_photos(base, e);
			char **nv = take ? realloc(names, (size_t)(n + 1) * sizeof *nv) : NULL;
			if (nv) { names = nv; if ((names[n] = strdup(e))) n++; }
		}
		closedir(d);
	}
	int moved = 0;
	for (int i = 0; i < n; i++) { moved += renameat(base, names[i], to, names[i]) == 0; free(names[i]); }
	free(names);
	if (debug) fprintf(stderr, "photos: made %s, and moved %d of %d things into it\n", lib_dir, moved, n);
	if (to >= 0) close(to);
	close(base);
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
	int done = 0;
	for (int i = 0; i < k; i++) { done += trash_photo(album, names[i]); free(names[i]); }
	free(names);
	*n = k;
	return done;
}

// An album called something else: false if the name won't do or is taken (errno EEXIST)
bool album_rename(const char *from, const char *to) {
	size_t n = strlen(to);
	if (!safe_name(from, 255) || !safe_name(to, 100) || to[0] == ' ' || to[n - 1] == ' ') { errno = EINVAL; return false; }
	int root = root_open();
	if (root < 0) return false;
	bool ok = renameat2(root, from, root, to, RENAME_NOREPLACE) == 0;
	int e = errno;
	close(root);
	errno = e;
	return ok;
}
