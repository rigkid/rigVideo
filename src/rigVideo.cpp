#include "rigVideo.h"

#include "VideoDecoder.h"
#include "VideoHub.h"

#include <algorithm>
#include <spdlog/spdlog.h>
#include "core/RigKitEngine.h"
#include "core/pack/PackRegistry.h"
#include "core/util/MSettings.h"

namespace rigkit {

namespace {
rigVideo* g_live = nullptr;
}

namespace video {
const VideoSettings* liveVideoSettings() {
	return g_live ? &g_live->settings() : nullptr;
}
} // namespace video

rigVideo::rigVideo() : IPack("rigVideo") {}

bool rigVideo::init() {
	return true;
}

void rigVideo::enumerateCameras(bool force) {
	const auto now = std::chrono::steady_clock::now();
	if (!force && m_lastCameraEnum.time_since_epoch().count() != 0 &&
		now - m_lastCameraEnum < std::chrono::seconds(2)) {
		return;
	}
	m_lastCameraEnum = now;

	m_cameraNames.clear();
	m_cameraNames.emplace_back("First camera");
	for (const auto& d : video::VideoHub::instance().devices(true)) {
		m_cameraNames.push_back(d.name.empty() ? "Camera " + std::to_string(d.index) : d.name);
	}
	m_cameraLabels.clear();
	m_cameraLabels.reserve(m_cameraNames.size());
	for (const auto& name : m_cameraNames) {
		m_cameraLabels.push_back(name.c_str());
	}
	m_settings.cameraNames = m_cameraLabels.data();
	m_settings.cameraCount = static_cast<int>(m_cameraLabels.size());
}

void rigVideo::applyPrefs() {
	// Combo writes the sentinel label; VideoHub treats empty as "first device".
	if (!m_cameraNames.empty() && m_settings.preferredCamera == m_cameraNames.front()) {
		m_settings.preferredCamera.clear();
	}
}

void rigVideo::setup() {
	g_live = this;
	m_settings.refreshDevices = [this] { enumerateCameras(false); };
	enumerateCameras(true);
	if (auto* engine = getEngine()) {
		if (auto* settings = engine->getSettingsManager()) {
			settings->registerPreferences("rigVideo.capture", "Video", &m_settings,
										  [this] { applyPrefs(); });
		}
	}
	applyPrefs();
	spdlog::info("[rigVideo] setup (webcam capture{}; {} camera{}; device hub ready)",
				 video::videoDecodeAvailable() ? " + video decode" : "",
				 std::max(0, m_settings.cameraCount - 1), m_settings.cameraCount == 2 ? "" : "s");
}

void rigVideo::cleanup() {
	m_settings.refreshDevices = nullptr;
	if (auto* engine = getEngine()) {
		if (auto* settings = engine->getSettingsManager()) {
			settings->unregisterPreferences("rigVideo.capture");
		}
	}
	if (g_live == this) {
		g_live = nullptr;
	}
	video::VideoHub::instance().reset();
}

} // namespace rigkit

namespace {
struct rigVideoRegistrar {
	rigVideoRegistrar() {
		rigkit::PackRegistry::instance().addFactory("rigVideo", []() {
			return std::shared_ptr<rigkit::IPack>(std::make_shared<rigkit::rigVideo>());
		});
	}
};
static rigVideoRegistrar g_rigVideoRegistrar;
} // namespace
