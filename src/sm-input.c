#include "sm-internal.h"

#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <limits.h>
#include <string.h>

#define OPEN_TIMEOUT_NS   SM_SEC(10)
#define SWITCH_SILENCE_NS SM_SEC(1)
#define EPOCH_GRACE_NS    SM_MS(1500)
#define STALE_DRAIN_NS    SM_MS(500) /* see the read loop */
#define NS_TB            ((AVRational){1, 1000000000})

struct sm_input {
	struct smooth_media_source *s;
	AVFormatContext *fmt;
	int64_t deadline;

	int vidx, aidx;
	int64_t vlast, alast;
	bool v_new_session, a_new_session;
	uint32_t v_epoch, a_epoch;
	bool v_epoch_set, a_epoch_set;
	struct timeline_stream vts, ats;
	AVCodecParameters *vpar_sent;
	int64_t v_last_dts;

	/* audio decoding */
	AVCodecParameters *apar;
	AVCodecContext *adec;
	AVFrame *aframe;
	SwrContext *swr;
	AVChannelLayout swr_layout;
	int swr_rate;
	int swr_fmt;
	float *conv[AUDIO_RING_MAX_CH];
	int conv_cap;
	int64_t a_next_m;

	/* per-second input stats */
	int64_t stat_t0;
	int64_t stat_bytes;
	int stat_vframes;
};

static int interrupt_cb(void *opaque)
{
	struct sm_input *in = opaque;
	if (os_atomic_load_bool(&in->s->stop))
		return 1;
	return in->deadline && sm_now() > in->deadline;
}

static const char *proto_name(const char *url)
{
	if (!url)
		return "stream";
	if (!strncmp(url, "srt", 3))
		return "SRT";
	if (!strncmp(url, "rtmp", 4))
		return "RTMP";
	if (!strncmp(url, "rist", 4))
		return "RIST";
	if (!strncmp(url, "udp", 3) || !strncmp(url, "rtp", 3))
		return "UDP";
	return "stream";
}

/* FFmpeg's av_strerror cannot translate WinSock codes. */
static const char *winsock_err_str(int averr)
{
	int e = averr < 0 ? -averr : averr;
	switch (e) {
	case 10049: return "cannot assign requested address (WSAEADDRNOTAVAIL)";
	case 10061: return "connection refused (WSAECONNREFUSED)";
	case 10060: return "connection timed out (WSAETIMEDOUT)";
	case 10065: return "no route to host (WSAEHOSTUNREACH)";
	case 10051: return "network unreachable (WSAENETUNREACH)";
	case 10054: return "connection reset by peer (WSAECONNRESET)";
	case 10013: return "permission denied (WSAEACCES)";
	case 11001: return "host not found (WSAHOST_NOT_FOUND)";
	default: return NULL;
	}
}

static void err_text(int err, char *buf, size_t size)
{
	const char *w = winsock_err_str(err);
	if (w) {
		snprintf(buf, size, "%s", w);
		return;
	}
	if (av_strerror(err, buf, size) < 0)
		snprintf(buf, size, "FFmpeg error %d", err);
}

static void build_options(AVDictionary **d, const char *url, const char *opts)
{
	if (opts && *opts)
		av_dict_parse_string(d, opts, "=", " ", 0);

	/* Short probe: live feeds carry their parameters in-band, and every
	 * probed second is a second of startup (and reconnect) delay. */
	av_dict_set(d, "analyzeduration", "1500000", AV_DICT_DONT_OVERWRITE);
	av_dict_set(d, "probesize", "4000000", AV_DICT_DONT_OVERWRITE);

	if (!url)
		return;
	if (!strncmp(url, "rtmp", 4)) {
		/* Without fourCcList MediaMTX omits enhanced-RTMP video. */
		av_dict_set(d, "rtmp_enhanced_codecs", "hvc1,av01,vp09",
			    AV_DICT_DONT_OVERWRITE);
		av_dict_set(d, "rtmp_live", "live", AV_DICT_DONT_OVERWRITE);
	} else if (!strncmp(url, "rist", 4)) {
		/* libRIST may log through a freed context on fast teardown. */
		av_dict_set(d, "log_level", "-1", AV_DICT_DONT_OVERWRITE);
	} else if (!strncmp(url, "udp", 3) || !strncmp(url, "rtp", 3)) {
		av_dict_set(d, "buffer_size", "4194304", AV_DICT_DONT_OVERWRITE);
		av_dict_set(d, "overrun_nonfatal", "1", AV_DICT_DONT_OVERWRITE);
		av_dict_set(d, "fifo_size", "278876", AV_DICT_DONT_OVERWRITE);
	}
}

