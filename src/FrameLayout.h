#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rigkit {
namespace video {

/**
 * @brief Byte layout of a live frame, as the device handed it over.
 * @details Capture copies bytes and records this. Desktop GL uploads BGRA/BGR
 * directly and expands YUV in a shader. A CPU unpack exists for the one case
 * where GL cannot take the layout.
 */
enum class FrameLayout : uint8_t {
	Rgba = 0,
	Bgra,	 ///< B,G,R,X — MF RGB32. The fourth byte is padding, not alpha.
	Bgr24,	 ///< Tight B,G,R (DIB / VFW BI_RGB 24).
	Rgb24,	 ///< Tight R,G,B (V4L2 RGB24).
	Yuy2,	 ///< Packed Y0,U,Y1,V.
	Nv12,	 ///< Y plane then interleaved UV.
	Depth16, ///< Little-endian millimetres (RealSense D16 / Z16 / Y16). 0 = invalid.
	Gray8,	 ///< IR / luma-only.
};

/**
 * @brief Expand a live frame to tightly packed RGBA.
 * @details The only CPU colorspace/channel walk. Call it when GL upload cannot
 * take `layout`, not on the capture thread.
 */
bool unpackLiveFrame(FrameLayout layout, const uint8_t* src, size_t srcBytes, int w, int h,
					 std::vector<uint8_t>& rgba);

} // namespace video
} // namespace rigkit
