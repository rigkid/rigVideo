#include "VideoDecoder.h"

#include <algorithm>
#include <spdlog/spdlog.h>

#if defined(RIGVIDEO_HAS_FFMPEG)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#endif

namespace rigkit {
namespace video {

bool videoDecodeAvailable() {
#if defined(RIGVIDEO_HAS_FFMPEG)
	return true;
#else
	return false;
#endif
}

VideoDecoder::~VideoDecoder() {
	close();
}

#if defined(RIGVIDEO_HAS_FFMPEG)

bool VideoDecoder::open(const std::string& path) {
	close();
	m_path = path;
	m_error.clear();

	AVFormatContext* fmt = nullptr;
	if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) {
		m_error = "avformat_open_input failed";
		return false;
	}
	if (avformat_find_stream_info(fmt, nullptr) < 0) {
		m_error = "avformat_find_stream_info failed";
		avformat_close_input(&fmt);
		return false;
	}

	const int stream = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	if (stream < 0) {
		m_error = "no video stream";
		avformat_close_input(&fmt);
		return false;
	}

	AVCodecParameters* par = fmt->streams[stream]->codecpar;
	const AVCodec* codec = avcodec_find_decoder(par->codec_id);
	if (!codec) {
		m_error = "decoder not found";
		avformat_close_input(&fmt);
		return false;
	}
	AVCodecContext* ctx = avcodec_alloc_context3(codec);
	if (!ctx || avcodec_parameters_to_context(ctx, par) < 0 ||
		avcodec_open2(ctx, codec, nullptr) < 0) {
		m_error = "avcodec_open2 failed";
		if (ctx) {
			avcodec_free_context(&ctx);
		}
		avformat_close_input(&fmt);
		return false;
	}

	AVFrame* frame = av_frame_alloc();
	AVFrame* frameRgba = av_frame_alloc();
	AVPacket* pkt = av_packet_alloc();
	if (!frame || !frameRgba || !pkt) {
		m_error = "av_frame/packet alloc failed";
		av_frame_free(&frame);
		av_frame_free(&frameRgba);
		av_packet_free(&pkt);
		avcodec_free_context(&ctx);
		avformat_close_input(&fmt);
		return false;
	}

	const int w = ctx->width;
	const int h = ctx->height;
	const int bufSize = av_image_get_buffer_size(AV_PIX_FMT_RGBA, w, h, 1);
	uint8_t* buf = static_cast<uint8_t*>(av_malloc(static_cast<size_t>(bufSize)));
	av_image_fill_arrays(frameRgba->data, frameRgba->linesize, buf, AV_PIX_FMT_RGBA, w, h, 1);

	SwsContext* sws =
		sws_getContext(w, h, ctx->pix_fmt, w, h, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr,
					   nullptr);
	if (!sws) {
		m_error = "sws_getContext failed";
		av_free(buf);
		av_frame_free(&frame);
		av_frame_free(&frameRgba);
		av_packet_free(&pkt);
		avcodec_free_context(&ctx);
		avformat_close_input(&fmt);
		return false;
	}

	m_fmt = fmt;
	m_codec = ctx;
	m_frame = frame;
	m_frameRgba = frameRgba;
	m_pkt = pkt;
	m_sws = sws;
	m_stream = stream;
	m_w = w;
	m_h = h;

