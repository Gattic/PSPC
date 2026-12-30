// SPDX-License-Identifier: GPL-2.0-or-later
#include "net/crash_upload.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "common/crash.h"
#include "common/fileutil.h"
#include "common/log.h"
#include "net/http_client.h"

namespace crash {
namespace {

constexpr size_t kMaxUploadBytes = 2 * 1024 * 1024;
constexpr int kMaxAttempts = 7;
constexpr auto kMaxAge = std::chrono::hours(24 * 30);
constexpr auto kStaleClaim = std::chrono::hours(1);

int ReadAttempts(const std::filesystem::path &dir) {
	std::vector<u8> data;
	const std::filesystem::path path = dir / "attempts";
	if (!ReadWholeFile(path, data)) return 0;
	std::string text(data.begin(), data.end());
	return atoi(text.c_str());
}

bool WriteAttempts(const std::filesystem::path &dir, int attempts) {
	return WriteTextFile(dir / "attempts", std::to_string(attempts) + "\n");
}

std::string ReportUrl(const std::string &endpoint) {
	std::string base = endpoint;
	while (!base.empty() && base.back() == '/') base.pop_back();
	if (base.size() >= 11 && base.compare(base.size() - 11, 11, "/v1/crashes") == 0) return base;
	return base + "/v1/crashes";
}

void CleanStaleClaims(const std::filesystem::path &claimDir, const std::filesystem::path &reports) {
	std::error_code ec;
	if (!std::filesystem::is_directory(claimDir, ec)) return;
	const auto now = std::filesystem::file_time_type::clock::now();
	for (const auto &entry : std::filesystem::directory_iterator(claimDir, ec)) {
		if (!entry.is_directory(ec)) continue;
		if (now - entry.last_write_time(ec) <= kStaleClaim) continue;
		const std::filesystem::path dest = reports / entry.path().filename();
		if (!std::filesystem::exists(dest, ec)) std::filesystem::rename(entry.path(), dest, ec);
		if (ec) std::filesystem::remove_all(entry.path(), ec);
	}
}

bool RestoreClaim(const std::filesystem::path &claim, const std::filesystem::path &reports, const std::string &id) {
	std::error_code ec;
	std::filesystem::rename(claim, reports / id, ec);
	return !ec;
}

} // namespace

UploadResult UploadPendingWithTransport(const std::filesystem::path &dir, const std::string &endpoint,
                                        const std::string &userAgent, const std::vector<std::string> &secrets,
                                        const std::string &home, const UploadTransport &transport) {
	UploadResult result;
	if (dir.empty()) return result;
	FinalizePending(dir, secrets, home);
	std::error_code ec;
	const std::filesystem::path reports = dir / "reports";
	const std::filesystem::path claimDir = dir / "claim";
	if (!std::filesystem::is_directory(reports, ec)) {
		Prune(dir);
		return result;
	}
	std::filesystem::create_directories(claimDir, ec);
	CleanStaleClaims(claimDir, reports);
	std::vector<std::string> ids;
	for (const auto &entry : std::filesystem::directory_iterator(reports, ec)) {
		if (!entry.is_directory(ec)) continue;
		const std::string id = PathToUtf8(entry.path().filename());
		if (id.find(".tmp") != std::string::npos) continue;
		ids.push_back(id);
	}
	std::sort(ids.begin(), ids.end());
	const std::string url = crash::IsHttpsEndpoint(endpoint) ? ReportUrl(endpoint) : "";
	for (const std::string &id : ids) {
		const std::filesystem::path source = reports / id;
		const std::filesystem::path claim = claimDir / id;
		if (!std::filesystem::is_directory(source, ec)) continue;
		if (std::filesystem::exists(claim, ec)) continue;  // Another process holds the claim.
		std::filesystem::rename(source, claim, ec);
		if (ec) continue;
		if (url.empty()) {
			RestoreClaim(claim, reports, id);
			continue;
		}
		result.attempted++;
		// Bounded retry/drop policy.
		std::vector<u8> body;
		if (!ReadWholeFile(claim / "report.json", body) || body.empty()) {
			std::filesystem::remove_all(claim, ec);
			result.failed++;
			continue;
		}
		const auto age = std::filesystem::file_time_type::clock::now() - std::filesystem::last_write_time(claim, ec);
		int attempts = ReadAttempts(claim);
		if (body.size() > kMaxUploadBytes || attempts >= kMaxAttempts || (age > kMaxAge && !ec)) {
			std::filesystem::remove_all(claim, ec);
			result.failed++;
			continue;
		}
		const UploadReply reply = transport ? transport(url, userAgent, body) : UploadReply{};
		bool done = false;
		bool retry = false;
		if (reply.transport_ok) {
			const int status = reply.status;
			if (status >= 200 && status < 300) {
				done = true;
				result.uploaded++;
			} else if (status == 429 || status >= 500) {
				retry = true;
			} else if (status >= 400 && status < 500) {
				done = true;
				result.failed++;
			} else {
				retry = true;
			}
		} else {
			retry = true;
		}
		if (done) {
			std::filesystem::remove_all(claim, ec);
		} else if (retry) {
			result.failed++;
			++attempts;
			if (attempts >= kMaxAttempts) {
				std::filesystem::remove_all(claim, ec);
			} else {
				WriteAttempts(claim, attempts);
				if (!RestoreClaim(claim, reports, id)) {
					// Keep the claim; a later run cleans stale claims.
				}
			}
		} else {
			RestoreClaim(claim, reports, id);
		}
	}
	Prune(dir);
	return result;
}

UploadResult UploadPending(const std::filesystem::path &dir, const std::string &endpoint, const std::string &userAgent,
                           const std::vector<std::string> &secrets, const std::string &home) {
	return UploadPendingWithTransport(
	    dir, endpoint, userAgent, secrets, home,
	    [](const std::string &url, const std::string &agent, const std::vector<u8> &body) {
		    hostnet::HttpRequestSpec spec;
		    spec.method = "POST";
		    spec.url = url;
		    spec.userAgent = agent;
		    spec.headers.push_back({"Content-Type", "application/json"});
		    spec.headers.push_back({"Accept", "application/json"});
		    spec.body = body;
		    spec.followRedirects = false;
		    spec.connectTimeoutMs = 10000;
		    spec.sendTimeoutMs = 10000;
		    spec.recvTimeoutMs = 10000;
		    hostnet::HttpExchange exchange;
		    const u32 err = exchange.Send(spec);
		    return UploadReply{err == 0, err == 0 ? exchange.status : 0};
	    });
}

void UploadPendingAsync(const std::filesystem::path &dir, const std::string &endpoint, const std::string &userAgent,
                        const std::vector<std::string> &secrets, const std::string &home) {
	std::thread([dir, endpoint, userAgent, secrets, home]() {
		try {
			UploadPending(dir, endpoint, userAgent, secrets, home);
		} catch (const std::exception &e) {
			LOGW("CRASH", "Upload flush failed: %s", e.what());
		} catch (...) {
			LOGW("CRASH", "Upload flush failed");
		}
	}).detach();
}

} // namespace crash
