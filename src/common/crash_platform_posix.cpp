// SPDX-License-Identifier: GPL-2.0-or-later
// Linux/Android crash signal capture: raw record on the alternate signal stack, then re-raise.
#include "common/crash.h"

#ifndef _WIN32

#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <signal.h>
#include <unistd.h>
#include <unwind.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#include "common/fileutil.h"

namespace crash {
namespace {

constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
constexpr size_t kSignalCount = sizeof(kSignals) / sizeof(kSignals[0]);
struct sigaction g_old[kSignalCount];
bool g_handlersInstalled = false;

const char *SignalName(int sig) {
	switch (sig) {
	case SIGSEGV: return "SIGSEGV";
	case SIGBUS: return "SIGBUS";
	case SIGILL: return "SIGILL";
	case SIGFPE: return "SIGFPE";
	case SIGABRT: return "SIGABRT";
	default: return "SIG?";
	}
}

struct UnwindBuf {
	uintptr_t *frames;
	size_t count;
	size_t max;
};

_Unwind_Reason_Code UnwindCallback(_Unwind_Context *ctx, void *arg) {
	auto *b = (UnwindBuf *)arg;
	if (b->count >= b->max) return _URC_END_OF_STACK;
	const uintptr_t ip = (uintptr_t)_Unwind_GetIP(ctx);
	if (ip == 0) return _URC_END_OF_STACK;
	b->frames[b->count++] = ip;
	return _URC_NO_REASON;
}

std::string BuildIdFromPhdr(const dl_phdr_info *info) {
	for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
		const ElfW(Phdr) &ph = info->dlpi_phdr[i];
		if (ph.p_type != PT_NOTE) continue;
		const auto *p = (const unsigned char *)(info->dlpi_addr + ph.p_vaddr);
		size_t remain = (size_t)ph.p_memsz;
		while (remain >= sizeof(ElfW(Nhdr))) {
			const auto *nh = (const ElfW(Nhdr) *)p;
			const size_t nameSz = (size_t)nh->n_namesz;
			const size_t descSz = (size_t)nh->n_descsz;
			const size_t total = sizeof(ElfW(Nhdr)) + ((nameSz + 3) & ~3u) + ((descSz + 3) & ~3u);
			if (total > remain) break;
			const char *name = (const char *)(p + sizeof(ElfW(Nhdr)));
			const unsigned char *desc = p + sizeof(ElfW(Nhdr)) + ((nameSz + 3) & ~3u);
			if (nh->n_type == NT_GNU_BUILD_ID && nameSz >= 3 && memcmp(name, "GNU", 3) == 0) {
				static const char kHex[] = "0123456789abcdef";
				std::string out;
				out.reserve(descSz * 2);
				for (size_t j = 0; j < descSz; j++) {
					out += kHex[desc[j] >> 4];
					out += kHex[desc[j] & 15];
				}
				return out;
			}
			p += total;
			remain -= total;
		}
	}
	return {};
}

int ModuleCallback(dl_phdr_info *info, size_t, void *) {
	if (!info || !info->dlpi_name) return 0;
	std::string path = info->dlpi_name;
	if (path.empty()) {
		path = "/proc/self/exe";
	}
	const std::string name = path == "/proc/self/exe" ? "pspc" : fs::path(path).filename().string();
	if (name.empty()) return 0;
	uintptr_t end = 0;
	for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
		const ElfW(Phdr) &ph = info->dlpi_phdr[i];
		if (ph.p_type != PT_LOAD) continue;
		const uintptr_t segEnd = (uintptr_t)(ph.p_vaddr + ph.p_memsz);
		if (segEnd > end) end = segEnd;
	}
	if (end == 0) return 0;
	RegisterModule(name, (uintptr_t)info->dlpi_addr, end, BuildIdFromPhdr(info));
	return 0;
}

