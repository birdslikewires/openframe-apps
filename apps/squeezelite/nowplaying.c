// SPDX-License-Identifier: GPL-3.0-or-later
// squeezelite-nowplaying: what Lyrion's playing on this OpenFrame's squeezelite, for the
// interface's Now Playing screen and the note in its status bar, as Shairport Sync tells it
// AirPlay's. squeezelite plays only the sound: the title, the artist, the album and the artwork
// are Lyrion's, so we ask Lyrion. Started with squeezelite by squeezelite-service, as the same
// user, in the same service.
//
// Which Lyrion: the one squeezelite's connected to (its connection to port 3483, ours in
// /proc/net/tcp), or the server in its settings. Its command line port and web port come from
// its answer to the discovery squeezelite uses (CLIP and JSON, 9090 and 9000 without one). On
// its command line port we ask for our player's status, and it sends it again each time it
// changes (subscribe:0): playing, paused or stopped, the track, and how far into it.
//
// The interface hears from us as it hears from Radio (Sprite's src/nowplaying.c): items to
// 127.0.0.1:5555 over UDP, each a 4-byte type and code, then the data. "sprt" srce, our id,
// then the station (sprt name, for a stream that has one), live (a stream without a length),
// core minm, asar and asal, sprt time ("12.5 241.3": how far in, and how long), ssnc PICT (the
// artwork, in chunks, or empty for none), ssnc paus and pres as it pauses and carries on, a
// heartbeat (sprt beat) every few seconds, and ssnc aend as it stops, or once it's been paused
// for 10 s (as AirPlay's ends). It tells us, at the address we send from, "sprt" stop (something
// newer's playing, AirPlay or another app, or an alarm's ringing: we pause Lyrion's player, and
// leave it so, the newest winning), and anew (it doesn't know what we're playing, having started
// again: we say it all again).
//
// Renamed in Lyrion: the status says so at once (player_name), playing or not, where squeezelite
// hears it only once the player's stopped (Lyrion sends a player its name only then). With -N,
// squeezelite's name file, a new name is written there as squeezelite would write it, for
// squeezelite-service to pass on, so the OpenFrame's name for services follows at once. Only a
// change seen on one connection: the first status, before squeezelite has told Lyrion its name
// as it starts, may give the name it had.
//
//   squeezelite-nowplaying [-m MAC] [-s SERVER] [-N FILE]   as the service runs it: squeezelite's -m and -s, if it has them, and its name file
//   squeezelite-nowplaying --replay MAC           read status lines (as Lyrion sends them) from stdin, and print what we'd send (test.sh)
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define APP_ID "squeezelite" // our manifest's name, which the interface checks
#define NP_PORT 5555
#define BEAT_S 5           // a heartbeat this often while there's a session
#define PAUSED_END_S 10    // paused this long, the session's over (as AirPlay's)
#define RETRY_S 5          // Lyrion not found, or gone: looked for again this often
#define CHECK_S 10         // ... and whether squeezelite's moved to another server
#define ART_MAX (1 << 20)
#define ART_WAIT_S 4       // the artwork, all of it, within this
#define CHUNK 60000        // a chunk of the artwork: with its 24 bytes before it, well inside a datagram

static int udp = -1, cli = -1;
static struct sockaddr_in np_to = { .sin_family = AF_INET };
static char mac[18], opt_server[256], name_file[512];
static char seen_name[260]; // player_name, as this connection's statuses last said it ("" before the first)
static struct in_addr server;
static int http_port, cli_port;
static bool replay; // --replay: print, don't send
static double started, next_try, next_check, last_beat, paused_at;
static volatile sig_atomic_t quit;

