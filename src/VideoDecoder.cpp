#include "VideoDecoder.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <spdlog/spdlog.h>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <objbase.h>
#include <windows.h>
#endif

#if defined(RIGVIDEO_HAS_FFMPEG)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#endif

namespace rigkit {
namespace video {

int VideoDecoder::ioInterrupt(void* opaque) {
	auto* self = static_cast<VideoDecoder*>(opaque);
	if (!self->m_run.load(std::memory_order_relaxed) ||
		self->m_cancelIo.load(std::memory_order_relaxed)) {
		return 1;
	}
	return 0;
}

bool videoDecodeAvailable() {
#if defined(RIGVIDEO_HAS_FFMPEG) || defined(_WIN32)
	return true;
#else
	return false;
#endif
}

VideoDecoder::~VideoDecoder() {
	close();
}

bool VideoDecoder::open(const std::string& path) {
	close();
	m_error.clear();
	m_path = path;
	m_remote = path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0;
	m_cancelIo.store(false);
	m_run.store(true);
	std::promise<bool> opened;
	auto fut = opened.get_future();
	m_thread = std::thread([this, path, opened = std::move(opened)]() mutable {
#if defined(_WIN32)
		const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		const bool comOwned = SUCCEEDED(hr);
#endif
		bool ok = false;
		try {
			ok = openBackend(path);
		} catch (...) {
			ok = false;
		}
		opened.set_value(ok);
		if (ok) {
			// First sample starts now. Waiting for the host tick left a blank canvas
			// on screen for the whole time the open read took.
			m_playing.store(true);
			pump();
		} else {
			closeBackend();
		}
#if defined(_WIN32)
		if (comOwned) {
			CoUninitialize();
		}
#endif
	});
	const bool ok = fut.get();
	if (!ok && m_thread.joinable()) {
		m_thread.join();
	}
	return ok;
}

void VideoDecoder::close() {
	m_playing.store(false);
	m_cancelIo.store(true);
	m_run.store(false);
	m_cv.notify_all();
	const bool threaded = m_thread.joinable();
	if (threaded) {
		m_thread.join();
	} else {
		closeBackend();
	}
	m_open = false;
	m_hasPending = false;
	m_haveTime = false;
	m_pending.clear();
	m_pendingW = m_pendingH = 0;
	m_target = 0.0;
	m_lastDecoded = -1.0;
	m_wantSeek = false;
	m_presentSeek = false;
	m_remote = false;
	m_cancelIo.store(false);
	m_jobPending.store(false);
}

void VideoDecoder::pump() {
	while (m_run.load()) {
		std::function<bool()> job;
		std::promise<bool>* prom = nullptr;
		bool doSeek = false;
		double seekTarget = 0.0;
		{
			std::unique_lock<std::mutex> lock(m_mu);
			m_cv.wait(lock, [&] {
				const double gap = m_target - m_lastDecoded;
				const bool behind =
					m_playing.load() && m_lastDecoded >= 0.0 && gap > m_frameStep * 0.5;
				// A stream that is seconds behind must not decode that gap in one burst.
				// One frame at a time, when the caller has taken the last one.
				const bool catchUp = behind && m_hasPending && !(m_remote && gap > 0.5);
				const bool needFrame = m_playing.load() && !m_hasPending;
				return !m_run.load() || static_cast<bool>(m_job) || m_wantSeek || needFrame ||
					   catchUp;
			});
			if (!m_run.load() && !m_job) {
				break;
			}
			if (m_job) {
				job = std::move(m_job);
				prom = m_jobPromise;
				m_jobPromise = nullptr;
				m_jobPending.store(false);
			} else if (m_wantSeek) {
				m_wantSeek = false;
				doSeek = true;
				seekTarget = m_target;
				m_hasPending = false;
				m_pending.clear();
				m_lastDecoded = -1.0;
			}
		}
		if (job) {
			{
				std::lock_guard<std::mutex> lock(m_mu);
				m_hasPending = false;
				m_pending.clear();
				m_lastDecoded = -1.0;
			}
			m_cancelIo.store(false);
			bool ok = false;
			try {
				ok = job();
			} catch (...) {
				ok = false;
			}
			if (prom) {
				prom->set_value(ok);
			}
			continue;
		}
		if (doSeek) {
			// Seek on this thread. The caller already returned. A network stream
			// publishes the first frame and keeps playing; walking a GOP over HTTP
			// is what froze the window.
			m_cancelIo.store(false);
			const bool sought = seek(seekTarget);
			const int limit = m_remote ? 1 : 240;
			std::vector<uint8_t> walked;
			int ww = 0;
			int wh = 0;
			FrameLayout wl = FrameLayout::Rgba;
			bool have = false;
			if (sought) {
				for (int i = 0; i < limit; ++i) {
					{
						std::lock_guard<std::mutex> lock(m_mu);
						if (m_wantSeek || !m_run.load() || m_jobPending.load()) {
							have = false;
							break;
						}
					}
					m_cancelIo.store(false);
					std::vector<uint8_t> next;
					int nw = 0;
					int nh = 0;
					FrameLayout nl = FrameLayout::Rgba;
					if (!decodeNext(next, nw, nh, nl)) {
						break;
					}
					walked.swap(next);
					ww = nw;
					wh = nh;
					wl = nl;
					have = true;
					if (m_remote || m_time + m_frameStep * 0.5 >= seekTarget) {
						break;
					}
				}
			}
			if (have) {
				std::lock_guard<std::mutex> lock(m_mu);
				if (!m_wantSeek) {
					m_pending.swap(walked);
					m_pendingW = ww;
					m_pendingH = wh;
					m_pendingLayout = wl;
					m_pendingTime = m_time;
					m_lastDecoded = m_time;
					m_hasPending = true;
					m_presentSeek = true;
				}
			}
			continue;
		}

		std::vector<uint8_t> frame;
		int fw = 0;
		int fh = 0;
		FrameLayout fl = FrameLayout::Rgba;
		m_cancelIo.store(false);
		bool ok = decodeNext(frame, fw, fh, fl);
		if (!ok) {
			bool abandon = false;
			{
				std::lock_guard<std::mutex> lock(m_mu);
				abandon = m_wantSeek || m_jobPending.load();
			}
			if (abandon || !m_run.load()) {
				continue;
			}
		}
		if (!ok && m_loop.load()) {
			m_cancelIo.store(false);
			ok = seek(0.0) && decodeNext(frame, fw, fh, fl);
		}
		if (!ok) {
			std::unique_lock<std::mutex> lock(m_mu);
			m_cv.wait_for(lock, std::chrono::milliseconds(20),
						  [&] { return !m_run.load() || static_cast<bool>(m_job) || m_wantSeek; });
			continue;
		}
		{
			std::lock_guard<std::mutex> lock(m_mu);
			m_pending.swap(frame);
			m_pendingW = fw;
			m_pendingH = fh;
			m_pendingLayout = fl;
			m_pendingTime = m_time;
			m_lastDecoded = m_time;
			m_hasPending = true;
			m_presentSeek = false;
		}
	}
	{
		std::promise<bool>* prom = nullptr;
		{
			std::lock_guard<std::mutex> lock(m_mu);
			m_job = nullptr;
			prom = m_jobPromise;
			m_jobPromise = nullptr;
		}
		if (prom) {
			prom->set_value(false);
		}
	}
	closeBackend();
}

bool VideoDecoder::onWorker(const std::function<bool()>& fn) {
	if (!m_thread.joinable()) {
		return fn();
	}
	if (std::this_thread::get_id() == m_thread.get_id()) {
		return fn();
	}
	std::promise<bool> done;
	auto fut = done.get_future();
	{
		std::lock_guard<std::mutex> lock(m_mu);
		m_job = fn;
		m_jobPromise = &done;
		m_jobPending.store(true);
		m_cancelIo.store(true);
	}
	m_cv.notify_one();
	return fut.get();
}

bool VideoDecoder::takePending(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout,
							   bool ignoreClock) {
	{
		std::lock_guard<std::mutex> lock(m_mu);
		if (!m_hasPending) {
			return false;
		}
		// Hold a frame the clock has not reached yet (slow rates, pause).
		// A seek result is the frame the scrub asked for; show it even when the
		// sample time sits a little after the playhead. Stepped reads
		// (`ignoreClock`) take the pending frame as the next frame in sequence.
		if (!ignoreClock && !m_presentSeek && m_pendingTime > m_target + m_frameStep * 0.5) {
			return false;
		}
		pixels.swap(m_pending);
		w = m_pendingW;
		h = m_pendingH;
		layout = m_pendingLayout;
		m_time = m_pendingTime;
		m_hasPending = false;
		m_presentSeek = false;
	}
	m_cv.notify_one();
	return w > 0 && h > 0 && !pixels.empty();
}

void VideoDecoder::follow(double mediaTime, bool loop, bool playing, bool forceSeek) {
	if (!m_open) {
		return;
	}
	if (mediaTime < 0.0) {
		mediaTime = 0.0;
	}
	m_loop.store(loop);
	{
		std::lock_guard<std::mutex> lock(m_mu);
		const double prev = m_target;
		m_target = mediaTime;
		// A stream seek is only the explicit scrub. A drag that rewrites the
		// playhead must not call into the HTTP reader; that read blocks, and
		// catching up afterwards decodes the whole gap before the window draws.
		const bool jump = !m_remote && std::abs(mediaTime - prev) > 1.0;
		if (forceSeek || jump) {
			m_wantSeek = true;
			if (m_remote) {
				m_cancelIo.store(true);
			}
		}
	}
	m_playing.store(playing);
	m_cv.notify_one();
}

bool VideoDecoder::takeFrame(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout) {
	if (!m_open) {
		return false;
	}
	return takePending(pixels, w, h, layout);
}

bool VideoDecoder::update(float dt, bool loop, std::vector<uint8_t>& pixels, int& w, int& h,
						  FrameLayout& layout, bool playing, float rate) {
	if (!m_open) {
		return false;
	}
	if (dt <= 0.f) {
		// Stepped read: the pump's pending frame is the next frame in sequence,
		// so take it instead of decoding past it, and stop the pump racing ahead.
		m_playing.store(false);
		if (takePending(pixels, w, h, layout, true)) {
			return true;
		}
		return onWorker([&] {
			if (decodeNext(pixels, w, h, layout)) {
				return true;
			}
			if (!loop) {
				return false;
			}
			return seek(0.0) && decodeNext(pixels, w, h, layout);
		});
	}
	if (!(rate > 0.f)) {
		rate = 0.f;
	} else if (rate > 4.f) {
		rate = 4.f;
	}
	double target = 0.0;
	{
		std::lock_guard<std::mutex> lock(m_mu);
		target = m_target + static_cast<double>(dt) * static_cast<double>(rate);
	}
	if (m_duration > 0.0) {
		if (loop) {
			while (target >= m_duration) {
				target -= m_duration;
			}
		} else if (target >= m_duration) {
			target = std::max(0.0, m_duration - m_frameStep);
			playing = false;
		}
	}
	follow(target, loop, playing && rate > 0.f, false);
	return takePending(pixels, w, h, layout);
}

bool VideoDecoder::readAt(double seconds, std::vector<uint8_t>& pixels, int& w, int& h,
						  FrameLayout& layout) {
	if (!m_open) {
		return false;
	}
	return onWorker([&] { return readAtUnlocked(seconds, pixels, w, h, layout); });
}

bool VideoDecoder::readAtUnlocked(double seconds, std::vector<uint8_t>& pixels, int& w, int& h,
								  FrameLayout& layout) {
	if (m_duration > 0.0) {
		seconds = std::clamp(seconds, 0.0, std::max(0.0, m_duration - m_frameStep * 0.5));
	}
	if (seconds < 0.0) {
		seconds = 0.0;
	}
	if (!seek(seconds) && !seek(0.0)) {
		return false;
	}
	int guard = 0;
	while (guard++ < 180) {
		if (!decodeNext(pixels, w, h, layout)) {
			return !pixels.empty();
		}
		if (m_time + m_frameStep * 0.5 >= seconds) {
			return true;
		}
	}
	return !pixels.empty();
}

bool VideoDecoder::seekTo(double seconds) {
	if (!m_open) {
		return false;
	}
	return onWorker([this, seconds] { return seek(seconds); });
}

bool VideoDecoder::parkAtStart() {
	if (!m_open) {
		return false;
	}
	m_playing.store(false);
	m_loop.store(false);
	return onWorker([this] { return seek(0.0); });
}

bool VideoDecoder::readNext(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout) {
	if (!m_open) {
		return false;
	}
	m_playing.store(false);
	if (takePending(pixels, w, h, layout, true)) {
		return true;
	}
	return onWorker([&] { return decodeNext(pixels, w, h, layout); });
}

#if defined(RIGVIDEO_HAS_FFMPEG)

bool VideoDecoder::openBackend(const std::string& path) {
	m_path = path;
	m_error.clear();
	m_haveTime = false;

	AVFormatContext* fmt = avformat_alloc_context();
	if (!fmt) {
		m_error = "avformat_alloc_context failed";
		return false;
	}
	fmt->interrupt_callback.callback = &VideoDecoder::ioInterrupt;
	fmt->interrupt_callback.opaque = this;
	AVDictionary* opts = nullptr;
	const bool http = path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0;
	if (http) {
		// YouTube throttles players that do not look like a browser.
		av_dict_set(&opts, "user_agent",
					"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
					"(KHTML, like Gecko) Chrome/129.0.0.0 Safari/537.36",
					0);
		av_dict_set(&opts, "reconnect", "1", 0);
		av_dict_set(&opts, "reconnect_streamed", "1", 0);
		av_dict_set(&opts, "multiple_requests", "1", 0);
	}
	if (avformat_open_input(&fmt, path.c_str(), nullptr, &opts) < 0) {
		av_dict_free(&opts);
		m_error = "avformat_open_input failed";
		return false;
	}
	av_dict_free(&opts);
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
	const AVCodec* hw = nullptr;
#if defined(__linux__)
	// Prefer V4L2 M2M hardware decode where the platform ships it (Raspberry Pi).
	// avcodec_open2 fails without the device, so the software ladder still applies.
	const char* hwName = nullptr;
	switch (par->codec_id) {
	case AV_CODEC_ID_H264:
		hwName = "h264_v4l2m2m";
		break;
	case AV_CODEC_ID_HEVC:
		hwName = "hevc_v4l2m2m";
		break;
	case AV_CODEC_ID_MPEG4:
		hwName = "mpeg4_v4l2m2m";
		break;
	case AV_CODEC_ID_VP8:
		hwName = "vp8_v4l2m2m";
		break;
	default:
		break;
	}
	if (hwName) {
		hw = avcodec_find_decoder_by_name(hwName);
	}
#endif
	const AVCodec* sw = avcodec_find_decoder(par->codec_id);
	if (!hw && !sw) {
		m_error = "decoder not found";
		avformat_close_input(&fmt);
		return false;
	}

	AVCodecContext* ctx = nullptr;
	for (const AVCodec* candidate : {hw, sw}) {
		if (!candidate) {
			continue;
		}
		ctx = avcodec_alloc_context3(candidate);
		if (ctx && avcodec_parameters_to_context(ctx, par) >= 0 &&
			avcodec_open2(ctx, candidate, nullptr) >= 0) {
			break;
		}
		if (ctx) {
			avcodec_free_context(&ctx);
			ctx = nullptr;
		}
	}
	if (!ctx) {
		m_error = "avcodec_open2 failed";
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

	m_fmt = fmt;
	m_codec = ctx;
	m_frame = frame;
	m_frameRgba = frameRgba;
	m_pkt = pkt;
	// sws + RGBA buffer are built from the first decoded frame: hardware decoders
	// (V4L2 M2M) only report the negotiated pixel format once a frame arrives.
	m_sws = nullptr;
	m_srcFmt = -1;
	m_stream = stream;
	m_w = ctx->width > 0 ? ctx->width : par->width;
	m_h = ctx->height > 0 ? ctx->height : par->height;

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
	spdlog::info("[VideoDecoder] opened '{}' {}x{} ({:.2f}s, FFmpeg {})", path, m_w, m_h,
				 m_duration, ctx->codec ? ctx->codec->name : "?");
	return true;
}

void VideoDecoder::closeBackend() {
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
	m_srcFmt = -1;
	m_haveTime = false;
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
	m_haveTime = false;
	return true;
}

bool VideoDecoder::decodeNext(std::vector<uint8_t>& rgba, int& w, int& h, FrameLayout& layout) {
	AVFormatContext* fmt = static_cast<AVFormatContext*>(m_fmt);
	AVCodecContext* ctx = static_cast<AVCodecContext*>(m_codec);
	AVFrame* frame = static_cast<AVFrame*>(m_frame);
	AVFrame* frameRgba = static_cast<AVFrame*>(m_frameRgba);
	AVPacket* pkt = static_cast<AVPacket*>(m_pkt);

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

		// (Re)build the converter from the decoded frame: hardware decoders report
		// the real format/size only now, and streams may switch mid-file.
		if (!m_sws || frame->format != m_srcFmt || frame->width != m_w || frame->height != m_h) {
			if (frame->width <= 0 || frame->height <= 0 || frame->format < 0) {
				return false;
			}
			if (m_sws) {
				sws_freeContext(static_cast<SwsContext*>(m_sws));
				m_sws = nullptr;
			}
			if (frameRgba->data[0]) {
				av_free(frameRgba->data[0]);
				frameRgba->data[0] = nullptr;
			}
			m_w = frame->width;
			m_h = frame->height;
			m_srcFmt = frame->format;
			const int bufSize = av_image_get_buffer_size(AV_PIX_FMT_BGRA, m_w, m_h, 1);
			uint8_t* buf = static_cast<uint8_t*>(av_malloc(static_cast<size_t>(bufSize)));
			av_image_fill_arrays(frameRgba->data, frameRgba->linesize, buf, AV_PIX_FMT_BGRA, m_w,
								 m_h, 1);
			m_sws = sws_getContext(m_w, m_h, static_cast<AVPixelFormat>(m_srcFmt), m_w, m_h,
								   AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
			if (!m_sws) {
				m_error = "sws_getContext failed";
				return false;
			}
		}
		sws_scale(static_cast<SwsContext*>(m_sws), frame->data, frame->linesize, 0, m_h,
				  frameRgba->data, frameRgba->linesize);
		rgba.resize(static_cast<size_t>(m_w * m_h * 4));
		const int stride = frameRgba->linesize[0];
		for (int y = 0; y < m_h; ++y) {
			std::copy(frameRgba->data[0] + y * stride, frameRgba->data[0] + y * stride + m_w * 4,
					  rgba.begin() + static_cast<size_t>(y * m_w * 4));
		}
		w = m_w;
		h = m_h;
		layout = FrameLayout::Bgra;
		if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
			m_time = frame->best_effort_timestamp * av_q2d(fmt->streams[m_stream]->time_base);
		} else {
			m_time += m_frameStep;
		}
		return true;
	}
}

#elif defined(_WIN32) // Media Foundation

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propkey.h>
#include <propsys.h>
#include <propvarutil.h>

namespace {

bool ensureMfStarted() {
	static bool once = false;
	static bool ok = false;
	if (once) {
		return ok;
	}
	once = true;
	HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
		spdlog::warn("[VideoDecoder] CoInitializeEx failed: 0x{:08x}", static_cast<unsigned>(hr));
		return false;
	}
	hr = MFStartup(MF_VERSION);
	if (FAILED(hr)) {
		spdlog::warn("[VideoDecoder] MFStartup failed: 0x{:08x}", static_cast<unsigned>(hr));
		return false;
	}
	ok = true;
	return true;
}

std::wstring utf8ToWide(const std::string& s) {
	if (s.empty()) {
		return {};
	}
	const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	if (n <= 1) {
		return {};
	}
	std::wstring out(static_cast<size_t>(n - 1), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), n);
	return out;
}

template <typename T> void safeRelease(T*& p) {
	if (p) {
		p->Release();
		p = nullptr;
	}
}

/// Read frame size, row stride, and frame step from the reader's current output type.
/// Decoders pad coded frames (128x72 H.264 ships as 128x80); the display aperture
/// carries the true picture size, so `w`/`h` report the aperture while `codedW`/
/// `codedH` and `apX`/`apY` describe where the picture sits inside the coded frame.
bool readOutputFormat(IMFSourceReader* reader, int& w, int& h, int& codedW, int& codedH, int& apX,
					  int& apY, int& stride, double& frameStep, bool& nv12) {
	IMFMediaType* type = nullptr;
	if (FAILED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
										   &type)) ||
		!type) {
		return false;
	}
	UINT32 uw = 0;
	UINT32 uh = 0;
	const bool ok =
		SUCCEEDED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &uw, &uh)) && uw > 0 && uh > 0;
	if (ok) {
		w = codedW = static_cast<int>(uw);
		h = codedH = static_cast<int>(uh);
		apX = apY = 0;
		MFVideoArea area = {};
		for (const GUID key : {MF_MT_GEOMETRIC_APERTURE, MF_MT_MINIMUM_DISPLAY_APERTURE}) {
			if (SUCCEEDED(
					type->GetBlob(key, reinterpret_cast<UINT8*>(&area), sizeof(area), nullptr)) &&
				area.Area.cx > 0 && area.Area.cy > 0 && area.Area.cx <= codedW &&
				area.Area.cy <= codedH && area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
				area.OffsetX.value + area.Area.cx <= codedW &&
				area.OffsetY.value + area.Area.cy <= codedH) {
				w = static_cast<int>(area.Area.cx);
				h = static_cast<int>(area.Area.cy);
				apX = area.OffsetX.value;
				apY = area.OffsetY.value;
				break;
			}
		}
		GUID subtype = {};
		nv12 = SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12;
		UINT32 s = 0;
		stride = SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &s))
					 ? static_cast<int>(static_cast<INT32>(s))
					 : (nv12 ? w : w * 4);
		UINT32 num = 0;
		UINT32 den = 0;
		if (SUCCEEDED(MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &num, &den)) && num > 0 &&
			den > 0) {
			frameStep = static_cast<double>(den) / static_cast<double>(num);
		}
	}
	type->Release();
	return ok;
}

