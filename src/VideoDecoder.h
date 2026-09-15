#pragma once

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

	/** @brief Advance by dt seconds and decode the current frame into RGBA. */
	bool update(float dt, bool loop, std::vector<uint8_t>& rgba, int& w, int& h);

	double duration() const { return m_duration; }
	double time() const { return m_time; }
	const std::string& lastError() const { return m_error; }

  private:
	bool decodeNext(std::vector<uint8_t>& rgba, int& w, int& h);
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