// What Lyrion says our player's doing
struct status {
	char mode[8];            // play, pause or stop
	double time, duration;   // seconds in, and the track's length (0: none)
	bool episode;            // a podcast's episode: a stream with a length, though Lyrion may not know it yet
	bool remote;             // a stream
	char id[32], title[256], artist[256], album[256], station[256];
	char art[512];           // what the artwork is (its coverid, or its URL), "" for none
	bool coverid;            // ... art is a coverid
};
static struct status cur;    // as it was last
static double cur_at;        // ... when it came (its time is as of then)
static double told_stop_at;  // told to stop, till Lyrion says it's paused (a status already on its way, playing, isn't a new start)
static struct {
	bool on;                 // a session of ours at the interface
	bool live;               // ... said to be live
	char title[256], artist[256], album[256], station[256], art[512];
	bool sent;               // details sent (else everything goes)
} ses;

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* ---- to the interface ---- */

static void send_item(const char *type, const char *code, const void *data, size_t n) {
	if (replay) {
		printf("%.4s %.4s", type, code);
		if (n && strcmp(code, "PICT")) printf(" %.*s", (int)n, (const char *)data);
		printf("\n");
		return;
	}
	char m[1024];
	if (udp < 0 || n > sizeof m - 8) return;
	memcpy(m, type, 4);
	memcpy(m + 4, code, 4);
	if (n) memcpy(m + 8, data, n);
	sendto(udp, m, 8 + n, MSG_DONTWAIT, (struct sockaddr *)&np_to, sizeof np_to);
}

static void send_text(const char *type, const char *code, const char *s) { send_item(type, code, s, strlen(s)); }

static void send_picture(const uint8_t *d, size_t n) {
	if (!n || replay) { send_item("ssnc", "PICT", NULL, 0); return; }
	static uint8_t m[24 + CHUNK];
	uint32_t count = (uint32_t)((n + CHUNK - 1) / CHUNK);
	for (uint32_t i = 0; i < count && udp >= 0; i++) {
		size_t len = n - (size_t)i * CHUNK < CHUNK ? n - (size_t)i * CHUNK : CHUNK;
		uint32_t v[2] = { htonl(i), htonl(count) };
		memcpy(m, "ssncchnk", 8);
		memcpy(m + 8, v, 8);
		memcpy(m + 16, "ssncPICT", 8);
		memcpy(m + 24, d + (size_t)i * CHUNK, len);
		sendto(udp, m, 24 + len, MSG_DONTWAIT, (struct sockaddr *)&np_to, sizeof np_to);
		if (i + 1 < count) usleep(2000); // (the chunks not all at once into a small socket buffer)
	}
}

/* ---- Lyrion ---- */

// Connects to Lyrion at port, within 3 s: the socket (blocking), or -1
static int connect_to(int port) {
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) return -1;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr = server };
	if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0 && errno != EINPROGRESS) { close(fd); return -1; }
	struct pollfd p = { .fd = fd, .events = POLLOUT };
	int err = 0;
	socklen_t el = sizeof err;
	if (poll(&p, 1, 3000) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) < 0 || err) { close(fd); return -1; }
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
	return fd;
}

