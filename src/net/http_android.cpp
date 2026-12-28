// SPDX-License-Identifier: GPL-2.0-or-later
//
// Android HTTP/1.1 transport for HttpExchange. Plain http:// uses the bionic socket stack;
// https:// reports HttpFailure::Secure until a TLS backend is supplied. DNS, timeouts,
// cancellation, chunked decoding and redirects follow the desktop transports.
#include "net/http_client.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "common/host.h"

namespace hostnet {
namespace {

enum : u32 {
	kErrNone = 0,
	kErrResolve = 1001,
	kErrConnect,
	kErrConnection,
	kErrTimeout,
	kErrCancelled,
	kErrBadResponse,
	kErrInvalidUrl,
	kErrUnknownScheme,
	kErrSecure,
	kErrOther,
};

struct Url {
	std::string scheme, host, port, path;
};

std::string Lower(std::string s) {
	for (char &c : s) c = (char)std::tolower((unsigned char)c);
	return s;
}

bool ParseUrl(const std::string &text, Url *url) {
	const size_t schemeEnd = text.find("://");
	if (schemeEnd == std::string::npos) return false;
	url->scheme = Lower(text.substr(0, schemeEnd));
	if (url->scheme != "http" && url->scheme != "https") return false;
	const size_t pos = schemeEnd + 3;
	const size_t slash = text.find('/', pos);
	const std::string authority = text.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
	url->path = slash == std::string::npos ? "/" : text.substr(slash);
	if (authority.empty()) return false;
	if (authority[0] == '[') {
		const size_t close = authority.find(']');
		if (close == std::string::npos) return false;
		url->host = authority.substr(1, close - 1);
		if (close + 1 < authority.size() && authority[close + 1] == ':') url->port = authority.substr(close + 2);
	} else {
		const size_t colon = authority.rfind(':');
		if (colon != std::string::npos && authority.find(':') == colon) {
			url->host = authority.substr(0, colon);
			url->port = authority.substr(colon + 1);
		} else {
			url->host = authority;
		}
	}
	if (url->host.empty()) return false;
	if (url->port.empty()) url->port = url->scheme == "https" ? "443" : "80";
	return true;
}

bool SplitHostPort(const std::string &text, std::string *host, std::string *port, const std::string &defaultPort) {
	if (text.empty()) return false;
	if (text[0] == '[') {
		const size_t close = text.find(']');
		if (close == std::string::npos) return false;
		*host = text.substr(1, close - 1);
		*port = close + 1 < text.size() && text[close + 1] == ':' ? text.substr(close + 2) : defaultPort;
		return true;
	}
	const size_t colon = text.rfind(':');
	if (colon != std::string::npos && text.find(':') == colon) {
		*host = text.substr(0, colon);
		*port = text.substr(colon + 1);
	} else {
		*host = text;
		*port = defaultPort;
	}
	return !host->empty() && !port->empty();
}

void CloseFd(int &fd) {
	if (fd >= 0) {
		close(fd);
		fd = -1;
	}
}

bool Connect(const std::string &host, const std::string &port, u32 timeoutMs, const std::atomic<bool> &cancelled,
             int *outFd, u32 *error) {
	addrinfo hints{};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	addrinfo *result = nullptr;
	if (getaddrinfo(host.c_str(), port.c_str(), &hints, &result) != 0 || !result) {
		*error = kErrResolve;
		return false;
	}
	bool timedOut = false;
	for (addrinfo *ai = result; ai; ai = ai->ai_next) {
		int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
		if (fd < 0) continue;
		const int flags = fcntl(fd, F_GETFL, 0);
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
		int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
		if (rc != 0 && errno == EINPROGRESS) {
			const u64 deadline = hostsys::MonotonicUs() + (u64)timeoutMs * 1000;
			pollfd p{fd, POLLOUT, 0};
			int pr = 0;
			while (!cancelled.load()) {
				u64 now = hostsys::MonotonicUs();
				if (now >= deadline) { timedOut = true; pr = 0; break; }
				const int left = (int)std::min<u64>((deadline - now + 999) / 1000, 100);
				pr = poll(&p, 1, left);
				if (pr > 0) break;
				if (pr < 0 && errno != EINTR) break;
			}
			if (pr <= 0) {
				close(fd);
				continue;
			}
			int soError = 0;
			socklen_t len = sizeof(soError);
			if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soError, &len) != 0 || soError != 0) {
				close(fd);
				continue;
			}
		} else if (rc != 0) {
			close(fd);
			continue;
		}
		fcntl(fd, F_SETFL, flags);
		*outFd = fd;
		freeaddrinfo(result);
		return true;
	}
	freeaddrinfo(result);
	*error = cancelled.load() ? kErrCancelled : timedOut ? kErrTimeout : kErrConnect;
	return false;
}

