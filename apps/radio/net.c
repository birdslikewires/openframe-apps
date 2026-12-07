// SPDX-License-Identifier: GPL-3.0-or-later
// Radio: what's on the network. An HDHomeRun, found as SiliconDust's own apps find one: a
// broadcast to UDP port 65001 (libhdhomerun's discovery request), which each answers with its
// address, ID and lineup's address; then its lineup.json, whose radio channels are those with
// sound and no picture. And Radio Browser (www.radio-browser.info), the free, open directory of
// internet radio stations, searched by name over HTTPS. Both read through FFmpeg's HTTP, which
// the player has anyway, with a small JSON reader of our own for their arrays of objects.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <libavformat/avio.h>
#include <libavutil/dict.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "radio.h"

/* ---- HTTP ---- */

char *http_get(const char *url, size_t max, int timeout_ms) {
	AVIOContext *io = NULL;
	AVDictionary *o = NULL;
	char t[32];
	snprintf(t, sizeof t, "%d", timeout_ms * 1000);
	av_dict_set(&o, "rw_timeout", t, 0);
	av_dict_set(&o, "user_agent", "OpenFrame Radio", 0);
	av_dict_set(&o, "tls_verify", "1", 0); // (FFmpeg checks certificates only when asked; GnuTLS uses the system's authorities)
	int r = avio_open2(&io, url, AVIO_FLAG_READ, NULL, &o);
	av_dict_free(&o);
	if (r < 0) return NULL;
	size_t cap = 65536, n = 0;
	char *buf = malloc(cap + 1);
	while (buf) {
		if (n == cap) {
			if (cap >= max) break;
			cap = cap * 2 > max ? max : cap * 2;
			char *nb = realloc(buf, cap + 1);
			if (!nb) { free(buf); buf = NULL; break; }
			buf = nb;
		}
		int got = avio_read(io, (unsigned char *)buf + n, (int)(cap - n));
		if (got <= 0) break;
		n += (size_t)got;
	}
	avio_closep(&io);
	if (buf) buf[n] = 0;
	return buf;
}

/* ---- JSON: an array of objects, their strings and numbers (nested values skipped) ---- */

static const char *ws(const char *p) { while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++; return p; }

// A string at p (after its opening quote) into out, as UTF-8; returns what follows its closing quote, or NULL
static const char *jstring(const char *p, char *out, size_t n) {
	size_t o = 0;
	while (*p && *p != '"') {
		unsigned c = (unsigned char)*p++;
		if (c == '\\') {
			char e = *p++;
			if (!e) return NULL;
			switch (e) {
			case 'n': c = '\n'; break;
			case 't': c = '\t'; break;
			case 'r': case 'b': case 'f': c = ' '; break;
			case 'u': {
				unsigned v = 0;
				for (int i = 0; i < 4; i++) {
					char h = *p++;
					v = v << 4 | (unsigned)(h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : 0);
					if (!h) return NULL;
				}
				if (v >= 0xd800 && v < 0xdc00 && p[0] == '\\' && p[1] == 'u') { // a surrogate pair
					unsigned lo = 0;
					for (int i = 2; i < 6; i++) { char h = p[i]; lo = lo << 4 | (unsigned)(h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : 0); }
					if (lo >= 0xdc00 && lo < 0xe000) { v = 0x10000 + ((v - 0xd800) << 10) + (lo - 0xdc00); p += 6; }
				}
				if (v >= 0xd800 && v < 0xe000) v = 0xfffd;
				char u[4];
				int k = v < 0x80 ? (u[0] = (char)v, 1) : v < 0x800 ? (u[0] = (char)(0xc0 | v >> 6), u[1] = (char)(0x80 | (v & 0x3f)), 2) :
					v < 0x10000 ? (u[0] = (char)(0xe0 | v >> 12), u[1] = (char)(0x80 | (v >> 6 & 0x3f)), u[2] = (char)(0x80 | (v & 0x3f)), 3) :
					(u[0] = (char)(0xf0 | v >> 18), u[1] = (char)(0x80 | (v >> 12 & 0x3f)), u[2] = (char)(0x80 | (v >> 6 & 0x3f)), u[3] = (char)(0x80 | (v & 0x3f)), 4);
				for (int i = 0; i < k; i++) if (o + 1 < n) out[o++] = u[i];
				continue;
			}
			default: c = (unsigned char)e;
			}
		}
		if (c < 0x20) c = ' ';
		if (o + 1 < n) out[o++] = (char)c;
	}
	if (n) out[o < n ? o : n - 1] = 0;
	return *p == '"' ? p + 1 : NULL;
}

