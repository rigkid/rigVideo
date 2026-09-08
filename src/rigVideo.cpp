#include "rigVideo.h"

#include "VideoDecoder.h"
#include "VideoHub.h"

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

void rigVideo::setup() {
	g_live = this;
	if (auto* engine = getEngine()) {
		if (auto* settings = engine->getSettingsManager()) {
			settings->registerPreferences("rigVideo.capture", "Video", &m_settings);
		}
	}
	spdlog::info("[rigVideo] setup (webcam capture{}; device hub ready)",
				 video::videoDecodeAvailable() ? " + FFmpeg video decode" : "");
}

void rigVideo::cleanup() {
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
