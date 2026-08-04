/*
 * OBS AirPlay Source - Uses UxPlay's raop library (v1.73.x) for the full
 * AirPlay 2 mirroring protocol (FairPlay, pairing, encryption)
 * and FFmpeg for video/audio decoding.
 */

#include "airplay-source.h"
#include "video-decoder.h"
#include "audio-decoder.h"

#include <obs-module.h>
#include <util/platform.h>

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

/* UxPlay's raop API */
#include "raop.h"
#include "dnssd.h"
#include "stream.h"
#include "logger.h"

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <process.h>
#define getpid _getpid
#endif

/* Fixed network ports so installers can open firewall rules for them.
 * TCP: mirror data, RTSP/http. UDP: timing, control, audio data. */
#define AIRPLAY_TCP_MIRROR 7100
#define AIRPLAY_TCP_RTSP 7000
#define AIRPLAY_UDP_TIMING 7011
#define AIRPLAY_UDP_CONTROL 6001
#define AIRPLAY_UDP_DATA 6000

#define MAX_VIDEO_PACKET_SIZE (32 * 1024 * 1024)
#define MAX_AUDIO_PACKET_SIZE (1024 * 1024)
#define MAX_AUDIO_FRAMES_PER_PACKET 8192
#define MAX_TIMESTAMP_DRIFT_NS 3000000000ULL

struct airplay_source {
	obs_source_t *source;

	/* UxPlay components */
	raop_t *raop;
	dnssd_t *dnssd;
	bool dnssd_raop_registered;
	bool dnssd_airplay_registered;

	/* Decoders */
	struct video_decoder *vdec;
	struct audio_decoder *adec;
	pthread_mutex_t video_mutex;
	pthread_mutex_t audio_mutex;
	pthread_mutex_t timestamp_mutex;
	bool video_mutex_ready;
	bool audio_mutex_ready;
	bool timestamp_mutex_ready;

	/* Settings */
	char server_name[256];
	bool use_random_mac;
	int cfg_width;
	int cfg_height;
	int cfg_fps;
	int cfg_max_fps;

	/* State */
	volatile LONG width;
	volatile LONG height;
	volatile LONG open_connections;
	volatile LONG stopping;
	int video_frame_count;

	/* Converts AirPlay wall-clock timestamps to OBS monotonic time. */
	bool timestamp_anchor_set;
	uint64_t remote_timestamp_anchor;
	uint64_t local_timestamp_anchor;

	/* Audio diagnostics */
	int audio_pkts;
	int audio_fails;
	bool audio_output_logged;
	bool warned_no_adec;
	bool warned_audio_ct;
	bool warned_h265;
};

static bool is_stopping(struct airplay_source *ctx)
{
	return !ctx || InterlockedCompareExchange(&ctx->stopping, 0, 0) != 0;
}

static uint64_t timestamp_diff(uint64_t a, uint64_t b)
{
	return a > b ? a - b : b - a;
}

static void reset_timestamp_mapper(struct airplay_source *ctx)
{
	if (!ctx || !ctx->timestamp_mutex_ready)
		return;

	pthread_mutex_lock(&ctx->timestamp_mutex);
	ctx->timestamp_anchor_set = false;
	ctx->remote_timestamp_anchor = 0;
	ctx->local_timestamp_anchor = 0;
	pthread_mutex_unlock(&ctx->timestamp_mutex);
}

