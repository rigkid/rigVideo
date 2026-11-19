// video_smoke: prove the VideoDecoder roundtrip with no external media.
// Windows: encode a small H.264 clip with the Media Foundation sink writer, then
// decode it back and verify size, duration, channel order, frame count, and loop.
// Other hosts: report backend availability only (decode there is FFmpeg-fulfilled).

#include "MediaUrl.h"
#include "VideoDecoder.h"

#include <cstdio>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#endif

namespace {

int fail(const char* msg) {
	std::fprintf(stderr, "video_smoke FAIL: %s\n", msg);
	return 1;
}

#if defined(_WIN32)

constexpr int kW = 128;
constexpr int kH = 72;
constexpr int kFps = 30;
constexpr int kFrames = 30;
constexpr LONGLONG kFrameDur = 10'000'000ll / kFps; // 100ns units

uint8_t blueAt(int x) {
	return static_cast<uint8_t>((x * 255) / (kW - 1));
}
uint8_t greenAt(int y) {
	return static_cast<uint8_t>((y * 255) / (kH - 1));
}

bool writeTestClip(const std::wstring& path) {
	IMFSinkWriter* writer = nullptr;
	if (FAILED(MFCreateSinkWriterFromURL(path.c_str(), nullptr, nullptr, &writer)) || !writer) {
		return false;
	}

	bool ok = false;
	IMFMediaType* out = nullptr;
	IMFMediaType* in = nullptr;
	DWORD stream = 0;
	do {
		if (FAILED(MFCreateMediaType(&out)) ||
			FAILED(out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
			FAILED(out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264)) ||
			FAILED(out->SetUINT32(MF_MT_AVG_BITRATE, 1000000)) ||
			FAILED(out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive)) ||
			FAILED(MFSetAttributeSize(out, MF_MT_FRAME_SIZE, kW, kH)) ||
			FAILED(MFSetAttributeRatio(out, MF_MT_FRAME_RATE, kFps, 1)) ||
			FAILED(MFSetAttributeRatio(out, MF_MT_PIXEL_ASPECT_RATIO, 1, 1)) ||
			FAILED(writer->AddStream(out, &stream))) {
			break;
		}
		if (FAILED(MFCreateMediaType(&in)) ||
			FAILED(in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
			FAILED(in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32)) ||
			FAILED(in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive)) ||
			FAILED(in->SetUINT32(MF_MT_DEFAULT_STRIDE, kW * 4)) ||
			FAILED(MFSetAttributeSize(in, MF_MT_FRAME_SIZE, kW, kH)) ||
			FAILED(MFSetAttributeRatio(in, MF_MT_FRAME_RATE, kFps, 1)) ||
			FAILED(MFSetAttributeRatio(in, MF_MT_PIXEL_ASPECT_RATIO, 1, 1)) ||
			FAILED(writer->SetInputMediaType(stream, in, nullptr)) ||
			FAILED(writer->BeginWriting())) {
			break;
		}

		bool wroteAll = true;
		for (int i = 0; i < kFrames && wroteAll; ++i) {
			wroteAll = false;
			IMFMediaBuffer* buf = nullptr;
			IMFSample* sample = nullptr;
			if (SUCCEEDED(MFCreateMemoryBuffer(kW * kH * 4, &buf)) && buf) {
				BYTE* data = nullptr;
				if (SUCCEEDED(buf->Lock(&data, nullptr, nullptr)) && data) {
					for (int y = 0; y < kH; ++y) {
						BYTE* row = data + static_cast<size_t>(y) * kW * 4;
						for (int x = 0; x < kW; ++x) {
							row[4 * x + 0] = blueAt(x);						// B
							row[4 * x + 1] = greenAt(y);					// G
							row[4 * x + 2] = static_cast<BYTE>(32 + i * 6); // R
							row[4 * x + 3] = 0;								// X
						}
					}
					buf->Unlock();
					buf->SetCurrentLength(kW * kH * 4);
					if (SUCCEEDED(MFCreateSample(&sample)) && sample &&
						SUCCEEDED(sample->AddBuffer(buf)) &&
						SUCCEEDED(sample->SetSampleTime(i * kFrameDur)) &&
						SUCCEEDED(sample->SetSampleDuration(kFrameDur)) &&
						SUCCEEDED(writer->WriteSample(stream, sample))) {
						wroteAll = true;
					}
				}
			}
			if (sample) {
				sample->Release();
			}
			if (buf) {
				buf->Release();
			}
		}
		ok = wroteAll && SUCCEEDED(writer->Finalize());
	} while (false);

	if (in) {
		in->Release();
	}
	if (out) {
		out->Release();
	}
	writer->Release();
	return ok;
}

