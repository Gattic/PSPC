// SPDX-License-Identifier: GPL-2.0-or-later
//
// Android implementation of the MP3/AAC frame decoder interface through NDK MediaCodec.
// ATRAC3/ATRAC3+ stay in the standalone decoder shared with desktop builds.
#include "audio/mf_decoder.h"

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace audio {
namespace {

struct Decoder {
	AMediaCodec *codec = nullptr;
	AMediaFormat *format = nullptr;
	~Decoder() {
		if (codec) {
			AMediaCodec_stop(codec);
			AMediaCodec_delete(codec);
		}
		if (format) AMediaFormat_delete(format);
	}
};

bool DrainDecoder(Decoder &d, std::vector<s16> &out, int *outChannels, int *sampleRate) {
	for (;;) {
		AMediaCodecBufferInfo info{};
		const ssize_t idx = AMediaCodec_dequeueOutputBuffer(d.codec, &info, 0);
		if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return true;
		if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
			AMediaFormat *fmt = AMediaCodec_getOutputFormat(d.codec);
			if (fmt) {
				int32_t value = 0;
				if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &value) && value > 0)
					*outChannels = value;
				if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, &value) && value > 0)
					*sampleRate = value;
				AMediaFormat_delete(fmt);
			}
			continue;
		}
		if (idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
		if (idx < 0) return false;
		size_t size = 0;
		const uint8_t *data = AMediaCodec_getOutputBuffer(d.codec, (size_t)idx, &size);
		if (data && info.size > 0 && info.offset >= 0 && (size_t)info.offset + (size_t)info.size <= size) {
			const s16 *pcm = reinterpret_cast<const s16 *>(data + info.offset);
			out.insert(out.end(), pcm, pcm + (size_t)info.size / 2);
		}
		AMediaCodec_releaseOutputBuffer(d.codec, (size_t)idx, false);
		if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) return true;
	}
}

}  // namespace

bool MFAvailable() {
	AMediaCodec *mp3 = AMediaCodec_createDecoderByType("audio/mpeg");
	if (mp3) AMediaCodec_delete(mp3);
	AMediaCodec *aac = AMediaCodec_createDecoderByType("audio/mp4a-latm");
	if (aac) AMediaCodec_delete(aac);
	return mp3 != nullptr && aac != nullptr;
}

MFDecoder::~MFDecoder() { Close(); }

bool MFDecoder::Open(Format fmt, int rate, int channels, const u8 *asc, int ascSize) {
	Close();
	if (rate <= 0 || channels < 1 || channels > 8 || ascSize < 0) return false;
	const char *mime = fmt == Format::MP3 ? "audio/mpeg" : "audio/mp4a-latm";
	AMediaCodec *codec = AMediaCodec_createDecoderByType(mime);
	if (!codec) return false;
	AMediaFormat *format = AMediaFormat_new();
	if (!format) {
		AMediaCodec_delete(codec);
		return false;
	}
	AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, mime);
	AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_SAMPLE_RATE, rate);
	AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_CHANNEL_COUNT, channels);
	if (fmt != Format::MP3) {
		if (fmt == Format::AAC_ADTS) AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_IS_ADTS, 1);
		if (asc && ascSize > 0) AMediaFormat_setBuffer(format, "csd-0", asc, (size_t)ascSize);
	}
	const media_status_t configured = AMediaCodec_configure(codec, format, nullptr, nullptr, 0);
	if (configured != AMEDIA_OK || AMediaCodec_start(codec) != AMEDIA_OK) {
		AMediaFormat_delete(format);
		AMediaCodec_delete(codec);
		return false;
	}
	auto *d = new Decoder;
	d->codec = codec;
	d->format = format;
	transform_ = d;
	sampleRate_ = rate;
	channels_ = outChannels_ = channels;
	return true;
}

void MFDecoder::Close() {
	delete (Decoder *)transform_;
	transform_ = nullptr;
}

void MFDecoder::Flush() {
	if (auto *d = (Decoder *)transform_) AMediaCodec_flush(d->codec);
}

bool MFDecoder::Drain(std::vector<s16> &out) {
	if (!transform_) return false;
	return DrainDecoder(*(Decoder *)transform_, out, &outChannels_, &sampleRate_);
}

bool MFDecoder::Decode(const u8 *data, int size, std::vector<s16> &out) {
	if (!transform_ || !data || size <= 0) return false;
	auto &d = *(Decoder *)transform_;
	ssize_t idx = AMediaCodec_dequeueInputBuffer(d.codec, 10000);
	if (idx < 0) {
		if (!DrainDecoder(d, out, &outChannels_, &sampleRate_)) return false;
		idx = AMediaCodec_dequeueInputBuffer(d.codec, 10000);
	}
	if (idx < 0) return false;
	size_t capacity = 0;
	u8 *buffer = AMediaCodec_getInputBuffer(d.codec, (size_t)idx, &capacity);
	if (!buffer || (size_t)size > capacity) {
		AMediaCodec_queueInputBuffer(d.codec, (size_t)idx, 0, 0, (u64)time_, 0);
		return false;
	}
	memcpy(buffer, data, (size_t)size);
	if (AMediaCodec_queueInputBuffer(d.codec, (size_t)idx, 0, (size_t)size, (u64)time_, 0) != AMEDIA_OK) return false;
	time_ += 1000;
	return DrainDecoder(d, out, &outChannels_, &sampleRate_);
}

}  // namespace audio