// YouTube throttles the Media Foundation user-agent. A browser agent keeps the
// same signed URL at full speed. Buffering is one second so the first sample
// is not held for the default multi-second window.
constexpr wchar_t kBrowserUa[] = L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
								 L"(KHTML, like Gecko) Chrome/129.0.0.0 Safari/537.36";

// MinGW's mfidl.h does not declare these. Same keys as the Windows SDK.
const GUID kMfBrowserUserAgent = {
	0x3cb1f28b, 0x0505, 0x4c5d, {0xae, 0x71, 0x0a, 0x55, 0x63, 0x44, 0xef, 0xa1}};
const GUID kMfPlayerUserAgent = {
	0x3cb1f292, 0x0505, 0x4c5d, {0xae, 0x71, 0x0a, 0x55, 0x63, 0x44, 0xef, 0xa1}};
const GUID kMfBufferingTime = {
	0x3cb1f276, 0x0505, 0x4c5d, {0xae, 0x71, 0x0a, 0x55, 0x63, 0x44, 0xef, 0xa1}};

bool setPropString(IPropertyStore* props, const GUID& id, const wchar_t* value) {
	if (!props || !value) {
		return false;
	}
	PROPERTYKEY key{};
	key.fmtid = id;
	key.pid = 0;
	PROPVARIANT var;
	PropVariantInit(&var);
	if (FAILED(InitPropVariantFromString(value, &var))) {
		return false;
	}
	const HRESULT hr = props->SetValue(key, var);
	PropVariantClear(&var);
	return SUCCEEDED(hr);
}

