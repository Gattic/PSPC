// SPDX-License-Identifier: GPL-2.0-or-later
//
// Android H.264 decoder through NDK MediaCodec. Synchronous: one Annex B access unit per Decode,
// decoded YCbCr pictures copied into the runtime's planar YuvFrame layout.
#include "media/h264_decoder.h"

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <cstring>
#include <mutex>

#include "common/log.h"

namespace media {
namespace {

struct Decoder {
	AMediaCodec *codec = nullptr;
	int width = 0, height = 0;
	int colorFormat = 0;
	int stride = 0, sliceHeight = 0;
	int cropLeft = 0, cropTop = 0;
	~Decoder() {
		if (codec) {
			AMediaCodec_stop(codec);
			AMediaCodec_delete(codec);
		}
	}
};

void ReadFormat(Decoder &d, AMediaFormat *fmt) {
	if (!fmt) return;
	int32_t v = 0;
	if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, &v) && v > 0) d.width = v;
	if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, &v) && v > 0) d.height = v;
	if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &v)) d.colorFormat = v;
	if (AMediaFormat_getInt32(fmt, "stride", &v) && v > 0) d.stride = v;
	if (AMediaFormat_getInt32(fmt, "slice-height", &v) && v > 0) d.sliceHeight = v;
	if (AMediaFormat_getInt32(fmt, "crop-left", &v)) d.cropLeft = v;
	if (AMediaFormat_getInt32(fmt, "crop-top", &v)) d.cropTop = v;
}

YuvFrame Convert(Decoder &d, const u8 *src, size_t size, s64 pts) {
	const int w = d.width, h = d.height;
	if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || (w & 1) || (h & 1)) return {};
	const int stride = d.stride > 0 ? d.stride : w;
	const int slice = d.sliceHeight > 0 ? d.sliceHeight : h;
	const size_t yPlane = (size_t)stride * (size_t)slice;
	if (size < yPlane) return {};
	const u8 *ySrc = src + (size_t)d.cropTop * (size_t)stride + (size_t)d.cropLeft;
	const bool planar = d.colorFormat == 19 || d.colorFormat == 0x503;  // COLOR_FormatYUV420Planar / YV12
	YuvFrame out;
	out.width = w;
	out.height = h;
	out.pts = pts;
	out.y.resize((size_t)w * (size_t)h);
	out.cb.resize((size_t)(w / 2) * (size_t)(h / 2));
	out.cr.resize(out.cb.size());
	for (int row = 0; row < h; ++row) memcpy(&out.y[(size_t)row * w], ySrc + (size_t)row * stride, (size_t)w);

	const u8 *uv = src + yPlane;
	const size_t chromaSize = (size_t)(w / 2) * (size_t)(h / 2);
	if (planar) {
		const int cStride = stride / 2;
		const u8 *uSrc = uv + (size_t)(d.cropTop / 2) * (size_t)cStride + (size_t)(d.cropLeft / 2);
		const u8 *vSrc = uv + (size_t)(slice / 2) * (size_t)cStride + (size_t)(d.cropTop / 2) * (size_t)cStride +
		                 (size_t)(d.cropLeft / 2);
		if (size < yPlane + chromaSize * 2) return {};
		for (int row = 0; row < h / 2; ++row) {
			memcpy(&out.cb[(size_t)row * (w / 2)], uSrc + (size_t)row * cStride, (size_t)(w / 2));
			memcpy(&out.cr[(size_t)row * (w / 2)], vSrc + (size_t)row * cStride, (size_t)(w / 2));
		}
	} else {
		// NV12/NV21-style interleaved chroma: one row per two luma rows, pixel pairs.
		const int cStride = stride;
		if (size < yPlane + (size_t)cStride * (size_t)(h / 2)) {
			// Some decoders only return tightly packed chroma even when stride is padded.
			if (size < yPlane + chromaSize * 2) return {};
		}
		const u8 *cSrc = uv + (size_t)(d.cropTop / 2) * (size_t)cStride + (size_t)(d.cropLeft & ~1);
		const bool vu = d.colorFormat == 0x15;  // COLOR_FormatYUV420SemiPlanar with V first (not NV12)
		for (int row = 0; row < h / 2; ++row) {
			const u8 *srcRow = cSrc + (size_t)row * cStride;
			u8 *cbRow = &out.cb[(size_t)row * (w / 2)];
			u8 *crRow = &out.cr[(size_t)row * (w / 2)];
			for (int x = 0; x < w / 2; ++x) {
				const u8 a = srcRow[x * 2], b = srcRow[x * 2 + 1];
				cbRow[x] = vu ? b : a;
				crRow[x] = vu ? a : b;
			}
		}
	}
	return out;
}