bool approx(uint8_t got, int want, int tol = 48) {
	return got >= want - tol && got <= want + tol;
}

uint8_t clamp8(int v) {
	if (v < 0) {
		return 0;
	}
	if (v > 255) {
		return 255;
	}
	return static_cast<uint8_t>(v);
}

// Studio-swing BT.601, matching the GPU NV12 upload. Output is BGRA.
bool nv12ToBgra(const std::vector<uint8_t>& nv12, int w, int h, std::vector<uint8_t>& bgra) {
	if (w < 2 || h < 2 || (w & 1) || (h & 1)) {
		return false;
	}
	const size_t yBytes = static_cast<size_t>(w) * static_cast<size_t>(h);
	if (nv12.size() < yBytes + yBytes / 2u) {
		return false;
	}
	bgra.resize(yBytes * 4u);
	const uint8_t* yPlane = nv12.data();
	const uint8_t* uvPlane = nv12.data() + yBytes;
	for (int y = 0; y < h; ++y) {
		for (int x = 0; x < w; ++x) {
			const float c = static_cast<float>(yPlane[y * w + x]) - 16.f;
			const int uv = (y / 2) * w + (x & ~1);
			const float d = static_cast<float>(uvPlane[uv]) - 128.f;
			const float e = static_cast<float>(uvPlane[uv + 1]) - 128.f;
			uint8_t* px = bgra.data() + static_cast<size_t>(y * w + x) * 4u;
			px[0] = clamp8(static_cast<int>(1.164f * c + 2.017f * d));
			px[1] = clamp8(static_cast<int>(1.164f * c - 0.392f * d - 0.813f * e));
			px[2] = clamp8(static_cast<int>(1.164f * c + 1.596f * e));
			px[3] = 0;
		}
	}
	return true;
}