// Past a value of any kind (for those we don't read: objects, arrays)
static const char *skip(const char *p) {
	p = ws(p);
	if (*p == '"') { static char sink[8]; return jstring(p + 1, sink, sizeof sink); }
	if (*p == '{' || *p == '[') {
		int depth = 0;
		while (*p) {
			if (*p == '"') { static char sink[8]; p = jstring(p + 1, sink, sizeof sink); if (!p) return NULL; continue; }
			if (*p == '{' || *p == '[') depth++;
			else if (*p == '}' || *p == ']') { if (--depth == 0) return p + 1; }
			p++;
		}
		return NULL;
	}
	while (*p && *p != ',' && *p != '}' && *p != ']') p++;
	return p;
}

void json_array_walk(const char *js, void (*each)(const char *k, const char *v, void *ctx), void *ctx) {
	static char k[64], v[1024];
	const char *p = ws(js);
	if (*p++ != '[') return;
	for (;;) {
		p = ws(p);
		if (*p == ']' || !*p) return;
		if (*p == ',') { p++; continue; }
		if (*p != '{') { if (!(p = skip(p))) return; continue; }
		p++;
		for (;;) {
			p = ws(p);
			if (*p == ',') { p++; continue; }
			if (*p == '}') { p++; break; }
			if (*p != '"' || !(p = jstring(p + 1, k, sizeof k))) return;
			p = ws(p);
			if (*p++ != ':') return;
			p = ws(p);
			if (*p == '"') {
				if (!(p = jstring(p + 1, v, sizeof v))) return;
				each(k, v, ctx);
			} else if (*p == '{' || *p == '[') {
				if (!(p = skip(p))) return;
			} else { // a number, true, false or null, as written
				size_t n = 0;
				while (*p && *p != ',' && *p != '}' && *p != ' ' && *p != '\n' && n + 1 < sizeof v) v[n++] = *p++;
				v[n] = 0;
				each(k, v, ctx);
			}
		}
		each(NULL, NULL, ctx);
	}
}

/* ---- the HDHomeRun ---- */

static uint32_t crc32_le(const uint8_t *p, size_t n) {
	uint32_t c = 0xffffffff;
	for (size_t i = 0; i < n; i++) {
		c ^= p[i];
		for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xedb88320 : c >> 1;
	}
	return ~c;
}

struct lineup_ctx { struct tuner *t; struct tuner_channel cur; bool audio, video; int cap; };

static void lineup_each(const char *k, const char *v, void *vc) {
	struct lineup_ctx *c = vc;
	if (!k) { // an object's end: a radio channel if it has sound and no picture
		if (c->audio && !c->video && c->cur.number[0] && c->cur.name[0]) {
			if (c->t->n == c->cap) {
				int cap = c->cap ? c->cap * 2 : 64;
				struct tuner_channel *nc = realloc(c->t->ch, (size_t)cap * sizeof *nc);
				if (nc) { c->t->ch = nc; c->cap = cap; }
			}
			if (c->t->n < c->cap) c->t->ch[c->t->n++] = c->cur;
		}
		memset(&c->cur, 0, sizeof c->cur);
		c->audio = c->video = false;
		return;
	}
	if (!strcmp(k, "GuideNumber")) snprintf(c->cur.number, sizeof c->cur.number, "%s", v);
	else if (!strcmp(k, "GuideName")) snprintf(c->cur.name, sizeof c->cur.name, "%s", v);
	else if (!strcmp(k, "AudioCodec")) c->audio = true;
	else if (!strcmp(k, "VideoCodec")) c->video = true;
}

