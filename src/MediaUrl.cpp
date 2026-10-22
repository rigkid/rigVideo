#include "MediaUrl.h"

#include "core/util/AppPaths.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <objbase.h>
#include <urlmon.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace rigkit {
namespace video {
namespace {

constexpr const char* kYtDlpStreamFormat =
	"b[ext=mp4][height<=1080]/bv*[vcodec^=avc1][protocol^=https][ext=mp4][height<=1080]/"
	"bv*[vcodec^=avc1][ext=mp4][height<=1080]/bv*[ext=mp4]/bv*";

std::string trimCopy(std::string s) {
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
		s.erase(s.begin());
	}
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
		s.pop_back();
	}
	return s;
}

std::string urlWithoutQuery(std::string url) {
	const auto q = url.find('?');
	if (q != std::string::npos) {
		url.resize(q);
	}
	const auto hash = url.find('#');
	if (hash != std::string::npos) {
		url.resize(hash);
	}
	std::transform(url.begin(), url.end(), url.begin(),
				   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return url;
}

bool urlEndsWith(const std::string& url, const char* ext) {
	const size_t n = std::strlen(ext);
	return url.size() >= n && url.compare(url.size() - n, n, ext) == 0;
}

std::string takeYoutubeId(const std::string& s) {
	std::string id;
	for (char c : s) {
		const unsigned char u = static_cast<unsigned char>(c);
		if (std::isalnum(u) || c == '_' || c == '-') {
			id.push_back(c);
		} else {
			break;
		}
	}
	return id.size() >= 6 ? id : std::string{};
}

std::string urlHost(const std::string& url) {
	const auto scheme = url.find("://");
	if (scheme == std::string::npos) {
		return {};
	}
	const auto start = scheme + 3;
	auto end = url.find('/', start);
	std::string host =
		url.substr(start, end == std::string::npos ? std::string::npos : end - start);
	const auto at = host.rfind('@');
	if (at != std::string::npos) {
		host = host.substr(at + 1);
	}
	const auto colon = host.find(':');
	if (colon != std::string::npos) {
		host = host.substr(0, colon);
	}
	std::transform(host.begin(), host.end(), host.begin(),
				   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (host.rfind("www.", 0) == 0) {
		host = host.substr(4);
	}
	return host;
}

bool isYoutubeHost(const std::string& host) {
	return host == "youtu.be" || host == "youtube.com" || host == "m.youtube.com" ||
		   host == "music.youtube.com" || host == "youtube-nocookie.com";
}

std::string sanitizeStem(std::string name) {
	if (name.empty()) {
		name = "stream";
	}
	for (char& c : name) {
		const unsigned char u = static_cast<unsigned char>(c);
		if (!std::isalnum(u) && c != '-' && c != '_') {
			c = '-';
		}
	}
	if (name.size() > 80) {
		name.resize(80);
	}
	return name;
}

std::string firstUrlIn(const std::string& text) {
	std::stringstream ss(text);
	std::string line;
	while (std::getline(ss, line)) {
		line = trimCopy(line);
		if (line.find("://") != std::string::npos) {
			return line;
		}
	}
	return {};
}

std::string lastNonEmptyLine(const std::string& text) {
	std::stringstream ss(text);
	std::string line;
	std::string last;
	while (std::getline(ss, line)) {
		line = trimCopy(line);
		if (!line.empty()) {
			last = std::move(line);
		}
	}
	if (last.size() > 180) {
		last.resize(180);
	}
	return last;
}

std::string readTextFile(const std::filesystem::path& path) {
	std::ifstream in(path, std::ios::binary);
	if (!in) {
		return {};
	}
	std::string s(65536, '\0');
	in.read(s.data(), static_cast<std::streamsize>(s.size()));
	s.resize(static_cast<size_t>(in.gcount()));
	return s;
}

bool fileNonEmpty(const std::string& dest) {
	std::error_code sizeEc;
	return std::filesystem::is_regular_file(dest, sizeEc) &&
		   std::filesystem::file_size(dest, sizeEc) > 0;
}

#if defined(_WIN32)
constexpr const char* kYtDlpFile = "yt-dlp.exe";
constexpr const char* kQjsFile = "qjs.exe";
#else
constexpr const char* kYtDlpFile = "yt-dlp";
constexpr const char* kQjsFile = "qjs";
#endif

constexpr const char* kMissingYtDlp = "yt-dlp is not deployed beside this executable";

std::string toolBesideExe(const char* name) {
	std::error_code ec;
	const std::filesystem::path beside =
		std::filesystem::path(AppPaths::getExecutableDir()) / name;
	if (std::filesystem::is_regular_file(beside, ec) && !ec) {
		return beside.string();
	}
	return {};
}

std::string findYtDlpPath() {
	return toolBesideExe(kYtDlpFile);
}

void useShippedJsRuntime(std::vector<std::string>& args) {
	std::vector<std::string> prefix;
	prefix.emplace_back("--no-js-runtimes");
	const std::string qjs = toolBesideExe(kQjsFile);
	if (!qjs.empty()) {
		prefix.emplace_back("--js-runtimes");
		prefix.emplace_back("quickjs:" + qjs);
	}
	args.insert(args.begin(), prefix.begin(), prefix.end());
}

std::filesystem::path tempCapture(const char* suffix) {
	static std::atomic<int> seq{0};
	const int id = seq.fetch_add(1);
#if defined(_WIN32)
	const unsigned pid = GetCurrentProcessId();
#else
	const unsigned pid = static_cast<unsigned>(getpid());
#endif
	return std::filesystem::temp_directory_path() /
		   ("rigvideo-ytdlp-" + std::to_string(pid) + "-" + std::to_string(id) + suffix);
}

#if defined(_WIN32)

std::wstring utf8ToWide(const std::string& s) {
	if (s.empty()) {
		return {};
	}
	const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	if (n <= 0) {
		return {};
	}
	std::wstring w(static_cast<size_t>(n), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
	if (!w.empty() && w.back() == L'\0') {
		w.pop_back();
	}
	return w;
}

std::wstring quoteWinArg(const std::wstring& arg) {
	std::wstring out = L"\"";
	for (wchar_t c : arg) {
		if (c == L'"') {
			out += L"\\\"";
		} else {
			out += c;
		}
	}
	out += L'"';
	return out;
}

bool runYtDlp(const std::string& exe, const std::vector<std::string>& args, std::string& out,
			  std::string& err) {
	out.clear();
	err.clear();
	if (exe.empty()) {
		err = kMissingYtDlp;
		return false;
	}
	std::vector<std::string> cmdArgs = args;
	useShippedJsRuntime(cmdArgs);
	const std::filesystem::path outPath = tempCapture(".out");
	const std::filesystem::path errPath = tempCapture(".err");
	SECURITY_ATTRIBUTES sa{};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;
	HANDLE hOut = CreateFileW(outPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
							  FILE_ATTRIBUTE_TEMPORARY, nullptr);
	HANDLE hErr = CreateFileW(errPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
							  FILE_ATTRIBUTE_TEMPORARY, nullptr);
	HANDLE nulRead = nullptr;
	HANDLE nulWrite = nullptr;
	CreatePipe(&nulRead, &nulWrite, &sa, 0);
	if (nulWrite) {
		CloseHandle(nulWrite);
	}
	auto cleanupFiles = [&]() {
		std::error_code ec;
		std::filesystem::remove(outPath, ec);
		std::filesystem::remove(errPath, ec);
	};
	if (hOut == INVALID_HANDLE_VALUE || hErr == INVALID_HANDLE_VALUE) {
		if (hOut != INVALID_HANDLE_VALUE) {
			CloseHandle(hOut);
		}
		if (hErr != INVALID_HANDLE_VALUE) {
			CloseHandle(hErr);
		}
		if (nulRead) {
			CloseHandle(nulRead);
		}
		cleanupFiles();
		err = "could not start yt-dlp";
		return false;
	}
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = nulRead;
	si.hStdOutput = hOut;
	si.hStdError = hErr;
	std::wstring cmd = quoteWinArg(std::filesystem::path(exe).wstring());
	for (const std::string& arg : cmdArgs) {
		cmd += L' ';
		cmd += quoteWinArg(utf8ToWide(arg));
	}
	std::vector<wchar_t> buf(cmd.begin(), cmd.end());
	buf.push_back(L'\0');
	PROCESS_INFORMATION pi{};
	const BOOL started = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE,
										CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
	CloseHandle(hOut);
	CloseHandle(hErr);
	if (nulRead) {
		CloseHandle(nulRead);
	}
	if (!started) {
		cleanupFiles();
		err = "could not start yt-dlp";
		return false;
	}
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	out = readTextFile(outPath);
	err = lastNonEmptyLine(readTextFile(errPath));
	cleanupFiles();
	if (code != 0) {
		if (err.empty()) {
			err = "yt-dlp failed";
		}
		return false;
	}
	return true;
}

bool downloadDirect(const std::string& url, const std::string& dest, std::string& err) {
	const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const bool uninit = SUCCEEDED(init);
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(dest).parent_path(), ec);
	const std::filesystem::path file(dest);
	const HRESULT hr =
		URLDownloadToFileW(nullptr, utf8ToWide(url).c_str(), file.wstring().c_str(), 0, nullptr);
	if (uninit) {
		CoUninitialize();
	}
	if (FAILED(hr)) {
		err = "download failed";
		return false;
	}
	std::error_code sizeEc;
	if (!std::filesystem::is_regular_file(dest, sizeEc) ||
		std::filesystem::file_size(dest, sizeEc) == 0) {
		err = "download wrote an empty file";
		return false;
	}
	return true;
}

#else

bool runYtDlp(const std::string& exe, const std::vector<std::string>& args, std::string& out,
			  std::string& err) {
	out.clear();
	err.clear();
	if (exe.empty()) {
		err = kMissingYtDlp;
		return false;
	}
	std::vector<std::string> cmdArgs = args;
	useShippedJsRuntime(cmdArgs);
	const std::filesystem::path outPath = tempCapture(".out");
	const std::filesystem::path errPath = tempCapture(".err");
	const int outFd = ::open(outPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	const int errFd = ::open(errPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	const int nulFd = ::open("/dev/null", O_RDONLY);
	auto cleanupFiles = [&]() {
		std::error_code ec;
		std::filesystem::remove(outPath, ec);
		std::filesystem::remove(errPath, ec);
	};
	if (outFd < 0 || errFd < 0) {
		if (outFd >= 0) {
			::close(outFd);
		}
		if (errFd >= 0) {
			::close(errFd);
		}
		if (nulFd >= 0) {
			::close(nulFd);
		}
		cleanupFiles();
		err = "could not start yt-dlp";
		return false;
	}
	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	if (nulFd >= 0) {
		posix_spawn_file_actions_adddup2(&actions, nulFd, STDIN_FILENO);
	}
	posix_spawn_file_actions_adddup2(&actions, outFd, STDOUT_FILENO);
	posix_spawn_file_actions_adddup2(&actions, errFd, STDERR_FILENO);
	posix_spawn_file_actions_addclose(&actions, outFd);
	posix_spawn_file_actions_addclose(&actions, errFd);
	if (nulFd >= 0) {
		posix_spawn_file_actions_addclose(&actions, nulFd);
	}

	std::vector<std::string> storage;
	storage.reserve(cmdArgs.size() + 1);
	storage.push_back(exe);
	storage.insert(storage.end(), cmdArgs.begin(), cmdArgs.end());
	std::vector<char*> argv;
	argv.reserve(storage.size() + 1);
	for (std::string& s : storage) {
		argv.push_back(s.data());
	}
	argv.push_back(nullptr);

	pid_t pid = 0;
	const int spawned = posix_spawnp(&pid, exe.c_str(), &actions, nullptr, argv.data(), environ);
	posix_spawn_file_actions_destroy(&actions);
	::close(outFd);
	::close(errFd);
	if (nulFd >= 0) {
		::close(nulFd);
	}
	if (spawned != 0) {
		cleanupFiles();
		err = "could not start yt-dlp";
		return false;
	}
	int status = 0;
	waitpid(pid, &status, 0);
	out = readTextFile(outPath);
	err = lastNonEmptyLine(readTextFile(errPath));
	cleanupFiles();
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		if (err.empty()) {
			err = "yt-dlp failed";
		}
		return false;
	}
	return true;
}

bool downloadDirect(const std::string& url, const std::string& dest, std::string& err) {
	const std::string exe = findYtDlpPath();
	if (exe.empty()) {
		err = kMissingYtDlp;
		return false;
	}
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(dest).parent_path(), ec);
	std::string out;
	if (!runYtDlp(exe, {"--no-playlist", "--no-warnings", "-o", dest, url}, out, err)) {
		return false;
	}
	if (!fileNonEmpty(dest)) {
		if (err.empty()) {
			err = "download wrote an empty file";
		}
		return false;
	}
	return true;
}

#endif

} // namespace

std::string youtubeIdFromUrl(const std::string& url) {
	const std::string host = urlHost(url);
	if (!isYoutubeHost(host)) {
		return {};
	}
	const auto scheme = url.find("://");
	const auto pathStart =
		scheme == std::string::npos ? std::string::npos : url.find('/', scheme + 3);
	std::string path = pathStart == std::string::npos ? std::string{} : url.substr(pathStart);
	std::string query;
	const auto qpos = path.find('?');
	if (qpos != std::string::npos) {
		query = path.substr(qpos + 1);
		path.resize(qpos);
	}
	if (host == "youtu.be") {
		if (!path.empty() && path[0] == '/') {
			path.erase(path.begin());
		}
		return takeYoutubeId(path);
	}
	const char* keys[] = {"/shorts/", "/embed/", "/live/", "/v/"};
	for (const char* key : keys) {
		const auto p = path.find(key);
		if (p != std::string::npos) {
			return takeYoutubeId(path.substr(p + std::strlen(key)));
		}
	}
	for (size_t v = 0; (v = query.find("v=", v)) != std::string::npos; v += 2) {
		if (v == 0 || query[v - 1] == '&') {
			return takeYoutubeId(query.substr(v + 2));
		}
	}
	return {};
}

bool isDirectMediaUrl(const std::string& url) {
	const std::string lower = urlWithoutQuery(url);
	if (lower.rfind("http://", 0) != 0 && lower.rfind("https://", 0) != 0) {
		return false;
	}
	const char* exts[] = {".mp4", ".mov", ".mkv", ".webm", ".avi", ".m4v", ".mpg", ".mpeg", ".wmv"};
	for (const char* ext : exts) {
		if (urlEndsWith(lower, ext)) {
			return true;
		}
	}
	return false;
}

std::string mediaStemFromUrl(const std::string& url) {
	const std::string id = youtubeIdFromUrl(url);
	if (!id.empty()) {
		return id;
	}
	std::string host = urlHost(url);
	std::string path;
	const auto scheme = url.find("://");
	if (scheme != std::string::npos) {
		const auto slash = url.find('/', scheme + 3);
		if (slash != std::string::npos) {
			path = url.substr(slash + 1);
			const auto q = path.find('?');
			if (q != std::string::npos) {
				path.resize(q);
			}
			const auto cut = path.find_last_of('/');
			if (cut != std::string::npos) {
				path = path.substr(cut + 1);
			}
		}
	}
	if (!path.empty()) {
		host += "-";
		host += path;
	}
	return sanitizeStem(host);
}

bool ytDlpAvailable() {
	return !findYtDlpPath().empty();
}

bool resolveMediaUrl(const std::string& pageUrl, std::string& mediaUrl, std::string& error) {
	mediaUrl.clear();
	error.clear();
	const std::string exe = findYtDlpPath();
	if (exe.empty()) {
		error = kMissingYtDlp;
		return false;
	}
	std::string out;
	std::string err;
	const bool ran = runYtDlp(
		exe, {"--no-playlist", "--no-warnings", "-f", kYtDlpStreamFormat, "-g", pageUrl}, out, err);
	mediaUrl = firstUrlIn(out);
	if (!ran || mediaUrl.empty()) {
		error = err.empty() ? std::string("yt-dlp could not resolve a stream") : err;
		mediaUrl.clear();
		return false;
	}
	return true;
}

bool downloadMediaUrl(const std::string& pageUrl, const std::string& dest, std::string& error) {
	error.clear();
	if (pageUrl.empty() || dest.empty()) {
		error = "download failed";
		return false;
	}
	if (isDirectMediaUrl(pageUrl)) {
		return downloadDirect(pageUrl, dest, error);
	}
	const std::string exe = findYtDlpPath();
	if (exe.empty()) {
		error = kMissingYtDlp;
		return false;
	}
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(dest).parent_path(), ec);
	std::string out;
	bool ok = runYtDlp(
		exe, {"--no-playlist", "--no-warnings", "-f", kYtDlpStreamFormat, "-o", dest, pageUrl}, out,
		error);
	ok = ok && fileNonEmpty(dest);
	if (!ok && error.empty()) {
		error = "download failed";
	}
	return ok;
}

} // namespace video
} // namespace rigkit