static void close_audio(struct sm_input *in)
{
	avcodec_free_context(&in->adec);
	avcodec_parameters_free(&in->apar);
	swr_free(&in->swr);
	av_channel_layout_uninit(&in->swr_layout);
	in->swr_rate = 0;
}

static bool open_audio(struct sm_input *in, const AVCodecParameters *par)
{
	struct smooth_media_source *s = in->s;
	close_audio(in);
	const AVCodec *codec = avcodec_find_decoder(par->codec_id);
	if (!codec) {
		SM_LOG(LOG_WARNING, "no decoder for audio codec %s",
		       avcodec_get_name(par->codec_id));
		return false;
	}
	in->adec = avcodec_alloc_context3(codec);
	in->apar = avcodec_parameters_alloc();
	if (!in->adec || !in->apar ||
	    avcodec_parameters_copy(in->apar, par) < 0 ||
	    avcodec_parameters_to_context(in->adec, par) < 0) {
		close_audio(in);
		return false;
	}
	in->adec->pkt_timebase = NS_TB;
	if (avcodec_open2(in->adec, codec, NULL) < 0) {
		SM_LOG(LOG_WARNING, "audio decoder %s failed to open",
		       codec->name);
		close_audio(in);
		return false;
	}
	pthread_mutex_lock(&s->stats_mx);
	snprintf(s->st.acodec, sizeof(s->st.acodec), "%s", codec->name);
	pthread_mutex_unlock(&s->stats_mx);
	return true;
}

static bool same_par(const AVCodecParameters *a, const AVCodecParameters *b)
{
	if (!a || !b)
		return false;
	if (a->codec_id != b->codec_id)
		return false;
	if (a->extradata_size != b->extradata_size)
		return false;
	if (a->extradata_size &&
	    memcmp(a->extradata, b->extradata, (size_t)a->extradata_size))
		return false;
	return true;
}

static bool ensure_swr(struct sm_input *in, const AVFrame *f)
{
	struct smooth_media_source *s = in->s;
	if (in->swr && in->swr_rate == f->sample_rate &&
	    in->swr_fmt == f->format &&
	    !av_channel_layout_compare(&in->swr_layout, &f->ch_layout))
		return true;

	swr_free(&in->swr);
	av_channel_layout_uninit(&in->swr_layout);
	AVChannelLayout out_layout;
	av_channel_layout_default(&out_layout, (int)s->out_ch);
	int ret = swr_alloc_set_opts2(&in->swr, &out_layout,
				      AV_SAMPLE_FMT_FLTP, (int)s->out_rate,
				      &f->ch_layout, f->format, f->sample_rate,
				      0, NULL);
	if (ret >= 0 && f->ch_layout.nb_channels == 1 && s->out_ch > 1) {
		/* A mono feed (a phone mic) goes to every speaker at full
		 * level, as OBS does for its own mono sources; FFmpeg's default
		 * would play it 3 dB quieter. LFE stays silent. */
		double matrix[8] = {0};
		for (int c = 0; c < (int)s->out_ch && c < 8; c++)
			matrix[c] = av_channel_layout_channel_from_index(
					    &out_layout, (unsigned)c) ==
						    AV_CHAN_LOW_FREQUENCY
					    ? 0.0
					    : 1.0;
		if (swr_set_matrix(in->swr, matrix, 1) < 0)
			SM_LOG(LOG_DEBUG, "mono upmix matrix not applied");
	}
	av_channel_layout_uninit(&out_layout);
	if (ret < 0 || swr_init(in->swr) < 0) {
		swr_free(&in->swr);
		return false;
	}
	av_channel_layout_copy(&in->swr_layout, &f->ch_layout);
	in->swr_rate = f->sample_rate;
	in->swr_fmt = f->format;

	pthread_mutex_lock(&s->stats_mx);
	s->st.in_sample_rate = (uint32_t)f->sample_rate;
	s->st.in_channels = f->ch_layout.nb_channels;
	pthread_mutex_unlock(&s->stats_mx);
	return true;
}

