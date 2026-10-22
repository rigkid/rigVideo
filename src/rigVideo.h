#pragma once

#include "core/pack/IPack.h"
#include "VideoSettings.h"

#include <chrono>

namespace rigkit {

/**
 * @brief Video IO pack - webcam capture, video file decode, device hub.
 * @details Owns `video::WebcamCapture` (MF/VFW on Windows, V4L2 on Linux),
 * `video::VideoDecoder` (FFmpeg when linked) and `video::VideoHub`, which
 * enumerates devices, resolves saved device names back to live indices, and
 * shares one physical camera between multiple consumers (e.g. both RigVJ
 * decks). `video::resolveMediaUrl` / `downloadMediaUrl` turn a page URL into
 * a file with the `yt-dlp` and `qjs` deployed beside the executable. Registers
 * the `rigVideo.capture` preference
 * section (preferred camera + default capture size). Leaf pack: no components,
 * no systems.
 */
class rigVideo : public IPack {
  public:
	rigVideo();
	bool init() override;
	void setup() override;
	void cleanup() override;

	const video::VideoSettings& settings() const { return m_settings; }

  private:
	void enumerateCameras(bool force = false);
	void applyPrefs();

	video::VideoSettings m_settings;
	std::vector<std::string> m_cameraNames;	 ///< "First camera" + live device names.
	std::vector<const char*> m_cameraLabels; ///< Stable pointers for the prefs combo.
	std::chrono::steady_clock::time_point m_lastCameraEnum{};
};

} // namespace rigkit