bool SendAll(int fd, const char *data, size_t size, u32 timeoutMs, const std::atomic<bool> &cancelled, u32 *error) {
	const u64 deadline = hostsys::MonotonicUs() + (u64)timeoutMs * 1000;
	while (size > 0) {
		if (cancelled.load()) { *error = kErrCancelled; return false; }
		const ssize_t n = send(fd, data, size, MSG_NOSIGNAL);
		if (n > 0) {
			data += n;
			size -= (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			const u64 now = hostsys::MonotonicUs();
			if (now >= deadline) { *error = kErrTimeout; return false; }
			pollfd p{fd, POLLOUT, 0};
			const int left = (int)std::min<u64>((deadline - now + 999) / 1000, 100);
			poll(&p, 1, left);
			continue;
		}
		*error = kErrConnection;
		return false;
	}
	return true;
}

std::string AbsoluteLocation(const Url &base, const std::string &location) {
	if (location.rfind("http://", 0) == 0 || location.rfind("https://", 0) == 0) return location;
	std::string origin = base.scheme + "://" + base.host;
	if (!((base.scheme == "http" && base.port == "80") || (base.scheme == "https" && base.port == "443")))
		origin += ":" + base.port;
	if (!location.empty() && location[0] == '/') return origin + location;
	const size_t slash = base.path.rfind('/');
	return origin + (slash == std::string::npos ? "/" : base.path.substr(0, slash + 1)) + location;
}

}  // namespace

struct HttpExchange::State {
	std::atomic<bool> cancelled{false};
	int fd = -1;
	bool sent = false, eof = false, chunked = false, haveContentLength = false, rawEof = false;
	u64 contentRemaining = 0;
	u32 recvTimeoutMs = 30000;
	std::string raw, decoded;
	enum class Chunk { Size, Data, DataCrlf, Trailers, Done } chunk = Chunk::Size;
	u64 chunkRemaining = 0;

