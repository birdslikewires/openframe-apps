// SPDX-License-Identifier: GPL-3.0-or-later
// A station's logo, as Now Playing shows it: a square picture, the logo whole inside it (never
// cut, as a square crop would cut a wide one), on a backdrop it can be seen on, made once and
// kept as a PNG in Radio's folder. Logos come as PNG, JPEG or WebP (decoded with FFmpeg) or SVG
// (drawn with nanosvg), in any shape and size; one too small to look right is turned down.
#define _GNU_SOURCE
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "radio.h"

#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wmisleading-indentation"
#include "nanosvg.h"
#include "nanosvgrast.h"
#pragma GCC diagnostic pop

#define SIDE LOGO_SIDE
#define RASTER_MIN 96 // px: a picture smaller than this (a site's 16 or 32 px icon) would only look blurred
#define RASTER_MAX 2048 // px, a side: bigger is refused before it's decoded (a small file can say it's huge, and would take the memory)

/* ---- decoding: to RGBA ---- */

static uint8_t *decode_raster(const uint8_t *d, size_t n, int *w, int *h) {
	enum AVCodecID id = n > 8 && !memcmp(d, "\x89PNG", 4) ? AV_CODEC_ID_PNG :
		n > 4 && d[0] == 0xff && d[1] == 0xd8 ? AV_CODEC_ID_MJPEG :
		n > 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4) ? AV_CODEC_ID_WEBP : AV_CODEC_ID_NONE;
	const AVCodec *codec = avcodec_find_decoder(id);
	if (!codec || n > INT_MAX) return NULL;
	AVCodecContext *cx = avcodec_alloc_context3(codec);
	AVPacket *pkt = av_packet_alloc();
	AVFrame *f = av_frame_alloc();
	uint8_t *out = NULL;
	if (!cx || !pkt || !f) goto done;
	cx->thread_count = 1;
	cx->max_pixels = (int64_t)RASTER_MAX * RASTER_MAX; // (the decoder refuses more as it reads the size, before making room for it)
	if (avcodec_open2(cx, codec, NULL) < 0 || av_new_packet(pkt, (int)n) < 0) goto done;
	memcpy(pkt->data, d, n);
	if (avcodec_send_packet(cx, pkt) < 0) goto done;
	avcodec_send_packet(cx, NULL); // (that's all: the picture's in it)
	if (avcodec_receive_frame(cx, f) < 0 || f->width < RASTER_MIN || f->height < RASTER_MIN || f->width > RASTER_MAX || f->height > RASTER_MAX) goto done;
	struct SwsContext *s = sws_getContext(f->width, f->height, f->format, f->width, f->height, AV_PIX_FMT_RGBA, SWS_POINT, NULL, NULL, NULL);
	if (!s) goto done;
	out = malloc((size_t)f->width * f->height * 4);
	if (out) {
		uint8_t *dst[4] = { out };
		int ls[4] = { f->width * 4 };
		sws_scale(s, (const uint8_t *const *)f->data, f->linesize, 0, f->height, dst, ls);
		*w = f->width;
		*h = f->height;
	}
	sws_freeContext(s);
done:
	av_frame_free(&f);
	av_packet_free(&pkt);
	avcodec_free_context(&cx);
	return out;
}

// An SVG file: <svg first, after any XML declaration, doctype and comments (not a web page with one inside it)
static bool is_svg(const uint8_t *d, size_t n) {
	size_t i = 0;
	if (n >= 3 && !memcmp(d, "\xef\xbb\xbf", 3)) i = 3; // (a byte-order mark)
	for (;;) {
		while (i < n && (d[i] == ' ' || d[i] == '\t' || d[i] == '\r' || d[i] == '\n')) i++;
		if (i + 4 <= n && !memcmp(d + i, "<svg", 4)) return true;
		const char *end = i + 4 <= n && !memcmp(d + i, "<!--", 4) ? "-->" : i + 2 <= n && (!memcmp(d + i, "<?", 2) || !memcmp(d + i, "<!", 2)) ? ">" : NULL;
		if (!end) return false;
		size_t from = i;
		if (*end == '>' && d[i + 1] == '!') { // a doctype with entities of its own, [ ... ], before its >
			const uint8_t *gt = memchr(d + i, '>', n - i), *br = memchr(d + i, '[', n - i);
			if (br && (!gt || br < gt)) {
				const uint8_t *cb = memchr(br, ']', n - (size_t)(br - d));
				if (!cb) return false;
				from = (size_t)(cb - d);
			}
		}
		const uint8_t *e = memmem(d + from, n - from, end, strlen(end));
		if (!e) return false;
		i = (size_t)(e - d) + strlen(end);
	}
}