bool setPropUint64(IPropertyStore* props, const GUID& id, ULONGLONG value) {
	if (!props) {
		return false;
	}
	PROPERTYKEY key{};
	key.fmtid = id;
	key.pid = 0;
	PROPVARIANT var;
	PropVariantInit(&var);
	if (FAILED(InitPropVariantFromUInt64(value, &var))) {
		return false;
	}
	const HRESULT hr = props->SetValue(key, var);
	PropVariantClear(&var);
	return SUCCEEDED(hr);
}

bool readerFromUrl(const std::wstring& url, IMFAttributes* attr, IMFSourceReader*& reader,
				   IMFMediaSource*& ownedSource) {
	reader = nullptr;
	ownedSource = nullptr;
	const bool http = url.rfind(L"http://", 0) == 0 || url.rfind(L"https://", 0) == 0;
	if (http) {
		IPropertyStore* props = nullptr;
		if (SUCCEEDED(PSCreateMemoryPropertyStore(IID_PPV_ARGS(&props))) && props) {
			setPropString(props, kMfBrowserUserAgent, kBrowserUa);
			setPropString(props, kMfPlayerUserAgent, kBrowserUa);
			setPropUint64(props, kMfBufferingTime, 10000000ull);
			IMFSourceResolver* resolver = nullptr;
			if (SUCCEEDED(MFCreateSourceResolver(&resolver)) && resolver) {
				MF_OBJECT_TYPE objType = MF_OBJECT_INVALID;
				IUnknown* unk = nullptr;
				const HRESULT hr = resolver->CreateObjectFromURL(
					url.c_str(),
					MF_RESOLUTION_MEDIASOURCE |
						MF_RESOLUTION_CONTENT_DOES_NOT_HAVE_TO_MATCH_EXTENSION_OR_MIME_TYPE,
					props, &objType, &unk);
				if (SUCCEEDED(hr) && unk) {
					IMFMediaSource* source = nullptr;
					if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&source))) && source) {
						if (SUCCEEDED(MFCreateSourceReaderFromMediaSource(source, attr, &reader)) &&
							reader) {
							ownedSource = source;
							source = nullptr;
						}
					}
					safeRelease(source);
				}
				safeRelease(unk);
			}
			safeRelease(resolver);
		}
		safeRelease(props);
		if (reader) {
			return true;
		}
	}
	return SUCCEEDED(MFCreateSourceReaderFromURL(url.c_str(), attr, &reader)) && reader != nullptr;
}

