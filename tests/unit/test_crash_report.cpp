// SPDX-License-Identifier: GPL-2.0-or-later
// Crash report raw capture, finalization, redaction and retention (common/crash.cpp).
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "common/crash.h"
#include "common/fileutil.h"
#include "common/json.h"
#include "common/log.h"
#include "testing.h"

namespace {

fs::path CrashTempDir(const char *name) {
#ifdef _WIN32
	const int pid = _getpid();
#else
	const int pid = getpid();
#endif
	fs::path dir = fs::temp_directory_path() / ("pspc_crash_test_" + std::to_string(pid) + "_" + name);
	std::error_code ec;
	fs::remove_all(dir, ec);
	fs::create_directories(dir, ec);
	return dir;
}

std::string ReadAll(const fs::path &p) {
	std::vector<u8> d;
	if (!ReadWholeFile(p, d)) return {};
	return std::string(d.begin(), d.end());
}

std::vector<fs::path> ReportDirs(const fs::path &crashes) {
	std::vector<fs::path> out;
	std::error_code ec;
	const fs::path reports = crashes / "reports";
	if (!fs::is_directory(reports, ec)) return out;
	for (const auto &entry : fs::directory_iterator(reports, ec))
		if (entry.is_directory(ec)) out.push_back(entry.path());
	return out;
}

#ifndef _WIN32
__attribute__((noinline)) void OverflowRecurse(volatile char *sink, int depth) {
	volatile char buffer[4096];
	buffer[0] = (char)depth;
	OverflowRecurse(sink, depth + 1);
	*sink = buffer[0];
}
#endif

crash::Config BaseConfig(const fs::path &dir, const char *process) {
	crash::Config cfg;
	cfg.enabled = true;
	cfg.dir = dir;
	cfg.process = process;
	cfg.firmware = "6.60";
	cfg.aot = false;
	cfg.plugins = true;
	cfg.renderScale = 3;
	cfg.textureFilter = "linear";
	cfg.textureUpscale = 2;
	cfg.windowScale = 2;
	cfg.fullscreen = true;
	cfg.vsync = false;
	cfg.endpoint = "https://collector.example///";
	cfg.home = "/home/alice";
	cfg.secrets = {"SECRET_TOKEN_VALUE"};
	return cfg;
}

}  // namespace

TEST(crash_endpoint_resolution) {
	CHECK(crash::ResolveEndpoint("https://x.example/") == "https://x.example");
	CHECK(crash::ResolveEndpoint("  https://y.example/path// ") == "https://y.example/path");
	CHECK(crash::ResolveEndpoint("http://x.example") == "");
	CHECK(crash::ResolveEndpoint("https://") == "");
	CHECK(crash::ResolveEndpoint("ftp://x.example") == "");
	CHECK(crash::IsHttpsEndpoint("https://x.example"));
	CHECK(!crash::IsHttpsEndpoint("http://x.example"));
#ifdef _WIN32
	_putenv_s("PSPC_CRASH_URL", "http://env.example/");
	CHECK(crash::ResolveEndpoint("") == "");
	_putenv_s("PSPC_CRASH_URL", "https://env.example/");
	CHECK(crash::ResolveEndpoint("") == "https://env.example");
	_putenv_s("PSPC_CRASH_URL", "");
#else
	setenv("PSPC_CRASH_URL", "http://env.example/", 1);
	CHECK(crash::ResolveEndpoint("") == "");
	setenv("PSPC_CRASH_URL", "https://env.example/", 1);
	CHECK(crash::ResolveEndpoint("") == "https://env.example");
	CHECK(crash::ResolveEndpoint("https://configured.example") == "https://configured.example");
	unsetenv("PSPC_CRASH_URL");
#endif
}

