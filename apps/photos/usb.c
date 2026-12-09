// SPDX-License-Identifier: GPL-3.0-or-later
// Photos: USB drives. The system mounts each one read-only under /media/music (openframe-scripts'
// music-mount), which is how the app sees them, and importing only reads. Exporting asks the
// system's usb-write for the drive to be writable for a moment: it hands back the drive's own
// folder, which the app writes through (the path stays read-only in the app's view), and puts
// the drive back read-only once the app says it's done, so it can be taken out.
//
// What's on a drive becomes albums by its folders, one level down as in the library: photos in
// a folder, at any depth below it (a camera's DCIM/100CANON, say), go in an album named for it
// (DCIM's as "Camera"), and those at the top in one named for the drive. A folder called
// "OpenFrame Photos" is an export from an OpenFrame, read back as it was: its folders are
// albums, and its own photos go in no album. Copying skips a photo that's there already (the
// same name, size and time), so importing or exporting twice copies only what's new. A photo
// bigger than the screen is imported at the screen's size (image.c's img_shrink_to), its EXIF
// saying what size it came from, so it's still known as there already.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "photos.h"

#define MUSIC "/media/music"
#define EXPORT_DIR "OpenFrame Photos"
#define USB_WRITE "/run/openframe-usb-write.sock"
#define MAX_FILES 50000
#define MAX_DEPTH 4

/* ---- the drives ---- */

static void unescape(char *s) { // mountinfo's \040 and the like
	char *o = s;
	for (char *p = s; *p; p++) {
		if (p[0] == '\\' && p[1] >= '0' && p[1] <= '3' && p[2] >= '0' && p[2] <= '7' && p[3] >= '0' && p[3] <= '7') {
			*o++ = (char)((p[1] - '0') << 6 | (p[2] - '0') << 3 | (p[3] - '0'));
			p += 3;
		} else *o++ = *p;
	}
	*o = 0;
}

int sticks_list(struct stick *out, int max) {
	FILE *f = fopen("/proc/self/mountinfo", "re");
	if (!f) return 0;
	char line[2048];
	int n = 0;
	while (n < max && fgets(line, sizeof line, f)) {
		char *fld[12] = { 0 }, *save = NULL;
		int nf = 0;
		for (char *t = strtok_r(line, " \n", &save); t && nf < 12; t = strtok_r(NULL, " \n", &save)) fld[nf++] = t;
		int sep = -1;
		for (int i = 6; i < nf; i++) if (!strcmp(fld[i], "-")) { sep = i; break; }
		if (sep < 0 || sep + 2 >= nf) continue;
		char *mp = fld[4], *src = fld[sep + 2];
		unescape(mp);
		if (strncmp(mp, MUSIC "/", sizeof MUSIC) || strchr(mp + sizeof MUSIC, '/') || strncmp(src, "/dev/sd", 7)) continue;
		bool dup = false;
		for (int i = 0; i < n; i++) dup |= !strcmp(out[i].path, mp);
		if (dup) continue;
		snprintf(out[n].path, sizeof out[n].path, "%s", mp);
		snprintf(out[n].name, sizeof out[n].name, "%s", mp + sizeof MUSIC);
		n++;
	}
	fclose(f);
	return n;
}

static int mi_fd = -1;
int sticks_watch_fd(void) {
	if (mi_fd < 0) mi_fd = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
	return mi_fd;
}

static bool still_mounted(const char *path) {
	struct stick s[16];
	int n = sticks_list(s, 16);
	for (int i = 0; i < n; i++) if (!strcmp(s[i].path, path)) return true;
	return false;
}

/* ---- what's on a drive ---- */

static bool skip_dir(const char *n) {
	return n[0] == '.' || !strcasecmp(n, "System Volume Information") || !strcasecmp(n, "$RECYCLE.BIN") ||
	       !strcasecmp(n, "RECYCLER") || !strcasecmp(n, "LOST.DIR") || !strcmp(n, "lost+found");
}

// each photo: its path under the drive, the album it goes in ("" none), and the drive's files counted (to stop at MAX_FILES)
typedef bool (*walk_fn)(void *ctx, const char *rel, const char *album, const struct stat *st);
struct walk { const char *root; walk_fn fn; void *ctx; int files; bool stop; };

