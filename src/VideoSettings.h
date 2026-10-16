#pragma once

#include <functional>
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
	/// Depth16 millimetre clamps. Near is dark, far is light, 0 stays a hole.
	int depthNearMm = 300;
	int depthFarMm = 6000;

	/// Combo labels for preferredCamera - storage owned by rigVideo.
	/// First entry is the unset sentinel ("First camera"); empty string in
	/// `preferredCamera` selects it. Windows = Media Foundation cameras
	/// (USB included); Linux/Pi = V4L2 capture nodes (`/dev/video*`).
	const char* const* cameraNames = nullptr;
	int cameraCount = 0;
	/// Re-scan devices when the Video prefs page draws (USB hotplug on Pi).
	std::function<void()> refreshDevices;

	std::vector<sProp> GetProperties() {
		if (refreshDevices) {
			refreshDevices();
		}
		return {{0, "Preferred Camera", EPT_STRING, &preferredCamera, cameraNames, cameraCount},
				{1, "Capture Width", EPT_INT, &captureWidth},
				{2, "Capture Height", EPT_INT, &captureHeight},
				{3, "Depth Near (mm)", EPT_INT, &depthNearMm},
				{4, "Depth Far (mm)", EPT_INT, &depthFarMm}};
	}
};

/** @brief Preferences of the registered `rigVideo` pack (null before setup). */
const VideoSettings* liveVideoSettings();

/** @brief Near/far millimetres used when a Depth16 frame becomes a gray picture. */
inline void depthRangeMm(float& nearMm, float& farMm) {
	nearMm = 300.f;
	farMm = 6000.f;
	if (const VideoSettings* s = liveVideoSettings()) {
		nearMm = static_cast<float>(s->depthNearMm > 1 ? s->depthNearMm : 1);
		const float lo = nearMm + 1.f;
		farMm = static_cast<float>(s->depthFarMm);
		if (farMm < lo) {
			farMm = lo;
		}
	}
}

} // namespace video
} // namespace rigkit