TEST(crash_raw_finalize_redact_and_guest) {
	fs::path dir = CrashTempDir("finalize");
	crash::Config cfg = BaseConfig(dir, "runtime");
	CHECK(!crash::Enabled());
	crash::Start(cfg);
	CHECK(crash::Enabled());
	crash::SetRendererInfo("opengl", "opengl", "Mesa", "llvmpipe", "4.5", "24.0");
	crash::SetHostInfo("2.30.0", "x11", "pulseaudio");
	crash::SetGameInfo("ULUS10041", "Test Game", "game");
	crash::SetGuestSnapshot("MainThread", 0x1000, 0x08804000, 0x08804100, 0x09fff000, 1234, 5678);
	crash::RegisterModule("pspc", 0x10000, 0x100000, "abc123");
	logging::Write(LogLevel::Info, "TEST", "token SECRET_TOKEN_VALUE at /home/alice/psp/save");

	crash::Capture info;
	info.kind = "signal";
	info.signalNumber = 11;
	info.signalName = "SIGSEGV";
	info.faultAddress = 0xdeadbeef;
	info.threadId = 42;
	const uintptr_t frames[] = {0x12345, 0x20000};
	info.frames = frames;
	info.frameCount = 2;
	const crash::Register regs[] = {{"pc", 0x12345}, {"sp", 0x7fff0000}};
	info.registers = regs;
	info.registerCount = 2;
	crash::CaptureSignal(info);
	crash::CaptureFatal("fatal SECRET_TOKEN_VALUE /home/alice/x");
	crash::Stop();

	std::error_code ec;
	CHECK(fs::is_directory(dir / "incoming", ec));
	auto reports = ReportDirs(dir);
	CHECK(reports.size() == 2);
	std::string signalJson, fatalJson, signalStack;
	for (const auto &r : reports) {
		const std::string json = ReadAll(r / "report.json");
		const std::string stack = ReadAll(r / "stack.txt");
		if (json.find("\"kind\":\"signal\"") != std::string::npos) {
			signalJson = json;
			signalStack = stack;
		} else if (json.find("\"kind\":\"fatal\"") != std::string::npos) {
			fatalJson = json;
		}
	}
	CHECK(signalJson.find("\"schema\":1") != std::string::npos);
	CHECK(signalJson.find("\"signal\":\"SIGSEGV\"") != std::string::npos);
	CHECK(signalJson.find("\"signal_number\":11") != std::string::npos);
	CHECK(signalJson.find("\"fault_address\":\"0xdeadbeef\"") != std::string::npos);
	CHECK(signalJson.find("\"backend\":\"opengl\"") != std::string::npos);
	CHECK(signalJson.find("\"video_driver\":\"x11\"") != std::string::npos);
	CHECK(signalJson.find("\"id\":\"ULUS10041\"") != std::string::npos);
	CHECK(signalJson.find("\"boot_mode\":\"game\"") != std::string::npos);
	CHECK(signalJson.find("\"uptime_ms\":5678") != std::string::npos);
	CHECK(signalJson.find("\"name\":\"pspc\"") != std::string::npos);
	CHECK(signalJson.find("\"module_offset\":\"0x2345\"") != std::string::npos);
	CHECK(signalJson.find("\"endpoint\":\"https://collector.example\"") != std::string::npos);
	CHECK(signalJson.find("http://collector.example") == std::string::npos);
	CHECK(signalJson.find("SECRET_TOKEN_VALUE") == std::string::npos);
	CHECK(signalJson.find("/home/alice") == std::string::npos);
	CHECK(signalJson.find("token [redacted] at ~/psp/save") != std::string::npos);
	CHECK(signalStack.find("kind: signal (SIGSEGV, 11)") != std::string::npos);
	CHECK(signalStack.find("pspc+0x2345") != std::string::npos);
	CHECK(fatalJson.find("\"kind\":\"fatal\"") != std::string::npos);
	CHECK(fatalJson.find("SECRET_TOKEN_VALUE") == std::string::npos);
	CHECK(fatalJson.find("fatal [redacted] ~/x") != std::string::npos);
	// Raw files are consumed by finalization.
	CHECK(fs::is_empty(dir / "incoming", ec));

	crash::ClearQueue(dir);
	CHECK(!fs::exists(dir, ec));
}

TEST(crash_restart_clears_previous_session_state) {
	fs::path dir = CrashTempDir("restart");
	crash::Config cfg = BaseConfig(dir, "runtime");
	crash::Start(cfg);
	crash::SetRendererInfo("old_renderer", "opengl", "OldVendor", "OldGPU", "1.0", "old-driver");
	crash::SetGameInfo("OLDGAME001", "Old Game Title", "game");
	crash::SetGuestSnapshot("OldThread", 0x1234, 0x08804000, 0x08804100, 0x09fff000, 1, 2);
	crash::Stop();
	crash::Start(cfg);
	crash::CaptureFatal("restart without old session state");
	crash::Stop();
	auto reports = ReportDirs(dir);
	CHECK(reports.size() == 1);
	if (!reports.empty()) {
		const std::string json = ReadAll(reports[0] / "report.json");
		CHECK(json.find("OLDGAME001") == std::string::npos);
		CHECK(json.find("Old Game Title") == std::string::npos);
		CHECK(json.find("OldThread") == std::string::npos);
		CHECK(json.find("old_renderer") == std::string::npos);
		CHECK(json.find("OldGPU") == std::string::npos);
		CHECK(json.find("\"approximate\":true") != std::string::npos);
	}
	crash::ClearQueue(dir);
}

