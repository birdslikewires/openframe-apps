// SPDX-License-Identifier: GPL-3.0-or-later
// Radio: the player. One station at a time, on a thread of its own, so the screen stays free:
// FFmpeg (built into the program, with only what radio needs) reads and decodes the stream,
// whatever it is: an HDHomeRun's channel (MPEG-TS with MPEG audio), Icecast and Shoutcast (MP3,
// AAC, Ogg), and HLS (AAC); and it goes to ALSA's default device. The OpenFrame mixes several
// things at once at the mixer's rate (openframe-scripts' of-audio writes it in /etc/asound.conf),
// so we change the rate to that ourselves, which costs half what ALSA's converter does (measured
// on an OpenFrame 1: 6% of a core for a tuner's 48 kHz, against 13%). With Direct to DAC there's
// no mixer, and the stream goes at its own rate. Stations' titles (ICY's StreamTitle) are read
// as they come.
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "radio.h"

static int wake = -1;
static pthread_t th;
static bool running;           // th is there to join
static atomic_bool stop;
static atomic_int state = P_STOPPED;
static char url[1024];
static bool is_tuner;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static char title[512];        // under mu
static uint64_t title_gen;     // under mu
static const char *err = "";

static void poke(void) {
	uint64_t one = 1;
	if (wake >= 0 && write(wake, &one, sizeof one) < 0) {}
}

static void set_state(int s) {
	atomic_store(&state, s);
	poke();
}

static void set_title(const char *t) {
	pthread_mutex_lock(&mu);
	if (strcmp(title, t)) {
		snprintf(title, sizeof title, "%s", t);
		title_gen++;
		pthread_mutex_unlock(&mu);
		poke();
		return;
	}
	pthread_mutex_unlock(&mu);
}

static int interrupted(void *p) { return atomic_load((atomic_bool *)p); }

// The mixer's rate, if sound's mixed (a dmix in /etc/asound.conf); 0 with Direct to DAC, which has none
static int mixer_rate(void) {
	FILE *f = fopen("/etc/asound.conf", "r");
	if (!f) return 0;
	char line[256];
	bool dmix = false;
	int rate = 0;
	while (fgets(line, sizeof line, f)) {
		char *p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (!strncmp(p, "type dmix", 9)) dmix = true;
		else if (dmix && !rate && !strncmp(p, "rate ", 5)) rate = atoi(p + 5);
	}
	fclose(f);
	return dmix && rate >= 8000 && rate <= 192000 ? rate : 0;
}

// Sleeps up to ms, or until told to stop; false if told to
static bool nap(int ms) {
	for (int i = 0; i < ms / 50; i++) {
		if (atomic_load(&stop)) return false;
		usleep(50000);
	}
	return !atomic_load(&stop);
}

static void title_from_icy(AVFormatContext *fc) {
	uint8_t *icy = NULL;
	if (!fc->pb || av_opt_get(fc->pb, "icy_metadata_packet", AV_OPT_SEARCH_CHILDREN, &icy) < 0 || !icy) return;
	char *t = strstr((char *)icy, "StreamTitle='");
	if (t) {
		t += 13;
		char *e = strstr(t, "';");
		if (e) *e = 0;
		set_title(t);
	}
	av_free(icy);
}

static AVDictionary *open_options(void) {
	AVDictionary *o = NULL;
	av_dict_set(&o, "icy", "1", 0);
	av_dict_set(&o, "reconnect", "1", 0);
	av_dict_set(&o, "reconnect_streamed", "1", 0);
	av_dict_set(&o, "reconnect_on_network_error", "1", 0);
	av_dict_set(&o, "reconnect_delay_max", "8", 0);
	av_dict_set(&o, "rw_timeout", "15000000", 0); // (15 s with nothing: gone)
	av_dict_set(&o, "user_agent", "OpenFrame Radio", 0);
	av_dict_set(&o, "probesize", "65536", 0);      // (a tuner sends what's needed within a few KB: a quick start)
	av_dict_set(&o, "analyzeduration", "500000", 0);
	return o;
}