static void walk_dir(struct walk *w, const char *rel, const char *album, int depth) {
	char path[2048];
	snprintf(path, sizeof path, "%s/%s", w->root, rel);
	DIR *d = opendir(path);
	if (!d) return;
	struct dirent *de;
	while (!w->stop && (de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		if (++w->files > MAX_FILES) { w->stop = true; break; }
		struct stat st;
		if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
		char r[2048];
		snprintf(r, sizeof r, "%s%s%s", rel, rel[0] ? "/" : "", de->d_name);
		if (S_ISDIR(st.st_mode)) {
			if (depth < MAX_DEPTH && !skip_dir(de->d_name)) walk_dir(w, r, album, depth + 1);
		} else if (S_ISREG(st.st_mode) && st.st_size > 0 && is_photo_name(de->d_name)) {
			if (!w->fn(w->ctx, r, album, &st)) w->stop = true;
		}
	}
	closedir(d);
}

static void walk_stick(const char *root, const char *label, walk_fn fn, void *ctx) {
	struct walk w = { root, fn, ctx, 0, false };
	DIR *d = opendir(root);
	if (!d) return;
	struct dirent *de;
	while (!w.stop && (de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		struct stat st;
		if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
		if (S_ISREG(st.st_mode) && st.st_size > 0 && is_photo_name(de->d_name)) {
			if (!fn(ctx, de->d_name, label, &st)) w.stop = true;
		} else if (S_ISDIR(st.st_mode) && !skip_dir(de->d_name)) {
			if (!strcasecmp(de->d_name, EXPORT_DIR)) { // an OpenFrame's export: its folders are albums, its own photos in none
				char p[2048];
				snprintf(p, sizeof p, "%s/%s", root, de->d_name);
				DIR *e = opendir(p);
				struct dirent *ee;
				while (e && !w.stop && (ee = readdir(e))) {
					if (!strcmp(ee->d_name, ".") || !strcmp(ee->d_name, "..")) continue;
					struct stat es;
					char r[2048];
					snprintf(r, sizeof r, "%s/%s", de->d_name, ee->d_name);
					if (fstatat(dirfd(e), ee->d_name, &es, AT_SYMLINK_NOFOLLOW)) continue;
					if (S_ISREG(es.st_mode) && es.st_size > 0 && is_photo_name(ee->d_name)) {
						if (!fn(ctx, r, "", &es)) w.stop = true;
					} else if (S_ISDIR(es.st_mode) && !skip_dir(ee->d_name))
						walk_dir(&w, r, ee->d_name, 2);
				}
				if (e) closedir(e);
			} else
				walk_dir(&w, de->d_name, !strcasecmp(de->d_name, "DCIM") ? "Camera" : de->d_name, 1);
		}
	}
	closedir(d);
}

struct count_ctx { struct source *v; int n; };
static bool count_one(void *c, const char *rel, const char *album, const struct stat *st) {
	struct count_ctx *cc = c;
	bool loose = !album[0];
	for (int i = 0; i < cc->n; i++)
		if (cc->v[i].loose == loose && !strcmp(cc->v[i].name, album)) { cc->v[i].count++; return true; }
	struct source *nv = realloc(cc->v, (size_t)(cc->n + 1) * sizeof *nv);
	if (!nv) return false;
	cc->v = nv;
	struct source *s = &cc->v[cc->n++];
	memset(s, 0, sizeof *s);
	snprintf(s->name, sizeof s->name, "%s", album);
	s->loose = loose;
	s->count = 1;
	return true;
}
static int cmp_source(const void *a, const void *b) {
	const struct source *p = a, *q = b;
	if (p->loose != q->loose) return p->loose ? -1 : 1;
	return strcasecmp(p->name, q->name);
}

int stick_sources(const char *path, const char *label, struct source **out) {
	struct count_ctx c = { 0 };
	walk_stick(path, label, count_one, &c);
	if (c.n) qsort(c.v, (size_t)c.n, sizeof *c.v, cmp_source);
	*out = c.v;
	return c.n;
}

/* ---- copying ---- */

static void wake(struct job *j) {
	uint64_t one = 1;
	if (write(j->wake_fd, &one, sizeof one) < 0) { /* (it's woken already) */ }
}

// The same photo there already (name in dir): the same time to within FAT's two seconds, and the same size, or made smaller from one of src's size
static bool same_file(int dir, const char *name, const struct stat *a, const struct stat *src) {
	long long d = (long long)a->st_mtime - (long long)src->st_mtime;
	if (d < -2 || d > 2) return false;
	if (a->st_size == src->st_size) return true;
	struct meta m;
	return img_meta_at(dir, name, &m) && m.src_size == (long long)src->st_size;
}

// A free name in dir for name (or "name (2).jpg", ...); false if one there is this very photo
static bool free_name(int dir, const char *name, const struct stat *src, char *out, size_t n) {
	const char *dot = strrchr(name, '.');
	int stem = dot ? (int)(dot - name) : (int)strlen(name);
	for (int k = 1; k < 1000; k++) {
		if (k == 1) snprintf(out, n, "%s", name);
		else snprintf(out, n, "%.*s (%d)%s", stem, name, k, dot ? dot : "");
		struct stat st;
		if (fstatat(dir, out, &st, AT_SYMLINK_NOFOLLOW) != 0) return true;
		if (same_file(dir, out, &st, src)) return false;
	}
	return false;
}

// One file copied into folder dir, by way of a .part name; errno set and false if it couldn't be
static bool copy_into(int dir, const char *name, int in, const struct stat *src, bool sync_it) {
	char part[600];
	snprintf(part, sizeof part, ".%s.part", name);
	unlinkat(dir, part, 0);
	int out = openat(dir, part, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0664);
	if (out < 0) return false;
	enum { BUF = 256 * 1024 };
	char *buf = malloc(BUF);
	if (!buf) { close(out); unlinkat(dir, part, 0); errno = ENOMEM; return false; }
	ssize_t r;
	bool ok = true;
	while ((r = read(in, buf, BUF)) > 0) {
		for (ssize_t o = 0; o < r;) {
			ssize_t w = write(out, buf + o, (size_t)(r - o));
			if (w < 0) { if (errno == EINTR) continue; ok = false; break; }
			o += w;
		}
		if (!ok) break;
	}
	free(buf);
	if (r < 0) { ok = false; errno = EIO; }
	int e = errno;
	if (ok) {
		fchmod(out, 0664); // (the sandbox's umask leaves only the owner; the group media may change it too)
		struct timespec ts[2] = { src->st_atim, src->st_mtim };
		futimens(out, ts);
		if (sync_it && fsync(out) != 0) { ok = false; e = errno; }
	}
	if (close(out) != 0 && ok) { ok = false; e = errno; }
	char got[300];
	if (ok && !rename_free(dir, part, dir, name, got, sizeof got)) { ok = false; e = errno; } // (never over a file that's taken the name meanwhile)
	if (!ok) { unlinkat(dir, part, 0); errno = e; }
	return ok;
}

// A photo bigger than the screen, kept fitted to it (src's path), by way of a .part name, with its date and src's time; errno set and false if it couldn't be
static bool shrink_into(int dir, const char *name, const char *src, const struct stat *st) {
	char part[600];
	snprintf(part, sizeof part, ".%s.part", name);
	unlinkat(dir, part, 0);
	int out = openat(dir, part, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0664);
	if (out < 0) return false;
	struct meta m;
	img_meta(src, &m);
	errno = 0;
	bool ok = img_shrink_to(src, out, m.from_exif ? m.date : 0, (long long)st->st_size);
	int e = ok ? 0 : errno == ENOSPC || errno == EDQUOT ? errno : EIO; // (one that won't decode: left out, as one that can't be read)
	if (ok) {
		fchmod(out, 0664);
		struct timespec ts[2] = { st->st_atim, st->st_mtim };
		futimens(out, ts);
		if (fsync(out) != 0) { ok = false; e = errno; }
	}
	if (close(out) != 0 && ok) { ok = false; e = errno; }
	char got[300];
	if (ok && !rename_free(dir, part, dir, name, got, sizeof got)) { ok = false; e = errno; } // (never over a photo that's taken the name meanwhile)
	if (!ok) { unlinkat(dir, part, 0); errno = e; }
	return ok;
}

static int open_album_dir(int base, const char *album, bool fat) {
	if (!album[0]) return dup(base);
	char safe[256];
	snprintf(safe, sizeof safe, "%s", album);
	if (fat) { // what FAT and exFAT can't have in a name
		for (char *p = safe; *p; p++) if (strchr("\\/:*?\"<>|", *p) || (unsigned char)*p < 32) *p = '_';
		for (size_t l = strlen(safe); l && (safe[l - 1] == '.' || safe[l - 1] == ' '); l--) safe[l - 1] = '_';
	}
	if (mkdirat(base, safe, 0775) != 0 && errno != EEXIST) return -1;
	int d = openat(base, safe, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	return d;
}

/* ---- importing: from the drive into the library ---- */

struct imp { struct job *j; int lib_fd; bool counting; };

static bool import_one(void *c, const char *rel, const char *album, const struct stat *st) {
	struct imp *im = c;
	struct job *j = im->j;
	if (j->only[0] || j->only_loose) { // one source alone
		bool loose = !album[0];
		if (loose != j->only_loose || (!loose && strcmp(album, j->only))) return true;
	}
	if (im->counting) { j->total++; return true; }
	char src[2048];
	snprintf(src, sizeof src, "%s/%s", j->path, rel);
	bool ok = true, shrink = img_too_big(src); // (bigger than the screen: kept at its size, as a JPEG)
	trash_room_for((shrink ? 256 * 1024 : (long long)st->st_size) + 64 * 1024); // (kept at the screen's size, it's well under 256 KB; and its album)
	int dir = open_album_dir(im->lib_fd, album, false);
	if (dir < 0) { j->error = errno == ENOSPC || errno == EDQUOT ? ERR_FULL : ERR_WRITE; return false; }
	const char *base = strrchr(rel, '/') ? strrchr(rel, '/') + 1 : rel;
	char name[300], want[300];
	const char *dot = strrchr(base, '.');
	if (shrink && dot && !strcasecmp(dot, ".png")) snprintf(want, sizeof want, "%.*s.jpg", (int)(dot - base), base);
	else snprintf(want, sizeof want, "%s", base);
	if (free_name(dir, want, st, name, sizeof name)) {
		int in = shrink ? -1 : open(src, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		if (shrink) ok = shrink_into(dir, name, src, st);
		else if (in < 0) ok = false;
		else {
			ok = copy_into(dir, name, in, st, true);
			int e = errno;
			close(in);
			errno = e;
		}
		if (ok) j->copied++;
		else if (errno == ENOSPC || errno == EDQUOT) { j->error = ERR_FULL; close(dir); return false; }
		else if (!still_mounted(j->path)) { j->error = ERR_GONE; close(dir); return false; }
		else if (errno != EIO && errno != ENOENT && errno != EACCES) { j->error = ERR_WRITE; close(dir); return false; }
		else j->unreadable++; // (one file that can't be read, or isn't whole: left out, said so at the end, and the rest carry on)
	}
	close(dir);
	j->done++;
	wake(j);
	return true;
}

static void *import_run(void *arg) {
	struct job *j = arg;
	struct imp im = { j, open(lib.root, O_RDONLY | O_DIRECTORY | O_CLOEXEC), true };
	if (im.lib_fd < 0) j->error = ERR_WRITE;
	else {
		walk_stick(j->path, j->stick, import_one, &im);
		im.counting = false;
		wake(j);
		walk_stick(j->path, j->stick, import_one, &im);
		close(im.lib_fd);
	}
	j->state = JOB_DONE;
	j->finished = true;
	wake(j);
	return NULL;
}

static void run_thread(void *(*fn)(void *), struct job *j) {
	pthread_t t;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&t, &a, fn, j)) { j->error = ERR_WRITE; j->state = JOB_DONE; j->finished = true; }
	pthread_attr_destroy(&a);
}

void import_start(struct job *j) {
	j->done = j->total = j->copied = 0;
	j->error = ERR_NONE;
	j->state = JOB_RUNNING;
	j->finished = false;
	run_thread(import_run, j);
}

/* ---- exporting: from the library onto the drive, through usb-write ---- */

// The drive's folder, writable for now (usb-write keeps it so till sock closes); -1 and j->error if not
static int usb_open(struct job *j, int *sock) {
	*sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", USB_WRITE);
	if (*sock < 0 || connect(*sock, (struct sockaddr *)&a, sizeof a) != 0) { j->error = ERR_NOSERVICE; return -1; }
	char req[300];
	int n = snprintf(req, sizeof req, "open %s\n", j->stick);
	if (write(*sock, req, (size_t)n) != n) { j->error = ERR_NOSERVICE; return -1; }
	char buf[128] = { 0 };
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct iovec iov = { buf, sizeof buf - 1 };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf };
	ssize_t r = recvmsg(*sock, &m, MSG_CMSG_CLOEXEC);
	int fd = -1;
	for (struct cmsghdr *c = r > 0 ? CMSG_FIRSTHDR(&m) : NULL; c; c = CMSG_NXTHDR(&m, c))
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof fd);
	if (r > 0 && !strncmp(buf, "ok", 2) && fd >= 0) return fd;
	if (fd >= 0) close(fd);
	j->error = strstr(buf, "busy") ? ERR_BUSY : strstr(buf, "readonly") ? ERR_LOCKED : strstr(buf, "kind") ? ERR_KIND : r <= 0 ? ERR_NOSERVICE : ERR_WRITE;
	return -1;
}