// Drawn to fit a box x box square, at its own shape
static uint8_t *render_svg(const uint8_t *d, size_t n, int box, int *w, int *h) {
	char *s = malloc(n + 1);
	if (!s) return NULL;
	memcpy(s, d, n);
	s[n] = 0;
	NSVGimage *im = nsvgParse(s, "px", 96);
	free(s);
	if (!im) return NULL;
	uint8_t *out = NULL;
	if (isfinite(im->width) && isfinite(im->height) && im->width >= 1 && im->height >= 1 && im->width <= 1e5f && im->height <= 1e5f && im->shapes) {
		float sc = box / (im->width > im->height ? im->width : im->height);
		*w = (int)ceilf(im->width * sc);
		*h = (int)ceilf(im->height * sc);
		NSVGrasterizer *r = nsvgCreateRasterizer();
		if (r && (out = calloc((size_t)*w * *h, 4))) nsvgRasterize(r, im, 0, 0, sc, out, *w, *h, *w * 4);
		nsvgDeleteRasterizer(r);
	}
	nsvgDelete(im);
	return out;
}

/* ---- the square ---- */

static int lum(uint32_t r, uint32_t g, uint32_t b) { return (int)((299 * r + 587 * g + 114 * b) / 1000); }

// px (w x h RGBA) into rgb (SIDE x SIDE): on a backdrop, the logo fitted inside a margin, or filling it all if it's an opaque square
static void compose(const uint8_t *px, int w, int h, uint8_t *rgb) {
	size_t np = (size_t)w * h, see_through = 0;
	uint64_t sum[3] = { 0 }, cnt = 0, edge[3] = { 0 }, ecnt = 0;
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			const uint8_t *p = px + ((size_t)y * w + x) * 4;
			if (p[3] < 250) see_through++;
			if (p[3] >= 128) { for (int k = 0; k < 3; k++) sum[k] += p[k]; cnt++; }
			if (x == 0 || y == 0 || x == w - 1 || y == h - 1) { for (int k = 0; k < 3; k++) edge[k] += p[k]; ecnt++; }
		}
	bool clear = see_through > np / 100;
	uint32_t bg[3];
	int inner = SIDE * 80 / 100;
	if (clear) {
		// see-through: a light backdrop, as logos are mostly made for (one that's nearly all white, on the card's dark one)
		int l = cnt ? lum(sum[0] / cnt, sum[1] / cnt, sum[2] / cnt) : 0;
		uint32_t c = l < 200 ? 0xeceef0 : 0x1c242c;
		bg[0] = c >> 16, bg[1] = c >> 8 & 0xff, bg[2] = c & 0xff;
	} else {
		// opaque: its own edge's colour round it, so it looks to carry on; a square fills it
		for (int k = 0; k < 3; k++) bg[k] = (uint32_t)(edge[k] / (ecnt ? ecnt : 1));
		if (w * 10 >= h * 9 && h * 10 >= w * 9) inner = SIDE;
	}
	double sc = (double)inner / (w > h ? w : h);
	int dw = (int)lround(w * sc), dh = (int)lround(h * sc), ox = (SIDE - dw) / 2, oy = (SIDE - dh) / 2;
	if (dw < 1) dw = 1;
	if (dh < 1) dh = 1;
	for (int y = 0; y < SIDE; y++)
		for (int x = 0; x < SIDE; x++) {
			uint8_t *o = rgb + ((size_t)y * SIDE + x) * 3;
			int lx = x - ox, ly = y - oy;
			if (lx < 0 || ly < 0 || lx >= dw || ly >= dh) { for (int k = 0; k < 3; k++) o[k] = (uint8_t)bg[k]; continue; }
			double acc[3] = { 0 }, a = 0, n = 0;
			if (sc < 1) { // smaller: the average of what it covers
				int sx0 = lx * w / dw, sx1 = (lx + 1) * w / dw, sy0 = ly * h / dh, sy1 = (ly + 1) * h / dh;
				if (sx1 <= sx0) sx1 = sx0 + 1;
				if (sy1 <= sy0) sy1 = sy0 + 1;
				for (int sy = sy0; sy < sy1 && sy < h; sy++)
					for (int sx = sx0; sx < sx1 && sx < w; sx++) {
						const uint8_t *p = px + ((size_t)sy * w + sx) * 4;
						for (int k = 0; k < 3; k++) acc[k] += p[k] * p[3];
						a += p[3];
						n++;
					}
			} else { // larger: between the four nearest
				double fx = (lx + 0.5) / sc - 0.5, fy = (ly + 0.5) / sc - 0.5;
				int x0 = (int)floor(fx), y0 = (int)floor(fy);
				double tx = fx - x0, ty = fy - y0;
				for (int j = 0; j < 2; j++)
					for (int i = 0; i < 2; i++) {
						int sx = x0 + i < 0 ? 0 : x0 + i >= w ? w - 1 : x0 + i, sy = y0 + j < 0 ? 0 : y0 + j >= h ? h - 1 : y0 + j;
						double wt = (i ? tx : 1 - tx) * (j ? ty : 1 - ty);
						const uint8_t *p = px + ((size_t)sy * w + sx) * 4;
						for (int k = 0; k < 3; k++) acc[k] += wt * p[k] * p[3];
						a += wt * p[3];
						n += wt;
					}
			}
			for (int k = 0; k < 3; k++) {
				double v = (acc[k] + bg[k] * (255.0 * n - a)) / (255.0 * n);
				o[k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v + 0.5);
			}
		}
}