static void deliver_audio_frame(struct sm_input *in, AVFrame *f)
{
	struct smooth_media_source *s = in->s;
	if (f->nb_samples <= 0 || f->sample_rate <= 0 ||
	    f->ch_layout.nb_channels <= 0)
		return;
	if (!ensure_swr(in, f))
		return;

	int64_t m = f->pts != AV_NOPTS_VALUE ? f->pts : in->a_next_m;
	int64_t delay = swr_get_delay(in->swr, f->sample_rate);
	int64_t m_out = m - delay * 1000000000LL / f->sample_rate;

	int need = swr_get_out_samples(in->swr, f->nb_samples);
	if (need <= 0)
		return;
	if (need > in->conv_cap) {
		for (size_t c = 0; c < s->out_ch; c++) {
			bfree(in->conv[c]);
			in->conv[c] = bzalloc((size_t)need * sizeof(float));
		}
		in->conv_cap = need;
	}
	int got = swr_convert(in->swr, (uint8_t **)in->conv, need,
			      (const uint8_t **)f->extended_data,
			      f->nb_samples);
	in->a_next_m = m + (int64_t)f->nb_samples * 1000000000LL /
				   f->sample_rate;
	if (got <= 0)
		return;

	pthread_mutex_lock(&s->ring_mx);
	audio_ring_write(&s->ring, m_out, (const float *const *)in->conv,
			 (size_t)got);
	pthread_mutex_unlock(&s->ring_mx);

	pthread_mutex_lock(&s->data_mx);
	s->audio_frame_dur = (int64_t)f->nb_samples * 1000000000LL /
			     f->sample_rate;
	pthread_mutex_unlock(&s->data_mx);
}

/* Logs what the timeline did with a unit that broke timestamp continuity. */
static void log_disc(struct smooth_media_source *s, const char *kind,
		     const struct timeline_stream *t)
{
	if (t->disc == TIMELINE_DISC_NONE)
		return;
	const char *what = t->action == TIMELINE_NEW      ? "new epoch"
			   : t->action == TIMELINE_JOINED ? "joined the newest epoch"
							  : "glitch, kept the epoch";
	SM_LOG(LOG_INFO,
	       "timestamp discontinuity (%s): %s, ts %+lld ms over %lld ms, "
	       "lateness %+lld ms; %s",
	       kind, timeline_disc_name(t->disc),
	       (long long)(t->disc_draw / 1000000),
	       (long long)(t->disc_darr / 1000000),
	       (long long)(t->disc_late / 1000000), what);
}

static void handle_audio(struct sm_input *in, AVPacket *pkt, AVStream *st,
			 int64_t arrival)
{
	struct smooth_media_source *s = in->s;

	if (in->a_new_session || !in->adec ||
	    !same_par(in->apar, st->codecpar)) {
		bool need_open = !in->adec || !same_par(in->apar, st->codecpar);
		if (need_open && !open_audio(in, st->codecpar))
			return;
		if (!need_open)
			avcodec_flush_buffers(in->adec);
		in->a_new_session = false;
	}

	int64_t raw = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
	int64_t m;
	bool newep = false;
	pthread_mutex_lock(&s->data_mx);
	bool first_epoch = !s->tl.any;
	if (raw == AV_NOPTS_VALUE) {
		m = in->a_next_m;
		in->ats.disc = TIMELINE_DISC_NONE;
	} else {
		int64_t raw_ns = av_rescale_q(raw, st->time_base, NS_TB);
		int64_t off = timeline_offset(
			&s->tl, &in->ats, raw_ns, arrival, s->js.floor_valid,
			jitter_floor_at(&s->js, arrival), &newep);
		m = raw_ns + off;
	}
	jitter_add(&s->js, arrival, m);
	if (newep)
		jitter_grace(&s->js, arrival + EPOCH_GRACE_NS);
	s->has_audio = true;
	s->last_audio_arrival = arrival;
	uint32_t epoch = in->ats.epoch;
	struct timeline_stream disc = in->ats;
	pthread_mutex_unlock(&s->data_mx);

	if (newep && !first_epoch) {
		pthread_mutex_lock(&s->stats_mx);
		s->st.epochs++;
		pthread_mutex_unlock(&s->stats_mx);
	}
	if (!first_epoch)
		log_disc(s, "audio", &disc);
	if (in->a_epoch_set && epoch != in->a_epoch) {
		avcodec_flush_buffers(in->adec);
		swr_free(&in->swr);
	}
	in->a_epoch = epoch;
	in->a_epoch_set = true;

	int64_t dur = pkt->duration > 0
			      ? av_rescale_q(pkt->duration, st->time_base, NS_TB)
			      : 0;
	pkt->pts = m;
	pkt->dts = m;
	pkt->duration = dur;
	pkt->time_base = NS_TB;

	if (avcodec_send_packet(in->adec, pkt) < 0)
		return;
	while (avcodec_receive_frame(in->adec, in->aframe) >= 0) {
		deliver_audio_frame(in, in->aframe);
		av_frame_unref(in->aframe);
	}
}