int runRoundtrip() {
	if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION))) {
		return fail("Media Foundation startup");
	}
	wchar_t tmpDir[MAX_PATH] = {};
	GetTempPathW(MAX_PATH, tmpDir);
	const std::wstring pathW = std::wstring(tmpDir) + L"rigvideo_smoke.mp4";
	if (!writeTestClip(pathW)) {
		return fail("sink writer could not encode the test clip");
	}
	const int n = WideCharToMultiByte(CP_UTF8, 0, pathW.c_str(), -1, nullptr, 0, nullptr, nullptr);
	std::string path(static_cast<size_t>(n - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, pathW.c_str(), -1, path.data(), n, nullptr, nullptr);

	int rc = 0;
	{
		rigkit::video::VideoDecoder dec;
		std::vector<uint8_t> rgba;
		int w = 0;
		int h = 0;
		rigkit::video::FrameLayout layout = rigkit::video::FrameLayout::Rgba;
		if (!dec.open(path)) {
			rc = fail(("open: " + dec.lastError()).c_str());
		} else if (dec.duration() < 0.8 || dec.duration() > 1.3) {
			rc = fail("duration out of range");
		} else if (!dec.update(0.f, false, rgba, w, h, layout)) {
			rc = fail("first frame decode");
		} else if (w != kW || h != kH) {
			std::printf("video_smoke: decoded %dx%d, expected %dx%d\n", w, h, kW, kH);
			rc = fail("frame size mismatch");
		} else if (layout != rigkit::video::FrameLayout::Bgra &&
				   layout != rigkit::video::FrameLayout::Nv12) {
			rc = fail("expected BGRA or NV12 output");
		} else {
			std::vector<uint8_t> view;
			const std::vector<uint8_t>* bgra = &rgba;
			if (layout == rigkit::video::FrameLayout::Nv12) {
				if (!nv12ToBgra(rgba, w, h, view)) {
					rc = fail("NV12 convert");
				} else {
					bgra = &view;
				}
			} else if (rgba.size() != static_cast<size_t>(kW) * kH * 4) {
				rc = fail("rgba size mismatch");
			}
			if (rc != 0) {
				// Channel check below is skipped.
			} else if (bgra->size() != static_cast<size_t>(kW) * kH * 4) {
				rc = fail("bgra size mismatch");
			}
		}
		if (rc == 0 && (layout == rigkit::video::FrameLayout::Bgra ||
						layout == rigkit::video::FrameLayout::Nv12)) {
			std::vector<uint8_t> view;
			const uint8_t* px = rgba.data();
			if (layout == rigkit::video::FrameLayout::Nv12) {
				if (!nv12ToBgra(rgba, w, h, view)) {
					rc = fail("NV12 convert");
				} else {
					px = view.data();
				}
			}
			// BGRA memory: blue rises along x, green rises along y. Alpha is padding.
			if (rc == 0 && px) {
				const uint8_t* topRight = px + 4 * (kW - 1);
				const uint8_t* bottomLeft = px + static_cast<size_t>(kH - 1) * kW * 4;
				if (!approx(topRight[0], 255) || !approx(topRight[1], 0)) {
					rc = fail("channel order (blue gradient along x)");
				} else if (!approx(bottomLeft[1], 255) || !approx(bottomLeft[0], 0)) {
					rc = fail("orientation (green gradient along y)");
				}
			}
		}
		if (rc == 0) {
			int frames = 1;
			while (dec.update(0.f, false, rgba, w, h, layout)) {
				++frames;
				if (frames > kFrames * 2) {
					rc = fail("no end of stream");
					break;
				}
			}
			if (rc == 0 && frames < kFrames - 5) {
				std::printf("video_smoke: decoded %d frames, expected %d\n", frames, kFrames);
				rc = fail("too few frames decoded");
			}
			if (rc == 0 && !dec.update(0.f, true, rgba, w, h, layout)) {
				rc = fail("loop wrap after end of stream");
			}
			if (rc == 0) {
				std::printf("video_smoke ok %dx%d %.2fs %d frames + loop wrap\n", w, h,
							dec.duration(), frames);
			}
		}
	}
	DeleteFileW(pathW.c_str());
	return rc;
}

#endif // _WIN32

} // namespace

int main() {
	if (rigkit::video::youtubeIdFromUrl("https://youtu.be/abcdefghijk") != "abcdefghijk") {
		return fail("youtube id");
	}
	if (rigkit::video::youtubeIdFromUrl("https://www.youtube.com/watch?v=abcdefghijk") !=
		"abcdefghijk") {
		return fail("youtube watch id");
	}
	if (!rigkit::video::isDirectMediaUrl("https://example.com/clip.mp4?dl=1")) {
		return fail("direct media url");
	}
	if (rigkit::video::isDirectMediaUrl("https://www.youtube.com/watch?v=abcdefghijk")) {
		return fail("watch page is not a file");
	}
#if defined(RIGVIDEO_HAS_PAGE_TOOLS)
	if (!rigkit::video::ytDlpAvailable()) {
		return fail("yt-dlp is not beside the executable");
	}
#endif
	if (!rigkit::video::videoDecodeAvailable()) {
		std::printf("video_smoke skip: no decode backend on this host\n");
		return 0;
	}
#if defined(_WIN32)
	return runRoundtrip();
#else
	std::printf("video_smoke ok: decode backend linked (roundtrip runs on Windows)\n");
	return 0;
#endif
}
