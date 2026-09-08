#include "VideoHub.h"

#include "VideoSettings.h"

#include <algorithm>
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
						  bool& isBgra) {
	std::lock_guard<std::mutex> lock(m_mutex);
	// Whichever consumer polls first pulls the device's newest frame into the
	// shared cache; everyone then copies from the cache at their own pace.
	std::vector<uint8_t> fresh;
	int fw = 0;
	int fh = 0;
	bool fBgra = false;
	if (m_cap.grab(fresh, fw, fh, fBgra) && fw > 0 && fh > 0) {
		m_frame = std::move(fresh);
		m_w = fw;
		m_h = fh;
		m_bgra = fBgra;
		++m_seq;
	}
	if (m_seq == lastSeenSeq || m_frame.empty()) {
		return false;
	}
	lastSeenSeq = m_seq;
	pixels = m_frame;
	w = m_w;
	h = m_h;
	isBgra = m_bgra;
	return true;
}

// ---------------------------------------------------------------------------
// WebcamFeed
// ---------------------------------------------------------------------------

bool WebcamFeed::grab(std::vector<uint8_t>& pixels, int& w, int& h, bool& isBgra) {
	if (!m_dev) {
		return false;
	}
	return m_dev->latest(m_seenSeq, pixels, w, h, isBgra);
}

bool WebcamFeed::grab(std::vector<uint8_t>& rgba, int& w, int& h) {
	bool isBgra = false;
	if (!grab(rgba, w, h, isBgra)) {
		return false;
	}
	if (isBgra) {
		for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
			std::swap(rgba[i], rgba[i + 2]);
		}
	}
	return true;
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
	if (refresh || !m_devicesFresh) {
		m_devices = WebcamCapture::listDevices();
		m_devicesFresh = true;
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
	if (wanted.empty()) {
		return fallbackIndex;
	}
	const auto devs = devices();
	for (const auto& d : devs) {
		if (d.name == wanted) {
			return d.index;
		}
	}
	if (!devs.empty()) {
		return std::clamp(fallbackIndex, 0, static_cast<int>(devs.size()) - 1);
	}
	return fallbackIndex;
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
