#include "VideoDecoder.h"

#include <algorithm>
#include <cstring>
#include <spdlog/spdlog.h>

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

bool VideoDecoder::update(float dt, bool loop, std::vector<uint8_t>& pixels, int& w, int& h,
						  FrameLayout& layout) {
	if (!m_open) {
		return false;
	}
	layout = FrameLayout::Rgba;
	auto pull = [&]() -> bool {
		if (decodeNext(pixels, w, h, layout)) {
			return true;
		}
		if (!loop) {
			return false;
		}
		return seek(0.0) && decodeNext(pixels, w, h, layout);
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

bool VideoDecoder::readAt(double seconds, std::vector<uint8_t>& pixels, int& w, int& h,
						  FrameLayout& layout) {
	if (!m_open) {
		return false;
	}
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
	return seek(seconds);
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
	m_srcFmt = -1;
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
bool readOutputFormat(IMFSourceReader* reader, int& w, int& h, int& stride, double& frameStep) {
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
		w = static_cast<int>(uw);
		h = static_cast<int>(uh);
		UINT32 s = 0;
		stride = SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &s))
					 ? static_cast<int>(static_cast<INT32>(s))
					 : w * 4;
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

} // namespace

bool VideoDecoder::open(const std::string& path) {
	close();
	m_path = path;
	m_error.clear();

	if (!ensureMfStarted()) {
		m_error = "Media Foundation startup failed";
		return false;
	}

	IMFAttributes* attr = nullptr;
	HRESULT hr = MFCreateAttributes(&attr, 1);
	if (SUCCEEDED(hr) && attr) {
		attr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
	}
	IMFSourceReader* reader = nullptr;
	hr = MFCreateSourceReaderFromURL(utf8ToWide(path).c_str(), attr, &reader);
	safeRelease(attr);
	if (FAILED(hr) || !reader) {
		m_error = "cannot open file (MFCreateSourceReaderFromURL failed)";
		spdlog::error("[VideoDecoder] '{}': {} (0x{:08x})", path, m_error,
					  static_cast<unsigned>(hr));
		safeRelease(reader);
		return false;
	}

	reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
	reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);

	IMFMediaType* want = nullptr;
	hr = MFCreateMediaType(&want);
	if (SUCCEEDED(hr)) {
		hr = want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	}
	if (SUCCEEDED(hr)) {
		hr = want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
	}
	if (SUCCEEDED(hr)) {
		hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
										 nullptr, want);
	}
	safeRelease(want);
	if (FAILED(hr)) {
		m_error = "no RGB32 output for this file (unsupported codec?)";
		spdlog::error("[VideoDecoder] '{}': {} (0x{:08x})", path, m_error,
					  static_cast<unsigned>(hr));
		safeRelease(reader);
		return false;
	}

	if (!readOutputFormat(reader, m_w, m_h, m_stride, m_frameStep)) {
		m_error = "cannot read output format";
		spdlog::error("[VideoDecoder] '{}': {}", path, m_error);
		safeRelease(reader);
		return false;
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
	m_time = 0.0;
	m_open = true;
	spdlog::info("[VideoDecoder] opened '{}' {}x{} ({:.2f}s, Media Foundation)", path, m_w, m_h,
				 m_duration);
	return true;
}

void VideoDecoder::close() {
	if (m_fmt) {
		static_cast<IMFSourceReader*>(m_fmt)->Release();
		m_fmt = nullptr;
	}
	m_open = false;
	m_stream = -1;
	m_stride = 0;
	m_w = m_h = 0;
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
			readOutputFormat(reader, m_w, m_h, m_stride, m_frameStep);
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
				const int stride = (m_stride != 0) ? m_stride : m_w * 4;
				const size_t absStride = static_cast<size_t>(stride < 0 ? -stride : stride);
				// Bottom-up (negative stride) rows run last-to-first in the buffer.
				if (len >= absStride * static_cast<size_t>(m_h)) {
					// RGB32 is BGRX. Copy rows (flip if bottom-up). Alpha stays 0;
					// the GL upload swizzle treats it as opaque.
					rgba.resize(static_cast<size_t>(m_w) * static_cast<size_t>(m_h) * 4u);
					const bool bottomUp = stride < 0;
					for (int y = 0; y < m_h; ++y) {
						const int sy = bottomUp ? (m_h - 1 - y) : y;
						const BYTE* src = data + absStride * static_cast<size_t>(sy);
						std::memcpy(rgba.data() +
										static_cast<size_t>(y) * static_cast<size_t>(m_w) * 4u,
									src, static_cast<size_t>(m_w) * 4u);
					}
					w = m_w;
					h = m_h;
					layout = FrameLayout::Bgra;
					ok = true;
				}
				buf->Unlock();
			}
		}
		safeRelease(buf);
		sample->Release();
		if (!ok) {
			continue;
		}
		m_time = static_cast<double>(ts) / 1e7;
		return true;
	}
}

#else // no decode backend

bool VideoDecoder::open(const std::string& path) {
	(void)path;
	m_error = "no video decode backend (enable RIGVIDEO_USE_FFMPEG / install libav*)";
	spdlog::error("[VideoDecoder] {}", m_error);
	return false;
}

void VideoDecoder::close() {
	m_open = false;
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
