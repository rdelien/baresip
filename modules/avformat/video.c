/**
 * @file avformat/video.c  libavformat media-source -- video
 *
 * Copyright (C) 2010 - 2020 Alfred E. Heggestad
 * Copyright (C) 2021 by:
 *     Media Magic Technologies <developer@mediamagictechnologies.com>
 *     and Divus GmbH <developer@divus.eu>
 */

#include <re_atomic.h>
#include <re.h>
#include <rem.h>
#include <baresip.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
#include "mod_avformat.h"


/* Cameras (esp. AXIS) often deliver yuvj420p (full-range YUV, 0-255).
   baresip's downstream pipeline and libx264 expect yuv420p (limited,
   16-235), and our swscale module doesn't call sws_setColorspaceDetails,
   so range conversion never happens — the phone sees near-black video.
   Convert here, once per frame, using a cached SwsContext. */
static int convert_yuvj_to_yuv(AVFrame *src)
{
	static struct SwsContext *sws_ctx;
	static int cached_w, cached_h, cached_fmt = -1;
	AVFrame *dst;
	enum AVPixelFormat dst_fmt;
	int ret;

	if (src->format == AV_PIX_FMT_YUVJ420P)
		dst_fmt = AV_PIX_FMT_YUV420P;
	else if (src->format == AV_PIX_FMT_YUVJ422P)
		dst_fmt = AV_PIX_FMT_YUV422P;
	else
		return 0;

	dst = av_frame_alloc();
	if (!dst)
		return AVERROR(ENOMEM);

	dst->format = dst_fmt;
	dst->width  = src->width;
	dst->height = src->height;

	ret = av_frame_get_buffer(dst, 0);
	if (ret < 0) {
		av_frame_free(&dst);
		return ret;
	}

	if (!sws_ctx || cached_w != src->width || cached_h != src->height
	    || cached_fmt != src->format) {

		const int *inv_tbl, *tbl;
		int src_range, dst_range, bright, contr, sat;

		sws_freeContext(sws_ctx);
		sws_ctx = sws_getContext(src->width, src->height, src->format,
					 src->width, src->height, dst_fmt,
					 0, NULL, NULL, NULL);
		if (!sws_ctx) {
			av_frame_free(&dst);
			return -1;
		}

		sws_getColorspaceDetails(sws_ctx, (int **)&inv_tbl, &src_range,
					 (int **)&tbl, &dst_range,
					 &bright, &contr, &sat);
		/* src=full range (yuvj), dst=limited range */
		sws_setColorspaceDetails(sws_ctx, inv_tbl, 1, tbl, 0,
					 bright, contr, sat);

		cached_w   = src->width;
		cached_h   = src->height;
		cached_fmt = src->format;
	}

	sws_scale(sws_ctx, (const uint8_t * const *)src->data, src->linesize,
		  0, src->height, dst->data, dst->linesize);

	av_frame_copy_props(dst, src);
	dst->format = dst_fmt;
	av_frame_unref(src);
	av_frame_move_ref(src, dst);
	av_frame_free(&dst);
	return 1;
}


struct vidsrc_st {
	struct shared *shared;
	vidsrc_frame_h *frameh;
	vidsrc_packet_h *packeth;
	void *arg;
};


static void video_destructor(void *arg)
{
	struct vidsrc_st *st = arg;

	avformat_shared_set_video(st->shared, NULL);
	mem_deref(st->shared);
}


static enum vidfmt avpixfmt_to_vidfmt(enum AVPixelFormat pix_fmt)
{
	switch (pix_fmt) {

	case AV_PIX_FMT_YUV420P:  return VID_FMT_YUV420P;
	case AV_PIX_FMT_YUVJ420P: return VID_FMT_YUV420P;
	case AV_PIX_FMT_YUV444P:  return VID_FMT_YUV444P;
	case AV_PIX_FMT_NV12:     return VID_FMT_NV12;
	case AV_PIX_FMT_NV21:     return VID_FMT_NV21;
	case AV_PIX_FMT_UYVY422:  return VID_FMT_UYVY422;
	case AV_PIX_FMT_YUYV422:  return VID_FMT_YUYV422;
	case AV_PIX_FMT_RGBA:     return VID_FMT_RGB32;
	case AV_PIX_FMT_YUV422P:  return VID_FMT_YUV422P;
	case AV_PIX_FMT_YUVJ422P: return VID_FMT_YUV422P;
	default:                  return (enum vidfmt)-1;
	}
}


