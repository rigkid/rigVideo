#include "WebcamCapture.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <spdlog/spdlog.h>
// MJPEG frame decode. STB_IMAGE_STATIC keeps the implementation internal to
// this TU so it cannot collide with other packs' stb copies at link time.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <vfw.h>
#include <windows.h>
#pragma comment(lib, "mf")
#pragma comment(lib, "mfplat")
#pragma comment(lib, "mfreadwrite")
#pragma comment(lib, "mfuuid")
#pragma comment(lib, "vfw32")
#else
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace rigkit {
namespace video {
namespace {

void yuyvToRgba(const uint8_t* yuyv, int w, int h, int stride, std::vector<uint8_t>& rgba) {
	rgba.resize(static_cast<size_t>(w * h * 4));
	const int rowBytes = stride > 0 ? stride : w * 2;
	for (int y = 0; y < h; ++y) {
		const uint8_t* row = yuyv + static_cast<size_t>(y) * static_cast<size_t>(rowBytes);
		for (int x = 0; x < w; x += 2) {
			const int y0 = row[x * 2];
			const int u = row[x * 2 + 1];
			const int y1 = row[x * 2 + 2];
			const int v = row[x * 2 + 3];
			auto conv = [&](int yy, int ox) {
				const float c = yy - 16.f;
				const float d = u - 128.f;
				const float e = v - 128.f;
				float r = 1.164f * c + 1.596f * e;
				float g = 1.164f * c - 0.392f * d - 0.813f * e;
				float b = 1.164f * c + 2.017f * d;
				const size_t idx = static_cast<size_t>((y * w + ox) * 4);
				rgba[idx] = static_cast<uint8_t>(std::clamp(r, 0.f, 255.f));
				rgba[idx + 1] = static_cast<uint8_t>(std::clamp(g, 0.f, 255.f));
				rgba[idx + 2] = static_cast<uint8_t>(std::clamp(b, 0.f, 255.f));
				rgba[idx + 3] = 255;
			};
			conv(y0, x);
			if (x + 1 < w) {
				conv(y1, x + 1);
			}
		}
	}
}

void bgr24ToRgba(const uint8_t* src, int w, int h, int stride, bool bottomUp,
				 std::vector<uint8_t>& rgba) {
	rgba.resize(static_cast<size_t>(w * h * 4));
	const int rowBytes = stride > 0 ? stride : ((w * 3 + 3) / 4) * 4;
	for (int y = 0; y < h; ++y) {
		const int sy = bottomUp ? (h - 1 - y) : y;
		const uint8_t* row = src + static_cast<size_t>(sy) * static_cast<size_t>(rowBytes);
		for (int x = 0; x < w; ++x) {
			uint8_t* d = rgba.data() + static_cast<size_t>((y * w + x) * 4);
			d[0] = row[x * 3 + 2];
			d[1] = row[x * 3 + 1];
			d[2] = row[x * 3 + 0];
			d[3] = 255;
		}
	}
}

void bgra32ToRgba(const uint8_t* src, int w, int h, int stride, bool bottomUp,
				  std::vector<uint8_t>& rgba) {
	rgba.resize(static_cast<size_t>(w * h * 4));
	const int rowBytes = stride > 0 ? std::abs(stride) : w * 4;
	for (int y = 0; y < h; ++y) {
		const int sy = bottomUp ? (h - 1 - y) : y;
		const uint8_t* row = src + static_cast<size_t>(sy) * static_cast<size_t>(rowBytes);
		for (int x = 0; x < w; ++x) {
			uint8_t* d = rgba.data() + static_cast<size_t>((y * w + x) * 4);
			d[0] = row[x * 4 + 2];
			d[1] = row[x * 4 + 1];
			d[2] = row[x * 4 + 0];
			d[3] = row[x * 4 + 3] ? row[x * 4 + 3] : 255;
		}
	}
}

#ifdef _WIN32

struct WinCapState {
	std::vector<uint8_t> rgba;
	int w = 0;
	int h = 0;
	int bitCount = 24;
	DWORD compression = BI_RGB;
	int stride = 0;
	bool bottomUp = true;
	CRITICAL_SECTION cs{};
	bool ready = false;
	std::string convertError;
};

constexpr DWORD kFccYuy2 = mmioFOURCC('Y', 'U', 'Y', '2');
constexpr DWORD kFccYuyv = mmioFOURCC('Y', 'U', 'Y', 'V');
constexpr DWORD kFccMjpg = mmioFOURCC('M', 'J', 'P', 'G');

const char* fourccLabel(DWORD fcc) {
	static char buf[8];
	if (fcc == BI_RGB) {
		return "BI_RGB";
	}
	buf[0] = static_cast<char>(fcc & 0xff);
	buf[1] = static_cast<char>((fcc >> 8) & 0xff);
	buf[2] = static_cast<char>((fcc >> 16) & 0xff);
	buf[3] = static_cast<char>((fcc >> 24) & 0xff);
	buf[4] = 0;
	return buf;
}

bool convertVfwFrame(WinCapState* st, const uint8_t* src, DWORD bytesUsed) {
	st->convertError.clear();
	if (!src || st->w <= 0 || st->h <= 0) {
		st->convertError = "empty frame";
		return false;
	}
	const int w = st->w;
	const int h = st->h;
	const DWORD fcc = st->compression;
	const int bits = st->bitCount;

	if (fcc == BI_RGB || fcc == BI_BITFIELDS) {
		if (bits == 24) {
			const int stride = st->stride > 0 ? st->stride : ((w * 3 + 3) / 4) * 4;
			bgr24ToRgba(src, w, h, stride, st->bottomUp, st->rgba);
			return true;
		}
		if (bits == 32) {
			const int stride = st->stride > 0 ? st->stride : w * 4;
			bgra32ToRgba(src, w, h, stride, st->bottomUp, st->rgba);
			return true;
		}
		st->convertError = "unsupported BI_RGB bit depth";
		return false;
	}
	if (fcc == kFccYuy2 || fcc == kFccYuyv || bits == 16) {
		const int stride = st->stride > 0 ? st->stride : w * 2;
		yuyvToRgba(src, w, h, stride, st->rgba);
		return true;
	}
	if (fcc == kFccMjpg) {
		if (bytesUsed == 0) {
			st->convertError = "empty MJPEG frame";
			return false;
		}
		int jw = 0, jh = 0, comp = 0;
		unsigned char* decoded =
			stbi_load_from_memory(src, static_cast<int>(bytesUsed), &jw, &jh, &comp, 4);
		if (!decoded || jw <= 0 || jh <= 0) {
			st->convertError = "MJPEG decode failed";
			if (decoded) {
				stbi_image_free(decoded);
			}
			return false;
		}
		st->w = jw;
		st->h = jh;
		st->rgba.assign(decoded, decoded + static_cast<size_t>(jw * jh * 4));
		stbi_image_free(decoded);
		return true;
	}
	st->convertError = std::string("unsupported format ") + fourccLabel(fcc);
	return false;
}

LRESULT CALLBACK frameCallback(HWND hwnd, LPVIDEOHDR hdr) {
	auto* st = reinterpret_cast<WinCapState*>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
	if (!st || !hdr || !hdr->lpData) {
		return TRUE;
	}
	DWORD nbytes = hdr->dwBytesUsed ? hdr->dwBytesUsed : hdr->dwBufferLength;
	EnterCriticalSection(&st->cs);
	st->ready = convertVfwFrame(st, reinterpret_cast<const uint8_t*>(hdr->lpData), nbytes);
	LeaveCriticalSection(&st->cs);
	return TRUE;
}

void applyFormatToState(WinCapState* st, const BITMAPINFOHEADER& bi) {
	st->w = std::abs(static_cast<int>(bi.biWidth));
	st->h = std::abs(static_cast<int>(bi.biHeight));
	st->bitCount = bi.biBitCount;
	st->compression = bi.biCompression;
	st->bottomUp = bi.biHeight > 0;
	if (bi.biSizeImage > 0 && st->h > 0) {
		st->stride = static_cast<int>(bi.biSizeImage / static_cast<DWORD>(st->h));
	} else if (st->bitCount == 24) {
		st->stride = ((st->w * 3 + 3) / 4) * 4;
	} else if (st->bitCount == 32) {
		st->stride = st->w * 4;
	} else if (st->bitCount == 16) {
		st->stride = st->w * 2;
	} else {
		st->stride = 0;
	}
}

bool trySetFormat(HWND hwnd, int w, int h, int bitCount, DWORD compression) {
	BITMAPINFO bmi{};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = w;
	bmi.bmiHeader.biHeight = h;
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = static_cast<WORD>(bitCount);
	bmi.bmiHeader.biCompression = compression;
	return capSetVideoFormat(hwnd, &bmi, sizeof(bmi)) != FALSE;
}

bool ensureMfStarted() {
	static bool once = false;
	static bool ok = false;
	if (once) {
		return ok;
	}
	once = true;
	HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
		spdlog::warn("[WebcamCapture] CoInitializeEx failed: 0x{:08x}", static_cast<unsigned>(hr));
		return false;
	}
	hr = MFStartup(MF_VERSION);
	if (FAILED(hr)) {
		spdlog::warn("[WebcamCapture] MFStartup failed: 0x{:08x}", static_cast<unsigned>(hr));
		return false;
	}
	ok = true;
	return true;
}

std::string wideToUtf8(const WCHAR* w) {
	if (!w || !w[0]) {
		return {};
	}
	const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 1) {
		return {};
	}
	std::string out(static_cast<size_t>(n - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
	return out;
}

bool enumMfDevices(IMFActivate*** outDevices, UINT32* outCount) {
	*outDevices = nullptr;
	*outCount = 0;
	if (!ensureMfStarted()) {
		return false;
	}
	IMFAttributes* attr = nullptr;
	HRESULT hr = MFCreateAttributes(&attr, 1);
	if (FAILED(hr)) {
		return false;
	}
	hr = attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
					   MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
	if (FAILED(hr)) {
		attr->Release();
		return false;
	}
	hr = MFEnumDeviceSources(attr, outDevices, outCount);
	attr->Release();
	return SUCCEEDED(hr) && *outDevices && *outCount > 0;
}

void releaseMfDevices(IMFActivate** devices, UINT32 count) {
	if (!devices) {
		return;
	}
	for (UINT32 i = 0; i < count; ++i) {
		if (devices[i]) {
			devices[i]->Release();
		}
	}
	CoTaskMemFree(devices);
}

/** @brief Read MF_MT_FRAME_SIZE / frame rate off a media type. */
WebcamMode modeOf(IMFMediaType* type) {
	WebcamMode m;
	UINT32 w = 0, h = 0;
	if (SUCCEEDED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &w, &h))) {
		m.width = static_cast<int>(w);
		m.height = static_cast<int>(h);
	}
	UINT32 num = 0, den = 0;
	if (SUCCEEDED(MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &num, &den)) && den > 0) {
		m.fps = static_cast<float>(num) / static_cast<float>(den);
	}
	return m;
}

