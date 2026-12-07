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
#include <errno.h>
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

// A go at playing a station: its thread's own. Told to stop, it's waited for a moment, then left to
// finish by itself (looking up a name can't be cut short, and the screen shouldn't wait for it), and
// whichever of it and us lets go of it last frees it. Only the current one's news counts (gen).
struct run {
	pthread_t th;
	atomic_bool stop;
	atomic_bool let_go;        // one of it and us is done with it: the other frees it
	unsigned gen;
	char url[1024];
	bool tuner;
};
static struct run *cur;        // the one playing, or none
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned gen;           // under mu: the current run's
static atomic_int state = P_STOPPED; // written under mu
static char title[512];        // under mu
static uint64_t title_gen;     // under mu
static const char *err = "";   // under mu

static void poke(void) {
	uint64_t one = 1;
	if (wake >= 0 && write(wake, &one, sizeof one) < 0) {}
}

// (from a run: only if it's still the current one)
static void set_state(struct run *r, int s) {
	pthread_mutex_lock(&mu);
	if (r->gen == gen) atomic_store(&state, s);
	pthread_mutex_unlock(&mu);
	poke();
}

static void set_err(struct run *r, const char *e) {
	pthread_mutex_lock(&mu);
	if (r->gen == gen) err = e;
	pthread_mutex_unlock(&mu);
}