// The artwork, from Lyrion's web port, made 360 px square (the interface's size): its own for a track in its library, by its coverid, else the current track's (a stream's). Into *out (malloc'd), or 0 bytes.
static size_t fetch_art(const struct status *st, uint8_t **out) {
	*out = NULL;
	char path[700];
	if (st->coverid) snprintf(path, sizeof path, "/music/%s/cover_360x360.jpg", st->art);
	else snprintf(path, sizeof path, "/music/current/cover_360x360.jpg?player=%s", mac);
	int fd = connect_to(http_port);
	if (fd < 0) return 0;
	struct timeval tv = { .tv_sec = 1 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	double until = now() + ART_WAIT_S; // (all of it by then: meanwhile nothing else is heard, a stop from the interface included)
	char req[1024];
	int rl = snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n\r\n", path, inet_ntoa(server), http_port);
	uint8_t *buf = malloc(ART_MAX + 4096);
	size_t n = 0;
	if (buf && send(fd, req, rl, MSG_NOSIGNAL) == rl) {
		ssize_t r;
		while (n < ART_MAX + 4096 && now() < until && (r = recv(fd, buf + n, ART_MAX + 4096 - n, 0)) > 0) n += r;
		if (now() >= until) n = 0; // (too slow: none)
	}
	close(fd);
	uint8_t *body = buf ? memmem(buf, n, "\r\n\r\n", 4) : NULL;
	if (!body || n < 12 || memcmp(buf, "HTTP/1.", 7) || memcmp(buf + 8, " 200", 4)) { free(buf); return 0; }
	body += 4;
	size_t len = n - (body - buf);
	if (len < 8 || len > ART_MAX) { free(buf); return 0; }
	// all of it, if it says how much (else, cut short, a broken picture)
	body[-1] = 0;
	const char *cl = strcasestr((char *)buf, "\r\ncontent-length:");
	if (cl && strtoul(cl + 17, NULL, 10) != len) { free(buf); return 0; }
	memmove(buf, body, len);
	*out = buf;
	return len;
}

static void cli_send(const char *what) {
	if (replay) { printf("> %s %s\n", mac, what); return; }
	if (cli < 0) return;
	char line[128];
	int n = snprintf(line, sizeof line, "%s %s\n", mac, what);
	send(cli, line, n, MSG_NOSIGNAL);
}

/* ---- the session ---- */

static void session_start(void) {
	send_text("sprt", "srce", APP_ID);
	ses.on = true;
	ses.sent = false;
	last_beat = now();
}

static void session_end(void) {
	if (!ses.on) return;
	send_item("ssnc", "aend", NULL, 0);
	ses.on = false;
}

static void send_time(void) {
	char t[64];
	double e = cur.time;
	// playing, the time's moved on since Lyrion said it (said again for a Sprite that's asked, maybe minutes after)
	if (!replay && !strcmp(cur.mode, "play")) {
		e += now() - cur_at;
		if (cur.duration > 0 && e > cur.duration) e = cur.duration;
	}
	snprintf(t, sizeof t, "%.3f %.3f", e, cur.duration);
	send_text("sprt", "time", t);
}

// What's changed since we said it (all of it, for a new session)
static void send_details(void) {
	bool all = !ses.sent;
	if (all || strcmp(ses.station, cur.station)) send_text("sprt", "name", cur.station);
	if (all && ses.live) send_item("sprt", "live", NULL, 0);
	if (all || strcmp(ses.title, cur.title)) send_text("core", "minm", cur.title);
	if (all || strcmp(ses.artist, cur.artist)) send_text("core", "asar", cur.artist);
	if (all || strcmp(ses.album, cur.album)) send_text("core", "asal", cur.album);
	send_time();
	if (all || strcmp(ses.art, cur.art)) {
		uint8_t *art = NULL;
		size_t n = cur.art[0] ? fetch_art(&cur, &art) : 0;
		if (replay && cur.art[0]) printf("ssnc PICT %s\n", cur.art);
		else send_picture(art, n);
		free(art);
	}
	snprintf(ses.station, sizeof ses.station, "%s", cur.station);
	snprintf(ses.title, sizeof ses.title, "%s", cur.title);
	snprintf(ses.artist, sizeof ses.artist, "%s", cur.artist);
	snprintf(ses.album, sizeof ses.album, "%s", cur.album);
	snprintf(ses.art, sizeof ses.art, "%s", cur.art);
	ses.sent = true;
}

// A stream without a length is live (a radio station): no times. Said as the session starts, so one that changes starts another.
// A podcast's episode never is, though its length comes only once Lyrion's looked: its times show then
static bool is_live(const struct status *st) { return st->remote && st->duration <= 0 && !st->episode; }

// Lyrion's said what we're doing now
static void apply(const struct status *st) {
	bool was = !strcmp(cur.mode, "play"), playing = !strcmp(st->mode, "play"), paused = !strcmp(st->mode, "pause");
	cur = *st;
	cur_at = now();
	if (!playing) told_stop_at = 0;
	// told to stop, and Lyrion's not said it's paused yet: a status on its way before that, still playing, isn't anyone starting it again (for 3 s at most)
	if (playing && told_stop_at > 0 && (replay || cur_at - told_stop_at < 3)) return;
	told_stop_at = 0;
	if (!playing && !paused) {
		session_end(); // stopped (or nothing to play, or the player's gone)
		return;
	}
	if (paused) {
		if (ses.on && was) {
			send_item("ssnc", "paus", NULL, 0);
			send_time();
			paused_at = now();
		}
		return; // (paused with no session: nothing to show)
	}
	if (ses.on && ses.live != is_live(st)) session_end(); // (from a station to a track, or back)
	if (!ses.on) {
		session_start();
		ses.live = is_live(st);
	} else if (!was) {
		send_item("ssnc", "pres", NULL, 0);
	}
	send_details();
}

static int url_decode(char *s) {
	char *o = s;
	for (char *p = s; *p; p++) {
		if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
			char h[3] = { p[1], p[2], 0 };
			*o++ = (char)strtol(h, NULL, 16);
			p += 2;
		} else *o++ = *p;
	}
	*o = 0;
	return o - s;
}