/**
 * @brief Pin the camera to a native mode near preferW x preferH.
 * @details SetCurrentMediaType only describes the *output* of the reader; with video
 * processing enabled MF happily satisfies a smaller request by decoding the sensor's
 * native mode and scaling, so the camera keeps running at full resolution and we pay
 * for pixels we asked not to have. SetNativeMediaType changes the mode the device
 * actually produces, which is the part that matters for throughput.
 */
void pinNativeMode(IMFSourceReader* reader, int preferW, int preferH) {
	if (preferW <= 0 || preferH <= 0) {
		return;
	}
	IMFSourceReaderEx* ex = nullptr;
	if (FAILED(reader->QueryInterface(IID_PPV_ARGS(&ex))) || !ex) {
		spdlog::warn("[WebcamCapture] IMFSourceReaderEx unavailable - cannot pin native mode");
		return;
	}

	IMFMediaType* best = nullptr;
	long long bestCost = 0;
	float bestFps = 0.f;
	for (DWORD i = 0;; ++i) {
		IMFMediaType* type = nullptr;
		if (FAILED(reader->GetNativeMediaType(
				static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), i, &type)) ||
			!type) {
			break;
		}
		const WebcamMode m = modeOf(type);
		if (m.width <= 0 || m.height <= 0) {
			type->Release();
			continue;
		}
		// Prefer the closest area; break ties on the higher frame rate.
		const long long cost = std::llabs(static_cast<long long>(m.width) * m.height -
										  static_cast<long long>(preferW) * preferH);
		if (!best || cost < bestCost || (cost == bestCost && m.fps > bestFps)) {
			if (best) {
				best->Release();
			}
			best = type;
			bestCost = cost;
			bestFps = m.fps;
			continue;
		}
		type->Release();
	}

	if (best) {
		const WebcamMode m = modeOf(best);
		// pdwStreamFlags is written unconditionally - it must not be null.
		DWORD streamFlags = 0;
		const HRESULT hr = ex->SetNativeMediaType(
			static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), best, &streamFlags);
		if (SUCCEEDED(hr)) {
			spdlog::info("[WebcamCapture] native mode {}x{} @{:.0f}fps (asked {}x{})", m.width,
						 m.height, m.fps, preferW, preferH);
		} else {
			spdlog::warn("[WebcamCapture] SetNativeMediaType {}x{} failed: 0x{:08x}", m.width,
						 m.height, static_cast<unsigned>(hr));
		}
		best->Release();
	}
	ex->Release();
}