void selectVideoStream(IMFSourceReader* reader) {
	reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
	reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
}

bool setVideoSubtype(IMFSourceReader* reader, const GUID& subtype, bool withNativeSize) {
	IMFMediaType* want = nullptr;
	if (FAILED(MFCreateMediaType(&want)) || !want) {
		return false;
	}
	HRESULT hr = want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	if (SUCCEEDED(hr)) {
		hr = want->SetGUID(MF_MT_SUBTYPE, subtype);
	}
	if (SUCCEEDED(hr) && withNativeSize) {
		IMFMediaType* native = nullptr;
		if (SUCCEEDED(reader->GetNativeMediaType(
				static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &native)) &&
			native) {
			UINT32 uw = 0;
			UINT32 uh = 0;
			if (SUCCEEDED(MFGetAttributeSize(native, MF_MT_FRAME_SIZE, &uw, &uh)) && uw > 0 &&
				uh > 0) {
				hr = MFSetAttributeSize(want, MF_MT_FRAME_SIZE, uw, uh);
			}
			UINT32 num = 0;
			UINT32 den = 0;
			if (SUCCEEDED(hr) &&
				SUCCEEDED(MFGetAttributeRatio(native, MF_MT_FRAME_RATE, &num, &den)) && num > 0 &&
				den > 0) {
				hr = MFSetAttributeRatio(want, MF_MT_FRAME_RATE, num, den);
			}
			native->Release();
		}
	}
	if (SUCCEEDED(hr)) {
		hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
										 nullptr, want);
	}
	want->Release();
	return SUCCEEDED(hr);
}