/* ---- PNG ---- */

static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static bool chunk(FILE *f, const char *type, const uint8_t *d, uint32_t n) {
	uint8_t hd[8];
	be32(hd, n);
	memcpy(hd + 4, type, 4);
	uLong crc = crc32(crc32(0, NULL, 0), (const Bytef *)type, 4);
	if (n) crc = crc32(crc, d, n);
	uint8_t c[4];
	be32(c, (uint32_t)crc);
	return fwrite(hd, 1, 8, f) == 8 && (!n || fwrite(d, 1, n, f) == n) && fwrite(c, 1, 4, f) == 4;
}

static bool write_png(const char *path, const uint8_t *rgb) {
	size_t row = SIDE * 3 + 1, raw_n = row * SIDE;
	uint8_t *raw = malloc(raw_n);
	uLongf zn = compressBound(raw_n);
	uint8_t *z = malloc(zn);
	bool ok = false;
	if (raw && z) {
		for (int y = 0; y < SIDE; y++) { // each row as the difference from the pixel before (PNG's Sub filter): logos' flat colours squeeze well
			uint8_t *r = raw + y * row;
			const uint8_t *s = rgb + (size_t)y * SIDE * 3;
			r[0] = 1;
			for (int i = 0; i < SIDE * 3; i++) r[1 + i] = (uint8_t)(s[i] - (i >= 3 ? s[i - 3] : 0));
		}
		if (compress2(z, &zn, raw, raw_n, 9) == Z_OK) {
			char tmp[320];
			snprintf(tmp, sizeof tmp, "%s.new", path);
			FILE *f = fopen(tmp, "wb");
			if (f) {
				uint8_t ihdr[13] = { 0 };
				be32(ihdr, SIDE);
				be32(ihdr + 4, SIDE);
				ihdr[8] = 8; // bits
				ihdr[9] = 2; // RGB
				ok = fwrite("\x89PNG\r\n\x1a\n", 1, 8, f) == 8 && chunk(f, "IHDR", ihdr, 13) && chunk(f, "IDAT", z, (uint32_t)zn) && chunk(f, "IEND", NULL, 0);
				ok = fclose(f) == 0 && ok && rename(tmp, path) == 0;
				if (!ok) unlink(tmp);
			}
		}
	}
	free(raw);
	free(z);
	return ok;
}

