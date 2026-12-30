// SPDX-License-Identifier: GPL-2.0-or-later
//
// Android HTTP/1.1 transport for HttpExchange. Plain http:// uses the bionic socket stack;
// https:// uses the platform TLS stack through the Java HttpBridge (system trust store, streaming
// response bodies). DNS, timeouts, cancellation, chunked decoding and redirects follow the
// desktop transports.
#include "net/http_client.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <jni.h>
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
#include <mutex>
#include <string>
#include <vector>

#include "common/host.h"
#include "net/http_android_bridge.h"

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

// Java HttpBridge binding. The class and method IDs stay valid for the process lifetime; only
// one Android app process runs this library, and NativeBridge.nativeInit binds it on startup.
JavaVM *g_javaVm = nullptr;
jclass g_httpBridgeClass = nullptr;
jmethodID g_httpBridgeOpen = nullptr;
jmethodID g_responseStatus = nullptr;
jmethodID g_responseStatusLine = nullptr;
jmethodID g_responseRawHeaders = nullptr;
jmethodID g_responseFinalUrl = nullptr;
jmethodID g_responseContentLength = nullptr;
jmethodID g_responseBodyFd = nullptr;
jmethodID g_responseError = nullptr;
jmethodID g_responseErrorMessage = nullptr;
jmethodID g_responseBodyError = nullptr;
jmethodID g_responseClose = nullptr;
std::mutex g_javaBindMu;

bool JavaAvailable() { return g_javaVm && g_httpBridgeClass && g_httpBridgeOpen && g_responseBodyFd; }

bool AttachJava(JNIEnv **env, bool *attached) {
	*env = nullptr;
	*attached = false;
	if (!g_javaVm) return false;
	if (g_javaVm->GetEnv(reinterpret_cast<void **>(env), JNI_VERSION_1_6) == JNI_OK) return true;
	if (g_javaVm->AttachCurrentThread(env, nullptr) != JNI_OK) return false;
	*attached = true;
	return true;
}

void DetachJava(bool attached) {
	if (attached && g_javaVm) g_javaVm->DetachCurrentThread();
}

std::string JStringToStd(JNIEnv *env, jstring value) {
	if (!value) return {};
	const char *chars = env->GetStringUTFChars(value, nullptr);
	if (!chars) return {};
	std::string out(chars);
	env->ReleaseStringUTFChars(value, chars);
	return out;
}

}  // namespace

void BindAndroidHttpJava(JNIEnv *env) {
	if (!env) return;
	std::lock_guard<std::mutex> lock(g_javaBindMu);
	if (g_httpBridgeClass) {
		env->DeleteGlobalRef(g_httpBridgeClass);
		g_httpBridgeClass = nullptr;
	}
	g_httpBridgeOpen = nullptr;
	g_responseStatus = g_responseStatusLine = g_responseRawHeaders = g_responseFinalUrl = nullptr;
	g_responseContentLength = g_responseBodyFd = g_responseError = g_responseErrorMessage = nullptr;
	g_responseBodyError = g_responseClose = nullptr;
	if (env->GetJavaVM(&g_javaVm) != JNI_OK || !g_javaVm) return;
	jclass bridge = env->FindClass("org/gattic/pspc/HttpBridge");
	if (!bridge) return;
	g_httpBridgeClass = static_cast<jclass>(env->NewGlobalRef(bridge));
	env->DeleteLocalRef(bridge);
	if (!g_httpBridgeClass) return;
	jclass response = env->FindClass("org/gattic/pspc/HttpBridge$Response");
	if (!response) return;
	g_httpBridgeOpen = env->GetStaticMethodID(
		g_httpBridgeClass, "open",
		"(Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;[BIILjava/lang/String;)Lorg/gattic/pspc/HttpBridge$Response;");
	g_responseStatus = env->GetMethodID(response, "getStatus", "()I");
	g_responseStatusLine = env->GetMethodID(response, "getStatusLine", "()Ljava/lang/String;");
	g_responseRawHeaders = env->GetMethodID(response, "getRawHeaders", "()Ljava/lang/String;");
	g_responseFinalUrl = env->GetMethodID(response, "getFinalUrl", "()Ljava/lang/String;");
	g_responseContentLength = env->GetMethodID(response, "getContentLength", "()J");
	g_responseBodyFd = env->GetMethodID(response, "getBodyFd", "()I");
	g_responseError = env->GetMethodID(response, "getError", "()I");
	g_responseErrorMessage = env->GetMethodID(response, "getErrorMessage", "()Ljava/lang/String;");
	g_responseBodyError = env->GetMethodID(response, "getBodyError", "()I");
	g_responseClose = env->GetMethodID(response, "close", "()V");
	env->DeleteLocalRef(response);
	if (env->ExceptionCheck()) env->ExceptionClear();
	if (!g_httpBridgeOpen || !g_responseStatus || !g_responseStatusLine || !g_responseRawHeaders || !g_responseFinalUrl ||
	    !g_responseContentLength || !g_responseBodyFd || !g_responseError || !g_responseErrorMessage ||
	    !g_responseBodyError || !g_responseClose) {
		env->DeleteGlobalRef(g_httpBridgeClass);
		g_httpBridgeClass = nullptr;
	}
}

