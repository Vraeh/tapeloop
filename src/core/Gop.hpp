// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace tapeloop {

// The longest keyframe interval the OBS encoder properties offer anywhere.
inline constexpr Nanoseconds kLongestGop = std::chrono::seconds(10);

// The data is only borrowed for the call that receives it.
struct EncodedPacket {
	std::span<const uint8_t> data;
	int64_t pts = 0;
	int64_t dts = 0;
	Nanoseconds time{0};
	bool keyframe = false;
};

// The encoders make no B-frames, but a few ticks of delay are let through. More would
// make the gap, counted in frame lengths, overflow. They are ticks of the encoder's time
// base: at 59.94 a frame is 1001 of them.
inline constexpr uint64_t kMaxDecodeDelayTicks = 16;

// A buffer keeps no other packet and the reader of replay files takes no other, so what
// is kept can be read back.
constexpr bool validPacketTiming(int64_t pts, int64_t dts) noexcept
{
	return dts <= pts && static_cast<uint64_t>(pts) - static_cast<uint64_t>(dts) <= kMaxDecodeDelayTicks;
}

// As obs_encoder_get_extra_data gives it.
using CodecConfig = std::vector<uint8_t>;

// A buffer can hold both, when a restart fell back from HEVC to H.264.
enum class VideoCodec { H264, Hevc };

// From the name obs_encoder_get_codec gives.
std::optional<VideoCodec> videoCodecFromName(std::string_view name) noexcept;

struct PacketRecord {
	int64_t pts = 0;
	int64_t dts = 0;
	Nanoseconds time{0};
	bool keyframe = false;
	size_t offset = 0;
	size_t size = 0;
};

// Starts with a keyframe. Immutable once built, so it can be shared between threads.
class Gop {
public:
	// Only GopBuilder can make a Key, so only it can build a Gop, while make_shared
	// can still reach the constructor.
	class Key {
		friend class GopBuilder;
		Key() = default;
	};

	Gop(Key, std::vector<uint8_t> bytes, std::vector<PacketRecord> packets, Nanoseconds frameDuration,
	    VideoCodec codec, std::shared_ptr<const CodecConfig> codecConfig);

	std::span<const PacketRecord> packets() const noexcept { return packets_; }
	std::span<const uint8_t> packetData(size_t index) const noexcept;

	// Shared by every GOP of a run. Null when the encoder reported none.
	const CodecConfig *codecConfig() const noexcept { return codecConfig_.get(); }
	VideoCodec codec() const noexcept { return codec_; }

	Nanoseconds startTime() const noexcept { return packets_.front().time; }
	Nanoseconds lastTime() const noexcept { return packets_.back().time; }
	Nanoseconds endTime() const noexcept { return saturatingAdd(lastTime(), frameDuration_); }
	Nanoseconds frameDuration() const noexcept { return frameDuration_; }

	size_t byteSize() const noexcept { return bytes_.size(); }

private:
	std::vector<uint8_t> bytes_;
	std::vector<PacketRecord> packets_;
	Nanoseconds frameDuration_;
	VideoCodec codec_;
	std::shared_ptr<const CodecConfig> codecConfig_;
};

// For the owner of a GopBuilder to free outside a lock.
struct GopBuffers {
	std::vector<uint8_t> bytes;
	std::vector<PacketRecord> packets;
};

// The buffers keep their capacity from one GOP to the next, so in steady state appending
// does not allocate.
class GopBuilder {
public:
	explicit GopBuilder(Nanoseconds frameDuration);

	bool empty() const noexcept { return packets_.empty(); }
	size_t byteSize() const noexcept { return bytes_.size(); }
	Nanoseconds startTime() const noexcept { return packets_.front().time; }
	Nanoseconds lastTime() const noexcept { return packets_.back().time; }

	// The first packet must be a keyframe, and times must increase. If it throws,
	// nothing was appended.
	void append(const EncodedPacket &packet);

	// Must not be empty. If it throws, the builder still holds every packet.
	std::shared_ptr<const Gop> seal();

	// Must not be empty.
	std::shared_ptr<const Gop> snapshot() const;

	void clear() noexcept;

	GopBuffers release() noexcept;

	// Only when one GOP far larger than the last left the buffers that way. The
	// builder must be empty.
	std::optional<GopBuffers> takeExcess() noexcept;

	// The builder must be empty.
	void setCodecConfig(VideoCodec codec, std::shared_ptr<const CodecConfig> codecConfig) noexcept;
	const CodecConfig *codecConfig() const noexcept { return codecConfig_.get(); }
	VideoCodec codec() const noexcept { return codec_; }

private:
	std::shared_ptr<const Gop> makeGop() const;

	Nanoseconds frameDuration_;
	VideoCodec codec_ = VideoCodec::H264;
	std::shared_ptr<const CodecConfig> codecConfig_;
	std::vector<uint8_t> bytes_;
	std::vector<PacketRecord> packets_;
	// Of the last GOP not released, to reserve room for the next one.
	size_t lastByteCount_ = 0;
	size_t lastPacketCount_ = 0;
};

} // namespace tapeloop