static uint64_t map_timestamp(struct airplay_source *ctx, uint64_t remote_ts)
{
	uint64_t now = os_gettime_ns();
	if (!ctx || !ctx->timestamp_mutex_ready || !remote_ts)
		return now;

	pthread_mutex_lock(&ctx->timestamp_mutex);

	uint64_t mapped = now;
	if (!ctx->timestamp_anchor_set) {
		ctx->timestamp_anchor_set = true;
		ctx->remote_timestamp_anchor = remote_ts;
		ctx->local_timestamp_anchor = now;
	} else if (remote_ts >= ctx->remote_timestamp_anchor) {
		uint64_t delta = remote_ts - ctx->remote_timestamp_anchor;
		if (UINT64_MAX - ctx->local_timestamp_anchor >= delta)
			mapped = ctx->local_timestamp_anchor + delta;
	} else {
		uint64_t delta = ctx->remote_timestamp_anchor - remote_ts;
		if (ctx->local_timestamp_anchor >= delta)
			mapped = ctx->local_timestamp_anchor - delta;
	}

	/* Re-anchor after a clock jump or malformed timestamp. */
	if (timestamp_diff(mapped, now) > MAX_TIMESTAMP_DRIFT_NS) {
		ctx->remote_timestamp_anchor = remote_ts;
		ctx->local_timestamp_anchor = now;
		mapped = now;
	}

	pthread_mutex_unlock(&ctx->timestamp_mutex);
	return mapped;
}

/* ---------- MAC address helpers ---------- */

static void generate_random_mac(char *mac, size_t len)
{
	srand((unsigned)(time(NULL) * getpid()));
	int octet = (rand() % 64) << 2 | 0x02; /* locally administered */
	snprintf(mac, len, "%02x:%02x:%02x:%02x:%02x:%02x",
		 octet, rand() % 256, rand() % 256,
		 rand() % 256, rand() % 256, rand() % 256);
}

static void parse_hw_addr(const char *str, char *hw, int *hw_len)
{
	*hw_len = 0;
	for (size_t i = 0; i < strlen(str) && *hw_len < 6; i += 3) {
		hw[(*hw_len)++] = (char)strtol(str + i, NULL, 16);
	}
}

/* ---------- UxPlay callbacks ---------- */

static void cb_conn_init(void *cls)
{
	struct airplay_source *ctx = cls;
	if (is_stopping(ctx))
		return;

	LONG open = InterlockedIncrement(&ctx->open_connections);
	if (open == 1)
		reset_timestamp_mapper(ctx);

	if (ctx->audio_mutex_ready) {
		pthread_mutex_lock(&ctx->audio_mutex);
		ctx->audio_pkts = 0;
		ctx->audio_fails = 0;
		ctx->audio_output_logged = false;
		pthread_mutex_unlock(&ctx->audio_mutex);
	}
	blog(LOG_INFO, "[AirPlay] Connection init (open: %ld)", open);
}

static void cb_conn_destroy(void *cls)
{
	struct airplay_source *ctx = cls;
	if (!ctx)
		return;

	LONG open = InterlockedDecrement(&ctx->open_connections);
	if (open < 0) {
		InterlockedExchange(&ctx->open_connections, 0);
		open = 0;
	}
	blog(LOG_INFO, "[AirPlay] Connection destroy (open: %ld)", open);
	if (open == 0 && !is_stopping(ctx))
		obs_source_output_video(ctx->source, NULL);
}

static void cb_conn_reset(void *cls, int reason)
{
	struct airplay_source *ctx = cls;
	if (is_stopping(ctx))
		return;
	blog(LOG_WARNING, "[AirPlay] Connection reset (reason=%d)", reason);
	obs_source_output_video(ctx->source, NULL);
}

static void cb_conn_teardown(void *cls, bool *t96, bool *t110)
{
	(void)cls;
	if (!t96 || !t110)
		return;
	blog(LOG_INFO, "[AirPlay] Connection teardown (audio=%d video=%d)",
	     (int)*t96, (int)*t110);
}

static void cb_conn_feedback(void *cls)
{
	(void)cls; /* client keep-alive, ~2s interval */
}