bool DrainDecoder(Decoder &d, std::deque<YuvFrame> &frames, int *decoded) {
	for (;;) {
		AMediaCodecBufferInfo info{};
		const ssize_t idx = AMediaCodec_dequeueOutputBuffer(d.codec, &info, 0);
		if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return true;
		if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
			AMediaFormat *fmt = AMediaCodec_getOutputFormat(d.codec);
			ReadFormat(d, fmt);
			if (fmt) AMediaFormat_delete(fmt);
			continue;
		}
		if (idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
		if (idx < 0) return false;
		size_t size = 0;
		const u8 *buf = AMediaCodec_getOutputBuffer(d.codec, (size_t)idx, &size);
		if (buf && info.size > 0 && info.offset >= 0 && (size_t)info.offset + (size_t)info.size <= size) {
			YuvFrame frame = Convert(d, buf + info.offset, (size_t)info.size, info.presentationTimeUs);
			if (frame.Valid() && !(info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG)) {
				frames.push_back(std::move(frame));
				++*decoded;
			}
		}
		AMediaCodec_releaseOutputBuffer(d.codec, (size_t)idx, false);
	}
}

}  // namespace

bool H264Decoder::Available() {
	static const bool available = [] {
		AMediaCodec *codec = AMediaCodec_createDecoderByType("video/avc");
		if (!codec) return false;
		AMediaCodec_delete(codec);
		return true;
	}();
	return available;
}

H264Decoder::~H264Decoder() { Close(); }

bool H264Decoder::Open() {
	Close();
	if (!Available()) return false;
	AMediaCodec *codec = AMediaCodec_createDecoderByType("video/avc");
	if (!codec) return false;
	AMediaFormat *format = AMediaFormat_new();
	if (!format) {
		AMediaCodec_delete(codec);
		return false;
	}
	AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "video/avc");
	if (AMediaCodec_configure(codec, format, nullptr, nullptr, 0) != AMEDIA_OK || AMediaCodec_start(codec) != AMEDIA_OK) {
		AMediaFormat_delete(format);
		AMediaCodec_delete(codec);
		return false;
	}
	AMediaFormat_delete(format);
	auto *d = new Decoder;
	d->codec = codec;
	transform_ = d;
	decoded_ = 0;
	displayW_ = displayH_ = frameW_ = frameH_ = stride_ = 0;
	frames_.clear();
	return true;
}

void H264Decoder::Close() {
	delete (Decoder *)transform_;
	transform_ = nullptr;
	frames_.clear();
	displayW_ = displayH_ = frameW_ = frameH_ = stride_ = 0;
	decoded_ = 0;
}

void H264Decoder::Flush() {
	if (auto *d = (Decoder *)transform_) AMediaCodec_flush(d->codec);
	frames_.clear();
}

bool H264Decoder::Decode(const u8 *data, int size, s64 pts) {
	if (!transform_ || !data || size <= 0) return false;
	auto &d = *(Decoder *)transform_;
	ssize_t idx = AMediaCodec_dequeueInputBuffer(d.codec, 10000);
	if (idx < 0) {
		if (!DrainDecoder(d, frames_, &decoded_)) return false;
		idx = AMediaCodec_dequeueInputBuffer(d.codec, 10000);
	}
	if (idx < 0) return false;
	size_t capacity = 0;
	u8 *buffer = AMediaCodec_getInputBuffer(d.codec, (size_t)idx, &capacity);
	if (!buffer || (size_t)size > capacity) {
		AMediaCodec_queueInputBuffer(d.codec, (size_t)idx, 0, 0, (u64)std::max<s64>(pts, 0), 0);
		return false;
	}
	memcpy(buffer, data, (size_t)size);
	if (AMediaCodec_queueInputBuffer(d.codec, (size_t)idx, 0, (size_t)size,
	                                 (u64)std::max<s64>(pts, 0), 0) != AMEDIA_OK)
		return false;
	if (!DrainDecoder(d, frames_, &decoded_)) return false;
	if (d.width > 0) displayW_ = d.width;
	if (d.height > 0) displayH_ = d.height;
	return true;
}

void H264Decoder::Drain() {
	if (!transform_) return;
	auto &d = *(Decoder *)transform_;
	ssize_t idx = AMediaCodec_dequeueInputBuffer(d.codec, 10000);
	if (idx >= 0) AMediaCodec_queueInputBuffer(d.codec, (size_t)idx, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
	DrainDecoder(d, frames_, &decoded_);
}

bool H264Decoder::PopFrame(YuvFrame *out) {
	if (frames_.empty()) return false;
	*out = std::move(frames_.front());
	frames_.pop_front();
	return true;
}

}  // namespace media
