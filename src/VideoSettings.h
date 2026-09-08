#pragma once

#include <string>
#include <vector>

#include "ecs/PropertyReflection.h"

namespace rigkit {
namespace video {

/**
 * @brief User preferences for video IO (Preferences > Video).
 * @details Registered by `rigVideo` as section `rigVideo.capture` and persisted
 * with the other app settings. `VideoHub` consults these wherever a document
 * has not made its own choice: `preferredCamera` picks the device for sources
 * with no saved device name, and `captureWidth`/`captureHeight` set the mode
 * requested for sources that never picked a resolution (0 = 640x480 fallback).
 */
struct VideoSettings {
	/// Camera for sources with no saved device name (exact name match; empty = first).
	std::string preferredCamera;
	/// Capture size requested when a source has not picked a mode (0 = 640x480).
	int captureWidth = 640;
	int captureHeight = 480;

	std::vector<sProp> GetProperties() {
		return {{0, "Preferred Camera", EPT_STRING, &preferredCamera},
				{1, "Capture Width", EPT_INT, &captureWidth},
				{2, "Capture Height", EPT_INT, &captureHeight}};
	}
};

/** @brief Preferences of the registered `rigVideo` pack (null before setup). */
const VideoSettings* liveVideoSettings();

} // namespace video
} // namespace rigkit