TEST(crash_bug_report_uses_sanitized_description_and_same_context) {
	fs::path dir = CrashTempDir("bugreport");
	crash::Config cfg = BaseConfig(dir, "launcher");
	crash::Start(cfg);
	crash::SetRendererInfo("opengl", "opengl", "Mesa", "llvmpipe", "4.5", "24.0");
	crash::SetHostInfo("2.30.0", "x11", "pulseaudio");
	crash::SetGameInfo("ULUS10041", "Test Game", "game");
	crash::SetGuestSnapshot("MainThread", 0x1000, 0x08804000, 0x08804100, 0x09fff000, 1234, 5678);
	crash::RegisterModule("pspc", 0x10000, 0x100000, "abc123");
	logging::Write(LogLevel::Info, "TEST", "token SECRET_TOKEN_VALUE at /home/alice/psp/save");

	const std::string description =
	    "  Game freezes at /home/alice/save with SECRET_TOKEN_VALUE\r\n"
	    "Line two\twith \x1b[31mescape\x07 and bad utf8 \xff\n\n";
	const std::string id = crash::WriteBugReport(cfg, description);
	CHECK(!id.empty());
	CHECK(id.find(' ') == std::string::npos && id.find('/') == std::string::npos);
	const fs::path report = dir / "reports" / id / "report.json";
	CHECK(fs::exists(report));
	CHECK(!fs::exists(dir / "reports" / id / "stack.txt"));
	const std::string json = ReadAll(report);
	const json::Value parsed = json::Value::Parse(json);
	CHECK(parsed.IsObject());
	CHECK(parsed["kind"].String() == "bug");
	CHECK(parsed["bug"]["description"].String().find("Game freezes at ~/save with [redacted]") == 0);
	CHECK(!parsed.Has("stack") && !parsed.Has("crash"));
	CHECK(parsed["build"]["platform"].String().size() > 0);
	CHECK(json.find("\"schema\":1") != std::string::npos);
	CHECK(json.find("\"kind\":\"bug\"") != std::string::npos);
	CHECK(json.find("\"process\":\"launcher\"") != std::string::npos);
	CHECK(json.find("\"bug\":{\"description\":") != std::string::npos);
	CHECK(json.find("\"stack\"") == std::string::npos);
	CHECK(json.find("\"crash\"") == std::string::npos);
	CHECK(json.find("Game freezes at ~/save with [redacted]") != std::string::npos);
	CHECK(json.find("SECRET_TOKEN_VALUE") == std::string::npos);
	CHECK(json.find("/home/alice") == std::string::npos);
	CHECK(json.find("\\nLine two\\twith ?[31mescape? and bad utf8 ?") != std::string::npos);
	CHECK(json.find("\"backend\":\"opengl\"") != std::string::npos);
	CHECK(json.find("\"video_driver\":\"x11\"") != std::string::npos);
	CHECK(json.find("\"id\":\"ULUS10041\"") != std::string::npos);
	CHECK(json.find("\"name\":\"pspc\"") != std::string::npos);
	CHECK(json.find("\"uptime_ms\":5678") != std::string::npos);
	CHECK(json.find("token [redacted] at ~/psp/save") != std::string::npos);
	CHECK(json.find("\"endpoint\":\"https://collector.example\"") != std::string::npos);
	crash::Stop();

	// Empty or whitespace-only descriptions are rejected.
	CHECK(crash::WriteBugReport(cfg, "").empty());
	CHECK(crash::WriteBugReport(cfg, " \r\n\t ").empty());
	// Without an active session the supplied config still provides the context.
	const std::string standalone = crash::WriteBugReport(cfg, "standalone bug");
	CHECK(!standalone.empty());
	const std::string standaloneJson = ReadAll(dir / "reports" / standalone / "report.json");
	CHECK(standaloneJson.find("\"kind\":\"bug\"") != std::string::npos);
	CHECK(standaloneJson.find("\"firmware\":\"6.60\"") != std::string::npos);
	CHECK(standaloneJson.find("\"os\":{\"name\":") != std::string::npos);
	// Overlong descriptions are truncated safely.
	const std::string huge(20000, 'x');
	const std::string truncated = crash::WriteBugReport(cfg, huge);
	CHECK(!truncated.empty());
	const std::string truncatedJson = ReadAll(dir / "reports" / truncated / "report.json");
	CHECK(truncatedJson.find(std::string(8192, 'x')) != std::string::npos);
	CHECK(truncatedJson.find(std::string(8193, 'x')) == std::string::npos);
	crash::ClearQueue(dir);
}