static void cb_video_process(void *cls, raop_ntp_t *ntp,
			     video_decode_struct *data)
{
	(void)ntp;
	struct airplay_source *ctx = cls;
	if (is_stopping(ctx) || !data || !data->data || data->data_len <= 0 ||
	    data->data_len > MAX_VIDEO_PACKET_SIZE || !ctx->video_mutex_ready)
		return;

	pthread_mutex_lock(&ctx->video_mutex);
	if (is_stopping(ctx) || !ctx->vdec) {
		pthread_mutex_unlock(&ctx->video_mutex);
		return;
	}

	if (data->is_h265) {
		if (!ctx->warned_h265) {
			ctx->warned_h265 = true;
			blog(LOG_ERROR, "[AirPlay] H265 video not supported");
		}
		pthread_mutex_unlock(&ctx->video_mutex);
		return;
	}

	if (ctx->video_frame_count < 5) {
		blog(LOG_INFO, "[AirPlay] video_process: %d bytes, %d NALs, ntp=%llu",
		     data->data_len, data->nal_count,
		     (unsigned long long)data->ntp_time_local);
	}

	uint64_t timestamp = map_timestamp(ctx, data->ntp_time_local);
	struct decoded_frame frame = {0};
	if (!video_decoder_decode(ctx->vdec, data->data, data->data_len,
				  timestamp, &frame)) {
		if (ctx->video_frame_count < 5)
			blog(LOG_WARNING, "[AirPlay] video decode FAILED");
		pthread_mutex_unlock(&ctx->video_mutex);
		return;
	}
	ctx->video_frame_count++;

	struct obs_source_frame obs_frame = {0};
	obs_frame.format = VIDEO_FORMAT_RGBA;
	obs_frame.width = frame.width;
	obs_frame.height = frame.height;
	obs_frame.timestamp = frame.pts > 0 ? (uint64_t)frame.pts : timestamp;

	obs_frame.data[0] = frame.data[0];
	obs_frame.linesize[0] = frame.linesize[0];

	obs_source_output_video(ctx->source, &obs_frame);

	InterlockedExchange(&ctx->width, frame.width);
	InterlockedExchange(&ctx->height, frame.height);
	pthread_mutex_unlock(&ctx->video_mutex);
}

static void cb_video_pause(void *cls)
{
	(void)cls;
}

static void cb_video_resume(void *cls)
{
	(void)cls;
}

static void cb_video_reset(void *cls, reset_type_t reset_type)
{
	struct airplay_source *ctx = cls;
	if (is_stopping(ctx))
		return;
	blog(LOG_INFO, "[AirPlay] video reset (type=%d)", (int)reset_type);
	obs_source_output_video(ctx->source, NULL);
}

static int cb_video_set_codec(void *cls, video_codec_t codec)
{
	(void)cls;
	if (codec == VIDEO_CODEC_H264)
		return 0;
	/* refuse H265 so the client falls back to H264 */
	blog(LOG_WARNING, "[AirPlay] client offered codec %d, requesting H264",
	     (int)codec);
	return -1;
}