// One go at the station: 0 played till told to stop, 1 the stream ended or failed (try again), -1 not worth trying again (err says why)
static int play_once(void) {
	AVFormatContext *fc = avformat_alloc_context();
	if (!fc) return -1;
	fc->interrupt_callback = (AVIOInterruptCB){ interrupted, &stop };
	AVDictionary *o = open_options();
	int r = avformat_open_input(&fc, url, NULL, &o);
	av_dict_free(&o);
	if (r < 0) {
		if (atomic_load(&stop)) return 0;
		// an HDHomeRun says 503 when its tuners are all in use
		if (is_tuner && (r == AVERROR_HTTP_SERVER_ERROR || r == AVERROR(EIO))) err = "The tuner is busy elsewhere. Please try again later.";
		// the station's server says no (not there, not for us: some only play in their own country): not worth asking again
		else if (r == AVERROR_HTTP_NOT_FOUND || r == AVERROR_HTTP_FORBIDDEN || r == AVERROR_HTTP_UNAUTHORIZED || r == AVERROR_HTTP_BAD_REQUEST || r == AVERROR_HTTP_OTHER_4XX) { err = "The station's server won't let us play it."; return -1; }
		else if (r == AVERROR_INVALIDDATA || r == AVERROR_PROTOCOL_NOT_FOUND) { err = "We couldn't play this station."; return -1; }
		else err = "We couldn't reach the station.";
		return 1;
	}
	AVCodecContext *cc = NULL;
	SwrContext *swr = NULL;
	snd_pcm_t *pcm = NULL;
	AVPacket *pk = av_packet_alloc();
	AVFrame *fr = av_frame_alloc();
	int16_t *buf = NULL;
	int bufcap = 0, result = 1;
	if (avformat_find_stream_info(fc, NULL) < 0) { err = "We couldn't play this station."; goto out; }
	int si = av_find_best_stream(fc, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
	if (si < 0) { err = "This station isn't sending any sound."; result = -1; goto out; }
	// only the sound: the rest (a tuner's broadcaster data, HLS's other versions) dropped before it's read
	for (unsigned i = 0; i < fc->nb_streams; i++) if ((int)i != si) fc->streams[i]->discard = AVDISCARD_ALL;
	const AVCodec *codec = avcodec_find_decoder(fc->streams[si]->codecpar->codec_id);
	if (!codec) { err = "This station sends sound in a form we can't play."; result = -1; goto out; }
	cc = avcodec_alloc_context3(codec);
	avcodec_parameters_to_context(cc, fc->streams[si]->codecpar);
	if (avcodec_open2(cc, codec, NULL) < 0) { err = "This station sends sound in a form we can't play."; result = -1; goto out; }
	int mixer = mixer_rate(), rate = mixer ? mixer : cc->sample_rate;
	if (snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) < 0 ||
	    snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, rate, 1, 500000) < 0) {
		if (pcm) snd_pcm_close(pcm);
		pcm = NULL;
		err = "The OpenFrame's sound isn't available.";
		result = -1;
		goto out;
	}
	AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
	if (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_S16, rate, &cc->ch_layout, cc->sample_fmt, cc->sample_rate, 0, NULL) < 0 || swr_init(swr) < 0) {
		err = "This station sends sound in a form we can't play.";
		result = -1;
		goto out;
	}
	bool first = true;
	while (!atomic_load(&stop)) {
		r = av_read_frame(fc, pk);
		if (r < 0) break; // (ended, or gone: tried again)
		if (pk->stream_index == si && avcodec_send_packet(cc, pk) >= 0) {
			while (avcodec_receive_frame(cc, fr) >= 0) {
				int n = swr_get_out_samples(swr, fr->nb_samples);
				if (n > bufcap) {
					int16_t *nb = realloc(buf, (size_t)n * 2 * sizeof *buf);
					if (!nb) break;
					buf = nb;
					bufcap = n;
				}
				n = swr_convert(swr, (uint8_t **)&buf, n, (const uint8_t **)fr->extended_data, fr->nb_samples);
				for (int off = 0; n > 0 && !atomic_load(&stop);) {
					snd_pcm_sframes_t w = snd_pcm_writei(pcm, buf + off * 2, n);
					if (w < 0) { if (snd_pcm_recover(pcm, (int)w, 1) < 0) break; continue; }
					off += (int)w;
					n -= (int)w;
				}
				if (first) { first = false; err = ""; set_state(P_PLAYING); }
			}
		}
		av_packet_unref(pk);
		title_from_icy(fc);
	}
	result = atomic_load(&stop) ? 0 : 1;
	if (result) err = "The station stopped sending.";
out:
	if (pcm) { snd_pcm_drop(pcm); snd_pcm_close(pcm); }
	swr_free(&swr);
	avcodec_free_context(&cc);
	av_packet_free(&pk);
	av_frame_free(&fr);
	free(buf);
	avformat_close_input(&fc);
	return result;
}

