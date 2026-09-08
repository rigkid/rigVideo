#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rigkit {
namespace video {

struct WebcamDeviceInfo {
	int index = 0;
	std::string name;
};

/** @brief A resolution the device can produce natively. */
struct WebcamMode {
	int width = 0;
	int height = 0;
	float fps = 0.f;

	bool operator==(const WebcamMode& o) const {
		return width == o.width && height == o.height;
	}
};

/**
 * @brief Live webcam frames to RGBA.
 * @details Windows: Media Foundation first (MJPEG HW decode when available), VFW fallback.
 *          Linux/Pi: V4L2. No fake open - open() fails if unavailable.
 */
class WebcamCapture {
  public:
	WebcamCapture() = default;
	~WebcamCapture();

	WebcamCapture(const WebcamCapture&) = delete;
	WebcamCapture& operator=(const WebcamCapture&) = delete;

	/** @brief Enumerate capture devices with human-readable names. */
	static std::vector<WebcamDeviceInfo> listDevices();

	/** @brief Resolutions a device supports, largest first, deduplicated. */
	static std::vector<WebcamMode> listModes(int deviceIndex);

	/**
	 * @brief Open device.
	 * @param deviceIndex 0-based device index from listDevices().
	 */
	bool open(int deviceIndex, int preferW, int preferH);
	void close();
	bool isOpen() const { return m_open; }

	/**
	 * @brief Take the newest captured frame as RGBA (size w*h*4).
	 * @return false when no frame has arrived since the last call.
	 */
	bool grab(std::vector<uint8_t>& rgba, int& w, int& h);

	/**
	 * @brief Take the newest captured frame; may be tightly packed top-down BGRA (MF).
	 * @details Never blocks on the device - the capture thread owns the device wait, so a
	 * miss means "no new frame yet" and the caller should keep showing the previous one.
	 * @param isBgra Set true when `pixels` is BGRA8 (desktop GL can upload directly).
	 */
	bool grab(std::vector<uint8_t>& pixels, int& w, int& h, bool& isBgra);

	/** @brief Block until the first frame lands, so open() can report real dimensions. */
	bool waitForFirstFrame(int timeoutMs);

	int width() const { return m_w; }
	int height() const { return m_h; }
	int deviceIndex() const { return m_device; }
	const std::string& lastError() const { return m_error; }
	/** @brief "mf", "vfw", or "v4l2" when open. */
	const char* backendName() const { return m_backendName; }

  private:
	/** @brief Platform device open/teardown; called with the capture thread stopped. */
	bool openBackend(int deviceIndex, int preferW, int preferH);
	void closeBackend();
	/** @brief One device read. Blocks until the camera produces a frame. */
	bool grabBlocking(std::vector<uint8_t>& pixels, int& w, int& h, bool& isBgra);

	void startCapture();
	void stopCapture();
	void captureLoop();

	bool m_open = false;
	int m_w = 0;
	int m_h = 0;
	int m_device = 0;
	std::string m_error;
	const char* m_backendName = "";

	// Newest frame handed from the capture thread to the render thread. Only the most
	// recent one is kept: a slow consumer should skip frames, never queue them.
	std::thread m_thread;
	std::atomic<bool> m_running{false};
	std::mutex m_frameMutex;
	std::condition_variable m_frameCv;
	std::vector<uint8_t> m_latest;
	int m_latestW = 0;
	int m_latestH = 0;
	bool m_latestBgra = false;
	bool m_freshFrame = false;
	bool m_everFrame = false;

#ifdef _WIN32
	bool openMf(int deviceIndex, int preferW, int preferH);
	bool openVfw(int deviceIndex, int preferW, int preferH);
	void closeMf();
	void closeVfw();
	bool grabMf(std::vector<uint8_t>& pixels, int& w, int& h, bool& isBgra);
	/** @brief Re-latch frame size and stride from the reader's current media type. */
	bool refreshMfFormat();
	bool grabVfw(std::vector<uint8_t>& pixels, int& w, int& h, bool& isBgra);

	void* m_mfReader = nullptr; ///< IMFSourceReader*
	void* m_hwnd = nullptr;
	void* m_capData = nullptr;
	bool m_useMf = false;
	int m_mfStride = 0; ///< Cached MF_MT_DEFAULT_STRIDE (bytes; may be negative)
	bool m_mfBottomUp = false;
#else
	int m_fd = -1;
	void* m_buffers = nullptr;
	unsigned m_bufferCount = 0;
	uint32_t m_pixFmt = 0;
#endif
};

} // namespace video
} // namespace rigkit