	AVStream* st = fmt->streams[stream];
	if (st->duration > 0 && st->time_base.den > 0) {
		m_duration = st->duration * av_q2d(st->time_base);
	} else if (fmt->duration > 0) {
		m_duration = fmt->duration / static_cast<double>(AV_TIME_BASE);
	}
	if (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0) {
		m_frameStep = av_q2d(av_inv_q(st->avg_frame_rate));
	}
	m_time = 0.0;
	m_open = true;
	spdlog::info("[VideoDecoder] opened '{}' {}x{} ({:.2f}s)", path, m_w, m_h, m_duration);
	return true;
}

void VideoDecoder::close() {
	if (m_sws) {
		sws_freeContext(static_cast<SwsContext*>(m_sws));
		m_sws = nullptr;
	}
	if (m_frameRgba) {
		AVFrame* fr = static_cast<AVFrame*>(m_frameRgba);
		if (fr->data[0]) {
			av_free(fr->data[0]);
			fr->data[0] = nullptr;
		}
		av_frame_free(&fr);
		m_frameRgba = nullptr;
	}
	if (m_frame) {
		AVFrame* fr = static_cast<AVFrame*>(m_frame);
		av_frame_free(&fr);
		m_frame = nullptr;
	}
	if (m_pkt) {
		AVPacket* pkt = static_cast<AVPacket*>(m_pkt);
		av_packet_free(&pkt);
		m_pkt = nullptr;
	}
	if (m_codec) {
		AVCodecContext* ctx = static_cast<AVCodecContext*>(m_codec);
		avcodec_free_context(&ctx);
		m_codec = nullptr;
	}
	if (m_fmt) {
		AVFormatContext* fmt = static_cast<AVFormatContext*>(m_fmt);
		avformat_close_input(&fmt);
		m_fmt = nullptr;
	}
	m_open = false;
	m_stream = -1;
	m_w = m_h = 0;
	m_time = m_duration = 0.0;
}

bool VideoDecoder::seek(double seconds) {
	if (!m_open || !m_fmt) {
		return false;
	}
	AVFormatContext* fmt = static_cast<AVFormatContext*>(m_fmt);
	AVCodecContext* ctx = static_cast<AVCodecContext*>(m_codec);
	const int64_t ts = static_cast<int64_t>(seconds / av_q2d(fmt->streams[m_stream]->time_base));
	if (av_seek_frame(fmt, m_stream, ts, AVSEEK_FLAG_BACKWARD) < 0) {
		return false;
	}
	avcodec_flush_buffers(ctx);
	m_time = seconds;
	return true;
}

bool VideoDecoder::decodeNext(std::vector<uint8_t>& rgba, int& w, int& h) {
	AVFormatContext* fmt = static_cast<AVFormatContext*>(m_fmt);
	AVCodecContext* ctx = static_cast<AVCodecContext*>(m_codec);
	AVFrame* frame = static_cast<AVFrame*>(m_frame);
	AVFrame* frameRgba = static_cast<AVFrame*>(m_frameRgba);
	AVPacket* pkt = static_cast<AVPacket*>(m_pkt);
	SwsContext* sws = static_cast<SwsContext*>(m_sws);

	while (true) {
		int ret = av_read_frame(fmt, pkt);
		if (ret < 0) {
			return false;
		}
		if (pkt->stream_index != m_stream) {
			av_packet_unref(pkt);
			continue;
		}
		ret = avcodec_send_packet(ctx, pkt);
		av_packet_unref(pkt);
		if (ret < 0) {
			continue;
		}
		ret = avcodec_receive_frame(ctx, frame);
		if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
			continue;
		}
		if (ret < 0) {
			return false;
		}

		sws_scale(sws, frame->data, frame->linesize, 0, m_h, frameRgba->data, frameRgba->linesize);
		rgba.resize(static_cast<size_t>(m_w * m_h * 4));
		const int stride = frameRgba->linesize[0];
		for (int y = 0; y < m_h; ++y) {
			std::copy(frameRgba->data[0] + y * stride, frameRgba->data[0] + y * stride + m_w * 4,
					  rgba.begin() + static_cast<size_t>(y * m_w * 4));
		}
		w = m_w;
		h = m_h;
		if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
			m_time = frame->best_effort_timestamp * av_q2d(fmt->streams[m_stream]->time_base);
		} else {
			m_time += m_frameStep;
		}
		return true;
	}
}

bool VideoDecoder::update(float dt, bool loop, std::vector<uint8_t>& rgba, int& w, int& h) {
	if (!m_open) {
		return false;
	}
	auto pull = [&]() -> bool {
		if (decodeNext(rgba, w, h)) {
			return true;
		}
		if (!loop) {
			return false;
		}
		return seek(0.0) && decodeNext(rgba, w, h);
	};
	if (dt <= 0.f) {
		return pull();
	}
	const double target = m_time + static_cast<double>(dt);
	bool got = false;
	int guard = 0;
	while (m_time < target && guard++ < 8) {
		if (!pull()) {
			return got;
		}
		got = true;
	}
	return got;
}

#else // !RIGVIDEO_HAS_FFMPEG

bool VideoDecoder::open(const std::string& path) {
	(void)path;
	m_error = "FFmpeg not linked (enable RIGVIDEO_USE_FFMPEG / install libav*)";
	spdlog::error("[VideoDecoder] {}", m_error);
	return false;
}

void VideoDecoder::close() {
	m_open = false;
	m_time = m_duration = 0.0;
	m_stream = -1;
	m_w = m_h = 0;
}

bool VideoDecoder::update(float, bool, std::vector<uint8_t>&, int&, int&) {
	return false;
}

bool VideoDecoder::decodeNext(std::vector<uint8_t>&, int&, int&) {
	return false;
}

bool VideoDecoder::seek(double) {
	return false;
}

#endif

} // namespace video
} // namespace rigkit