static void send_video_params(struct sm_input *in, AVStream *st)
{
	struct smooth_media_source *s = in->s;
	struct sm_vpkt *p = bzalloc(sizeof(*p));
	p->par = avcodec_parameters_alloc();
	avcodec_parameters_copy(p->par, st->codecpar);
	p->flush = true;
	sm_vq_push(s, p);

	if (!in->vpar_sent)
		in->vpar_sent = avcodec_parameters_alloc();
	avcodec_parameters_copy(in->vpar_sent, st->codecpar);

	AVRational fr = st->avg_frame_rate.num > 0 ? st->avg_frame_rate
						     : st->r_frame_rate;
	if (fr.num > 0 && fr.den > 0) {
		int64_t dur = av_rescale_q(1, (AVRational){fr.den, fr.num},
					   NS_TB);
		if (dur >= SM_MS(4) && dur <= SM_MS(200)) {
			pthread_mutex_lock(&s->data_mx);
			s->video_frame_dur = dur;
			pthread_mutex_unlock(&s->data_mx);
		}
	}
}

static void handle_video(struct sm_input *in, AVPacket *pkt, AVStream *st,
			 int64_t arrival)
{
	struct smooth_media_source *s = in->s;

	bool params_changed = !same_par(in->vpar_sent, st->codecpar);
	if (params_changed)
		send_video_params(in, st);

	int64_t raw = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
	if (raw == AV_NOPTS_VALUE)
		return;
	int64_t raw_ns = av_rescale_q(raw, st->time_base, NS_TB);
	int64_t pts_ns = pkt->pts != AV_NOPTS_VALUE
				 ? av_rescale_q(pkt->pts, st->time_base, NS_TB)
				 : raw_ns;

	bool newep = false;
	pthread_mutex_lock(&s->data_mx);
	bool first_epoch = !s->tl.any;
	int64_t off = timeline_offset(&s->tl, &in->vts, raw_ns, arrival,
				      s->js.floor_valid,
				      jitter_floor_at(&s->js, arrival), &newep);
	int64_t m_dts = raw_ns + off;
	int64_t m_pts = pts_ns + off;
	if (in->v_last_dts && !newep) {
		int64_t delta = m_dts - in->v_last_dts;
		if (delta > SM_MS(4) && delta < SM_MS(200))
			s->video_frame_dur =
				(s->video_frame_dur * 15 + delta) / 16;
	}
	in->v_last_dts = m_dts;
	int64_t dur = pkt->duration > 0
			      ? av_rescale_q(pkt->duration, st->time_base, NS_TB)
			      : s->video_frame_dur;
	if (dur <= 0)
		dur = SM_MS(33);
	unit_track_add(&s->vtrack, m_pts, dur);
	jitter_add(&s->js, arrival, m_pts - s->video_extra_ns);
	if (newep)
		jitter_grace(&s->js, arrival + EPOCH_GRACE_NS);
	s->has_video = true;
	s->last_video_arrival = arrival;
	uint32_t epoch = in->vts.epoch;
	struct timeline_stream disc = in->vts;
	pthread_mutex_unlock(&s->data_mx);

	if (newep && !first_epoch) {
		pthread_mutex_lock(&s->stats_mx);
		s->st.epochs++;
		pthread_mutex_unlock(&s->stats_mx);
	}
	if (!first_epoch)
		log_disc(s, "video", &disc);

	bool flush = in->v_new_session ||
		     (in->v_epoch_set && epoch != in->v_epoch);
	in->v_new_session = false;
	in->v_epoch = epoch;
	in->v_epoch_set = true;

	struct sm_vpkt *p = bzalloc(sizeof(*p));
	p->pkt = av_packet_alloc();
	av_packet_move_ref(p->pkt, pkt);
	p->pkt->pts = m_pts;
	p->pkt->dts = m_dts;
	p->pkt->duration = dur;
	p->pkt->time_base = NS_TB;
	p->flush = flush && !params_changed;
	sm_vq_push(s, p);
	in->stat_vframes++;
}