bool tuner_discover(struct tuner *t) {
	tuner_free(t);
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0) return false;
	int on = 1;
	setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof on);
	// the request: device type and ID both any (0xffffffff), then its CRC-32, least significant byte first
	uint8_t pkt[64] = { 0x00, 0x02, 0x00, 12, 0x01, 4, 0xff, 0xff, 0xff, 0xff, 0x02, 4, 0xff, 0xff, 0xff, 0xff };
	uint32_t crc = crc32_le(pkt, 16);
	pkt[16] = (uint8_t)crc; pkt[17] = (uint8_t)(crc >> 8); pkt[18] = (uint8_t)(crc >> 16); pkt[19] = (uint8_t)(crc >> 24);
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(65001), .sin_addr.s_addr = htonl(INADDR_BROADCAST) };
	char base[96] = "", id[16] = "";
	for (int tries = 0; tries < 2 && !base[0]; tries++) {
		sendto(s, pkt, 20, 0, (struct sockaddr *)&to, sizeof to);
		uint64_t until = now_ms() + 600;
		while (!base[0]) {
			int left = (int)(until - now_ms());
			struct pollfd p = { s, POLLIN, 0 };
			if (left <= 0 || poll(&p, 1, left) <= 0) break;
			uint8_t r[1500];
			struct sockaddr_in from;
			socklen_t fl = sizeof from;
			ssize_t n = recvfrom(s, r, sizeof r, 0, (struct sockaddr *)&from, &fl);
			if (n < 8 || r[0] != 0x00 || r[1] != 0x03) continue;
			size_t len = (size_t)(r[2] << 8 | r[3]);
			if (len + 8 > (size_t)n) continue;
			uint32_t want = crc32_le(r, 4 + len), got = (uint32_t)r[4 + len] | (uint32_t)r[5 + len] << 8 | (uint32_t)r[6 + len] << 16 | (uint32_t)r[7 + len] << 24;
			if (want != got) continue;
			bool is_tuner = false;
			char b[96] = "";
			for (size_t i = 4; i + 2 <= 4 + len;) {
				uint8_t tag = r[i++];
				size_t l = r[i++];
				if (l & 0x80) { if (i >= 4 + len) break; l = (l & 0x7f) | (size_t)r[i++] << 7; }
				if (i + l > 4 + len) break;
				if (tag == 0x01 && l == 4 && r[i + 3] == 1) is_tuner = true;
				else if (tag == 0x02 && l == 4) snprintf(id, sizeof id, "%02X%02X%02X%02X", r[i], r[i + 1], r[i + 2], r[i + 3]);
				else if (tag == 0x2a && l < sizeof b) { memcpy(b, r + i, l); b[l] = 0; }
				i += l;
			}
			if (!is_tuner) continue;
			// its base URL, or its address if it's too old to give one
			if (!strncmp(b, "http://", 7)) snprintf(base, sizeof base, "%s", b);
			else snprintf(base, sizeof base, "http://%s", inet_ntoa(from.sin_addr));
			size_t bl = strlen(base);
			if (bl > 3 && !strcmp(base + bl - 3, ":80")) base[bl - 3] = 0; // (as a person would write it)
		}
	}
	close(s);
	if (!base[0]) return false;
	snprintf(t->base, sizeof t->base, "%s", base);
	snprintf(t->id, sizeof t->id, "%s", id);
	char u[160];
	snprintf(u, sizeof u, "%s/discover.json", base);
	char *d = http_get(u, 65536, 3000);
	if (d) { // its name, from the one object: "FriendlyName":"..."
		char *p = strstr(d, "\"FriendlyName\"");
		if (p && (p = strchr(p + 14, '"'))) jstring(p + 1, t->model, sizeof t->model);
		free(d);
	}
	if (!t->model[0]) snprintf(t->model, sizeof t->model, "HDHomeRun");
	snprintf(u, sizeof u, "%s/lineup.json", base);
	char *js = http_get(u, 4 << 20, 5000);
	if (!js) return false;
	struct lineup_ctx c = { .t = t };
	json_array_walk(js, lineup_each, &c);
	free(js);
	t->found = true;
	return true;
}

void tuner_free(struct tuner *t) {
	free(t->ch);
	memset(t, 0, sizeof *t);
}

/* ---- Radio Browser ---- */

#define DIRECTORY "https://all.api.radio-browser.info"

