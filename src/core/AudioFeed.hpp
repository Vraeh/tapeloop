// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioEncoder.hpp"
#include "core/AudioIntake.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioRun.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"
#include "core/RawAudioRing.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <vector>

namespace tapeloop {

// Ending a run and starting another takes 15 to 30 ms of processor time in 7.1, so a source
// with a hole at every 10 ms packet would need more than the thread has. This many start in a
// row, then one each interval.
inline constexpr int kAudioRunBurst = 10;
inline constexpr Nanoseconds kAudioRunInterval = std::chrono::milliseconds{100};

// The encoder holds back the end of a run until it is finished, which is done once no audio has
// come for this long. A source that sends in bursts should not have a run for each.
inline constexpr Nanoseconds kAudioRunIdle = std::chrono::milliseconds{500};

inline constexpr Nanoseconds kAudioEncoderRetry = std::chrono::seconds{1};

struct AudioFeedStats {
	uint64_t runs = 0;
	uint64_t packets = 0;
	// Packets and runs the ring did not take, also for want of memory.
	uint64_t refused = 0;
	uint64_t encoderFailures = 0;
	AudioEncodeStatus lastFailure = AudioEncodeStatus::Ok;
	uint64_t framesLeftOut = 0;
};

// Encodes the captured audio of a source into the ring its replays are cut from. While it is
// off the audio is still timed, because the clock has to see every packet.
//
// After each drain the ring knows whether more audio may come.
//
// Audio that cannot be kept is silence in the replays and never something else: what the ring
// held for the same time goes too.
class AudioFeed final : private TimedAudioSink, private AudioPacketSink {
public:
	// Off at first. The encoder and the ring must outlive it, and nothing else may use the
	// encoder or start runs in the ring.
	AudioFeed(AudioFormat format, AudioEncoder &encoder, AudioRing &ring);

	~AudioFeed() override = default;
	AudioFeed(const AudioFeed &) = delete;
	AudioFeed &operator=(const AudioFeed &) = delete;
	AudioFeed(AudioFeed &&) = delete;
	AudioFeed &operator=(AudioFeed &&) = delete;

	// For the capture callback, which writes to it.
	RawAudioRing &captured() noexcept { return intake_.ring(); }

	// From any thread, and never waits for the encoder. `now` is on the OBS clock: packets
	// that arrived before it are not affected, however late they are drained.
	void setOn(bool on, Nanoseconds now) noexcept;

	// From one thread at a time, which can spend a while encoding. `now` is on the OBS clock. It
	// has to be called also while nothing comes, and once more after switching off, or the ring
	// misses what the encoder still holds.
	void drain(Nanoseconds now) noexcept;

	// From any thread. Never set back.
	AudioFeedStats stats() const noexcept;
	AudioIntakeStats intakeStats() const noexcept { return intake_.stats(); }

private:
	struct Change {
		Nanoseconds time{0};
		bool on = false;
	};

	void take(const TimedAudio &audio, const RawAudioPacket &packet) noexcept override;
	void take(const EncodedAudioPacket &packet) noexcept override;

	std::optional<Change> nextChange(Nanoseconds until) noexcept;
	void applyChanges(Nanoseconds until) noexcept;
	// The lowest time there is when none waits.
	Nanoseconds lastChange() noexcept;

	bool startRun(Nanoseconds time, Nanoseconds arrival) noexcept;
	void finishRun(Nanoseconds arrival) noexcept;
	void encode(uint32_t frames, Nanoseconds arrival) noexcept;
	void leaveOut(Nanoseconds time, uint32_t frames) noexcept;
	void encoderFailed(AudioEncodeStatus status, Nanoseconds arrival) noexcept;

	AudioIntake intake_;
	AudioEncoder &encoder_;
	AudioRing &ring_;

	// Guards the three below. Each change is the opposite of the one before.
	std::mutex changesMutex_;
	std::array<Change, 8> changes_;
	size_t changeCount_ = 0;
	bool lastSet_ = false;

	// From here to the counters, only for the thread that drains.
	bool on_ = false;
	Nanoseconds onSince_{0};
	// The encoder's run is open in the ring. When it is not, an older one still can be.
	bool keeping_ = false;
	// When the last audio arrived, whether it was kept or not.
	Nanoseconds lastAudio_{0};
	// The ring holds nothing that plays from here on. At first it can have audio of any time
	// from another feed.
	Nanoseconds heardUntil_ = Nanoseconds::max();
	// Each run moves it on by an interval, up to a burst ahead of the audio.
	Nanoseconds runsPaidUntil_ = Nanoseconds::min();
	Nanoseconds retryAt_ = Nanoseconds::min();
	// One channel after the other, where planes_ points.
	std::vector<float> samples_;
	std::array<const float *, 8> planes_{};

	std::atomic<uint64_t> runs_{0};
	std::atomic<uint64_t> packets_{0};
	std::atomic<uint64_t> refused_{0};
	std::atomic<uint64_t> encoderFailures_{0};
	std::atomic<AudioEncodeStatus> lastFailure_{AudioEncodeStatus::Ok};
	std::atomic<uint64_t> framesLeftOut_{0};
};

} // namespace tapeloop