static void cb_audio_process(void *cls, raop_ntp_t *ntp,
			     audio_decode_struct *data)
{
	(void)ntp;
	struct airplay_source *ctx = cls;
	if (is_stopping(ctx) || !data || !data->data || data->data_len <= 0 ||
	    data->data_len > MAX_AUDIO_PACKET_SIZE || !ctx->audio_mutex_ready)
		return;

	pthread_mutex_lock(&ctx->audio_mutex);
	if (is_stopping(ctx)) {
		pthread_mutex_unlock(&ctx->audio_mutex);
		return;
	}

	if (ctx->audio_pkts < 5 || ctx->audio_pkts % 500 == 0) {
		blog(LOG_INFO,
		     "[AirPlay] audio pkt #%d: ct=%u len=%d first=0x%02x ntp=%llu",
		     ctx->audio_pkts, data->ct, data->data_len,
		     data->data_len > 0 ? data->data[0] : 0,
		     (unsigned long long)data->ntp_time_local);
	}
	ctx->audio_pkts++;

	struct obs_source_audio obs_audio = {0};
	uint64_t timestamp = map_timestamp(ctx, data->ntp_time_local);

	if (data->ct == 1) {
		/* Raw PCM S16LE 44100 stereo - no decoder needed */
		obs_audio.data[0] = data->data;
		obs_audio.frames = (uint32_t)(data->data_len / 4);
		obs_audio.speakers = SPEAKERS_STEREO;
		obs_audio.format = AUDIO_FORMAT_16BIT;
		obs_audio.samples_per_sec = 44100;
	} else {
		if (!ctx->adec) {
			if (!ctx->warned_no_adec) {
				ctx->warned_no_adec = true;
				blog(LOG_ERROR,
				     "[AirPlay] audio decoder missing - no audio");
			}
			goto done;
		}

		if (!audio_decoder_set_format(ctx->adec, data->ct)) {
			if (!ctx->warned_audio_ct) {
				ctx->warned_audio_ct = true;
				blog(LOG_ERROR,
				     "[AirPlay] cannot decode audio ct=%u",
				     data->ct);
			}
			goto done;
		}

		struct decoded_audio audio = {0};
		if (!audio_decoder_decode(ctx->adec, data->data,
					  data->data_len,
					  timestamp, &audio)) {
			if (ctx->audio_fails < 10)
				blog(LOG_WARNING,
				     "[AirPlay] audio decode failed (pkt %d, ct=%u, len=%d)",
				     ctx->audio_pkts, data->ct, data->data_len);
			ctx->audio_fails++;
			goto done;
		}

		obs_audio.data[0] = audio.data;
		obs_audio.frames = (uint32_t)audio.samples;
		obs_audio.speakers = (audio.channels == 2) ? SPEAKERS_STEREO
							   : SPEAKERS_MONO;
		obs_audio.format = AUDIO_FORMAT_FLOAT;
		obs_audio.samples_per_sec = (uint32_t)audio.sample_rate;
		if (audio.pts > 0)
			timestamp = audio.pts;
	}

	if (!obs_audio.data[0] || !obs_audio.frames ||
	    obs_audio.frames > MAX_AUDIO_FRAMES_PER_PACKET ||
	    obs_audio.samples_per_sec < 8000 ||
	    obs_audio.samples_per_sec > 192000)
		goto done;

	obs_audio.timestamp = timestamp;

	if (!ctx->audio_output_logged) {
		ctx->audio_output_logged = true;
		blog(LOG_INFO,
		     "[AirPlay] audio flowing: ct=%u %u Hz, %u frames/pkt",
		     data->ct, obs_audio.samples_per_sec, obs_audio.frames);
	}

	obs_source_output_audio(ctx->source, &obs_audio);

done:
	pthread_mutex_unlock(&ctx->audio_mutex);
}

static void cb_audio_flush(void *cls) { (void)cls; }
static void cb_video_flush(void *cls) { (void)cls; }
static void cb_audio_set_volume(void *cls, float v) { (void)cls; (void)v; }

static double cb_audio_set_client_volume(void *cls)
{
	(void)cls;
	return 0.0; /* dB attenuation: 0 = full volume */
}

static void cb_audio_set_metadata(void *cls, const void *b, int l)
{
	(void)cls; (void)b; (void)l;
}

static void cb_audio_get_format(void *cls, unsigned char *ct,
				unsigned short *spf, bool *usingScreen,
				bool *isMedia, uint64_t *audioFormat)
{
	/* Informational: the client tells us the negotiated audio format.
	 * Never write to *ct - it is passed on to the RTP layer. */
	(void)cls;
	if (!ct || !spf || !usingScreen || !isMedia || !audioFormat)
		return;
	blog(LOG_INFO,
	     "[AirPlay] audio format: ct=%u spf=%u usingScreen=%d isMedia=%d audioFormat=0x%llx",
	     *ct, *spf, (int)*usingScreen, (int)*isMedia,
	     (unsigned long long)*audioFormat);
}

static void cb_video_report_size(void *cls, float *ws, float *hs,
				 float *w, float *h)
{
	struct airplay_source *ctx = cls;
	if (is_stopping(ctx) || !ws || !hs || !w || !h)
		return;
	if (*ws <= 0.0f || *hs <= 0.0f || *ws > 8192.0f || *hs > 8192.0f)
		return;
	InterlockedExchange(&ctx->width, (LONG)*ws);
	InterlockedExchange(&ctx->height, (LONG)*hs);
	blog(LOG_INFO, "[AirPlay] Video size: %.0fx%.0f (source) %.0fx%.0f",
	     *ws, *hs, *w, *h);
}

