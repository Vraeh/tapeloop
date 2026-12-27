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

inline constexpr int64_t kLeastDecodedCacheMiB = 128;
inline constexpr int64_t kDefaultDecodedCacheMiB = 512;
inline constexpr size_t kDefaultDecodedCacheBytes = static_cast<size_t>(kDefaultDecodedCacheMiB) << 20;

// How long an unavailable GOP is left alone, at least and at most: four times what the
// read took, since one that fails on a disk that is gone may take seconds and whatever
// the caller wants next waits for it.
inline constexpr Nanoseconds kGopRetryInterval = std::chrono::milliseconds{250};
inline constexpr Nanoseconds kMaxGopRetryInterval = std::chrono::seconds{30};

Nanoseconds steadyTime() noexcept;

struct DecodePlannerConfig {
	// At least one. Two let reverse play decode the GOP before the one on screen
	// ahead of time.
	size_t keptGops = 2;
	// The frame asked for is kept whatever its size.
	size_t maxBytes = kDefaultDecodedCacheBytes;
	// Paces the reads of unavailable GOPs.
	Nanoseconds (*clock)() noexcept = steadyTime;
};

// An integrated adapter's own memory is a small part of system memory set aside, so its
// frames count as System.
enum class FrameMemory { Video, System };

struct MemorySizes {
	uint64_t dedicatedVideo = 0;
	uint64_t system = 0;
};

struct DecodedCacheBounds {
	uint64_t leastMiB = 0;
	uint64_t mostMiB = 0;
};

DecodedCacheBounds decodedCacheBounds(FrameMemory where, MemorySizes sizes) noexcept;
size_t decodedCacheBytes(int64_t settingMiB, FrameMemory where, MemorySizes sizes) noexcept;

// For tests and measurements.
struct DecodeWork {
	uint64_t opens = 0;
	uint64_t resets = 0;
	uint64_t flushes = 0;
	uint64_t packetsSent = 0;
	uint64_t framesReceived = 0;
};

struct DecodeResult {
	DecodeStatus status = DecodeStatus::Ok;
	// Owned by the planner, valid until its next call.
	DecodedFrame frame;
	// When a GOP that was unavailable is worth asking for again, on the planner's
	// clock.
	std::optional<Nanoseconds> retryAt = std::nullopt;
};

// Decides what to feed a FrameDecoder so that the frame the playhead wants is ready. The
// frames of the last GOPs are kept, for stepping back and reverse play.
//
// Runs are told apart by their codec and the bytes of their configuration, so that the
// buffer's GOPs and their copies read from disk share one open. Without a configuration
// the stream carries the parameter sets, and a reset is enough between two runs of one
// codec.
//
// A frame the decoder never gives, or whose GOP cannot be read, is InvalidData. A GOP
// that was unavailable is read again after a while, not on every frame, since its file
// may stay gone. One the decoder refuses is given up after a few passes, and tried again
// when the playhead turns round.
//
// Once warm, deciding allocates nothing unless a GOP is longer than any kept before.
// Everything runs on the caller's thread.
class DecodePlanner {
public:
	explicit DecodePlanner(FrameDecoder &decoder, DecodePlannerConfig config = {});
	// Gives every kept frame back and closes the decoder.
	~DecodePlanner();

	DecodePlanner(const DecodePlanner &) = delete;
	DecodePlanner &operator=(const DecodePlanner &) = delete;
	DecodePlanner(DecodePlanner &&) = delete;
	DecodePlanner &operator=(DecodePlanner &&) = delete;

	// The kept frames go back to the decoder. Null, like an empty clip, leaves
	// nothing to show.
	void load(std::unique_ptr<GopSource> gops);
	void load(Clip clip) { load(std::make_unique<ClipGops>(std::move(clip))); }

	// A smaller cap gives nothing back until the next frame comes out.
	void setMaxBytes(size_t bytes) noexcept { config_.maxBytes = bytes; }
	size_t maxBytes() const noexcept { return config_.maxBytes; }

	// The frame on screen at t, as Clip::locate picks it.
	DecodeResult frameAt(Nanoseconds t);

	// Decodes the GOP before the one last shown, which only reverse play needs.
	DecodeStatus prefetch(PlayDirection direction);