bool setReaderRgb32(IMFSourceReader* reader, int preferW, int preferH) {
	pinNativeMode(reader, preferW, preferH);

	auto trySetRgb32 = [reader](int w, int h) {
		IMFMediaType* type = nullptr;
		if (FAILED(MFCreateMediaType(&type)) || !type) {
			return false;
		}
		type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
		type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
		if (w > 0 && h > 0) {
			MFSetAttributeSize(type, MF_MT_FRAME_SIZE, static_cast<UINT32>(w),
							   static_cast<UINT32>(h));
		}
		const HRESULT hr = reader->SetCurrentMediaType(
			static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, type);
		type->Release();
		return SUCCEEDED(hr);
	};

	if (trySetRgb32(preferW, preferH)) {
		return true;
	}
	// Retry without forcing size - let MF pick a native size and convert to RGB32.
	return trySetRgb32(0, 0);
}

#endif // _WIN32

} // namespace

WebcamCapture::~WebcamCapture() {
	close();
}

#ifdef _WIN32

std::vector<WebcamDeviceInfo> WebcamCapture::listDevices() {
	std::vector<WebcamDeviceInfo> out;
	IMFActivate** devices = nullptr;
	UINT32 count = 0;
	if (enumMfDevices(&devices, &count)) {
		for (UINT32 i = 0; i < count; ++i) {
			WCHAR* name = nullptr;
			UINT32 nameLen = 0;
			WebcamDeviceInfo d;
			d.index = static_cast<int>(i);
			if (SUCCEEDED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME,
														 &name, &nameLen)) &&
				name) {
				d.name = wideToUtf8(name);
				CoTaskMemFree(name);
			}
			if (d.name.empty()) {
				d.name = "Camera " + std::to_string(i);
			}
			out.push_back(std::move(d));
		}
		releaseMfDevices(devices, count);
		return out;
	}

	for (int i = 0; i < 10; ++i) {
		char name[120] = {};
		char ver[120] = {};
		if (!capGetDriverDescriptionA(i, name, sizeof(name), ver, sizeof(ver))) {
			continue;
		}
		WebcamDeviceInfo d;
		d.index = i;
		d.name = name;
		if (d.name.empty()) {
			d.name = "Camera " + std::to_string(i);
		}
		out.push_back(std::move(d));
	}
	return out;
}

