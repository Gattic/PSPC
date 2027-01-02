// SPDX-License-Identifier: GPL-2.0-or-later
#include "common/crash.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif

#include "common/app_paths.h"
#include "common/fileutil.h"
#include "common/json.h"
#include "common/log.h"
#include "pspc_version.h"
#if __has_include("pspc_sem_version.h")
#include "pspc_sem_version.h"
#endif

#ifndef PSPC_BUILD_ID
#define PSPC_BUILD_ID "unknown"
#endif
#ifndef PSPC_CRASH_URL_DEFAULT
#define PSPC_CRASH_URL_DEFAULT ""
#endif

namespace crash {

namespace {

constexpr size_t kMaxFrames = 64;
constexpr size_t kMaxModules = 256;
constexpr size_t kContextCap = 16 * 1024;
constexpr size_t kLogCap = 64 * 1024;
constexpr size_t kMaxReportBytes = 64 * 1024 * 1024;
constexpr size_t kMaxReports = 20;
constexpr size_t kMaxBugDescriptionBytes = 8 * 1024;

struct ModuleEntry {
	char name[160];
	uintptr_t base;
	size_t size;
	char buildId[80];
};
ModuleEntry g_modules[kMaxModules];
std::atomic<size_t> g_moduleCount{0};
std::mutex g_moduleMutex;

struct OsEnv {
	std::string osName = "unknown", osVersion = "", kernel = "";
	std::string cpuModel = "";
	int logicalCores = 0, physicalCores = 0;
	unsigned long long memoryMb = 0;
};

struct RendererState {
	std::string setting, backend, vendor, renderer, version, driver;
};

struct HostState {
	std::string sdlVersion, videoDriver, audioDriver;
};

struct GameState {
	std::string id, title, bootMode;
};

struct ContextState {
	std::mutex mutex;
	RendererState renderer;
	HostState host;
	GameState game;
	std::string endpoint;
};

ContextState g_ctx;
OsEnv g_os;

struct GuestSnapshot {
	char name[64];
	uint32_t uid;
	uint32_t pc, ra, sp;
	uint32_t vblank;
	uint64_t uptimeMs;
	bool valid;
};
GuestSnapshot g_guest{};
std::atomic<bool> g_guestValid{false};
void (*g_guestSnapshotProvider)() = nullptr;

Config g_cfg;
char g_process[64] = "runtime";
std::atomic<bool> g_enabled{false};
std::filesystem::path g_dir;
std::string g_home;
std::vector<std::string> g_secrets;
std::mutex g_stateMutex;

// Precomputed session values safe to read from a crash handler.
std::atomic<uint32_t> g_counter{0};
char g_sessionStamp[32] = "00000000T000000Z";
long g_pid = 0;
std::atomic<bool> g_capturing{false};
std::atomic<bool> g_inFatal{false};
std::string g_incomingDirStr;
#ifdef _WIN32
std::wstring g_incomingDirW;
#endif

char g_contextBuf[kContextCap];
std::atomic<size_t> g_contextLen{0};
char g_logScratch[kLogCap];

std::string Hex0x(uint64_t value) {
	char b[32];
	std::snprintf(b, sizeof(b), "0x%llx", (unsigned long long)value);
	return b;
}

std::string Trim(std::string s) {
	size_t a = s.find_first_not_of(" \t\r\n");
	if (a == std::string::npos) return "";
	size_t b = s.find_last_not_of(" \t\r\n");
	return s.substr(a, b - a + 1);
}

std::string Basename(const std::string &path) {
	size_t slash = path.find_last_of("/\\");
	return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool IsSha1Module(const std::string &name) {
	if (name.size() < 40) return false;
	for (size_t i = 0; i < 40; i++) {
		const char c = name[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
	}
	if (name.size() == 40) return true;
	std::string ext = ToLower(name.substr(40));
	return ext == ".dll" || ext == ".so";
}

// Length of a valid UTF-8 sequence starting with `lead`, or 0 if `lead` cannot start one.
size_t Utf8SequenceLength(unsigned char lead) {
	if (lead < 0x80) return 1;
	if (lead >= 0xC2 && lead <= 0xDF) return 2;
	if (lead >= 0xE0 && lead <= 0xEF) return 3;
	if (lead >= 0xF0 && lead <= 0xF4) return 4;
	return 0;
}

// Decodes one UTF-8 sequence at `i`; returns 0 when the bytes are not valid UTF-8.
size_t DecodeUtf8(const std::string &s, size_t i, uint32_t &codepoint) {
	const unsigned char lead = (unsigned char)s[i];
	const size_t len = Utf8SequenceLength(lead);
	if (len == 0 || i + len > s.size()) return 0;
	uint32_t cp = len == 1 ? lead : (uint32_t)(lead & (0xFF >> (len + 1)));
	for (size_t k = 1; k < len; k++) {
		const unsigned char c = (unsigned char)s[i + k];
		if ((c & 0xC0) != 0x80) return 0;
		cp = (cp << 6) | (c & 0x3F);
	}
	// Reject overlong encodings, surrogates and out-of-range code points.
	if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000)) return 0;
	if (cp >= 0xD800 && cp <= 0xDFFF) return 0;
	if (cp > 0x10FFFF) return 0;
	codepoint = cp;
	return len;
}

std::string Sanitize(const std::string &input, const std::vector<std::string> &secrets, const std::string &home,
                     size_t maxLength) {
	std::string out = input;
	if (!home.empty() && home.size() > 1) {
		size_t pos = 0;
		while ((pos = out.find(home, pos)) != std::string::npos) {
			out.replace(pos, home.size(), "~");
			pos += 1;
		}
	}
	for (const std::string &secret : secrets) {
		if (secret.size() < 4) continue;
		size_t pos = 0;
		while ((pos = out.find(secret, pos)) != std::string::npos) {
			out.replace(pos, secret.size(), "[redacted]");
			pos += 10;
		}
	}
	// Keep valid UTF-8, escape control characters and replace invalid bytes so every
	// report field is safe to embed in JSON and to display in a terminal or admin UI.
	std::string clean;
	clean.reserve(out.size());
	size_t i = 0;
	while (i < out.size()) {
		const unsigned char c = (unsigned char)out[i];
		if (c < 0x80) {
			if ((c < 0x20 && c != '\n' && c != '\t') || c == 0x7f) clean.push_back('?');
			else clean.push_back((char)c);
			i += 1;
			continue;
		}
		uint32_t cp = 0;
		const size_t len = DecodeUtf8(out, i, cp);
		if (len == 0) {
			clean.push_back('?');
			i += 1;
			continue;
		}
		if (cp >= 0x80 && cp <= 0x9F) {
			clean.push_back('?');
		} else {
			clean.append(out, i, len);
		}
		i += len;
	}
	if (clean.size() > maxLength) {
		// Never split a UTF-8 sequence when truncating.
		size_t cut = maxLength;
		while (cut > 0 && ((unsigned char)clean[cut] & 0xC0) == 0x80) cut--;
		clean.resize(cut);
	}
	return clean;
}

std::string QuotedField(const std::string &value, size_t maxLength = 512) {
	return json::Quote(Sanitize(value, {}, "", maxLength));
}

bool ValidReportId(const std::string &id) {
	if (id.empty() || id.size() > 64 || id == "." || id == "..") return false;
	for (char c : id) {
		const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
		                c == '_' || c == '-';
		if (!ok) return false;
	}
	return true;
}

std::string FormatUtc(long long value) {
	time_t t = (time_t)value;
	char b[32] = "1970-01-01T00:00:00Z";
#ifdef _WIN32
	tm tmv{};
	if (gmtime_s(&tmv, &t) == 0) strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%SZ", &tmv);
#else
	tm tmv{};
	if (gmtime_r(&t, &tmv)) strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%SZ", &tmv);
#endif
	return b;
}

bool ReadTextFile(const std::filesystem::path &path, std::string &out) {
	std::vector<u8> data;
	if (!ReadWholeFile(path, data)) return false;
	out.assign(data.begin(), data.end());
	return true;
}

std::string ReadSmallFile(const char *path) {
	std::ifstream in(path);
	if (!in) return "";
	std::string line;
	std::string out;
	while (std::getline(in, line)) {
		if (!out.empty()) out += "\n";
		out += line;
		if (out.size() > 64 * 1024) { out.resize(64 * 1024); break; }
	}
	return out;
}

std::string ReadOsReleaseName() {
#ifdef _WIN32
	return "";
#else
	std::ifstream in("/etc/os-release");
	if (!in) return "";
	std::string line, name;
	while (std::getline(in, line)) {
		if (line.rfind("PRETTY_NAME=", 0) == 0) {
			name = line.substr(12);
			if (name.size() >= 2 && name.front() == '"' && name.back() == '"') name = name.substr(1, name.size() - 2);
			break;
		}
	}
	return name;
#endif
}

std::string ReadCpuModel() {
#ifdef _WIN32
	// The environment is stable on Windows and avoids arch-specific intrinsics here.
	wchar_t buf[256] = {};
	DWORD n = GetEnvironmentVariableW(L"PROCESSOR_IDENTIFIER", buf, 256);
	if (n > 0) {
		int len = WideCharToMultiByte(CP_UTF8, 0, buf, (int)n, nullptr, 0, nullptr, nullptr);
		std::string out((size_t)std::max(0, len), '\0');
		if (len > 0) WideCharToMultiByte(CP_UTF8, 0, buf, (int)n, out.data(), len, nullptr, nullptr);
		return out;
	}
	return "x86_64";
#else
	std::ifstream in("/proc/cpuinfo");
	std::string line;
	while (std::getline(in, line)) {
		if (line.rfind("model name", 0) == 0 || line.rfind("Model", 0) == 0 || line.rfind("Hardware", 0) == 0) {
			size_t colon = line.find(':');
			if (colon != std::string::npos) return Trim(line.substr(colon + 1));
		}
	}
	return "";
#endif
}

OsEnv CollectOsEnvValue() {
	OsEnv env;
#ifdef _WIN32
	OSVERSIONINFOEXW vi{};
	vi.dwOSVersionInfoSize = sizeof(vi);
	using RtlGetVersionFn = LONG(WINAPI *)(PRTL_OSVERSIONINFOW);
	HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	auto rtlGetVersion = ntdll ? (RtlGetVersionFn)GetProcAddress(ntdll, "RtlGetVersion") : nullptr;
	if (rtlGetVersion) rtlGetVersion((PRTL_OSVERSIONINFOW)&vi);
	env.osName = "Windows";
	char v[64];
	std::snprintf(v, sizeof(v), "%lu.%lu.%lu", (unsigned long)vi.dwMajorVersion, (unsigned long)vi.dwMinorVersion,
	              (unsigned long)vi.dwBuildNumber);
	env.osVersion = v;
	env.kernel = std::string("Windows NT ") + v;
	SYSTEM_INFO si{};
	GetNativeSystemInfo(&si);
	env.logicalCores = (int)si.dwNumberOfProcessors;
	env.physicalCores = env.logicalCores;
	MEMORYSTATUSEX ms{};
	ms.dwLength = sizeof(ms);
	if (GlobalMemoryStatusEx(&ms)) env.memoryMb = ms.ullTotalPhys / (1024 * 1024);
	env.cpuModel = ReadCpuModel();
#else
	struct utsname un{};
	if (uname(&un) == 0) {
		env.kernel = std::string(un.sysname) + " " + un.release + " " + un.machine;
		env.osVersion = std::string(un.release);
	}
#ifdef __ANDROID__
	env.osName = "Android";
#else
	env.osName = "Linux";
	const std::string pretty = ReadOsReleaseName();
	if (!pretty.empty()) env.osVersion = pretty + " (kernel " + env.osVersion + ")";
#endif
	long cpus = sysconf(_SC_NPROCESSORS_ONLN);
	env.logicalCores = cpus > 0 ? (int)cpus : 1;
	env.physicalCores = env.logicalCores;
	long pages = sysconf(_SC_PHYS_PAGES), pageSize = sysconf(_SC_PAGE_SIZE);
	if (pages > 0 && pageSize > 0) env.memoryMb = (unsigned long long)pages * (unsigned long long)pageSize / (1024 * 1024);
	if (env.memoryMb == 0) {
		const std::string mem = ReadSmallFile("/proc/meminfo");
		size_t pos = mem.find("MemTotal:");
		if (pos != std::string::npos) {
			unsigned long long kb = 0;
			if (sscanf(mem.c_str() + pos + 9, "%llu", &kb) == 1) env.memoryMb = kb / 1024;
		}
	}
	env.cpuModel = ReadCpuModel();
	if (env.cpuModel.empty()) env.cpuModel = un.machine;
#endif
	return env;
}

void CollectOsEnv() { g_os = CollectOsEnvValue(); }

std::string BuildContextJson(const Config &cfg, const OsEnv &os, const RendererState &renderer, const HostState &host,
                             const GameState &game, const std::string &endpoint) {
	std::string s;
	auto add = [&](const std::string &chunk) { s += chunk; };
	auto q = [](const std::string &value) { return QuotedField(value); };
	add("\"build\":{");
	add("\"version\":" + q(PSPC_VERSION));
	add(",\"build_id\":" + q(PSPC_BUILD_ID));
	add(",\"platform\":" + q(PlatformName()));
	add(",\"abi\":" + q(PlatformAbi()));
#ifdef PSPC_SEM_VERSION
	char sem[32];
	std::snprintf(sem, sizeof(sem), "0x%08x", (unsigned)PSPC_SEM_VERSION);
	add(",\"sem_version\":" + q(sem));
#endif
	add("},");
	add("\"environment\":{");
	add("\"os\":{\"name\":" + q(os.osName) + ",\"version\":" + q(os.osVersion) +
	    ",\"kernel\":" + q(os.kernel) + "},");
	add("\"cpu\":{\"model\":" + q(os.cpuModel) + ",\"logical_cores\":" +
	    std::to_string(os.logicalCores) + ",\"physical_cores\":" + std::to_string(os.physicalCores) + "},");
	add("\"memory_mb\":" + std::to_string(os.memoryMb) + ",");
	add("\"gpu\":{\"setting\":" + q(renderer.setting) + ",\"backend\":" +
	    q(renderer.backend) + ",\"vendor\":" + q(renderer.vendor) +
	    ",\"renderer\":" + q(renderer.renderer) + ",\"version\":" +
	    q(renderer.version) + ",\"driver\":" + q(renderer.driver) + "},");
	add("\"sdl\":{\"version\":" + q(host.sdlVersion) + ",\"video_driver\":" +
	    q(host.videoDriver) + ",\"audio_driver\":" + q(host.audioDriver) + "}");
	add("},");
	add("\"runtime\":{");
	add("\"firmware\":" + q(cfg.firmware) + ",\"aot\":" + (cfg.aot ? "true" : "false"));
	add(",\"plugins\":" + std::string(cfg.plugins ? "true" : "false"));
	add(",\"render_scale\":" + std::to_string(cfg.renderScale));
	add(",\"texture_filter\":" + q(cfg.textureFilter));
	add(",\"texture_upscale\":" + std::to_string(cfg.textureUpscale));
	add(",\"window_scale\":" + std::to_string(cfg.windowScale));
	add(",\"fullscreen\":" + std::string(cfg.fullscreen ? "true" : "false"));
	add(",\"vsync\":" + std::string(cfg.vsync ? "true" : "false"));
	add("},");
	add("\"game\":{\"id\":" + q(game.id) + ",\"title\":" + q(game.title) +
	    ",\"boot_mode\":" + q(game.bootMode) + "},");
	add("\"upload\":{\"endpoint\":" + (endpoint.empty() ? std::string("null") : q(endpoint)) + "}");
	return s;
}

void PublishContext() {
	std::lock_guard<std::mutex> lock(g_ctx.mutex);
	std::string s = BuildContextJson(g_cfg, g_os, g_ctx.renderer, g_ctx.host, g_ctx.game, g_ctx.endpoint);
	if (s.size() >= kContextCap) s.resize(kContextCap - 1);
	memcpy(g_contextBuf, s.data(), s.size());
	g_contextBuf[s.size()] = '\0';
	g_contextLen.store(s.size(), std::memory_order_release);
}

void UpdateEndpoint() {
	std::lock_guard<std::mutex> lock(g_ctx.mutex);
	g_ctx.endpoint = ResolveEndpoint(g_cfg.endpoint);
}

} // namespace

std::filesystem::path DefaultDir() { return apppaths::StateRoot() / "crashes"; }

std::string DefaultEndpoint() {
	const char *env = std::getenv("PSPC_CRASH_URL");
	if (env && *env) return env;
	return PSPC_CRASH_URL_DEFAULT;
}

bool IsHttpsEndpoint(const std::string &endpoint) {
	return endpoint.rfind("https://", 0) == 0 && endpoint.size() > 8;
}

std::string ResolveEndpoint(const std::string &configured) {
	std::string v = Trim(configured);
	if (v.empty()) v = Trim(DefaultEndpoint());
	while (!v.empty() && v.back() == '/') v.pop_back();
	return IsHttpsEndpoint(v) ? v : std::string();
}

bool Enabled() { return g_enabled.load(std::memory_order_acquire); }

void SetRendererInfo(const std::string &setting, const std::string &backend, const std::string &vendor,
                     const std::string &renderer, const std::string &version, const std::string &driver) {
	{
		std::lock_guard<std::mutex> lock(g_ctx.mutex);
		g_ctx.renderer = {setting, backend, vendor, renderer, version, driver};
	}
	PublishContext();
}

void SetHostInfo(const std::string &sdlVersion, const std::string &videoDriver, const std::string &audioDriver) {
	{
		std::lock_guard<std::mutex> lock(g_ctx.mutex);
		g_ctx.host = {sdlVersion, videoDriver, audioDriver};
	}
	PublishContext();
}

void SetGameInfo(const std::string &id, const std::string &title, const std::string &bootMode) {
	{
		std::lock_guard<std::mutex> lock(g_ctx.mutex);
		g_ctx.game = {id, title, bootMode};
	}
	PublishContext();
}

void SetGuestSnapshotProvider(void (*provider)()) { g_guestSnapshotProvider = provider; }

void SetGuestSnapshot(const char *threadName, uint32_t uid, uint32_t pc, uint32_t ra, uint32_t sp, uint32_t vblank,
                      uint64_t uptimeMs) {
	GuestSnapshot snap{};
	snprintf(snap.name, sizeof(snap.name), "%s", threadName ? threadName : "");
	snap.uid = uid;
	snap.pc = pc;
	snap.ra = ra;
	snap.sp = sp;
	snap.vblank = vblank;
	snap.uptimeMs = uptimeMs;
	snap.valid = true;
	g_guest = snap;
	g_guestValid.store(true, std::memory_order_release);
}

void RegisterModule(const std::string &name, uintptr_t base, size_t size, const std::string &buildId) {
	if (name.empty() || size == 0) return;
	std::lock_guard<std::mutex> lock(g_moduleMutex);
	size_t count = g_moduleCount.load(std::memory_order_relaxed);
	for (size_t i = 0; i < count; i++) {
		if (g_modules[i].base == base && g_modules[i].size == size) return;
	}
	if (count >= kMaxModules) return;
	ModuleEntry &e = g_modules[count];
	snprintf(e.name, sizeof(e.name), "%s", name.c_str());
	e.base = base;
	e.size = size;
	snprintf(e.buildId, sizeof(e.buildId), "%s", buildId.c_str());
	g_moduleCount.store(count + 1, std::memory_order_release);
}

void RefreshModules() { PlatformRefreshModules(); }

void PrepareThread() { PlatformPrepareThread(); }

} // namespace crash