void SignalHandler(int sig, siginfo_t *info, void *context) {
	uintptr_t frames[64] = {};
	UnwindBuf buf{frames, 0, 64};
	_Unwind_Backtrace(UnwindCallback, &buf);
	Register regs[24];
	size_t regCount = 0;
	auto addReg = [&](const char *name, uint64_t value) {
		if (regCount < 24) regs[regCount++] = {name, value};
	};
#if defined(__x86_64__)
	if (context) {
		auto *uc = (ucontext_t *)context;
		const greg_t *g = uc->uc_mcontext.gregs;
		addReg("rip", (uint64_t)g[REG_RIP]);
		addReg("rsp", (uint64_t)g[REG_RSP]);
		addReg("rbp", (uint64_t)g[REG_RBP]);
		addReg("rax", (uint64_t)g[REG_RAX]);
		addReg("rbx", (uint64_t)g[REG_RBX]);
		addReg("rcx", (uint64_t)g[REG_RCX]);
		addReg("rdx", (uint64_t)g[REG_RDX]);
		addReg("rsi", (uint64_t)g[REG_RSI]);
		addReg("rdi", (uint64_t)g[REG_RDI]);
		addReg("r8", (uint64_t)g[REG_R8]);
		addReg("r9", (uint64_t)g[REG_R9]);
		addReg("r10", (uint64_t)g[REG_R10]);
		addReg("r11", (uint64_t)g[REG_R11]);
		addReg("r12", (uint64_t)g[REG_R12]);
		addReg("r13", (uint64_t)g[REG_R13]);
		addReg("r14", (uint64_t)g[REG_R14]);
		addReg("r15", (uint64_t)g[REG_R15]);
	}
#elif defined(__aarch64__)
	if (context) {
		auto *uc = (ucontext_t *)context;
		addReg("pc", (uint64_t)uc->uc_mcontext.pc);
		addReg("sp", (uint64_t)uc->uc_mcontext.sp);
		addReg("x29", (uint64_t)uc->uc_mcontext.regs[29]);
		addReg("x30", (uint64_t)uc->uc_mcontext.regs[30]);
		for (int i = 0; i < 16; i++) {
			char name[8];
			snprintf(name, sizeof(name), "x%d", i);
			addReg(i < 8 ? (i == 0 ? "x0" : i == 1 ? "x1" : i == 2 ? "x2" : i == 3 ? "x3" : i == 4 ? "x4"
			                                                               : i == 5 ? "x5" : i == 6 ? "x6" : "x7")
			             : (i == 8 ? "x8" : i == 9 ? "x9" : i == 10 ? "x10" : i == 11 ? "x11" : i == 12 ? "x12"
			                                                                  : i == 13 ? "x13" : i == 14 ? "x14" : "x15"),
			       (uint64_t)uc->uc_mcontext.regs[i]);
		}
	}
#else
	(void)context;
#endif
	Capture c;
	c.kind = "signal";
	c.signalNumber = sig;
	c.signalName = SignalName(sig);
	c.faultAddress = (uintptr_t)(info ? info->si_addr : nullptr);
	c.threadId = (long)getpid();
	c.frames = frames;
	c.frameCount = buf.count;
	c.registers = regs;
	c.registerCount = regCount;
	CaptureSignal(c);
	// Restore the default action and re-raise so core dumps and the exit signal are preserved.
	struct sigaction action{};
	action.sa_handler = SIG_DFL;
	sigemptyset(&action.sa_mask);
	sigaction(sig, &action, nullptr);
	sigset_t unblock;
	sigemptyset(&unblock);
	sigaddset(&unblock, sig);
	sigprocmask(SIG_UNBLOCK, &unblock, nullptr);
	raise(sig);
	_exit(128 + sig);
}

} // namespace

std::string PlatformName() {
#ifdef __ANDROID__
	return "android";
#else
	return "linux";
#endif
}

std::string PlatformAbi() {
#if defined(__x86_64__)
	return "x86_64";
#elif defined(__aarch64__)
	return "arm64";
#else
	return "unknown";
#endif
}

void PlatformRefreshModules() { dl_iterate_phdr(ModuleCallback, nullptr); }

void PlatformPrepareThread() {
	static thread_local unsigned char signalStack[64 * 1024];
	stack_t stack{};
	stack.ss_sp = signalStack;
	stack.ss_size = sizeof(signalStack);
	stack.ss_flags = 0;
	sigaltstack(&stack, nullptr);
}

size_t PlatformCaptureFrames(uintptr_t *frames, size_t maxFrames) {
	if (!frames || maxFrames == 0) return 0;
	UnwindBuf buf{frames, 0, maxFrames};
	_Unwind_Backtrace(UnwindCallback, &buf);
	return buf.count;
}

void InstallPlatformHandlers() {
	if (g_handlersInstalled) return;
	PlatformPrepareThread();
	struct sigaction action{};
	action.sa_sigaction = SignalHandler;
	action.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&action.sa_mask);
	for (size_t i = 0; i < kSignalCount; i++) {
		sigaction(kSignals[i], &action, &g_old[i]);
	}
	g_handlersInstalled = true;
}

void RemovePlatformHandlers() {
	if (!g_handlersInstalled) return;
	for (size_t i = 0; i < kSignalCount; i++) sigaction(kSignals[i], &g_old[i], nullptr);
	g_handlersInstalled = false;
}

void CaptureException(void *) {}

} // namespace crash
#endif // !_WIN32