std::vector<WebcamMode> WebcamCapture::listModes(int deviceIndex) {
	spdlog::info("[WebcamCapture] enumerating modes for device {}", deviceIndex);
	std::vector<WebcamMode> out;
	IMFActivate** devices = nullptr;
	UINT32 count = 0;
	if (!enumMfDevices(&devices, &count)) {
		return out;
	}
	if (deviceIndex < 0 || deviceIndex >= static_cast<int>(count)) {
		releaseMfDevices(devices, count);
		return out;
	}

	IMFMediaSource* source = nullptr;
	HRESULT hr = devices[deviceIndex]->ActivateObject(IID_PPV_ARGS(&source));
	releaseMfDevices(devices, count);
	if (FAILED(hr) || !source) {
		return out;
	}

	IMFSourceReader* reader = nullptr;
	hr = MFCreateSourceReaderFromMediaSource(source, nullptr, &reader);
	if (FAILED(hr) || !reader) {
		source->Shutdown();
		source->Release();
		return out;
	}

	for (DWORD i = 0;; ++i) {
		IMFMediaType* type = nullptr;
		if (FAILED(reader->GetNativeMediaType(
				static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), i, &type)) ||
			!type) {
			break;
		}
		const WebcamMode m = modeOf(type);
		type->Release();
		if (m.width <= 0 || m.height <= 0) {
			continue;
		}
		// Same resolution appears once per pixel format / frame rate; keep the fastest.
		auto it = std::find(out.begin(), out.end(), m);
		if (it == out.end()) {
			out.push_back(m);
		} else if (m.fps > it->fps) {
			it->fps = m.fps;
		}
	}
	reader->Release();
	// Enumeration must not keep the camera claimed, or the real open that follows fails.
	source->Shutdown();
	source->Release();

	std::sort(out.begin(), out.end(), [](const WebcamMode& a, const WebcamMode& b) {
		return static_cast<long long>(a.width) * a.height >
			   static_cast<long long>(b.width) * b.height;
	});
	return out;
}

bool WebcamCapture::openMf(int deviceIndex, int preferW, int preferH) {
	IMFActivate** devices = nullptr;
	UINT32 count = 0;
	if (!enumMfDevices(&devices, &count)) {
		m_error = "MF: no video capture devices";
		return false;
	}
	if (deviceIndex < 0 || deviceIndex >= static_cast<int>(count)) {
		m_error = "MF: device index out of range";
		releaseMfDevices(devices, count);
		return false;
	}

	IMFMediaSource* source = nullptr;
	HRESULT hr = devices[deviceIndex]->ActivateObject(IID_PPV_ARGS(&source));
	releaseMfDevices(devices, count);
	if (FAILED(hr) || !source) {
		m_error = "MF: ActivateObject failed";
		return false;
	}

	IMFAttributes* readerAttr = nullptr;
	MFCreateAttributes(&readerAttr, 2);
	if (readerAttr) {
		// Let the Source Reader load decoders (MJPEG to RGB) and convert.
		readerAttr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
		readerAttr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
	}

	IMFSourceReader* reader = nullptr;
	hr = MFCreateSourceReaderFromMediaSource(source, readerAttr, &reader);
	source->Release();
	if (readerAttr) {
		readerAttr->Release();
	}
	if (FAILED(hr) || !reader) {
		m_error = "MF: create source reader failed";
		return false;
	}

	reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
	reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);

	if (!setReaderRgb32(reader, preferW, preferH)) {
		m_error = "MF: RGB32 media type not accepted";
		reader->Release();
		return false;
	}

	IMFMediaType* cur = nullptr;
	hr = reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &cur);
	if (FAILED(hr) || !cur) {
		m_error = "MF: GetCurrentMediaType failed";
		reader->Release();
		return false;
	}
	UINT32 mw = 0, mh = 0;
	MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &mw, &mh);
	cur->Release();
	if (mw == 0 || mh == 0) {
		m_error = "MF: invalid frame size";
		reader->Release();
		return false;
	}

	m_mfReader = reader;
	m_useMf = true;
	if (!refreshMfFormat()) {
		m_error = "MF: could not read frame layout";
		m_mfReader = nullptr;
		m_useMf = false;
		reader->Release();
		return false;
	}
	m_backendName = "mf";
	m_open = true;
	spdlog::info("[WebcamCapture] opened device {} ({}x{}) via Media Foundation", deviceIndex, m_w,
				 m_h);
	return true;
}