static void *export_run(void *arg) {
	struct job *j = arg;
	int sock = -1, top = -1, base = -1;
	// what's to go (worked out by the loop, as it started this)
	int *ids = j->ids, n = j->n_ids;
	j->total = n;
	wake(j);
	top = usb_open(j, &sock);
	if (top >= 0) {
		if (mkdirat(top, EXPORT_DIR, 0775) != 0 && errno != EEXIST) j->error = errno == EROFS ? ERR_LOCKED : errno == ENOSPC ? ERR_STICKFULL : ERR_REPLUG;
		else if ((base = openat(top, EXPORT_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) j->error = ERR_WRITE;
	}
	for (int k = 0; k < n && base >= 0 && !j->error; k++) {
		struct photo *p = &lib.photos[ids[k]];
		const char *album = p->album >= 0 ? lib.albums[p->album].name : "";
		char src[1024];
		lib_path(ids[k], src, sizeof src);
		int in = open(src, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		struct stat st;
		if (in < 0 || fstat(in, &st) != 0) { if (in >= 0) close(in); j->done++; wake(j); continue; } // (gone meanwhile)
		int dir = open_album_dir(base, album, true);
		if (dir < 0) {
			j->error = errno == ENOSPC ? ERR_STICKFULL : errno == EROFS ? ERR_LOCKED : errno == EACCES || errno == EPERM ? ERR_REPLUG : ERR_GONE;
			close(in);
			break;
		}
		const char *b = strrchr(p->rel, '/') ? strrchr(p->rel, '/') + 1 : p->rel;
		char name[300];
		if (free_name(dir, b, &st, name, sizeof name)) {
			if (copy_into(dir, name, in, &st, false)) j->copied++;
			else j->error = errno == ENOSPC ? ERR_STICKFULL : errno == EROFS ? ERR_LOCKED : errno == EACCES || errno == EPERM ? ERR_REPLUG : ERR_GONE;
		}
		close(dir);
		close(in);
		if (!j->error) j->done++;
		wake(j);
	}
	if (base >= 0) close(base);
	if (top >= 0) close(top);
	// done: written out, and read-only again (usb-write says so), so it can be taken out
	if (sock >= 0 && top >= 0) {
		j->state = JOB_FINISHING;
		wake(j);
		if (write(sock, "close\n", 6) == 6) {
			struct timeval tv = { 300, 0 };
			setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
			char buf[32] = { 0 };
			if (read(sock, buf, sizeof buf - 1) <= 0 && !j->error) j->error = ERR_GONE;
		}
	}
	if (sock >= 0) close(sock);
	j->state = JOB_DONE;
	j->finished = true;
	wake(j);
	return NULL;
}

void export_start(struct job *j) {
	j->done = j->total = j->copied = 0;
	j->error = ERR_NONE;
	j->state = JOB_RUNNING;
	j->finished = false;
	run_thread(export_run, j);
}
