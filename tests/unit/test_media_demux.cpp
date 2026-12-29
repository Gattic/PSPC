// SPDX-License-Identifier: GPL-2.0-or-later
#include <vector>

#include "media/mpeg_demux.h"
#include "testing.h"

#ifdef PSPC_TEST_MEDIA
namespace {

void PutTs(u8 *t, u64 v) {
	t[0] = (u8)(0x21 | (((v >> 29) & 7) << 1));
	t[1] = (u8)((v >> 22) & 0xFF);
	t[2] = (u8)((((v >> 15) & 0x7F) << 1) | 1);
	t[3] = (u8)((v >> 7) & 0xFF);
	t[4] = (u8)(((v & 0x7F) << 1) | 1);
}

void PutPes(std::vector<u8> &ps, u64 pts, const std::vector<u8> &payload) {
	const int len = 3 + 5 + (int)payload.size();
	ps.insert(ps.end(), {0, 0, 1, 0xE0, (u8)(len >> 8), (u8)len, 0x80, 0x80, 0x05});
	u8 ts[5];
	PutTs(ts, pts);
	ps.insert(ps.end(), ts, ts + 5);
	ps.insert(ps.end(), payload.begin(), payload.end());
}

}  // namespace

TEST(media_video_demux_peek_matches_next) {
	const std::vector<u8> au1 = {0, 0, 1, 0x09, 0xF0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21};
	const std::vector<u8> au2 = {0, 0, 1, 0x09, 0xF0, 0, 0, 1, 0x41, 0x9A, 0x22};
	std::vector<u8> ps;
	PutPes(ps, 90000, au1);
	PutPes(ps, 93003, au2);

	media::VideoDemux demux;
	size_t pos = 0;
	demux.SetReader([&](u8 *dst, int size) {
		if (pos >= ps.size()) return 0;
		const size_t n = std::min((size_t)size, ps.size() - pos);
		memcpy(dst, ps.data() + pos, n);
		pos += n;
		return (int)n;
	});
	demux.SetStream(0);

	media::AccessUnitInfo a, b;
	CHECK(demux.PeekAccessUnit(&a, false));
	CHECK(demux.PeekAccessUnit(&b, false));
	CHECK_EQ(a.size, (u32)au1.size());
	CHECK_EQ(a.pts, 90000);
	CHECK_EQ(a.dts, 90000);
	CHECK_EQ(a.nalRefIdc, 3u);
	CHECK_EQ(b.size, a.size);
	CHECK_EQ(b.pts, a.pts);
	CHECK_EQ(b.nalRefIdc, a.nalRefIdc);

	media::AccessUnit out;
	CHECK(demux.NextAccessUnit(&out, false));
	CHECK_EQ(out.data.size(), au1.size());
	CHECK(out.data == au1);
	CHECK_EQ(out.pts, 90000);
	CHECK_EQ(out.dts, 90000);

	CHECK(demux.PeekAccessUnit(&a, true));
	CHECK_EQ(a.size, (u32)au2.size());
	CHECK_EQ(a.pts, 93003);
	CHECK_EQ(a.nalRefIdc, 2u);
}
#endif