bool WebcamCapture::refreshMfFormat() {
	auto* reader = static_cast<IMFSourceReader*>(m_mfReader);
	if (!reader) {
		return false;
	}
	IMFMediaType* cur = nullptr;
	if (FAILED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
										   &cur)) ||
		!cur) {
		return false;
	}
	UINT32 mw = 0, mh = 0;
	const bool sized = SUCCEEDED(MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &mw, &mh));
	UINT32 strideU = 0;
	const bool strided = SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideU));
	cur->Release();
	if (!sized || mw == 0 || mh == 0) {
		return false;
	}
	m_w = static_cast<int>(mw);
	m_h = static_cast<int>(mh);
	m_mfStride = strided ? static_cast<int>(static_cast<INT32>(strideU)) : static_cast<int>(mw * 4);
	m_mfBottomUp = m_mfStride < 0;
	return true;
}

void WebcamCapture::closeMf() {
	if (m_mfReader) {
		static_cast<IMFSourceReader*>(m_mfReader)->Release();
		m_mfReader = nullptr;
	}
	m_useMf = false;
	m_mfStride = 0;
	m_mfBottomUp = false;
}

bool WebcamCapture::grabMf(std::vector<uint8_t>& pixels, int& w, int& h, bool& isBgra) {
	auto* reader = static_cast<IMFSourceReader*>(m_mfReader);
	isBgra = false;
	if (!reader) {
		return false;
	}

	IMFSample* sample = nullptr;
	DWORD streamIndex = 0;
	DWORD flags = 0;
	LONGLONG timestamp = 0;
	HRESULT hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
									&streamIndex, &flags, &timestamp, &sample);
	if (FAILED(hr)) {
		m_error = "MF: ReadSample failed";
		return false;
	}
	if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
		if (sample) {
			sample->Release();
		}
		return false;
	}
	// The driver can renegotiate mid-stream; the cached size and stride are then stale
	// and every downstream size calculation is wrong.
	if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
		refreshMfFormat();
	}
	if (!sample) {
		return false;
	}

	IMFMediaBuffer* buffer = nullptr;
	hr = sample->ConvertToContiguousBuffer(&buffer);
	sample->Release();
	if (FAILED(hr) || !buffer) {
		m_error = "MF: ConvertToContiguousBuffer failed";
		return false;
	}

	BYTE* data = nullptr;
	DWORD maxLen = 0;
	DWORD curLen = 0;
	hr = buffer->Lock(&data, &maxLen, &curLen);
	if (FAILED(hr) || !data || curLen == 0) {
		buffer->Release();
		m_error = "MF: Lock buffer failed";
		return false;
	}

	const int mw = m_w;
	const int mh = m_h;
	int stride = m_mfStride != 0 ? m_mfStride : mw * 4;
	const bool bottomUp = m_mfBottomUp || stride < 0;
	const int absStride = stride < 0 ? -stride : stride;

	// Never trust the cached geometry over the buffer we were actually handed: a short
	// sample would otherwise be copied as a full frame and read off the end of the heap.
	const size_t needed = static_cast<size_t>(absStride) * static_cast<size_t>(mh);
	if (mw <= 0 || mh <= 0 || curLen < needed) {
		buffer->Unlock();
		buffer->Release();
		m_error = "MF: short frame buffer";
		return false;
	}

	// Tight top-down BGRA - caller can GL_BGRA upload (no CPU swizzle).
	if (!bottomUp && absStride == mw * 4) {
		const size_t nbytes = static_cast<size_t>(mw) * static_cast<size_t>(mh) * 4u;
		pixels.resize(nbytes);
		std::memcpy(pixels.data(), data, nbytes);
		// MF RGB32 is BGRX: the 4th byte is padding, not alpha, and arrives as 0.
		// Without this the frame uploads fully transparent.
		for (size_t i = 3; i < nbytes; i += 4u) {
			pixels[i] = 255;
		}
		buffer->Unlock();
		buffer->Release();
		w = mw;
		h = mh;
		isBgra = true;
		return true;
	}

	bgra32ToRgba(data, mw, mh, absStride, bottomUp, pixels);
	buffer->Unlock();
	buffer->Release();

	w = mw;
	h = mh;
	isBgra = false;
	return !pixels.empty();
}

