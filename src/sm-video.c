#include "sm-internal.h"

#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
#include <string.h>

#define FQ_MAX_FRAMES     90
#define FQ_IDLE_FRAMES    12
#define DECODE_AHEAD_NS   SM_MS(200)
#define SKIP_TO_KEY_LAG   SM_MS(500)
#define HW_FAIL_LIMIT     8
#define STALE_IN_STALL_NS SM_MS(300)
#define STALE_AFTER_JUMP_NS SM_MS(200)

struct sm_vdec {
	AVCodecContext *ctx;
	AVCodecParameters *par;
	AVBufferRef *hw_dev;
	enum AVPixelFormat hw_fmt;
	bool hw;
	bool need_key;
	AVFrame *frame;
	AVFrame *sw;
	struct SwsContext *sws;
	int sws_w, sws_h, sws_in, sws_out;
	int hw_errors;
	enum AVCodecID hw_failed; /* the GPU could not decode this codec */
	double dec_ms;
	uint16_t max_lum;
};

/* ---------------------------------------------------------------- queues */

void sm_vq_push(struct smooth_media_source *s, struct sm_vpkt *p)
{
	pthread_mutex_lock(&s->vq_mx);
	if (s->vq_tail)
		s->vq_tail->next = p;
	else
		s->vq_head = p;
	s->vq_tail = p;
	s->vq_count++;
	pthread_cond_signal(&s->vq_cond);
	pthread_mutex_unlock(&s->vq_mx);
}

static void vpkt_free(struct sm_vpkt *p)
{
	av_packet_free(&p->pkt);
	avcodec_parameters_free(&p->par);
	bfree(p);
}

void sm_vq_clear(struct smooth_media_source *s)
{
	pthread_mutex_lock(&s->vq_mx);
	struct sm_vpkt *p = s->vq_head;
	s->vq_head = s->vq_tail = NULL;
	s->vq_count = 0;
	pthread_mutex_unlock(&s->vq_mx);
	while (p) {
		struct sm_vpkt *n = p->next;
		vpkt_free(p);
		p = n;
	}
}

static void fq_push(struct smooth_media_source *s, AVFrame *f, int64_t m,
		    int64_t dur)
{
	struct sm_vframe *vf = bzalloc(sizeof(*vf));
	vf->frame = f;
	vf->m = m;
	vf->dur = dur;
	pthread_mutex_lock(&s->fq_mx);
	/* keep presentation order (B-frames come out in order already) */
	if (!s->fq_tail || s->fq_tail->m <= m) {
		if (s->fq_tail)
			s->fq_tail->next = vf;
		else
			s->fq_head = vf;
		s->fq_tail = vf;
	} else {
		struct sm_vframe **pp = &s->fq_head;
		while (*pp && (*pp)->m <= m)
			pp = &(*pp)->next;
		vf->next = *pp;
		*pp = vf;
	}
	s->fq_count++;
	pthread_mutex_unlock(&s->fq_mx);
}

void sm_fq_clear(struct smooth_media_source *s)
{
	pthread_mutex_lock(&s->fq_mx);
	struct sm_vframe *f = s->fq_head;
	s->fq_head = s->fq_tail = NULL;
	s->fq_count = 0;
	pthread_mutex_unlock(&s->fq_mx);
	while (f) {
		struct sm_vframe *n = f->next;
		av_frame_free(&f->frame);
		bfree(f);
		f = n;
	}
}

int64_t sm_tick_interval(void)
{
	struct obs_video_info ovi;
	if (obs_get_video_info(&ovi) && ovi.fps_num)
		return (int64_t)ovi.fps_den * 1000000000LL / ovi.fps_num;
	return SM_MS(16);
}

static bool clock_now(struct smooth_media_source *s, int64_t *m)
{
	pthread_mutex_lock(&s->clock_mx);
	bool started = media_clock_started(&s->clock);
	if (started)
		*m = media_clock_at(&s->clock, sm_now());
	pthread_mutex_unlock(&s->clock_mx);
	return started;
}

/* --------------------------------------------------------------- decoder */

static enum AVPixelFormat get_hw_format(AVCodecContext *ctx,
					const enum AVPixelFormat *fmts)
{
	struct sm_vdec *vd = ctx->opaque;
	for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; p++)
		if (vd && *p == vd->hw_fmt)
			return *p;
	for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; p++) {
		const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(*p);
		if (d && !(d->flags & AV_PIX_FMT_FLAG_HWACCEL))
			return *p;
	}
	return fmts[0];
}

