// SPDX-License-Identifier: GPL-3.0-or-later
// Photos: drawing into the frame, in software. Boxes with Sprite's corners, pictures, the
// slideshow's crossfade, and text in Montserrat Medium (the interface's own typeface) with
// Lucide's glyphs for icons, through FreeType, each glyph rendered once and kept.
#include <ft2build.h>
#include FT_FREETYPE_H
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "photos.h"
#include "icons.h"

void img_free(struct img *i) {
	free(i->px);
	i->px = NULL;
	i->w = i->h = 0;
}

void fill(uint32_t *fb, int x, int y, int w, int h, uint32_t c) {
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > W) w = W - x;
	if (y + h > H) h = H - y;
	if (w <= 0 || h <= 0) return;
	for (int r = 0; r < h; r++) {
		uint32_t *p = fb + (y + r) * W + x;
		for (int i = 0; i < w; i++) p[i] = c;
	}
}

static inline uint32_t mix(uint32_t d, uint32_t s, unsigned a) { // s over d at a/255
	if (a >= 255) return s;
	if (!a) return d;
	unsigned t = a + (a >> 7); // 0-256
	uint32_t rb = (((d & 0xff00ff) * (256 - t) + (s & 0xff00ff) * t) >> 8) & 0xff00ff;
	uint32_t g = (((d & 0x00ff00) * (256 - t) + (s & 0x00ff00) * t) >> 8) & 0x00ff00;
	return rb | g;
}

// A box with rounded corners (radius r), anti-aliased, at alpha over what's there
void fill_round(uint32_t *fb, int x, int y, int w, int h, int r, uint32_t c, int alpha) {
	if (r * 2 > w) r = w / 2;
	if (r * 2 > h) r = h / 2;
	for (int j = 0; j < h; j++) {
		int sy = y + j;
		if (sy < 0 || sy >= H) continue;
		for (int i = 0; i < w; i++) {
			int sx = x + i;
			if (sx < 0 || sx >= W) continue;
			unsigned a = (unsigned)alpha;
			// in a corner: coverage from the distance to its centre
			double cx = i < r ? r - 0.5 : i >= w - r ? w - r - 0.5 : -1;
			double cy = j < r ? r - 0.5 : j >= h - r ? h - r - 0.5 : -1;
			if (cx >= 0 && cy >= 0) {
				double d = hypot(i - cx, j - cy) - (r - 0.5);
				if (d >= 0.5) continue;
				if (d > -0.5) a = (unsigned)(alpha * (0.5 - d));
			}
			fb[sy * W + sx] = mix(fb[sy * W + sx], c, a);
		}
	}
}

void blit(uint32_t *fb, const struct img *s, int x, int y, int clip_y0, int clip_y1) {
	if (!s || !s->px) return;
	if (clip_y0 < 0) clip_y0 = 0;
	if (clip_y1 > H) clip_y1 = H;
	int x0 = x < 0 ? -x : 0, x1 = x + s->w > W ? W - x : s->w;
	if (x1 <= x0) return;
	for (int r = 0; r < s->h; r++) {
		int sy = y + r;
		if (sy < clip_y0 || sy >= clip_y1) continue;
		memcpy(fb + sy * W + x + x0, s->px + r * s->w + x0, (size_t)(x1 - x0) * 4);
	}
}

// The slideshow's crossfade: two full-screen pictures, b over a at t/256, two channels at a time
void blit_fade(uint32_t *fb, const struct img *a, const struct img *b, int t) {
	const uint32_t *pa = a && a->px ? a->px : NULL, *pb = b && b->px ? b->px : NULL;
	if (t < 0) t = 0;
	if (t > 256) t = 256;
	uint32_t ta = (uint32_t)(256 - t), tb = (uint32_t)t;
	for (int i = 0; i < W * FULL_H; i++) {
		uint32_t x = pa ? pa[i] : 0, y = pb ? pb[i] : 0;
		uint32_t rb = (((x & 0xff00ff) * ta + (y & 0xff00ff) * tb) >> 8) & 0xff00ff;
		uint32_t g = (((x & 0x00ff00) * ta + (y & 0x00ff00) * tb) >> 8) & 0x00ff00;
		fb[i] = rb | g;
	}
}

/* ---- text ---- */

static FT_Library ft;
static FT_Face faces[N_FONTS];
static const int sizes[N_FONTS] = { 14, 16, 20, 28, 24, 40 };
static int asc[N_FONTS], desc[N_FONTS];

struct glyph {
	uint32_t cp;
	int font;
	int w, h, left, top, adv;
	uint8_t *bm;
	struct glyph *next;
};
#define GH 1024
static struct glyph *gtab[GH];
static int n_glyphs;

int draw_init(const char *sharedir) {
	char path[512];
	if (FT_Init_FreeType(&ft)) return -1;
	for (int f = 0; f < N_FONTS; f++) {
		snprintf(path, sizeof path, "%s/%s", sharedir, f >= ICON24 ? "lucide.ttf" : "Montserrat-Medium.ttf");
		if (FT_New_Face(ft, path, 0, &faces[f]) || FT_Set_Pixel_Sizes(faces[f], 0, sizes[f])) {
			fprintf(stderr, "photos: can't load %s\n", path);
			return -1;
		}
		asc[f] = (int)(faces[f]->size->metrics.ascender >> 6);
		desc[f] = (int)(faces[f]->size->metrics.descender >> 6);
	}
	return 0;
}

