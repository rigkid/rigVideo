#include "WebcamCapture.h"
#include "VideoSettings.h"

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
#include <cfgmgr32.h>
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

void nv12ToRgba(const uint8_t* src, int w, int h, int yStride, std::vector<uint8_t>& rgba) {
	const int stride = yStride > 0 ? yStride : w;
	rgba.resize(static_cast<size_t>(w * h * 4));
	const uint8_t* yPlane = src;
	const uint8_t* uvPlane = src + static_cast<size_t>(stride) * static_cast<size_t>(h);
	for (int y = 0; y < h; ++y) {
		const uint8_t* yRow = yPlane + static_cast<size_t>(stride) * static_cast<size_t>(y);
		const uint8_t* uvRow = uvPlane + static_cast<size_t>(stride) * static_cast<size_t>(y / 2);
		for (int x = 0; x < w; ++x) {
			const int yy = yRow[x];
			const int u = uvRow[x & ~1];
			const int v = uvRow[(x & ~1) + 1];
			const float c = yy - 16.f;
			const float d = u - 128.f;
			const float e = v - 128.f;
			const float r = 1.164f * c + 1.596f * e;
			const float g = 1.164f * c - 0.392f * d - 0.813f * e;
			const float b = 1.164f * c + 2.017f * d;
			uint8_t* px = rgba.data() + static_cast<size_t>((y * w + x) * 4);
			px[0] = static_cast<uint8_t>(std::clamp(r, 0.f, 255.f));
			px[1] = static_cast<uint8_t>(std::clamp(g, 0.f, 255.f));
			px[2] = static_cast<uint8_t>(std::clamp(b, 0.f, 255.f));
			px[3] = 255;
		}
	}
}

/** @brief Copy rows to a tightly packed top-down buffer. No channel reorder. */
void copyTight(const uint8_t* src, int w, int h, int srcStride, int dstStride, bool bottomUp,
			   std::vector<uint8_t>& out) {
	(void)w;
	const int absStride = srcStride < 0 ? -srcStride : srcStride;
	const bool flip = bottomUp || srcStride < 0;
	const int row = dstStride > 0 ? dstStride : absStride;
	const int ncopy = std::min(absStride, row);
	out.resize(static_cast<size_t>(row) * static_cast<size_t>(h));
	if (!flip && absStride == row) {
		std::memcpy(out.data(), src, out.size());
		return;
	}
	for (int y = 0; y < h; ++y) {
		const int sy = flip ? (h - 1 - y) : y;
		std::memcpy(out.data() + static_cast<size_t>(y) * static_cast<size_t>(row),
					src + static_cast<size_t>(sy) * static_cast<size_t>(absStride),
					static_cast<size_t>(ncopy));
	}
}

void heatMapRgb(float t, uint8_t& r, uint8_t& g, uint8_t& b) {
	t = std::clamp(t, 0.f, 1.f);
	const float x = t * 4.f;
	if (x < 1.f) {
		r = 0;
		g = static_cast<uint8_t>(x * 255.f);
		b = 255;
	} else if (x < 2.f) {
		r = 0;
		g = 255;
		b = static_cast<uint8_t>((2.f - x) * 255.f);
	} else if (x < 3.f) {
		r = static_cast<uint8_t>((x - 2.f) * 255.f);
		g = 255;
		b = 0;
	} else {
		r = 255;
		g = static_cast<uint8_t>((4.f - x) * 255.f);
		b = 0;
	}
}

void depth16ToRgba(const uint8_t* src, int w, int h, std::vector<uint8_t>& rgba) {
	rgba.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
	const auto* z = reinterpret_cast<const uint16_t*>(src);
	float nearMm = 300.f;
	float farMm = 6000.f;
	depthRangeMm(nearMm, farMm);
	const float span = farMm - nearMm;
	for (int i = 0; i < w * h; ++i) {
		const uint16_t mm = z[i];
		uint8_t* d = rgba.data() + static_cast<size_t>(i) * 4u;
		if (mm == 0) {
			d[0] = d[1] = d[2] = 0;
			d[3] = 255;
			continue;
		}
		const float t = std::clamp((static_cast<float>(mm) - nearMm) / span, 0.f, 1.f);
		const uint8_t g = static_cast<uint8_t>(t * 255.f + 0.5f);
		d[0] = d[1] = d[2] = g;
		d[3] = 255;
	}
}

