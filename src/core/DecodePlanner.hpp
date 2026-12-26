// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Clip.hpp"
#include "core/FrameDecoder.hpp"
#include "core/GopSource.hpp"
#include "core/MediaTime.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace tapeloop {

enum class PlayDirection { Forward, Backward };

// The least memory a user may give the decoded frames kept, and what they get unless set.
inline constexpr int64_t kLeastDecodedCacheMiB = 128;
inline constexpr int64_t kDefaultDecodedCacheMiB = 512;
inline constexpr size_t kDefaultDecodedCacheBytes = static_cast<size_t>(kDefaultDecodedCacheMiB) << 20;

// How long a GOP that was unavailable is left alone before it is read again, at least and
// at most: four times what the read took, since one that fails on a share or a disk that is
// gone may take seconds, and whatever the caller wants next waits for it. A replay paused
// on such a disk spends a fifth of the time in failed reads, or up to a third in reverse,
// where the GOP before is read ahead too. One that plays on comes to GOPs that have not
// failed yet, which wait only as long as the last failed read took, so it spends up to
// half. Reads so slow that the longest wait cuts their pause short take a larger share.
inline constexpr Nanoseconds kGopRetryInterval = std::chrono::milliseconds{250};
inline constexpr Nanoseconds kMaxGopRetryInterval = std::chrono::seconds{30};

// The time on a clock that only goes forward.
Nanoseconds steadyTime() noexcept;

struct DecodePlannerConfig {
	// GOPs whose decoded frames are kept, for stepping back and playing in reverse; at
	// least one. Two let reverse play decode the GOP before the one on screen ahead of
	// time.
	size_t keptGops = 2;
	// The most memory the kept frames may hold. What does not fit is not kept, and
	// stepping back or playing in reverse decode it again when they need it; the frame
	// asked for is kept whatever its size.
	size_t maxBytes = kDefaultDecodedCacheBytes;
	// What paces the reads of GOPs that were unavailable. Read before each read of a GOP
	// and after one that failed so.
	Nanoseconds (*clock)() noexcept = steadyTime;
};

// Where a replay's decoded frames live. A discrete adapter decodes them into its own
// video memory. The CPU path keeps them in system memory, and so does an integrated
// adapter, whose own memory is at most a small part of system memory set aside for it.
enum class FrameMemory { Video, System };

struct MemorySizes {
	uint64_t dedicatedVideo = 0;
	uint64_t system = 0;
};

// The sizes of the decoded-frame cache a user may set, in whole MiB: 128 MiB to a quarter
// of the memory its frames live in, at most 4 GiB, and never below the 128 MiB.
struct DecodedCacheBounds {
	uint64_t leastMiB = 0;
	uint64_t mostMiB = 0;
};

DecodedCacheBounds decodedCacheBounds(FrameMemory where, MemorySizes sizes) noexcept;
// The cache's size in bytes for a setting in MiB, kept within its bounds.
size_t decodedCacheBytes(int64_t settingMiB, FrameMemory where, MemorySizes sizes) noexcept;

// What the planner asked of its decoder, for tests and measurements.
struct DecodeWork {
	uint64_t opens = 0;
	uint64_t resets = 0;
	uint64_t flushes = 0;
	uint64_t packetsSent = 0;
	uint64_t framesReceived = 0;
};

struct DecodeResult {
	DecodeStatus status = DecodeStatus::Ok;
	// Only meaningful when status is Ok. Owned by the planner, valid until its next call.
	DecodedFrame frame;
	// Set when the frame is missing only because its GOP was unavailable: from this time on
	// the planner's clock, asking for it reads the GOP again.
	std::optional<Nanoseconds> retryAt = std::nullopt;
};

