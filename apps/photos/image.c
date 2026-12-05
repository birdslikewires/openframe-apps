// SPDX-License-Identifier: GPL-3.0-or-later
// Photos: pictures decoded at the size they're needed, which on an Atom is everything. A JPEG
// is decoded by libjpeg-turbo already scaled down (a half, a quarter or an eighth, as its DCT
// allows), so a 12-megapixel photo's thumbnail never costs the whole picture; a PNG is read a
// row at a time into bins, so a huge one is never in memory whole. Then the picture's turned as
// its EXIF says (phones store them as the sensor saw them), and scaled to fit, averaging.
#define _GNU_SOURCE
#include <ctype.h>
#include <fcntl.h>
#include <stdio.h> // (before jpeglib.h, which needs FILE)
#include <jpeglib.h>
#include <png.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "photos.h"

#define MAX_PIXELS 120000000LL // a picture larger than this isn't decoded (a few KB of file can claim gigapixels)

bool is_photo_name(const char *name) {
	if (name[0] == '.') return false; // (hidden: the old OpenPeak system's thumbnails were .name.jpg)
	const char *e = strrchr(name, '.');
	return e && (!strcasecmp(e, ".jpg") || !strcasecmp(e, ".jpeg") || !strcasecmp(e, ".png"));
}

static bool is_png(const char *path) {
	const char *e = strrchr(path, '.');
	return e && !strcasecmp(e, ".png");
}

/* ---- EXIF: the turn (Orientation) and when it was taken (DateTimeOriginal) ---- */

struct tiff { const uint8_t *b; size_t n; bool le; };
static unsigned t16(struct tiff *t, size_t o) { return o + 2 > t->n ? 0 : t->le ? t->b[o] | t->b[o + 1] << 8 : t->b[o] << 8 | t->b[o + 1]; }
static uint32_t t32(struct tiff *t, size_t o) {
	if (o + 4 > t->n) return 0;
	return t->le ? (uint32_t)t->b[o] | (uint32_t)t->b[o + 1] << 8 | (uint32_t)t->b[o + 2] << 16 | (uint32_t)t->b[o + 3] << 24
	             : (uint32_t)t->b[o] << 24 | (uint32_t)t->b[o + 1] << 16 | (uint32_t)t->b[o + 2] << 8 | (uint32_t)t->b[o + 3];
}