void gray8ToRgba(const uint8_t* src, int w, int h, std::vector<uint8_t>& rgba) {
	rgba.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
	for (int i = 0; i < w * h; ++i) {
		const uint8_t v = src[i];
		uint8_t* d = rgba.data() + static_cast<size_t>(i) * 4u;
		d[0] = d[1] = d[2] = v;
		d[3] = 255;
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
	std::vector<uint8_t> bytes;
	FrameLayout layout = FrameLayout::Rgba;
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
			copyTight(src, w, h, stride, w * 3, st->bottomUp, st->bytes);
			st->layout = FrameLayout::Bgr24;
			return true;
		}
		if (bits == 32) {
			const int stride = st->stride > 0 ? st->stride : w * 4;
			copyTight(src, w, h, stride, w * 4, st->bottomUp, st->bytes);
			st->layout = FrameLayout::Bgra;
			return true;
		}
		st->convertError = "unsupported BI_RGB bit depth";
		return false;
	}
	if (fcc == kFccYuy2 || fcc == kFccYuyv || bits == 16) {
		const int stride = st->stride > 0 ? st->stride : w * 2;
		copyTight(src, w, h, stride, w * 2, false, st->bytes);
		st->layout = FrameLayout::Yuy2;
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
		st->layout = FrameLayout::Rgba;
		st->bytes.assign(decoded, decoded + static_cast<size_t>(jw * jh * 4));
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

/** @brief "USB 2 port HS01" when the camera enumerated on a high-speed port, else empty. */
std::string usbPortHint(const WCHAR* symbolicLink) {
	if (!symbolicLink || !symbolicLink[0]) {
		return {};
	}
	std::wstring id(symbolicLink);
	if (id.rfind(L"\\\\?\\", 0) == 0) {
		id.erase(0, 4);
	}
	for (wchar_t& c : id) {
		if (c == L'#') {
			c = L'\\';
		}
	}
	const auto brace = id.find(L"\\{");
	if (brace != std::wstring::npos) {
		id.resize(brace);
	}
	DEVINST node = 0;
	if (CM_Locate_DevNodeW(&node, id.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
		return {};
	}
	// DEVPKEY_Device_LocationPaths {a45c254e-df1c-4efd-8020-67d146a850e0}, 37
	const DEVPROPKEY locationPaths = {
		{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 37};
	bool usb3 = false;
	std::string usb2;
	for (int hop = 0; hop < 8 && node; ++hop) {
		WCHAR buf[2048] = {};
		ULONG cb = sizeof(buf);
		DEVPROPTYPE type = 0;
		if (CM_Get_DevNode_PropertyW(node, &locationPaths, &type, reinterpret_cast<PBYTE>(buf), &cb,
									 0) == CR_SUCCESS &&
			(type == DEVPROP_TYPE_STRING || type == DEVPROP_TYPE_STRING_LIST)) {
			for (const WCHAR* p = buf; *p; p += std::wcslen(p) + 1) {
				const std::wstring s(p);
				for (size_t i = 0; i + 2 < s.size(); ++i) {
					const bool hs = (s[i] == L'H' || s[i] == L'h') &&
									(s[i + 1] == L'S' || s[i + 1] == L's') && s[i + 2] == L'0';
					const bool ss = (s[i] == L'S' || s[i] == L's') &&
									(s[i + 1] == L'S' || s[i + 1] == L's') && s[i + 2] == L'0';
					if (ss) {
						usb3 = true;
					}
					if (hs && usb2.empty()) {
						size_t n = i;
						while (n < s.size() &&
							   ((s[n] >= L'A' && s[n] <= L'Z') || (s[n] >= L'a' && s[n] <= L'z') ||
								(s[n] >= L'0' && s[n] <= L'9'))) {
							++n;
						}
						usb2 = "USB 2 port " + wideToUtf8(s.substr(i, n - i).c_str());
					}
				}
				if (type != DEVPROP_TYPE_STRING_LIST) {
					break;
				}
			}
		}
		DEVINST parent = 0;
		if (CM_Get_Parent(&parent, node, 0) != CR_SUCCESS) {
			break;
		}
		node = parent;
	}
	return usb3 ? std::string{} : usb2;
}

std::string explainReadFailure(HRESULT hr, const std::string& name, const std::string& port) {
	const bool realsense = name.find("RealSense") != std::string::npos;
	const unsigned code = static_cast<unsigned>(hr);
	if (realsense && port.find("USB 2") != std::string::npos) {
		return "RealSense is not streaming. It is plugged into " + port +
			   ". This camera needs a USB 3 port. On USB 2 it shows up but never delivers frames.";
	}
	if (realsense && code == 0x8007001f) {
		return "RealSense is not streaming. Plug it into a USB 3 port and open it again.";
	}
	char buf[72];
	std::snprintf(buf, sizeof(buf), "MF: ReadSample failed 0x%08x", code);
	return buf;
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

// Layout of the reader's *output* samples. Stored on WebcamCapture as m_mfPix.
enum MfPix : int {
	kPixUnknown = 0,
	kPixRgb32,
	kPixRgb24,
	kPixNv12,
	kPixYuy2,
	kPixMjpg,
	kPixDepth16,
	kPixGray8
};

const char* pixName(int pix) {
	switch (pix) {
	case kPixRgb32:
		return "RGB32";
	case kPixRgb24:
		return "RGB24";
	case kPixNv12:
		return "NV12";
	case kPixYuy2:
		return "YUY2";
	case kPixMjpg:
		return "MJPG";
	case kPixDepth16:
		return "D16";
	case kPixGray8:
		return "L8";
	default:
		return "unknown";
	}
}

DWORD fourccOf(const GUID& g) {
	return g.Data1;
}

int pixFromSubtype(const GUID& g) {
	if (IsEqualGUID(g, MFVideoFormat_RGB32)) {
		return kPixRgb32;
	}
	if (IsEqualGUID(g, MFVideoFormat_RGB24)) {
		return kPixRgb24;
	}
	if (IsEqualGUID(g, MFVideoFormat_NV12)) {
		return kPixNv12;
	}
	if (IsEqualGUID(g, MFVideoFormat_YUY2)) {
		return kPixYuy2;
	}
	if (IsEqualGUID(g, MFVideoFormat_MJPG)) {
		return kPixMjpg;
	}
	const DWORD fcc = fourccOf(g);
	if (fcc == mmioFOURCC('D', '1', '6', ' ') || fcc == mmioFOURCC('L', '1', '6', ' ') ||
		fcc == mmioFOURCC('Y', '1', '6', ' ') || fcc == mmioFOURCC('Z', '1', '6', ' ')) {
		return kPixDepth16;
	}
	if (fcc == mmioFOURCC('L', '8', ' ', ' ') || fcc == mmioFOURCC('Y', '8', ' ', ' ') ||
		fcc == mmioFOURCC('G', 'R', 'E', 'Y')) {
		return kPixGray8;
	}
	// Inbox usbvideo uses D3DFORMAT ids, not fourccs, for these:
	//   MFVideoFormat_D16 = 80, MFVideoFormat_L16 = 81, MFVideoFormat_L8 = 50.
	// A RealSense depth node advertises Z16 and D16; only D16 actually streams.
	if (g.Data2 == 0 && g.Data3 == 0x0010) {
		if (g.Data1 == 80 || g.Data1 == 81) {
			return kPixDepth16;
		}
		if (g.Data1 == 50) {
			return kPixGray8;
		}
	}
	return kPixUnknown;
}

std::string subtypeLabel(const GUID& g) {
	const int pix = pixFromSubtype(g);
	if (pix != kPixUnknown) {
		return pixName(pix);
	}
	char b[5] = {};
	b[0] = static_cast<char>(g.Data1 & 0xff);
	b[1] = static_cast<char>((g.Data1 >> 8) & 0xff);
	b[2] = static_cast<char>((g.Data1 >> 16) & 0xff);
	b[3] = static_cast<char>((g.Data1 >> 24) & 0xff);
	for (char c : b) {
		if (c != 0 && (c < 32 || c > 126)) {
			return "other";
		}
	}
	return b[0] ? std::string(b) : std::string("other");
}

int defaultStrideFor(int pix, int w) {
	switch (pix) {
	case kPixRgb24:
		return ((w * 3 + 3) / 4) * 4;
	case kPixYuy2:
		return w * 2;
	case kPixNv12:
		return w;
	case kPixMjpg:
		return 0;
	case kPixDepth16:
		return w * 2;
	case kPixGray8:
		return w;
	default:
		return w * 4;
	}
}

/**
 * @brief Pick a color mode near preferW x preferH and make it the reader output.
 * @details Closest area wins, then an uncompressed layout over MJPG. The native
 * subtype is set as-is: YUY2/NV12 expand on the GPU, MJPG is decoded in software.
 * Asking a RealSense (and plenty of UVC webcams) to convert MJPG into RGB32 makes
 * SetCurrentMediaType return S_OK and then never deliver a sample, which is why
 * the depth node streamed and the color camera stayed black.
 * @return MfPix of the output, or kPixUnknown.
 */
int configureReaderOutput(IMFSourceReader* reader, int preferW, int preferH, std::string& err) {
	struct Cand {
		IMFMediaType* type = nullptr;
		int w = 0;
		int h = 0;
		float fps = 0.f;
		GUID subtype{};
		int pix = 0;
		int rank = 0;
	};
	auto preferRank = [](int pix) {
		switch (pix) {
		case kPixYuy2:
			return 0;
		case kPixNv12:
			return 1;
		case kPixMjpg:
			return 2;
		case kPixRgb24:
			return 3;
		case kPixRgb32:
			return 4;
		case kPixDepth16:
			return 5;
		case kPixGray8:
			return 6;
		default:
			return 100;
		}
	};
	std::vector<Cand> cands;
	std::string saw;
	for (DWORD i = 0;; ++i) {
		IMFMediaType* type = nullptr;
		if (FAILED(reader->GetNativeMediaType(
				static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), i, &type)) ||
			!type) {
			break;
		}
		GUID sub{};
		type->GetGUID(MF_MT_SUBTYPE, &sub);
		const WebcamMode m = modeOf(type);
		if (saw.size() < 80) {
			if (!saw.empty()) {
				saw += ", ";
			}
			saw += subtypeLabel(sub);
		}
		const int pix = pixFromSubtype(sub);
		if (pix == kPixUnknown || m.width <= 0 || m.height <= 0) {
			type->Release();
			continue;
		}
		Cand c;
		c.type = type;
		c.w = m.width;
		c.h = m.height;
		c.fps = m.fps;
		c.subtype = sub;
		c.pix = pix;
		c.rank = preferRank(pix);
		// MFVideoFormat_D16 (D3DFMT 80) is the depth type the Windows UVC driver delivers.
		if (pix == kPixDepth16 && sub.Data1 == 80 && sub.Data2 == 0) {
			c.rank = 4;
		}
		cands.push_back(c);
	}

	auto releaseCands = [&]() {
		for (Cand& c : cands) {
			if (c.type) {
				c.type->Release();
				c.type = nullptr;
			}
		}
	};

	if (cands.empty()) {
		err = saw.empty() ? "MF: no usable format" : "MF: no usable format (native " + saw + ")";
		return kPixUnknown;
	}

	const int wantW = preferW > 0 ? preferW : cands.front().w;
	const int wantH = preferH > 0 ? preferH : cands.front().h;
	std::sort(cands.begin(), cands.end(), [&](const Cand& a, const Cand& b) {
		const long long ca =
			std::llabs(static_cast<long long>(a.w) * a.h - static_cast<long long>(wantW) * wantH);
		const long long cb =
			std::llabs(static_cast<long long>(b.w) * b.h - static_cast<long long>(wantW) * wantH);
		if (ca != cb) {
			return ca < cb;
		}
		// Uncompressed before MJPG at the same size: the RGB32 converter stalls on
		// some UVC devices (RealSense) even when SetCurrentMediaType returns S_OK.
		if (a.rank != b.rank) {
			return a.rank < b.rank;
		}
		return a.fps > b.fps;
	});

	auto trySet = [&](IMFMediaType* out) {
		const HRESULT hr = reader->SetCurrentMediaType(
			static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, out);
		out->Release();
		return SUCCEEDED(hr);
	};
	auto setOutput = [&](const Cand& c, const GUID& subtype) {
		IMFMediaType* copied = nullptr;
		if (SUCCEEDED(MFCreateMediaType(&copied)) && copied &&
			SUCCEEDED(c.type->CopyAllItems(copied))) {
			copied->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
			copied->SetGUID(MF_MT_SUBTYPE, subtype);
			// Native stride describes the source layout; leaving it on a converted type
			// makes the reader reject the type or hand back short buffers.
			if (!IsEqualGUID(subtype, c.subtype)) {
				copied->DeleteItem(MF_MT_DEFAULT_STRIDE);
			}
			if (trySet(copied)) {
				return true;
			}
		} else if (copied) {
			copied->Release();
		}
		// CopyAllItems keeps source-only attributes some drivers reject on output.
		IMFMediaType* minimal = nullptr;
		if (FAILED(MFCreateMediaType(&minimal)) || !minimal) {
			return false;
		}
		minimal->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
		minimal->SetGUID(MF_MT_SUBTYPE, subtype);
		MFSetAttributeSize(minimal, MF_MT_FRAME_SIZE, static_cast<UINT32>(c.w),
						   static_cast<UINT32>(c.h));
		UINT32 num = 0, den = 0;
		if (SUCCEEDED(MFGetAttributeRatio(c.type, MF_MT_FRAME_RATE, &num, &den)) && den > 0) {
			MFSetAttributeRatio(minimal, MF_MT_FRAME_RATE, num, den);
		}
		return trySet(minimal);
	};

	int chosen = kPixUnknown;
	const size_t limit = std::min<size_t>(cands.size(), 16);
	for (size_t i = 0; i < limit && chosen == kPixUnknown; ++i) {
		const Cand& c = cands[i];
		// Native subtype only. Converting MJPG to RGB32 returns S_OK and then
		// never delivers a sample on RealSense color and other UVC cameras.
		if (setOutput(c, c.subtype)) {
			chosen = c.pix;
		}
		if (chosen != kPixUnknown) {
			spdlog::info("[WebcamCapture] media type {}x{} @{:.0f}fps {} (asked {}x{})", c.w, c.h,
						 c.fps, pixName(chosen), preferW, preferH);
		}
	}
	if (chosen == kPixUnknown) {
		err = "MF: format not accepted (native " + saw + ")";
	}
	releaseCands();
	return chosen;
}

struct MfDelivery {
	std::vector<uint8_t> raw;
	int w = 0;
	int h = 0;
	int stride = 0;
	int pix = 0;
	bool bottomUp = false;
	bool hasFormat = false;
};

/**
 * @brief Async source-reader callback.
 * @details Synchronous ReadSample never returns on some UVC drivers, and joining that
 * thread is the hang when the deck is ejected. Samples arrive here. The next ReadSample
 * is issued by the capture thread, not from this callback: doing it here re-enters the
 * source reader and freezes the thread that opened the camera.
 */
struct MfPump : public IMFSourceReaderCallback {
	std::atomic<long> refs{1};
	std::atomic<int> inflight{0};
	std::atomic<bool> stop{false};
	/// One async ReadSample is in flight. The capture thread issues the next one
	/// after this callback returns. Issuing it here re-enters the source reader
	/// and, when the reader was created on the UI thread, freezes the app.
	bool readOutstanding = false;
	std::mutex mu;
	std::condition_variable cv;
	IMFSourceReader* reader = nullptr;
	std::string deviceLabel;
	std::string portHint;
	MfDelivery pending;
	bool fresh = false;
	bool failed = false;
	std::string error;

	STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
		if (!ppv) {
			return E_POINTER;
		}
		if (riid == IID_IUnknown || riid == IID_IMFSourceReaderCallback) {
			*ppv = static_cast<IMFSourceReaderCallback*>(this);
			AddRef();
			return S_OK;
		}
		*ppv = nullptr;
		return E_NOINTERFACE;
	}
	STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(refs.fetch_add(1) + 1); }
	STDMETHODIMP_(ULONG) Release() override {
		const long left = refs.fetch_sub(1) - 1;
		if (left == 0) {
			delete this;
		}
		return static_cast<ULONG>(left);
	}

	STDMETHODIMP OnFlush(DWORD) override {
		cv.notify_all();
		return S_OK;
	}
	STDMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }

	STDMETHODIMP OnReadSample(HRESULT hr, DWORD, DWORD flags, LONGLONG,
							  IMFSample* sample) override {
		inflight.fetch_add(1);
		if (stop.load()) {
			inflight.fetch_sub(1);
			{
				std::lock_guard<std::mutex> lock(mu);
				readOutstanding = false;
			}
			cv.notify_all();
			return S_OK;
		}

		MfDelivery got;
		std::string err;
		bool fatal = false;
		if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
			fatal = true;
			err = explainReadFailure(FAILED(hr) ? hr : E_FAIL, deviceLabel, portHint);
		}
		// Format was latched before the first ReadSample. Asking the reader for it again
		// from this callback deadlocks the source reader.
		if (!fatal && sample) {
			IMFMediaBuffer* buffer = nullptr;
			if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)) && buffer) {
				BYTE* data = nullptr;
				DWORD maxLen = 0;
				DWORD curLen = 0;
				if (SUCCEEDED(buffer->Lock(&data, &maxLen, &curLen)) && data && curLen > 0) {
					got.raw.assign(data, data + curLen);
					buffer->Unlock();
				}
				buffer->Release();
			}
		}

		{
			std::lock_guard<std::mutex> lock(mu);
			readOutstanding = false;
			if (stop.load()) {
				fatal = true;
			}
			if (fatal) {
				failed = true;
				if (error.empty()) {
					error = err.empty() ? "MF: ReadSample failed" : err;
				}
			} else if (!got.raw.empty()) {
				pending = std::move(got);
				fresh = true;
			}
		}
		inflight.fetch_sub(1);
		cv.notify_all();
		return S_OK;
	}

	/// @brief Ask for the next sample. No-op when one read is already in flight.
	void issueRead() {
		IMFSourceReader* r = nullptr;
		{
			std::lock_guard<std::mutex> lock(mu);
			if (stop.load() || failed || readOutstanding || !reader) {
				return;
			}
			readOutstanding = true;
			r = reader;
			r->AddRef();
		}
		const HRESULT hr =
			r->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr,
						  nullptr, nullptr, nullptr);
		r->Release();
		if (FAILED(hr)) {
			std::lock_guard<std::mutex> lock(mu);
			readOutstanding = false;
			if (!failed) {
				failed = true;
				error = explainReadFailure(hr, deviceLabel, portHint);
			}
			cv.notify_all();
		}
	}
};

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
	m_mfListed = true;
	if (deviceIndex < 0 || deviceIndex >= static_cast<int>(count)) {
		m_error = "MF: device index out of range";
		releaseMfDevices(devices, count);
		return false;
	}

	WCHAR* friendly = nullptr;
	UINT32 friendlyLen = 0;
	if (SUCCEEDED(devices[deviceIndex]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME,
														   &friendly, &friendlyLen)) &&
		friendly) {
		m_deviceLabel = wideToUtf8(friendly);
		CoTaskMemFree(friendly);
	}
	WCHAR* link = nullptr;
	UINT32 linkLen = 0;
	if (SUCCEEDED(devices[deviceIndex]->GetAllocatedString(
			MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &linkLen)) &&
		link) {
		m_portHint = usbPortHint(link);
		CoTaskMemFree(link);
	}
	m_skipVfw = m_deviceLabel.find("RealSense") != std::string::npos;

	IMFMediaSource* source = nullptr;
	HRESULT hr = devices[deviceIndex]->ActivateObject(IID_PPV_ARGS(&source));
	releaseMfDevices(devices, count);
	if (FAILED(hr) || !source) {
		m_error = "MF: ActivateObject failed";
		return false;
	}

	auto* pump = new MfPump();
	pump->deviceLabel = m_deviceLabel;
	pump->portHint = m_portHint;

	IMFAttributes* readerAttr = nullptr;
	MFCreateAttributes(&readerAttr, 4);
	if (readerAttr) {
		// The video processor (and color converters) accept a native type and then
		// never deliver a sample on RealSense, which is why those stay off. Hardware
		// transforms cannot be combined with disabled converters: the create call
		// returns E_INVALIDARG and the camera never opens (BisonCam, NB Pro). MJPEG
		// is decoded from the sample instead.
		readerAttr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, FALSE);
		readerAttr->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, TRUE);
		readerAttr->SetUINT32(MF_LOW_LATENCY, TRUE);
		readerAttr->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, pump);
	}

	IMFSourceReader* reader = nullptr;
	hr = MFCreateSourceReaderFromMediaSource(source, readerAttr, &reader);
	if (readerAttr) {
		readerAttr->Release();
	}
	auto failOpen = [&](const std::string& msg) {
		m_error = msg;
		pump->stop.store(true);
		{
			std::lock_guard<std::mutex> lock(pump->mu);
			pump->reader = nullptr;
		}
		if (source) {
			source->Shutdown();
		}
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
		while (pump->inflight.load() > 0 && std::chrono::steady_clock::now() < deadline) {
			std::unique_lock<std::mutex> lock(pump->mu);
			pump->cv.wait_for(lock, std::chrono::milliseconds(50),
							  [&] { return pump->inflight.load() == 0; });
		}
		if (reader) {
			reader->Release();
			reader = nullptr;
		}
		if (source) {
			source->Release();
			source = nullptr;
		}
		pump->Release();
		m_mfReader = nullptr;
		m_mfSource = nullptr;
		m_mfPump = nullptr;
		m_useMf = false;
		return false;
	};
	if (FAILED(hr) || !reader) {
		char buf[80];
		std::snprintf(buf, sizeof(buf), "MF: create source reader failed 0x%08x",
					  static_cast<unsigned>(hr));
		return failOpen(buf);
	}

	reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
	reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);

	std::string fmtErr;
	m_mfPix = configureReaderOutput(reader, preferW, preferH, fmtErr);
	if (m_mfPix == kPixUnknown) {
		return failOpen(fmtErr.empty() ? "MF: color format not accepted" : fmtErr);
	}

	IMFMediaType* cur = nullptr;
	hr = reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &cur);
	if (FAILED(hr) || !cur) {
		return failOpen("MF: GetCurrentMediaType failed");
	}
	UINT32 mw = 0, mh = 0;
	MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &mw, &mh);
	cur->Release();
	if (mw == 0 || mh == 0) {
		return failOpen("MF: invalid frame size");
	}

	m_mfReader = reader;
	m_mfSource = source;
	m_mfPump = pump;
	m_useMf = true;
	if (!refreshMfFormat()) {
		m_mfReader = nullptr;
		m_mfSource = nullptr;
		m_mfPump = nullptr;
		m_useMf = false;
		return failOpen("MF: could not read frame layout");
	}
	pump->reader = reader;
	// The capture thread issues ReadSample. Doing it here runs it on the UI thread,
	// and the callback used to re-issue it while the source reader lock was held.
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
	GUID sub{};
	const bool subOk = SUCCEEDED(cur->GetGUID(MF_MT_SUBTYPE, &sub));
	UINT32 strideU = 0;
	const bool strided = SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideU));
	cur->Release();
	if (!sized || mw == 0 || mh == 0) {
		return false;
	}
	m_w = static_cast<int>(mw);
	m_h = static_cast<int>(mh);
	if (subOk) {
		const int pix = pixFromSubtype(sub);
		if (pix != kPixUnknown) {
			m_mfPix = pix;
		}
	}
	const int fallback = defaultStrideFor(m_mfPix, m_w);
	m_mfStride = strided ? static_cast<int>(static_cast<INT32>(strideU)) : fallback;
	m_mfBottomUp = m_mfStride < 0;
	return true;
}

