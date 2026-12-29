// Portions derived from PPSSPP (https://github.com/hrydgard/ppsspp), Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later.
//
// GERowSum4 (GPU/Software/GEMath.h): four GE matrix row sums sharing their left operands, the
// result bit-identical to four scalar GERowSum calls (lanes the SIMD path can't do exactly fall
// back to those). x86 uses SSE2; other hosts use the same bit-exact scalar calculations.
#pragma once

#include "gpu/gemath.h"

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#define PSPC_GPU_GEMATH_SSE2 1
#include <emmintrin.h>
#endif

namespace gpu {

#if defined(PSPC_GPU_GEMATH_SSE2)
// a: the left operands (truncated to float24 here); b[k]: the k-th row's four entries, already float24s.
// Returns lane c = GERowSum(a[k] * b[k][c], k < count).
template <int count>
inline void GERowSum4(const float a[4], const float b[][4], float out[4]) {
	const __m128i expMask = _mm_set1_epi32(0x7F800000);
	const __m128i fracMask = _mm_set1_epi32(0x7FFF);
	const __m128i noTerm = _mm_set1_epi32(-100000);
	const __m128i zero = _mm_setzero_si128();

	alignas(16) int32_t aBitsArr[4];
	for (int k = 0; k < 4; ++k)
		aBitsArr[k] = (int32_t)(FloatBits(a[k]) & 0xFFFFFF00);

	__m128i m[4], lsb[4];
	__m128i lsbMax = noTerm;
	for (int k = 0; k < count; ++k) {
		const int32_t ab = aBitsArr[k];
		const int ea = (ab >> 23) & 0xFF;
		const int af = (ab >> 8) & 0x7FFF;
		const __m128i bb = _mm_castps_si128(_mm_loadu_ps(b[k]));
		const __m128i eb = _mm_srli_epi32(_mm_and_si128(bb, expMask), 23);
		const __m128i bf = _mm_and_si128(_mm_srai_epi32(bb, 8), fracMask);
		const __m128i afk = _mm_set1_epi32(af);
		// (1.a' * 1.b') >> 15 = 32768 + a' + b' + (a' b' >> 15), the products in 16-bit multiplies.
		const __m128i ab16 = _mm_madd_epi16(bf, afk);
		__m128i prod = _mm_add_epi32(_mm_add_epi32(afk, _mm_set1_epi32(32768)), _mm_add_epi32(bf, _mm_srai_epi32(ab16, 15)));
		const __m128i sign = _mm_srai_epi32(_mm_xor_si128(bb, _mm_set1_epi32(ab)), 31);
		prod = _mm_sub_epi32(_mm_xor_si128(prod, sign), sign);
		const __m128i none = _mm_or_si128(_mm_set1_epi32(ea == 0 ? -1 : 0), _mm_cmpeq_epi32(eb, zero));
		m[k] = _mm_andnot_si128(none, prod);
		const __m128i l = _mm_add_epi32(eb, _mm_set1_epi32(ea - (254 + 15)));
		lsb[k] = _mm_or_si128(_mm_andnot_si128(none, l), _mm_and_si128(noTerm, none));
		const __m128i gt = _mm_cmpgt_epi32(lsb[k], lsbMax);
		lsbMax = _mm_or_si128(_mm_and_si128(gt, lsb[k]), _mm_andnot_si128(gt, lsbMax));
	}

	__m128i sum = zero;
	for (int k = 0; k < count; ++k) {
		// 2^(lsb - lsbMax), or zero once that's below the float range.
		__m128i field = _mm_add_epi32(_mm_sub_epi32(lsb[k], lsbMax), _mm_set1_epi32(127));
		field = _mm_andnot_si128(_mm_srai_epi32(field, 31), field);
		const __m128 scale = _mm_castsi128_ps(_mm_slli_epi32(field, 23));
		sum = _mm_add_epi32(sum, _mm_cvttps_epi32(_mm_mul_ps(_mm_cvtepi32_ps(m[k]), scale)));
	}
	const __m128i isZero = _mm_cmpeq_epi32(sum, zero);
	const __m128i fbits = _mm_castps_si128(_mm_cvtepi32_ps(sum));
	const __m128i resultExp = _mm_add_epi32(_mm_srli_epi32(_mm_and_si128(fbits, expMask), 23), lsbMax);
	const __m128i result = _mm_andnot_si128(isZero, _mm_and_si128(_mm_add_epi32(fbits, _mm_slli_epi32(lsbMax, 23)), _mm_set1_epi32((int)0xFFFFFF00)));
	const __m128i outside = _mm_andnot_si128(isZero, _mm_or_si128(_mm_cmplt_epi32(resultExp, _mm_set1_epi32(1)), _mm_cmpgt_epi32(resultExp, _mm_set1_epi32(254))));
	_mm_storeu_ps(out, _mm_castsi128_ps(result));
	const int bad = _mm_movemask_ps(_mm_castsi128_ps(outside));
	if (bad) {
		for (int c = 0; c < 4; ++c) {
			if (bad & (1 << c)) {
				float col[4];
				for (int k = 0; k < count; ++k)
					col[k] = b[k][c];
				out[c] = GERow(a, col, count);
			}
		}
	}
}

// a/b are the three operands of GEDot3 (each truncated to float24 here). Computes the three
// GEProduct terms in parallel; GERowSum then combines them exactly like the scalar path.
inline void GEProducts3x4(const float a[3], const float b[3], GERowTerm out[3]) {
	alignas(16) u32 ab[4] = {FloatBits(a[0]) & 0xFFFFFF00u, FloatBits(a[1]) & 0xFFFFFF00u,
	                         FloatBits(a[2]) & 0xFFFFFF00u, 0};
	alignas(16) u32 bb[4] = {FloatBits(b[0]) & 0xFFFFFF00u, FloatBits(b[1]) & 0xFFFFFF00u,
	                         FloatBits(b[2]) & 0xFFFFFF00u, 0};
	const __m128i va = _mm_load_si128((const __m128i *)ab);
	const __m128i vb = _mm_load_si128((const __m128i *)bb);
	const __m128i mantMask = _mm_set1_epi32(0x007FFFFF);
	const __m128i implicit = _mm_set1_epi32(0x00800000);
	const __m128i ma = _mm_or_si128(_mm_and_si128(va, mantMask), implicit);
	const __m128i mb = _mm_or_si128(_mm_and_si128(vb, mantMask), implicit);
	const __m128i p02 = _mm_srli_epi64(_mm_mul_epu32(ma, mb), 31);
	const __m128i p1 = _mm_srli_epi64(_mm_mul_epu32(_mm_srli_epi64(ma, 32), _mm_srli_epi64(mb, 32)), 31);
	const __m128i ea = _mm_and_si128(_mm_srli_epi32(va, 23), _mm_set1_epi32(0xFF));
	const __m128i eb = _mm_and_si128(_mm_srli_epi32(vb, 23), _mm_set1_epi32(0xFF));
	const __m128i none = _mm_or_si128(_mm_cmpeq_epi32(ea, _mm_setzero_si128()),
	                                  _mm_cmpeq_epi32(eb, _mm_setzero_si128()));
	const __m128i sign = _mm_and_si128(_mm_xor_si128(va, vb), _mm_set1_epi32((int)0x80000000u));
	alignas(16) u32 p02v[4], p1v[4], eav[4], ebv[4], nonev[4], signv[4];
	_mm_store_si128((__m128i *)p02v, p02);
	_mm_store_si128((__m128i *)p1v, p1);
	_mm_store_si128((__m128i *)eav, ea);
	_mm_store_si128((__m128i *)ebv, eb);
	_mm_store_si128((__m128i *)nonev, none);
	_mm_store_si128((__m128i *)signv, sign);
	auto lane = [&](int i, u32 product) {
		if (nonev[i] != 0) {
			out[i] = {0, INT_MIN};
			return;
		}
		int32_t m = (int32_t)product;
		if (signv[i] != 0) m = -m;
		out[i] = {m, (int)eav[i] + (int)ebv[i] - 269};
	};
	lane(0, p02v[0]);
	lane(1, p1v[0]);
	lane(2, p02v[2]);
}

inline float GEDot3SIMD(const float *a, const float *b) {
	GERowTerm terms[3];
	GEProducts3x4(a, b, terms);
	return GERowSum(terms, 3);
}

inline float GENormalize3SIMD(float *v, float d2) {
	if (!(d2 > 0.0f) || !std::isfinite(d2))
		return 0.0f;
	const float r = GERsqrt(d2);
	const float in[3] = {v[0], v[1], v[2]};
	const float rr[3] = {r, r, r};
	GERowTerm terms[3];
	GEProducts3x4(in, rr, terms);
	for (int i = 0; i < 3; ++i)
		v[i] = GERowSum(&terms[i], 1);
	return ProductToFloat24((double)d2 * r);
}

// Four lighting color channels at once: (a[i] * b[i]) >> 10, for non-negative values.
inline void Int4MulShift10(const int a[4], const int b[4], int out[4]) {
	const __m128i va = _mm_loadu_si128((const __m128i *)a);
	const __m128i vb = _mm_loadu_si128((const __m128i *)b);
	const __m128i p02 = _mm_srli_epi64(_mm_mul_epu32(va, vb), 10);
	const __m128i p13 = _mm_srli_epi64(_mm_mul_epu32(_mm_srli_epi64(va, 32), _mm_srli_epi64(vb, 32)), 10);
	const __m128i lo = _mm_unpacklo_epi32(p02, p13);
	const __m128i hi = _mm_unpackhi_epi32(p02, p13);
	_mm_storeu_si128((__m128i *)out, _mm_unpacklo_epi64(lo, hi));
}

inline void AddInt4(int acc[4], const int v[4]) {
	const __m128i a = _mm_loadu_si128((const __m128i *)acc);
	const __m128i b = _mm_loadu_si128((const __m128i *)v);
	_mm_storeu_si128((__m128i *)acc, _mm_add_epi32(a, b));
}

// A RGBA8888 byte quad expanded to the GE's four lighting color factors 2c + 1.
inline void Int4FromBytes2Plus1(u32 rgba, int out[4]) {
	const __m128i v = _mm_cvtsi32_si128((int)rgba);
	const __m128i bytes = _mm_unpacklo_epi8(v, _mm_setzero_si128());
	const __m128i ints = _mm_unpacklo_epi16(bytes, _mm_setzero_si128());
	const __m128i factors = _mm_add_epi32(_mm_slli_epi32(ints, 1), _mm_set1_epi32(1));
	_mm_storeu_si128((__m128i *)out, factors);
}

// Clamp four signed channels to 0..255 and pack them as a little-endian RGBA8888 word.
inline u32 PackClampedBytes4(const int c[4]) {
	const __m128i v = _mm_loadu_si128((const __m128i *)c);
	const __m128i words = _mm_packs_epi32(v, v);
	const __m128i bytes = _mm_packus_epi16(words, words);
	return (u32)_mm_cvtsi128_si32(bytes);
}

#else
template <int count>
inline void GERowSum4(const float a[4], const float b[][4], float out[4]) {
	for (int c = 0; c < 4; ++c) {
		float col[4];
		for (int k = 0; k < count; ++k)
			col[k] = b[k][c];
		out[c] = GERow(a, col, count);
	}
}

inline float GEDot3SIMD(const float *a, const float *b) {
	GERowTerm terms[3];
	for (int i = 0; i < 3; ++i)
		terms[i] = GEProduct(TruncateToFloat24(a[i]), TruncateToFloat24(b[i]));
	return GERowSum(terms, 3);
}

inline float GENormalize3SIMD(float *v, float d2) {
	if (!(d2 > 0.0f) || !std::isfinite(d2))
		return 0.0f;
	const float r = GERsqrt(d2);
	for (int i = 0; i < 3; ++i) {
		const GERowTerm t = GEProduct(TruncateToFloat24(v[i]), r);
		v[i] = GERowSum(&t, 1);
	}
	return ProductToFloat24((double)d2 * r);
}

inline void Int4MulShift10(const int a[4], const int b[4], int out[4]) {
	for (int i = 0; i < 4; ++i)
		out[i] = (a[i] * b[i]) >> 10;
}

inline void AddInt4(int acc[4], const int v[4]) {
	for (int i = 0; i < 4; ++i)
		acc[i] += v[i];
}

inline void Int4FromBytes2Plus1(u32 rgba, int out[4]) {
	for (int i = 0; i < 4; ++i)
		out[i] = (int)((rgba >> (8 * i)) & 0xFF) * 2 + 1;
}

inline u32 PackClampedBytes4(const int c[4]) {
	u32 r = 0;
	for (int i = 0; i < 4; ++i)
		r |= (u32)std::clamp(c[i], 0, 255) << (8 * i);
	return r;
}
#endif

}  // namespace gpu