IMFAttributes* readerAttributes(bool advanced) {
	IMFAttributes* attr = nullptr;
	if (FAILED(MFCreateAttributes(&attr, 3)) || !attr) {
		return nullptr;
	}
	attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
	if (advanced) {
		attr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
	}
	return attr;
}

/// Copy the display aperture (`w`x`h` at `apX`,`apY`) out of a coded NV12 frame
/// (`srcW`x`srcH`, planes laid out at the coded size) into a tight NV12 buffer.
bool copyNv12(const BYTE* data, DWORD len, int w, int h, int srcW, int srcH, int apX, int apY,
			  int stride, std::vector<uint8_t>& dst) {
	if (!data || w < 2 || h < 2 || (w & 1) || (h & 1) || srcW < w || srcH < h) {
		return false;
	}
	const bool bottomUp = stride < 0;
	const int srcStride = stride < 0 ? -stride : (stride > 0 ? stride : srcW);
	if (srcStride < srcW) {
		return false;
	}
	const size_t need = static_cast<size_t>(srcStride) * static_cast<size_t>(srcH) * 3u / 2u;
	if (static_cast<size_t>(len) < need) {
		return false;
	}
	const size_t yBytes = static_cast<size_t>(w) * static_cast<size_t>(h);
	dst.resize(yBytes + yBytes / 2u);
	for (int y = 0; y < h; ++y) {
		const int sy = bottomUp ? (srcH - 1 - (apY + y)) : (apY + y);
		std::memcpy(dst.data() + static_cast<size_t>(y) * static_cast<size_t>(w),
					data + static_cast<size_t>(sy) * static_cast<size_t>(srcStride) +
						static_cast<size_t>(apX),
					static_cast<size_t>(w));
	}
	const BYTE* uv = data + static_cast<size_t>(srcStride) * static_cast<size_t>(srcH);
	const int uvRows = h / 2;
	const int srcUvRows = srcH / 2;
	for (int y = 0; y < uvRows; ++y) {
		const int sy = bottomUp ? (srcUvRows - 1 - (apY / 2 + y)) : (apY / 2 + y);
		std::memcpy(dst.data() + yBytes + static_cast<size_t>(y) * static_cast<size_t>(w),
					uv + static_cast<size_t>(sy) * static_cast<size_t>(srcStride) +
						static_cast<size_t>(apX),
					static_cast<size_t>(w));
	}
	return true;
}