// A podcast's remote_title: its title, then only a length in brackets, "Title (37m)" or "(1h, 29m)". (Not a station's name, even one that's its title, as a station's with nothing on can be, with more in brackets: "Virgin Radio UK (Top 40...)")
static bool episode_title(const char *remote_title, const char *title) {
	size_t n = strlen(title);
	if (!n || strncmp(remote_title, title, n) || strncmp(remote_title + n, " (", 2)) return false;
	const char *p = remote_title + n + 2;
	bool digit = false, unit = false;
	for (; *p && *p != ')'; p++) {
		if (isdigit((unsigned char)*p)) digit = true;
		else if (*p == 'h' || *p == 'm') unit = digit;
		else if (*p != ' ' && *p != ',') return false;
	}
	return unit && p[0] == ')' && !p[1]; // (a digit, then h or m: not a station's "(2)")
}

// Our player's name from a status: a change on this connection is a rename in Lyrion, written to squeezelite's name file (as it writes it, with no newline; a whole new file put in place)
static void name_seen(const char *name) {
	if (!name[0] || strlen(name) >= sizeof seen_name) return;
	bool first = !seen_name[0];
	if (!first && !strcmp(name, seen_name)) return;
	snprintf(seen_name, sizeof seen_name, "%s", name);
	if (first) return;
	if (replay) { printf("name %s\n", name); return; }
	if (!name_file[0]) return;
	char tmp[530];
	snprintf(tmp, sizeof tmp, "%s.np", name_file);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	bool ok = fputs(name, f) >= 0;
	if (fclose(f) != 0 || !ok || rename(tmp, name_file) != 0) { unlink(tmp); return; }
	fprintf(stderr, "Renamed in Lyrion: %s\n", name);
}

