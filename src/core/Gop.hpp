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

// The longest GOP an encoder is asked for: the longest keyframe interval the OBS encoder
// properties offer anywhere.
inline constexpr Nanoseconds kLongestGop = std::chrono::seconds(10);

// One packet as the encoder hands it over. The data is only borrowed for the duration
// of the call that receives it.
struct EncodedPacket {
	std::span<const uint8_t> data;
	int64_t pts = 0;
	int64_t dts = 0;
	Nanoseconds time{0};
	bool keyframe = false;
};

// The encoders make no B-frames, so a packet is shown as it is decoded. A few ticks of
// delay are let through; more would make the gap, counted in frame lengths, overflow. They
// are ticks of the encoder's time base, each a whole frame only at rates such as 30 or
// 60: at 59.94 a frame is 1001 of them.
inline constexpr uint64_t kMaxDecodeDelayTicks = 16;

// Whether a packet is shown when it is decoded or at most kMaxDecodeDelayTicks ticks after,
// for any pts and dts. A buffer keeps no other packet and the reader of replay files takes
// no other, so what is kept can be read back.
constexpr bool validPacketTiming(int64_t pts, int64_t dts) noexcept
{
	return dts <= pts && static_cast<uint64_t>(pts) - static_cast<uint64_t>(dts) <= kMaxDecodeDelayTicks;
}

// The codec configuration an encoder reports for one run, as obs_encoder_get_extra_data
// gives it: the parameter sets a decoder needs before the first keyframe.
using CodecConfig = std::vector<uint8_t>;

// The codec of one run. A buffer can hold runs of both, when a restart fell back from an
// HEVC encoder to an H.264 one.
enum class VideoCodec { H264, Hevc };

// From the name obs_encoder_get_codec gives; empty for a codec replays do not use.
std::optional<VideoCodec> videoCodecFromName(std::string_view name) noexcept;

struct PacketRecord {
	int64_t pts = 0;
	int64_t dts = 0;
	Nanoseconds time{0};
	bool keyframe = false;
	size_t offset = 0;
	size_t size = 0;
};

// A group of pictures: one contiguous block with the data of every packet, plus a
// table describing each packet, plus the codec configuration of its run. The first
// packet is always a keyframe and times are strictly increasing. Immutable once built,
// so it can be shared between threads.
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

	// The configuration of the run the GOP belongs to: every GOP of a run points at the
	// same object, valid as long as any of them lives. Null when the encoder reported
	// none.
	const CodecConfig *codecConfig() const noexcept { return codecConfig_.get(); }
	VideoCodec codec() const noexcept { return codec_; }

	Nanoseconds startTime() const noexcept { return packets_.front().time; }
	Nanoseconds lastTime() const noexcept { return packets_.back().time; }
	// The end of the last frame, one frame duration after it starts.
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

// The memory a GopBuilder lets go of, so that its owner can free it outside a lock.
struct GopBuffers {
	std::vector<uint8_t> bytes;
	std::vector<PacketRecord> packets;
};

// Collects the packets of the GOP being encoded. Its buffers keep their capacity from
// one GOP to the next and reserve headroom at the start of each GOP, so in steady
// state appending does not allocate; sealing copies the packets into a Gop of exactly
// the right size.
class GopBuilder {
public:
	explicit GopBuilder(Nanoseconds frameDuration);

	bool empty() const noexcept { return packets_.empty(); }
	size_t byteSize() const noexcept { return bytes_.size(); }
	Nanoseconds startTime() const noexcept { return packets_.front().time; }
	Nanoseconds lastTime() const noexcept { return packets_.back().time; }

	// The first packet of a GOP must be a keyframe, and times must increase. If it
	// throws, nothing was appended.
	void append(const EncodedPacket &packet);

	// Returns the collected packets as a Gop and starts a new one. Must not be empty.
	// If it throws, the builder still holds every packet.
	std::shared_ptr<const Gop> seal();

	// An immutable copy of the packets collected so far. Must not be empty.
	std::shared_ptr<const Gop> snapshot() const;

	// Drops the packets and starts a new GOP, keeping the buffers.
	void clear() noexcept;

	// Drops the packets and starts a new GOP without the buffers, which the caller gets.
	GopBuffers release() noexcept;

	// The buffers, when one GOP far larger than the last left them that way; otherwise the
	// builder keeps them and this is empty. The builder must be empty.
	std::optional<GopBuffers> takeExcess() noexcept;

	// The codec and the configuration of the GOPs built from now on, H.264 and none until
	// set. The builder must be empty.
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
	// Size of the last GOP not released, to reserve room for the next one.
	size_t lastByteCount_ = 0;
	size_t lastPacketCount_ = 0;
};

} // namespace tapeloop
