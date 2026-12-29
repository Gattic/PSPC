// SPDX-License-Identifier: GPL-2.0-or-later
// Vertex decoding through the public VertexFormat/DecodeVertex interface.
#include <cstring>

#include "gpu/color.h"
#include "gpu/gemath.h"
#include "gpu/ge_constants.h"
#include "gpu/vertex.h"
#include "testing.h"

using namespace gpu;

namespace {
void Put16(u8 *p, u16 v) { memcpy(p, &v, 2); }
void Put32(u8 *p, u32 v) { memcpy(p, &v, 4); }
void PutF(u8 *p, float v) { memcpy(p, &v, 4); }
bool SameF(float a, float b) { return FloatBits(a) == FloatBits(b); }
}  // namespace

TEST(gpu_vertex_decode_through) {
	VertexFormat fmt;
	fmt.Set(GE_VTYPE_THROUGH | GE_VTYPE_TC_8BIT | GE_VTYPE_COL_565 | GE_VTYPE_POS_16BIT);
	u8 in[64] = {};
	in[fmt.tcoff] = 64;
	in[fmt.tcoff + 1] = 128;
	Put16(in + fmt.coloff, 0xF800);
	Put16(in + fmt.posoff, (u16)(s16)-32768);
	Put16(in + fmt.posoff + 2, (u16)(s16)16384);
	Put16(in + fmt.posoff + 4, 32767);
	SimpleVertex v{};
	DecodeVertex(fmt, in, 0, &v);
	CHECK(SameF(v.uv[0], 0.5f));
	CHECK(SameF(v.uv[1], 1.0f));
	CHECK_EQ(v.color, RGB565ToRGBA8888(0xF800));
	CHECK(SameF(v.pos[0], -32768.0f));
	CHECK(SameF(v.pos[1], 16384.0f));
	CHECK(SameF(v.pos[2], 32767.0f));
	CHECK(SameF(v.nrm[0], 0.0f));

	// Through float depth is truncated and clamped to 16 bits (NaN becomes 0).
	VertexFormat fz;
	fz.Set(GE_VTYPE_THROUGH | GE_VTYPE_POS_FLOAT);
	u8 z[64] = {};
	PutF(z + fz.posoff, 1.5f);
	PutF(z + fz.posoff + 4, -2.5f);
	PutF(z + fz.posoff + 8, 100000.0f);
	DecodeVertex(fz, z, 0, &v);
	CHECK(SameF(v.pos[0], 1.5f));
	CHECK(SameF(v.pos[1], -2.5f));
	CHECK(SameF(v.pos[2], 65535.0f));
	PutF(z + fz.posoff + 8, -5.0f);
	DecodeVertex(fz, z, 0, &v);
	CHECK(SameF(v.pos[2], 0.0f));
}

TEST(gpu_vertex_decode_transform_fields) {
	VertexFormat fmt;
	fmt.Set(GE_VTYPE_TC_16BIT | GE_VTYPE_COL_8888 | GE_VTYPE_NRM_16BIT | GE_VTYPE_POS_FLOAT);
	u8 in[64] = {};
	Put16(in + fmt.tcoff, 16384);
	Put16(in + fmt.tcoff + 2, 8192);
	Put32(in + fmt.coloff, 0x11223344u);
	Put16(in + fmt.nrmoff, (u16)(s16)-32768);
	Put16(in + fmt.nrmoff + 2, (u16)(s16)16384);
	Put16(in + fmt.nrmoff + 4, (u16)(s16)-16384);
	PutF(in + fmt.posoff, 1.5f);
	PutF(in + fmt.posoff + 4, -2.5f);
	PutF(in + fmt.posoff + 8, 3.25f);
	SimpleVertex v{};
	DecodeVertex(fmt, in, 0, &v);
	CHECK(SameF(v.uv[0], 0.5f));
	CHECK(SameF(v.uv[1], 0.25f));
	CHECK_EQ(v.color, 0x11223344u);
	CHECK(SameF(v.nrm[0], -1.0f));
	CHECK(SameF(v.nrm[1], 0.5f));
	CHECK(SameF(v.nrm[2], -0.5f));
	CHECK(SameF(v.pos[0], 1.5f));
	CHECK(SameF(v.pos[1], -2.5f));
	CHECK(SameF(v.pos[2], 3.25f));
}

TEST(gpu_vertex_decode_skinning_identity_bone) {
	VertexFormat fmt;
	fmt.Set(GE_VTYPE_WEIGHT_8BIT | GE_VTYPE_NRM_FLOAT | GE_VTYPE_POS_FLOAT);
	u8 in[64] = {};
	in[fmt.weightoff] = 128;  // 1.0
	for (int i = 0; i < 3; ++i) {
		PutF(in + fmt.nrmoff + 4 * i, 0.0f);
		PutF(in + fmt.posoff + 4 * i, (float)(i + 1));
	}
	PutF(in + fmt.nrmoff + 8, 1.0f);
	float bone[12] = {
	    1, 0, 0,
	    0, 1, 0,
	    0, 0, 1,
	    10, 20, 30};
	const float weights[8] = {};
	SimpleVertex v{};
	DecodeVertex(fmt, in, 0, &v, weights, bone);
	CHECK(SameF(v.pos[0], 11.0f));
	CHECK(SameF(v.pos[1], 22.0f));
	CHECK(SameF(v.pos[2], 33.0f));
	CHECK(SameF(v.nrm[0], 0.0f));
	CHECK(SameF(v.nrm[1], 0.0f));
	CHECK(SameF(v.nrm[2], 1.0f));
}

TEST(gpu_vertex_decode_morph_fields) {
	VertexFormat fmt;
	fmt.Set(GE_VTYPE_TC_8BIT | GE_VTYPE_COL_8888 | GE_VTYPE_POS_FLOAT | (1u << 18));
	CHECK_EQ(fmt.morphcount, 2);
	u8 in[128] = {};
	u8 *f0 = in, *f1 = in + fmt.onesize;
	f0[fmt.tcoff] = 64;
	f1[fmt.tcoff] = 128;
	Put32(f0 + fmt.coloff, 0x11223344u);
	Put32(f1 + fmt.coloff, 0x44556677u);
	for (int i = 0; i < 3; ++i) {
		PutF(f0 + fmt.posoff + 4 * i, (float)(i + 1));
		PutF(f1 + fmt.posoff + 4 * i, (float)(i + 5));
	}
	const float weights[8] = {0.5f, 0.25f};
	const float bones[96] = {};
	SimpleVertex v{};
	DecodeVertex(fmt, in, 0, &v, weights, bones);
	CHECK(SameF(v.uv[0], 0.5f));
	CHECK_EQ(v.color, 0x1926333Fu);
	CHECK(SameF(v.pos[0], 1.75f));
	CHECK(SameF(v.pos[1], 2.5f));
	CHECK(SameF(v.pos[2], 3.25f));
}