TEST(crash_prune_bounds_retention) {
	fs::path dir = CrashTempDir("prune");
	std::error_code ec;
	fs::create_directories(dir / "reports", ec);
	fs::create_directories(dir / "incoming", ec);
	for (int i = 0; i < 25; i++) {
		fs::path r = dir / "reports" / ("r" + std::to_string(i));
		fs::create_directories(r, ec);
		WriteTextFile(r / "report.json", "{\"schema\":1}");
		const auto t = fs::file_time_type::clock::now() - std::chrono::hours(i);
		fs::last_write_time(r, t, ec);
	}
	crash::Prune(dir);
	auto reports = ReportDirs(dir);
	CHECK(reports.size() == 20);
	// Oldest reports (highest index) are the ones removed.
	CHECK(fs::exists(dir / "reports" / "r0"));
	CHECK(fs::exists(dir / "reports" / "r19"));
	CHECK(!fs::exists(dir / "reports" / "r20"));
	// A report older than 30 days is removed even under the count bound.
	fs::last_write_time(dir / "reports" / "r0",
	                    fs::file_time_type::clock::now() - std::chrono::hours(24 * 31), ec);
	crash::Prune(dir);
	CHECK(!fs::exists(dir / "reports" / "r0"));
	// Stale temporary raw files are removed.
	WriteTextFile(dir / "incoming" / "old.raw.tmp", "partial");
	fs::last_write_time(dir / "incoming" / "old.raw.tmp",
	                    fs::file_time_type::clock::now() - std::chrono::hours(2), ec);
	crash::Prune(dir);
	CHECK(!fs::exists(dir / "incoming" / "old.raw.tmp"));
	crash::ClearQueue(dir);
}

#ifndef _WIN32
TEST(crash_stack_overflow_captures_signal) {
	fs::path dir = CrashTempDir("stackoverflow");
	const int pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(10);
		crash::Config cfg = BaseConfig(dir, "runtime");
		crash::Start(cfg);
		volatile char sink = 0;
		OverflowRecurse(&sink, 0);
		_exit(0);
	}
	int status = 0;
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
	crash::FinalizePending(dir);
	auto reports = ReportDirs(dir);
	CHECK(reports.size() == 1);
	if (!reports.empty()) {
		const std::string json = ReadAll(reports[0] / "report.json");
		CHECK(json.find("\"kind\":\"signal\"") != std::string::npos);
		CHECK(json.find("\"signal_number\":11") != std::string::npos);
		CHECK(json.find("\"registers\":{\"") != std::string::npos);
	}
	crash::ClearQueue(dir);
}

TEST(crash_concurrent_signal_children_write_distinct_reports) {
	fs::path dir = CrashTempDir("concurrent");
	int pids[2] = {-1, -1};
	for (int i = 0; i < 2; i++) {
		pids[i] = fork();
		CHECK(pids[i] >= 0);
		if (pids[i] == 0) {
			alarm(10);
			crash::Config cfg = BaseConfig(dir, "runtime");
			crash::Start(cfg);
			crash::SetGameInfo(i == 0 ? "CONCUR0001" : "CONCUR0002", "Concurrent Game", "game");
			raise(SIGSEGV);
			_exit(0);
		}
	}
	for (int i = 0; i < 2; i++) {
		int status = 0;
		CHECK(waitpid(pids[i], &status, 0) == pids[i]);
		CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
	}
	crash::FinalizePending(dir);
	auto reports = ReportDirs(dir);
	CHECK(reports.size() == 2);
	std::string ids;
	for (const auto &r : reports) ids += ReadAll(r / "report.json");
	CHECK(ids.find("CONCUR0001") != std::string::npos);
	CHECK(ids.find("CONCUR0002") != std::string::npos);
	crash::ClearQueue(dir);
}

TEST(crash_signal_handler_finalizes_next_start) {
	fs::path dir = CrashTempDir("signal");
	const int pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		crash::Config cfg = BaseConfig(dir, "runtime");
		crash::Start(cfg);
		crash::SetGameInfo("TEST00001", "Signal Game", "game");
		raise(SIGSEGV);
		_exit(0);
	}
	int status = 0;
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
	std::error_code ec;
	CHECK(fs::is_directory(dir / "incoming", ec));
	// What the next launch (or launcher) does.
	crash::FinalizePending(dir, {"SECRET_TOKEN_VALUE"}, "/home/alice");
	auto reports = ReportDirs(dir);
	CHECK(reports.size() == 1);
	if (!reports.empty()) {
		const std::string json = ReadAll(reports[0] / "report.json");
		CHECK(json.find("\"kind\":\"signal\"") != std::string::npos);
		CHECK(json.find("\"signal_number\":11") != std::string::npos);
		CHECK(json.find("\"fault_address\"") != std::string::npos);
		CHECK(json.find("\"stack\":[") != std::string::npos);
		CHECK(json.find("\"stack\":[{\"frame\":0") != std::string::npos);
		CHECK(json.find("\"modules\":[{\"name\"") != std::string::npos);
		CHECK(json.find("\"game\":{\"id\":\"TEST00001\"") != std::string::npos);
	}
	crash::ClearQueue(dir);
}
#endif