struct HttpExchange::State {
	std::atomic<bool> cancelled{false};
	int fd = -1;
	bool sent = false, eof = false, chunked = false, haveContentLength = false, rawEof = false;
	bool javaBackend = false;
	int javaFd = -1;
	std::mutex javaMu;
	jobject javaResponse = nullptr;
	u64 contentRemaining = 0;
	u32 recvTimeoutMs = 30000;
	std::string raw, decoded;
	enum class Chunk { Size, Data, DataCrlf, Trailers, Done } chunk = Chunk::Size;
	u64 chunkRemaining = 0;

	~State() { CloseJava(); CloseFd(fd); }
	void CancelJavaResponse() {
		if (!javaResponse) return;
		JNIEnv *env = nullptr;
		bool attached = false;
		if (!AttachJava(&env, &attached)) return;
		env->CallVoidMethod(javaResponse, g_responseClose);
		if (env->ExceptionCheck()) env->ExceptionClear();
		DetachJava(attached);
	}
	void CloseJava() {
		std::lock_guard<std::mutex> lock(javaMu);
		if (javaResponse) {
			JNIEnv *env = nullptr;
			bool attached = false;
			if (AttachJava(&env, &attached)) {
				env->CallVoidMethod(javaResponse, g_responseClose);
				if (env->ExceptionCheck()) env->ExceptionClear();
				env->DeleteGlobalRef(javaResponse);
				DetachJava(attached);
			}
			javaResponse = nullptr;
		}
		CloseFd(javaFd);
		javaBackend = false;
	}
	int JavaBodyError() {
		JNIEnv *env = nullptr;
		bool attached = false;
		if (!AttachJava(&env, &attached)) return kErrConnection;
		jint err = 0;
		{
			std::lock_guard<std::mutex> lock(javaMu);
			if (javaResponse) {
				err = env->CallIntMethod(javaResponse, g_responseBodyError);
				if (env->ExceptionCheck()) env->ExceptionClear();
			}
		}
		DetachJava(attached);
		return err ? (int)err : kErrNone;
	}
	void Cancel() {
		cancelled.store(true);
		if (fd >= 0) shutdown(fd, SHUT_RDWR);
		std::lock_guard<std::mutex> lock(javaMu);
		CancelJavaResponse();
	}
	u32 OpenJava(HttpExchange &owner, const HttpRequestSpec &spec, const std::string &url, const std::string &method,
	             const std::vector<u8> &body, bool *follow, std::string *location);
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

u32 HttpExchange::State::OpenJava(HttpExchange &owner, const HttpRequestSpec &spec, const std::string &url,
                                   const std::string &method, const std::vector<u8> &body, bool *follow,
                                   std::string *location) {
	if (!JavaAvailable()) return kErrSecure;
	CloseJava();
	JNIEnv *env = nullptr;
	bool attached = false;
	if (!AttachJava(&env, &attached)) return kErrSecure;
	auto fail = [&](u32 error) {
		if (env->ExceptionCheck()) env->ExceptionClear();
		DetachJava(attached);
		return error;
	};
	std::vector<std::string> headerNames, headerValues;
	if (!spec.userAgent.empty()) {
		headerNames.push_back("User-Agent");
		headerValues.push_back(spec.userAgent);
	}
	for (const auto &[name, value] : spec.headers) {
		headerNames.push_back(name);
		headerValues.push_back(value);
	}
	jclass stringClass = env->FindClass("java/lang/String");
	if (!stringClass) return fail(kErrOther);
	jobjectArray jnames = env->NewObjectArray((jsize)headerNames.size(), stringClass, nullptr);
	jobjectArray jvalues = env->NewObjectArray((jsize)headerValues.size(), stringClass, nullptr);
	env->DeleteLocalRef(stringClass);
	if (!jnames || !jvalues) return fail(kErrOther);
	for (size_t i = 0; i < headerNames.size(); ++i) {
		jstring n = env->NewStringUTF(headerNames[i].c_str());
		jstring v = env->NewStringUTF(headerValues[i].c_str());
		env->SetObjectArrayElement(jnames, (jsize)i, n);
		env->SetObjectArrayElement(jvalues, (jsize)i, v);
		env->DeleteLocalRef(n);
		env->DeleteLocalRef(v);
	}
	jstring jmethod = env->NewStringUTF(method.c_str());
	jstring jurl = env->NewStringUTF(url.c_str());
	jbyteArray jbody = nullptr;
	if (!body.empty()) {
		jbody = env->NewByteArray((jsize)body.size());
		if (jbody) env->SetByteArrayRegion(jbody, 0, (jsize)body.size(), reinterpret_cast<const jbyte *>(body.data()));
	}
	jstring jconnect = spec.connectAddress.empty() ? nullptr : env->NewStringUTF(spec.connectAddress.c_str());
	const int connectTimeout = std::max(spec.resolveTimeoutMs ? (int)spec.resolveTimeoutMs : 60000,
	                                   spec.connectTimeoutMs ? (int)spec.connectTimeoutMs : 60000);
	jobject response = env->CallStaticObjectMethod(g_httpBridgeClass, g_httpBridgeOpen, jmethod, jurl, jnames, jvalues,
	                                               jbody, (jint)connectTimeout, (jint)recvTimeoutMs, jconnect);
	env->DeleteLocalRef(jmethod);
	env->DeleteLocalRef(jurl);
	env->DeleteLocalRef(jnames);
	env->DeleteLocalRef(jvalues);
	if (jbody) env->DeleteLocalRef(jbody);
	if (jconnect) env->DeleteLocalRef(jconnect);
	if (env->ExceptionCheck() || !response) return fail(kErrOther);
	jint error = env->CallIntMethod(response, g_responseError);
	if (env->ExceptionCheck()) {
		env->DeleteLocalRef(response);
		return fail(kErrOther);
	}
	if (error != 0) {
		env->DeleteLocalRef(response);
		return fail((u32)error);
	}
	int parsedStatus = env->CallIntMethod(response, g_responseStatus);
	std::string parsedStatusLine = JStringToStd(env, (jstring)env->CallObjectMethod(response, g_responseStatusLine));
	std::string responseHeaders = JStringToStd(env, (jstring)env->CallObjectMethod(response, g_responseRawHeaders));
	std::string responseUrl = JStringToStd(env, (jstring)env->CallObjectMethod(response, g_responseFinalUrl));
	jint responseFd = env->CallIntMethod(response, g_responseBodyFd);
	if (env->ExceptionCheck()) {
		env->DeleteLocalRef(response);
		return fail(kErrOther);
	}
	jobject global = env->NewGlobalRef(response);
	env->DeleteLocalRef(response);
	if (!global) return fail(kErrOther);
	{
		std::lock_guard<std::mutex> lock(javaMu);
		javaResponse = global;
		javaFd = responseFd;
		javaBackend = true;
	}
	DetachJava(attached);
	if (cancelled.load()) {
		CloseJava();
		return kErrCancelled;
	}
	raw.clear();
	decoded.clear();
	eof = false;
	chunked = false;
	haveContentLength = false;
	contentRemaining = 0;
	owner.status = parsedStatus;
	owner.statusLine = parsedStatusLine;
	owner.rawHeaders = responseHeaders;
	owner.finalUrl = responseUrl.empty() ? url : responseUrl;
	size_t blank = responseHeaders.find("\r\n\r\n");
	const std::string head = responseHeaders.substr(0, blank == std::string::npos ? responseHeaders.size() : blank);
	u32 parseError = kErrNone;
	if (!ParseHeaders(head, method, &owner.status, &owner.statusLine, follow, location, &parseError)) {
		CloseJava();
		return parseError;
	}
	chunked = false;
	owner.haveContentLength = haveContentLength;
	owner.contentLength = contentRemaining;
	return kErrNone;
}

HttpExchange::HttpExchange() : state_(std::make_unique<State>()) {}
HttpExchange::~HttpExchange() = default;
void HttpExchange::Cancel() { state_->Cancel(); }

u32 HttpExchange::Send(const HttpRequestSpec &spec) {
	auto &s = *state_;
	s.cancelled.store(false);
	s.CloseJava();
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
		if (parsed.scheme == "https") {
			s.CloseJava();
			bool follow = false;
			std::string location;
			const u32 error = s.OpenJava(*this, spec, url, method, body, &follow, &location);
			if (error) return error;
			if (follow && spec.followRedirects) {
				const std::string next = AbsoluteLocation(parsed, location);
				if (status == 303) { method = "GET"; body.clear(); }
				url = next;
				continue;
			}
			s.sent = true;
			return 0;
		}
		if (parsed.scheme != "http") return kErrUnknownScheme;
		s.CloseJava();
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
	if (s.javaBackend) {
		for (;;) {
			if (s.cancelled.load()) return kErrCancelled;
			if (s.eof) return 0;
			int bodyFd = -1;
			{
				std::lock_guard<std::mutex> lock(s.javaMu);
				bodyFd = s.javaFd;
			}
			if (bodyFd < 0) return kErrBadResponse;
			const u64 now = hostsys::MonotonicUs();
			if (now >= deadline) return kErrTimeout;
			const int left = (int)std::min<u64>((deadline - now + 999) / 1000, 100);
			pollfd p{bodyFd, POLLIN, 0};
			const int r = poll(&p, 1, left);
			if (r == 0) continue;
			if (r < 0) {
				if (errno == EINTR) continue;
				return kErrConnection;
			}
			if (p.revents & (POLLERR | POLLNVAL)) {
				return s.cancelled.load() ? kErrCancelled : kErrConnection;
			}
			const ssize_t n = read(bodyFd, buf, size);
			if (n > 0) {
				*got = (u32)n;
				if (s.haveContentLength) {
					if ((u64)n >= s.contentRemaining) {
						s.contentRemaining = 0;
						s.eof = true;
					} else {
						s.contentRemaining -= (u64)n;
					}
				}
				return 0;
			}
			if (n == 0) {
				const int bodyError = s.JavaBodyError();
				if (bodyError) return (u32)bodyError;
				if (s.haveContentLength && s.contentRemaining != 0) return kErrBadResponse;
				s.eof = true;
				return 0;
			}
			if (errno == EINTR) continue;
			return s.cancelled.load() ? kErrCancelled : kErrConnection;
		}
	}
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
	case kErrSecure: return "Secure connection failed";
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
