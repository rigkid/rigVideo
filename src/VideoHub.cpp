#include "VideoHub.h"

#include "VideoSettings.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace rigkit {
namespace video {

// ---------------------------------------------------------------------------
// SharedWebcam
// ---------------------------------------------------------------------------

bool SharedWebcam::open(int deviceIndex, int preferW, int preferH) {
	return m_cap.open(deviceIndex, preferW, preferH);
}

void SharedWebcam::close() {
	m_cap.close();
	std::lock_guard<std::mutex> lock(m_mutex);
	m_frame.clear();
	m_w = 0;
	m_h = 0;
	m_seq = 0;
}

bool SharedWebcam::latest(uint64_t& lastSeenSeq, std::vector<uint8_t>& pixels, int& w, int& h,
						  FrameLayout& layout) {
	std::lock_guard<std::mutex> lock(m_mutex);
	// Whichever consumer polls first pulls the device's newest frame into the
	// shared cache; everyone then copies from the cache at their own pace.
	// Hand the previous cache buffer back to the capture thread so the next
	// frame reuses it instead of allocating another full picture.
	std::vector<uint8_t> fresh;
	fresh.swap(m_frame);
	int fw = 0;
	int fh = 0;
	FrameLayout freshLayout = FrameLayout::Rgba;
	if (m_cap.grab(fresh, fw, fh, freshLayout) && fw > 0 && fh > 0) {
		m_frame.swap(fresh);
		m_w = fw;
		m_h = fh;
		m_layout = freshLayout;
		++m_seq;
	} else {
		m_frame.swap(fresh);
	}
	if (m_seq == lastSeenSeq || m_frame.empty()) {
		return false;
	}
	lastSeenSeq = m_seq;
	pixels = m_frame;
	w = m_w;
	h = m_h;
	layout = m_layout;
	return true;
}

// ---------------------------------------------------------------------------
// WebcamFeed
// ---------------------------------------------------------------------------

bool WebcamFeed::grab(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout) {
	if (!m_dev) {
		return false;
	}
	return m_dev->latest(m_seenSeq, pixels, w, h, layout);
}

bool WebcamFeed::grab(std::vector<uint8_t>& rgba, int& w, int& h) {
	FrameLayout layout = FrameLayout::Rgba;
	if (!grab(rgba, w, h, layout)) {
		return false;
	}
	if (layout == FrameLayout::Rgba) {
		return true;
	}
	std::vector<uint8_t> packed;
	packed.swap(rgba);
	return unpackLiveFrame(layout, packed.data(), packed.size(), w, h, rgba);
}

const std::string& WebcamFeed::lastError() const {
	static const std::string kEmpty;
	return m_dev ? m_dev->lastError() : kEmpty;
}

// ---------------------------------------------------------------------------
// VideoHub
// ---------------------------------------------------------------------------

VideoHub& VideoHub::instance() {
	static VideoHub hub;
	return hub;
}

std::vector<WebcamDeviceInfo> VideoHub::devices(bool refresh) {
	std::lock_guard<std::mutex> lock(m_mutex);
	using clock = std::chrono::steady_clock;
	static clock::time_point next{};
	const auto now = clock::now();
	bool streaming = false;
	for (const auto& entry : m_open) {
		const std::shared_ptr<SharedWebcam> dev = entry.second.lock();
		if (dev && dev->isOpen()) {
			streaming = true;
			break;
		}
	}
	// MFEnumDeviceSources leaks activations and gets slower each call. While a
	// camera is streaming it also blocks this thread for a second or two and
	// the picture drops to a crawl. Panels ask every frame; serve them the cache.
	if (m_devicesFresh && (now < next || streaming)) {
		refresh = false;
	}
	if (refresh || !m_devicesFresh) {
		m_devices = WebcamCapture::listDevices();
		m_devicesFresh = true;
		next = now + std::chrono::seconds(2);
	}
	return m_devices;
}

int VideoHub::resolveDevice(const std::string& name, int fallbackIndex) {
	std::string wanted = name;
	if (wanted.empty()) {
		// Sources that never named a camera get the one from Preferences > Video.
		if (const auto* prefs = liveVideoSettings()) {
			wanted = prefs->preferredCamera;
		}
	}
	// Unplug / replug must see the live list, not the one from launch.
	const auto devs = devices(true);
	if (!wanted.empty()) {
		for (const auto& d : devs) {
			if (d.name == wanted) {
				return d.index;
			}
		}
		// Named camera is gone. Opening "whatever is at this index" would steal
		// another deck's device (or a RealSense depth node).
		return -1;
	}
	for (const auto& d : devs) {
		if (d.index == fallbackIndex) {
			return fallbackIndex;
		}
	}
	return -1;
}

std::string VideoHub::deviceName(int deviceIndex) {
	for (const auto& d : devices()) {
		if (d.index == deviceIndex) {
			return d.name;
		}
	}
	return {};
}

std::shared_ptr<WebcamFeed> VideoHub::openWebcam(int deviceIndex, int preferW, int preferH,
												 std::string* error) {
	if (preferW <= 0 || preferH <= 0) {
		// Source never picked a mode - capture size comes from Preferences > Video.
		const auto* prefs = liveVideoSettings();
		preferW = (prefs && prefs->captureWidth > 0) ? prefs->captureWidth : 640;
		preferH = (prefs && prefs->captureHeight > 0) ? prefs->captureHeight : 480;
	}
	if (deviceIndex < 0) {
		if (error) {
			*error = "camera not connected";
		}
		return nullptr;
	}
	std::shared_ptr<SharedWebcam> dev;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		auto it = m_open.find(deviceIndex);
		if (it != m_open.end()) {
			dev = it->second.lock();
		}
		if (dev && !dev->isOpen()) {
			dev.reset();
		}
		if (!dev) {
			dev = std::make_shared<SharedWebcam>();
			if (!dev->open(deviceIndex, preferW, preferH)) {
				if (error) {
					*error = dev->lastError();
				}
				return nullptr;
			}
			m_open[deviceIndex] = dev;
		}
	}
	return std::make_shared<WebcamFeed>(std::move(dev));
}

void VideoHub::reset() {
	std::lock_guard<std::mutex> lock(m_mutex);
	m_open.clear();
	m_devices.clear();
	m_devicesFresh = false;
}

} // namespace video
} // namespace rigkit