static void set_title(struct run *r, const char *t) {
	pthread_mutex_lock(&mu);
	if (r->gen == gen && strcmp(title, t)) {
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
static bool nap(struct run *r, int ms) {
	for (int i = 0; i < ms / 50; i++) {
		if (atomic_load(&r->stop)) return false;
		usleep(50000);
	}
	return !atomic_load(&r->stop);
}

static void title_from_icy(struct run *r, AVFormatContext *fc) {
	uint8_t *icy = NULL;
	if (!fc->pb || av_opt_get(fc->pb, "icy_metadata_packet", AV_OPT_SEARCH_CHILDREN, &icy) < 0 || !icy) return;
	char *t = strstr((char *)icy, "StreamTitle='");
	if (t) {
		t += 13;
		char *e = strstr(t, "';");
		if (e) *e = 0;
		set_title(r, t);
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
	// (no tls_verify, as net.c has: a station's certificate isn't checked. It's only sound coming in, and stations with lapsed or odd certificates would otherwise stop playing)
	av_dict_set(&o, "probesize", "65536", 0);      // (a tuner sends what's needed within a few KB: a quick start)
	av_dict_set(&o, "analyzeduration", "500000", 0);
	return o;
}

// The resampler, for the sound as it comes now: made again if a frame comes otherwise (a station going from
// stereo to mono, say, or another rate), as each must be read as it is. False if it can't be.
struct conv {
	SwrContext *swr;
	AVChannelLayout in;
	int fmt, rate;
};

static bool conv_for(struct conv *c, const AVFrame *fr, int out_rate) {
	AVChannelLayout in = { 0 };
	if (fr->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) av_channel_layout_default(&in, fr->ch_layout.nb_channels);
	else if (av_channel_layout_copy(&in, &fr->ch_layout) < 0) return false;
	if (c->swr && !av_channel_layout_compare(&in, &c->in) && fr->format == c->fmt && fr->sample_rate == c->rate) {
		av_channel_layout_uninit(&in);
		return true;
	}
	swr_free(&c->swr);
	av_channel_layout_uninit(&c->in);
	AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
	if (in.nb_channels < 1 || fr->sample_rate < 1 ||
	    swr_alloc_set_opts2(&c->swr, &stereo, AV_SAMPLE_FMT_S16, out_rate, &in, fr->format, fr->sample_rate, 0, NULL) < 0 || swr_init(c->swr) < 0) {
		swr_free(&c->swr);
		av_channel_layout_uninit(&in);
		return false;
	}
	c->in = in;
	c->fmt = fr->format;
	c->rate = fr->sample_rate;
	return true;
}

// One go at the station: 0 played till told to stop, 1 the stream ended or failed (try again), -1 not worth trying again (err says why)
static int play_once(struct run *r) {
	AVFormatContext *fc = avformat_alloc_context();
	if (!fc) return -1;
	fc->interrupt_callback = (AVIOInterruptCB){ interrupted, &r->stop };
	AVDictionary *o = open_options();
	int e = avformat_open_input(&fc, r->url, NULL, &o);
	av_dict_free(&o);
	if (e < 0) {
		if (atomic_load(&r->stop)) return 0;
		// an HDHomeRun says 503 when its tuners are all in use
		if (r->tuner && (e == AVERROR_HTTP_SERVER_ERROR || e == AVERROR(EIO))) set_err(r, "The tuner is busy elsewhere. Please try again later.");
		// the station's server says no (not there, not for us: some only play in their own country): not worth asking again
		else if (e == AVERROR_HTTP_NOT_FOUND || e == AVERROR_HTTP_FORBIDDEN || e == AVERROR_HTTP_UNAUTHORIZED || e == AVERROR_HTTP_BAD_REQUEST || e == AVERROR_HTTP_OTHER_4XX) { set_err(r, "The station's server won't let us play it."); return -1; }
		else if (e == AVERROR_INVALIDDATA || e == AVERROR_PROTOCOL_NOT_FOUND) { set_err(r, "We couldn't play this station."); return -1; }
		else set_err(r, "We couldn't reach the station.");
		return 1;
	}
	AVCodecContext *cc = NULL;
	struct conv cv = { 0 };
	snd_pcm_t *pcm = NULL;
	AVPacket *pk = av_packet_alloc();
	AVFrame *fr = av_frame_alloc();
	int16_t *buf = NULL;
	int bufcap = 0, result = 1;
	if (!pk || !fr) goto out;
	if (avformat_find_stream_info(fc, NULL) < 0) { set_err(r, "We couldn't play this station."); goto out; }
	int si = av_find_best_stream(fc, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
	if (si < 0) { set_err(r, "This station isn't sending any sound."); result = -1; goto out; }
	// only the sound: the rest (a tuner's broadcaster data, HLS's other versions) dropped before it's read
	for (unsigned i = 0; i < fc->nb_streams; i++) if ((int)i != si) fc->streams[i]->discard = AVDISCARD_ALL;
	const AVCodec *codec = avcodec_find_decoder(fc->streams[si]->codecpar->codec_id);
	if (!codec) { set_err(r, "This station sends sound in a form we can't play."); result = -1; goto out; }
	cc = avcodec_alloc_context3(codec);
	if (!cc || avcodec_parameters_to_context(cc, fc->streams[si]->codecpar) < 0 || avcodec_open2(cc, codec, NULL) < 0) { set_err(r, "This station sends sound in a form we can't play."); result = -1; goto out; }
	if (atomic_load(&r->stop)) { result = 0; goto out; } // (stopped while it connected: the sound's left for the next station)
	int mixer = mixer_rate(), rate = mixer ? mixer : cc->sample_rate;
	int pe = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0);
	if (pe < 0 || snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, rate, 1, 500000) < 0) {
		if (pcm) snd_pcm_close(pcm);
		pcm = NULL;
		// in use (a DAC in Direct mode, AirPlay letting go of it a moment ago): tried again; anything else isn't worth it
		if (pe == -EBUSY) { set_err(r, "The OpenFrame's sound is in use."); goto out; }
		set_err(r, "The OpenFrame's sound isn't available.");
		result = -1;
		goto out;
	}
	bool first = true, sound_gone = false;
	while (!atomic_load(&r->stop) && !sound_gone) {
		e = av_read_frame(fc, pk);
		if (e < 0) break; // (ended, or gone: tried again)
		if (pk->stream_index == si && avcodec_send_packet(cc, pk) >= 0) {
			while (!sound_gone && avcodec_receive_frame(cc, fr) >= 0) {
				if (!conv_for(&cv, fr, rate)) { set_err(r, "This station sends sound in a form we can't play."); result = -1; av_packet_unref(pk); goto out; }
				int n = swr_get_out_samples(cv.swr, fr->nb_samples);
				if (n > bufcap) {
					int16_t *nb = realloc(buf, (size_t)n * 2 * sizeof *buf);
					if (!nb) break;
					buf = nb;
					bufcap = n;
				}
				n = swr_convert(cv.swr, (uint8_t **)&buf, n, (const uint8_t **)fr->extended_data, fr->nb_samples);
				for (int off = 0; n > 0 && !atomic_load(&r->stop);) {
					snd_pcm_sframes_t w = snd_pcm_writei(pcm, buf + off * 2, n);
					if (w < 0) { if (snd_pcm_recover(pcm, (int)w, 1) < 0) { sound_gone = true; break; } continue; } // (gone: a DAC unplugged, say)
					off += (int)w;
					n -= (int)w;
				}
				if (first && !sound_gone) { first = false; set_err(r, ""); set_state(r, P_PLAYING); }
			}
		}
		av_packet_unref(pk);
		title_from_icy(r, fc);
	}
	result = atomic_load(&r->stop) ? 0 : 1;
	if (result) set_err(r, sound_gone ? "The OpenFrame's sound went away." : "The station stopped sending.");
out:
	if (pcm) { snd_pcm_drop(pcm); snd_pcm_close(pcm); }
	swr_free(&cv.swr);
	av_channel_layout_uninit(&cv.in);
	avcodec_free_context(&cc);
	av_packet_free(&pk);
	av_frame_free(&fr);
	free(buf);
	avformat_close_input(&fc);
	return result;
}

// Done with a run: the second of it and us to say so frees it
static void let_go(struct run *r) {
	if (atomic_exchange(&r->let_go, true)) free(r);
}

static void *run(void *arg) {
	struct run *r = arg;
	// Tried again a few times: a station's server, or the network, may be gone for a moment, and
	// a tuner may be busy just as another's let go. Each failure in a row waits longer.
	int fails = 0;
	while (!atomic_load(&r->stop)) {
		int res = play_once(r);
		if (res <= 0 || atomic_load(&r->stop)) { if (res < 0) set_state(r, P_FAILED); break; }
		if (atomic_load(&state) == P_PLAYING) fails = 0; // (it played: the count starts again)
		if (++fails > 4) { set_state(r, P_FAILED); break; }
		set_state(r, P_CONNECTING);
		set_title(r, "");
		if (!nap(r, fails * 1500)) break;
	}
	let_go(r);
	return NULL;
}

void player_init(int wake_fd) {
	wake = wake_fd;
	av_log_set_level(AV_LOG_QUIET);
}

void player_stop(void) {
	if (!cur) return;
	struct run *r = cur;
	cur = NULL;
	pthread_mutex_lock(&mu);
	gen++; // (nothing it says now counts)
	atomic_store(&state, P_STOPPED);
	title[0] = 0;
	title_gen++;
	pthread_mutex_unlock(&mu);
	atomic_store(&r->stop, true);
	// a moment for it to let go of the sound (the next station may want it: a DAC in Direct mode takes one at a time), then it's left to finish
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t); // (not the wall clock, which NTP may set back as the OpenFrame starts)
	t.tv_nsec += 600 * 1000000L;
	if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
	if (pthread_clockjoin_np(r->th, NULL, CLOCK_MONOTONIC, &t) == 0) free(r);
	else { pthread_detach(r->th); let_go(r); }
}

void player_play(const char *u, bool tuner) {
	player_stop();
	struct run *r = calloc(1, sizeof *r);
	pthread_mutex_lock(&mu);
	err = r ? "" : "We couldn't start playing.";
	atomic_store(&state, r ? P_CONNECTING : P_FAILED);
	if (r) r->gen = gen;
	pthread_mutex_unlock(&mu);
	poke();
	if (!r) return;
	snprintf(r->url, sizeof r->url, "%s", u);
	r->tuner = tuner;
	if (pthread_create(&r->th, NULL, run, r) != 0) {
		free(r);
		pthread_mutex_lock(&mu);
		err = "We couldn't start playing.";
		atomic_store(&state, P_FAILED);
		pthread_mutex_unlock(&mu);
		poke();
		return;
	}
	cur = r;
}

int player_state(void) { return atomic_load(&state); }

const char *player_error(void) {
	pthread_mutex_lock(&mu);
	const char *e = err;
	pthread_mutex_unlock(&mu);
	return e;
}

bool player_title(char *out, size_t n, uint64_t *seen) {
	pthread_mutex_lock(&mu);
	bool changed = *seen != title_gen;
	*seen = title_gen;
	snprintf(out, n, "%s", title);
	pthread_mutex_unlock(&mu);
	return changed;
}

/* ---- probing an address before it's added: does it play, and what does it call itself ---- */

// (its thread's own, as a run's is: let go of by both it and us, the second freeing it)
struct probe {
	pthread_t th;
	atomic_bool stop, let_go;
	atomic_int res;            // 0 still going, 1 it plays, -1 it doesn't
	char url[1024], name[128];
};
static struct probe *pr;

static void probe_let_go(struct probe *q) {
	if (atomic_exchange(&q->let_go, true)) free(q);
}

static void *probe_run(void *arg) {
	struct probe *q = arg;
	AVFormatContext *fc = avformat_alloc_context();
	int res = -1;
	if (!fc) goto done;
	fc->interrupt_callback = (AVIOInterruptCB){ interrupted, &q->stop };
	AVDictionary *o = open_options();
	av_dict_set(&o, "rw_timeout", "8000000", 0);
	if (avformat_open_input(&fc, q->url, NULL, &o) < 0) { av_dict_free(&o); goto done; }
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
					snprintf(q->name, sizeof q->name, "%.*s", (int)(len < sizeof q->name ? len : sizeof q->name - 1), p);
				}
				av_free(h);
			}
		}
	}
	avformat_close_input(&fc);
done:
	atomic_store(&q->res, res);
	poke();
	probe_let_go(q);
	return NULL;
}

void probe_cancel(void) {
	if (!pr) return;
	atomic_store(&pr->stop, true);
	pthread_detach(pr->th); // (left to finish: a name being looked up can't be cut short)
	probe_let_go(pr);
	pr = NULL;
}

void probe_start(const char *u) {
	probe_cancel();
	struct probe *q = calloc(1, sizeof *q);
	if (!q) return;
	snprintf(q->url, sizeof q->url, "%s", u);
	if (pthread_create(&q->th, NULL, probe_run, q) != 0) { free(q); return; }
	pr = q;
}

int probe_result(char *name, size_t n) {
	if (!pr) return -1; // (it couldn't be started)
	int r = atomic_load(&pr->res);
	if (!r) return 0;
	if (r > 0) snprintf(name, n, "%s", pr->name);
	pthread_detach(pr->th);
	probe_let_go(pr);
	pr = NULL;
	return r;
}
