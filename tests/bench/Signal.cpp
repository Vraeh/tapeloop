// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "Signal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace tapeloop::bench {
namespace {

constexpr size_t kLoopSamples = size_t{60} * kSampleRate;
constexpr double kTwoPi = 2.0 * std::numbers::pi;

// SplitMix64: the standard library's distributions differ between platforms.
class Random {
public:
	explicit Random(uint64_t seed) noexcept : state_(seed) {}

	// Uniform in [-1, 1).
	double next() noexcept
	{
		state_ += 0x9e3779b97f4a7c15;
		uint64_t bits = state_;
		bits = (bits ^ (bits >> 30)) * 0xbf58476d1ce4e5b9;
		bits = (bits ^ (bits >> 27)) * 0x94d049bb133111eb;
		bits ^= bits >> 31;
		return static_cast<double>(bits >> 11) * 0x1p-52 - 1.0;
	}

private:
	uint64_t state_;
};

double secondsAt(size_t sample) noexcept
{
	return static_cast<double>(sample) / kSampleRate;
}

double wave(double frequency, double time) noexcept
{
	return std::sin(kTwoPi * frequency * time);
}

void addCrowd(std::span<float> out, double channel, Random &random)
{
	double low = 0.0;
	double middle = 0.0;
	for (size_t i = 0; i < out.size(); ++i) {
		const double time = secondsAt(i);
		const double white = random.next();
		low += 0.02 * (white - low);
		middle += 0.25 * (white - middle);
		const double level = 0.25 + 0.12 * wave(1.0 / (11.0 + 2.0 * channel), time);
		out[i] += static_cast<float>(level * (4.0 * low + 0.6 * middle + 0.05 * white));
	}
}

// Harmonics of a gliding pitch, stronger around the formants of a vowel, in syllables and
// phrases.
void addSpeech(std::span<float> out, double channel)
{
	constexpr size_t kHarmonics = 24;
	const double pitch = 120.0 + 9.0 * channel;
	std::array<double, kHarmonics> weights{};
	for (size_t i = 0; i < kHarmonics; ++i) {
		const double frequency = pitch * static_cast<double>(i + 1);
		const auto formant = [frequency](double center, double width) {
			const double distance = (frequency - center) / width;
			return std::exp(-distance * distance);
		};
		weights[i] = 0.3 / static_cast<double>(i + 1) + formant(600.0, 200.0) + 0.5 * formant(1400.0, 250.0) +
			     0.25 * formant(2600.0, 300.0);
	}
	double phase = 0.0;
	for (size_t i = 0; i < out.size(); ++i) {
		const double time = secondsAt(i);
		phase += kTwoPi * pitch * (1.0 + 0.12 * wave(0.4, time) + 0.02 * wave(5.0, time)) / kSampleRate;
		const double phrase = std::clamp(4.0 * wave(0.17 + 0.01 * channel, time) + 1.0, 0.0, 1.0);
		const double level = 0.06 * phrase * std::max(0.0, wave(4.0 + 0.1 * channel, time));
		// sin(k x) from the two before it, for one sine and one cosine a sample.
		const double twiceCosine = 2.0 * std::cos(phase);
		double previous = 0.0;
		double current = std::sin(phase);
		double sum = 0.0;
		for (const double weight : weights) {
			sum += weight * current;
			const double next = twiceCosine * current - previous;
			previous = current;
			current = next;
		}
		out[i] += static_cast<float>(level * sum);
	}
}

// Two steady tones and a referee's whistle now and then.
void addTones(std::span<float> out, double channel)
{
	for (size_t i = 0; i < out.size(); ++i) {
		const double time = secondsAt(i);
		double sum = 0.02 * wave(440.0 + 55.0 * channel, time) + 0.01 * wave(5000.0 + 310.0 * channel, time);
		if (std::fmod(time + channel, 9.0) < 0.6) {
			sum += 0.1 * (1.0 + 0.5 * wave(35.0, time)) * wave(2900.0 + 70.0 * channel, time);
		}
		out[i] += static_cast<float>(sum);
	}
}

void addRumble(std::span<float> out, Random &random)
{
	double first = 0.0;
	double second = 0.0;
	for (size_t i = 0; i < out.size(); ++i) {
		first += 0.008 * (random.next() - first);
		second += 0.008 * (first - second);
		out[i] += static_cast<float>(4.0 * second + 0.05 * wave(45.0, secondsAt(i)));
	}
}

} // namespace

Signal::Signal(size_t channels) : channels_(channels, std::vector<float>(kLoopSamples)) {}

void Signal::read(size_t channel, int64_t position, std::span<float> out) const noexcept
{
	const std::vector<float> &loop = channels_[channel];
	size_t from = static_cast<size_t>(position) % loop.size();
	while (!out.empty()) {
		const size_t count = std::min(out.size(), loop.size() - from);
		std::copy_n(&loop[from], count, out.data());
		out = out.subspan(count);
		from = 0;
	}
}

Signal Signal::match(size_t channels)
{
	Signal signal(channels);
	for (size_t i = 0; i < channels; ++i) {
		Random random(i + 1);
		if (channels > kLfeChannel && i == kLfeChannel) {
			addRumble(signal.channels_[i], random);
			continue;
		}
		const auto channel = static_cast<double>(i);
		addCrowd(signal.channels_[i], channel, random);
		addSpeech(signal.channels_[i], channel);
		addTones(signal.channels_[i], channel);
	}
	return signal;
}

Signal Signal::whiteNoise(size_t channels)
{
	Signal signal(channels);
	for (size_t i = 0; i < channels; ++i) {
		Random random(i + 101);
		std::ranges::generate(signal.channels_[i], [&] { return static_cast<float>(0.25 * random.next()); });
	}
	return signal;
}

} // namespace tapeloop::bench