static void cb_log(void *cls, int level, const char *msg)
{
	(void)cls;
	if (!msg)
		return;
	int obs_level = LOG_DEBUG;
	if (level <= LOGGER_ERR) obs_level = LOG_ERROR;
	else if (level <= LOGGER_WARNING) obs_level = LOG_WARNING;
	else if (level <= LOGGER_INFO) obs_level = LOG_INFO;
	blog(obs_level, "[AirPlay-UxPlay] %s", msg);
}

/* ---------- Server lifecycle ---------- */

static void stop_server(struct airplay_source *ctx);

static bool start_server(struct airplay_source *ctx)
{
	if (!ctx || !ctx->video_mutex_ready || !ctx->audio_mutex_ready ||
	    !ctx->timestamp_mutex_ready)
		return false;

	InterlockedExchange(&ctx->stopping, 0);
	InterlockedExchange(&ctx->open_connections, 0);
	reset_timestamp_mapper(ctx);

	raop_callbacks_t cbs;
	memset(&cbs, 0, sizeof(cbs));
	cbs.cls = ctx;
	cbs.conn_init = cb_conn_init;
	cbs.conn_destroy = cb_conn_destroy;
	cbs.conn_reset = cb_conn_reset;
	cbs.conn_teardown = cb_conn_teardown;
	cbs.conn_feedback = cb_conn_feedback;
	cbs.audio_process = cb_audio_process;
	cbs.video_process = cb_video_process;
	cbs.video_pause = cb_video_pause;
	cbs.video_resume = cb_video_resume;
	cbs.video_reset = cb_video_reset;
	cbs.video_set_codec = cb_video_set_codec;
	cbs.audio_flush = cb_audio_flush;
	cbs.video_flush = cb_video_flush;
	cbs.audio_set_volume = cb_audio_set_volume;
	cbs.audio_set_client_volume = cb_audio_set_client_volume;
	cbs.audio_get_format = cb_audio_get_format;
	cbs.video_report_size = cb_video_report_size;
	cbs.audio_set_metadata = cb_audio_set_metadata;

	ctx->raop = raop_init(&cbs);
	if (!ctx->raop) {
		blog(LOG_ERROR, "[AirPlay] raop_init failed");
		return false;
	}

	raop_set_log_callback(ctx->raop, cb_log, NULL);
	raop_set_log_level(ctx->raop, LOGGER_INFO);

	/* MAC address - random to avoid exposing the real adapter MAC;
	 * also seeds the pairing key generation in raop_init2 */
	char mac_str[18] = {0};
	generate_random_mac(mac_str, sizeof(mac_str));
	blog(LOG_INFO, "[AirPlay] using MAC: %s", mac_str);

	/* nohold=1: a new client takes over from the connected one.
	 * keyfile="": ephemeral pairing key (must not be NULL) */
	if (raop_init2(ctx->raop, 1, mac_str, "") != 0) {
		blog(LOG_ERROR, "[AirPlay] raop_init2 failed");
		/* raop_destroy cannot be used before init2 creates httpd because
		 * UxPlay 1.73 asserts on a NULL httpd. */
		free(ctx->raop);
		ctx->raop = NULL;
		return false;
	}

	if (ctx->cfg_width > 0)
		raop_set_plist(ctx->raop, "width", ctx->cfg_width);
	if (ctx->cfg_height > 0)
		raop_set_plist(ctx->raop, "height", ctx->cfg_height);
	if (ctx->cfg_fps > 0)
		raop_set_plist(ctx->raop, "refreshRate", ctx->cfg_fps);
	if (ctx->cfg_max_fps > 0)
		raop_set_plist(ctx->raop, "maxFPS", ctx->cfg_max_fps);

	unsigned short tcp[2] = {AIRPLAY_TCP_MIRROR, AIRPLAY_TCP_RTSP};
	unsigned short udp[3] = {AIRPLAY_UDP_TIMING, AIRPLAY_UDP_CONTROL,
				 AIRPLAY_UDP_DATA};
	raop_set_tcp_ports(ctx->raop, tcp);
	raop_set_udp_ports(ctx->raop, udp);

	unsigned short port = raop_get_port(ctx->raop);
	blog(LOG_INFO, "[AirPlay] calling raop_start_httpd (port %d)...", port);
	int start_ret = raop_start_httpd(ctx->raop, &port);
	if (start_ret < 0) {
		/* pinned port may be busy - retry with a dynamic port */
		blog(LOG_WARNING,
		     "[AirPlay] raop_start_httpd failed on port %d, retrying dynamic",
		     port);
		port = 0;
		start_ret = raop_start_httpd(ctx->raop, &port);
	}
	if (start_ret < 0) {
		blog(LOG_ERROR, "[AirPlay] raop_start_httpd failed: %d", start_ret);
		raop_destroy(ctx->raop);
		ctx->raop = NULL;
		return false;
	}
	raop_set_port(ctx->raop, port);
	blog(LOG_INFO, "[AirPlay] raop httpd OK on port %d", port);

	/* Give the httpd thread a moment to stabilize */
	Sleep(100);

	char hw[6];
	int hw_len = 0;
	parse_hw_addr(mac_str, hw, &hw_len);

	blog(LOG_INFO, "[AirPlay] calling dnssd_init...");
	int err = 0;
	ctx->dnssd = dnssd_init(ctx->server_name,
				(int)strlen(ctx->server_name),
				hw, hw_len, &err, 0 /* no pin/password */);
	if (err || !ctx->dnssd) {
		blog(LOG_ERROR, "[AirPlay] dnssd_init failed (err=%d)", err);
		if (ctx->dnssd) {
			dnssd_destroy(ctx->dnssd);
			ctx->dnssd = NULL;
		}
		raop_destroy(ctx->raop);
		ctx->raop = NULL;
		return false;
	}

	raop_set_dnssd(ctx->raop, ctx->dnssd);

	int raop_reg = dnssd_register_raop(ctx->dnssd, port);
	ctx->dnssd_raop_registered = raop_reg == 0;
	/* the airplay service must point at the same httpd port */
	int airplay_reg = dnssd_register_airplay(ctx->dnssd, port);
	ctx->dnssd_airplay_registered = airplay_reg == 0;
	if (!ctx->dnssd_raop_registered || !ctx->dnssd_airplay_registered) {
		blog(LOG_ERROR,
		     "[AirPlay] Bonjour registration failed (raop=%d airplay=%d)",
		     raop_reg, airplay_reg);
		stop_server(ctx);
		return false;
	}

	blog(LOG_INFO, "[AirPlay] Server started: '%s' port=%d mac=%s",
	     ctx->server_name, port, mac_str);

	return true;
}

