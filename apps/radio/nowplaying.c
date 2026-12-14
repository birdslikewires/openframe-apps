// SPDX-License-Identifier: GPL-3.0-or-later
// Radio: telling the interface what's playing, for its Now Playing screen and the note in its
// status bar. Items go to 127.0.0.1:5555 over UDP, as Shairport Sync sends AirPlay's: a 4-byte
// type and code, then the data. We say who we are first ("sprt" srce, our manifest's id; asrc when
// we've started by ourselves, as Radio opens or is reopened, which doesn't take over from anything already playing), then
// the station (sprt name), that it's live (sprt live), the title (core minm and asar, from the
// station's "Artist - Title"), a heartbeat every few seconds (ssnc phbt), and ssnc aend as we
// stop, and the station's logo as its artwork (ssnc PICT, a PNG, in chunks as Shairport Sync sends
// big items: "ssnc" "chnk", the chunk's index and how many, then the item's type and code). The interface answers to the address they come from with "sprt" stop when something newer
// starts playing (AirPlay, or Squeezelite as Lyrion plays to it), or an alarm rings over a DAC that can't be muted: we stop, as Stop does, the newest winning. An alarm otherwise mutes us (the interface's doing), and we play on under it.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "radio.h"

#define APP_ID "radio" // our manifest's name (radio.app), which the interface checks
static int fd = -1;
static struct sockaddr_in to = { .sin_family = AF_INET };

void np_init(void) {
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	to.sin_port = htons(5555);
	to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

int np_fd(void) { return fd; }

static void send_item(const char *type, const char *code, const char *data) {
	char m[1024];
	size_t n = data ? strlen(data) : 0;
	if (fd < 0 || n > sizeof m - 8) return;
	memcpy(m, type, 4);
	memcpy(m + 4, code, 4);
	if (n) memcpy(m + 8, data, n);
	sendto(fd, m, 8 + n, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof to);
}

#define CHUNK 60000 // a chunk's data: with its 24 bytes before it, well inside a datagram

bool np_picture(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	uint8_t *d = malloc(1 << 20);
	size_t n = d ? fread(d, 1, 1 << 20, f) : 0;
	fclose(f);
	bool ok = n > 8 && n < (1 << 20) && fd >= 0;
	static uint8_t m[24 + CHUNK];
	uint32_t count = (uint32_t)((n + CHUNK - 1) / CHUNK);
	for (uint32_t i = 0; ok && i < count; i++) {
		size_t len = n - (size_t)i * CHUNK < CHUNK ? n - (size_t)i * CHUNK : CHUNK;
		memcpy(m, "ssncchnk", 8);
		uint32_t v[2] = { htonl(i), htonl(count) };
		memcpy(m + 8, v, 8);
		memcpy(m + 16, "ssncPICT", 8);
		memcpy(m + 24, d + (size_t)i * CHUNK, len);
		ok = sendto(fd, m, 24 + len, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)(24 + len);
	}
	free(d);
	return ok;
}

void np_start(const char *station, bool by_itself) {
	send_item("sprt", by_itself ? "asrc" : "srce", APP_ID);
	send_item("sprt", "name", station);
	send_item("sprt", "live", NULL);
}

// "Artist - Title", as most stations send it, in two; anything else is the title alone
void np_title(const char *t) {
	const char *dash = strstr(t, " - ");
	if (dash && dash > t && dash[3]) {
		char artist[256];
		snprintf(artist, sizeof artist, "%.*s", (int)(dash - t) < 255 ? (int)(dash - t) : 255, t);
		send_item("core", "minm", dash + 3);
		send_item("core", "asar", artist);
	} else {
		send_item("core", "minm", t);
		send_item("core", "asar", "");
	}
}

// Now Playing shown, as Radio opens playing its first station (only ours, while it's what's playing)
void np_show(void) { send_item("sprt", "show", NULL); }

void np_beat(void) { send_item("ssnc", "phbt", NULL); }
void np_end(void) { send_item("ssnc", "aend", NULL); }

int np_told(void) {
	char m[64];
	int r = 0;
	ssize_t n;
	while ((n = recv(fd, m, sizeof m, MSG_DONTWAIT)) >= 0)
		if (n == 8 && !memcmp(m, "sprt", 4) && !memcmp(m + 4, "stop", 4)) r = 's';
	return r;
}