bool WebcamCapture::openVfw(int deviceIndex, int preferW, int preferH) {
	auto* st = new WinCapState();
	InitializeCriticalSection(&st->cs);
	const int wantW = preferW > 0 ? preferW : 640;
	const int wantH = preferH > 0 ? preferH : 480;
	st->w = wantW;
	st->h = wantH;

	HWND hwnd = capCreateCaptureWindowA("rigPixelWebcam", WS_POPUP, 0, 0, st->w, st->h,
										GetDesktopWindow(), 0);
	if (!hwnd) {
		m_error = "VFW: capCreateCaptureWindow failed";
		DeleteCriticalSection(&st->cs);
		delete st;
		return false;
	}
	SetWindowLongPtr(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
	if (!capDriverConnect(hwnd, deviceIndex)) {
		m_error = "VFW: capDriverConnect failed";
		DestroyWindow(hwnd);
		DeleteCriticalSection(&st->cs);
		delete st;
		return false;
	}

	trySetFormat(hwnd, wantW, wantH, 24, BI_RGB);
	BITMAPINFO bmi{};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	if (!capGetVideoFormat(hwnd, &bmi, sizeof(bmi))) {
		m_error = "VFW: capGetVideoFormat failed";
		capDriverDisconnect(hwnd);
		DestroyWindow(hwnd);
		DeleteCriticalSection(&st->cs);
		delete st;
		return false;
	}
	applyFormatToState(st, bmi.bmiHeader);
	if (st->compression == kFccMjpg) {
		trySetFormat(hwnd, wantW, wantH, 24, BI_RGB);
		trySetFormat(hwnd, 640, 480, 24, BI_RGB);
		trySetFormat(hwnd, wantW, wantH, 16, kFccYuy2);
		if (capGetVideoFormat(hwnd, &bmi, sizeof(bmi))) {
			applyFormatToState(st, bmi.bmiHeader);
		}
	}

	m_w = st->w;
	m_h = st->h;
	capSetCallbackOnFrame(hwnd, frameCallback);
	capPreviewRate(hwnd, 33);
	capPreview(hwnd, TRUE);

	m_hwnd = hwnd;
	m_capData = st;
	m_useMf = false;
	m_backendName = "vfw";
	m_open = true;
	spdlog::info("[WebcamCapture] opened device {} ({}x{} {} {}bpp) via VFW", deviceIndex, m_w, m_h,
				 fourccLabel(st->compression), st->bitCount);
	return true;
}

void WebcamCapture::closeVfw() {
	if (m_hwnd) {
		HWND hwnd = static_cast<HWND>(m_hwnd);
		capPreview(hwnd, FALSE);
		capSetCallbackOnFrame(hwnd, nullptr);
		capDriverDisconnect(hwnd);
		DestroyWindow(hwnd);
		m_hwnd = nullptr;
	}
	if (m_capData) {
		auto* st = static_cast<WinCapState*>(m_capData);
		DeleteCriticalSection(&st->cs);
		delete st;
		m_capData = nullptr;
	}
}

bool WebcamCapture::grabVfw(std::vector<uint8_t>& pixels, int& w, int& h, bool& isBgra) {
	isBgra = false;
	if (!m_capData || !m_hwnd) {
		return false;
	}
	capGrabFrameNoStop(static_cast<HWND>(m_hwnd));
	auto* st = static_cast<WinCapState*>(m_capData);
	EnterCriticalSection(&st->cs);
	if (!st->ready || st->rgba.empty()) {
		if (!st->convertError.empty()) {
			m_error = st->convertError;
		}
		LeaveCriticalSection(&st->cs);
		return false;
	}
	pixels.swap(st->rgba);
	st->ready = false;
	w = st->w;
	h = st->h;
	m_w = w;
	m_h = h;
	LeaveCriticalSection(&st->cs);
	return true;
}

bool WebcamCapture::openBackend(int deviceIndex, int preferW, int preferH) {
	spdlog::info("[WebcamCapture] opening device {} at {}x{}", deviceIndex, preferW, preferH);
	if (openMf(deviceIndex, preferW, preferH)) {
		return true;
	}
	spdlog::warn("[WebcamCapture] MF open failed ({}) - trying VFW", m_error);
	const std::string mfErr = m_error;
	if (openVfw(deviceIndex, preferW, preferH)) {
		return true;
	}
	m_error = "MF: " + mfErr + "; VFW: " + m_error;
	return false;
}

void WebcamCapture::closeBackend() {
	closeMf();
	closeVfw();
}

bool WebcamCapture::grabBlocking(std::vector<uint8_t>& pixels, int& w, int& h, bool& isBgra) {
	isBgra = false;
	return m_useMf ? grabMf(pixels, w, h, isBgra) : grabVfw(pixels, w, h, isBgra);
}

#else // Linux / Pi V4L2

namespace {
int xioctl(int fd, unsigned long req, void* arg) {
	int r;
	do {
		r = ioctl(fd, req, arg);
	} while (r == -1 && errno == EINTR);
	return r;
}

struct V4lBuffer {
	void* start = nullptr;
	size_t length = 0;
};

bool isCaptureNode(int fd) {
	v4l2_capability cap{};
	if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
		return false;
	}
	const bool capture = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) != 0 ||
						 (cap.device_caps & V4L2_CAP_VIDEO_CAPTURE) != 0;
	const bool streaming =
		(cap.capabilities & V4L2_CAP_STREAMING) != 0 || (cap.device_caps & V4L2_CAP_STREAMING) != 0;
	return capture && streaming;
}
} // namespace