namespace crash {

namespace {

std::filesystem::path g_incomingDirPath;

void FindModule(uintptr_t addr, char *name, size_t nameCap, uintptr_t &offset) {
	snprintf(name, nameCap, "%s", "unknown");
	offset = addr;
	const size_t count = g_moduleCount.load(std::memory_order_acquire);
	for (size_t i = 0; i < count; i++) {
		const uintptr_t base = g_modules[i].base;
		if (addr >= base && addr < base + g_modules[i].size) {
			snprintf(name, nameCap, "%s", g_modules[i].name);
			offset = addr - base;
			return;
		}
	}
}

struct RawFile {
#ifdef _WIN32
	HANDLE handle = INVALID_HANDLE_VALUE;
	wchar_t tmp[1200] = {};
	wchar_t dst[1200] = {};
#else
	int fd = -1;
	char tmp[1200] = {};
	char dst[1200] = {};
#endif
	bool openTmp(const char *id) {
		if (g_incomingDirStr.empty()) return false;
#ifdef _WIN32
		if (g_incomingDirW.empty()) return false;
		size_t p = 0;
		for (wchar_t c : g_incomingDirW) {
			if (p + 1 >= 1100) return false;
			tmp[p] = c;
			dst[p] = c;
			p++;
		}
		tmp[p] = dst[p] = L'\\';
		p++;
		for (const char *s = id; *s; s++) {
			if (p + 1 >= 1100) return false;
			tmp[p] = dst[p] = (wchar_t)(unsigned char)*s;
			p++;
		}
		const wchar_t *tmpSuffix = L".raw.tmp";
		const wchar_t *dstSuffix = L".raw";
		size_t q = p;
		for (const wchar_t *s = tmpSuffix; *s; s++) tmp[q++] = *s;
		tmp[q] = 0;
		q = p;
		for (const wchar_t *s = dstSuffix; *s; s++) dst[q++] = *s;
		dst[q] = 0;
		handle = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		return handle != INVALID_HANDLE_VALUE;
#else
		snprintf(tmp, sizeof(tmp), "%s/%s.raw.tmp", g_incomingDirStr.c_str(), id);
		snprintf(dst, sizeof(dst), "%s/%s.raw", g_incomingDirStr.c_str(), id);
		fd = ::open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600);
		return fd >= 0;
#endif
	}
	void writeBytes(const char *data, size_t n) {
		if (n == 0) return;
#ifdef _WIN32
		if (handle == INVALID_HANDLE_VALUE) return;
		size_t done = 0;
		while (done < n) {
			DWORD chunk = (DWORD)((n - done) > 0x10000000u ? 0x10000000u : (n - done));
			DWORD wrote = 0;
			if (!WriteFile(handle, data + done, chunk, &wrote, nullptr) || wrote == 0) return;
			done += wrote;
		}
#else
		if (fd < 0) return;
		size_t done = 0;
		while (done < n) {
			ssize_t r = ::write(fd, data + done, n - done);
			if (r < 0) {
				if (errno == EINTR) continue;
				return;
			}
			if (r == 0) return;
			done += (size_t)r;
		}
#endif
	}
	void writeStr(const char *s) { writeBytes(s, strlen(s)); }
	void closeRename() {
#ifdef _WIN32
		if (handle == INVALID_HANDLE_VALUE) return;
		FlushFileBuffers(handle);
		CloseHandle(handle);
		handle = INVALID_HANDLE_VALUE;
		MoveFileExW(tmp, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
#else
		if (fd < 0) return;
		fsync(fd);
		::close(fd);
		fd = -1;
		::rename(tmp, dst);
#endif
	}
	void abandon() {
#ifdef _WIN32
		if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
		handle = INVALID_HANDLE_VALUE;
		if (tmp[0]) DeleteFileW(tmp);
#else
		if (fd >= 0) ::close(fd);
		fd = -1;
		if (tmp[0]) ::unlink(tmp);
#endif
	}
};

void WriteU64(RawFile &f, uint64_t v, int base) {
	char b[32];
	int i = 0;
	if (v == 0) b[i++] = '0';
	while (v > 0 && i < 30) {
		const unsigned d = (unsigned)(v % (uint64_t)base);
		b[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v /= (uint64_t)base;
	}
	char out[34];
	int o = 0;
	while (i > 0) out[o++] = b[--i];
	out[o] = 0;
	f.writeBytes(out, (size_t)o);
}

void WriteEscaped(RawFile &f, const char *s, size_t maxLen) {
	if (!s) return;
	size_t n = 0;
	for (; s[n] && n < maxLen; n++) {
		const unsigned char c = (unsigned char)s[n];
		char out = c;
		if (c == '\n' || c == '\r' || c == '\t' || c < 0x20 || c == 0x7f) out = ' ';
		f.writeBytes(&out, 1);
	}
}

void WriteKVRaw(RawFile &f, const char *key, const char *value) {
	f.writeStr(key);
	f.writeStr("=");
	WriteEscaped(f, value, 2048);
	f.writeStr("\n");
}

bool WriteRawCore(const Capture &info, char *idOut, size_t idCap, bool includeContextAndLog) {
	bool expected = false;
	if (!g_capturing.compare_exchange_strong(expected, true)) return false;
	const unsigned seq = g_counter.fetch_add(1, std::memory_order_relaxed);
	char id[96];
	snprintf(id, sizeof(id), "%s-%ld-%u", g_sessionStamp, g_pid, seq);
	if (idOut && idCap) snprintf(idOut, idCap, "%s", id);
	RawFile f;
	if (!f.openTmp(id)) {
		g_capturing.store(false);
		return false;
	}
	f.writeStr("PSPCCRASH 1\n");
	WriteKVRaw(f, "id", id);
	f.writeStr("time=");
	WriteU64(f, (uint64_t)time(nullptr), 10);
	f.writeStr("\n");
	WriteKVRaw(f, "process", g_process);
	WriteKVRaw(f, "kind", info.kind ? info.kind : "signal");
	f.writeStr("signal=");
	WriteU64(f, (uint64_t)info.signalNumber, 10);
	f.writeStr("\n");
	WriteKVRaw(f, "signal_name", info.signalName ? info.signalName : "");
	f.writeStr("exception=");
	WriteU64(f, info.exceptionCode, 16);
	f.writeStr("\n");
	f.writeStr("fault=0x");
	WriteU64(f, info.faultAddress, 16);
	f.writeStr("\n");
	f.writeStr("fault_guest=");
	f.writeStr(info.faultInGuestMemory ? "1\n" : "0\n");
	WriteKVRaw(f, "message", info.message ? info.message : "");
	f.writeStr("thread=");
	WriteU64(f, (uint64_t)(info.threadId >= 0 ? info.threadId : 0), 10);
	f.writeStr("\n");
	for (size_t i = 0; i < info.registerCount && i < 32; i++) {
		if (!info.registers[i].name) continue;
		f.writeStr("reg=");
		f.writeStr(info.registers[i].name);
		f.writeStr(":0x");
		WriteU64(f, info.registers[i].value, 16);
		f.writeStr("\n");
	}
	for (size_t i = 0; i < info.frameCount && i < kMaxFrames; i++) {
		char mod[160];
		uintptr_t off = 0;
		FindModule(info.frames[i], mod, sizeof(mod), off);
		f.writeStr("frame=");
		WriteEscaped(f, mod, sizeof(mod) - 1);
		f.writeStr("\t0x");
		WriteU64(f, off, 16);
		f.writeStr("\t0x");
		WriteU64(f, info.frames[i], 16);
		f.writeStr("\n");
	}
	const size_t modCount = g_moduleCount.load(std::memory_order_acquire);
	for (size_t i = 0; i < modCount; i++) {
		f.writeStr("module=");
		WriteEscaped(f, g_modules[i].name, sizeof(g_modules[i].name) - 1);
		f.writeStr("\t0x");
		WriteU64(f, g_modules[i].base, 16);
		f.writeStr("\t0x");
		WriteU64(f, g_modules[i].size, 16);
		f.writeStr("\t");
		WriteEscaped(f, g_modules[i].buildId, sizeof(g_modules[i].buildId) - 1);
		f.writeStr("\n");
	}
	if (g_guestValid.load(std::memory_order_acquire) && g_guest.valid) {
		f.writeStr("guest=");
		WriteEscaped(f, g_guest.name, sizeof(g_guest.name) - 1);
		f.writeStr("\t0x");
		WriteU64(f, g_guest.uid, 16);
		f.writeStr("\t0x");
		WriteU64(f, g_guest.pc, 16);
		f.writeStr("\t0x");
		WriteU64(f, g_guest.ra, 16);
		f.writeStr("\t0x");
		WriteU64(f, g_guest.sp, 16);
		f.writeStr("\t");
		WriteU64(f, g_guest.vblank, 10);
		f.writeStr("\t");
		WriteU64(f, g_guest.uptimeMs, 10);
		f.writeStr("\n");
	}
	if (includeContextAndLog) {
		f.writeStr("context_begin\n");
		const size_t clen = g_contextLen.load(std::memory_order_acquire);
		f.writeBytes(g_contextBuf, clen < kContextCap ? clen : kContextCap);
		f.writeStr("\ncontext_end\nlog_begin\n");
		const size_t logLen = logging::CopyRingTail(g_logScratch, sizeof(g_logScratch));
		f.writeBytes(g_logScratch, logLen);
		if (logLen && g_logScratch[logLen - 1] != '\n') f.writeStr("\n");
		f.writeStr("log_end\n");
	}
	f.closeRename();
	g_capturing.store(false);
	return true;
}

void CrashMessageHook(const char *message) { CaptureFatal(message); }

} // namespace

void CaptureSignal(const Capture &info) {
	if (!Enabled()) return;
	char id[96];
	WriteRawCore(info, id, sizeof(id), true);
}

std::filesystem::path WriteRawRecord(const Capture &info) {
	if (!Enabled()) return {};
	char id[96] = {};
	if (!WriteRawCore(info, id, sizeof(id), true)) return {};
	return g_incomingDirPath / (std::string(id) + ".raw");
}

size_t CaptureCurrentFrames(uintptr_t *frames, size_t maxFrames) { return PlatformCaptureFrames(frames, maxFrames); }

void CaptureFatal(const char *message) {
	if (!Enabled() || g_inFatal.exchange(true)) return;
	if (g_guestSnapshotProvider) g_guestSnapshotProvider();
	uintptr_t frames[kMaxFrames] = {};
	const size_t n = PlatformCaptureFrames(frames, kMaxFrames);
	Capture info;
	info.kind = "fatal";
	info.signalName = "";
	info.message = message ? message : "";
	info.frames = frames;
	info.frameCount = n;
	info.threadId = g_pid;
#ifdef _WIN32
	info.threadId = (long)GetCurrentThreadId();
#else
	info.threadId = (long)getpid();
#endif
	WriteRawCore(info, nullptr, 0, true);
	std::filesystem::path dir;
	std::vector<std::string> secrets;
	std::string home;
	{
		std::lock_guard<std::mutex> lock(g_stateMutex);
		dir = g_dir;
		secrets = g_secrets;
		home = g_home;
	}
	FinalizePending(dir, secrets, home);
	Prune(dir);
	g_inFatal.store(false);
}

void Start(const Config &cfg) {
	if (!cfg.enabled) {
		Stop();
		return;
	}
	Config c = cfg;
	c.dir = cfg.dir.empty() ? DefaultDir() : cfg.dir;
	std::error_code ec;
	std::filesystem::create_directories(c.dir / "incoming", ec);
	std::filesystem::create_directories(c.dir / "reports", ec);
	std::filesystem::create_directories(c.dir / "claim", ec);
	FinalizePending(c.dir, c.secrets, c.home);
	Prune(c.dir);
	{
		std::lock_guard<std::mutex> lock(g_stateMutex);
		g_cfg = c;
		snprintf(g_process, sizeof(g_process), "%s", c.process.c_str());
		g_dir = c.dir;
		g_home = c.home;
		if (g_home.empty()) {
			const char *home = std::getenv("HOME");
			if (!home || !*home) home = std::getenv("USERPROFILE");
			if (home) g_home = home;
		}
		g_secrets = c.secrets;
		g_incomingDirPath = c.dir / "incoming";
		g_incomingDirStr = PathToUtf8(g_incomingDirPath);
#ifdef _WIN32
		g_incomingDirW = g_incomingDirPath.wstring();
#endif
		g_pid =
#ifdef _WIN32
		    (long)GetCurrentProcessId();
#else
		    (long)getpid();
#endif
		const time_t now = time(nullptr);
		tm tmv{};
#ifdef _WIN32
		gmtime_s(&tmv, &now);
#else
		gmtime_r(&now, &tmv);
#endif
		strftime(g_sessionStamp, sizeof(g_sessionStamp), "%Y%m%dT%H%M%SZ", &tmv);
		g_counter.store(0, std::memory_order_relaxed);
		g_capturing.store(false);
		g_inFatal.store(false);
		g_guest = GuestSnapshot{};
		g_guestValid.store(false);
		g_ctx.renderer = RendererState{};
		g_ctx.host = HostState{};
		g_ctx.game = GameState{};
		g_moduleCount.store(0, std::memory_order_release);
	}
	CollectOsEnv();
	{
		std::lock_guard<std::mutex> lock(g_ctx.mutex);
		g_ctx.endpoint = ResolveEndpoint(c.endpoint);
	}
	PublishContext();
	logging::ResetRing();
	logging::EnableRing(true);
	logging::SetCrashMessageHook(&CrashMessageHook);
	g_enabled.store(true, std::memory_order_release);
	InstallPlatformHandlers();
	RefreshModules();
	PrepareThread();
}

void Stop() {
	const bool was = g_enabled.exchange(false, std::memory_order_acq_rel);
	RemovePlatformHandlers();
	logging::SetCrashMessageHook(nullptr);
	logging::EnableRing(false);
	g_capturing.store(false);
	g_guestSnapshotProvider = nullptr;
	(void)was;
}

void ClearQueue(const std::filesystem::path &dir) {
	if (dir.empty()) return;
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
}

} // namespace crash

namespace crash {

namespace {

struct RawModule {
	std::string name, baseHex, sizeHex, buildId;
};
struct RawFrame {
	std::string module, offsetHex, addrHex;
};
struct RawRecord {
	std::string id, process = "runtime", kind = "signal", signalName, message, context, log;
	std::string guestName;
	bool hasGuest = false;
	uint32_t guestUid = 0, guestPc = 0, guestRa = 0, guestSp = 0, guestVblank = 0;
	uint64_t guestUptime = 0;
	int signalNumber = 0;
	unsigned long long exceptionCode = 0;
	uintptr_t fault = 0;
	bool faultGuest = false;
	long long timeUnix = 0;
	long long threadId = 0;
	std::vector<std::pair<std::string, std::string>> registers;
	std::vector<RawFrame> frames;
	std::vector<RawModule> modules;
};

std::vector<std::string> SplitTabs(const std::string &s) {
	std::vector<std::string> out;
	size_t pos = 0;
	while (pos <= s.size()) {
		size_t end = s.find('\t', pos);
		out.push_back(s.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
		if (end == std::string::npos) break;
		pos = end + 1;
	}
	return out;
}

uint64_t ParseHexOrDec(const std::string &s) {
	if (s.empty()) return 0;
	return strtoull(s.c_str(), nullptr, 0);
}

bool ParseRaw(const std::string &text, RawRecord &r) {
	if (text.rfind("PSPCCRASH 1", 0) != 0) return false;
	const size_t contextBegin = text.find("\ncontext_begin\n");
	const size_t logBegin = text.find("\nlog_begin\n");
	size_t bodyEnd = std::string::npos;
	for (size_t p : {contextBegin, logBegin}) {
		if (p != std::string::npos && (bodyEnd == std::string::npos || p < bodyEnd)) bodyEnd = p;
	}
	if (bodyEnd == std::string::npos) bodyEnd = text.size();
	const std::string body = text.substr(0, bodyEnd);
	if (contextBegin != std::string::npos) {
		const size_t contentStart = contextBegin + strlen("\ncontext_begin\n");
		const size_t endMarker = text.find("\ncontext_end", contentStart);
		if (endMarker != std::string::npos) r.context = text.substr(contentStart, endMarker - contentStart);
	}
	if (logBegin != std::string::npos) {
		const size_t contentStart = logBegin + strlen("\nlog_begin\n");
		const size_t endMarker = text.rfind("\nlog_end");
		if (endMarker != std::string::npos && endMarker >= contentStart) r.log = text.substr(contentStart, endMarker - contentStart);
	}
	size_t pos = 0;
	while (pos < body.size()) {
		size_t end = body.find('\n', pos);
		std::string line = body.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
		pos = end == std::string::npos ? body.size() : end + 1;
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.empty()) continue;
		const size_t eq = line.find('=');
		if (eq == std::string::npos) continue;
		const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
		if (key == "id") r.id = value;
		else if (key == "time") r.timeUnix = atoll(value.c_str());
		else if (key == "process") r.process = value;
		else if (key == "kind") r.kind = value;
		else if (key == "signal") r.signalNumber = atoi(value.c_str());
		else if (key == "signal_name") r.signalName = value;
		else if (key == "exception") r.exceptionCode = ParseHexOrDec(value);
		else if (key == "fault") r.fault = (uintptr_t)ParseHexOrDec(value);
		else if (key == "fault_guest") r.faultGuest = value == "1";
		else if (key == "message") r.message = value;
		else if (key == "thread") r.threadId = atoll(value.c_str());
		else if (key == "reg") {
			const size_t c = value.find(':');
			if (c != std::string::npos) r.registers.push_back({value.substr(0, c), value.substr(c + 1)});
		} else if (key == "frame") {
			auto t = SplitTabs(value);
			if (t.size() >= 3) r.frames.push_back({t[0], t[1], t[2]});
		} else if (key == "module") {
			auto t = SplitTabs(value);
			if (t.size() >= 3) r.modules.push_back({t[0], t[1], t[2], t.size() > 3 ? t[3] : ""});
		} else if (key == "guest") {
			auto t = SplitTabs(value);
			if (t.size() >= 7) {
				r.hasGuest = true;
				r.guestName = t[0];
				r.guestUid = (uint32_t)ParseHexOrDec(t[1]);
				r.guestPc = (uint32_t)ParseHexOrDec(t[2]);
				r.guestRa = (uint32_t)ParseHexOrDec(t[3]);
				r.guestSp = (uint32_t)ParseHexOrDec(t[4]);
				r.guestVblank = (uint32_t)strtoul(t[5].c_str(), nullptr, 10);
				r.guestUptime = strtoull(t[6].c_str(), nullptr, 10);
			}
		}
	}
	return !r.id.empty();
}

void RedactInPlace(std::string &s, const std::vector<std::string> &secrets, const std::string &home) {
	s = Sanitize(s, secrets, home, 8 * 1024 * 1024);
}

uintmax_t DirectorySize(const std::filesystem::path &dir) {
	std::error_code ec;
	uintmax_t total = 0;
	if (!std::filesystem::is_directory(dir, ec)) return 0;
	for (const auto &entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
		if (entry.is_regular_file(ec)) {
			uintmax_t size = entry.file_size(ec);
			if (!ec) total += size;
		}
		ec.clear();
	}
	return total;
}

std::string ModuleJsonRole(const std::string &name) { return IsSha1Module(name) ? "aot" : "host"; }

std::string BuildReportJson(const RawRecord &r, const std::vector<std::string> &secrets, const std::string &home) {
	std::string msg = r.message;
	RedactInPlace(msg, secrets, home);
	std::string ctx = r.context;
	if (ctx.empty()) ctx = "\"build\":{},\"environment\":{},\"runtime\":{},\"game\":{},\"upload\":{\"endpoint\":null}";
	std::string out;
	out.reserve(ctx.size() + 8192);
	out += "{";
	out += "\"schema\":1";
	out += ",\"crash_id\":" + QuotedField(r.id, 64);
	out += ",\"kind\":" + QuotedField(r.kind, 32);
	out += ",\"process\":" + QuotedField(r.process, 64);
	out += ",\"time_utc\":" + json::Quote(FormatUtc(r.timeUnix));
	out += "," + ctx;
	out += ",";
	if (r.kind == "bug") {
		// Bug reports keep the same context as a crash report, replacing the crash
		// details and call stack with the user's description.
		out += "\"bug\":{\"description\":" + json::Quote(Trim(msg)) + "},";
	} else {
		out += "\"crash\":{";
		if (r.kind == "fatal") {
			out += "\"signal\":null,\"signal_number\":null";
		} else {
			if (r.signalName.empty()) out += "\"signal\":null";
			else out += "\"signal\":" + QuotedField(r.signalName, 32);
			out += ",\"signal_number\":" + std::to_string(r.signalNumber);
		}
		if (r.exceptionCode != 0) out += ",\"exception_code\":" + json::Quote(Hex0x(r.exceptionCode));
		else out += ",\"exception_code\":null";
		out += ",\"fault_address\":" + json::Quote(Hex0x(r.fault));
		out += ",\"fault_in_guest_memory\":" + std::string(r.faultGuest ? "true" : "false");
		if (msg.empty()) out += ",\"message\":null";
		else out += ",\"message\":" + json::Quote(msg);
		out += ",\"thread_id\":" + std::to_string(r.threadId);
		out += ",\"registers\":{";
		for (size_t i = 0; i < r.registers.size(); i++) {
			if (i) out += ",";
			out += QuotedField(r.registers[i].first, 32) + ":" + QuotedField(r.registers[i].second, 64);
		}
		out += "}},";
		out += "\"stack\":[";
		for (size_t i = 0; i < r.frames.size(); i++) {
			if (i) out += ",";
			const RawFrame &f = r.frames[i];
			out += "{\"frame\":" + std::to_string(i);
			out += ",\"module\":" + QuotedField(f.module, 160);
			out += ",\"module_offset\":" + QuotedField(f.offsetHex, 32);
			out += ",\"symbol\":null,\"file\":null,\"line\":null";
			if (IsSha1Module(f.module)) {
				out += ",\"guest_module\":" + QuotedField(f.module.substr(0, 40), 40) +
				       ",\"guest_function\":null,\"guest_offset\":null";
			} else {
				out += ",\"guest_module\":null,\"guest_function\":null,\"guest_offset\":null";
			}
			out += "}";
		}
		out += "],";
	}
	out += "\"guest\":{";
	if (r.hasGuest) {
		out += "\"approximate\":true,\"vblank\":" + std::to_string(r.guestVblank);
		out += ",\"uptime_ms\":" + std::to_string(r.guestUptime);
		out += ",\"thread\":{\"name\":" + QuotedField(r.guestName, 64);
		out += ",\"uid\":" + json::Quote(Hex0x(r.guestUid));
		out += ",\"pc\":" + json::Quote(Hex0x(r.guestPc));
		out += ",\"ra\":" + json::Quote(Hex0x(r.guestRa));
		out += ",\"sp\":" + json::Quote(Hex0x(r.guestSp)) + "}";
		out += ",\"threads\":[{\"name\":" + QuotedField(r.guestName, 64) + ",\"uid\":" + json::Quote(Hex0x(r.guestUid)) +
		       ",\"pc\":" + json::Quote(Hex0x(r.guestPc)) + "}]";
	} else {
		out += "\"approximate\":true,\"thread\":null,\"threads\":[]";
	}
	out += "},\"modules\":[";
	for (size_t i = 0; i < r.modules.size(); i++) {
		if (i) out += ",";
		const RawModule &m = r.modules[i];
		out += "{\"name\":" + QuotedField(m.name, 160);
		out += ",\"role\":" + QuotedField(ModuleJsonRole(m.name), 8);
		out += ",\"build_id\":" + QuotedField(m.buildId, 80);
		out += ",\"base\":" + QuotedField(m.baseHex, 32);
		out += ",\"size\":" + std::to_string(ParseHexOrDec(m.sizeHex));
		out += "}";
	}
	out += "],\"log_tail\":{";
	bool truncated = false;
	std::vector<std::string> lines;
	if (!r.log.empty()) {
		size_t pos = 0;
		while (pos <= r.log.size() && lines.size() < 512) {
			size_t end = r.log.find('\n', pos);
			std::string line = r.log.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
			if (end == std::string::npos) pos = r.log.size() + 1;
			else pos = end + 1;
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.empty()) continue;
			if (line.size() > 2048) {
				line.resize(2048);
				truncated = true;
			}
			RedactInPlace(line, secrets, home);
			lines.push_back(line);
		}
		if (pos < r.log.size()) truncated = true;
	}
	out += "\"truncated\":" + std::string(truncated ? "true" : "false") + ",\"lines\":[";
	for (size_t i = 0; i < lines.size(); i++) {
		if (i) out += ",";
		out += json::Quote(lines[i]);
	}
	out += "]}}";
	return out;
}

std::string BuildStackText(const RawRecord &r, const std::vector<std::string> &secrets, const std::string &home) {
	std::string out;
	std::string msg = r.message;
	RedactInPlace(msg, secrets, home);
	out += "PSPC crash report " + r.id + "\n";
	out += "time: " + FormatUtc(r.timeUnix) + "\n";
	out += "process: " + r.process + "\n";
	out += "kind: " + r.kind;
	if (!r.signalName.empty()) out += " (" + r.signalName + ", " + std::to_string(r.signalNumber) + ")";
	out += "\n";
	if (!msg.empty()) out += "message: " + msg + "\n";
	out += "fault: " + Hex0x(r.fault) + "\n";
	out += "frames:\n";
	for (size_t i = 0; i < r.frames.size(); i++) {
		const RawFrame &f = r.frames[i];
		out += "  #" + std::to_string(i) + " " + f.module + "+" + f.offsetHex + " (" + f.addrHex + ")\n";
	}
	if (r.hasGuest) {
		out += "guest thread " + r.guestName + " uid=" + Hex0x(r.guestUid) + " pc=" + Hex0x(r.guestPc) +
		       " ra=" + Hex0x(r.guestRa) + " sp=" + Hex0x(r.guestSp) + " vblank=" + std::to_string(r.guestVblank) +
		       " uptime_ms=" + std::to_string(r.guestUptime) + "\n";
	}
	return out;
}

bool WriteReportDir(const std::filesystem::path &dir, const std::string &id, const std::string &report,
                    const std::string &stack) {
	if (!ValidReportId(id)) return false;
	std::error_code ec;
	const std::filesystem::path reports = dir / "reports";
	std::filesystem::create_directories(reports, ec);
	const std::filesystem::path temp = reports / (id + ".tmp");
	std::filesystem::remove_all(temp, ec);
	std::filesystem::create_directories(temp, ec);
	if (!WriteTextFile(temp / "report.json", report)) {
		std::filesystem::remove_all(temp, ec);
		return false;
	}
	if (!stack.empty()) WriteTextFile(temp / "stack.txt", stack);
	const std::filesystem::path finalDir = reports / id;
	std::filesystem::remove_all(finalDir, ec);
	std::filesystem::rename(temp, finalDir, ec);
	if (ec) {
		std::filesystem::remove_all(temp, ec);
		return false;
	}
	return true;
}

} // namespace

void FinalizePending(const std::filesystem::path &dir, const std::vector<std::string> &extraSecrets,
                     const std::string &homeArg) {
	if (dir.empty()) return;
	std::vector<std::string> secrets;
	{
		std::lock_guard<std::mutex> lock(g_stateMutex);
		secrets = g_secrets;
	}
	for (const std::string &s : extraSecrets) secrets.push_back(s);
	std::string home = homeArg;
	if (home.empty()) {
		std::lock_guard<std::mutex> lock(g_stateMutex);
		home = g_home;
	}
	if (home.empty()) {
		const char *h = std::getenv("HOME");
		if (!h || !*h) h = std::getenv("USERPROFILE");
		if (h) home = h;
	}
	std::error_code ec;
	const std::filesystem::path incoming = dir / "incoming";
	if (!std::filesystem::is_directory(incoming, ec)) return;
	std::vector<std::filesystem::path> raws;
	for (const auto &entry : std::filesystem::directory_iterator(incoming, ec)) {
		if (!entry.is_regular_file(ec)) continue;
		if (entry.path().extension() == ".raw") raws.push_back(entry.path());
	}
	std::sort(raws.begin(), raws.end());
	for (const auto &rawPath : raws) {
		std::string text;
		if (!ReadTextFile(rawPath, text)) continue;
		RawRecord record;
		if (!ParseRaw(text, record)) continue;
		const std::string report = BuildReportJson(record, secrets, home);
		const std::string stack = BuildStackText(record, secrets, home);
		if (WriteReportDir(dir, record.id, report, stack)) {
			std::filesystem::remove(rawPath, ec);
		}
	}
}

namespace {

std::string NormalizeBugDescription(const std::string &description, const std::vector<std::string> &secrets,
                                    const std::string &home) {
	std::string text;
	text.reserve(description.size());
	for (size_t i = 0; i < description.size(); i++) {
		const char c = description[i];
		if (c == '\r') {
			// Normalize CRLF and lone CR so pasted text keeps its line breaks.
			if (i + 1 < description.size() && description[i + 1] == '\n') continue;
			text.push_back('\n');
		} else {
			text.push_back(c);
		}
	}
	return Trim(Sanitize(text, secrets, home, kMaxBugDescriptionBytes));
}

std::string NewBugReportId() {
	const time_t now = time(nullptr);
	tm tmv{};
#ifdef _WIN32
	gmtime_s(&tmv, &now);
	const long pid = (long)GetCurrentProcessId();
#else
	gmtime_r(&now, &tmv);
	const long pid = (long)getpid();
#endif
	char stamp[32];
	strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &tmv);
	const unsigned seq = g_counter.fetch_add(1, std::memory_order_relaxed);
	char id[96];
	snprintf(id, sizeof(id), "%s-%ld-%u", stamp, pid, seq);
	return id;
}

} // namespace