static void stop_server(struct airplay_source *ctx)
{
	if (!ctx)
		return;

	InterlockedExchange(&ctx->stopping, 1);

	/* Join HTTP/RTP callbacks before unregistering Bonjour: UxPlay request
	 * handlers can read dnssd data, and unregistering releases that data. */
	if (ctx->raop)
		raop_stop_httpd(ctx->raop);

	if (ctx->dnssd && ctx->dnssd_raop_registered) {
		dnssd_unregister_raop(ctx->dnssd);
		ctx->dnssd_raop_registered = false;
	}
	if (ctx->dnssd && ctx->dnssd_airplay_registered) {
		dnssd_unregister_airplay(ctx->dnssd);
		ctx->dnssd_airplay_registered = false;
	}
	if (ctx->raop) {
		raop_destroy(ctx->raop);
		ctx->raop = NULL;
	}
	if (ctx->dnssd) {
		dnssd_destroy(ctx->dnssd);
		ctx->dnssd = NULL;
	}
}

/* ---------- Helpers ---------- */

static void parse_resolution(const char *res_str, int *w, int *h)
{
	*w = 0;
	*h = 0;
	if (!res_str || strcmp(res_str, "0x0") == 0)
		return;

	int parsed_w = 0;
	int parsed_h = 0;
	char trailing = '\0';
	if (sscanf(res_str, "%dx%d%c", &parsed_w, &parsed_h, &trailing) != 2 ||
	    parsed_w <= 0 || parsed_h <= 0 || parsed_w > 8192 ||
	    parsed_h > 8192)
		return;

	*w = parsed_w;
	*h = parsed_h;
}