std::vector<WebcamMode> WebcamCapture::listModes(int deviceIndex) {
	std::vector<WebcamMode> out;
	const std::string path = "/dev/video" + std::to_string(deviceIndex);
	const int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK, 0);
	if (fd < 0) {
		return out;
	}
	for (uint32_t fmt : {V4L2_PIX_FMT_YUYV, V4L2_PIX_FMT_RGB24, V4L2_PIX_FMT_MJPEG}) {
		for (uint32_t i = 0;; ++i) {
			v4l2_frmsizeenum fs{};
			fs.index = i;
			fs.pixel_format = fmt;
			if (xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) < 0) {
				break;
			}
			if (fs.type != V4L2_FRMSIZE_TYPE_DISCRETE) {
				break;
			}
			WebcamMode m;
			m.width = static_cast<int>(fs.discrete.width);
			m.height = static_cast<int>(fs.discrete.height);
			if (std::find(out.begin(), out.end(), m) == out.end()) {
				out.push_back(m);
			}
		}
	}
	::close(fd);
	std::sort(out.begin(), out.end(), [](const WebcamMode& a, const WebcamMode& b) {
		return static_cast<long long>(a.width) * a.height >
			   static_cast<long long>(b.width) * b.height;
	});
	return out;
}

std::vector<WebcamDeviceInfo> WebcamCapture::listDevices() {
	std::vector<WebcamDeviceInfo> out;
	for (int i = 0; i < 64; ++i) {
		const std::string path = "/dev/video" + std::to_string(i);
		const int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK, 0);
		if (fd < 0) {
			continue;
		}
		if (!isCaptureNode(fd)) {
			::close(fd);
			continue;
		}
		v4l2_capability cap{};
		xioctl(fd, VIDIOC_QUERYCAP, &cap);
		::close(fd);
		WebcamDeviceInfo d;
		d.index = i;
		d.name = reinterpret_cast<const char*>(cap.card);
		if (d.name.empty()) {
			d.name = path;
		} else {
			d.name += " (" + path + ")";
		}
		out.push_back(std::move(d));
	}
	return out;
}

bool WebcamCapture::openBackend(int deviceIndex, int preferW, int preferH) {
	const std::string path = "/dev/video" + std::to_string(deviceIndex);
	m_fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK, 0);
	if (m_fd < 0) {
		m_error = "open " + path + " failed";
		return false;
	}
	if (!isCaptureNode(m_fd)) {
		m_error = path + " is not a capture device";
		close();
		return false;
	}

	v4l2_format fmt{};
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	fmt.fmt.pix.width = preferW > 0 ? static_cast<unsigned>(preferW) : 640u;
	fmt.fmt.pix.height = preferH > 0 ? static_cast<unsigned>(preferH) : 480u;
	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	if (xioctl(m_fd, VIDIOC_S_FMT, &fmt) < 0) {
		fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB24;
		if (xioctl(m_fd, VIDIOC_S_FMT, &fmt) < 0) {
			m_error = "VIDIOC_S_FMT failed (need YUYV or RGB24)";
			close();
			return false;
		}
	}
	m_w = static_cast<int>(fmt.fmt.pix.width);
	m_h = static_cast<int>(fmt.fmt.pix.height);
	m_pixFmt = fmt.fmt.pix.pixelformat;

	v4l2_requestbuffers req{};
	req.count = 2;
	req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	req.memory = V4L2_MEMORY_MMAP;
	if (xioctl(m_fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 1) {
		m_error = "VIDIOC_REQBUFS failed";
		close();
		return false;
	}

	auto* bufs = new V4lBuffer[req.count];
	m_bufferCount = req.count;
	for (unsigned i = 0; i < req.count; ++i) {
		v4l2_buffer buf{};
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		if (xioctl(m_fd, VIDIOC_QUERYBUF, &buf) < 0) {
			m_error = "VIDIOC_QUERYBUF failed";
			delete[] bufs;
			close();
			return false;
		}
		bufs[i].length = buf.length;
		bufs[i].start =
			mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, m_fd, buf.m.offset);
		if (bufs[i].start == MAP_FAILED) {
			m_error = "mmap failed";
			delete[] bufs;
			close();
			return false;
		}
		if (xioctl(m_fd, VIDIOC_QBUF, &buf) < 0) {
			m_error = "VIDIOC_QBUF failed";
			delete[] bufs;
			close();
			return false;
		}
	}
	m_buffers = bufs;

	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(m_fd, VIDIOC_STREAMON, &type) < 0) {
		m_error = "VIDIOC_STREAMON failed";
		close();
		return false;
	}

	m_open = true;
	m_backendName = "v4l2";
	spdlog::info("[WebcamCapture] opened {} ({}x{}) via V4L2", path, m_w, m_h);
	return true;
}

void WebcamCapture::closeBackend() {
	if (m_fd >= 0) {
		int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		xioctl(m_fd, VIDIOC_STREAMOFF, &type);
	}
	if (m_buffers) {
		auto* bufs = static_cast<V4lBuffer*>(m_buffers);
		for (unsigned i = 0; i < m_bufferCount; ++i) {
			if (bufs[i].start && bufs[i].start != MAP_FAILED) {
				munmap(bufs[i].start, bufs[i].length);
			}
		}
		delete[] bufs;
		m_buffers = nullptr;
	}
	if (m_fd >= 0) {
		::close(m_fd);
		m_fd = -1;
	}
	m_bufferCount = 0;
	m_pixFmt = 0;
}

