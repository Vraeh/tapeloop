// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioFiller.hpp"

#include "../core/FakeClipAudio.hpp"
#include "FuzzInput.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

using namespace std::chrono_literals;
using tapeloop::AudioChunk;
using tapeloop::AudioDecodeStatus;
using tapeloop::AudioFill;
using tapeloop::AudioFiller;
using tapeloop::AudioFormat;
using tapeloop::AudioSink;
using tapeloop::AudioTick;
using tapeloop::AudioTimeline;
using tapeloop::AudioWindow;
using tapeloop::Nanoseconds;
using tapeloop::fuzz::FuzzInput;
using tapeloop::fuzz::require;
using tapeloop::test::CheckedClipPcm;
using tapeloop::test::FakeAudioDecoder;
using tapeloop::test::FakeClipAudio;
using tapeloop::test::FakeClock;
using tapeloop::test::kQuad;
using tapeloop::test::quadTime;

namespace {

constexpr Nanoseconds kClipStart = 7h + 123'456'789ns;
constexpr uint64_t kShown = 1;

// An input ends after either, which keeps the slowest ones to some tens of milliseconds.
constexpr int kMaxSteps = 300;
constexpr int kMaxDecodes = 100;

constexpr int64_t kMaxClipFrames = 20 * 48'000;
constexpr uint64_t kMaxRuns = 16;
// As much as the checks allow for.
constexpr uint64_t kMaxPriming = 4'000;
// Where less of a run is heard, there is no room for its fades.
constexpr int64_t kMinSmoothRun = 2'100;

// What a fill can take: the search of the longest clip and as many pieces as the window holds.
constexpr int kMaxWorks = 4'200;

constexpr std::array kFormats{kQuad,
			      kQuad,
			      kQuad,
			      kQuad,
			      AudioFormat{48'000, 2, 2},
			      AudioFormat{44'100, 4, 4},
			      AudioFormat{8'000, 1, 1},
			      AudioFormat{200'000, 2, 2}};

class NoSink final : public AudioSink {
public:
	void push(const AudioChunk &) noexcept override {}
};

class Player {
public:
	explicit Player(FuzzInput &input)
		: clipFrames_(static_cast<int64_t>(input.below(kMaxClipFrames))),
		  source_(kClipStart),
		  checked_(source_, clipFrames_),
		  filler_(window_, turned_, source_, decoder_, kShown, {.clock = FakeClock::read})
	{
		FakeClock::now = 0ns;
		tick_.videoTime = 1h;
		tick_.interval = 20ms;
		tick_.withAudio = true;
		tick_.shown = kShown;
		tick_.clipStart = kClipStart;
		tick_.clipEnd = kClipStart + quadTime(clipFrames_);
		tick_.playing = true;

		int64_t first = -static_cast<int64_t>(input.below(3'000));
		for (int runs = input.byte() % kMaxRuns; runs > 0 && first < clipFrames_; --runs) {
			first = addRun(input, first);
		}
	}

	void step(FuzzInput &input)
	{
		switch (input.byte() % 16) {
		case 0:
			place_ = static_cast<int64_t>(input.below(static_cast<uint64_t>(clipFrames_) + 1));
			break;
		case 1:
			tick_.playing = !tick_.playing;
			break;
		case 2:
			tick_.scrubbing = !tick_.scrubbing;
			break;
		case 3:
			tick_.rate = std::array{1000, 500, 250, 100, -1000, 2000}[input.byte() % 6];
			tick_.slowMotion = input.flag();
			break;
		case 4:
			tick_.withAudio = !tick_.withAudio;
			break;
		case 5:
			tick_.shown = input.byte() % 4 == 0 ? kShown + 1 : kShown;
			break;
		case 6:
			breakSource(input);
			break;
		case 7:
			breakDecoder(input);
			break;
		case 8:
			source_.readTakes = input.byte() * 1ms;
			break;
		case 9:
			FakeClock::now += input.byte() * 100ms;
			break;
		case 10:
			backwards_ = !backwards_;
			break;
		default:
			break;
		}
		play();
		for (int works = input.byte() % 4; works > 0; --works) {
			work();
		}
	}

	// Whatever happened, once nothing is broken the filler comes to rest with audio to play.
	void finish()
	{
		source_.faults.clear();
		decoder_.faults.clear();
		source_.readTakes = 0ns;
		FakeClock::now += 1h;
		tick_.scrubbing = false;
		tick_.withAudio = true;
		tick_.shown = kShown;
		tick_.rate = 1000;
		rest();
		tick_.rate = -1000;
		backwards_ = true;
		rest();
	}

	int decodes() const { return decoder_.decodes; }

private:
	void rest()
	{
		play();
		AudioFill fill;
		for (int works = 0; works < kMaxWorks && fill.again == AudioFill::Again::Now; ++works) {
			fill = work();
		}
		require(fill.again == AudioFill::Again::AfterTick || fill.again == AudioFill::Again::Never);
		require((fill.again == AudioFill::Again::AfterTick) == play());
		require(checked_.wrong == 0);
		require(!smooth_ || checked_.clicks == 0);
	}

	// Where the next run starts.
	int64_t addRun(FuzzInput &input, int64_t first)
	{
		const AudioFormat &format = kFormats[input.byte() % kFormats.size()];
		const auto frames = 1 + static_cast<int64_t>(input.below(kMaxClipFrames));
		source_.addRun(first, first + frames, format, 1 + static_cast<int64_t>(input.below(kMaxPriming)));
		const int64_t last = first + frames * 48'000 / format.sampleRate + 1;
		if (format != kQuad) {
			checked_.allowSilence(first, std::max(last, first + frames));
		}
		const auto distance = static_cast<int64_t>(input.below(20'000));
		const int64_t next = input.flag() ? last + distance : std::max(last - distance, first + 1);
		smooth_ = smooth_ && format == kQuad && std::min(frames, next - first) >= kMinSmoothRun;
		return next;
	}

	void breakSource(FuzzInput &input)
	{
		const auto first = static_cast<int64_t>(input.below(kMaxClipFrames));
		const int64_t last = first + 1 + static_cast<int64_t>(input.below(50'000));
		const bool damaged = input.flag();
		source_.faults.push_back({first, last, damaged, input.byte() % 5 - 1});
		if (damaged) {
			smooth_ = false;
			checked_.allowSilence(first, last);
		}
	}

	void breakDecoder(FuzzInput &input)
	{
		const auto frame = static_cast<int64_t>(input.below(kMaxClipFrames));
		const AudioDecodeStatus status = std::array{AudioDecodeStatus::InvalidData,
							    AudioDecodeStatus::Unsupported,
							    AudioDecodeStatus::OutOfMemory}[input.byte() % 3];
		decoder_.faults.push_back({frame, status, input.byte() % 5 - 1});
		if (status != AudioDecodeStatus::OutOfMemory) {
			smooth_ = false;
			checked_.allowSilence(frame, frame + 1);
		}
	}

	// Whether there was audio to play.
	bool play()
	{
		tick_.position = kClipStart + quadTime(place_);
		AudioTick tick = backwards_ && tick_.rate < 0 ? tapeloop::mirrored(tick_) : tick_;
		AudioWindow::Reading reading(window_, tick);
		const bool plays = reading.pcm() != nullptr;
		const bool checks = plays && reading.format().sampleRate == kQuad.sampleRate &&
				    reading.format().channels == kQuad.channels;
		tick.pcm = checks ? checked_.through(reading, tick.reversed) : reading.pcm();
		timeline_.tick(tick, sink_);

		tick_.videoTime += tick_.interval;
		if (tick_.playing && !tick_.scrubbing) {
			place_ = std::clamp(place_ + 960 * tick_.rate / 1000, int64_t{0}, clipFrames_);
		}
		return plays;
	}

	AudioFill work()
	{
		const size_t reads = source_.reads.size();
		const int decodes = decoder_.decodes;
		const AudioFill fill = filler_.work();
		// In reverse a piece before another format is read twice.
		require(source_.reads.size() - reads <= (window_.reversed() ? 2 : 1));
		require(decoder_.decodes - decodes <= 1);
		if (source_.reads.size() > reads) {
			const FakeClipAudio::Read &read = source_.reads.back();
			require(read.from >= tick_.clipStart && read.from < read.to && read.to <= tick_.clipEnd);
			// The ends are rounded to a frame, and the last one of the clip is whole. In reverse a
			// piece is heard with a fade around it.
			require(read.to - read.from <= AudioFiller::kPiece + (window_.reversed() ? 22ms : 1ms));
			require(tick_.withAudio && tick_.shown == kShown);
		}
		// In reverse what was decoded of the piece is not kept.
		if (fill.problem == AudioFill::Problem::OutOfMemory && !window_.reversed()) {
			checked_.allowCut(window_.next());
		}
		return fill;
	}

	int64_t clipFrames_;
	int64_t place_ = 0;
	FakeClipAudio source_;
	FakeAudioDecoder decoder_;
	AudioWindow window_;
	AudioWindow turned_;
	CheckedClipPcm checked_;
	AudioFiller filler_;
	AudioTimeline timeline_;
	NoSink sink_;
	AudioTick tick_;
	// Whether a clip that plays backwards is mirrored, and so heard.
	bool backwards_ = false;
	// Whether every edge of the audio is one that the window fades.
	bool smooth_ = true;
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	FuzzInput input(data, size);
	Player player(input);
	for (int steps = 0; steps < kMaxSteps && player.decodes() < kMaxDecodes && !input.empty(); ++steps) {
		player.step(input);
	}
	player.finish();
	return 0;
}