std::string WriteBugReport(const Config &cfg, const std::string &description) {
	const bool active = Enabled();
	Config effective = cfg;
	std::vector<std::string> secrets;
	std::string home;
	{
		std::lock_guard<std::mutex> lock(g_stateMutex);
		if (active) {
			secrets = g_secrets;
			home = g_home;
			effective.process = g_process;
			if (effective.dir.empty()) effective.dir = g_dir;
		}
	}
	for (const std::string &s : cfg.secrets) secrets.push_back(s);
	if (home.empty()) home = cfg.home;
	if (home.empty()) {
		const char *h = std::getenv("HOME");
		if (!h || !*h) h = std::getenv("USERPROFILE");
		if (h) home = h;
	}
	const std::string text = NormalizeBugDescription(description, secrets, home);
	if (text.empty()) return "";
	if (effective.dir.empty()) effective.dir = DefaultDir();
	std::error_code ec;
	std::filesystem::create_directories(effective.dir, ec);

	RawRecord r;
	r.id = NewBugReportId();
	r.kind = "bug";
	r.process = effective.process.empty() ? "runtime" : effective.process;
	r.timeUnix = (long long)time(nullptr);
#ifdef _WIN32
	r.threadId = (long)GetCurrentThreadId();
#else
	r.threadId = (long)getpid();
#endif
	r.message = text;
	if (active) {
		const size_t len = std::min(g_contextLen.load(std::memory_order_acquire), kContextCap);
		r.context.assign(g_contextBuf, len);
	} else {
		RendererState renderer;
		HostState host;
		GameState game;
		{
			std::lock_guard<std::mutex> lock(g_ctx.mutex);
			renderer = g_ctx.renderer;
			host = g_ctx.host;
			game = g_ctx.game;
		}
		r.context = BuildContextJson(effective, CollectOsEnvValue(), renderer, host, game,
		                             ResolveEndpoint(effective.endpoint));
	}
	{
		std::lock_guard<std::mutex> lock(g_moduleMutex);
		const size_t count = std::min(g_moduleCount.load(std::memory_order_acquire), kMaxModules);
		for (size_t i = 0; i < count; i++) {
			r.modules.push_back({g_modules[i].name, Hex0x(g_modules[i].base), Hex0x(g_modules[i].size),
			                     g_modules[i].buildId});
		}
	}
	if (g_guestValid.load(std::memory_order_acquire) && g_guest.valid) {
		r.hasGuest = true;
		r.guestName = g_guest.name;
		r.guestUid = g_guest.uid;
		r.guestPc = g_guest.pc;
		r.guestRa = g_guest.ra;
		r.guestSp = g_guest.sp;
		r.guestVblank = g_guest.vblank;
		r.guestUptime = g_guest.uptimeMs;
	}
	{
		std::vector<char> logBuf(kLogCap);
		const size_t n = logging::CopyRingTail(logBuf.data(), logBuf.size());
		if (n) r.log.assign(logBuf.data(), n);
	}
	const std::string report = BuildReportJson(r, secrets, home);
	if (!WriteReportDir(effective.dir, r.id, report, "")) return "";
	Prune(effective.dir);
	return r.id;
}

