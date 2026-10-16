#include "VideoFileIo.h"

#include "VideoDecoder.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <spdlog/spdlog.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace rigkit {
namespace video {
namespace {

std::string lowerExt(const std::string& path) {
	std::string ext = std::filesystem::path(path).extension().string();
	std::transform(ext.begin(), ext.end(), ext.begin(),
				   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return ext;
}

#if defined(_WIN32)

std::wstring widen(const std::string& u8) {
	if (u8.empty()) {
		return {};
	}
	const int n = MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), -1, nullptr, 0);
	if (n <= 1) {
		return {};
	}
	std::wstring w(static_cast<size_t>(n - 1), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), -1, w.data(), n);
	return w;
}

std::wstring quoteArg(const std::wstring& a) {
	if (a.find_first_of(L" \t\"") == std::wstring::npos) {
		return a;
	}
	std::wstring o = L"\"";
	for (wchar_t c : a) {
		if (c == L'"') {
			o += L"\\\"";
		} else {
			o += c;
		}
	}
	o += L'"';
	return o;
}

bool runTool(const std::string& exe, const std::vector<std::string>& args, std::string& err) {
	std::wstring cmd = quoteArg(widen(exe));
	for (const auto& a : args) {
		cmd += L' ';
		cmd += quoteArg(widen(a));
	}
	std::vector<wchar_t> buf(cmd.begin(), cmd.end());
	buf.push_back(L'\0');

	SECURITY_ATTRIBUTES sa{};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;
	HANDLE errRead = nullptr;
	HANDLE errWrite = nullptr;
	if (!CreatePipe(&errRead, &errWrite, &sa, 0)) {
		err = "CreatePipe failed";
		return false;
	}
	SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

	STARTUPINFOW si{};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	si.hStdOutput = errWrite;
	si.hStdError = errWrite;

	PROCESS_INFORMATION pi{};
	const BOOL ok = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
								   nullptr, nullptr, &si, &pi);
	CloseHandle(errWrite);
	if (!ok) {
		CloseHandle(errRead);
		err = "could not start " + exe;
		return false;
	}
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);

	char chunk[512];
	DWORD n = 0;
	std::string captured;
	while (ReadFile(errRead, chunk, sizeof(chunk), &n, nullptr) && n > 0) {
		captured.append(chunk, chunk + n);
	}
	CloseHandle(errRead);
	if (code != 0) {
		err = captured.empty() ? (exe + " failed") : captured;
		return false;
	}
	return true;
}

bool runToolStdin(const std::string& exe, const std::vector<std::string>& args,
				  const std::function<bool(const std::function<bool(const void*, size_t)>&)>& feed,
				  std::string& err) {
	std::wstring cmd = quoteArg(widen(exe));
	for (const auto& a : args) {
		cmd += L' ';
		cmd += quoteArg(widen(a));
	}
	std::vector<wchar_t> buf(cmd.begin(), cmd.end());
	buf.push_back(L'\0');

	SECURITY_ATTRIBUTES sa{};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;
	HANDLE inRead = nullptr;
	HANDLE inWrite = nullptr;
	HANDLE errRead = nullptr;
	HANDLE errWrite = nullptr;
	if (!CreatePipe(&inRead, &inWrite, &sa, 1u << 20) || !CreatePipe(&errRead, &errWrite, &sa, 0)) {
		if (inRead) {
			CloseHandle(inRead);
		}
		if (inWrite) {
			CloseHandle(inWrite);
		}
		err = "CreatePipe failed";
		return false;
	}
	SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

	STARTUPINFOW si{};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	si.hStdInput = inRead;
	si.hStdOutput = errWrite;
	si.hStdError = errWrite;

	PROCESS_INFORMATION pi{};
	const BOOL ok = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
								   nullptr, nullptr, &si, &pi);
	CloseHandle(inRead);
	CloseHandle(errWrite);
	if (!ok) {
		CloseHandle(inWrite);
		CloseHandle(errRead);
		err = "could not start " + exe;
		return false;
	}

	auto writeBytes = [&](const void* data, size_t n) -> bool {
		const char* p = static_cast<const char*>(data);
		size_t left = n;
		while (left > 0) {
			DWORD wrote = 0;
			const DWORD chunk = static_cast<DWORD>(std::min(left, static_cast<size_t>(1u << 20)));
			if (!WriteFile(inWrite, p, chunk, &wrote, nullptr) || wrote == 0) {
				return false;
			}
			p += wrote;
			left -= wrote;
		}
		return true;
	};
	const bool fed = feed ? feed(writeBytes) : true;
	CloseHandle(inWrite);
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);

	char chunk[512];
	DWORD n = 0;
	std::string captured;
	while (ReadFile(errRead, chunk, sizeof(chunk), &n, nullptr) && n > 0) {
		captured.append(chunk, chunk + n);
	}
	CloseHandle(errRead);
	if (!fed) {
		err = captured.empty() ? "stdin write failed" : captured;
		return false;
	}
	if (code != 0) {
		err = captured.empty() ? (exe + " failed") : captured;
		return false;
	}
	return true;
}