// Decides what to feed a FrameDecoder so that the frame the playhead wants is ready:
// decoding starts at the keyframe of its GOP and goes no further than needed, the
// decoded frames of the last GOPs are kept, within maxBytes, so that stepping back costs
// nothing while they fit, a new run opens the decoder again, and reverse play can have
// the previous GOP decoded ahead.
// Runs are told apart by their codec and the bytes of their configuration, so that the
// buffer's GOPs and their copies read from disk share one open; two runs of one codec
// without a configuration carry their parameter sets in the stream, so a reset is enough
// between them. A frame the decoder never gives is reported as InvalidData, without
// decoding its GOP again, and so is a frame of a damaged GOP, without reading it again
// while it is kept. A frame of a GOP that was unavailable is InvalidData too, but that GOP
// takes no kept slot and is read again when asked for after a while, so that a file that
// stays gone is not opened on every frame. A GOP the decoder refuses something in is tried
// until two passes in a row fail at the same place, or four in all; a read that failed is
// no pass. Each time the playhead turns round it is tried again: once if it fails where it
// last did, and four times at most. A GOP is read from its source when a pass over it
// starts and held until another starts. Once warm, deciding allocates nothing unless a GOP
// is longer than any kept before. Everything runs on the caller's thread.
class DecodePlanner {
public:
	explicit DecodePlanner(FrameDecoder &decoder, DecodePlannerConfig config = {});
	// Gives every kept frame back and closes the decoder.
	~DecodePlanner();

	DecodePlanner(const DecodePlanner &) = delete;
	DecodePlanner &operator=(const DecodePlanner &) = delete;
	DecodePlanner(DecodePlanner &&) = delete;
	DecodePlanner &operator=(DecodePlanner &&) = delete;

	// Starts over with other GOPs; the frames of the previous ones go back to the
	// decoder. Null, like an empty clip, leaves nothing to show.
	void load(std::unique_ptr<GopSource> gops);
	void load(Clip clip) { load(std::make_unique<ClipGops>(std::move(clip))); }

	// The most memory the kept frames may hold from now on. A smaller cap gives nothing back
	// until the next frame comes out.
	void setMaxBytes(size_t bytes) noexcept { config_.maxBytes = bytes; }
	size_t maxBytes() const noexcept { return config_.maxBytes; }

	// The frame on screen at time t, as Clip::locate picks it, decoding what is missing.
	DecodeResult frameAt(Nanoseconds t);

	// Decodes ahead what play in that direction needs next: in reverse, the GOP before the
	// one last shown, keeping of it the last frames that fit. Playing forward needs
	// nothing ahead, since its next frames follow from what was decoded. Does nothing when
	// only one GOP is kept, when the GOP on screen leaves no room for a frame, or when the
	// decoder refused the GOP before it.
	DecodeStatus prefetch(PlayDirection direction);

	const DecodeWork &work() const noexcept { return work_; }
	size_t keptGopCount() const noexcept { return kept_.size(); }
	size_t heldFrames() const noexcept;
	size_t heldBytes() const noexcept { return heldBytes_; }
	// The memory taken to find the packet of each frame that comes out: as much as the
	// longest GOP a pass went over since the clip was loaded or the device was lost.
	size_t indexBytes() const noexcept;

private:
	struct KeptGop {
		size_t gop = 0;
		// By packet index within the GOP, in decode order.
		std::vector<std::optional<DecodedFrame>> frames;
		// Frames given back to stay within maxBytes, which a pass from the keyframe
		// brings back; by packet index, as frames.
		std::vector<char> dropped;
		size_t received = 0;
		// The packet after the last frame any pass over this GOP brought out: a frame
		// before it that is neither held nor given back is one the decoder does not give,
		// since a decoder skips the same frames on every pass.
		size_t reached = 0;
		// Every frame the decoder gives for this GOP came out: all of them, or what was
		// left once it was flushed at the end of the GOP.
		bool complete = false;
		// Passes over this GOP the decoder refused something in: the latest ones that
		// failed at the same place, all since the playhead last turned round, and that
		// place, the packet after the last frame the latest brought out. After the first
		// the GOP is no longer decoded ahead, and after too many not for a frame from that
		// packet on. Turning round leaves at most one of the latest ones.
		int failures = 0;
		int failedPasses = 0;
		size_t failedFrom = 0;
		// Bounds on the frames held, so that making room does not walk again over the
		// ones it gave back: none is held from `high` on, and none before `low` but maybe
		// the one at `spared`, a frame asked for that making room went past.
		size_t low = 0;
		size_t high = 0;
		size_t spared = 0;
	};