static void update_input_stats(struct sm_input *in, int64_t now)
{
	struct smooth_media_source *s = in->s;
	if (!in->stat_t0) {
		in->stat_t0 = now;
		return;
	}
	int64_t dt = now - in->stat_t0;
	if (dt < SM_SEC(1))
		return;
	pthread_mutex_lock(&s->stats_mx);
	s->st.kbps_in = (double)in->stat_bytes * 8.0 / ((double)dt / 1e6);
	s->st.fps_in = (double)in->stat_vframes / ((double)dt / 1e9);
	pthread_mutex_unlock(&s->stats_mx);
	in->stat_t0 = now;
	in->stat_bytes = 0;
	in->stat_vframes = 0;
}

static void process_packet(struct sm_input *in, AVPacket *pkt, int64_t arrival)
{
	struct smooth_media_source *s = in->s;
	if (pkt->stream_index < 0 ||
	    (unsigned)pkt->stream_index >= in->fmt->nb_streams)
		return;
	AVStream *st = in->fmt->streams[pkt->stream_index];
	enum AVMediaType type = st->codecpar->codec_type;
	in->stat_bytes += pkt->size;

	if (type == AVMEDIA_TYPE_VIDEO) {
		if (st->disposition & AV_DISPOSITION_ATTACHED_PIC)
			return;
		if (in->vidx != pkt->stream_index) {
			if (in->vidx >= 0 &&
			    arrival - in->vlast < SWITCH_SILENCE_NS)
				return;
			if (in->vidx >= 0) {
				SM_LOG(LOG_INFO,
				       "video moved to stream #%d (%s)",
				       pkt->stream_index,
				       avcodec_get_name(st->codecpar->codec_id));
				pthread_mutex_lock(&s->stats_mx);
				s->st.stream_switches++;
				pthread_mutex_unlock(&s->stats_mx);
				timeline_stream_reset(&in->vts);
				in->v_new_session = true;
			}
			in->vidx = pkt->stream_index;
		}
		in->vlast = arrival;
		handle_video(in, pkt, st, arrival);
	} else if (type == AVMEDIA_TYPE_AUDIO) {
		if (in->aidx != pkt->stream_index) {
			if (in->aidx >= 0 &&
			    arrival - in->alast < SWITCH_SILENCE_NS)
				return;
			if (in->aidx >= 0) {
				SM_LOG(LOG_INFO,
				       "audio moved to stream #%d (%s)",
				       pkt->stream_index,
				       avcodec_get_name(st->codecpar->codec_id));
				pthread_mutex_lock(&s->stats_mx);
				s->st.stream_switches++;
				pthread_mutex_unlock(&s->stats_mx);
				timeline_stream_reset(&in->ats);
				in->a_new_session = true;
			}
			in->aidx = pkt->stream_index;
		}
		in->alast = arrival;
		handle_audio(in, pkt, st, arrival);
	}
}

