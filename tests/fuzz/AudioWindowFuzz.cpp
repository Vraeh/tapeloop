// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioWindow.hpp"

#include "FuzzInput.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <numbers>
#include <optional>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioChunk;
using tapeloop::AudioSink;
using tapeloop::AudioTick;
using tapeloop::AudioTimeline;
using tapeloop::AudioWindow;
using tapeloop::FrameRange;
using tapeloop::kMaxPcmChannels;
using tapeloop::Nanoseconds;
using tapeloop::PcmFormat;
using tapeloop::PcmProvider;
using tapeloop::fuzz::FuzzInput;
using tapeloop::fuzz::require;

namespace {

// An input ends after either, which keeps the slowest ones to some tens of milliseconds.
constexpr int kMaxSteps = 200;
constexpr int64_t kMaxSamples = 1'500'000;
constexpr int kMaxFormats = 6;
constexpr int64_t kMaxPiece = 6'000;

struct Frame {
	// The piece it came in, zero for silence, and its place there.
	uint32_t piece = 0;
	uint32_t offset = 0;
	double gain = 1.0;
	int fades = 0;
};

// The rules of the window, one frame at a time.
class Model {
public:
	void prepare(const PcmFormat &format, Nanoseconds ahead)
	{
		const PcmFormat old = format_;
		const int64_t oldRoom = capacity_;
		const auto frames = [&format](Nanoseconds time) {
			return static_cast<int64_t>(
				std::llround(static_cast<double>(time / 1ms) * format.sampleRate / 1e3));
		};
		format_ = format;
		fade_ = std::max<int64_t>(frames(10ms), 1);
		behind_ = frames(100ms);
		capacity_ = behind_ + frames(std::clamp<Nanoseconds>(ahead, 0ns, 10s)) + fade_;
		if (format_ != old || capacity_ != oldRoom) {
			forget();
		}
	}
	void refuse()
	{
		format_ = {};
		capacity_ = 0;
		forget();
	}
	bool prepared() const { return capacity_ != 0; }
	const PcmFormat &format() const { return format_; }
	int64_t fadeFrames() const { return fade_; }

	bool holds(const AudioTick &tick) const { return shown_ == tick.shown && reversed_ == tick.reversed; }
	bool reversed() const { return reversed_; }
	FrameRange covered() const { return {begin_, end_}; }
	int64_t next() const { return begin_ + static_cast<int64_t>(frames_.size()); }
	int64_t room() const { return begin_ + capacity_ - next(); }
	int64_t clipFrames() const { return clipFrames_; }

	AudioWindow::Follow follow(uint64_t shown, const std::optional<AudioTick> &tick)
	{
		if (!prepared() || !tick || tick->shown != shown) {
			return AudioWindow::Follow::Elsewhere;
		}
		const FrameRange needed = tapeloop::framesNeeded(*tick, format_.sampleRate);
		const int64_t kept = std::max<int64_t>(needed.begin - behind_, 0);
		if (holds(*tick) && needed.begin >= begin_ && kept <= next()) {
			while (begin_ < std::min(kept, end_)) {
				frames_.pop_front();
				++begin_;
			}
			return AudioWindow::Follow::GoesOn;
		}
		startOver(shown, tick->reversed, kept, tapeloop::framesNeeded(atEnd(*tick), format_.sampleRate).end);
		return AudioWindow::Follow::StartedOver;
	}

	void startOver(uint64_t shown, bool reversed, int64_t first, int64_t clipFrames)
	{
		forget();
		shown_ = shown;
		reversed_ = reversed;
		begin_ = end_ = segment_ = first;
		clipFrames_ = clipFrames;
	}

