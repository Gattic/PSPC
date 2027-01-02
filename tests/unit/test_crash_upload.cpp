// SPDX-License-Identifier: GPL-2.0-or-later
// Desktop crash upload queue: claim flow, payload, retry/drop policy, HTTPS-only and limits.
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "common/crash.h"
#include "common/fileutil.h"
#include "net/crash_upload.h"
#include "testing.h"

namespace {

int TestPid() {
#ifdef _WIN32
	return _getpid();
#else
	return getpid();
#endif
}

fs::path UploadTempDir(const char *name) {
	fs::path dir = fs::temp_directory_path() / ("pspc_crash_upload_" + std::to_string(TestPid()) + "_" + name);
	std::error_code ec;
	fs::remove_all(dir, ec);
	fs::create_directories(dir, ec);
	return dir;
}

void WriteReport(const fs::path &crashes, const std::string &id, const std::string &json = "{\"schema\":1}") {
	fs::path report = crashes / "reports" / id;
	std::error_code ec;
	fs::create_directories(report, ec);
	WriteTextFile(report / "report.json", json);
	WriteTextFile(report / "stack.txt", "stack");
}

bool Exists(const fs::path &p) {
	std::error_code ec;
	return fs::exists(p, ec);
}

std::string ReadText(const fs::path &p) {
	std::vector<u8> d;
	if (!ReadWholeFile(p, d)) return {};
	return std::string(d.begin(), d.end());
}

struct TransportLog {
	std::vector<std::string> urls;
	std::vector<std::string> bodies;
	int calls = 0;
};

}  // namespace

TEST(crash_bug_report_uploads_through_queue) {
	fs::path dir = UploadTempDir("bug");
	crash::Config cfg;
	cfg.dir = dir;
	cfg.process = "launcher";
	cfg.endpoint = "https://collector.example";
	cfg.home = "/home/user";
	cfg.secrets = {"SECRET_TOKEN_VALUE"};
	const std::string id = crash::WriteBugReport(cfg, "bug SECRET_TOKEN_VALUE at /home/user/x\x1b");
	CHECK(!id.empty());
	TransportLog log;
	auto transport = [&](const std::string &url, const std::string &, const std::vector<u8> &payload) {
		log.calls++;
		log.urls.push_back(url);
		log.bodies.emplace_back(payload.begin(), payload.end());
		return crash::UploadReply{true, 201};
	};
	auto result = crash::UploadPendingWithTransport(dir, "https://collector.example/", "PSPC/test", {}, {}, transport);
	CHECK(result.attempted == 1 && result.uploaded == 1 && result.failed == 0);
	CHECK(log.calls == 1 && log.urls[0] == "https://collector.example/v1/crashes");
	CHECK(log.bodies.size() == 1 && log.bodies[0].find("\"kind\":\"bug\"") != std::string::npos);
	CHECK(log.bodies[0].find("\"bug\":{\"description\":\"bug [redacted] at ~/x?\"}") != std::string::npos);
	CHECK(log.bodies[0].find("SECRET_TOKEN_VALUE") == std::string::npos);
	CHECK(log.bodies[0].find("/home/user") == std::string::npos);
	CHECK(!Exists(dir / "reports" / id) && !Exists(dir / "claim" / id));
	crash::ClearQueue(dir);
}

TEST(crash_upload_success_posts_payload_and_deletes) {
	fs::path dir = UploadTempDir("success");
	const std::string body = "{\"schema\":1,\"crash_id\":\"test-1\"}";
	WriteReport(dir, "test-1", body);
	TransportLog log;
	auto transport = [&](const std::string &url, const std::string &, const std::vector<u8> &payload) {
		log.calls++;
		log.urls.push_back(url);
		log.bodies.emplace_back(payload.begin(), payload.end());
		return crash::UploadReply{true, 201};
	};
	auto result = crash::UploadPendingWithTransport(dir, "https://collector.example/", "PSPC/test", {}, {}, transport);
	CHECK(result.attempted == 1 && result.uploaded == 1 && result.failed == 0);
	CHECK(log.calls == 1);
	CHECK(log.urls.size() == 1 && log.urls[0] == "https://collector.example/v1/crashes");
	CHECK(log.bodies.size() == 1 && log.bodies[0] == body);
	std::error_code ec;
	CHECK(!Exists(dir / "reports" / "test-1"));
	CHECK(!Exists(dir / "claim" / "test-1"));
	crash::ClearQueue(dir);
}

TEST(crash_upload_4xx_drops_report) {
	fs::path dir = UploadTempDir("drop400");
	WriteReport(dir, "bad-1", "{\"schema\":0}");
	TransportLog log;
	auto transport = [&](const std::string &, const std::string &, const std::vector<u8> &) {
		log.calls++;
		return crash::UploadReply{true, 400};
	};
	auto result = crash::UploadPendingWithTransport(dir, "https://collector.example", "PSPC/test", {}, {}, transport);
	CHECK(result.attempted == 1 && result.uploaded == 0 && result.failed == 1);
	CHECK(log.calls == 1);
	CHECK(!Exists(dir / "reports" / "bad-1"));
	CHECK(!Exists(dir / "claim" / "bad-1"));
	crash::ClearQueue(dir);
}