static int open_input(struct sm_input *in, const char *url, const char *format,
		      const char *opts)
{
	const AVInputFormat *ifmt = NULL;
	if (format && *format) {
		ifmt = av_find_input_format(format);
		if (!ifmt)
			return AVERROR_DEMUXER_NOT_FOUND;
	}
	AVDictionary *d = NULL;
	build_options(&d, url, opts);

	in->fmt = avformat_alloc_context();
	if (!in->fmt) {
		av_dict_free(&d);
		return AVERROR(ENOMEM);
	}
	in->fmt->interrupt_callback.callback = interrupt_cb;
	in->fmt->interrupt_callback.opaque = in;
	in->deadline = sm_now() + OPEN_TIMEOUT_NS;

	int ret = avformat_open_input(&in->fmt, url, ifmt, &d);
	av_dict_free(&d);
	if (ret < 0)
		return ret;
	ret = avformat_find_stream_info(in->fmt, NULL);
	if (ret < 0)
		return ret;
	in->deadline = 0;

	in->vidx = av_find_best_stream(in->fmt, AVMEDIA_TYPE_VIDEO, -1, -1,
				       NULL, 0);
	in->aidx = av_find_best_stream(in->fmt, AVMEDIA_TYPE_AUDIO, -1, -1,
				       NULL, 0);
	if (in->vidx < 0 && in->aidx < 0)
		return AVERROR_STREAM_NOT_FOUND;
	return 0;
}

/* A track that is neither audio nor video and has no codec FFmpeg knows:
 * typically video in a container mapping it cannot demux. */
static bool has_unreadable_track(const struct sm_input *in)
{
	for (unsigned i = 0; in->fmt && i < in->fmt->nb_streams; i++) {
		const AVCodecParameters *par = in->fmt->streams[i]->codecpar;
		if (par->codec_type != AVMEDIA_TYPE_VIDEO &&
		    par->codec_type != AVMEDIA_TYPE_AUDIO &&
		    par->codec_id == AV_CODEC_ID_BIN_DATA)
			return true;
	}
	return false;
}

static void close_input(struct sm_input *in)
{
	if (in->fmt)
		avformat_close_input(&in->fmt);
	in->deadline = 0;
}

