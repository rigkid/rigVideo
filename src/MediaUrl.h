#pragma once

/**
 * @file
 * @brief Turn a page URL into a media URL or a file on disk.
 * @details YouTube and other pages are resolved with the `yt-dlp` and `qjs`
 * this pack copies beside the executable. A direct `http(s)` video file is not
 * a page: Windows saves it without `yt-dlp`; other hosts use that same
 * `yt-dlp`. Does not search `PATH`, open a decoder, write a plate, or choose
 * a deck.
 */

#include <string>

namespace rigkit {
namespace video {

/** @brief YouTube watch / shorts / live id, or empty when `url` is not YouTube. */
std::string youtubeIdFromUrl(const std::string& url);

/**
 * @brief True for an `http(s)` URL whose path ends in a video extension.
 * @details Query and fragment are ignored. A YouTube watch page is not direct.
 */
bool isDirectMediaUrl(const std::string& url);

/** @brief File stem for a page URL: the YouTube id, otherwise host and path. */
std::string mediaStemFromUrl(const std::string& url);

/** @brief True when the shipped `yt-dlp` is beside the executable. */
bool ytDlpAvailable();

/**
 * @brief Resolve a page URL to one direct media URL (`yt-dlp -g`).
 * @details Does not download. False when the shipped `yt-dlp` is missing or
 * prints no URL.
 * @param mediaUrl Set on success. Cleared on failure.
 * @param error Missing-tool line, or the last `yt-dlp` error line.
 */
bool resolveMediaUrl(const std::string& pageUrl, std::string& mediaUrl, std::string& error);

/**
 * @brief Save a page or a direct media URL to `dest`.
 * @details Creates the parent directory. A direct video URL on Windows uses
 * the system download. Every other URL uses the shipped `yt-dlp`. Asks for one
 * mp4, so it does not merge a separate audio stream. False leaves `error` set
 * and does not treat an empty file as success.
 */
bool downloadMediaUrl(const std::string& pageUrl, const std::string& dest, std::string& error);

} // namespace video
} // namespace rigkit