#else

bool runTool(const std::string& exe, const std::vector<std::string>& args, std::string& err) {
	int pipefd[2];
	if (pipe(pipefd) != 0) {
		err = "pipe failed";
		return false;
	}
	const pid_t pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		err = "fork failed";
		return false;
	}
	if (pid == 0) {
		close(pipefd[0]);
		dup2(pipefd[1], STDERR_FILENO);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		std::vector<char*> argv;
		argv.push_back(const_cast<char*>(exe.c_str()));
		for (const auto& a : args) {
			argv.push_back(const_cast<char*>(a.c_str()));
		}
		argv.push_back(nullptr);
		execvp(exe.c_str(), argv.data());
		_exit(127);
	}
	close(pipefd[1]);
	char chunk[512];
	std::string captured;
	ssize_t n = 0;
	while ((n = read(pipefd[0], chunk, sizeof(chunk))) > 0) {
		captured.append(chunk, chunk + n);
	}
	close(pipefd[0]);
	int status = 0;
	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		err = captured.empty() ? (exe + " failed") : captured;
		return false;
	}
	return true;
}

bool runToolStdin(const std::string& exe, const std::vector<std::string>& args,
				  const std::function<bool(const std::function<bool(const void*, size_t)>&)>& feed,
				  std::string& err) {
	int inPipe[2];
	int errPipe[2];
	if (pipe(inPipe) != 0 || pipe(errPipe) != 0) {
		err = "pipe failed";
		return false;
	}
	const pid_t pid = fork();
	if (pid < 0) {
		close(inPipe[0]);
		close(inPipe[1]);
		close(errPipe[0]);
		close(errPipe[1]);
		err = "fork failed";
		return false;
	}
	if (pid == 0) {
		close(inPipe[1]);
		close(errPipe[0]);
		dup2(inPipe[0], STDIN_FILENO);
		dup2(errPipe[1], STDERR_FILENO);
		dup2(errPipe[1], STDOUT_FILENO);
		close(inPipe[0]);
		close(errPipe[1]);
		std::vector<char*> argv;
		argv.push_back(const_cast<char*>(exe.c_str()));
		for (const auto& a : args) {
			argv.push_back(const_cast<char*>(a.c_str()));
		}
		argv.push_back(nullptr);
		execvp(exe.c_str(), argv.data());
		_exit(127);
	}
	close(inPipe[0]);
	close(errPipe[1]);
	auto writeBytes = [&](const void* data, size_t n) -> bool {
		const char* p = static_cast<const char*>(data);
		size_t left = n;
		while (left > 0) {
			const ssize_t wrote = write(inPipe[1], p, left);
			if (wrote <= 0) {
				return false;
			}
			p += static_cast<size_t>(wrote);
			left -= static_cast<size_t>(wrote);
		}
		return true;
	};
	const bool fed = feed ? feed(writeBytes) : true;
	close(inPipe[1]);
	char chunk[512];
	std::string captured;
	ssize_t n = 0;
	while ((n = read(errPipe[0], chunk, sizeof(chunk))) > 0) {
		captured.append(chunk, chunk + n);
	}
	close(errPipe[0]);
	int status = 0;
	waitpid(pid, &status, 0);
	if (!fed) {
		err = captured.empty() ? "stdin write failed" : captured;
		return false;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		err = captured.empty() ? (exe + " failed") : captured;
		return false;
	}
	return true;
}

#endif