	~State() { CloseFd(fd); }
	void Cancel() {
		cancelled.store(true);
		if (fd >= 0) shutdown(fd, SHUT_RDWR);
	}
	bool ParseHeaders(const std::string &head, const std::string &method, int *statusOut, std::string *statusLine,
	                  bool *follow, std::string *location, u32 *error) {
		const size_t lineEnd = head.find("\r\n");
		*statusLine = head.substr(0, lineEnd);
		if (statusLine->rfind("HTTP/", 0) != 0) { *error = kErrBadResponse; return false; }
		const size_t sp = statusLine->find(' ');
		*statusOut = sp == std::string::npos ? 0 : atoi(statusLine->c_str() + sp + 1);
		if (*statusOut <= 0) { *error = kErrBadResponse; return false; }
		haveContentLength = chunked = false;
		contentRemaining = 0;
		*follow = false;
		location->clear();
		size_t pos = lineEnd == std::string::npos ? head.size() : lineEnd + 2;
		while (pos < head.size()) {
			const size_t next = head.find("\r\n", pos);
			const std::string line = head.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
			pos = next == std::string::npos ? head.size() : next + 2;
			const size_t colon = line.find(':');
			if (colon == std::string::npos) continue;
			const std::string name = Lower(line.substr(0, colon));
			const std::string value = line.substr(colon + 1);
			const size_t b = value.find_first_not_of(" \t");
			const std::string v = b == std::string::npos ? "" : value.substr(b);
			if (name == "content-length") {
				char *end = nullptr;
				const unsigned long long n = strtoull(v.c_str(), &end, 10);
				if (end != v.c_str()) { haveContentLength = true; contentRemaining = (u64)n; }
			} else if (name == "transfer-encoding" && Lower(v).find("chunked") != std::string::npos) {
				chunked = true;
			} else if (name == "location") {
				*location = v;
			}
		}
		if ((*statusOut == 301 || *statusOut == 302 || *statusOut == 303 || *statusOut == 307 || *statusOut == 308) &&
		    !location->empty()) *follow = true;
		if (method == "HEAD" || *statusOut == 204 || *statusOut == 304) eof = true;
		if (haveContentLength && contentRemaining == 0) eof = true;
		return true;
	}
	bool RecvMore(const u64 deadline, u32 *error) {
		for (;;) {
			if (cancelled.load()) { *error = kErrCancelled; return false; }
			const u64 now = hostsys::MonotonicUs();
			if (now >= deadline) { *error = kErrTimeout; return false; }
			pollfd p{fd, POLLIN, 0};
			const int left = (int)std::min<u64>((deadline - now + 999) / 1000, 100);
			const int r = poll(&p, 1, left);
			if (r == 0) continue;
			if (r < 0) {
				if (errno == EINTR) continue;
				*error = kErrConnection;
				return false;
			}
			char buf[16384];
			const ssize_t n = recv(fd, buf, sizeof(buf), 0);
			if (n > 0) {
				raw.append(buf, (size_t)n);
				return true;
			}
			if (n == 0) {
				rawEof = true;
				return false;
			}
			if (errno == EINTR) continue;
			*error = (errno == EAGAIN || errno == EWOULDBLOCK) ? kErrTimeout : kErrConnection;
			return false;
		}
	}
	bool Process(u32 *error) {
		if (!chunked) {
			size_t take = raw.size();
			if (haveContentLength) take = (size_t)std::min<u64>(take, contentRemaining);
			if (take) {
				decoded.append(raw, 0, take);
				raw.erase(0, take);
				if (haveContentLength) {
					contentRemaining -= take;
					if (contentRemaining == 0) eof = true;
				}
			}
			if (rawEof && !haveContentLength) eof = true;
			return true;
		}
		for (;;) {
			switch (chunk) {
			case Chunk::Size: {
				const size_t end = raw.find("\r\n");
				if (end == std::string::npos) {
					if (rawEof) { *error = kErrBadResponse; return false; }
					return true;
				}
				u64 value = 0;
				bool any = false;
				for (size_t i = 0; i < end && raw[i] != ';'; ++i) {
					const char c = (char)std::tolower((unsigned char)raw[i]);
					if (c == ' ' || c == '\t') continue;
					if (c >= '0' && c <= '9') value = value * 16 + (u64)(c - '0');
					else if (c >= 'a' && c <= 'f') value = value * 16 + (u64)(c - 'a' + 10);
					else break;
					any = true;
				}
				if (!any) { *error = kErrBadResponse; return false; }
				raw.erase(0, end + 2);
				if (value == 0) chunk = Chunk::Trailers;
				else { chunkRemaining = value; chunk = Chunk::Data; }
				break;
			}
			case Chunk::Data: {
				if (raw.empty()) {
					if (rawEof) { *error = kErrBadResponse; return false; }
					return true;
				}
				const size_t take = (size_t)std::min<u64>(raw.size(), chunkRemaining);
				decoded.append(raw, 0, take);
				raw.erase(0, take);
				chunkRemaining -= take;
				if (chunkRemaining == 0) chunk = Chunk::DataCrlf;
				break;
			}
			case Chunk::DataCrlf: {
				if (raw.size() < 2) {
					if (rawEof) { *error = kErrBadResponse; return false; }
					return true;
				}
				raw.erase(0, 2);
				chunk = Chunk::Size;
				break;
			}
			case Chunk::Trailers: {
				const size_t end = raw.find("\r\n");
				if (end == std::string::npos) {
					if (rawEof) { *error = kErrBadResponse; return false; }
					return true;
				}
				const bool empty = end == 0;
				raw.erase(0, end + 2);
				if (empty) { chunk = Chunk::Done; eof = true; return true; }
				break;
			}
			case Chunk::Done:
				eof = true;
				return true;
			}
		}
	}
};

HttpExchange::HttpExchange() : state_(std::make_unique<State>()) {}
HttpExchange::~HttpExchange() = default;
void HttpExchange::Cancel() { state_->Cancel(); }