void WebcamCapture::closeMf() {
	auto* pump = static_cast<MfPump*>(m_mfPump);
	auto* reader = static_cast<IMFSourceReader*>(m_mfReader);
	auto* source = static_cast<IMFMediaSource*>(m_mfSource);
	if (pump) {
		pump->stop.store(true);
		{
			std::lock_guard<std::mutex> lock(pump->mu);
			pump->reader = nullptr;
		}
		pump->cv.notify_all();
	}
	// Flush waits until the outstanding ReadSample's callback has returned. inflight is
	// only non-zero while that callback is on the stack, so releasing first frees the
	// reader underneath it — the crash when the generator's size changes.
	if (reader) {
		reader->Flush(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS));
	}
	if (pump) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
		while (pump->inflight.load() > 0 && std::chrono::steady_clock::now() < deadline) {
			std::unique_lock<std::mutex> lock(pump->mu);
			pump->cv.wait_for(lock, std::chrono::milliseconds(50),
							  [&] { return pump->inflight.load() == 0; });
		}
	}
	if (source) {
		source->Shutdown();
	}
	if (reader) {
		reader->Release();
	}
	if (source) {
		source->Release();
	}
	if (pump) {
		pump->Release();
	}
	m_mfReader = nullptr;
	m_mfSource = nullptr;
	m_mfPump = nullptr;
	m_useMf = false;
	m_mfStride = 0;
	m_mfBottomUp = false;
	m_mfPix = kPixUnknown;
	m_skipVfw = false;
	m_deviceLabel.clear();
	m_portHint.clear();
}

