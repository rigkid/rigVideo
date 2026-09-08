#pragma once

#include "core/pack/IPack.h"
#include "VideoSettings.h"

namespace rigkit {

/**
 * @brief Video IO pack - webcam capture, video file decode, device hub.
 * @details Owns `video::WebcamCapture` (MF/VFW on Windows, V4L2 on Linux),
 * `video::VideoDecoder` (FFmpeg when linked) and `video::VideoHub`, which
 * enumerates devices, resolves saved device names back to live indices, and
 * shares one physical camera between multiple consumers (e.g. both KidVJ
 * decks). Registers the `rigVideo.capture` preference section (preferred
 * camera + default capture size). Leaf pack: no components, no systems.
 */
class rigVideo : public IPack {
  public:
	rigVideo();
	bool init() override;
	void setup() override;
	void cleanup() override;

	const video::VideoSettings& settings() const { return m_settings; }

  private:
	video::VideoSettings m_settings;
};

} // namespace rigkit
