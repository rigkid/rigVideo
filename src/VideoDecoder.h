#pragma once

#include "FrameLayout.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <thread>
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
	 * @brief Advance playback by `dt` seconds and return a new frame when one is ready.
	 * @details `dt > 0` does not decode on the caller. A pump thread owns the reader.
	 * `rate` scales the media clock (1 = normal, 0 holds). `dt <= 0` decodes the next
	 * frame before returning (step / tests) and ignores rate.
	 * @param layout BGRA or NV12 when the decoder emitted that (upload without a CPU convert).
	 */
	bool update(float dt, bool loop, std::vector<uint8_t>& pixels, int& w, int& h,
				FrameLayout& layout, bool playing = true, float rate = 1.f);

	/**
	 * @brief Point the pump at a media time.
	 * @details The caller owns the playhead and does not wait. A small forward step
	 * decodes ahead on the pump thread. `forceSeek` seeks there too. A local file also
	 * seeks when the playhead jumps; a network stream does not, so a slider drag cannot
	 * start a blocking HTTP read. The last shown frame stays until the pump publishes
	 * another.
	 */
	void follow(double mediaTime, bool loop, bool playing, bool forceSeek = false);

	/** @brief Non-blocking. A frame the clock has reached. */
	bool takeFrame(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout);

	/**
	 * @brief Seek to `seconds` and decode the nearest frame.
	 * @details Keyframe seek, then decode forward. For filmstrip / stills, not the hot path.
	 */
	bool readAt(double seconds, std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout);

	/** @brief Seek without decoding. Prefer `readAt` when you need a frame. */
	bool seekTo(double seconds);

	/**
	 * @brief Stop playback and seek to the first frame.
	 * @details Call once before `readNext` so the pump cannot skip ahead.
	 */
	bool parkAtStart();

	/**
	 * @brief Decode the next frame on the reader thread.
	 * @details Playback stays stopped. Returns false at the end of the file.
	 */
	bool readNext(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout);

	int width() const { return m_w; }
	int height() const { return m_h; }
	double fps() const { return m_frameStep > 0.0 ? 1.0 / m_frameStep : 0.0; }
	double duration() const { return m_duration; }
	double time() const { return m_time; }
	const std::string& lastError() const { return m_error; }

  private:
	bool openBackend(const std::string& path);
	void closeBackend();
	bool decodeNext(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout);
	bool seek(double seconds);
	bool readAtUnlocked(double seconds, std::vector<uint8_t>& pixels, int& w, int& h,
						FrameLayout& layout);
	void pump();
	bool onWorker(const std::function<bool()>& fn);
	bool takePending(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout,
					 bool ignoreClock = false);
	static int ioInterrupt(void* opaque);

	bool m_open = false;
	double m_time = 0.0;
	double m_duration = 0.0;
	double m_frameStep = 1.0 / 30.0;
	std::string m_error;
	std::string m_path;

	// Pump thread. The reader is created and used only there (MTA on Windows).
	std::thread m_thread;
	std::mutex m_mu;
	std::condition_variable m_cv;
	std::atomic<bool> m_run{false};
	std::atomic<bool> m_playing{false};
	std::atomic<bool> m_loop{false};
	std::atomic<bool> m_cancelIo{false}; ///< Abort the pump's current read or seek.
	std::atomic<bool> m_jobPending{false};
	bool m_remote = false;	   ///< http(s). A seek must not decode forward to the playhead.
	double m_target = 0.0;	   ///< Media time the caller wants on screen.
	double m_lastDecoded = -1; ///< Last published sample time. Negative = none yet.
	bool m_wantSeek = false;
	bool m_presentSeek =
		false; ///< The pending frame is a seek result; show it even if it is slightly ahead.
	std::function<bool()> m_job;
	std::promise<bool>* m_jobPromise = nullptr;
	std::vector<uint8_t> m_pending;
	int m_pendingW = 0;
	int m_pendingH = 0;
	FrameLayout m_pendingLayout = FrameLayout::Rgba;
	double m_pendingTime = 0.0;
	bool m_hasPending = false;

	void* m_fmt = nullptr;	 ///< AVFormatContext* (FFmpeg) / IMFSourceReader* (Media Foundation)
	void* m_codec = nullptr; ///< AVCodecContext*
	void* m_frame = nullptr; ///< AVFrame*
	void* m_frameRgba = nullptr;
	void* m_pkt = nullptr;
	void* m_sws = nullptr; ///< SwsContext*
	int m_stream = -1;	   ///< FFmpeg video stream index
	int m_srcFmt = -1;	   ///< FFmpeg source pixel format the sws converter was built for
	int m_stride = 0;	   ///< Media Foundation row stride in bytes (negative = bottom-up)
	int m_w = 0;		   ///< Display (aperture) size reported to callers
	int m_h = 0;
	int m_codedW = 0; ///< Media Foundation coded frame size (may pad the picture)
	int m_codedH = 0;
	int m_apX = 0; ///< Display aperture offset inside the coded frame
	int m_apY = 0;
	bool m_nv12 = false;		///< Media Foundation output is NV12 (else RGB32 / BGRA)
	bool m_haveTime = false;	///< A decoded sample time has been stored in `m_time`
	void* m_mfSource = nullptr; ///< IMFMediaSource* we created (Shutdown on close)
};

bool videoDecodeAvailable();

} // namespace video
} // namespace rigkit