void Prune(const std::filesystem::path &dir) {
	if (dir.empty()) return;
	std::error_code ec;
	const auto now = std::filesystem::file_time_type::clock::now();
	const auto oldTmp = std::chrono::hours(1);
	const auto oldReport = std::chrono::hours(24 * 30);
	const std::filesystem::path incoming = dir / "incoming";
	if (std::filesystem::is_directory(incoming, ec)) {
		for (const auto &entry : std::filesystem::directory_iterator(incoming, ec)) {
			if (!entry.is_regular_file(ec)) continue;
			const auto ext = entry.path().extension();
			const auto age = now - entry.last_write_time(ec);
			if (ext == ".tmp" && age > oldTmp) std::filesystem::remove(entry.path(), ec);
			else if (ext == ".raw" && age > oldReport) std::filesystem::remove(entry.path(), ec);
		}
	}
	struct ReportInfo {
		std::filesystem::path path;
		std::filesystem::file_time_type mtime;
		uintmax_t size;
	};
	std::vector<ReportInfo> reports;
	const std::filesystem::path reportsDir = dir / "reports";
	if (std::filesystem::is_directory(reportsDir, ec)) {
		for (const auto &entry : std::filesystem::directory_iterator(reportsDir, ec)) {
			if (!entry.is_directory(ec)) continue;
			const std::string name = PathToUtf8(entry.path().filename());
			if (name.find(".tmp") != std::string::npos) {
				if (now - entry.last_write_time(ec) > oldTmp) std::filesystem::remove_all(entry.path(), ec);
				continue;
			}
			reports.push_back({entry.path(), entry.last_write_time(ec), DirectorySize(entry.path())});
		}
	}
	std::sort(reports.begin(), reports.end(), [](const ReportInfo &a, const ReportInfo &b) { return a.mtime < b.mtime; });
	uintmax_t total = 0;
	for (const auto &r : reports) total += r.size;
	size_t index = 0;
	while (index < reports.size() && reports.size() - index > kMaxReports) {
		total -= std::min(total, reports[index].size);
		std::filesystem::remove_all(reports[index].path, ec);
		index++;
	}
	while (index < reports.size() && total > kMaxReportBytes) {
		total -= std::min(total, reports[index].size);
		std::filesystem::remove_all(reports[index].path, ec);
		index++;
	}
	for (const auto &r : reports) {
		if (now - r.mtime > oldReport) std::filesystem::remove_all(r.path, ec);
	}
}

} // namespace crash