void letterboxBgra(const std::uint8_t* src, int sw, int sh, std::uint8_t* dst, int dw, int dh) {
	std::memset(dst, 0, static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4u);
	if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) {
		return;
	}
	const double scale = std::min(static_cast<double>(dw) / static_cast<double>(sw),
								  static_cast<double>(dh) / static_cast<double>(sh));
	const int tw = std::max(1, static_cast<int>(std::lround(static_cast<double>(sw) * scale)));
	const int th = std::max(1, static_cast<int>(std::lround(static_cast<double>(sh) * scale)));
	const int ox = (dw - tw) / 2;
	const int oy = (dh - th) / 2;
	for (int y = 0; y < th; ++y) {
		const int sy = y * sh / th;
		for (int x = 0; x < tw; ++x) {
			const int sx = x * sw / tw;
			std::memcpy(dst + (static_cast<size_t>(oy + y) * static_cast<size_t>(dw) +
							   static_cast<size_t>(ox + x)) *
								  4u,
						src + (static_cast<size_t>(sy) * static_cast<size_t>(sw) +
							   static_cast<size_t>(sx)) *
								  4u,
						4);
		}
	}
}

} // namespace

bool isVideoPath(const std::string& path) {
	const std::string ext = lowerExt(path);
	return ext == ".mp4" || ext == ".mov" || ext == ".mkv" || ext == ".webm" || ext == ".m4v";
}

bool ffmpegAvailable() {
	static int cached = -1;
	if (cached >= 0) {
		return cached == 1;
	}
	std::string err;
	cached = runTool("ffmpeg", {"-hide_banner", "-version"}, err) ? 1 : 0;
	if (cached == 0) {
		spdlog::info("[rigVideo] ffmpeg/ffprobe not on PATH ({})", err);
	}
	return cached == 1;
}

bool probeVideo(const std::string& path, VideoInfo& out, std::string& error) {
	out = {};
	if (!videoDecodeAvailable()) {
		error = "no video decode backend";
		return false;
	}
	VideoDecoder dec;
	if (!dec.open(path)) {
		error = dec.lastError().empty() ? "could not open video" : dec.lastError();
		return false;
	}
	out.width = dec.width();
	out.height = dec.height();
	out.fps = dec.fps();
	out.durationSec = dec.duration();
	out.hasVideo = out.width > 0 && out.height > 0 && out.durationSec > 0.0;
	if (!out.hasVideo) {
		error = "no video stream";
		return false;
	}
	return true;
}

bool extractAudioWav(const std::string& videoPath, const std::string& wavPath, std::string& error) {
	if (!ffmpegAvailable()) {
		error = "ffmpeg not found";
		return false;
	}
	return runTool("ffmpeg",
				   {"-hide_banner", "-nostdin", "-y", "-i", videoPath, "-vn", "-ac", "2", "-ar",
					"48000", "-acodec", "pcm_s16le", wavPath},
				   error);
}

bool exportTrim(const std::string& videoPath, double inSec, double outSec, bool hasAudio,
				const std::string& dest, std::string& error) {
	if (!ffmpegAvailable()) {
		error = "ffmpeg not found";
		return false;
	}
	if (outSec <= inSec || dest.empty()) {
		error = "bad trim range";
		return false;
	}
	char inBuf[64];
	char outBuf[64];
	std::snprintf(inBuf, sizeof(inBuf), "%.6f", inSec);
	std::snprintf(outBuf, sizeof(outBuf), "%.6f", outSec);
	std::vector<std::string> args = {"-hide_banner", "-nostdin", "-y",		 "-i",	 videoPath,
									 "-ss",			 inBuf,		 "-to",		 outBuf, "-c:v",
									 "libx264",		 "-preset",	 "veryfast", "-crf", "18"};
	if (hasAudio) {
		args.insert(args.end(), {"-c:a", "aac"});
	} else {
		args.push_back("-an");
	}
	args.insert(args.end(), {"-movflags", "+faststart", dest});
	return runTool("ffmpeg", args, error);
}

