// SPDX-License-Identifier: GPL-2.0-or-later
//
// Opt-in crash reporting shared core: session context, bounded raw crash records, finalization,
// retention and cleanup. Platform signal/exception handlers live in crash_platform_*.cpp; the
// desktop uploader lives in src/net/crash_upload.cpp. See docs/crash-reporting-plan.md.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace crash {

struct Config {
	bool enabled = false;
	std::filesystem::path dir;  // crashes root; empty = apppaths::StateRoot()/"crashes"
	std::string process = "runtime";
	std::string endpoint;  // https endpoint override; empty = env/build default
	std::string firmware = "6.60";
	bool aot = true;
	bool plugins = true;
	int renderScale = 0;
	std::string textureFilter = "auto";
	int textureUpscale = 1;
	int windowScale = 2;
	bool fullscreen = false;
	bool vsync = true;
	std::string home;                 // user home prefix to redact
	std::vector<std::string> secrets; // values to redact (e.g. np_token)
};

struct Register {
	const char *name = nullptr;
	uint64_t value = 0;
};

struct Capture {
	const char *kind = "signal";  // signal | exception | fatal | java_exception
	int signalNumber = 0;
	const char *signalName = "";
	unsigned long exceptionCode = 0;
	uintptr_t faultAddress = 0;
	const char *message = nullptr;
	const uintptr_t *frames = nullptr;
	size_t frameCount = 0;
	const Register *registers = nullptr;
	size_t registerCount = 0;
	long threadId = 0;
	bool faultInGuestMemory = false;
};

// Session lifecycle. Start() is a no-op when cfg.enabled is false; Stop() restores handlers.
void Start(const Config &cfg);
void Stop();
bool Enabled();
std::filesystem::path DefaultDir();
std::string DefaultEndpoint();
// Returns empty for a non-empty endpoint that is not HTTPS, or a non-HTTPS default.
bool IsHttpsEndpoint(const std::string &endpoint);
std::string ResolveEndpoint(const std::string &configured);

// Context updates (normal context, thread-safe).
void SetRendererInfo(const std::string &setting, const std::string &backend, const std::string &vendor,
                     const std::string &renderer, const std::string &version, const std::string &driver);
void SetHostInfo(const std::string &sdlVersion, const std::string &videoDriver, const std::string &audioDriver);
void SetGameInfo(const std::string &id, const std::string &title, const std::string &bootMode);
void SetGuestSnapshot(const char *threadName, uint32_t uid, uint32_t pc, uint32_t ra, uint32_t sp,
                      uint32_t vblank, uint64_t uptimeMs);
// Runtime hook used by CaptureFatal to refresh the guest snapshot before writing the raw record.
void SetGuestSnapshotProvider(void (*provider)());
void RegisterModule(const std::string &name, uintptr_t base, size_t size, const std::string &buildId = {});
void RefreshModules();
void PrepareThread();

// Capture entry points. CaptureSignal is safe to call from a signal/exception handler: no
// allocation/std::filesystem; it writes the raw record and returns no path.
void CaptureSignal(const Capture &info);
// Normal-context helper that writes a raw record and returns its path.
std::filesystem::path WriteRawRecord(const Capture &info);
void CaptureFatal(const char *message);
void CaptureException(void *exceptionPointers); // Windows only; no-op elsewhere
size_t CaptureCurrentFrames(uintptr_t *frames, size_t maxFrames);

// Finalization, bounded retention, opt-out cleanup.
void FinalizePending(const std::filesystem::path &dir, const std::vector<std::string> &extraSecrets = {},
                     const std::string &home = {});

// Writes a finalized bug report into the queue: the same build, environment, runtime,
// game, guest, module, log and sanitized context as a crash report, with `bug.description`
// holding the sanitized user text in place of `crash` and `stack`. Uses the live session
// context when Start() is enabled and otherwise the supplied cfg. Returns the report ID,
// or "" when the description is empty after sanitization or writing fails.
std::string WriteBugReport(const Config &cfg, const std::string &description);
void ClearQueue(const std::filesystem::path &dir);
void Prune(const std::filesystem::path &dir);

// Platform hooks (implemented per platform file).
void InstallPlatformHandlers();
void RemovePlatformHandlers();
void PlatformRefreshModules();
void PlatformPrepareThread();
size_t PlatformCaptureFrames(uintptr_t *frames, size_t maxFrames);
std::string PlatformName();
std::string PlatformAbi();

} // namespace crash