bool WebcamCapture::grabMf(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout) {
	auto* pump = static_cast<MfPump*>(m_mfPump);
	layout = FrameLayout::Rgba;
	if (!pump) {
		return false;
	}
	pump->issueRead();

	MfDelivery got;
	{
		std::unique_lock<std::mutex> lock(pump->mu);
		pump->cv.wait_for(lock, std::chrono::milliseconds(250), [&] {
			return pump->fresh || pump->failed || pump->stop.load() || !pump->readOutstanding;
		});
		if (pump->failed) {
			m_error = pump->error.empty() ? explainReadFailure(E_FAIL, m_deviceLabel, m_portHint)
										  : pump->error;
			m_mfReadFailed.store(true);
			return false;
		}
		if (!pump->fresh) {
			return false;
		}
		got = std::move(pump->pending);
		pump->fresh = false;
	}
	// Next sample while this one is decoded. Not from the callback: that re-enters
	// the source reader and stalls the thread that opened the camera.
	pump->issueRead();
	if (got.hasFormat) {
		if (got.w > 0 && got.h > 0) {
			m_w = got.w;
			m_h = got.h;
		}
		if (got.pix != 0) {
			m_mfPix = got.pix;
		}
		if (got.stride != 0) {
			m_mfStride = got.stride;
			m_mfBottomUp = got.bottomUp;
		}
	}

	std::vector<uint8_t> owned = std::move(got.raw);
	BYTE* data = owned.data();
	const DWORD curLen = static_cast<DWORD>(owned.size());
	if (!data || curLen == 0) {
		m_error = "MF: empty sample";
		return false;
	}

	const int mw = m_w;
	const int mh = m_h;
	if (mw <= 0 || mh <= 0) {
		m_error = "MF: invalid frame size";
		return false;
	}

	// MJPG samples are a JPEG blob, not a bitmap. A leading FFD8 also catches a reader
	// that claimed RGB32 but handed the native compressed frame through.
	const bool jpegMagic = curLen >= 2 && data[0] == 0xFF && data[1] == 0xD8;
	if (m_mfPix == kPixMjpg || jpegMagic) {
		int jw = 0, jh = 0, comp = 0;
		unsigned char* decoded =
			stbi_load_from_memory(data, static_cast<int>(curLen), &jw, &jh, &comp, 4);
		if (!decoded || jw <= 0 || jh <= 0) {
			if (decoded) {
				stbi_image_free(decoded);
			}
			m_error = "MF: MJPEG decode failed";
			return false;
		}
		pixels.assign(decoded, decoded + static_cast<size_t>(jw) * static_cast<size_t>(jh) * 4u);
		stbi_image_free(decoded);
		w = jw;
		h = jh;
		m_w = jw;
		m_h = jh;
		layout = FrameLayout::Rgba;
		return true;
	}

	int stride = m_mfStride != 0 ? m_mfStride : defaultStrideFor(m_mfPix, mw);
	const bool bottomUp = m_mfBottomUp || stride < 0;
	const int absStride = stride < 0 ? -stride : stride;

	auto releaseFail = [&](const char* msg) {
		m_error = msg;
		return false;
	};
	auto emit = [&](FrameLayout lay, int dstStride, size_t needed) -> bool {
		if (curLen < needed || absStride <= 0) {
			return releaseFail("MF: short frame buffer");
		}
		copyTight(data, mw, mh, absStride, dstStride, bottomUp, pixels);
		w = mw;
		h = mh;
		layout = lay;
		return !pixels.empty();
	};

	// A reader that accepted RGB32 can still hand back the native packed frame.
	const size_t tightRgb = static_cast<size_t>(mw) * static_cast<size_t>(mh) * 4u;
	const size_t tightYuy = static_cast<size_t>(mw) * static_cast<size_t>(mh) * 2u;
	const size_t tightNv = tightYuy + tightYuy / 2u;
	int pix = m_mfPix;
	if (pix == kPixRgb32 && curLen < tightRgb && curLen >= tightYuy) {
		pix = kPixYuy2;
	} else if (pix == kPixRgb32 && curLen < tightRgb && curLen >= tightNv) {
		pix = kPixNv12;
	}

	if (pix == kPixNv12) {
		const int yStride = absStride > 0 ? absStride : mw;
		const size_t needed = static_cast<size_t>(yStride) * static_cast<size_t>(mh) * 3u / 2u;
		if (curLen < needed) {
			return releaseFail("MF: short NV12 frame");
		}
		if (yStride == mw && !bottomUp) {
			pixels.assign(data, data + needed);
		} else {
			pixels.resize(static_cast<size_t>(mw) * static_cast<size_t>(mh) * 3u / 2u);
			for (int y = 0; y < mh; ++y) {
				std::memcpy(pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(mw),
							data + static_cast<size_t>(y) * static_cast<size_t>(yStride),
							static_cast<size_t>(mw));
			}
			const uint8_t* uv = data + static_cast<size_t>(yStride) * static_cast<size_t>(mh);
			uint8_t* dst = pixels.data() + static_cast<size_t>(mw) * static_cast<size_t>(mh);
			for (int y = 0; y < mh / 2; ++y) {
				std::memcpy(dst + static_cast<size_t>(y) * static_cast<size_t>(mw),
							uv + static_cast<size_t>(y) * static_cast<size_t>(yStride),
							static_cast<size_t>(mw));
			}
		}
		w = mw;
		h = mh;
		layout = FrameLayout::Nv12;
		return true;
	}
	if (pix == kPixYuy2) {
		return emit(FrameLayout::Yuy2, mw * 2,
					static_cast<size_t>(absStride) * static_cast<size_t>(mh));
	}
	if (pix == kPixDepth16) {
		return emit(FrameLayout::Depth16, mw * 2,
					static_cast<size_t>(absStride) * static_cast<size_t>(mh));
	}
	if (pix == kPixGray8) {
		return emit(FrameLayout::Gray8, mw,
					static_cast<size_t>(absStride) * static_cast<size_t>(mh));
	}
	if (pix == kPixRgb24) {
		return emit(FrameLayout::Bgr24, mw * 3,
					static_cast<size_t>(absStride) * static_cast<size_t>(mh));
	}
	return emit(FrameLayout::Bgra, mw * 4,
				static_cast<size_t>(absStride) * static_cast<size_t>(mh));
}