static void *run(void *arg) {
	// Tried again a few times: a station's server, or the network, may be gone for a moment, and
	// a tuner may be busy just as another's let go. Each failure in a row waits longer.
	int fails = 0;
	while (!atomic_load(&stop)) {
		int r = play_once();
		if (r <= 0 || atomic_load(&stop)) { if (r < 0) set_state(P_FAILED); break; }
		if (atomic_load(&state) == P_PLAYING) fails = 0; // (it played: the count starts again)
		if (++fails > 4) { set_state(P_FAILED); break; }
		set_state(P_CONNECTING);
		set_title("");
		if (!nap(fails * 1500)) break;
	}
	return NULL;
}

void player_init(int wake_fd) {
	wake = wake_fd;
	av_log_set_level(AV_LOG_QUIET);
}

void player_stop(void) {
	if (!running) return;
	atomic_store(&stop, true);
	pthread_join(th, NULL);
	running = false;
	set_title("");
	set_state(P_STOPPED);
}

void player_play(const char *u, bool tuner) {
	player_stop();
	snprintf(url, sizeof url, "%s", u);
	is_tuner = tuner;
	err = "";
	atomic_store(&stop, false);
	set_state(P_CONNECTING);
	running = pthread_create(&th, NULL, run, NULL) == 0;
	if (!running) { err = "We couldn't start playing."; set_state(P_FAILED); }
}

int player_state(void) { return atomic_load(&state); }
const char *player_error(void) { return err; }

bool player_title(char *out, size_t n, uint64_t *seen) {
	pthread_mutex_lock(&mu);
	bool changed = *seen != title_gen;
	*seen = title_gen;
	snprintf(out, n, "%s", title);
	pthread_mutex_unlock(&mu);
	return changed;
}

/* ---- probing an address before it's added: does it play, and what does it call itself ---- */

static pthread_t pth;
static bool probing;
static atomic_bool probe_stop;
static atomic_int probe_res;
static char probe_url[1024], probe_name[128];

static void *probe_run(void *arg) {
	AVFormatContext *fc = avformat_alloc_context();
	int res = -1;
	if (!fc) goto done;
	fc->interrupt_callback = (AVIOInterruptCB){ interrupted, &probe_stop };
	AVDictionary *o = open_options();
	av_dict_set(&o, "rw_timeout", "8000000", 0);
	if (avformat_open_input(&fc, probe_url, NULL, &o) < 0) { av_dict_free(&o); goto done; }
	av_dict_free(&o);
	if (avformat_find_stream_info(fc, NULL) >= 0) {
		int si = av_find_best_stream(fc, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
		if (si >= 0 && avcodec_find_decoder(fc->streams[si]->codecpar->codec_id)) {
			res = 1;
			// its own name, if it gives one (Icecast's and Shoutcast's icy-name)
			uint8_t *h = NULL;
			if (fc->pb && av_opt_get(fc->pb, "icy_metadata_headers", AV_OPT_SEARCH_CHILDREN, &h) >= 0 && h) {
				char *p = strcasestr((char *)h, "icy-name:");
				if (p) {
					p += 9;
					while (*p == ' ') p++;
					size_t len = strcspn(p, "\r\n");
					snprintf(probe_name, sizeof probe_name, "%.*s", (int)(len < sizeof probe_name ? len : sizeof probe_name - 1), p);
				}
				av_free(h);
			}
		}
	}
	avformat_close_input(&fc);
done:
	atomic_store(&probe_res, res);
	poke();
	return NULL;
}

void probe_cancel(void) {
	if (!probing) return;
	atomic_store(&probe_stop, true);
	pthread_join(pth, NULL);
	probing = false;
}

void probe_start(const char *u) {
	probe_cancel();
	snprintf(probe_url, sizeof probe_url, "%s", u);
	probe_name[0] = 0;
	atomic_store(&probe_stop, false);
	atomic_store(&probe_res, 0);
	probing = pthread_create(&pth, NULL, probe_run, NULL) == 0;
	if (!probing) atomic_store(&probe_res, -1);
}

int probe_result(char *name, size_t n) {
	int r = atomic_load(&probe_res);
	if (r && probing) { pthread_join(pth, NULL); probing = false; }
	if (r > 0) snprintf(name, n, "%s", probe_name);
	return r;
}
