#pragma once

#include "FrameLayout.h"

#include <cstdint>
#include <string>
#include <vector>

namespace rigkit {
namespace video {

/**
 * @brief Decode video file frames to RGBA (FFmpeg when linked, else Media Foundation on Windows).
 * @details open() fails clearly when no decode backend exists or the file cannot be opened.
 */
class VideoDecoder {
  public:
	VideoDecoder() = default;
	~VideoDecoder();

	VideoDecoder(const VideoDecoder&) = delete;
	VideoDecoder& operator=(const VideoDecoder&) = delete;

	bool open(const std::string& path);
	void close();
	bool isOpen() const { return m_open; }

	/**
	 * @brief Advance by dt seconds and decode the current frame.
	 * @param layout BGRA when the decoder emitted MF/swscale BGRA (upload with GL_BGRA).
	 */
	bool update(float dt, bool loop, std::vector<uint8_t>& pixels, int& w, int& h,
				FrameLayout& layout);

	/**
	 * @brief Seek to `seconds` and decode the nearest frame.
	 * @details Keyframe seek, then decode forward. For filmstrip / stills, not the hot path.
	 */
	bool readAt(double seconds, std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout);

	/** @brief Seek without decoding. Prefer `readAt` when you need a frame. */
	bool seekTo(double seconds);

	int width() const { return m_w; }
	int height() const { return m_h; }
	double fps() const { return m_frameStep > 0.0 ? 1.0 / m_frameStep : 0.0; }
	double duration() const { return m_duration; }
	double time() const { return m_time; }
	const std::string& lastError() const { return m_error; }

  private:
	bool decodeNext(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout);
	bool seek(double seconds);

	bool m_open = false;
	double m_time = 0.0;
	double m_duration = 0.0;
	double m_frameStep = 1.0 / 30.0;
	std::string m_error;
	std::string m_path;

	void* m_fmt = nullptr;	 ///< AVFormatContext* (FFmpeg) / IMFSourceReader* (Media Foundation)
	void* m_codec = nullptr; ///< AVCodecContext*
	void* m_frame = nullptr; ///< AVFrame*
	void* m_frameRgba = nullptr;
	void* m_pkt = nullptr;
	void* m_sws = nullptr; ///< SwsContext*
	int m_stream = -1;	   ///< FFmpeg video stream index
	int m_srcFmt = -1;	   ///< FFmpeg source pixel format the sws converter was built for
	int m_stride = 0;	   ///< Media Foundation row stride in bytes (negative = bottom-up)
	int m_w = 0;
	int m_h = 0;
};

bool videoDecodeAvailable();

} // namespace video
} // namespace rigkit
