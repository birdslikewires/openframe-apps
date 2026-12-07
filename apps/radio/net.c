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
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include "radio.h"

/* ---- HTTP ---- */

// (n: its length; too: set if there was more than max, which is then all that's there)
static char *get(const char *url, size_t max, int timeout_ms, size_t *len, bool *too) {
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
			if (cap >= max) { uint8_t one; *too = avio_read(io, &one, 1) > 0; break; }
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
	*len = n;
	return buf;
}

char *http_get(const char *url, size_t max, int timeout_ms) {
	size_t n;
	bool too = false;
	return get(url, max, timeout_ms, &n, &too);
}

uint8_t *http_get_bin(const char *url, size_t max, int timeout_ms, size_t *n) {
	bool too = false;
	char *b = get(url, max, timeout_ms, n, &too);
	if (b && (too || !*n)) { free(b); b = NULL; }
	return (uint8_t *)b;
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
					bool whole = true; // (its four digits, not the string's end part way through them)
					for (int i = 2; i < 6 && whole; i++) { char h = p[i]; if (!h) whole = false; lo = lo << 4 | (unsigned)(h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : 0); }
					if (whole && lo >= 0xdc00 && lo < 0xe000) { v = 0x10000 + ((v - 0xd800) << 10) + (lo - 0xdc00); p += 6; }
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
	char k[64], v[1024]; // (each call its own: the tuner's, the logos' and search's threads read at once)
	const char *p = ws(js);
	if (*p++ != '[') return;
	for (;;) {
		p = ws(p);
		if (*p == ']' || !*p) return;
		if (*p == ',') { p++; continue; }
		if (*p != '{') { const char *q = skip(p); if (!q) return; p = q == p ? p + 1 : q; continue; } // (past it, a stray } or ] too, which skip leaves where it is)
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

// A web address (http or https): all a directory's entry may send us to, never a file here, say
static bool web_address(const char *v) { return !strncasecmp(v, "http://", 7) || !strncasecmp(v, "https://", 8); }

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
	} else if (!strcmp(k, "url_resolved") && web_address(v)) snprintf(c->cur.url, sizeof c->cur.url, "%s", v);
	else if (!strcmp(k, "stationuuid")) snprintf(c->cur.uuid, sizeof c->cur.uuid, "%s", v);
	else if (!strcmp(k, "favicon") && web_address(v)) snprintf(c->cur.logo, sizeof c->cur.logo, "%s", v);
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

/* ---- logos: where a station's might be, best first ---- */

// The BBC's own, for its stations as a UK tuner names them: a square SVG for each network, local stations too, at an address made from its name ("BBC Merseyside": bbc_radio_merseyside)
static bool bbc_logo(const char *name, char *out, size_t n) {
	static const char *const known[][2] = {
		{ "BBC Radio 1", "bbc_radio_one" }, { "BBC R1X", "bbc_1xtra" }, { "BBC Radio 1Xtra", "bbc_1xtra" }, { "BBC 1Xtra", "bbc_1xtra" },
		{ "BBC Radio 2", "bbc_radio_two" }, { "BBC Radio 3", "bbc_radio_three" }, { "BBC Radio 4", "bbc_radio_four" },
		{ "BBC Radio 4 Ex", "bbc_radio_four_extra" }, { "BBC Radio 4 Extra", "bbc_radio_four_extra" },
		{ "BBC R5L", "bbc_radio_five_live" }, { "BBC Radio 5 Live", "bbc_radio_five_live" },
		{ "BBC R5SX", "bbc_radio_five_live_sports_extra" }, { "BBC Radio 5 Sports Extra", "bbc_radio_five_live_sports_extra" },
		{ "BBC 6 Music", "bbc_6music" }, { "BBC Radio 6 Music", "bbc_6music" },
		{ "BBC Asian Net.", "bbc_asian_network" }, { "BBC Asian Network", "bbc_asian_network" },
		{ "BBC World Sv.", "bbc_world_service" }, { "BBC World Service", "bbc_world_service" },
	};
	char id[96] = "";
	for (size_t i = 0; i < sizeof known / sizeof known[0] && !id[0]; i++)
		if (!strcasecmp(name, known[i][0])) snprintf(id, sizeof id, "%s", known[i][1]);
	if (!id[0]) { // a local station: "BBC <place>" or "BBC Radio <place>", letters and spaces only
		const char *p = !strncasecmp(name, "BBC Radio ", 10) ? name + 10 : !strncasecmp(name, "BBC ", 4) ? name + 4 : NULL;
		if (!p || !*p) return false;
		size_t o = (size_t)snprintf(id, sizeof id, "bbc_radio_");
		for (; *p && o + 1 < sizeof id; p++) {
			if (*p >= 'A' && *p <= 'Z') id[o++] = (char)(*p - 'A' + 'a');
			else if ((*p >= 'a' && *p <= 'z')) id[o++] = *p;
			else if (*p == ' ') id[o++] = '_';
			else return false;
		}
		id[o] = 0;
	}
	snprintf(out, n, "https://sounds.files.bbci.co.uk/3.7.0/networks/%s/colour_default.svg", id);
	return true;
}

struct logo_ctx { const char *name; char (*out)[512]; int n, max; char cur_name[160], cur_logo[512]; };

// A directory entry that is the station: its name exactly, or with only a note after it ("BBC Radio 1 (128k)", "Capital - The UK's No.1"), not another station named after it ("BBC Radio 4 Extra", "Heart 80s")
static bool same_station(const char *entry, const char *name) {
	while (*entry == ' ') entry++;
	size_t n = strlen(name);
	if (strncasecmp(entry, name, n)) return false;
	const char *r = entry + n;
	while (*r == ' ') r++;
	return !*r || *r == '(' || !strncmp(r, "- ", 2);
}

static void logo_each(const char *k, const char *v, void *vc) {
	struct logo_ctx *c = vc;
	if (!k) {
		if (c->cur_logo[0] && c->n < c->max && (!c->name || same_station(c->cur_name, c->name))) {
			bool dup = false;
			for (int i = 0; i < c->n && !dup; i++) dup = !strcmp(c->out[i], c->cur_logo);
			if (!dup) snprintf(c->out[c->n++], 512, "%s", c->cur_logo);
		}
		c->cur_name[0] = c->cur_logo[0] = 0;
	} else if (!strcmp(k, "name")) snprintf(c->cur_name, sizeof c->cur_name, "%s", v);
	else if (!strcmp(k, "favicon") && web_address(v)) snprintf(c->cur_logo, sizeof c->cur_logo, "%s", v);
}

static int directory_logos_from(const char *u, const char *name, char out[][512], int n, int max, bool *reached) {
	if (n >= max) return n;
	char *js = http_get(u, 1 << 20, 8000);
	if (!js) { *reached = false; return n; }
	struct logo_ctx c = { .name = name, .out = out + n, .max = max - n };
	json_array_walk(js, logo_each, &c);
	free(js);
	return n + c.n;
}

int directory_logos(const char *name, const char *url, const char *country, char out[][512], int max, bool *reached) {
	int n = 0;
	*reached = true;
	char e[1600], u[1800];
	if (name && bbc_logo(name, out[0], 512)) n++;
	if (url) { // the directory's entry for its stream
		url_escape(url, e, sizeof e);
		snprintf(u, sizeof u, DIRECTORY "/json/stations/byurl?url=%s", e);
		n = directory_logos_from(u, NULL, out, n, max, reached);
	}
	if (name) { // the station by its name: the most listened to first, in our country if we know it
		url_escape(name, e, sizeof e);
		snprintf(u, sizeof u, DIRECTORY "/json/stations/search?name=%s%s%s&hidebroken=true&order=clickcount&reverse=true&limit=40", e, country[0] ? "&countrycode=" : "", country);
		n = directory_logos_from(u, name, out, n, max, reached);
	}
	return n;
}

void logo_url_fix(char *u, size_t n) {
	// Wikimedia makes its pictures only at its own widths now (a 472 px one's refused, a 500 px one's fine): ours, at 500
	const char *host = "https://upload.wikimedia.org/";
	if (strncmp(u, host, strlen(host)) || !strstr(u, "/thumb/")) return;
	char *slash = strrchr(u, '/'), *px = slash ? strstr(slash, "px-") : NULL;
	if (!px || px == slash + 1) return;
	for (char *d = slash + 1; d < px; d++) if (*d < '0' || *d > '9') return;
	char rest[512];
	snprintf(rest, sizeof rest, "%s", px);
	snprintf(slash + 1, n - (size_t)(slash + 1 - u), "500%s", rest);
}
