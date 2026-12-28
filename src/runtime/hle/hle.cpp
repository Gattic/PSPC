// SPDX-License-Identifier: GPL-2.0-or-later
#include "runtime/hle/hle.h"

#include <algorithm>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "allegrex/guestmem.h"
#include "common/fp_control.h"
#include "common/log.h"
#include "runtime/core/cpu.h"
#include "runtime/core/dispatch.h"
#include "runtime/core/interp.h"
#include "runtime/core/memory.h"
#include "runtime/kernel/scheduler.h"
#include "runtime/kernel/sysmem.h"

namespace hle {

namespace {

struct Library {
	std::string name;
	std::unordered_map<u32, HleFunction> funcs;
};

struct SyscallEntry {
	std::string library;
	u32 nid = 0;
	const HleFunction *func = nullptr;  // nullptr => unimplemented
	std::string name;
	u64 calls = 0;
	bool warned = false;
	u32 redirect = 0;  // guest function replacing this syscall (sctrlHENPatchSyscall)
};

std::map<std::string, Library> g_libs;
std::deque<SyscallEntry> g_syscalls;  // index = syscall code (deque: stable references)
std::map<std::pair<std::string, u32>, u32> g_codeByImport;
std::unordered_map<u64, std::string> g_nidNames;  // (libhash<<32|nid) and (0<<32|nid)
const SyscallEntry *g_current = nullptr;
u32 g_currentCallerPc = 0;

u64 LibKey(const std::string &lib, u32 nid) {
	u32 h = 2166136261u;
	for (char ch : lib) h = (h ^ (u8)ch) * 16777619u;
	return ((u64)h << 32) | nid;
}

u32 CodeFor(const std::string &library, u32 nid) {
	auto key = std::make_pair(library, nid);
	auto it = g_codeByImport.find(key);
	if (it != g_codeByImport.end()) return it->second;
	SyscallEntry e;
	e.library = library;
	e.nid = nid;
	e.func = FindFunction(library, nid);
	e.name = e.func ? e.func->name : NidName(library, nid);
	u32 code = (u32)g_syscalls.size();
	if (code >= cpu::SYSCALL_MAGIC_RETURN) Fatal("Out of syscall codes");
	g_syscalls.push_back(e);
	g_codeByImport[key] = code;
	return code;
}

void StubThunk(Ctx *c) {
	// The stub's second word is "syscall CODE"; run it as if executed in the jr delay slot.
	u32 stub = c->pc;
	u32 w = GRead32(stub + 4);
	if (GRead32(stub) != 0x03E00008 || (w & 0xFC00003F) != 0x0C) {
		// The guest rewrote the stub (a plugin hooking an import with "j hook"): from now on
		// the stub is ordinary guest code.
		dispatch::UnregisterRange(stub, 8);
		interp::Run(c, stub, c->r[31], c->r[29]);
		return;
	}
	Syscall(c, w, stub + 4);
}

}  // namespace

void Init() {
	g_syscalls.clear();
	g_codeByImport.clear();
	g_syscalls.push_back(SyscallEntry{"(reserved)", 0, nullptr, "(reserved)"});
}

void RegisterModule(const char *library, const HleFunction *funcs, size_t count) {
	Library &lib = g_libs[library];
	lib.name = library;
	for (size_t i = 0; i < count; i++) {
		if (lib.funcs.count(funcs[i].nid)) LOGW("HLE", "Duplicate NID %08x in %s", funcs[i].nid, library);
		lib.funcs[funcs[i].nid] = funcs[i];
	}
}

const HleFunction *FindFunction(const std::string &library, u32 nid) {
	auto it = g_libs.find(library);
	if (it == g_libs.end()) return nullptr;
	auto f = it->second.funcs.find(nid);
	if (f == it->second.funcs.end()) return nullptr;
	return &f->second;
}

bool IsLibraryKnown(const std::string &library) { return g_libs.count(library) != 0; }

u32 GetSyscallCode(const std::string &library, u32 nid) { return CodeFor(library, nid); }

void PatchImportStub(u32 stubAddr, const std::string &library, u32 nid) {
	u32 code = CodeFor(library, nid);
	GWrite32(stubAddr, 0x03E00008);               // jr ra
	GWrite32(stubAddr + 4, (code << 6) | 0x0C);   // syscall code
	dispatch::Register(stubAddr, &StubThunk);
}

void PatchImportStubToGuest(u32 stubAddr, const std::string &library, u32 nid, u32 target) {
	GWrite32(stubAddr, 0x08000000 | ((target >> 2) & 0x03FFFFFF));  // j target
	GWrite32(stubAddr + 4, 0);
	if (HostFn fn = dispatch::Lookup(target)) {
		dispatch::RegisterNative(stubAddr, fn, dispatch::LookupBody(target));
	} else {
		dispatch::UnregisterRange(stubAddr, 8);
	}
	(void)library;
	(void)nid;
}

namespace detail {
u32 StackArgWord(const Ctx *c, int index) {
	u32 a = c->r[29] + 4u * (u32)index;
	return mem::IsValidRange(a, 4) ? GRead32(a) : 0;
}
}  // namespace detail

void Syscall(Ctx *c, u32 insn, u32 pc) {
	u32 code = (insn >> 6) & 0xFFFFF;
	if (code == cpu::SYSCALL_MAGIC_RETURN) {
		Fatal("Executed the host-call return stub (pc=%08x ra=%08x): guest code returned past its caller", pc,
		      c->r[31]);
	}
	if (code >= g_syscalls.size()) {
		LOGE("HLE", "Unknown syscall code %05x at %08x", code, pc);
		c->r[2] = 0x80020001;
		return;
	}
	SyscallEntry &e = g_syscalls[code];
	e.calls++;
	if (kernel::PspThread *t = sched::InInterrupt() ? nullptr : sched::Current()) {
		const bool repeats = t->lastHleCall == &e;
		t->lastHleCall = &e;
		if (t->deferredAction && !repeats) {
			auto fn = std::move(t->deferredAction);
			t->deferredAction = nullptr;
			fn();
		}
	}
	// A syscall breaks an ll/sc pair (cpu/lsu/llsc), and native code runs in the default FP mode.
	c->llbit = 0;
	const unsigned guestCsr = fp::GetControl();
	fp::SetControl(fp::kDefault);
	const SyscallEntry *prev = g_current;
	u32 prevPc = g_currentCallerPc;
	g_current = &e;
	g_currentCallerPc = c->r[31] - 8;
	if (e.redirect) {
		dispatch::Call(c, e.redirect);
	} else if (e.func && e.func->fn) {
		if (logging::g_level <= LogLevel::Trace) {
			LOGT("HLE", "%s(%08x, %08x, %08x, %08x, %08x, %08x) from %08x", e.name.c_str(), c->r[4], c->r[5], c->r[6],
			     c->r[7], c->r[8], c->r[9], c->r[31]);
		}
		e.func->fn(c);
		if (logging::g_level <= LogLevel::Trace) LOGT("HLE", "  %s -> %08x", e.name.c_str(), c->r[2]);
		// The firmware leaves the caller-saved registers it used holding garbage; games that read
		// them anyway behave as on hardware (misc/deadbeef, same set as PPSSPP).
		c->r[1] = 0xDEADBEEF;
		for (int r = 4; r <= 15; r++) c->r[r] = 0xDEADBEEF;
		c->r[24] = c->r[25] = 0xDEADBEEF;
		c->hi = c->lo = 0xDEADBEEF;
	} else {
		if (!e.warned) {
			e.warned = true;
			LOGW("HLE", "Unimplemented %s::%s (NID %08x) called from %08x (a0=%08x a1=%08x a2=%08x)", e.library.c_str(),
			     e.name.c_str(), e.nid, c->r[31] - 8, c->r[4], c->r[5], c->r[6]);
		}
		c->r[2] = 0;
	}
	g_current = prev;
	g_currentCallerPc = prevPc;
	fp::SetControl(guestCsr);
}

bool AddAlias(const std::string &library, u32 aliasNid, u32 targetNid) {
	auto it = g_libs.find(library);
	if (it == g_libs.end()) return false;
	auto &funcs = it->second.funcs;
	if (funcs.count(aliasNid)) return false;
	auto t = funcs.find(targetNid);
	if (t == funcs.end()) return false;
	HleFunction f = t->second;
	f.nid = aliasNid;
	funcs[aliasNid] = f;
	return true;
}

u32 MakeGuestStub(const std::string &library, u32 nid) {
	if (!FindFunction(library, nid)) return 0;
	static std::map<std::pair<std::string, u32>, u32> stubs;
	auto key = std::make_pair(library, nid);
	auto it = stubs.find(key);
	if (it != stubs.end()) return it->second;
	u32 addr = kernel::AllocKernelMemory(8, "hle stub");
	PatchImportStub(addr, library, nid);
	stubs[key] = addr;
	return addr;
}

bool RedirectStubToGuest(u32 stubAddr, u32 target) {
	if (!mem::IsValidRange(stubAddr, 8)) return false;
	u32 w = GRead32(stubAddr + 4);
	if ((w & 0xFC00003F) != 0x0C) return false;
	u32 code = (w >> 6) & 0xFFFFF;
	if (code == 0 || code >= g_syscalls.size()) return false;
	g_syscalls[code].redirect = target;
	return true;
}

void LoadNidDatabase(const std::filesystem::path &csv) {
	std::ifstream in(csv);
	if (!in) return;
	std::string line;
	bool first = true;
	size_t n = 0;
	while (std::getline(in, line)) {
		if (first) {
			first = false;
			if (line.rfind("library", 0) == 0) continue;
		}
		std::stringstream ss(line);
		std::string lib, nidStr, name;
		if (!std::getline(ss, lib, ',') || !std::getline(ss, nidStr, ',') || !std::getline(ss, name, ',')) continue;
		u32 nid = (u32)strtoul(nidStr.c_str(), nullptr, 16);
		g_nidNames[LibKey(lib, nid)] = name;
		g_nidNames.emplace((u64)nid, name);
		n++;
	}
	LOGI("HLE", "Loaded %zu NID names from %s", n, csv.string().c_str());
}

std::string NidName(const std::string &library, u32 nid) {
	auto it = g_nidNames.find(LibKey(library, nid));
	if (it != g_nidNames.end()) return it->second;
	it = g_nidNames.find((u64)nid);
	if (it != g_nidNames.end()) return it->second;
	char buf[32];
	snprintf(buf, sizeof(buf), "unknown_%08x", nid);
	return buf;
}

const char *CurrentFunctionName() { return g_current ? g_current->name.c_str() : "(none)"; }
u32 CurrentCallerPc() { return g_currentCallerPc; }

bool DeferToNextCall(std::function<void()> fn) {
	kernel::PspThread *t = sched::InInterrupt() ? nullptr : sched::Current();
	if (!t) return false;
	t->deferredAction = std::move(fn);
	return true;
}

void SetReturnU64(Ctx *c, u64 v) {
	c->r[2] = (u32)v;
	c->r[3] = (u32)(v >> 32);
}

void DumpUnimplementedStats() {
	std::vector<const SyscallEntry *> v;
	for (const auto &e : g_syscalls)
		if (!(e.func && e.func->fn) && e.calls) v.push_back(&e);
	std::sort(v.begin(), v.end(), [](auto a, auto b) { return a->calls > b->calls; });
	for (auto e : v) LOGI("HLE", "unimplemented: %8llu x %s::%s (%08x)", (unsigned long long)e->calls, e->library.c_str(),
	                      e->name.c_str(), e->nid);
}

}  // namespace hle