void *sm_input_thread(void *data)
{
	struct smooth_media_source *s = data;
	os_set_thread_name("smooth-media: input");

	const char *url = s->run_url;
	const char *format = s->run_format;
	const char *opts = s->run_opts;

	struct sm_input in = {0};
	in.s = s;
	in.aframe = av_frame_alloc();
	AVPacket *pkt = av_packet_alloc();
	const char *proto = proto_name(url);
	int failures = 0;
	int64_t backoff = SM_MS(250);
	int last_err = 0;
	bool warned_track = false;

	while (!os_atomic_load_bool(&s->stop)) {
		in.vidx = in.aidx = -1;
		timeline_stream_reset(&in.vts);
		timeline_stream_reset(&in.ats);
		in.v_new_session = in.a_new_session = true;
		in.v_last_dts = 0;

		int ret = open_input(&in, url, format, opts);
		if (ret < 0) {
			close_input(&in);
			if (os_atomic_load_bool(&s->stop))
				break;
			char eb[128];
			err_text(ret, eb, sizeof(eb));
			if (failures == 0 || ret != last_err)
				SM_LOG(LOG_WARNING, "%s open failed: %s", proto,
				       eb);
			last_err = ret;
			failures++;
			pthread_mutex_lock(&s->stats_mx);
			s->st.open_failures = failures;
			snprintf(s->st.last_error, sizeof(s->st.last_error),
				 "%s", eb);
			pthread_mutex_unlock(&s->stats_mx);
			int64_t until = sm_now() + backoff;
			while (!os_atomic_load_bool(&s->stop) && sm_now() < until)
				os_sleep_ms(20);
			/* retry quickly for the first minute: a returning
			 * sender should be picked up within a second */
			int64_t cap = failures < 60 ? SM_SEC(1) : SM_SEC(3);
			backoff = backoff * 2 > cap ? cap : backoff * 2;
			continue;
		}

		char vs[24] = "no video", as[24] = "no audio";
		if (in.vidx >= 0)
			snprintf(vs, sizeof(vs), "video #%d", in.vidx);
		if (in.aidx >= 0)
			snprintf(as, sizeof(as), "audio #%d", in.aidx);
		if (failures)
			SM_LOG(LOG_INFO,
			       "%s connected after %d failed attempts (%s, %s)",
			       proto, failures, vs, as);
		else
			SM_LOG(LOG_INFO, "%s connected (%s, %s)", proto, vs, as);
		bool unreadable = in.vidx < 0 && has_unreadable_track(&in);
		if (unreadable && !warned_track) {
			warned_track = true;
			SM_LOG(LOG_WARNING,
			       "the stream has a track FFmpeg cannot identify, so "
			       "if it is the video the picture stays blank (AV1 "
			       "over SRT, for example: send AV1 over RTMP)");
		}
		failures = 0;
		last_err = 0;
		backoff = SM_MS(250);
		pthread_mutex_lock(&s->stats_mx);
		s->st.connected = true;
		s->st.connects++;
		s->st.connected_since_ns = sm_now();
		s->st.open_failures = 0;
		s->st.last_error[0] = 0;
		s->st.unreadable_track = unreadable;
		s->st.fps_stream = 0;
		if (in.vidx >= 0) {
			AVRational r = in.fmt->streams[in.vidx]->avg_frame_rate;
			if (r.num <= 0 || r.den <= 0)
				r = in.fmt->streams[in.vidx]->r_frame_rate;
			if (r.num > 0 && r.den > 0 && av_q2d(r) <= 240.0)
				s->st.fps_stream = av_q2d(r);
		}
		pthread_mutex_unlock(&s->stats_mx);
		pthread_mutex_lock(&s->data_mx);
		/* the probe burst arrives at once; keep it out of the jitter
		 * statistics */
		jitter_grace(&s->js, sm_now() + EPOCH_GRACE_NS);
		pthread_mutex_unlock(&s->data_mx);

		int64_t last_packet = sm_now();
		for (;;) {
			struct sm_tuning t;
			sm_get_tuning(s, &t);
			in.deadline = last_packet + SM_MS(t.stall_timeout_ms);
			ret = av_read_frame(in.fmt, pkt);
			if (ret == AVERROR(EAGAIN)) {
				if (sm_now() > in.deadline) {
					ret = AVERROR(ETIMEDOUT);
					break;
				}
				os_sleep_ms(5);
				continue;
			}
			if (ret < 0)
				break;
			int64_t arrival = sm_now();
			/* Once the connection has failed (the stall timeout, SRT's
			 * idle timer), the demuxer hands over what it still held:
			 * MPEG-TS keeps each PES until the next one starts, the
			 * parser its last frame. After a silence that data is as
			 * old as the silence. Counted as arriving now it reads as
			 * a lag spike of several seconds, which keeps the buffer
			 * at its maximum for a minute, and as data coming back,
			 * which cuts short the settling after the reconnect. */
			if (in.fmt->pb && in.fmt->pb->eof_reached &&
			    arrival - last_packet >= STALE_DRAIN_NS) {
				av_packet_unref(pkt);
				continue;
			}
			last_packet = arrival;
			process_packet(&in, pkt, arrival);
			av_packet_unref(pkt);
			update_input_stats(&in, arrival);
			pthread_mutex_lock(&s->stats_mx);
			s->st.last_data_ns = arrival;
			pthread_mutex_unlock(&s->stats_mx);
		}

		bool stopping = os_atomic_load_bool(&s->stop);
		char eb[128] = "";
		if (!stopping) {
			int idle_ms = (int)((sm_now() - last_packet) / 1000000);
			/* a timeout from the protocol itself (SRT's peer idle
			 * timer) can follow a last burst of packets */
			if ((ret == AVERROR_EXIT || ret == AVERROR(ETIMEDOUT)) &&
			    idle_ms >= 100)
				snprintf(eb, sizeof(eb), "no data for %d ms",
					 idle_ms);
			else
				err_text(ret, eb, sizeof(eb));
			SM_LOG(LOG_WARNING, "%s input lost: %s; reconnecting",
			       proto, eb);
		}
		close_input(&in);
		pthread_mutex_lock(&s->stats_mx);
		s->st.connected = false;
		s->st.disconnects++;
		s->st.kbps_in = 0;
		s->st.fps_in = 0;
		s->st.connected_since_ns = 0;
		snprintf(s->st.last_error, sizeof(s->st.last_error), "%s", eb);
		pthread_mutex_unlock(&s->stats_mx);
		if (stopping)
			break;
		/* reconnect immediately; backoff only applies to failed opens */
	}

	close_input(&in);
	close_audio(&in);
	for (size_t c = 0; c < AUDIO_RING_MAX_CH; c++)
		bfree(in.conv[c]);
	avcodec_parameters_free(&in.vpar_sent);
	av_frame_free(&in.aframe);
	av_packet_free(&pkt);
	return NULL;
}