bool logo_make(const uint8_t *d, size_t n, const char *path) {
	int w = 0, h = 0;
	uint8_t *px = is_svg(d, n) ? render_svg(d, n, SIDE * 80 / 100, &w, &h) : decode_raster(d, n, &w, &h);
	if (!px) return false;
	uint8_t *rgb = malloc((size_t)SIDE * SIDE * 3);
	bool ok = false;
	if (rgb) {
		compose(px, w, h, rgb);
		ok = write_png(path, rgb);
	}
	free(rgb);
	free(px);
	return ok;
}

// Our own PNG back (write_png's: SIDE square, RGB, each row Sub-filtered, or unfiltered), each pixel of side x side the average of what it covers
uint32_t *logo_thumb(const char *path, int side) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	uint8_t *d = malloc(1 << 20), *z = NULL, *raw = NULL;
	uint32_t *out = NULL;
	size_t n = d ? fread(d, 1, 1 << 20, f) : 0, zn = 0, row = SIDE * 3 + 1;
	fclose(f);
	if (n < 8 + 25 || memcmp(d, "\x89PNG\r\n\x1a\n", 8)) goto done;
	for (size_t i = 8; i + 12 <= n;) {
		uint32_t len = (uint32_t)d[i] << 24 | d[i + 1] << 16 | d[i + 2] << 8 | d[i + 3];
		const uint8_t *t = d + i + 4, *body = d + i + 8;
		if (len > n - i - 12) goto done;
		if (!memcmp(t, "IHDR", 4) && (len != 13 || memcmp(body, "\0\0\x01\x68\0\0\x01\x68\x08\x02", 10))) goto done; // (360 x 360, 8-bit RGB: ours)
		if (!memcmp(t, "IDAT", 4)) {
			uint8_t *nz = realloc(z, zn + len);
			if (!nz) goto done;
			z = nz;
			memcpy(z + zn, body, len);
			zn += len;
		}
		i += 12 + len;
	}
	uLongf rn = row * SIDE;
	if (!z || !(raw = malloc(rn)) || uncompress(raw, &rn, z, zn) != Z_OK || rn != row * SIDE) goto done;
	for (int y = 0; y < SIDE; y++) {
		uint8_t *r = raw + y * row;
		if (r[0] == 1) for (int i = 3; i < SIDE * 3; i++) r[1 + i] = (uint8_t)(r[1 + i] + r[1 + i - 3]);
		else if (r[0] != 0) goto done;
	}
	if (!(out = malloc((size_t)side * side * 4))) goto done;
	for (int y = 0; y < side; y++)
		for (int x = 0; x < side; x++) {
			int sx0 = x * SIDE / side, sx1 = (x + 1) * SIDE / side, sy0 = y * SIDE / side, sy1 = (y + 1) * SIDE / side;
			uint32_t acc[3] = { 0 }, cnt = 0;
			for (int sy = sy0; sy < sy1; sy++)
				for (int sx = sx0; sx < sx1; sx++) {
					const uint8_t *p = raw + sy * row + 1 + sx * 3;
					acc[0] += p[0], acc[1] += p[1], acc[2] += p[2], cnt++;
				}
			if (!cnt) cnt = 1;
			out[y * side + x] = (acc[0] / cnt) << 16 | (acc[1] / cnt) << 8 | acc[2] / cnt;
		}
done:
	free(d);
	free(z);
	free(raw);
	return out;
}

// The country this OpenFrame's in, as its time zone says (zone.tab), or "" if it doesn't (UTC, say)
void tz_country(char cc[3]) {
	cc[0] = 0;
	char link[256];
	ssize_t r = readlink("/etc/localtime", link, sizeof link - 1);
	if (r <= 0) return;
	link[r] = 0;
	const char *z = strstr(link, "zoneinfo/");
	if (!z) return;
	z += 9;
	FILE *f = fopen("/usr/share/zoneinfo/zone.tab", "r");
	if (!f) return;
	char line[256];
	while (fgets(line, sizeof line, f)) {
		if (line[0] == '#') continue;
		char *c = strtok(line, "\t"), *coord = strtok(NULL, "\t"), *tz = strtok(NULL, "\t\n");
		if (c && coord && tz && !strcmp(tz, z) && strlen(c) == 2) { memcpy(cc, c, 3); break; }
	}
	fclose(f);
}