	size_t write(int64_t first, int64_t count, uint32_t piece)
	{
		if (!shown_ || finished_) {
			return static_cast<size_t>(count);
		}
		const bool fresh = !silent_ && !sounding_;
		const bool goesOn = fresh ? first <= next() + 1
					  : sounding_ && first >= next() - 1 && first <= next() + 1;
		int64_t dropped = 0;
		if (goesOn) {
			dropped = fresh ? std::max<int64_t>(next() - first, 0) : 0;
		} else {
			const int64_t place = placeFor(first);
			if (first + count <= place) {
				return static_cast<size_t>(count);
			}
			end(place);
			if (first > next() && !fill(first)) {
				return 0;
			}
			dropped = next() - first;
			segment_ = next();
			fadesIn_ = true;
		}
		if (dropped >= count) {
			return static_cast<size_t>(count);
		}
		silent_ = false;
		sounding_ = true;
		int64_t frame = dropped;
		for (; frame < count && room() > 0; ++frame) {
			Frame held{piece, static_cast<uint32_t>(frame), 1.0, 0};
			if (fadesIn_ && next() - segment_ < fade_) {
				fade(held, next() - segment_);
			}
			frames_.push_back(held);
		}
		end_ = std::max({end_, segment_, next() - fade_});
		return static_cast<size_t>(frame);
	}

	bool silence(int64_t until)
	{
		if (!shown_ || finished_ || (!silent_ && until <= next() + 1)) {
			return true;
		}
		end(next());
		return fill(until);
	}

	bool finish()
	{
		if (!shown_ || finished_) {
			return true;
		}
		if (!silence(clipFrames_)) {
			return false;
		}
		if (next() < clipFrames_) {
			if (room() == 0) {
				return false;
			}
			frames_.push_back({});
		}
		end_ = next();
		finished_ = true;
		return true;
	}

	// A frame that was read, which has to go on from the one read before it: the next of the
	// same audio with about the same gain, or both near silence.
	const Frame &read(int64_t frame)
	{
		const Frame &held = frames_[static_cast<size_t>(frame - begin_)];
		if (last_ && frame == readEnd_) {
			const double step = std::numbers::pi / (2.0 * static_cast<double>(fade_)) + 1e-9;
			const double before = last_->piece == 0 ? 0.0 : last_->gain;
			const double after = held.piece == 0 ? 0.0 : held.gain;
			require(std::abs(after - before) <= step * std::max({held.fades, last_->fades, 1}));
			const bool sameAudio = held.piece == last_->piece && held.offset == last_->offset + 1;
			const bool nextPiece = held.piece != last_->piece && held.piece != 0 && last_->piece != 0 &&
					       joined(frame);
			require(sameAudio || nextPiece || (before <= step && after <= step));
		}
		last_ = held;
		readEnd_ = frame + 1;
		return held;
	}

private:
	static AudioTick atEnd(AudioTick tick)
	{
		tick.position = tick.clipEnd;
		return tick;
	}
	void forget()
	{
		shown_.reset();
		frames_.clear();
		joins_.clear();
		begin_ = end_ = segment_ = 0;
		readEnd_ = std::numeric_limits<int64_t>::min();
		last_.reset();
		silent_ = sounding_ = fadesIn_ = finished_ = false;
	}
	// Whether two pieces meet at a frame without a join.
	bool joined(int64_t frame) const { return std::ranges::find(joins_, frame) == joins_.end(); }

	void fade(Frame &frame, int64_t away) const
	{
		const double place = (static_cast<double>(away) + 0.5) / static_cast<double>(fade_);
		frame.gain *= 0.5 - 0.5 * std::cos(std::numbers::pi * place);
		++frame.fades;
	}

	// The first place from where a piece starts that leaves what was read as it was, and room
	// for a fade out of the audio that ends there.
	int64_t placeFor(int64_t first) const
	{
		int64_t place = std::max(first, begin_);
		if (first < segment_ && readEnd_ <= segment_) {
			while (place < segment_ && readEnd_ > place - fade_) {
				++place;
			}
			return place;
		}
		const auto cutsWhatWasRead = [this](int64_t at) {
			return readEnd_ > segment_ && readEnd_ > (silent_ ? at : at - fade_);
		};
		while (place < next() && cutsWhatWasRead(place)) {
			++place;
		}
		return std::min(place, next());
	}