// A line from Lyrion: our player's status (the rest, our own commands said back, aren't)
static void cli_line(char *line) {
	char *save = NULL, *tok = strtok_r(line, " ", &save);
	if (!tok) return;
	url_decode(tok);
	if (strcasecmp(tok, mac)) return;
	tok = strtok_r(NULL, " ", &save);
	if (!tok || strcmp(tok, "status")) return;
	struct status st = { .mode = "stop" };
	bool track = false, connected = true, any = false;
	char name[260] = "";
	double length = 0; // (the player's own idea of the track's length: a podcast's, where the track's says 0)
	while ((tok = strtok_r(NULL, " ", &save))) {
		url_decode(tok);
		char *v = strchr(tok, ':');
		if (!v) continue;
		*v++ = 0;
		if (!strcmp(tok, "playlist index")) { track = any = true; continue; }
		if (!track) {
			if (!strcmp(tok, "mode")) snprintf(st.mode, sizeof st.mode, "%s", v);
			else if (!strcmp(tok, "time")) st.time = atof(v);
			else if (!strcmp(tok, "player_connected")) connected = !!atoi(v);
			else if (!strcmp(tok, "player_name")) snprintf(name, sizeof name, "%s", v);
			else if (!strcmp(tok, "duration")) length = atof(v);
			continue;
		}
		if (!strcmp(tok, "id")) snprintf(st.id, sizeof st.id, "%s", v);
		else if (!strcmp(tok, "title")) snprintf(st.title, sizeof st.title, "%s", v);
		else if (!strcmp(tok, "artist")) snprintf(st.artist, sizeof st.artist, "%s", v);
		else if (!strcmp(tok, "album")) snprintf(st.album, sizeof st.album, "%s", v);
		else if (!strcmp(tok, "remote_title")) snprintf(st.station, sizeof st.station, "%s", v);
		else if (!strcmp(tok, "duration")) st.duration = atof(v);
		else if (!strcmp(tok, "remote")) st.remote = !!atoi(v);
		else if (!strcmp(tok, "coverid") && !st.art[0]) { snprintf(st.art, sizeof st.art, "%s", v); st.coverid = true; }
		else if (!strcmp(tok, "artwork_url") && v[0]) { snprintf(st.art, sizeof st.art, "%s", v); st.coverid = false; }
	}
	name_seen(name);
	if (!connected || !any) snprintf(st.mode, sizeof st.mode, "stop");
	if (st.duration <= 0 && length > 0) st.duration = length; // (a podcast: a stream with a length, so not live, and its times shown)
	// a stream's remote_title is its station only while it's live. A podcast's is the episode's title again, with the feed's idea of its length, "Title (37m)", from the start: an episode
	if (st.remote && episode_title(st.station, st.title)) st.episode = true;
	if (!is_live(&st)) st.station[0] = 0;
	if (st.remote && st.coverid) st.coverid = false; // (a stream's coverid is Lyrion's own, for the current track)
	apply(&st);
}

/* ---- finding Lyrion ---- */