void noteSampleTime(double& time, bool& haveTime, double frameStep, LONGLONG ts) {
	double sample = static_cast<double>(ts) / 1e7;
	const double step = frameStep > 0.0 ? frameStep : (1.0 / 30.0);
	if (haveTime && sample <= time) {
		sample = time + step;
	}
	time = sample;
	haveTime = true;
}

} // namespace

bool VideoDecoder::openBackend(const std::string& path) {
	m_path = path;
	m_error.clear();
	m_nv12 = false;
	m_haveTime = false;
	m_mfSource = nullptr;

	if (!ensureMfStarted()) {
		m_error = "Media Foundation startup failed";
		return false;
	}

	const std::wstring wide = utf8ToWide(path);
	if (wide.empty()) {
		m_error = "empty path";
		return false;
	}

	auto failOpen = [&](const char* why, HRESULT hr, IMFSourceReader* reader,
						IMFMediaSource* source) {
		m_error = why;
		if (hr != S_OK) {
			spdlog::error("[VideoDecoder] '{}': {} (0x{:08x})", path, m_error,
						  static_cast<unsigned>(hr));
		} else {
			spdlog::error("[VideoDecoder] '{}': {}", path, m_error);
		}
		safeRelease(reader);
		if (source) {
			source->Shutdown();
		}
		safeRelease(source);
		return false;
	};

	IMFAttributes* attr = readerAttributes(false);
	IMFSourceReader* reader = nullptr;
	IMFMediaSource* source = nullptr;
	if (!readerFromUrl(wide, attr, reader, source)) {
		safeRelease(attr);
		return failOpen("cannot open file (MFCreateSourceReaderFromURL failed)", E_FAIL, reader,
						source);
	}
	safeRelease(attr);
	selectVideoStream(reader);

	// NV12 is the hardware decoder's native layout. RGB32 forces a software
	// color convert of the whole frame on every sample.
	if (!setVideoSubtype(reader, MFVideoFormat_NV12, true)) {
		safeRelease(reader);
		attr = readerAttributes(true);
		bool opened = false;
		if (source) {
			opened = SUCCEEDED(MFCreateSourceReaderFromMediaSource(source, attr, &reader)) &&
					 reader != nullptr;
		} else {
			opened = readerFromUrl(wide, attr, reader, source);
		}
		safeRelease(attr);
		if (!opened) {
			return failOpen("cannot open file (MFCreateSourceReaderFromURL failed)", E_FAIL, reader,
							source);
		}
		selectVideoStream(reader);
		if (!setVideoSubtype(reader, MFVideoFormat_RGB32, false)) {
			return failOpen("no NV12 or RGB32 output for this file (unsupported codec?)", E_FAIL,
							reader, source);
		}
	}

	if (!readOutputFormat(reader, m_w, m_h, m_codedW, m_codedH, m_apX, m_apY, m_stride, m_frameStep,
						  m_nv12)) {
		return failOpen("cannot read output format", S_OK, reader, source);
	}

	PROPVARIANT var;
	PropVariantInit(&var);
	if (SUCCEEDED(reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE),
												   MF_PD_DURATION, &var)) &&
		var.vt == VT_UI8) {
		m_duration = static_cast<double>(var.uhVal.QuadPart) / 1e7;
	}
	PropVariantClear(&var);

	m_fmt = reader;
	m_mfSource = source;
	m_time = 0.0;
	m_open = true;
	const double fps = m_frameStep > 0.0 ? 1.0 / m_frameStep : 0.0;
	spdlog::info("[VideoDecoder] opened '{}' {}x{} ({:.2f}s, {:.2f} fps, Media Foundation {})",
				 path, m_w, m_h, m_duration, fps, m_nv12 ? "NV12" : "RGB32");
	return true;
}