	KeptGop &keep(size_t gop);
	KeptGop *find(size_t gop) noexcept;
	// Whether passes over the GOP failed too often to try another for that packet's frame.
	static bool givenUp(const KeptGop &kept, size_t packet) noexcept;
	void release(KeptGop &kept) noexcept;
	void releaseAll() noexcept;
	void drop(KeptGop &kept, size_t packet) noexcept;
	// Gives back kept frames until a frame of that size fits: first those of GOPs other
	// than its own and the one on screen, from their end farthest from it; then those of
	// its own GOP past the one asked for, latest first; then its earliest. Never the one
	// asked for.
	// False when the frame still does not fit.
	bool makeRoom(KeptGop &kept, size_t bytes, size_t wanted) noexcept;
	bool fits(size_t bytes) const noexcept;
	// Gives back the frames from packet `from` up to `to`, earliest first and all but
	// `wanted`, until a frame of `bytes` fits. Returns the packet it stopped at.
	size_t dropUp(KeptGop &kept, size_t from, size_t to, size_t bytes, size_t wanted) noexcept;
	// The same from packet `from` down to `to`, latest first.
	size_t dropDown(KeptGop &kept, size_t from, size_t to, size_t bytes) noexcept;
	void dropSpared(KeptGop &kept, size_t bytes, size_t wanted) noexcept;
	// Decodes GOP gop until the frame of packet `packet` has come out or the pass has gone
	// past it, or the whole GOP when packet is past its end.
	DecodeStatus decode(size_t gop, size_t packet);
	// Reads the GOP from its source, unless reads that failed hold it back.
	GopRead readGop(size_t gop) noexcept;
	DecodeStatus startAt(size_t gop, std::shared_ptr<const Gop> source);
	DecodeStatus receiveAll(KeptGop &kept, size_t wanted);
	// The packet of started_ a frame of that presentation time comes from.
	std::optional<size_t> packetOf(int64_t pts) const noexcept;
	// Ends a pass that failed. A lost device also lets go of every kept frame, of the
	// index and of the decoder, which the next pass opens again.
	DecodeStatus fail(DecodeStatus status) noexcept;

	FrameDecoder &decoder_;
	DecodePlannerConfig config_;
	std::unique_ptr<GopSource> gops_;
	std::vector<KeptGop> kept_;
	size_t heldBytes_ = 0;
	DecodeWork work_;
	// The GOP the decoder was last opened or reset for, null while it is closed: its codec
	// and configuration are the run the decoder is open for, and while streamGop_ is set
	// its packets are the ones a pass sends.
	std::shared_ptr<const Gop> started_;
	// Where the decoder is in the stream: the GOP whose packets it was last given, the
	// next packet of it to send, whether it was flushed since, and whether it was given
	// anything at all since it was opened or reset.
	std::optional<size_t> streamGop_;
	size_t nextPacket_ = 0;
	// The packet after the last one whose frame came out in this pass over the GOP.
	size_t passNext_ = 0;
	// No frame is held from passNext_ up to this packet: making room went over them in
	// this pass, which holds nothing it has not come to.
	size_t aheadFrom_ = 0;
	// The packets of started_ by presentation time, then by index, to find the packet of
	// each frame that comes out.
	std::vector<std::pair<int64_t, size_t>> packetsByPts_;
	bool flushed_ = false;
	bool fresh_ = true;
	// The GOP last asked for.
	std::optional<size_t> lastGop_;
	// The time last asked for, and which way the playhead last moved to come to one.
	std::optional<Nanoseconds> lastTime_;
	PlayDirection heading_ = PlayDirection::Forward;
	// The GOPs found unavailable last, and when each may be read again. One holds back only
	// itself, so that the GOPs around it play on. Beyond these, the one that would be free
	// first is forgotten, and waits only as the GOPs that never failed do.
	struct UnavailableGop {
		size_t gop = 0;
		Nanoseconds freeAt = Nanoseconds::min();
	};
	std::array<UnavailableGop, 3> unavailable_;
	// When any GOP may be read again after one failed while another still waited: twice
	// kGopRetryInterval later at least, which leaves about four failed reads a second at
	// most however many GOPs are asked for. GOPs in memory never wait.
	Nanoseconds readsFreeAt_ = Nanoseconds::min();
	// What the call under way found of the GOP asked for, for DecodeResult::retryAt.
	std::optional<Nanoseconds> retryAt_;
};

} // namespace tapeloop