static bool init_source_mutexes(struct airplay_source *ctx)
{
	if (pthread_mutex_init(&ctx->video_mutex, NULL) != 0)
		return false;
	ctx->video_mutex_ready = true;

	if (pthread_mutex_init(&ctx->audio_mutex, NULL) != 0)
		return false;
	ctx->audio_mutex_ready = true;

	if (pthread_mutex_init(&ctx->timestamp_mutex, NULL) != 0)
		return false;
	ctx->timestamp_mutex_ready = true;
	return true;
}

static void destroy_source_mutexes(struct airplay_source *ctx)
{
	if (ctx->timestamp_mutex_ready) {
		pthread_mutex_destroy(&ctx->timestamp_mutex);
		ctx->timestamp_mutex_ready = false;
	}
	if (ctx->audio_mutex_ready) {
		pthread_mutex_destroy(&ctx->audio_mutex);
		ctx->audio_mutex_ready = false;
	}
	if (ctx->video_mutex_ready) {
		pthread_mutex_destroy(&ctx->video_mutex);
		ctx->video_mutex_ready = false;
	}
}

/* ---------- OBS Source API ---------- */

static const char *airplay_get_name(void *unused)
{
	(void)unused;
	return "AirPlay Receiver";
}

static void *airplay_create(obs_data_t *settings, obs_source_t *source)
{
	struct airplay_source *ctx = bzalloc(sizeof(struct airplay_source));
	if (!ctx || !settings || !source) {
		bfree(ctx);
		return NULL;
	}

	ctx->source = source;
	ctx->width = 1920;
	ctx->height = 1080;

	if (!init_source_mutexes(ctx)) {
		blog(LOG_ERROR, "[AirPlay] synchronization initialization failed");
		destroy_source_mutexes(ctx);
		bfree(ctx);
		return NULL;
	}

	ctx->vdec = video_decoder_create();
	ctx->adec = audio_decoder_create();
	if (!ctx->vdec)
		blog(LOG_ERROR, "[AirPlay] video decoder create failed");
	if (!ctx->adec)
		blog(LOG_ERROR, "[AirPlay] audio decoder create failed");

	const char *name = obs_data_get_string(settings, "server_name");
	strncpy(ctx->server_name,
		(name && *name) ? name : "OBS AirPlay",
		sizeof(ctx->server_name) - 1);
	ctx->use_random_mac = obs_data_get_bool(settings, "use_random_mac");

	const char *res = obs_data_get_string(settings, "resolution");
	parse_resolution(res, &ctx->cfg_width, &ctx->cfg_height);

	int fps_val = (int)obs_data_get_int(settings, "fps_preset");
	if (fps_val < 1 || fps_val > 240)
		fps_val = 60;
	ctx->cfg_fps = fps_val;
	ctx->cfg_max_fps = fps_val;

	if (!start_server(ctx)) {
		blog(LOG_ERROR, "[AirPlay] Failed to start server");
	}

	return ctx;
}

static void airplay_destroy(void *data)
{
	struct airplay_source *ctx = data;
	if (!ctx) return;

	stop_server(ctx);

	if (ctx->vdec) video_decoder_destroy(ctx->vdec);
	if (ctx->adec) audio_decoder_destroy(ctx->adec);

	destroy_source_mutexes(ctx);
	bfree(ctx);
}