bool makeFilmstrip(const std::string& path, int count, int thumbW, int thumbH,
				   std::vector<std::uint8_t>& bgra, int& w, int& h, VideoInfo& info,
				   std::string& error) {
	bgra.clear();
	w = h = 0;
	if (count < 1 || thumbW < 1 || thumbH < 1) {
		error = "bad filmstrip size";
		return false;
	}
	if (!probeVideo(path, info, error)) {
		return false;
	}
	VideoDecoder dec;
	if (!dec.open(path)) {
		error = dec.lastError();
		return false;
	}
	w = thumbW * count;
	h = thumbH;
	bgra.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
	const double dur = std::max(info.durationSec, 0.001);
	std::vector<std::uint8_t> frame;
	std::vector<std::uint8_t> thumb(static_cast<size_t>(thumbW) * static_cast<size_t>(thumbH) * 4u);
	for (int i = 0; i < count; ++i) {
		const double t = (static_cast<double>(i) + 0.5) * dur / static_cast<double>(count);
		int fw = 0;
		int fh = 0;
		FrameLayout layout = FrameLayout::Bgra;
		if (!dec.readAt(t, frame, fw, fh, layout) || fw < 1 || fh < 1) {
			continue;
		}
		letterboxBgra(frame.data(), fw, fh, thumb.data(), thumbW, thumbH);
		for (int y = 0; y < thumbH; ++y) {
			std::memcpy(bgra.data() + (static_cast<size_t>(y) * static_cast<size_t>(w) +
									   static_cast<size_t>(i) * static_cast<size_t>(thumbW)) *
										  4u,
						thumb.data() + static_cast<size_t>(y) * static_cast<size_t>(thumbW) * 4u,
						static_cast<size_t>(thumbW) * 4u);
		}
	}
	return true;
}

bool grabStill(const std::string& path, double timeSec, int maxW, int maxH,
			   std::vector<std::uint8_t>& bgra, int& w, int& h, std::string& error) {
	bgra.clear();
	w = h = 0;
	if (maxW < 1 || maxH < 1) {
		error = "bad still size";
		return false;
	}
	VideoDecoder dec;
	if (!dec.open(path)) {
		error = dec.lastError().empty() ? "could not open video" : dec.lastError();
		return false;
	}
	std::vector<std::uint8_t> frame;
	int fw = 0;
	int fh = 0;
	FrameLayout layout = FrameLayout::Bgra;
	if (!dec.readAt(timeSec, frame, fw, fh, layout) || fw < 1 || fh < 1) {
		error = "could not decode frame";
		return false;
	}
	w = maxW;
	h = maxH;
	bgra.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
	letterboxBgra(frame.data(), fw, fh, bgra.data(), w, h);
	return true;
}

bool writeTestClip(const std::string& dest, double durationSec, std::string& error) {
	if (!ffmpegAvailable()) {
		error = "ffmpeg not found";
		return false;
	}
	if (dest.empty() || durationSec <= 0.0) {
		error = "bad test clip";
		return false;
	}
	char dur[32];
	std::snprintf(dur, sizeof(dur), "%.3f", durationSec);
	const std::string video = std::string("testsrc=duration=") + dur + ":size=320x240:rate=24";
	const std::string audio = std::string("sine=frequency=440:duration=") + dur;
	return runTool("ffmpeg",
				   {"-hide_banner", "-nostdin", "-y", "-f", "lavfi", "-i", video, "-f", "lavfi",
					"-i", audio, "-c:v", "libx264", "-preset", "veryfast", "-c:a", "aac", dest},
				   error);
}

bool exportConcat(const std::vector<ConcatClip>& clips, int canvasW, int canvasH,
				  const std::string& dest, std::string& error) {
	if (!ffmpegAvailable()) {
		error = "ffmpeg not found";
		return false;
	}
	if (clips.empty() || dest.empty()) {
		error = "nothing to concat";
		return false;
	}
	int w = canvasW;
	int h = canvasH;
	if (w < 1 || h < 1) {
		for (const auto& c : clips) {
			VideoInfo info;
			std::string probeErr;
			if (probeVideo(c.path, info, probeErr) && info.width > 0 && info.height > 0) {
				w = std::max(w, info.width);
				h = std::max(h, info.height);
			}
		}
	}
	if (w < 1 || h < 1) {
		error = "could not probe canvas size";
		return false;
	}
	w += w % 2;
	h += h % 2;

	std::vector<std::string> args = {"-hide_banner", "-nostdin", "-y"};
	for (const auto& c : clips) {
		if (c.path.empty() || c.outSec <= c.inSec) {
			error = "bad concat range";
			return false;
		}
		args.push_back("-i");
		args.push_back(c.path);
	}

	std::string filter;
	for (size_t i = 0; i < clips.size(); ++i) {
		char start[64];
		char end[64];
		std::snprintf(start, sizeof(start), "%.6f", clips[i].inSec);
		std::snprintf(end, sizeof(end), "%.6f", clips[i].outSec);
		if (i > 0) {
			filter += ';';
		}
		filter += '[' + std::to_string(i) + ":v]trim=start=" + start + ":end=" + end +
				  ",setpts=PTS-STARTPTS,scale=" + std::to_string(w) + ':' + std::to_string(h) +
				  ":force_original_aspect_ratio=decrease,pad=" + std::to_string(w) + ':' +
				  std::to_string(h) + ":(ow-iw)/2:(oh-ih)/2,setsar=1[v" + std::to_string(i) + ']';
	}
	for (size_t i = 0; i < clips.size(); ++i) {
		filter += "[v" + std::to_string(i) + ']';
	}
	filter += "concat=n=" + std::to_string(clips.size()) + ":v=1:a=0[v]";
	args.insert(args.end(),
				{"-filter_complex", filter, "-map", "[v]", "-an", "-c:v", "libx264", "-preset",
				 "veryfast", "-crf", "18", "-pix_fmt", "yuv420p", "-movflags", "+faststart", dest});
	return runTool("ffmpeg", args, error);
}