// Our player's id: its MAC, as squeezelite finds it (utils.c, get_mac): $UTMAC, else the first IPv4 interface with a hardware address
static void find_mac(void) {
	const char *ut = getenv("UTMAC");
	unsigned char m[6] = { 0 };
	if (ut && strlen(ut) == 17 && sscanf(ut, "%2hhx:%2hhx:%2hhx:%2hhx:%2hhx:%2hhx", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) == 6) goto done;
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct ifreq ifs[4], ifq;
	struct ifconf ifc = { .ifc_len = sizeof ifs, .ifc_req = ifs };
	if (s >= 0 && ioctl(s, SIOCGIFCONF, &ifc) == 0) {
		for (struct ifreq *r = ifs; r < ifs + ifc.ifc_len / sizeof *r; r++) {
			if (r->ifr_addr.sa_family != AF_INET) continue;
			memset(&ifq, 0, sizeof ifq);
			memcpy(ifq.ifr_name, r->ifr_name, sizeof ifq.ifr_name - 1); // (both IFNAMSIZ, the last left 0)
			if (ioctl(s, SIOCGIFHWADDR, &ifq) == 0) {
				memcpy(m, ifq.ifr_hwaddr.sa_data, 6);
				if (m[0] + m[1] + m[2] != 0) break;
			}
		}
	}
	if (s >= 0) close(s);
done:
	snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

// The server: the one in its settings, or the one squeezelite's connected to now
static bool find_server(struct in_addr *out) {
	if (opt_server[0]) {
		char host[256];
		snprintf(host, sizeof host, "%s", opt_server);
		char *colon = strrchr(host, ':');
		if (colon && !strchr(host, ']')) *colon = 0; // (host:port: squeezelite's own port, not ours)
		struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res = NULL;
		if (getaddrinfo(host, NULL, &hints, &res) || !res) return false;
		*out = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
		freeaddrinfo(res);
		return true;
	}
	FILE *f = fopen("/proc/net/tcp", "r");
	if (!f) return false;
	char line[512];
	bool found = false;
	uid_t me = getuid();
	while (!found && fgets(line, sizeof line, f)) {
		unsigned long rip;
		unsigned int rport, state, uid;
		if (sscanf(line, " %*d: %*x:%*x %lx:%x %x %*s %*s %*s %u", &rip, &rport, &state, &uid) != 4) continue;
		if (state == 1 && rport == 3483 && uid == me) { out->s_addr = (uint32_t)rip; found = true; } // (ESTABLISHED; the address as the kernel keeps it)
	}
	fclose(f);
	return found;
}

// Lyrion's ports, from its answer to discovery (TLVs after 'E'), or the usual ones
static void find_ports(void) {
	http_port = 9000;
	cli_port = 9090;
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(3483), .sin_addr = server };
	static const char ask[] = "eJSON\0CLIP"; // (each asked for with a length of 0)
	char q[sizeof ask + 1];
	memcpy(q, ask, sizeof ask);
	q[sizeof ask] = 0;
	sendto(fd, q, sizeof q, 0, (struct sockaddr *)&a, sizeof a);
	struct pollfd p = { .fd = fd, .events = POLLIN };
	uint8_t r[1500];
	struct sockaddr_in from;
	socklen_t fl = sizeof from;
	ssize_t n = poll(&p, 1, 1500) == 1 ? recvfrom(fd, r, sizeof r, 0, (struct sockaddr *)&from, &fl) : -1;
	if (n > 0 && from.sin_addr.s_addr != server.s_addr) n = -1; // (only Lyrion's own answer)
	close(fd);
	for (ssize_t i = 1; n > 0 && r[0] == 'E' && i + 5 <= n; ) {
		size_t len = r[i + 4];
		if (i + 5 + (ssize_t)len > n) break;
		char v[16] = { 0 };
		if (len < sizeof v) memcpy(v, r + i + 5, len);
		if (!memcmp(r + i, "JSON", 4) && atoi(v) > 0) http_port = atoi(v);
		if (!memcmp(r + i, "CLIP", 4) && atoi(v) > 0) cli_port = atoi(v);
		i += 5 + len;
	}
}

static char rx[65536];       // Lyrion's command line, a line at a time
static size_t rx_len;

static void cli_close(const char *why) {
	if (cli < 0) return;
	rx_len = 0; // (half a line from it: not the start of the next connection's first)
	fprintf(stderr, "Lyrion's command line: %s\n", why);
	close(cli);
	cli = -1;
	session_end();
	memset(&cur, 0, sizeof cur);
	seen_name[0] = 0;
	next_try = now() + RETRY_S;
}