static struct glyph *glyph(int font, uint32_t cp) {
	unsigned hsh = (cp * 31u + (unsigned)font) % GH;
	for (struct glyph *g = gtab[hsh]; g; g = g->next)
		if (g->cp == cp && g->font == font) return g;
	if (n_glyphs > 6000) return NULL; // (a name in some script with thousands of them: drawn as far as it goes)
	FT_Face fc = faces[font];
	if (FT_Load_Char(fc, cp, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT)) return NULL;
	FT_GlyphSlot s = fc->glyph;
	struct glyph *g = calloc(1, sizeof *g);
	if (!g) return NULL;
	g->cp = cp;
	g->font = font;
	g->w = (int)s->bitmap.width;
	g->h = (int)s->bitmap.rows;
	g->left = s->bitmap_left;
	g->top = s->bitmap_top;
	g->adv = (int)((s->advance.x + 32) >> 6);
	if (g->w && g->h) {
		g->bm = malloc((size_t)g->w * g->h);
		if (!g->bm) { free(g); return NULL; }
		for (int r = 0; r < g->h; r++) memcpy(g->bm + r * g->w, s->bitmap.buffer + r * s->bitmap.pitch, (size_t)g->w);
	}
	g->next = gtab[hsh];
	gtab[hsh] = g;
	n_glyphs++;
	return g;
}

static uint32_t utf8_next(const char **p) {
	const unsigned char *s = (const unsigned char *)*p;
	uint32_t c = *s;
	int n = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : -1;
	if (n < 0) { (*p)++; return 0xfffd; }
	if (n) c &= 0x3f >> n;
	for (int i = 1; i <= n; i++) {
		if ((s[i] & 0xc0) != 0x80) { *p += i; return 0xfffd; }
		c = c << 6 | (s[i] & 0x3f);
	}
	*p += n + 1;
	return c;
}

static int glyph_adv(int font, uint32_t cp) {
	struct glyph *g = glyph(font, cp);
	return g ? g->adv : 0;
}

int text_width(int font, const char *s) {
	int w = 0;
	while (*s) w += glyph_adv(font, utf8_next(&s));
	return w;
}

static void draw_glyph(uint32_t *fb, struct glyph *g, int x, int base, uint32_t c, int clip_y0, int clip_y1) {
	if (!g || !g->bm) return;
	if (clip_y0 < 0) clip_y0 = 0;
	if (clip_y1 > H) clip_y1 = H;
	for (int r = 0; r < g->h; r++) {
		int sy = base - g->top + r;
		if (sy < clip_y0 || sy >= clip_y1) continue;
		for (int i = 0; i < g->w; i++) {
			int sx = x + g->left + i;
			if (sx < 0 || sx >= W) continue;
			unsigned a = g->bm[r * g->w + i];
			if (a) fb[sy * W + sx] = mix(fb[sy * W + sx], c, a);
		}
	}
}

int text(uint32_t *fb, int font, const char *s, int x, int cy, uint32_t c, int max_w, int clip_y0, int clip_y1) {
	int base = cy + (asc[font] + desc[font]) / 2;
	int full = text_width(font, s);
	int dots = max_w > 0 && full > max_w ? 3 * glyph_adv(font, '.') : 0;
	int x0 = x;
	while (*s) {
		const char *was = s;
		uint32_t cp = utf8_next(&s);
		struct glyph *g = glyph(font, cp);
		if (!g) continue;
		if (dots && x - x0 + g->adv > max_w - dots) { s = was; break; }
		if (fb) draw_glyph(fb, g, x, base, c, clip_y0, clip_y1);
		x += g->adv;
	}
	if (dots)
		for (int i = 0; i < 3; i++) {
			struct glyph *g = glyph(font, '.');
			if (fb && g) draw_glyph(fb, g, x, base, c, clip_y0, clip_y1);
			x += g ? g->adv : 0;
		}
	return x - x0;
}

int text_right(uint32_t *fb, int font, const char *s, int right, int cy, uint32_t c) {
	int w = text_width(font, s);
	return text(fb, font, s, right - w, cy, c, 0, 0, H);
}

static bool wrap_centred;
int text_wrap(uint32_t *fb, int font, const char *s, int x, int cy, int w, int lh, uint32_t c, bool draw) {
	char line[512];
	int lines = 0;
	while (*s) {
		// as many words as fit
		const char *p = s, *brk = NULL;
		int lw = 0;
		while (*p && *p != '\n') {
			const char *q = p;
			uint32_t cp = utf8_next(&q);
			int a = glyph_adv(font, cp);
			if (lw + a > w && brk) break;
			if (cp == ' ') brk = p;
			lw += a;
			p = q;
		}
		const char *end = *p && *p != '\n' && brk ? brk : p;
		size_t n = (size_t)(end - s) < sizeof line - 1 ? (size_t)(end - s) : sizeof line - 1;
		memcpy(line, s, n);
		line[n] = 0;
		if (draw && fb) text(fb, font, line, wrap_centred ? x + (w - text_width(font, line)) / 2 : x, cy + lines * lh, c, 0, 0, H);
		lines++;
		s = end;
		while (*s == ' ' || *s == '\n') s++;
	}
	return lines;
}

// The same, each line centred in w
int text_wrap_centred(uint32_t *fb, int font, const char *s, int x, int cy, int w, int lh, uint32_t c) {
	wrap_centred = true;
	int n = text_wrap(fb, font, s, x, cy, w, lh, c, true);
	wrap_centred = false;
	return n;
}

uint32_t icon_cp(const char *name) {
	for (size_t i = 0; i < sizeof icons / sizeof icons[0]; i++)
		if (!strcmp(icons[i].name, name)) return icons[i].cp;
	return 0;
}