int avformat_video_alloc(struct vidsrc_st **stp, const struct vidsrc *vs,
			 struct vidsrc_prm *prm,
			 const struct vidsz *size, const char *fmt,
			 const char *dev, vidsrc_frame_h *frameh,
			 vidsrc_packet_h *packeth,
			 vidsrc_error_h *errorh, void *arg)
{
	struct vidsrc_st *st;
	struct shared *sh;
	int err = 0;

	(void)fmt;
	(void)errorh;

	if (!stp || !vs || !prm || !size || !frameh)
		return EINVAL;

	debug("avformat: video: alloc dev='%s'\n", dev);

	st = mem_zalloc(sizeof(*st), video_destructor);
	if (!st)
		return ENOMEM;

	st->frameh = frameh;
	st->packeth = packeth;
	st->arg    = arg;

	sh = avformat_shared_lookup(dev);
	if (sh) {
		st->shared = mem_ref(sh);
	}
	else {
		err = avformat_shared_alloc(&st->shared, dev,
					    prm->fps, size, true);
		if (err)
			goto out;
	}

	if (st->shared->vid.idx < 0 || !st->shared->vid.ctx) {
		info("avformat: video: media file has no video stream\n");
		err = ENOENT;
		goto out;
	}

	avformat_shared_set_video(st->shared, st);

 out:
	if (err)
		mem_deref(st);
	else
		*stp = st;

	return err;
}


void avformat_video_copy(struct shared *st, AVPacket *pkt)
{
	struct vidpacket vp;
	AVRational tb;

	if (!st || !pkt)
		return;

	tb = st->vid.time_base;

	vp.buf = pkt->data;
	vp.size = pkt->size;
	vp.timestamp = pkt->pts * VIDEO_TIMEBASE * tb.num / tb.den;
	vp.keyframe = !!(pkt->flags & AV_PKT_FLAG_KEY);

	mtx_lock(&st->lock);

	if (st->vidsrc_st && st->vidsrc_st->packeth) {
		st->vidsrc_st->packeth(&vp, st->vidsrc_st->arg);
	}

	mtx_unlock(&st->lock);
}


void avformat_video_decode(struct shared *st, AVPacket *pkt)
{
	AVRational tb;
	struct vidframe vf;
	AVFrame *frame = 0;
	uint64_t timestamp;
	int ret;

	if (!st || !st->vid.ctx)
		return;

	tb = st->vid.time_base;

	frame = av_frame_alloc();
	if (!frame)
		return;

	ret = avcodec_send_packet(st->vid.ctx, pkt);
	if (ret < 0)
		goto out;

	ret = avcodec_receive_frame(st->vid.ctx, frame);
	if (ret < 0)
		goto out;

	if (st->vid.ctx->hw_device_ctx) {
		AVFrame *frame2;

		frame2 = av_frame_alloc();
		if (!frame2)
			goto out;

		ret = av_hwframe_transfer_data(frame2, frame, 0);
		if (ret < 0) {
			av_frame_free(&frame2);
			goto out;
		}

		ret = av_frame_copy_props(frame2, frame);
		if (ret < 0) {
			av_frame_free(&frame2);
			goto out;
		}

		av_frame_unref(frame);
		av_frame_move_ref(frame, frame2);
		av_frame_free(&frame2);
	}

	convert_yuvj_to_yuv(frame);

	vf.fmt = avpixfmt_to_vidfmt(frame->format);
	if (vf.fmt == (enum vidfmt)-1) {
		warning("avformat: decode: bad pixel format"
			" (%i) (%s)\n",
			frame->format,
			av_get_pix_fmt_name(frame->format));
		goto out;
	}

	vf.size.w = st->vid.ctx->width;
	vf.size.h = st->vid.ctx->height;

	vidframe_init(&vf, vf.fmt, &vf.size, (void **)frame->data,
			 (unsigned *)frame->linesize);

	/* convert timestamp */
	timestamp = frame->pts * VIDEO_TIMEBASE * tb.num / tb.den;

	mtx_lock(&st->lock);

	if (st->vidsrc_st && st->vidsrc_st->frameh)
		st->vidsrc_st->frameh(&vf, timestamp, st->vidsrc_st->arg);

	mtx_unlock(&st->lock);

 out:
	if (frame)
		av_frame_free(&frame);
}