struct search_ctx { struct found_station *out; int n, max; struct found_station cur; char codec[16]; int bitrate; char country[64]; };

static void search_each(const char *k, const char *v, void *vc) {
	struct search_ctx *c = vc;
	if (!k) {
		if (c->cur.name[0] && c->cur.url[0] && c->n < c->max) {
			// where it's from and what it sends, as the list shows them: "United Kingdom · MP3 128k"
			char what[48] = "";
			if (c->codec[0] && strcasecmp(c->codec, "UNKNOWN")) snprintf(what, sizeof what, c->bitrate > 0 ? "%s %dk" : "%s", c->codec, c->bitrate);
			snprintf(c->cur.where, sizeof c->cur.where, "%s%s%s", c->country, c->country[0] && what[0] ? "  \xc2\xb7  " : "", what);
			c->out[c->n++] = c->cur;
		}
		memset(&c->cur, 0, sizeof c->cur);
		c->codec[0] = c->country[0] = 0;
		c->bitrate = 0;
		return;
	}
	if (!strcmp(k, "name")) {
		// (trimmed: some names come with spaces round them)
		while (*v == ' ' || *v == '\t') v++;
		snprintf(c->cur.name, sizeof c->cur.name, "%s", v);
		size_t n = strlen(c->cur.name);
		while (n && c->cur.name[n - 1] == ' ') c->cur.name[--n] = 0;
	} else if (!strcmp(k, "url_resolved")) snprintf(c->cur.url, sizeof c->cur.url, "%s", v);
	else if (!strcmp(k, "stationuuid")) snprintf(c->cur.uuid, sizeof c->cur.uuid, "%s", v);
	else if (!strcmp(k, "codec")) snprintf(c->codec, sizeof c->codec, "%s", v);
	else if (!strcmp(k, "bitrate")) c->bitrate = atoi(v);
	else if (!strcmp(k, "country")) {
		// as people say them: the directory has the formal names, some long ("The United Kingdom Of Great Britain And Northern Ireland")
		static const char *const short_names[][2] = {
			{ "United Kingdom Of Great Britain And Northern Ireland", "United Kingdom" }, { "United States Of America", "United States" },
			{ "Russian Federation", "Russia" }, { "Republic Of Korea", "South Korea" }, { "Islamic Republic Of Iran", "Iran" },
			{ "Plurinational State Of Bolivia", "Bolivia" }, { "Bolivarian Republic Of Venezuela", "Venezuela" }, { "Viet Nam", "Vietnam" },
			{ "Republic Of Moldova", "Moldova" }, { "Syrian Arab Republic", "Syria" }, { "United Republic Of Tanzania", "Tanzania" },
		};
		if (!strncmp(v, "The ", 4)) v += 4;
		for (size_t i = 0; i < sizeof short_names / sizeof short_names[0]; i++)
			if (!strcasecmp(v, short_names[i][0])) { v = short_names[i][1]; break; }
		snprintf(c->country, sizeof c->country, "%s", v);
	}
}

static void url_escape(const char *s, char *out, size_t n) {
	size_t o = 0;
	for (; *s && o + 4 < n; s++) {
		unsigned char ch = (unsigned char)*s;
		if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.') out[o++] = (char)ch;
		else o += (size_t)snprintf(out + o, n - o, "%%%02X", ch);
	}
	out[o] = 0;
}

int directory_search(const char *q, struct found_station **out, int max) {
	char e[256], u[512];
	url_escape(q, e, sizeof e);
	snprintf(u, sizeof u, DIRECTORY "/json/stations/search?name=%s&hidebroken=true&order=clickcount&reverse=true&limit=%d", e, max);
	char *js = http_get(u, 4 << 20, 8000);
	if (!js) return -1;
	struct search_ctx c = { .out = calloc((size_t)max, sizeof **out), .max = max };
	if (!c.out) { free(js); return -1; }
	json_array_walk(js, search_each, &c);
	free(js);
	*out = c.out;
	return c.n;
}

void directory_clicked(const char *uuid) {
	if (!uuid[0]) return;
	char u[160];
	snprintf(u, sizeof u, DIRECTORY "/json/url/%s", uuid);
	free(http_get(u, 16384, 4000));
}