bool WebcamCapture::openVfw(int deviceIndex, int preferW, int preferH) {
	auto* st = new WinCapState();
	InitializeCriticalSection(&st->cs);
	const int wantW = preferW > 0 ? preferW : 640;
	const int wantH = preferH > 0 ? preferH : 480;
	st->w = wantW;
	st->h = wantH;

	// Off-screen and menu-less. A visible AVICap window is the old Windows "Video
	// Source" popup, which is not part of this app.
	HWND hwnd = capCreateCaptureWindowA("rigPixelWebcam", WS_POPUP, -32000, -32000, st->w, st->h,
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
	if (HMENU menu = GetMenu(hwnd)) {
		SetMenu(hwnd, nullptr);
		DestroyMenu(menu);
	}
	ShowWindow(hwnd, SW_HIDE);
	capSetCallbackOnFrame(hwnd, frameCallback);
	capPreviewRate(hwnd, 33);
	capPreview(hwnd, TRUE);
	ShowWindow(hwnd, SW_HIDE);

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

bool WebcamCapture::grabVfw(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout) {
	layout = FrameLayout::Rgba;
	if (!m_capData || !m_hwnd) {
		return false;
	}
	capGrabFrameNoStop(static_cast<HWND>(m_hwnd));
	auto* st = static_cast<WinCapState*>(m_capData);
	EnterCriticalSection(&st->cs);
	if (!st->ready || st->bytes.empty()) {
		if (!st->convertError.empty()) {
			m_error = st->convertError;
		}
		LeaveCriticalSection(&st->cs);
		return false;
	}
	pixels.swap(st->bytes);
	layout = st->layout;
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
	m_mfListed = false;
	if (openMf(deviceIndex, preferW, preferH)) {
		return true;
	}
	// capDriverConnect on a RealSense depth node does not return. For every other
	// Media Foundation device the VFW index is a different list: driver 0 is the
	// "Microsoft WDM Image Capture" mapper, and connecting it opens the Windows
	// Video Source dialog.
	if (m_skipVfw || m_mfListed) {
		spdlog::warn("[WebcamCapture] MF open failed ({})", m_error);
		return false;
	}
	spdlog::warn("[WebcamCapture] MF open failed ({}) - trying VFW", m_error);
	const std::string mfErr = m_error;
	if (openVfw(deviceIndex, preferW, preferH)) {
		return true;
	}
	m_error = mfErr + "; VFW: " + m_error;
	return false;
}

void WebcamCapture::closeBackend() {
	closeMf();
	closeVfw();
}

bool WebcamCapture::grabBlocking(std::vector<uint8_t>& pixels, int& w, int& h,
								 FrameLayout& layout) {
	layout = FrameLayout::Rgba;
	return m_useMf ? grabMf(pixels, w, h, layout) : grabVfw(pixels, w, h, layout);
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
	const unsigned caps = cap.device_caps ? cap.device_caps : cap.capabilities;
	const bool capture = (caps & V4L2_CAP_VIDEO_CAPTURE) != 0;
	const bool streaming = (caps & V4L2_CAP_STREAMING) != 0;
	return capture && streaming;
}

const char* v4lPixName(uint32_t pix) {
	switch (pix) {
	case V4L2_PIX_FMT_MJPEG:
		return "MJPEG";
	case V4L2_PIX_FMT_JPEG:
		return "JPEG";
	case V4L2_PIX_FMT_YUYV:
		return "YUYV";
	case V4L2_PIX_FMT_RGB24:
		return "RGB24";
	default:
		return "raw";
	}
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
			if (errno == EACCES || errno == EPERM) {
				static bool warned[64]{};
				if (i >= 0 && i < 64 && !warned[i]) {
					warned[i] = true;
					spdlog::warn("[WebcamCapture] {} permission denied (add user to 'video' group)",
								 path);
				}
			}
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
		}
		// Keep card name stable across /dev/videoN reshuffles; only suffix
		// the path when two USB cams report the same name.
		for (const auto& existing : out) {
			if (existing.name == d.name) {
				d.name += " (" + path + ")";
				break;
			}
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
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	// Cheap USB webcams on Pi often only speak MJPEG; YUYV/RGB24 second.
	const uint32_t kTry[] = {V4L2_PIX_FMT_MJPEG, V4L2_PIX_FMT_JPEG, V4L2_PIX_FMT_YUYV,
							 V4L2_PIX_FMT_RGB24};
	bool set = false;
	for (uint32_t pix : kTry) {
		fmt.fmt.pix.pixelformat = pix;
		if (xioctl(m_fd, VIDIOC_S_FMT, &fmt) == 0 &&
			(fmt.fmt.pix.pixelformat == pix || fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_MJPEG ||
			 fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_JPEG ||
			 fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_YUYV ||
			 fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_RGB24)) {
			set = true;
			break;
		}
	}
	if (!set) {
		m_error = "VIDIOC_S_FMT failed (need MJPEG, YUYV or RGB24)";
		close();
		return false;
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
	spdlog::info("[WebcamCapture] opened {} ({}x{} {}) via V4L2", path, m_w, m_h,
				 v4lPixName(m_pixFmt));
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

bool WebcamCapture::grabBlocking(std::vector<uint8_t>& pixels, int& w, int& h,
								 FrameLayout& layout) {
	layout = FrameLayout::Rgba;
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
	const int nbytes = static_cast<int>(buf.bytesused ? buf.bytesused : bufs[buf.index].length);
	if (m_pixFmt == V4L2_PIX_FMT_MJPEG || m_pixFmt == V4L2_PIX_FMT_JPEG) {
		int jw = 0, jh = 0, comp = 0;
		unsigned char* decoded = stbi_load_from_memory(src, nbytes, &jw, &jh, &comp, 4);
		xioctl(m_fd, VIDIOC_QBUF, &buf);
		if (!decoded || jw <= 0 || jh <= 0) {
			if (decoded) {
				stbi_image_free(decoded);
			}
			m_error = "MJPEG decode failed";
			return false;
		}
		pixels.assign(decoded, decoded + static_cast<size_t>(jw * jh * 4));
		stbi_image_free(decoded);
		w = jw;
		h = jh;
		m_w = jw;
		m_h = jh;
		return true;
	}
	const bool rgb24 = m_pixFmt == V4L2_PIX_FMT_RGB24;
	const size_t need = static_cast<size_t>(m_w) * static_cast<size_t>(m_h) * (rgb24 ? 3u : 2u);
	if (nbytes < 0 || static_cast<size_t>(nbytes) < need) {
		xioctl(m_fd, VIDIOC_QBUF, &buf);
		m_error = "V4L2: short frame buffer";
		return false;
	}
	pixels.assign(src, src + need);
	layout = rgb24 ? FrameLayout::Rgb24 : FrameLayout::Yuy2;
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
	m_grabErrorLogged = false;
	m_backendName = "";
	if (!openBackend(deviceIndex, preferW, preferH)) {
		return false;
	}
	startCapture();
	// Callers size their canvas from the first frame, so give the device a moment.
	// A RealSense on a USB 2 link often never calls back at all; don't sit on that for 2s.
	int waitMs = 2000;
#ifdef _WIN32
	const bool usb2RealSense = m_deviceLabel.find("RealSense") != std::string::npos &&
							   m_portHint.find("USB 2") != std::string::npos;
	if (usb2RealSense) {
		waitMs = 400;
	}
#else
	const bool usb2RealSense = false;
#endif
	if (waitForFirstFrame(waitMs)) {
		return true;
	}
#ifdef _WIN32
	const bool colorRealSense = m_deviceLabel.find("RealSense") != std::string::npos &&
								m_deviceLabel.find("Depth") == std::string::npos;
	const bool oversized = preferW > 960 || preferH > 540;
	if (colorRealSense && oversized && m_error.empty() && !m_mfReadFailed.load()) {
		spdlog::warn("[WebcamCapture] {} sent no frame at {}x{}, retrying 640x480", m_deviceLabel,
					 preferW, preferH);
		stopCapture();
		closeBackend();
		m_open = false;
		m_mfReadFailed.store(false);
		m_error.clear();
		if (openBackend(deviceIndex, 640, 480)) {
			startCapture();
			if (waitForFirstFrame(1000)) {
				return true;
			}
		}
	}
	if (m_error.empty() && usb2RealSense) {
		m_error = explainReadFailure(static_cast<HRESULT>(0x8007001f), m_deviceLabel, m_portHint);
		m_mfReadFailed.store(true);
		m_frameCv.notify_all();
	} else if (m_error.empty()) {
		spdlog::warn("[WebcamCapture] no frames yet from {} ({} {}x{})", m_deviceLabel,
					 pixName(m_mfPix), m_w, m_h);
	}
#else
	(void)usb2RealSense;
#endif
	return true;
}

void WebcamCapture::close() {
	stopCapture();
	closeBackend();
	{
		std::lock_guard<std::mutex> lock(m_frameMutex);
		m_latest.clear();
		m_latestW = m_latestH = 0;
		m_latestLayout = FrameLayout::Rgba;
		m_freshFrame = false;
		m_everFrame = false;
	}
	m_open = false;
	m_w = m_h = 0;
	m_backendName = "";
	m_grabErrorLogged = false;
	m_mfReadFailed.store(false);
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
		FrameLayout layout = FrameLayout::Rgba;
		// A device that already rejected streaming must not be touched again. Another
		// ReadSample is what turns "no frames" into a hang on eject.
		if (m_mfReadFailed.load()) {
			if (!m_grabErrorLogged && !m_error.empty()) {
				spdlog::warn("[WebcamCapture] grab failed: {}", m_error);
				m_grabErrorLogged = true;
				m_frameCv.notify_all();
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			continue;
		}
		if (!grabBlocking(scratch, w, h, layout) || w <= 0 || h <= 0) {
			// One line per open. A camera that rejects every sample must not flood the log
			// from this loop (it runs for the whole time the device is held).
			if (!m_grabErrorLogged && !m_error.empty()) {
				spdlog::warn("[WebcamCapture] grab failed: {}", m_error);
				m_grabErrorLogged = true;
				m_frameCv.notify_all();
			}
			// Non-blocking backends (V4L2) report "nothing yet" immediately; don't spin.
			std::this_thread::sleep_for(std::chrono::milliseconds(m_mfReadFailed.load() ? 200 : 2));
			continue;
		}
		{
			std::lock_guard<std::mutex> lock(m_frameMutex);
			// Swap rather than copy: the consumer's retired buffer becomes our scratch.
			m_latest.swap(scratch);
			m_latestW = w;
			m_latestH = h;
			m_latestLayout = layout;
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
							  [this] { return m_everFrame || m_mfReadFailed.load(); });
}

bool WebcamCapture::grab(std::vector<uint8_t>& pixels, int& w, int& h, FrameLayout& layout) {
	layout = FrameLayout::Rgba;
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
	layout = m_latestLayout;
	m_w = w;
	m_h = h;
	m_freshFrame = false;
	return true;
}

bool WebcamCapture::grab(std::vector<uint8_t>& rgba, int& w, int& h) {
	FrameLayout layout = FrameLayout::Rgba;
	if (!grab(rgba, w, h, layout)) {
		return false;
	}
	if (layout == FrameLayout::Rgba) {
		return true;
	}
	std::vector<uint8_t> packed;
	packed.swap(rgba);
	return unpackLiveFrame(layout, packed.data(), packed.size(), w, h, rgba);
}

bool unpackLiveFrame(FrameLayout layout, const uint8_t* src, size_t srcBytes, int w, int h,
					 std::vector<uint8_t>& rgba) {
	if (!src || w <= 0 || h <= 0 || srcBytes == 0) {
		return false;
	}
	switch (layout) {
	case FrameLayout::Rgba:
		rgba.assign(src, src + srcBytes);
		return rgba.size() >= static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
	case FrameLayout::Bgra:
		bgra32ToRgba(src, w, h, w * 4, false, rgba);
		return !rgba.empty();
	case FrameLayout::Bgr24:
		bgr24ToRgba(src, w, h, w * 3, false, rgba);
		return !rgba.empty();
	case FrameLayout::Rgb24: {
		rgba.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
		for (int i = 0; i < w * h; ++i) {
			rgba[static_cast<size_t>(i) * 4u + 0] = src[static_cast<size_t>(i) * 3u + 0];
			rgba[static_cast<size_t>(i) * 4u + 1] = src[static_cast<size_t>(i) * 3u + 1];
			rgba[static_cast<size_t>(i) * 4u + 2] = src[static_cast<size_t>(i) * 3u + 2];
			rgba[static_cast<size_t>(i) * 4u + 3] = 255;
		}
		return true;
	}
	case FrameLayout::Yuy2:
		yuyvToRgba(src, w, h, w * 2, rgba);
		return !rgba.empty();
	case FrameLayout::Nv12:
		nv12ToRgba(src, w, h, w, rgba);
		return !rgba.empty();
	case FrameLayout::Depth16:
		if (srcBytes < static_cast<size_t>(w) * static_cast<size_t>(h) * 2u) {
			return false;
		}
		depth16ToRgba(src, w, h, rgba);
		return !rgba.empty();
	case FrameLayout::Gray8:
		if (srcBytes < static_cast<size_t>(w) * static_cast<size_t>(h)) {
			return false;
		}
		gray8ToRgba(src, w, h, rgba);
		return !rgba.empty();
	}
	return false;
}

} // namespace video
} // namespace rigkit