TEST(crash_upload_429_retries_and_bounds_attempts) {
	fs::path dir = UploadTempDir("retry429");
	WriteReport(dir, "retry-1");
	TransportLog log;
	auto transport = [&](const std::string &, const std::string &, const std::vector<u8> &) {
		log.calls++;
		return crash::UploadReply{true, 429};
	};
	for (int attempt = 1; attempt <= 6; attempt++) {
		auto result = crash::UploadPendingWithTransport(dir, "https://collector.example", "PSPC/test", {}, {}, transport);
		CHECK(result.attempted == 1 && result.uploaded == 0 && result.failed == 1);
		CHECK(Exists(dir / "reports" / "retry-1" / "report.json"));
		const std::string attempts = ReadText(dir / "reports" / "retry-1" / "attempts");
		CHECK(attempts == std::to_string(attempt) + "\n");
		CHECK(!Exists(dir / "claim" / "retry-1"));
	}
	// The seventh failed attempt drops the report.
	auto last = crash::UploadPendingWithTransport(dir, "https://collector.example", "PSPC/test", {}, {}, transport);
	CHECK(last.attempted == 1 && last.failed == 1);
	CHECK(!Exists(dir / "reports" / "retry-1"));
	CHECK(log.calls == 7);
	crash::ClearQueue(dir);
}

TEST(crash_upload_unreachable_keeps_report_for_retry) {
	fs::path dir = UploadTempDir("unreachable");
	WriteReport(dir, "unreach-1");
	TransportLog log;
	auto transport = [&](const std::string &, const std::string &, const std::vector<u8> &) {
		log.calls++;
		return crash::UploadReply{false, 0};
	};
	auto result = crash::UploadPendingWithTransport(dir, "https://collector.example", "PSPC/test", {}, {}, transport);
	CHECK(result.attempted == 1 && result.uploaded == 0 && result.failed == 1);
	CHECK(log.calls == 1);
	CHECK(Exists(dir / "reports" / "unreach-1" / "report.json"));
	CHECK(ReadText(dir / "reports" / "unreach-1" / "attempts") == "1\n");
	crash::ClearQueue(dir);
}

TEST(crash_upload_rejects_non_https_endpoint) {
	fs::path dir = UploadTempDir("httpsonly");
	WriteReport(dir, "local-1");
	TransportLog log;
	auto transport = [&](const std::string &, const std::string &, const std::vector<u8> &) {
		log.calls++;
		return crash::UploadReply{true, 201};
	};
	for (const char *endpoint : {"http://collector.example", "ftp://collector.example", "https://", "not-a-url"}) {
		auto result = crash::UploadPendingWithTransport(dir, endpoint, "PSPC/test", {}, {}, transport);
		CHECK(result.attempted == 0 && result.uploaded == 0 && result.failed == 0);
		CHECK(log.calls == 0);
		CHECK(Exists(dir / "reports" / "local-1" / "report.json"));
		CHECK(!Exists(dir / "claim" / "local-1"));
	}
	crash::ClearQueue(dir);
}

TEST(crash_upload_limits_and_empty_endpoint) {
	fs::path dir = UploadTempDir("limits");
	WriteReport(dir, "local-1");
	TransportLog log;
	auto transport = [&](const std::string &, const std::string &, const std::vector<u8> &) {
		log.calls++;
		return crash::UploadReply{true, 201};
	};
	auto local = crash::UploadPendingWithTransport(dir, "", "PSPC/test", {}, {}, transport);
	CHECK(local.attempted == 0 && local.uploaded == 0 && local.failed == 0);
	CHECK(log.calls == 0);
	CHECK(Exists(dir / "reports" / "local-1" / "report.json"));
	CHECK(!Exists(dir / "claim" / "local-1"));
	crash::ClearQueue(dir / "reports" / "local-1");

	// Oversize reports are dropped before any network request.
	std::string huge(2 * 1024 * 1024 + 1, 'x');
	WriteReport(dir, "huge-1", huge);
	auto oversized = crash::UploadPendingWithTransport(dir, "https://collector.example", "PSPC/test", {}, {}, transport);
	CHECK(oversized.attempted == 1 && oversized.uploaded == 0 && oversized.failed == 1);
	CHECK(log.calls == 0);
	CHECK(!Exists(dir / "reports" / "huge-1"));

	// Already at the attempt limit: dropped before any request.
	WriteReport(dir, "exhausted-1");
	WriteTextFile(dir / "reports" / "exhausted-1" / "attempts", "7\n");
	auto exhausted = crash::UploadPendingWithTransport(dir, "https://collector.example", "PSPC/test", {}, {}, transport);
	CHECK(exhausted.attempted == 1 && exhausted.uploaded == 0 && exhausted.failed == 1);
	CHECK(log.calls == 0);
	CHECK(!Exists(dir / "reports" / "exhausted-1"));
	crash::ClearQueue(dir);
}

TEST(crash_upload_leaves_live_claim_alone) {
	fs::path dir = UploadTempDir("claimrace");
	WriteReport(dir, "claimed-1");
	std::error_code ec;
	fs::create_directories(dir / "claim" / "claimed-1", ec);
	WriteTextFile(dir / "claim" / "claimed-1" / "report.json", "held");
	TransportLog log;
	auto transport = [&](const std::string &, const std::string &, const std::vector<u8> &) {
		log.calls++;
		return crash::UploadReply{true, 201};
	};
	auto result = crash::UploadPendingWithTransport(dir, "https://collector.example", "PSPC/test", {}, {}, transport);
	CHECK(result.attempted == 0);
	CHECK(log.calls == 0);
	CHECK(Exists(dir / "reports" / "claimed-1" / "report.json"));
	CHECK(Exists(dir / "claim" / "claimed-1" / "report.json"));
	crash::ClearQueue(dir);
}