static void cli_open(void) {
	struct in_addr at;
	if (!find_server(&at)) { next_try = now() + RETRY_S; return; }
	server = at;
	find_ports();
	cli = connect_to(cli_port);
	if (cli < 0) {
		fprintf(stderr, "Lyrion at %s has no command line on port %d: trying again in %d s\n", inet_ntoa(server), cli_port, RETRY_S * 6);
		next_try = now() + RETRY_S * 6;
		return;
	}
	int on = 1, idle = 60, intvl = 10, cnt = 3;
	setsockopt(cli, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);
	setsockopt(cli, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
	setsockopt(cli, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof intvl);
	setsockopt(cli, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof cnt);
	fprintf(stderr, "Following player %s on Lyrion at %s (command line %d, web %d)\n", mac, inet_ntoa(server), cli_port, http_port);
	cli_send("status - 1 tags:adlcKNx subscribe:0");
	next_check = now() + CHECK_S;
}

/* ---- from the interface ---- */

static void told(const char *what) {
	bool playing = !strcmp(cur.mode, "play");
	if (!strcmp(what, "stop")) {
		// something newer's playing: paused (where it was, for anyone to start again from Lyrion), and our session's over
		ses.on = false;
		if (playing) { cli_send("pause 1"); told_stop_at = now(); }
	} else if (!strcmp(what, "anew")) {
		if (!playing && !(ses.on && !strcmp(cur.mode, "pause"))) return;
		ses.on = false;
		session_start();
		ses.live = is_live(&cur);
		send_details();
		if (!playing) send_item("ssnc", "paus", NULL, 0);
	}
}

static void on_signal(int sig) { (void)sig; quit = 1; }

int main(int argc, char **argv) {
	if (argc == 3 && !strcmp(argv[1], "--replay")) {
		// test.sh: status lines from stdin, what we'd send on stdout
		replay = true;
		snprintf(mac, sizeof mac, "%s", argv[2]);
		char line[65536];
		while (fgets(line, sizeof line, stdin)) {
			line[strcspn(line, "\r\n")] = 0;
			if (!strncmp(line, "told ", 5)) { told(line + 5); continue; }
			cli_line(line);
		}
		session_end();
		return 0;
	}
	for (int i = 1; i + 1 < argc; i += 2) {
		if (!strcmp(argv[i], "-m")) setenv("UTMAC", argv[i + 1], 1);
		else if (!strcmp(argv[i], "-s")) snprintf(opt_server, sizeof opt_server, "%s", argv[i + 1]);
		else if (!strcmp(argv[i], "-N")) snprintf(name_file, sizeof name_file, "%s", argv[i + 1]);
	}
	find_mac();
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa = { .sa_handler = on_signal };
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_in me = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	if (udp < 0 || bind(udp, (struct sockaddr *)&me, sizeof me) < 0) { perror("squeezelite-nowplaying: socket"); return 1; }
	np_to.sin_port = htons(NP_PORT);
	np_to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	started = now();
	next_try = started + 2; // (squeezelite connecting first)
	while (!quit) {
		struct pollfd p[2] = { { .fd = udp, .events = POLLIN }, { .fd = cli, .events = POLLIN } };
		int r = poll(p, cli >= 0 ? 2 : 1, 1000);
		if (r < 0 && errno != EINTR) break;
		if (r > 0 && (p[0].revents & POLLIN)) {
			uint8_t m[64];
			struct sockaddr_in from;
			socklen_t fl = sizeof from;
			ssize_t n = recvfrom(udp, m, sizeof m, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
			if (n == 8 && !memcmp(m, "sprt", 4) && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && from.sin_port == htons(NP_PORT)) {
				char what[5] = { 0 };
				memcpy(what, m + 4, 4);
				told(what);
			}
		}
		if (r > 0 && cli >= 0 && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
			ssize_t n = recv(cli, rx + rx_len, sizeof rx - 1 - rx_len, 0);
			if (n <= 0) cli_close("closed");
			else {
				rx_len += n;
				rx[rx_len] = 0;
				char *nl, *start = rx;
				while ((nl = memchr(start, '\n', rx_len - (start - rx)))) {
					*nl = 0;
					cli_line(start);
					start = nl + 1;
				}
				rx_len -= start - rx;
				memmove(rx, start, rx_len);
				if (rx_len == sizeof rx - 1) rx_len = 0; // (a line too long for us: dropped)
			}
		}
		double t = now();
		if (cli < 0 && t >= next_try) cli_open();
		if (cli >= 0 && !opt_server[0] && t >= next_check) {
			// squeezelite moved to another server (Lyrion can send it to one), or lost it
			struct in_addr at;
			next_check = t + CHECK_S;
			if (find_server(&at) && at.s_addr != server.s_addr) cli_close("squeezelite's moved to another server");
		}
		if (ses.on && !strcmp(cur.mode, "pause") && t - paused_at >= PAUSED_END_S) session_end();
		if (ses.on && t - last_beat >= BEAT_S) {
			send_text("sprt", "beat", APP_ID);
			last_beat = t;
		}
	}
	session_end();
	return 0;
}