static time_t exif_time(struct tiff *t, size_t entry) {
	uint32_t count = t32(t, entry + 4), off = t32(t, entry + 8);
	if (count < 19 || off + 19 > t->n) return 0;
	const char *s = (const char *)t->b + off;
	struct tm tm = { 0 };
	if (sscanf(s, "%4d:%2d:%2d %2d:%2d:%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) return 0;
	if (tm.tm_year < 1900 || tm.tm_mon < 1 || tm.tm_mon > 12 || tm.tm_mday < 1) return 0; // ("0000:00:00 00:00:00": not set)
	tm.tm_year -= 1900;
	tm.tm_mon -= 1;
	return timegm(&tm); // (the camera's local time, kept as it reads: only compared with others)
}

// The APP1 Exif block's TIFF data
static void exif_parse(const uint8_t *b, size_t n, struct meta *m) {
	if (n < 14 || memcmp(b, "Exif\0\0", 6)) return;
	struct tiff t = { b + 6, n - 6, b[6] == 'I' };
	uint32_t ifd = t32(&t, 4), sub = 0;
	time_t dt0 = 0, dto = 0, dtd = 0;
	for (int pass = 0; pass < 2 && ifd; pass++) {
		unsigned ne = t16(&t, ifd);
		if (ne > 512) break;
		for (unsigned i = 0; i < ne; i++) {
			size_t e = ifd + 2 + i * 12;
			unsigned tag = t16(&t, e);
			if (pass == 0 && tag == 0x0112) { unsigned o = t16(&t, e + 8); if (o >= 1 && o <= 8) m->orient = (int)o; }
			else if (pass == 0 && tag == 0x8769) sub = t32(&t, e + 8);
			else if (pass == 0 && tag == 0x0132) dt0 = exif_time(&t, e);
			else if (pass == 1 && tag == 0x9003) dto = exif_time(&t, e);
			else if (pass == 1 && tag == 0x9004) dtd = exif_time(&t, e);
		}
		ifd = pass == 0 ? sub : 0;
	}
	time_t d = dto ? dto : dtd ? dtd : dt0;
	if (d) { m->date = d; m->from_exif = true; }
}

// Its EXIF, from the JPEG's markers before the picture starts
bool img_meta(const char *path, struct meta *m) {
	struct stat st;
	memset(m, 0, sizeof *m);
	m->orient = 1;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return false;
	if (fstat(fd, &st) == 0) m->date = st.st_mtime;
	if (is_png(path)) { close(fd); return true; }
	uint8_t hdr[4];
	if (read(fd, hdr, 2) != 2 || hdr[0] != 0xff || hdr[1] != 0xd8) { close(fd); return true; }
	for (int segs = 0; segs < 64; segs++) {
		if (read(fd, hdr, 4) != 4 || hdr[0] != 0xff) break;
		unsigned mk = hdr[1], len = (unsigned)hdr[2] << 8 | hdr[3];
		if (mk == 0xda || mk == 0xd9 || len < 2) break; // the picture itself: no more markers
		if (mk == 0xe1 && len > 8) {
			uint8_t *b = malloc(len - 2);
			if (b && read(fd, b, len - 2) == (ssize_t)(len - 2) && !memcmp(b, "Exif\0\0", 6)) {
				exif_parse(b, len - 2, m);
				free(b);
				break;
			}
			free(b);
			continue;
		}
		if (lseek(fd, len - 2, SEEK_CUR) < 0) break;
	}
	close(fd);
	return true;
}

/* ---- scaling ---- */

// Averaged down to dw x dh (or, where it's smaller, its nearest pixel)
static bool resize(const struct img *s, int dw, int dh, struct img *o) {
	o->w = dw;
	o->h = dh;
	o->px = malloc((size_t)dw * dh * 4);
	if (!o->px) return false;
	int *xs = malloc((size_t)(dw + 1) * sizeof *xs);
	if (!xs) { img_free(o); return false; }
	for (int x = 0; x <= dw; x++) xs[x] = (int)((long long)x * s->w / dw);
	for (int y = 0; y < dh; y++) {
		int y0 = (int)((long long)y * s->h / dh), y1 = (int)((long long)(y + 1) * s->h / dh);
		if (y1 <= y0) y1 = y0 + 1;
		for (int x = 0; x < dw; x++) {
			int x0 = xs[x], x1 = xs[x + 1];
			if (x1 <= x0) x1 = x0 + 1;
			uint32_t r = 0, g = 0, b = 0, n = 0;
			for (int yy = y0; yy < y1 && yy < s->h; yy++) {
				const uint32_t *p = s->px + (size_t)yy * s->w;
				for (int xx = x0; xx < x1 && xx < s->w; xx++) {
					uint32_t v = p[xx];
					r += v >> 16 & 0xff; g += v >> 8 & 0xff; b += v & 0xff; n++;
				}
			}
			o->px[(size_t)y * dw + x] = n ? (r / n) << 16 | (g / n) << 8 | b / n : 0;
		}
	}
	free(xs);
	return true;
}

// Turned as EXIF orientation o says (1 as it is; 2-8 flipped and turned)
static bool orient(struct img *i, int o) {
	if (o <= 1 || o > 8) return true;
	bool swap = o >= 5;
	int w = swap ? i->h : i->w, h = swap ? i->w : i->h;
	uint32_t *d = malloc((size_t)w * h * 4);
	if (!d) return false;
	for (int y = 0; y < i->h; y++)
		for (int x = 0; x < i->w; x++) {
			int nx, ny;
			switch (o) {
			case 2: nx = i->w - 1 - x; ny = y; break;
			case 3: nx = i->w - 1 - x; ny = i->h - 1 - y; break;
			case 4: nx = x; ny = i->h - 1 - y; break;
			case 5: nx = y; ny = x; break;
			case 6: nx = i->h - 1 - y; ny = x; break;
			case 7: nx = i->h - 1 - y; ny = i->w - 1 - x; break;
			default: nx = y; ny = i->w - 1 - x; break; // 8
			}
			d[(size_t)ny * w + nx] = i->px[(size_t)y * i->w + x];
		}
	free(i->px);
	i->px = d;
	i->w = w;
	i->h = h;
	return true;
}

/* ---- JPEG ---- */

struct jerr { struct jpeg_error_mgr pub; jmp_buf jb; };
static void jerr_exit(j_common_ptr c) { longjmp(((struct jerr *)c->err)->jb, 1); }
static void jerr_quiet(j_common_ptr c, int level) {}

// Decoded at the smallest of its DCT's scales that's still at least minw x minh (sensor-wise); and its orientation
static bool jpeg_load(const char *path, int minw, int minh, bool rotated_req, struct img *out, int *orientation) {
	FILE *f = fopen(path, "rbe");
	if (!f) return false;
	struct jpeg_decompress_struct c;
	struct jerr e;
	uint32_t *volatile px = NULL; // (volatile: it's set after setjmp, and freed after a longjmp)
	c.err = jpeg_std_error(&e.pub);
	e.pub.error_exit = jerr_exit;
	e.pub.emit_message = jerr_quiet;
	if (setjmp(e.jb)) {
		jpeg_destroy_decompress(&c);
		fclose(f);
		free(px);
		return false;
	}
	jpeg_create_decompress(&c);
	jpeg_stdio_src(&c, f);
	jpeg_save_markers(&c, JPEG_APP0 + 1, 0xffff);
	jpeg_read_header(&c, TRUE);
	if ((long long)c.image_width * c.image_height > MAX_PIXELS) longjmp(e.jb, 1);
	struct meta m = { .orient = 1 };
	for (jpeg_saved_marker_ptr mk = c.marker_list; mk; mk = mk->next)
		if (mk->marker == JPEG_APP0 + 1) exif_parse(mk->data, mk->data_length, &m);
	*orientation = m.orient;
	// the size wanted, as the sensor saw it
	const bool turned = rotated_req && m.orient >= 5;
	const int ww = turned ? minh : minw, wh = turned ? minw : minh;
	c.scale_num = 1;
	c.scale_denom = 1;
	for (int d = 8; d > 1; d /= 2)
		if ((int)((c.image_width + d - 1) / d) >= ww && (int)((c.image_height + d - 1) / d) >= wh) { c.scale_denom = (unsigned)d; break; }
	c.out_color_space = JCS_EXT_BGRX; // (0xXXRRGGBB in memory, as the screen's)
	c.dct_method = JDCT_IFAST;
	c.do_fancy_upsampling = FALSE;
	jpeg_start_decompress(&c);
	int w = (int)c.output_width, h = (int)c.output_height;
	px = malloc((size_t)w * h * 4);
	if (!px) longjmp(e.jb, 1);
	while (c.output_scanline < c.output_height) {
		JSAMPROW row = (JSAMPROW)(px + (size_t)c.output_scanline * w);
		jpeg_read_scanlines(&c, &row, 1);
	}
	jpeg_finish_decompress(&c);
	jpeg_destroy_decompress(&c);
	fclose(f);
	*out = (struct img){ w, h, px };
	return true;
}

/* ---- PNG: a row at a time, averaged into bins k pixels square ---- */

static void png_err(png_structp p, png_const_charp m) { longjmp(png_jmpbuf(p), 1); }
static void png_warn(png_structp p, png_const_charp m) {}

static bool png_load(const char *path, int minw, int minh, struct img *out) {
	FILE *f = fopen(path, "rbe");
	if (!f) return false;
	png_structp p = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, png_err, png_warn);
	png_infop info = p ? png_create_info_struct(p) : NULL;
	// (volatile: set after setjmp, and freed after a longjmp)
	uint8_t *volatile row = NULL, *volatile whole = NULL;
	uint32_t *volatile acc = NULL, *volatile px = NULL;
	png_bytep *volatile rows = NULL;
	if (!info || setjmp(png_jmpbuf(p))) {
		png_destroy_read_struct(&p, &info, NULL);
		fclose(f);
		free(row); free(whole); free(acc); free(px); free(rows);
		return false;
	}
	png_init_io(p, f);
	png_read_info(p, info);
	int sw = (int)png_get_image_width(p, info), sh = (int)png_get_image_height(p, info);
	if ((long long)sw * sh > MAX_PIXELS) longjmp(png_jmpbuf(p), 1);
	bool interlaced = png_get_interlace_type(p, info) != PNG_INTERLACE_NONE;
	if (interlaced && (long long)sw * sh > 8000000LL) longjmp(png_jmpbuf(p), 1); // (read whole: only a small one)
	png_set_expand(p);
	png_set_strip_16(p);
	png_set_gray_to_rgb(p);
	png_set_add_alpha(p, 0xff, PNG_FILLER_AFTER);
	int passes = png_set_interlace_handling(p);
	png_read_update_info(p, info);
	int k = 1;
	while (sw / (k * 2) >= minw && sh / (k * 2) >= minh) k *= 2;
	int ow = (sw + k - 1) / k, oh = (sh + k - 1) / k;
	px = malloc((size_t)ow * oh * 4);
	acc = calloc((size_t)ow * 4, sizeof *acc);
	row = malloc((size_t)sw * 4);
	if (!px || !acc || !row) longjmp(png_jmpbuf(p), 1);
	if (interlaced) {
		whole = malloc((size_t)sw * sh * 4);
		rows = malloc((size_t)sh * sizeof *rows);
		if (!whole || !rows) longjmp(png_jmpbuf(p), 1);
		for (int y = 0; y < sh; y++) rows[y] = whole + (size_t)y * sw * 4;
		png_read_image(p, rows);
		(void)passes;
	}
	for (int y = 0; y < sh; y++) {
		const uint8_t *r = interlaced ? whole + (size_t)y * sw * 4 : row;
		if (!interlaced) png_read_row(p, row, NULL);
		for (int x = 0; x < sw; x++) {
			const uint8_t *q = r + x * 4;
			uint32_t a = q[3], *s = acc + (x / k) * 4;
			s[0] += q[0] * a / 255; s[1] += q[1] * a / 255; s[2] += q[2] * a / 255; s[3]++; // (on black, where it's see-through)
		}
		if ((y + 1) % k == 0 || y == sh - 1) {
			uint32_t *o = px + (size_t)(y / k) * ow;
			for (int x = 0; x < ow; x++) {
				uint32_t *s = acc + x * 4, n = s[3] ? s[3] : 1;
				o[x] = (s[0] / n) << 16 | (s[1] / n) << 8 | s[2] / n;
			}
			memset(acc, 0, (size_t)ow * 4 * sizeof *acc);
		}
	}
	png_destroy_read_struct(&p, &info, NULL);
	fclose(f);
	free(row); free(whole); free(acc); free(rows);
	*out = (struct img){ ow, oh, px };
	return true;
}

static bool load_at_least(const char *path, int minw, int minh, struct img *out) {
	int o = 1;
	if (is_png(path)) return png_load(path, minw, minh, out);
	if (!jpeg_load(path, minw, minh, true, out, &o)) return false;
	if (!orient(out, o)) { img_free(out); return false; }
	return true;
}

// A JPEG's size as it'll show (turned), without decoding it; a PNG's from its header
static bool dims(const char *path, int *w, int *h) {
	FILE *f = fopen(path, "rbe");
	if (!f) return false;
	bool ok = false;
	if (is_png(path)) {
		uint8_t b[24];
		if (fread(b, 1, 24, f) == 24 && !memcmp(b + 12, "IHDR", 4)) {
			*w = b[16] << 24 | b[17] << 16 | b[18] << 8 | b[19];
			*h = b[20] << 24 | b[21] << 16 | b[22] << 8 | b[23];
			ok = *w > 0 && *h > 0;
		}
		fclose(f);
		return ok;
	}
	struct jpeg_decompress_struct c;
	struct jerr e;
	c.err = jpeg_std_error(&e.pub);
	e.pub.error_exit = jerr_exit;
	e.pub.emit_message = jerr_quiet;
	if (setjmp(e.jb)) { jpeg_destroy_decompress(&c); fclose(f); return false; }
	jpeg_create_decompress(&c);
	jpeg_stdio_src(&c, f);
	jpeg_save_markers(&c, JPEG_APP0 + 1, 0xffff);
	jpeg_read_header(&c, TRUE);
	struct meta m = { .orient = 1 };
	for (jpeg_saved_marker_ptr mk = c.marker_list; mk; mk = mk->next)
		if (mk->marker == JPEG_APP0 + 1) exif_parse(mk->data, mk->data_length, &m);
	*w = (int)c.image_width;
	*h = (int)c.image_height;
	if (m.orient >= 5) { int t = *w; *w = *h; *h = t; }
	jpeg_destroy_decompress(&c);
	fclose(f);
	return *w > 0 && *h > 0;
}

bool img_load_fit(const char *path, int fw, int fh, struct img *out) {
	int w, h;
	if (!dims(path, &w, &h)) return false;
	int tw = w, th = h;
	if (tw > fw || th > fh) { // fitted, keeping its shape
		if ((long long)w * fh > (long long)h * fw) { tw = fw; th = (int)((long long)h * fw / w); }
		else { th = fh; tw = (int)((long long)w * fh / h); }
		if (tw < 1) tw = 1;
		if (th < 1) th = 1;
	}
	struct img big;
	if (!load_at_least(path, tw, th, &big)) return false;
	if (big.w == tw && big.h == th) { *out = big; return true; }
	bool ok = resize(&big, tw, th, out);
	img_free(&big);
	return ok;
}

bool img_load_square(const char *path, int n, struct img *out) {
	int w, h;
	if (!dims(path, &w, &h)) return false;
	// the shorter side to n
	int mw = w <= h ? n : (int)((long long)w * n / h), mh = w <= h ? (int)((long long)h * n / w) : n;
	struct img big;
	if (!load_at_least(path, mw < 1 ? 1 : mw, mh < 1 ? 1 : mh, &big)) return false;
	// its middle square, then n x n
	int s = big.w < big.h ? big.w : big.h;
	struct img sq = { s, s, malloc((size_t)s * s * 4) };
	if (!sq.px) { img_free(&big); return false; }
	int ox = (big.w - s) / 2, oy = (big.h - s) / 2;
	for (int y = 0; y < s; y++) memcpy(sq.px + (size_t)y * s, big.px + (size_t)(y + oy) * big.w + ox, (size_t)s * 4);
	img_free(&big);
	if (s == n) { *out = sq; return true; }
	bool ok = resize(&sq, n, n, out);
	img_free(&sq);
	return ok;
}

/* ---- thumbnails on disk: small JPEGs ---- */

bool jpeg_save(const char *path, const struct img *i, int quality) {
	char tmp[600];
	snprintf(tmp, sizeof tmp, "%s.part", path);
	FILE *f = fopen(tmp, "wbe");
	if (!f) return false;
	struct jpeg_compress_struct c;
	struct jerr e;
	c.err = jpeg_std_error(&e.pub);
	e.pub.error_exit = jerr_exit;
	if (setjmp(e.jb)) { jpeg_destroy_compress(&c); fclose(f); unlink(tmp); return false; }
	jpeg_create_compress(&c);
	jpeg_stdio_dest(&c, f);
	c.image_width = (JDIMENSION)i->w;
	c.image_height = (JDIMENSION)i->h;
	c.input_components = 4;
	c.in_color_space = JCS_EXT_BGRX;
	jpeg_set_defaults(&c);
	jpeg_set_quality(&c, quality, TRUE);
	jpeg_start_compress(&c, TRUE);
	while (c.next_scanline < c.image_height) {
		JSAMPROW row = (JSAMPROW)(i->px + (size_t)c.next_scanline * i->w);
		jpeg_write_scanlines(&c, &row, 1);
	}
	jpeg_finish_compress(&c);
	jpeg_destroy_compress(&c);
	if (fclose(f) != 0) { unlink(tmp); return false; }
	return rename(tmp, path) == 0;
}

bool jpeg_load_plain(const char *path, struct img *out) {
	int o; // (at its full size: a smaller wanted size would decode it at an eighth)
	return jpeg_load(path, 1 << 30, 1 << 30, false, out, &o);
}