	void end(int64_t place)
	{
		if (place < segment_ || sounding_) {
			const int64_t from = std::max({place - fade_, begin_, place < segment_ ? begin_ : segment_});
			for (int64_t frame = from; frame < place; ++frame) {
				fade(frames_[static_cast<size_t>(frame - begin_)], place - frame - 1);
			}
			end_ = std::min(end_, from);
		}
		end_ = std::min(end_, place);
		frames_.resize(static_cast<size_t>(place - begin_));
		std::erase_if(joins_, [place](int64_t join) { return join > place; });
		joins_.push_back(place);
		if (!silent_) {
			segment_ = place;
		}
		silent_ = true;
		sounding_ = false;
	}

	bool fill(int64_t until)
	{
		while (next() < until && room() > 0) {
			frames_.push_back({});
		}
		joins_.push_back(next());
		end_ = next();
		return next() >= until;
	}

	PcmFormat format_;
	int64_t fade_ = 1;
	int64_t behind_ = 0;
	int64_t capacity_ = 0;

	std::optional<uint64_t> shown_;
	bool reversed_ = false;
	int64_t clipFrames_ = 0;
	std::deque<Frame> frames_;
	std::vector<int64_t> joins_;
	int64_t begin_ = 0;
	int64_t end_ = 0;
	int64_t segment_ = 0;
	bool silent_ = false;
	bool sounding_ = false;
	bool fadesIn_ = false;
	bool finished_ = false;

	int64_t readEnd_ = std::numeric_limits<int64_t>::min();
	std::optional<Frame> last_;
};

// The level that the reader sets, one frame at a time.
class Level {
public:
	void set(float gain, int64_t frames)
	{
		gain = std::isfinite(gain) && gain > 0.0f ? gain : 0.0f;
		if (static_cast<double>(gain) != target_) {
			target_ = gain;
			step_ = (target_ - now_) / static_cast<double>(frames);
			left_ = frames;
		}
	}
	void start(float gain)
	{
		now_ = target_ = std::isfinite(gain) && gain > 0.0f ? gain : 0.0f;
		left_ = 0;
	}
	double next()
	{
		if (left_ > 0) {
			--left_;
			now_ = left_ == 0 ? target_ : now_ + step_;
		}
		return now_;
	}

private:
	double now_ = 1.0;
	double target_ = 1.0;
	double step_ = 0.0;
	int64_t left_ = 0;
};

// Passes what a timeline reads on to the window, and checks it.
class CheckedPcm final : public PcmProvider {
public:
	CheckedPcm(AudioWindow::Reading &reading, Model &model, Level &level, const AudioTick &tick)
		: reading_(reading),
		  model_(model),
		  level_(level),
		  held_(model.holds(tick) ? model.covered() : FrameRange{}),
		  needed_(tapeloop::framesNeeded(tick, model.format().sampleRate))
	{
	}

	PcmFormat format() const noexcept override
	{
		require(reading_.format() == model_.format());
		return model_.format();
	}
	// All a timeline reads is what its tick needs.
	void read(int64_t first, size_t frames, float *const *planes) noexcept override
	{
		require(first >= needed_.begin && first + static_cast<int64_t>(frames) <= needed_.end);
		readAny(first, frames, planes);
	}

	void readAny(int64_t first, size_t frames, float *const *planes) noexcept
	{
		reading_.read(first, frames, planes);
		for (size_t i = 0; i < frames; ++i) {
			const double level = level_.next();
			const int64_t frame = first + static_cast<int64_t>(i);
			Frame expected;
			if (frame >= held_.begin && frame < held_.end) {
				expected = model_.read(frame);
			}
			const double gain = expected.piece == 0 ? 0.0 : expected.gain * level;
			for (size_t channel = 0; channel < model_.format().channels; ++channel) {
				// Of the audio as it was given, since a gain rounds as one near 1 does.
				const double full = sampleOf(expected.piece, expected.offset, channel);
				require(gain == 0.0 ? planes[channel][i] == 0.0f
						    : std::abs(planes[channel][i] - gain * full) <= 1e-6 * full);
			}
		}
	}

