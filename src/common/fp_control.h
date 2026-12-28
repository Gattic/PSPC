// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host floating-point control in the x86 MXCSR bit layout. x86 uses MXCSR directly; AArch64
// translates the rounding mode, flush-to-zero and sticky exception flags to FPCR/FPSR. Keeping
// one bit layout lets the CPU, VFPU and GPU worker code preserve guest FP state unchanged.
#pragma once

#include "common/common.h"

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#define PSPC_FP_X86 1
#include <xmmintrin.h>
#elif defined(__aarch64__)
#define PSPC_FP_ARM64 1
#else
#define PSPC_FP_PORTABLE 1
#endif

namespace fp {

constexpr u32 kExceptInvalid = 1u << 0;
constexpr u32 kExceptDenormal = 1u << 1;
constexpr u32 kExceptDivideZero = 1u << 2;
constexpr u32 kExceptOverflow = 1u << 3;
constexpr u32 kExceptUnderflow = 1u << 4;
constexpr u32 kExceptInexact = 1u << 5;
constexpr u32 kExceptMask = 0x3Fu;
constexpr u32 kRoundNearest = 0x0000;
constexpr u32 kRoundDown = 0x2000;
constexpr u32 kRoundUp = 0x4000;
constexpr u32 kRoundZero = 0x6000;
constexpr u32 kRoundMask = 0x6000;
constexpr u32 kFlushToZero = 0x8000;
constexpr u32 kFlushToZeroMask = 0x8000;
constexpr u32 kDefault = 0x1F80;

PSPC_FORCEINLINE u32 GetControl() {
#if defined(PSPC_FP_X86)
	return _mm_getcsr();
#elif defined(PSPC_FP_ARM64)
	u64 fpcr = 0, fpsr = 0;
	asm volatile("mrs %0, fpcr" : "=r"(fpcr));
	asm volatile("mrs %0, fpsr" : "=r"(fpsr));
	u32 csr = 0;
	const u32 rmode = (u32)((fpcr >> 22) & 3);
	// FPCR: 00 nearest, 01 +inf, 10 -inf, 11 zero.
	static constexpr u32 toX86[4] = {kRoundNearest, kRoundUp, kRoundDown, kRoundZero};
	csr |= toX86[rmode];
	if (fpcr & (1ULL << 24)) csr |= kFlushToZero;
	if (fpsr & (1ULL << 0)) csr |= kExceptInvalid;
	if (fpsr & (1ULL << 1)) csr |= kExceptDivideZero;
	if (fpsr & (1ULL << 2)) csr |= kExceptOverflow;
	if (fpsr & (1ULL << 3)) csr |= kExceptUnderflow;
	if (fpsr & (1ULL << 4)) csr |= kExceptInexact;
	// x86 keeps exception masks in bits 7-12; PSPC always runs with traps masked.
	csr |= 0x1F80;
	return csr;
#else
	return kDefault;
#endif
}

PSPC_FORCEINLINE void SetControl(u32 csr) {
#if defined(PSPC_FP_X86)
	_mm_setcsr(csr);
#elif defined(PSPC_FP_ARM64)
	u64 fpcr = 0, fpsr = 0;
	asm volatile("mrs %0, fpcr" : "=r"(fpcr));
	asm volatile("mrs %0, fpsr" : "=r"(fpsr));
	u32 rmode = 0;
	switch (csr & kRoundMask) {
	case kRoundNearest: rmode = 0; break;
	case kRoundUp: rmode = 1; break;
	case kRoundDown: rmode = 2; break;
	default: rmode = 3; break;
	}
	fpcr = (fpcr & ~(3ULL << 22)) | ((u64)rmode << 22);
	if (csr & kFlushToZero) fpcr |= 1ULL << 24;
	else fpcr &= ~(1ULL << 24);
	// Clear the cumulative IEEE exception flags (IOC, DZC, OFC, UFC, IXC, IDC).
	fpsr &= ~(0x1FULL | (1ULL << 7));
	if (csr & kExceptInvalid) fpsr |= 1ULL << 0;
	if (csr & kExceptDivideZero) fpsr |= 1ULL << 1;
	if (csr & kExceptOverflow) fpsr |= 1ULL << 2;
	if (csr & kExceptUnderflow) fpsr |= 1ULL << 3;
	if (csr & kExceptInexact) fpsr |= 1ULL << 4;
	asm volatile("msr fpcr, %0" :: "r"(fpcr));
	asm volatile("msr fpsr, %0" :: "r"(fpsr));
	asm volatile("isb");
#else
	(void)csr;
#endif
}

PSPC_FORCEINLINE void Pause() {
#if defined(_MSC_VER)
	_mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#elif defined(__aarch64__)
	asm volatile("yield" ::: "memory");
#endif
}

}  // namespace fp
