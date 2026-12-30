// SPDX-License-Identifier: GPL-2.0-or-later
#include "common/log.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace logging {

LogLevel g_level = LogLevel::Info;
static FILE *g_file = nullptr;
static std::mutex g_mutex;
void (*g_fatalHook)() = nullptr;
void (*g_crashMessageHook)(const char *) = nullptr;
constexpr size_t kRingSize = 64 * 1024;
char g_ring[kRingSize];
std::atomic<size_t> g_ringHead{0};
std::atomic<bool> g_ringEnabled{false};

void SetFatalHook(void (*hook)()) { g_fatalHook = hook; }
void SetCrashMessageHook(void (*hook)(const char *)) { g_crashMessageHook = hook; }
void EnableRing(bool enabled) {
	g_ringEnabled.store(enabled, std::memory_order_release);
	if (!enabled) g_ringHead.store(0, std::memory_order_relaxed);
}
void ResetRing() { g_ringHead.store(0, std::memory_order_relaxed); }

size_t CopyRingTail(char *dst, size_t maxBytes) {
	if (!g_ringEnabled.load(std::memory_order_acquire) || !dst || maxBytes == 0) return 0;
	const size_t head = g_ringHead.load(std::memory_order_acquire);
	const size_t avail = head < kRingSize ? head : kRingSize;
	const size_t n = avail < maxBytes ? avail : maxBytes;
	if (n == 0) return 0;
	const size_t start = (head - n) % kRingSize;
	const size_t first = n < kRingSize - start ? n : kRingSize - start;
	memcpy(dst, g_ring + start, first);
	if (first < n) memcpy(dst + first, g_ring, n - first);
	return n;
}

void Init(LogLevel level, const char *filePath) {
	g_level = level;
	if (filePath && *filePath) {
		g_file = fopen(filePath, "w");
	}
}

void Shutdown() {
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_file) {
		fclose(g_file);
		g_file = nullptr;
	}
	fflush(stdout);
	fflush(stderr);
}

static const char *LevelName(LogLevel l) {
	switch (l) {
	case LogLevel::Trace: return "T";
	case LogLevel::Debug: return "D";
	case LogLevel::Info: return "I";
	case LogLevel::Warn: return "W";
	case LogLevel::Error: return "E";
	default: return "?";
	}
}

void Write(LogLevel level, const char *category, const char *fmt, ...) {
	char buf[4096];
	va_list args;
	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_ringEnabled.load(std::memory_order_relaxed)) {
		char line[4200];
		const int n = snprintf(line, sizeof(line), "[%s][%s] %s\n", LevelName(level), category, buf);
		if (n > 0) {
			const size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
			size_t head = g_ringHead.load(std::memory_order_relaxed);
			for (size_t i = 0; i < len; i++) g_ring[(head + i) % kRingSize] = line[i];
			head += len;
			g_ringHead.store(head, std::memory_order_release);
		}
	}
#ifdef __ANDROID__
	int prio = ANDROID_LOG_INFO;
	switch (level) {
	case LogLevel::Trace: prio = ANDROID_LOG_VERBOSE; break;
	case LogLevel::Debug: prio = ANDROID_LOG_DEBUG; break;
	case LogLevel::Info: prio = ANDROID_LOG_INFO; break;
	case LogLevel::Warn: prio = ANDROID_LOG_WARN; break;
	case LogLevel::Error: prio = ANDROID_LOG_ERROR; break;
	default: prio = ANDROID_LOG_SILENT; break;
	}
	__android_log_print(prio, "PSPC", "[%s][%s] %s", LevelName(level), category, buf);
#endif
	FILE *out = g_file ? g_file : stderr;
	fprintf(out, "[%s][%s] %s\n", LevelName(level), category, buf);
	if (g_file && level >= LogLevel::Warn) {
		fprintf(stderr, "[%s][%s] %s\n", LevelName(level), category, buf);
	}
}

void GuestOutput(const char *text, size_t len) {
	std::lock_guard<std::mutex> lock(g_mutex);
#ifdef __ANDROID__
	__android_log_print(ANDROID_LOG_INFO, "PSPC-GUEST", "%.*s", (int)len, text);
#endif
	fwrite(text, 1, len, stdout);
	fflush(stdout);
}

}  // namespace logging

void Fatal(const char *fmt, ...) {
	char buf[4096];
	va_list args;
	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	fprintf(stderr, "[FATAL] %s\n", buf);
	logging::Write(LogLevel::Error, "FATAL", "%s", buf);
	if (logging::g_crashMessageHook) logging::g_crashMessageHook(buf);
	if (logging::g_fatalHook) logging::g_fatalHook();
	logging::Shutdown();
	std::_Exit(3);
}