static void airplay_update(void *data, obs_data_t *settings)
{
	struct airplay_source *ctx = data;
	if (!ctx || !settings)
		return;

	const char *name = obs_data_get_string(settings, "server_name");
	bool random_mac = obs_data_get_bool(settings, "use_random_mac");
	const char *res = obs_data_get_string(settings, "resolution");
	int fps = (int)obs_data_get_int(settings, "fps_preset");
	if (fps < 1 || fps > 240)
		fps = 60;

	int w = 0, h = 0;
	parse_resolution(res, &w, &h);

	bool need_restart = false;

	if (name && strcmp(ctx->server_name, name) != 0) {
		strncpy(ctx->server_name, name,
			sizeof(ctx->server_name) - 1);
		need_restart = true;
	}
	if (ctx->use_random_mac != random_mac) {
		ctx->use_random_mac = random_mac;
		need_restart = true;
	}
	if (ctx->cfg_width != w || ctx->cfg_height != h) {
		ctx->cfg_width = w;
		ctx->cfg_height = h;
		need_restart = true;
	}
	if (ctx->cfg_fps != fps) {
		ctx->cfg_fps = fps;
		ctx->cfg_max_fps = fps;
		need_restart = true;
	}

	if (need_restart) {
		stop_server(ctx);
		start_server(ctx);
	}
}

static obs_properties_t *airplay_get_properties(void *data)
{
	(void)data;
	obs_properties_t *p = obs_properties_create();

	obs_properties_add_text(p, "server_name", "Server Name",
				OBS_TEXT_DEFAULT);

	obs_property_t *res = obs_properties_add_list(p, "resolution",
		"Resolution", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(res, "Source (device native)", "0x0");
	obs_property_list_add_string(res, "1920x1080 (1080p)", "1920x1080");
	obs_property_list_add_string(res, "1280x720 (720p)", "1280x720");
	obs_property_list_add_string(res, "3840x2160 (4K)", "3840x2160");
	obs_property_list_add_string(res, "2560x1440 (1440p)", "2560x1440");

	obs_property_t *fps = obs_properties_add_list(p, "fps_preset",
		"FPS", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(fps, "60 FPS", 60);
	obs_property_list_add_int(fps, "30 FPS", 30);
	obs_property_list_add_int(fps, "120 FPS", 120);
	obs_property_list_add_int(fps, "24 FPS", 24);

	obs_properties_add_bool(p, "use_random_mac",
				"Use Random MAC Address");

	return p;
}

static void airplay_get_defaults(obs_data_t *s)
{
	obs_data_set_default_string(s, "server_name", "OBS AirPlay");
	obs_data_set_default_string(s, "resolution", "0x0");
	obs_data_set_default_int(s, "fps_preset", 60);
	obs_data_set_default_bool(s, "use_random_mac", true);
}

static uint32_t airplay_get_width(void *data)
{
	struct airplay_source *ctx = data;
	LONG width = ctx ? InterlockedCompareExchange(&ctx->width, 0, 0) : 0;
	return width > 0 ? (uint32_t)width : 0;
}

static uint32_t airplay_get_height(void *data)
{
	struct airplay_source *ctx = data;
	LONG height = ctx ? InterlockedCompareExchange(&ctx->height, 0, 0) : 0;
	return height > 0 ? (uint32_t)height : 0;
}

/* ---------- Register ---------- */
void airplay_source_register(void)
{
	struct obs_source_info info = {0};
	info.id = "airplay_receiver_source";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO |
			    OBS_SOURCE_DO_NOT_DUPLICATE;
	info.get_name = airplay_get_name;
	info.create = airplay_create;
	info.destroy = airplay_destroy;
	info.update = airplay_update;
	info.get_properties = airplay_get_properties;
	info.get_defaults = airplay_get_defaults;
	info.get_width = airplay_get_width;
	info.get_height = airplay_get_height;
	info.icon_type = OBS_ICON_TYPE_DESKTOP_CAPTURE;

	obs_register_source(&info);
}