void VideoDecoder::closeBackend() {
	if (m_fmt) {
		static_cast<IMFSourceReader*>(m_fmt)->Release();
		m_fmt = nullptr;
	}
	if (m_mfSource) {
		auto* source = static_cast<IMFMediaSource*>(m_mfSource);
		source->Shutdown();
		source->Release();
		m_mfSource = nullptr;
	}
	m_open = false;
	m_nv12 = false;
	m_haveTime = false;
	m_stream = -1;
	m_stride = 0;
	m_w = m_h = 0;
	m_codedW = m_codedH = 0;
	m_apX = m_apY = 0;
	m_time = m_duration = 0.0;
}

bool VideoDecoder::seek(double seconds) {
	auto* reader = static_cast<IMFSourceReader*>(m_fmt);
	if (!m_open || !reader) {
		return false;
	}
	PROPVARIANT var;
	PropVariantInit(&var);
	var.vt = VT_I8;
	var.hVal.QuadPart = static_cast<LONGLONG>(seconds * 1e7);
	const HRESULT hr = reader->SetCurrentPosition(GUID_NULL, var);
	PropVariantClear(&var);
	if (FAILED(hr)) {
		return false;
	}
	m_time = seconds;
	m_haveTime = false;
	return true;
}

bool VideoDecoder::decodeNext(std::vector<uint8_t>& rgba, int& w, int& h, FrameLayout& layout) {
	auto* reader = static_cast<IMFSourceReader*>(m_fmt);
	if (!reader) {
		return false;
	}
	while (true) {
		DWORD streamIdx = 0;
		DWORD flags = 0;
		LONGLONG ts = 0;
		IMFSample* sample = nullptr;
		HRESULT hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
										&streamIdx, &flags, &ts, &sample);
		if (FAILED(hr)) {
			safeRelease(sample);
			return false;
		}
		if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
			safeRelease(sample);
			return false;
		}
		if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
			readOutputFormat(reader, m_w, m_h, m_codedW, m_codedH, m_apX, m_apY, m_stride,
							 m_frameStep, m_nv12);
		}
		if (!sample) {
			continue;
		}

		IMFMediaBuffer* buf = nullptr;
		hr = sample->ConvertToContiguousBuffer(&buf);
		bool ok = false;
		if (SUCCEEDED(hr) && buf) {
			BYTE* data = nullptr;
			DWORD len = 0;
			if (SUCCEEDED(buf->Lock(&data, nullptr, &len)) && data) {
				if (m_nv12) {
					ok = copyNv12(data, len, m_w, m_h, m_codedW, m_codedH, m_apX, m_apY, m_stride,
								  rgba);
					if (ok) {
						w = m_w;
						h = m_h;
						layout = FrameLayout::Nv12;
					}
				} else {
					const int stride = (m_stride != 0) ? m_stride : m_codedW * 4;
					const size_t absStride = static_cast<size_t>(stride < 0 ? -stride : stride);
					// Bottom-up (negative stride) rows run last-to-first in the buffer.
					if (len >= absStride * static_cast<size_t>(m_codedH)) {
						// RGB32 is BGRX. Copy the aperture rows (flip if bottom-up).
						// Alpha stays 0; the GL upload swizzle treats it as opaque.
						rgba.resize(static_cast<size_t>(m_w) * static_cast<size_t>(m_h) * 4u);
						const bool bottomUp = stride < 0;
						for (int y = 0; y < m_h; ++y) {
							const int sy = bottomUp ? (m_codedH - 1 - (m_apY + y)) : (m_apY + y);
							const BYTE* src = data + absStride * static_cast<size_t>(sy) +
											  static_cast<size_t>(m_apX) * 4u;
							std::memcpy(rgba.data() +
											static_cast<size_t>(y) * static_cast<size_t>(m_w) * 4u,
										src, static_cast<size_t>(m_w) * 4u);
						}
						w = m_w;
						h = m_h;
						layout = FrameLayout::Bgra;
						ok = true;
					}
				}
				buf->Unlock();
			}
		}
		safeRelease(buf);
		sample->Release();
		if (!ok) {
			continue;
		}
		noteSampleTime(m_time, m_haveTime, m_frameStep, ts);
		return true;
	}
}

#else // no decode backend

bool VideoDecoder::openBackend(const std::string& path) {
	(void)path;
	m_error = "no video decode backend (enable RIGVIDEO_USE_FFMPEG / install libav*)";
	spdlog::error("[VideoDecoder] {}", m_error);
	return false;
}

void VideoDecoder::closeBackend() {
	m_open = false;
	m_haveTime = false;
	m_time = m_duration = 0.0;
	m_stream = -1;
	m_w = m_h = 0;
}

bool VideoDecoder::decodeNext(std::vector<uint8_t>&, int&, int&, FrameLayout&) {
	return false;
}

bool VideoDecoder::seek(double) {
	return false;
}

#endif

} // namespace video
} // namespace rigkit
