#pragma once

#include "FrameLayout.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rigkit {
namespace video {

struct VideoInfo {
	int width = 0;
	int height = 0;
	double fps = 0.0;
	double durationSec = 0.0;
	bool hasVideo = false;
};

bool isVideoPath(const std::string& path);
bool ffmpegAvailable();

/**
 * @brief Open a file and read size / duration / fps (decode backend).
 * @return False when no backend, or the file has no video stream.
 */
bool probeVideo(const std::string& path, VideoInfo& out, std::string& error);

/**
 * @brief Extract the audio stream as PCM WAV via `ffmpeg` on PATH.
 * @details False when ffmpeg is missing or the file has no audio.
 */
bool extractAudioWav(const std::string& videoPath, const std::string& wavPath, std::string& error);

/**
 * @brief Frame-accurate trim/re-encode to MP4 via `ffmpeg` (`libx264` + AAC).
 * @param hasAudio When false, the output is video-only (`-an`).
 */
bool exportTrim(const std::string& videoPath, double inSec, double outSec, bool hasAudio,
				const std::string& dest, std::string& error);

struct ConcatClip {
	std::string path;
	double inSec = 0.0;
	double outSec = 0.0;
};

/**
 * @brief Concat trimmed clips to one MP4 (video only, `libx264`).
 * @details Letterboxes each segment into `canvasW` x `canvasH` (0 = first clip).
 */
bool exportConcat(const std::vector<ConcatClip>& clips, int canvasW, int canvasH,
				  const std::string& dest, std::string& error);

/**
 * @brief Replace / add audio on a video file from a PCM WAV (`-c:v copy`, AAC).
 */
bool muxAudioWav(const std::string& videoPath, const std::string& wavPath, const std::string& dest,
				 std::string& error);

/**
 * @brief Encode `frameCount` RGBA frames from `pull` via ffmpeg `rawvideo` pipe.
 */
bool exportFrames(int width, int height, double fps, int frameCount,
				  const std::function<bool(int index, std::vector<std::uint8_t>& rgba)>& pull,
				  const std::string& dest, std::string& error);

/**
 * @brief Tile `count` frames across one BGRA strip (decode backend, not ffmpeg).
 */
bool makeFilmstrip(const std::string& path, int count, int thumbW, int thumbH,
				   std::vector<std::uint8_t>& bgra, int& w, int& h, VideoInfo& info,
				   std::string& error);

/**
 * @brief One frame at `timeSec`, letterboxed into `maxW` x `maxH` BGRA.
 */
bool grabStill(const std::string& path, double timeSec, int maxW, int maxH,
			   std::vector<std::uint8_t>& bgra, int& w, int& h, std::string& error);

/** @brief Write a short `testsrc` + sine MP4 via ffmpeg (smoke / fixtures). */
bool writeTestClip(const std::string& dest, double durationSec, std::string& error);

} // namespace video
} // namespace rigkit
