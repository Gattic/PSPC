// SPDX-License-Identifier: GPL-2.0-or-later
// Windows crash capture: unhandled exception filter and raw record writer. Stack-overflow
// capture is handed off to the existing crash fiber in runtime/core/backtrace.cpp, which calls
// crash::CaptureException with the exception pointers.
#include "common/crash.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <tlhelp32.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace crash {
namespace {

LPTOP_LEVEL_EXCEPTION_FILTER g_oldFilter = nullptr;
bool g_filterInstalled = false;

std::string WideToUtf8(const wchar_t *w) {
	if (!w) return {};
	const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 1) return {};
	std::string out((size_t)(n - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n - 1, nullptr, nullptr);
	return out;
}

std::string Basename(const std::string &path) {
	size_t slash = path.find_last_of("/\\");
	return slash == std::string::npos ? path : path.substr(slash + 1);
}

LONG WINAPI UnhandledFilter(EXCEPTION_POINTERS *ep) {
	if (ep && !IsDebuggerPresent()) CaptureException(ep);
	return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

std::string PlatformName() { return "windows"; }

std::string PlatformAbi() {
#if defined(_M_X64) || defined(__x86_64__)
	return "x86_64";
#elif defined(_M_ARM64) || defined(__aarch64__)
	return "arm64";
#else
	return "unknown";
#endif
}

void PlatformRefreshModules() {
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
	if (snap == INVALID_HANDLE_VALUE) return;
	MODULEENTRY32W me{};
	me.dwSize = sizeof(me);
	if (Module32FirstW(snap, &me)) {
		do {
			const std::string name = Basename(WideToUtf8(me.szModule));
			char build[80];
			snprintf(build, sizeof(build), "%lx-%llx", (unsigned long)me.th32ModuleID, (unsigned long long)me.modBaseSize);
			RegisterModule(name, (uintptr_t)me.modBaseAddr, (size_t)me.modBaseSize, build);
		} while (Module32NextW(snap, &me));
	}
	CloseHandle(snap);
}

void PlatformPrepareThread() {}

size_t PlatformCaptureFrames(uintptr_t *frames, size_t maxFrames) {
	if (!frames || maxFrames == 0) return 0;
	void *raw[64] = {};
	const size_t n = CaptureStackBackTrace(0, (DWORD)(maxFrames < 64 ? maxFrames : 64), raw, nullptr);
	for (size_t i = 0; i < n; i++) frames[i] = (uintptr_t)raw[i];
	return n;
}

void CaptureException(void *exceptionPointers) {
	if (!Enabled()) return;
	auto *ep = (EXCEPTION_POINTERS *)exceptionPointers;
	if (!ep || !ep->ExceptionRecord) return;
	uintptr_t frames[64] = {};
	const DWORD frameCount = RtlCaptureStackBackTrace(0, 64, (PVOID *)frames, nullptr);
	Register regs[24];
	size_t regCount = 0;
	auto addReg = [&](const char *name, uint64_t value) { if (regCount < 24) regs[regCount++] = {name, value}; };
	if (ep->ContextRecord) {
		const CONTEXT &ctx = *ep->ContextRecord;
#if defined(_M_X64)
		addReg("rip", (uint64_t)ctx.Rip);
		addReg("rsp", (uint64_t)ctx.Rsp);
		addReg("rbp", (uint64_t)ctx.Rbp);
		addReg("rax", (uint64_t)ctx.Rax);
		addReg("rbx", (uint64_t)ctx.Rbx);
		addReg("rcx", (uint64_t)ctx.Rcx);
		addReg("rdx", (uint64_t)ctx.Rdx);
		addReg("rsi", (uint64_t)ctx.Rsi);
		addReg("rdi", (uint64_t)ctx.Rdi);
		addReg("r8", (uint64_t)ctx.R8);
		addReg("r9", (uint64_t)ctx.R9);
		addReg("r10", (uint64_t)ctx.R10);
		addReg("r11", (uint64_t)ctx.R11);
		addReg("r12", (uint64_t)ctx.R12);
		addReg("r13", (uint64_t)ctx.R13);
		addReg("r14", (uint64_t)ctx.R14);
		addReg("r15", (uint64_t)ctx.R15);
#elif defined(_M_ARM64)
		addReg("pc", (uint64_t)ctx.Pc);
		addReg("sp", (uint64_t)ctx.Sp);
		addReg("x29", (uint64_t)ctx.Fp);
		addReg("x30", (uint64_t)ctx.Lr);
#endif
	}
	Capture c;
	c.kind = "exception";
	c.exceptionCode = (unsigned long)ep->ExceptionRecord->ExceptionCode;
	c.faultAddress = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
	if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
	    ep->ExceptionRecord->NumberParameters >= 2) {
		c.faultAddress = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
	}
	c.threadId = (long)GetCurrentThreadId();
	c.frames = frames;
	c.frameCount = frameCount;
	c.registers = regs;
	c.registerCount = regCount;
	CaptureSignal(c);
}

void InstallPlatformHandlers() {
	if (g_filterInstalled) return;
	g_oldFilter = SetUnhandledExceptionFilter(UnhandledFilter);
	g_filterInstalled = true;
}

void RemovePlatformHandlers() {
	if (!g_filterInstalled) return;
	SetUnhandledExceptionFilter(g_oldFilter);
	g_filterInstalled = false;
}

} // namespace crash
#endif // _WIN32