bool WebcamCapture::grabBlocking(std::vector<uint8_t>& pixels, int& w, int& h, bool& isBgra) {
	isBgra = false;
	if (m_fd < 0 || !m_buffers) {
		return false;
	}
	v4l2_buffer buf{};
	buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	buf.memory = V4L2_MEMORY_MMAP;
	if (xioctl(m_fd, VIDIOC_DQBUF, &buf) < 0) {
		if (errno == EAGAIN) {
			return false;
		}
		m_error = "VIDIOC_DQBUF failed";
		return false;
	}
	auto* bufs = static_cast<V4lBuffer*>(m_buffers);
	const auto* src = static_cast<const uint8_t*>(bufs[buf.index].start);
	if (m_pixFmt == V4L2_PIX_FMT_RGB24) {
		pixels.resize(static_cast<size_t>(m_w * m_h * 4));
		for (int i = 0; i < m_w * m_h; ++i) {
			pixels[static_cast<size_t>(i) * 4 + 0] = src[static_cast<size_t>(i) * 3 + 0];
			pixels[static_cast<size_t>(i) * 4 + 1] = src[static_cast<size_t>(i) * 3 + 1];
			pixels[static_cast<size_t>(i) * 4 + 2] = src[static_cast<size_t>(i) * 3 + 2];
			pixels[static_cast<size_t>(i) * 4 + 3] = 255;
		}
	} else {
		yuyvToRgba(src, m_w, m_h, m_w * 2, pixels);
	}
	w = m_w;
	h = m_h;
	xioctl(m_fd, VIDIOC_QBUF, &buf);
	return true;
}

#endif

// ---------------------------------------------------------------------------
// Shared async layer
//
// The device read blocks until the camera produces a frame - 33ms at 30fps - so
// doing it inline stalls the render loop and pins the UI to the camera's cadence.
// A capture thread absorbs that wait and publishes the newest frame; the renderer
// picks up whatever is current and never waits.
// ---------------------------------------------------------------------------

bool WebcamCapture::open(int deviceIndex, int preferW, int preferH) {
	close();
	m_device = deviceIndex;
	m_error.clear();
	m_backendName = "";
	if (!openBackend(deviceIndex, preferW, preferH)) {
		return false;
	}
	startCapture();
	// Callers size their canvas from the first frame, so give the device a moment.
	waitForFirstFrame(2000);
	return true;
}

void WebcamCapture::close() {
	stopCapture();
	closeBackend();
	{
		std::lock_guard<std::mutex> lock(m_frameMutex);
		m_latest.clear();
		m_latestW = m_latestH = 0;
		m_latestBgra = false;
		m_freshFrame = false;
		m_everFrame = false;
	}
	m_open = false;
	m_w = m_h = 0;
	m_backendName = "";
}

void WebcamCapture::startCapture() {
	if (m_thread.joinable()) {
		return;
	}
	m_running.store(true, std::memory_order_release);
	m_thread = std::thread(&WebcamCapture::captureLoop, this);
}

void WebcamCapture::stopCapture() {
	m_running.store(false, std::memory_order_release);
	if (m_thread.joinable()) {
		m_thread.join();
	}
}

void WebcamCapture::captureLoop() {
#ifdef _WIN32
	// Each thread needs its own COM init; the reader itself is MTA so it is shared freely.
	const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const bool comOwned = SUCCEEDED(hr);
#endif
	std::vector<uint8_t> scratch;
	while (m_running.load(std::memory_order_acquire)) {
		int w = 0;
		int h = 0;
		bool isBgra = false;
		if (!grabBlocking(scratch, w, h, isBgra) || w <= 0 || h <= 0) {
			// Non-blocking backends (V4L2) report "nothing yet" immediately; don't spin.
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
			continue;
		}
		{
			std::lock_guard<std::mutex> lock(m_frameMutex);
			// Swap rather than copy: the consumer's retired buffer becomes our scratch.
			m_latest.swap(scratch);
			m_latestW = w;
			m_latestH = h;
			m_latestBgra = isBgra;
			m_freshFrame = true;
			m_everFrame = true;
		}
		m_frameCv.notify_all();
	}
#ifdef _WIN32
	if (comOwned) {
		CoUninitialize();
	}
#endif
}

bool WebcamCapture::waitForFirstFrame(int timeoutMs) {
	std::unique_lock<std::mutex> lock(m_frameMutex);
	return m_frameCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
							  [this] { return m_everFrame; });
}

bool WebcamCapture::grab(std::vector<uint8_t>& pixels, int& w, int& h, bool& isBgra) {
	isBgra = false;
	if (!m_open) {
		return false;
	}
	std::lock_guard<std::mutex> lock(m_frameMutex);
	if (!m_freshFrame) {
		return false;
	}
	pixels.swap(m_latest);
	w = m_latestW;
	h = m_latestH;
	isBgra = m_latestBgra;
	m_w = w;
	m_h = h;
	m_freshFrame = false;
	return true;
}

bool WebcamCapture::grab(std::vector<uint8_t>& rgba, int& w, int& h) {
	bool isBgra = false;
	if (!grab(rgba, w, h, isBgra)) {
		return false;
	}
	if (isBgra) {
		for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
			std::swap(rgba[i], rgba[i + 2]);
		}
	}
	return true;
}

} // namespace video
} // namespace rigkit