	const DecodeWork &work() const noexcept { return work_; }
	size_t keptGopCount() const noexcept { return kept_.size(); }
	size_t heldFrames() const noexcept;
	size_t heldBytes() const noexcept { return heldBytes_; }
	// Of the packet index, as long as the longest GOP decoded since the clip was
	// loaded or the device was lost.
	size_t indexBytes() const noexcept;

private:
	struct KeptGop {
		size_t gop = 0;
		// By packet index, in decode order.
		std::vector<std::optional<DecodedFrame>> frames;
		// Given back to stay within maxBytes, by packet index.
		std::vector<char> dropped;
		size_t received = 0;
		// The packet after the last frame any pass brought out. A frame before it
		// neither held nor dropped is one the decoder never gives, since it skips
		// the same ones on every pass.
		size_t reached = 0;
		// Every frame the decoder gives came out.
		bool complete = false;
		// Passes the decoder refused something in: the latest ones at the same
		// place, all since the playhead last turned round, and that place.
		int failures = 0;
		int failedPasses = 0;
		size_t failedFrom = 0;
		// No frame is held outside [low, high) but maybe the one at `spared`, so
		// that making room does not walk again over the frames it gave back.
		size_t low = 0;
		size_t high = 0;
		size_t spared = 0;
	};

	KeptGop &keep(size_t gop);
	KeptGop *find(size_t gop) noexcept;
	static bool givenUp(const KeptGop &kept, size_t packet) noexcept;
	void release(KeptGop &kept) noexcept;
	void releaseAll() noexcept;
	void drop(KeptGop &kept, size_t packet) noexcept;
	// False when it still does not fit. Never gives back the frame wanted; the ones
	// just before it, which reverse play needs next, go last.
	bool makeRoom(KeptGop &kept, size_t bytes, size_t wanted) noexcept;
	bool fits(size_t bytes) const noexcept;
	// Both return the packet they stopped at.
	size_t dropUp(KeptGop &kept, size_t from, size_t to, size_t bytes, size_t wanted) noexcept;
	size_t dropDown(KeptGop &kept, size_t from, size_t to, size_t bytes) noexcept;
	void dropSpared(KeptGop &kept, size_t bytes, size_t wanted) noexcept;
	// The whole GOP when packet is past its end.
	DecodeStatus decode(size_t gop, size_t packet);
	GopRead readGop(size_t gop) noexcept;
	DecodeStatus startAt(size_t gop, std::shared_ptr<const Gop> source);
	DecodeStatus receiveAll(KeptGop &kept, size_t wanted);
	std::optional<size_t> packetOf(int64_t pts) const noexcept;
	// A lost device also takes the kept frames and the decoder, which the next pass
	// opens again.
	DecodeStatus fail(DecodeStatus status) noexcept;

	FrameDecoder &decoder_;
	DecodePlannerConfig config_;
	std::unique_ptr<GopSource> gops_;
	std::vector<KeptGop> kept_;
	size_t heldBytes_ = 0;
	DecodeWork work_;
	// The GOP the decoder was last opened or reset for, null while it is closed.
	std::shared_ptr<const Gop> started_;
	// Where the decoder is in the stream.
	std::optional<size_t> streamGop_;
	size_t nextPacket_ = 0;
	// The packet after the last frame that came out in this pass.
	size_t passNext_ = 0;
	// No frame is held from passNext_ up to here, as making room went over them in
	// this pass.
	size_t aheadFrom_ = 0;
	// By presentation time, then packet index.
	std::vector<std::pair<int64_t, size_t>> packetsByPts_;
	bool flushed_ = false;
	// Nothing was sent since the decoder was opened or reset.
	bool fresh_ = true;
	std::optional<size_t> lastGop_;
	std::optional<Nanoseconds> lastTime_;
	PlayDirection heading_ = PlayDirection::Forward;
	// One holds back only itself, so that the GOPs around it play on.
	struct UnavailableGop {
		size_t gop = 0;
		Nanoseconds freeAt = Nanoseconds::min();
	};
	std::array<UnavailableGop, 3> unavailable_;
	// Bounds the failed reads to about four a second, however many GOPs are asked
	// for.
	Nanoseconds readsFreeAt_ = Nanoseconds::min();
	// For DecodeResult::retryAt.
	std::optional<Nanoseconds> retryAt_;
};

} // namespace tapeloop