	// The first channel is constant, so it carries the gain alone. None is louder than the
	// window lets through.
	static float sampleOf(uint32_t piece, uint32_t offset, size_t channel)
	{
		switch (channel) {
		case 0:
			return 1.0f;
		case 1:
			return 0x1p-10f * static_cast<float>(1 + piece % 1000);
		case 2:
			return 0x1p-22f * static_cast<float>(1 + offset);
		default:
			return static_cast<float>(channel) / 8;
		}
	}

private:
	AudioWindow::Reading &reading_;
	Model &model_;
	Level &level_;
	FrameRange held_;
	FrameRange needed_;
};

class NoSink final : public AudioSink {
public:
	void push(const AudioChunk &) noexcept override {}
};

template<typename T, size_t size> T choose(FuzzInput &input, const std::array<T, size> &values)
{
	return values[input.byte() % size];
}

// A player and its filler, which do what the input says and never two things at once.
class Player {
public:
	Player()
	{
		tick_.videoTime = 100s;
		tick_.interval = 20ms;
		tick_.withAudio = true;
		tick_.slowMotion = true;
		tick_.playing = true;
		tick_.shown = 1;
		tick_.clipStart = 40s;
		tick_.clipEnd = 50s;
		tick_.position = 40s;
		prepare({48'000, 2, 2}, 1s);
	}

	int64_t samples() const { return samples_; }

	void step(FuzzInput &input)
	{
		const uint8_t operation = input.byte();
		switch (operation % 8) {
		case 0:
		case 1:
			write(input);
			break;
		case 2:
			silence(input);
			break;
		case 3:
			control(input);
			tick();
			break;
		case 4:
			readAnywhere(input);
			break;
		case 5:
			if (operation >= 224 && operation < 240) {
				startOver(input);
				break;
			}
			follow(tick_.shown + (operation >= 240 ? 1 : 0));
			break;
		default:
			// Some audio that goes on, and some ticks of it.
			follow(tick_.shown);
			give(window_.next(), 1 + (operation >> 3) * 100);
			for (int i = 0; i < 1 + (operation >> 6); ++i) {
				tick();
			}
			break;
		}
	}

private:
	void prepare(const PcmFormat &format, Nanoseconds ahead)
	{
		const bool playable = format.sampleRate >= 1 && format.sampleRate <= 192'000 &&
				      format.layout == format.channels && format.channels >= 1 &&
				      format.channels <= 8 && format.channels != 7;
		require(window_.prepare(format, ahead) == playable);
		if (playable) {
			model_.prepare(format, ahead);
		} else {
			model_.refuse();
		}
		require((window_.bytes() != 0) == playable);
		check();
	}

	void follow(uint64_t shown)
	{
		require(window_.follow(shown) == model_.follow(shown, last_));
		check();
	}

	void startOver(FuzzInput &input)
	{
		const bool reversed = input.flag();
		const int64_t first = input.byte() * int64_t{1000};
		const int64_t clipFrames = first + input.byte() * int64_t{1000};
		if (model_.prepared()) {
			window_.startOver(tick_.shown, reversed, first, clipFrames);
			model_.startOver(tick_.shown, reversed, first, clipFrames);
		}
		check();
	}

	void give(int64_t first, int64_t count)
	{
		++piece_;
		const size_t channels = std::max<size_t>(model_.format().channels, 1);
		std::vector<float> samples(channels * static_cast<size_t>(count));
		std::vector<const float *> planes(channels);
		for (size_t channel = 0; channel < channels; ++channel) {
			float *plane = samples.data() + channel * static_cast<size_t>(count);
			planes[channel] = plane;
			for (int64_t frame = 0; frame < count; ++frame) {
				plane[frame] = CheckedPcm::sampleOf(piece_, static_cast<uint32_t>(frame), channel);
			}
		}
		samples_ += static_cast<int64_t>(samples.size());
		countSilence(first);
		// The model works in sums that do not overflow.
		const int64_t place = std::clamp(first, -kFar, kFar);
		require(window_.write(first, static_cast<size_t>(count), planes.data()) ==
			model_.write(place, count, piece_));
		check();
	}

	void write(FuzzInput &input)
	{
		constexpr std::array<int64_t, 8> kLengths{1'024, 1, 480, 100, 479, 2'000, 0, 0};
		int64_t count = choose(input, kLengths);
		count = count == 0 ? 1 + static_cast<int64_t>(input.below(kMaxPiece)) : count;
		give(place(input), count);
	}

	void silence(FuzzInput &input)
	{
		const uint8_t what = input.byte();
		if (what % 4 == 3) {
			countSilence(model_.clipFrames());
			require(window_.finish() == model_.finish());
		} else {
			const int64_t until = place(input);
			countSilence(until);
			require(window_.silence(until) == model_.silence(std::clamp(until, -kFar, kFar)));
		}
		check();
	}

	// A frame of the clip, most of the time close to where the last audio ended.
	int64_t place(FuzzInput &input)
	{
		constexpr std::array<int64_t, 16> kApart{0,    1,   -1,     2,     -2,     100,   -100, 480,
							 -480, 479, -1'024, 1'024, -5'000, 5'000, 0,    0};
		const uint8_t choice = input.byte();
		if (choice >= 240) {
			return input.i64();
		}
		if (choice >= 200) {
			return window_.next() + static_cast<int64_t>(input.below(40'000)) - 20'000;
		}
		return window_.next() + kApart[choice % kApart.size()];
	}

	void control(FuzzInput &input)
	{
		constexpr std::array<Nanoseconds, 8> kMoves{20ms, -20ms, 90ms, -90ms, 500ms, -500ms, 1ms, 0ns};
		constexpr std::array<int32_t, 8> kRates{1000, 500, 250, 333, 999, -1000, 2000, 0};
		constexpr std::array<Nanoseconds, 4> kIntervals{20ms, 16'666'667ns, 100ms, 750ms};
		constexpr std::array<uint32_t, 8> kSampleRates{48'000, 44'100, 192'000, 8'000, 1'000, 96'000, 0, 1};
		constexpr std::array<Nanoseconds, 4> kAhead{1s, 100ms, 0ns, -1s};
		constexpr std::array<float, 8> kGains{1.0f,  0.5f,  0.0f,  2.0f,
						      0.25f, -1.0f, 0.75f, std::numeric_limits<float>::quiet_NaN()};
		switch (input.byte() % 12) {
		case 0:
			tick_.position = tapeloop::saturatingAdd(tick_.position, choose(input, kMoves));
			break;
		case 1:
			tick_.position = tapeloop::saturatingAdd(
				tick_.clipStart,
				tapeloop::saturatingSub(tick_.clipEnd, tick_.clipStart) / 255 * input.byte());
			break;
		case 2:
			tick_.playing = !tick_.playing;
			break;
		case 3:
			tick_.rate = choose(input, kRates);
			break;
		case 4:
			tick_.interval = choose(input, kIntervals);
			break;
		case 5:
			++tick_.shown;
			tick_.clipEnd = tapeloop::saturatingAdd(tick_.clipStart, 10ms * input.byte());
			break;
		case 6:
			if (formats_++ < kMaxFormats) {
				const uint32_t sampleRate = choose(input, kSampleRates);
				const uint32_t channels = input.byte() % 10;
				prepare({sampleRate, channels, input.byte() % 16 == 0 ? 2 : channels},
					choose(input, kAhead));
			}
			break;
		case 7:
			gain_ = choose(input, kGains);
			startsGain_ = input.flag();
			break;
		case 8: {
			// To within a frame or so of either end of what is held.
			const Nanoseconds place = tapeloop::saturatingAdd(
				5ms, timeOf((input.flag() ? model_.covered().begin : window_.next()) +
					    input.byte() % 16 - 8));
			tick_.position = mirrors() ? tapeloop::saturatingSub(tick_.clipEnd, place)
						   : tapeloop::saturatingAdd(tick_.clipStart, place);
			break;
		}
		case 10:
			// The other direction, from where the clip is in this one.
			tick_.reversed = !tick_.reversed;
			break;
		case 11:
			backwards_ = !backwards_;
			break;
		default:
			++tick_.shown;
			tick_.clipStart = Nanoseconds{input.i64()};
			tick_.clipEnd = Nanoseconds{input.i64()};
			tick_.position = Nanoseconds{input.i64()};
			break;
		}
	}

	Nanoseconds timeOf(int64_t frames) const
	{
		const uint32_t sampleRate = std::max(model_.format().sampleRate, 1u);
		return Nanoseconds{tapeloop::rescale(frames, {1, static_cast<int32_t>(sampleRate)},
						     tapeloop::kNanosecondTimebase)};
	}

	// Whether a clip that plays backwards is mirrored now, and so heard.
	bool mirrors() const { return backwards_ && tick_.rate < 0; }
	AudioTick asked() const { return mirrors() ? tapeloop::mirrored(tick_) : tick_; }

	// One tick of a player, which then moves on.
	void tick()
	{
		{
			AudioTick tick = asked();
			AudioWindow::Reading reading(window_, tick);
			last_ = tick;
			if (gain_) {
				if (startsGain_) {
					reading.startGain(*gain_);
					level_.start(*gain_);
				} else {
					reading.setGain(*gain_);
					level_.set(*gain_, model_.prepared() ? model_.fadeFrames() : 1);
				}
				gain_.reset();
			}
			const FrameRange held = model_.holds(tick) ? model_.covered() : FrameRange{};
			const FrameRange needed = tapeloop::framesNeeded(tick, model_.format().sampleRate);
			const bool complete = model_.holds(tick) && needed.begin >= held.begin &&
					      needed.end <= held.end;
			require(reading.covered() == held);
			require(reading.pcm() == (complete ? &reading : nullptr));
			CheckedPcm pcm(reading, model_, level_, tick);
			tick.pcm = complete ? &pcm : nullptr;
			timeline_.tick(tick, sink_);
		}
		tick_.videoTime += tick_.interval;
		if (tick_.playing) {
			tick_.position = tapeloop::saturatingAdd(
				tick_.position, Nanoseconds{tick_.interval.count() * tick_.rate / 1000});
		}
		samples_ += tick_.interval / 1ms * model_.format().sampleRate / 1000 * model_.format().channels;
	}

	void readAnywhere(FuzzInput &input)
	{
		const size_t frames = input.byte() * size_t{16};
		int64_t first = place(input);
		first = std::clamp(first, -kFar, kFar);
		if (input.flag()) {
			first = model_.covered().begin - static_cast<int64_t>(frames / 2);
		}
		std::vector<float> samples(kMaxPcmChannels * frames, 9.0f);
		std::array<float *, kMaxPcmChannels> planes{};
		for (size_t channel = 0; channel < planes.size(); ++channel) {
			planes[channel] = samples.data() + channel * frames;
		}
		const AudioTick tick = asked();
		AudioWindow::Reading reading(window_, tick);
		last_ = tick;
		CheckedPcm(reading, model_, level_, tick).readAny(first, frames, planes.data());
		samples_ += static_cast<int64_t>(samples.size());
	}

	void countSilence(int64_t until)
	{
		if (until > model_.next()) {
			samples_ += std::min(std::clamp(until, -kFar, kFar) - model_.next(), model_.room()) *
				    model_.format().channels;
		}
	}

	void check()
	{
		require(window_.next() == model_.next() && window_.room() == model_.room());
		require(window_.reversed() == model_.reversed());
		require(window_.room() >= 0);
	}

	static constexpr int64_t kFar = int64_t{1} << 60;

	AudioWindow window_;
	Model model_;
	Level level_;
	AudioTimeline timeline_;
	NoSink sink_;
	AudioTick tick_;
	bool backwards_ = false;
	// The tick that the window saw last.
	std::optional<AudioTick> last_;
	std::optional<float> gain_;
	bool startsGain_ = false;
	uint32_t piece_ = 0;
	int formats_ = 0;
	int64_t samples_ = 0;
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	FuzzInput input(data, size);
	Player player;
	for (int steps = 0; steps < kMaxSteps && player.samples() < kMaxSamples && !input.empty(); ++steps) {
		player.step(input);
	}
	return 0;
}