static bool try_hw(struct sm_vdec *vd, const AVCodec *codec,
		   enum AVHWDeviceType type)
{
	for (int i = 0;; i++) {
		const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
		if (!cfg)
			return false;
		if (cfg->device_type != type ||
		    !(cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
			continue;
		AVBufferRef *dev = NULL;
		if (av_hwdevice_ctx_create(&dev, type, NULL, NULL, 0) < 0)
			return false;
		vd->hw_dev = dev;
		vd->hw_fmt = cfg->pix_fmt;
		vd->ctx->hw_device_ctx = av_buffer_ref(dev);
		vd->ctx->opaque = vd;
		vd->ctx->get_format = get_hw_format;
		return true;
	}
}

static void close_decoder(struct sm_vdec *vd)
{
	avcodec_free_context(&vd->ctx);
	av_buffer_unref(&vd->hw_dev);
	vd->hw = false;
	vd->hw_fmt = AV_PIX_FMT_NONE;
}

static uint16_t max_luminance(const AVCodecParameters *par)
{
	uint32_t lum = 0;
	for (int i = 0; i < par->nb_coded_side_data; i++) {
		const AVPacketSideData *sd = &par->coded_side_data[i];
		if (sd->type == AV_PKT_DATA_MASTERING_DISPLAY_METADATA &&
		    sd->size >= sizeof(AVMasteringDisplayMetadata)) {
			const AVMasteringDisplayMetadata *md =
				(const AVMasteringDisplayMetadata *)sd->data;
			if (md->has_luminance)
				lum = (uint32_t)av_q2d(md->max_luminance);
		} else if (sd->type == AV_PKT_DATA_CONTENT_LIGHT_LEVEL &&
			   sd->size >= sizeof(AVContentLightMetadata)) {
			lum = ((const AVContentLightMetadata *)sd->data)->MaxCLL;
		}
	}
	return lum > UINT16_MAX ? UINT16_MAX : (uint16_t)lum;
}

/* FFmpeg picks libaom for AV1, which has no GPU path; FFmpeg's own AV1
 * decoder works only through a GPU. */
static const AVCodec *find_decoder(enum AVCodecID id, bool hw)
{
	if (hw && id == AV_CODEC_ID_AV1) {
		const AVCodec *c = avcodec_find_decoder_by_name("av1");
		if (c)
			return c;
	}
	return avcodec_find_decoder(id);
}

static bool open_decoder(struct smooth_media_source *s, struct sm_vdec *vd,
			 bool want_hw)
{
	close_decoder(vd);
	/* a GPU that failed a codec once fails it again after every reopen,
	 * each time costing the picture until the next keyframe */
	if (want_hw && vd->hw_failed == vd->par->codec_id)
		want_hw = false;
	const AVCodec *codec = find_decoder(vd->par->codec_id, want_hw);
	if (!codec) {
		SM_LOG(LOG_WARNING, "no decoder for video codec %s",
		       avcodec_get_name(vd->par->codec_id));
		return false;
	}
	vd->ctx = avcodec_alloc_context3(codec);
	if (!vd->ctx || avcodec_parameters_to_context(vd->ctx, vd->par) < 0) {
		close_decoder(vd);
		return false;
	}
	vd->ctx->pkt_timebase = (AVRational){1, 1000000000};

	bool big = (int64_t)vd->par->width * vd->par->height > 1920 * 1088;
	int cpus = os_get_logical_cores();
	if (cpus < 1)
		cpus = 1;

	if (want_hw) {
#ifdef _WIN32
		vd->hw = try_hw(vd, codec, AV_HWDEVICE_TYPE_D3D11VA) ||
			 try_hw(vd, codec, AV_HWDEVICE_TYPE_DXVA2);
#endif
		if (!vd->hw)
			vd->hw = try_hw(vd, codec, AV_HWDEVICE_TYPE_CUDA) ||
				 try_hw(vd, codec, AV_HWDEVICE_TYPE_VAAPI) ||
				 try_hw(vd, codec, AV_HWDEVICE_TYPE_VIDEOTOOLBOX);
		if (!vd->hw &&
		    codec != find_decoder(vd->par->codec_id, false)) {
			/* a GPU-only decoder and no GPU to run it */
			vd->hw_failed = vd->par->codec_id;
			return open_decoder(s, vd, false);
		}
	}
	if (vd->hw) {
		vd->ctx->thread_count = 1;
	} else if (vd->par->codec_id == AV_CODEC_ID_H264 && !big) {
		/* slice threads add no delay; H.264 <=1080p decodes far
		 * faster than real time on one core */
		vd->ctx->thread_type = FF_THREAD_SLICE;
		vd->ctx->thread_count = cpus < 4 ? cpus : 4;
	} else if (!strcmp(codec->name, "libaom-av1")) {
		/* libaom threads within a frame (rows, tiles), which adds no
		 * delay, and it is slow: give it more */
		int n = big ? 8 : 4;
		vd->ctx->thread_count = cpus < n ? cpus : n;
	} else {
		/* each frame thread adds one frame of delay; the playout
		 * buffer accounts for it */
		vd->ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
		vd->ctx->thread_count = big ? (cpus < 4 ? cpus : 4)
					    : (cpus < 2 ? cpus : 2);
	}

	if (avcodec_open2(vd->ctx, codec, NULL) < 0) {
		bool was_hw = vd->hw;
		close_decoder(vd);
		if (was_hw) {
			SM_LOG(LOG_WARNING,
			       "hardware decoder failed to open; using software");
			vd->hw_failed = vd->par->codec_id;
			return open_decoder(s, vd, false);
		}
		SM_LOG(LOG_WARNING, "video decoder %s failed to open",
		       codec->name);
		return false;
	}
	vd->max_lum = max_luminance(vd->par);
	vd->need_key = true;
	vd->hw_errors = 0;

	char size[32] = "size from stream";
	if (vd->par->width > 0 && vd->par->height > 0)
		snprintf(size, sizeof(size), "%dx%d", vd->par->width,
			 vd->par->height);
	SM_LOG(LOG_INFO, "video decoder: %s %s, %s, %d thread(s)%s",
	       codec->name, size,
	       vd->hw ? av_hwdevice_get_type_name(
				((AVHWDeviceContext *)vd->hw_dev->data)->type)
		      : "software",
	       vd->ctx->thread_count,
	       (vd->ctx->active_thread_type & FF_THREAD_FRAME) ? " (frame)"
							      : "");
	pthread_mutex_lock(&s->stats_mx);
	snprintf(s->st.vcodec, sizeof(s->st.vcodec), "%s", codec->name);
	s->st.hw_active = vd->hw;
	pthread_mutex_unlock(&s->stats_mx);
	return true;
}

static int pipeline_frames(const struct sm_vdec *vd)
{
	if (!vd->ctx)
		return 0;
	int n = vd->ctx->has_b_frames;
	if (vd->ctx->active_thread_type & FF_THREAD_FRAME)
		n += vd->ctx->thread_count - 1;
	return n;
}

static enum video_format obs_format(int f)
{
	switch (f) {
	case AV_PIX_FMT_YUV420P:
	case AV_PIX_FMT_YUVJ420P: return VIDEO_FORMAT_I420;
	case AV_PIX_FMT_YUYV422: return VIDEO_FORMAT_YUY2;
	case AV_PIX_FMT_YUV422P:
	case AV_PIX_FMT_YUVJ422P: return VIDEO_FORMAT_I422;
	case AV_PIX_FMT_YUV444P:
	case AV_PIX_FMT_YUVJ444P: return VIDEO_FORMAT_I444;
	case AV_PIX_FMT_UYVY422: return VIDEO_FORMAT_UYVY;
	case AV_PIX_FMT_YVYU422: return VIDEO_FORMAT_YVYU;
	case AV_PIX_FMT_NV12: return VIDEO_FORMAT_NV12;
	case AV_PIX_FMT_RGBA: return VIDEO_FORMAT_RGBA;
	case AV_PIX_FMT_BGRA: return VIDEO_FORMAT_BGRA;
	case AV_PIX_FMT_YUVA420P: return VIDEO_FORMAT_I40A;
	case AV_PIX_FMT_YUV420P10LE: return VIDEO_FORMAT_I010;
	case AV_PIX_FMT_YUV422P10LE: return VIDEO_FORMAT_I210;
	case AV_PIX_FMT_YUV444P10LE: return VIDEO_FORMAT_I412;
	case AV_PIX_FMT_YUVA422P: return VIDEO_FORMAT_I42A;
	case AV_PIX_FMT_YUVA444P: return VIDEO_FORMAT_YUVA;
	case AV_PIX_FMT_BGR0: return VIDEO_FORMAT_BGRX;
	case AV_PIX_FMT_P010LE: return VIDEO_FORMAT_P010;
	case AV_PIX_FMT_GRAY8: return VIDEO_FORMAT_Y800;
	default: return VIDEO_FORMAT_NONE;
	}
}

/* Converts formats OBS cannot take into NV12 / P010 / BGRA. */
static AVFrame *convert_frame(struct sm_vdec *vd, AVFrame *f)
{
	const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
	if (!d)
		return NULL;
	enum AVPixelFormat out =
		(d->flags & AV_PIX_FMT_FLAG_RGB) ? AV_PIX_FMT_BGRA
		: d->comp[0].depth > 8           ? AV_PIX_FMT_P010LE
						 : AV_PIX_FMT_NV12;
	if (!vd->sws || vd->sws_w != f->width || vd->sws_h != f->height ||
	    vd->sws_in != f->format || vd->sws_out != out) {
		sws_freeContext(vd->sws);
		vd->sws = sws_getContext(f->width, f->height, f->format,
					 f->width, f->height, out, SWS_BILINEAR,
					 NULL, NULL, NULL);
		vd->sws_w = f->width;
		vd->sws_h = f->height;
		vd->sws_in = f->format;
		vd->sws_out = out;
	}
	if (!vd->sws)
		return NULL;
	AVFrame *o = av_frame_alloc();
	o->format = out;
	o->width = f->width;
	o->height = f->height;
	if (av_frame_get_buffer(o, 0) < 0) {
		av_frame_free(&o);
		return NULL;
	}
	sws_scale(vd->sws, (const uint8_t *const *)f->data, f->linesize, 0,
		  f->height, o->data, o->linesize);
	av_frame_copy_props(o, f);
	return o;
}

static void receive_frames(struct smooth_media_source *s, struct sm_vdec *vd,
			   const struct sm_tuning *t)
{
	for (;;) {
		int ret = avcodec_receive_frame(vd->ctx, vd->frame);
		if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
			return;
		if (ret < 0) {
			pthread_mutex_lock(&s->stats_mx);
			s->st.v_decode_errors++;
			pthread_mutex_unlock(&s->stats_mx);
			if (vd->hw)
				vd->hw_errors++;
			return;
		}
		AVFrame *f = vd->frame;
		int64_t m = f->best_effort_timestamp != AV_NOPTS_VALUE
				    ? f->best_effort_timestamp
				    : f->pts;
		if (m == AV_NOPTS_VALUE) {
			av_frame_unref(f);
			continue;
		}

		bool corrupt = (f->flags & AV_FRAME_FLAG_CORRUPT) ||
			       f->decode_error_flags;
		if (corrupt && (t->hide_corrupt ||
				vd->ctx->codec_id == AV_CODEC_ID_HEVC)) {
			pthread_mutex_lock(&s->stats_mx);
			s->st.v_corrupt_held++;
			pthread_mutex_unlock(&s->stats_mx);
			av_frame_unref(f);
			continue;
		}

		AVFrame *out = av_frame_alloc();
		if (vd->hw && f->format == vd->hw_fmt) {
			if (av_hwframe_transfer_data(out, f, 0) < 0) {
				av_frame_free(&out);
				av_frame_unref(f);
				vd->hw_errors++;
				continue;
			}
			av_frame_copy_props(out, f);
		} else {
			av_frame_move_ref(out, f);
		}
		av_frame_unref(f);
		vd->hw_errors = 0;

		if (obs_format(out->format) == VIDEO_FORMAT_NONE) {
			AVFrame *c = convert_frame(vd, out);
			av_frame_free(&out);
			if (!c)
				continue;
			out = c;
		}

		int64_t dur = out->duration > 0 ? out->duration : 0;
		pthread_mutex_lock(&s->data_mx);
		if (!dur)
			dur = s->video_frame_dur > 0 ? s->video_frame_dur
						     : SM_MS(33);
		pthread_mutex_unlock(&s->data_mx);

		int64_t cm;
		if (clock_now(s, &cm) && m + dur < cm - sm_tick_interval()) {
			pthread_mutex_lock(&s->stats_mx);
			s->st.v_late_dropped++;
			pthread_mutex_unlock(&s->stats_mx);
			av_frame_free(&out);
			continue;
		}
		pthread_mutex_lock(&s->stats_mx);
		s->st.v_decoded++;
		s->st.width = out->width;
		s->st.height = out->height;
		pthread_mutex_unlock(&s->stats_mx);
		fq_push(s, out, m, dur);
	}
}

/* When the decoder has fallen far behind the clock (after a jump to live or
 * a decode stall), drop packets up to the newest keyframe the clock has
 * already reached. */
static bool skip_to_keyframe(struct smooth_media_source *s, int64_t clock_m)
{
	bool skipped = false;
	pthread_mutex_lock(&s->vq_mx);
	struct sm_vpkt *key = NULL;
	struct sm_vpkt *head = s->vq_head;
	if (!head || !head->pkt || head->par ||
	    head->pkt->pts > clock_m - SKIP_TO_KEY_LAG) {
		pthread_mutex_unlock(&s->vq_mx);
		return false;
	}
	for (struct sm_vpkt *p = s->vq_head; p; p = p->next) {
		if (p->par)
			break;
		if (p->pkt && (p->pkt->flags & AV_PKT_FLAG_KEY) &&
		    p->pkt->pts <= clock_m)
			key = p;
		if (p->pkt && p->pkt->pts > clock_m)
			break;
	}
	struct sm_vpkt *drop = NULL;
	if (key && key != s->vq_head) {
		drop = s->vq_head;
		struct sm_vpkt *p = s->vq_head;
		while (p->next != key) {
			p = p->next;
			s->vq_count--;
		}
		s->vq_count--;
		p->next = NULL;
		s->vq_head = key;
		skipped = true;
	}
	pthread_mutex_unlock(&s->vq_mx);
	while (drop) {
		struct sm_vpkt *n = drop->next;
		vpkt_free(drop);
		drop = n;
	}
	return skipped;
}

void *sm_video_thread(void *data)
{
	struct smooth_media_source *s = data;
	os_set_thread_name("smooth-media: video");

	struct sm_vdec vd = {0};
	vd.hw_fmt = AV_PIX_FMT_NONE;
	vd.frame = av_frame_alloc();
	int64_t last_extra_update = 0;

	while (!os_atomic_load_bool(&s->stop)) {
		struct sm_tuning t;
		sm_get_tuning(s, &t);

		int64_t cm = 0;
		bool started = clock_now(s, &cm);

		if (started && vd.ctx)
			if (skip_to_keyframe(s, cm)) {
				avcodec_flush_buffers(vd.ctx);
				vd.need_key = true;
			}

		pthread_mutex_lock(&s->vq_mx);
		struct sm_vpkt *p = s->vq_head;
		bool wait = !p;
		if (p && !p->par && !p->flush && p->pkt) {
			pthread_mutex_lock(&s->fq_mx);
			size_t fq = s->fq_count;
			pthread_mutex_unlock(&s->fq_mx);
			pthread_mutex_lock(&s->data_mx);
			int64_t ahead = s->video_extra_ns + DECODE_AHEAD_NS;
			pthread_mutex_unlock(&s->data_mx);
			if (fq >= FQ_MAX_FRAMES)
				wait = true;
			else if (!started && fq >= FQ_IDLE_FRAMES)
				wait = true;
			else if (started && fq > 0 && p->pkt->pts > cm + ahead)
				wait = true;
		}
		if (wait) {
			pthread_mutex_unlock(&s->vq_mx);
			os_sleep_ms(2);
			continue;
		}
		s->vq_head = p->next;
		if (!s->vq_head)
			s->vq_tail = NULL;
		s->vq_count--;
		pthread_mutex_unlock(&s->vq_mx);

		if (p->par) {
			avcodec_parameters_free(&vd.par);
			vd.par = p->par;
			p->par = NULL;
			open_decoder(s, &vd, s->run_hw);
		} else if (p->flush && vd.ctx) {
			avcodec_flush_buffers(vd.ctx);
			vd.need_key = true;
		}

		if (p->pkt && vd.ctx) {
			if (vd.need_key && !(p->pkt->flags & AV_PKT_FLAG_KEY)) {
				vpkt_free(p);
				continue;
			}
			vd.need_key = false;
			int64_t t0 = sm_now();
			int ret = avcodec_send_packet(vd.ctx, p->pkt);
			if (ret == AVERROR(EAGAIN)) {
				receive_frames(s, &vd, &t);
				ret = avcodec_send_packet(vd.ctx, p->pkt);
			}
			if (ret < 0 && ret != AVERROR(EAGAIN)) {
				pthread_mutex_lock(&s->stats_mx);
				s->st.v_decode_errors++;
				pthread_mutex_unlock(&s->stats_mx);
				if (vd.hw)
					vd.hw_errors++;
			}
			receive_frames(s, &vd, &t);
			double ms = (double)(sm_now() - t0) / 1e6;
			vd.dec_ms = vd.dec_ms ? vd.dec_ms * 0.95 + ms * 0.05 : ms;

			if (vd.hw && vd.hw_errors >= HW_FAIL_LIMIT) {
				SM_LOG(LOG_WARNING,
				       "hardware decoding of %s keeps failing (the "
				       "GPU may not support it); switching to "
				       "software",
				       avcodec_get_name(vd.par->codec_id));
				vd.hw_failed = vd.par->codec_id;
				open_decoder(s, &vd, false);
			}
		}
		vpkt_free(p);

		int64_t now = sm_now();
		if (now - last_extra_update > SM_MS(250)) {
			last_extra_update = now;
			int pipe = pipeline_frames(&vd);
			pthread_mutex_lock(&s->data_mx);
			int64_t fd = s->video_frame_dur > 0 ? s->video_frame_dur
							    : SM_MS(33);
			s->video_extra_ns = pipe * fd +
					    (int64_t)(vd.dec_ms * 1.5e6) +
					    sm_tick_interval() + SM_MS(5);
			pthread_mutex_unlock(&s->data_mx);
			pthread_mutex_lock(&s->stats_mx);
			s->st.v_decode_ms = vd.dec_ms;
			s->st.v_pipeline_frames = pipe;
			pthread_mutex_unlock(&s->stats_mx);
		}
	}

	close_decoder(&vd);
	avcodec_parameters_free(&vd.par);
	av_frame_free(&vd.frame);
	av_frame_free(&vd.sw);
	sws_freeContext(vd.sws);
	return NULL;
}

/* -------------------------------------------------------------- presenter */

static enum video_colorspace obs_colorspace(int cs, int trc, int primaries)
{
	switch (cs) {
	case AVCOL_SPC_BT709:
		return trc == AVCOL_TRC_IEC61966_2_1 ? VIDEO_CS_SRGB
						     : VIDEO_CS_709;
	case AVCOL_SPC_FCC:
	case AVCOL_SPC_BT470BG:
	case AVCOL_SPC_SMPTE170M:
	case AVCOL_SPC_SMPTE240M: return VIDEO_CS_601;
	case AVCOL_SPC_BT2020_NCL:
		return trc == AVCOL_TRC_ARIB_STD_B67 ? VIDEO_CS_2100_HLG
						     : VIDEO_CS_2100_PQ;
	default:
		return primaries == AVCOL_PRI_BT2020
			       ? (trc == AVCOL_TRC_ARIB_STD_B67
					  ? VIDEO_CS_2100_HLG
					  : VIDEO_CS_2100_PQ)
			       : VIDEO_CS_DEFAULT;
	}
}

static void output_frame(struct smooth_media_source *s, AVFrame *f,
			 uint64_t ts)
{
	enum video_format fmt = obs_format(f->format);
	if (fmt == VIDEO_FORMAT_NONE)
		return;
	int planes = av_pix_fmt_count_planes(f->format);
	if (planes <= 0 || planes > 4)
		return;

	struct obs_source_frame frame = {0};
	for (int i = 0; i < planes; i++) {
		if (!f->data[i] || f->linesize[i] <= 0)
			return;
		frame.data[i] = f->data[i];
		frame.linesize[i] = (uint32_t)f->linesize[i];
	}
	bool full = f->color_range == AVCOL_RANGE_JPEG ||
		    f->format == AV_PIX_FMT_YUVJ420P ||
		    f->format == AV_PIX_FMT_YUVJ422P ||
		    f->format == AV_PIX_FMT_YUVJ444P;
	enum video_range_type range = full ? VIDEO_RANGE_FULL
					   : VIDEO_RANGE_DEFAULT;
	enum video_colorspace cs = obs_colorspace(f->colorspace, f->color_trc,
						  f->color_primaries);
	frame.format = fmt;
	frame.width = (uint32_t)f->width;
	frame.height = (uint32_t)f->height;
	frame.timestamp = ts;
	frame.full_range = full;
	switch (f->color_trc) {
	case AVCOL_TRC_BT709:
	case AVCOL_TRC_GAMMA22:
	case AVCOL_TRC_GAMMA28:
	case AVCOL_TRC_SMPTE170M:
	case AVCOL_TRC_SMPTE240M:
	case AVCOL_TRC_IEC61966_2_1: frame.trc = VIDEO_TRC_SRGB; break;
	case AVCOL_TRC_SMPTE2084: frame.trc = VIDEO_TRC_PQ; break;
	case AVCOL_TRC_ARIB_STD_B67: frame.trc = VIDEO_TRC_HLG; break;
	default: frame.trc = VIDEO_TRC_DEFAULT;
	}
	video_format_get_parameters_for_format(cs, range, fmt,
					       frame.color_matrix,
					       frame.color_range_min,
					       frame.color_range_max);
	obs_source_output_video(s->source, &frame);
}

/* Called from video_tick on the OBS render thread. The source is unbuffered,
 * so a frame handed to OBS now is displayed at the next canvas frame (async
 * frames are picked up before video_tick runs). Choose the frame whose media
 * time matches what the audio clock plays at that instant. */
void sm_present(struct smooth_media_source *s)
{
	struct sm_tuning t;
	sm_get_tuning(s, &t);

	if (t.disable_video) {
		if (!s->cleared) {
			obs_source_output_video(s->source, NULL);
			s->cleared = true;
			s->presented_any = false;
		}
		sm_fq_clear(s);
		return;
	}

	int64_t tick = sm_tick_interval();
	int64_t show_at = (int64_t)obs_get_video_frame_time() + tick;

	pthread_mutex_lock(&s->clock_mx);
	bool started = media_clock_started(&s->clock);
	int64_t m = started ? media_clock_at(&s->clock, show_at) : 0;
	enum sm_play_state play = s->play;
	int64_t stall_since = s->stall_since;
	pthread_mutex_unlock(&s->clock_mx);
	if (!started)
		return;

	/* While stalled the clock stands at the point the stall began. A frame
	 * due there that only turns up well into the stall (decoded late, or
	 * flushed out of the decoder by a reconnect) is old content: showing
	 * it would flash a stale picture out of step with the audio. */
	bool stale = play != SM_PLAYING && stall_since && s->presented_any &&
		     show_at - stall_since > STALE_IN_STALL_NS;

	/* newest frame due by the middle of the next canvas frame; frames it
	 * overtakes were either never due on their own tick (source fps above
	 * canvas fps) or arrived late */
	struct sm_vframe *pick = NULL;
	uint64_t late = 0;
	pthread_mutex_lock(&s->fq_mx);
	while (s->fq_head && s->fq_head->m <= m + tick / 2) {
		struct sm_vframe *vf = s->fq_head;
		s->fq_head = vf->next;
		if (!s->fq_head)
			s->fq_tail = NULL;
		s->fq_count--;
		if (pick) {
			if (pick->m + pick->dur < m - tick)
				late++;
			av_frame_free(&pick->frame);
			bfree(pick);
		}
		pick = vf;
	}
	pthread_mutex_unlock(&s->fq_mx);
	/* a frame left over from before a jump to live is long overdue; the
	 * picture already on screen is as good, and the live frames follow */
	if (pick && s->presented_any &&
	    pick->m + pick->dur < m - STALE_AFTER_JUMP_NS)
		stale = true;
	if (pick && stale) {
		av_frame_free(&pick->frame);
		bfree(pick);
		pick = NULL;
		late++;
	}
	if (late && !pick) {
		pthread_mutex_lock(&s->stats_mx);
		s->st.v_late_dropped += late;
		pthread_mutex_unlock(&s->stats_mx);
	}

	if (pick) {
		output_frame(s, pick->frame, (uint64_t)show_at);
		s->presented_any = true;
		s->cleared = false;
		s->presented_m = pick->m;
		av_frame_free(&pick->frame);
		bfree(pick);
		pthread_mutex_lock(&s->stats_mx);
		s->st.v_presented++;
		s->st.v_late_dropped += late;
		pthread_mutex_unlock(&s->stats_mx);
		return;
	}

	if (t.clear_after_s > 0 && !s->cleared && play != SM_PLAYING &&
	    stall_since && sm_now() - stall_since > SM_SEC(t.clear_after_s)) {
		obs_source_output_video(s->source, NULL);
		s->cleared = true;
		s->presented_any = false;
	}
}
