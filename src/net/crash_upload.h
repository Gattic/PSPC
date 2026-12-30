// SPDX-License-Identifier: GPL-2.0-or-later
// Desktop crash-report upload queue over hostnet::HttpExchange (WinHTTP on Windows, libcurl on
// Linux). Android uploads through Java instead because its native HTTP transport has no TLS.
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "common/common.h"

namespace crash {

struct UploadResult {
	int attempted = 0;
	int uploaded = 0;
	int failed = 0;
};

// Finalizes pending raw records, then uploads finalized reports to <endpoint>/v1/crashes.
// Safe to call on a background thread; never throws. Only https:// endpoints are uploaded;
// an empty or non-HTTPS endpoint only finalizes/prunes and keeps reports queued.
UploadResult UploadPending(const std::filesystem::path &dir, const std::string &endpoint, const std::string &userAgent,
                           const std::vector<std::string> &secrets = {}, const std::string &home = {});

struct UploadReply {
	bool transport_ok = false;
	int status = 0;
};

using UploadTransport = std::function<UploadReply(const std::string &url, const std::string &userAgent,
                                                   const std::vector<u8> &body)>;

// Testable upload queue with an explicit transport. Production uses UploadPending's HTTPS HTTP client.
UploadResult UploadPendingWithTransport(const std::filesystem::path &dir, const std::string &endpoint,
                                        const std::string &userAgent, const std::vector<std::string> &secrets,
                                        const std::string &home, const UploadTransport &transport);

// Runs UploadPending in a detached background thread; no-op when disabled/empty settings handled by caller.
void UploadPendingAsync(const std::filesystem::path &dir, const std::string &endpoint, const std::string &userAgent,
                        const std::vector<std::string> &secrets = {}, const std::string &home = {});

} // namespace crash