bool muxAudioWav(const std::string& videoPath, const std::string& wavPath, const std::string& dest,
				 std::string& error) {
	if (!ffmpegAvailable()) {
		error = "ffmpeg not found";
		return false;
	}
	if (videoPath.empty() || dest.empty()) {
		error = "bad mux paths";
		return false;
	}
	if (wavPath.empty()) {
		if (videoPath == dest) {
			return true;
		}
		std::error_code ec;
		std::filesystem::copy_file(videoPath, dest,
								   std::filesystem::copy_options::overwrite_existing, ec);
		if (ec) {
			error = "could not copy video";
			return false;
		}
		return true;
	}
	std::string out = dest;
	if (videoPath == dest) {
		out = dest + ".mux.mp4";
	}
	const bool ok =
		runTool("ffmpeg",
				{"-hide_banner", "-nostdin", "-y", "-i", videoPath, "-i", wavPath, "-c:v", "copy",
				 "-c:a", "aac", "-shortest", "-movflags", "+faststart", out},
				error);
	if (!ok) {
		return false;
	}
	if (out != dest) {
		std::error_code ec;
		std::filesystem::rename(out, dest, ec);
		if (ec) {
			std::filesystem::copy_file(out, dest, std::filesystem::copy_options::overwrite_existing,
									   ec);
			std::filesystem::remove(out, ec);
			if (ec) {
				error = "could not replace dest";
				return false;
			}
		}
	}
	return true;
}

bool exportFrames(int width, int height, double fps, int frameCount,
				  const std::function<bool(int index, std::vector<std::uint8_t>& rgba)>& pull,
				  const std::string& dest, std::string& error) {
	if (!ffmpegAvailable()) {
		error = "ffmpeg not found";
		return false;
	}
	if (width < 2 || height < 2 || fps <= 0.0 || frameCount < 1 || dest.empty() || !pull) {
		error = "bad frame export";
		return false;
	}
	width += width % 2;
	height += height % 2;
	char size[64];
	char rate[64];
	std::snprintf(size, sizeof(size), "%dx%d", width, height);
	std::snprintf(rate, sizeof(rate), "%.6f", fps);
	const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
	return runToolStdin(
		"ffmpeg",
		{"-hide_banner",
		 "-y",
		 "-f",
		 "rawvideo",
		 "-pix_fmt",
		 "rgba",
		 "-s",
		 size,
		 "-r",
		 rate,
		 "-i",
		 "pipe:0",
		 "-frames:v",
		 std::to_string(frameCount),
		 "-c:v",
		 "libx264",
		 "-preset",
		 "veryfast",
		 "-crf",
		 "18",
		 "-pix_fmt",
		 "yuv420p",
		 "-movflags",
		 "+faststart",
		 dest},
		[&](const std::function<bool(const void*, size_t)>& write) {
			std::vector<std::uint8_t> rgba;
			for (int i = 0; i < frameCount; ++i) {
				if (!pull(i, rgba) || rgba.size() < bytes) {
					error = "frame pull failed";
					return false;
				}
				if (!write(rgba.data(), bytes)) {
					error = "pipe write failed";
					return false;
				}
			}
			return true;
		},
		error);
}

} // namespace video
} // namespace rigkit