u32 HttpExchange::Send(const HttpRequestSpec &spec) {
	auto &s = *state_;
	s.cancelled.store(false);
	CloseFd(s.fd);
	s.sent = s.eof = s.chunked = s.haveContentLength = s.rawEof = false;
	s.contentRemaining = 0;
	s.raw.clear();
	s.decoded.clear();
	s.chunk = State::Chunk::Size;
	s.recvTimeoutMs = spec.recvTimeoutMs ? spec.recvTimeoutMs : 30000;
	status = 0;
	statusLine.clear();
	rawHeaders.clear();
	haveContentLength = false;
	contentLength = 0;
	finalUrl.clear();
	std::string method = spec.method.empty() ? "GET" : spec.method;
	std::string url = spec.url;
	std::vector<u8> body = spec.body;
	const int resolveTimeout = spec.resolveTimeoutMs ? (int)spec.resolveTimeoutMs : 60000;
	const int connectTimeout = spec.connectTimeoutMs ? (int)spec.connectTimeoutMs : 60000;
	const int sendTimeout = spec.sendTimeoutMs ? (int)spec.sendTimeoutMs : 30000;
	for (int redirects = 0; redirects <= 5; ++redirects) {
		Url parsed;
		if (!ParseUrl(url, &parsed)) return kErrInvalidUrl;
		if (parsed.scheme != "http") return kErrSecure;
		finalUrl = url;
		std::string connectHost = parsed.host;
		std::string connectPort = parsed.port;
		if (!spec.connectAddress.empty() &&
		    !SplitHostPort(spec.connectAddress, &connectHost, &connectPort, parsed.port))
			return kErrInvalidUrl;
		u32 error = kErrNone;
		CloseFd(s.fd);
		if (!Connect(connectHost, connectPort, (u32)std::max(resolveTimeout, connectTimeout), s.cancelled, &s.fd, &error)) {
			return error;
		}
		const bool includeBody = !(method == "GET" || method == "HEAD" || method == "DELETE");
		std::string request = method + " " + parsed.path + " HTTP/" + (spec.http10 ? "1.0" : "1.1") + "\r\n";
		std::string hostHeader = parsed.host;
		if (!((parsed.scheme == "http" && parsed.port == "80") || (parsed.scheme == "https" && parsed.port == "443")))
			hostHeader += ":" + parsed.port;
		request += "Host: " + hostHeader + "\r\n";
		if (!spec.userAgent.empty()) request += "User-Agent: " + spec.userAgent + "\r\n";
		request += "Accept: */*\r\n";
		for (const auto &[name, value] : spec.headers) {
			const std::string lower = Lower(name);
			if (lower == "host" || lower == "content-length") continue;
			request += name + ": " + value + "\r\n";
		}
		if (includeBody && !body.empty()) request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
		request += "Connection: close\r\n\r\n";
		if (!SendAll(s.fd, request.data(), request.size(), (u32)sendTimeout, s.cancelled, &error)) return error;
		if (includeBody && !body.empty() &&
		    !SendAll(s.fd, (const char *)body.data(), body.size(), (u32)sendTimeout, s.cancelled, &error))
			return error;
		const u64 deadline = hostsys::MonotonicUs() + (u64)s.recvTimeoutMs * 1000;
		size_t headerEnd = std::string::npos;
		while ((headerEnd = s.raw.find("\r\n\r\n")) == std::string::npos) {
			if (!s.RecvMore(deadline, &error)) return error;
		}
		const std::string head = s.raw.substr(0, headerEnd);
		s.raw.erase(0, headerEnd + 4);
		rawHeaders = head + "\r\n\r\n";
		bool follow = false;
		std::string location;
		if (!s.ParseHeaders(head, method, &status, &statusLine, &follow, &location, &error)) return error;
		haveContentLength = s.haveContentLength;
		contentLength = s.contentRemaining;
		if (follow && spec.followRedirects) {
			const std::string next = AbsoluteLocation(parsed, location);
			if (status == 303) { method = "GET"; body.clear(); }
			url = next;
			continue;
		}
		s.sent = true;
		return 0;
	}
	return kErrBadResponse;
}

u32 HttpExchange::Read(u8 *buf, u32 size, u32 *got) {
	*got = 0;
	auto &s = *state_;
	if (s.cancelled.load()) return kErrCancelled;
	if (!s.sent) return kErrBadResponse;
	if (size == 0) return 0;
	const u64 deadline = hostsys::MonotonicUs() + (u64)s.recvTimeoutMs * 1000;
	for (;;) {
		if (!s.decoded.empty()) {
			const size_t take = std::min<size_t>(size, s.decoded.size());
			memcpy(buf, s.decoded.data(), take);
			s.decoded.erase(0, take);
			*got = (u32)take;
			return 0;
		}
		if (s.eof) return 0;
		u32 error = kErrNone;
		if (!s.Process(&error)) return error;
		if (!s.decoded.empty() || s.eof) continue;
		if (s.rawEof) {
			if (!s.chunked && !s.haveContentLength) { s.eof = true; return 0; }
			return kErrBadResponse;
		}
		if (!s.RecvMore(deadline, &error)) return error;
	}
}

const char *HttpExchange::ErrorName(u32 err) {
	switch (err) {
	case kErrResolve: return "Could not resolve host";
	case kErrConnect: return "Could not connect";
	case kErrConnection: return "Connection error";
	case kErrTimeout: return "Timed out";
	case kErrCancelled: return "Cancelled";
	case kErrBadResponse: return "Bad HTTP response";
	case kErrInvalidUrl: return "Invalid URL";
	case kErrUnknownScheme: return "Unsupported protocol";
	case kErrSecure: return "HTTPS is not available on Android yet";
	default: return "HTTP error";
	}
}

HttpFailure HttpExchange::ClassifyError(u32 err) {
	switch (err) {
	case kErrResolve: return HttpFailure::Resolve;
	case kErrConnect: return HttpFailure::Connect;
	case kErrConnection: return HttpFailure::Connection;
	case kErrTimeout: return HttpFailure::Timeout;
	case kErrCancelled: return HttpFailure::Cancelled;
	case kErrBadResponse: return HttpFailure::BadResponse;
	case kErrInvalidUrl: return HttpFailure::InvalidUrl;
	case kErrUnknownScheme: return HttpFailure::UnknownScheme;
	case kErrSecure: return HttpFailure::Secure;
	default: return HttpFailure::Other;
	}
}

}  // namespace hostnet
