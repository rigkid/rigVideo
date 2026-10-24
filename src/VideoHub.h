#pragma once

#include "WebcamCapture.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace rigkit {
namespace video {

/**
 * @brief One physical camera shared by any number of consumers.
 * @details Wraps a single `WebcamCapture` (which owns the device + capture
 * thread) and keeps the newest frame in a sequence-stamped cache so every
 * consumer sees every new frame exactly once, without stealing it from the
 * others. Created and pooled by `VideoHub`; consumers hold `WebcamFeed`s.
 */
class SharedWebcam {
  public:
	bool open(int deviceIndex, int preferW, int preferH);
	void close();
	bool isOpen() const { return m_cap.isOpen(); }
	int width() const { return m_cap.width(); }
	int height() const { return m_cap.height(); }
	int deviceIndex() const { return m_cap.deviceIndex(); }
	const std::string& lastError() const { return m_cap.lastError(); }
	const char* backendName() const { return m_cap.backendName(); }

	/**
	 * @brief Copy the newest frame when it is newer than `lastSeenSeq`.
	 * @details Pumps the capture first, so any consumer's poll advances the
	 * shared cache. Returns false when this consumer already saw the frame.
	 */
	bool latest(uint64_t& lastSeenSeq, std::vector<uint8_t>& pixels, int& w, int& h,
				FrameLayout& layout);

  private:
	WebcamCapture m_cap;
	std::mutex m_mutex;
	std::vector<uint8_t> m_frame;
	int m_w = 0;
	int m_h = 0;
	FrameLayout m_layout = FrameLayout::Rgba;
	uint64_t m_seq = 0;
};

/**
 * @brief Per-consumer handle to a (possibly shared) webcam.
 * @details Same grab contract as `WebcamCapture`: non-blocking, false means
 * "no new frame since your last grab - keep showing the previous one".
 */
class WebcamFeed {
  public:
	explicit WebcamFeed(std::shared_ptr<SharedWebcam> dev) : m_dev(std::move(dev)) {}

	/** @brief Newest frame as RGBA. Unpacks only when the device did not deliver RGBA. */
	bool grab(std::vector<uint8_t>& rgba, int& w, int& h);
	/** @brief Newest frame in the device layout (no channel walk). */
	bool grab(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout);

	bool isOpen() const { return m_dev && m_dev->isOpen(); }
	int width() const { return m_dev ? m_dev->width() : 0; }
	int height() const { return m_dev ? m_dev->height() : 0; }
	int deviceIndex() const { return m_dev ? m_dev->deviceIndex() : 0; }
	const std::string& lastError() const;
	const char* backendName() const { return m_dev ? m_dev->backendName() : ""; }

  private:
	std::shared_ptr<SharedWebcam> m_dev;
	uint64_t m_seenSeq = 0;
};

/**
 * @brief Process-wide video device registry.
 * @details Enumerates cameras, resolves a saved device *name* back to a live
 * index (indices shift when cameras are re-plugged), and pools open devices so
 * two documents asking for the same camera share one OS-level capture. A
 * device closes automatically when its last feed is dropped.
 */
class VideoHub {
  public:
	static VideoHub& instance();

	/**
	 * @brief Capture devices. Cached; pass true to re-enumerate.
	 * @details A refresh is ignored for two seconds after the last one, and for
	 * the whole time a camera is already open. `MFEnumDeviceSources` on that
	 * path blocks the caller for a second or two and stalls the live stream.
	 */
	std::vector<WebcamDeviceInfo> devices(bool refresh = false);

	/**
	 * @brief Live index for a saved device identity.
	 * @details Uses the cached device list (a refresh while a camera is open is
	 * ignored; see `devices`). Exact name match wins. A named camera that is
	 * not plugged in returns -1 — never another device. `fallbackIndex` is
	 * used only when `name` is empty, and only if that index is still live.
	 */
	int resolveDevice(const std::string& name, int fallbackIndex);

	/** @brief Human-readable name for a device index (empty when unknown). */
	std::string deviceName(int deviceIndex);

	/**
	 * @brief Open a camera, or attach to it when it is already open.
	 * @details When the device is already open the preferred size is ignored -
	 * the first consumer picked it. Null on failure (`error` gets the reason).
	 */
	std::shared_ptr<WebcamFeed> openWebcam(int deviceIndex, int preferW, int preferH,
										   std::string* error = nullptr);

	/** @brief Drop pooled state (pack cleanup). Live feeds keep their device. */
	void reset();

  private:
	std::mutex m_mutex;
	std::vector<WebcamDeviceInfo> m_devices;
	bool m_devicesFresh = false;
	std::unordered_map<int, std::weak_ptr<SharedWebcam>> m_open;
};

} // namespace video
} // namespace rigkit
