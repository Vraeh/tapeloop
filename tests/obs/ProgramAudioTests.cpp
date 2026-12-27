// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AacAudio.hpp"
#include "AudioFeed.hpp"
#include "ObsFixture.hpp"
#include "TestPattern.hpp"
#include "ViewComputer.hpp"

#include "core/AudioClock.hpp"
#include "core/AudioIntake.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"
#include "core/RawAudioRing.hpp"
#include "obs/AudioCapture.hpp"
#include "obs/CaptureManager.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <obs.hpp>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioClock;
using tapeloop::AudioFormat;
using tapeloop::AudioIntakeStats;
using tapeloop::framesToTime;
using tapeloop::Nanoseconds;
using tapeloop::RawAudioPacket;
using tapeloop::RawAudioRing;
using tapeloop::TimedAudio;
using tapeloop::obs::captureAudio;
using tapeloop::obs::CaptureManager;
using tapeloop::obs::mixFormat;
using tapeloop::test::AudioFeed;
using tapeloop::test::collectionWithAudio;
using tapeloop::test::IdleHost;
using tapeloop::test::makeAacEncoder;
using tapeloop::test::ObsFixture;
using tapeloop::test::waitFor;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr Nanoseconds kPacket = 10ms;
// What OBS holds the program back by here.
constexpr uint32_t kBufferingMs = 2000;
constexpr uint64_t kHour = 3'600'000'000'000;

// libobs starts a source inside a tick at a whole sample, cutting off the rest, so the
// program has it up to a sample before its time and never after. It cuts a second time where
// it places audio apart from the rest in a buffer that no tick has reached yet, so the tests
// place it whole samples apart. The lengths added up on either side are each rounded to the
// nanosecond.
constexpr Nanoseconds kSample{20'834};
constexpr Nanoseconds kRounding{10};

// OBS with its fixed audio buffering: a packet can come this late and still play at its time.
// The tests feed packets as a device does, each when it is due, and a busy machine holds them
// up.
struct ProgramFixture : ObsFixture {
	ProgramFixture()
	{
		const obs_audio_info2 audio = {kStereo.sampleRate, SPEAKERS_STEREO, kBufferingMs, true};
		REQUIRE(obs_reset_audio2(&audio));
	}
};

// Finds the clicks in the program: single samples, each with a value of its own.
class Program {
public:
	Program() { obs_add_raw_audio_callback(0, nullptr, onAudio, this); }
	~Program() { obs_remove_raw_audio_callback(0, onAudio, this); }
	Program(const Program &) = delete;
	Program &operator=(const Program &) = delete;

	// When the program played it. Empty if it did not.
	std::optional<Nanoseconds> played(float click) const
	{
		const std::lock_guard lock(mutex_);
		const auto found = clicks_.find(click);
		return found == clicks_.end() ? std::nullopt : std::optional(found->second);
	}
	bool waitFor(float click) const
	{
		return tapeloop::test::waitFor([&] { return played(click).has_value(); }, 60s);
	}
	// Of the first audio it had.
	Nanoseconds start() const
	{
		const std::lock_guard lock(mutex_);
		return start_;
	}

private:
	static void onAudio(void *param, size_t, audio_data *audio)
	{
		auto *program = static_cast<Program *>(param);
		const Nanoseconds time(static_cast<int64_t>(audio->timestamp));
		const auto *samples = reinterpret_cast<const float *>(audio->data[0]);
		const std::lock_guard lock(program->mutex_);
		if (program->start_ == 0ns) {
			program->start_ = time;
		}
		for (uint32_t i = 0; i < audio->frames; ++i) {
			if (samples[i] != 0.0f) {
				program->clicks_.emplace(samples[i], time + framesToTime(i, kStereo.sampleRate));
			}
		}
	}

	mutable std::mutex mutex_;
	std::map<float, Nanoseconds> clicks_;
	Nanoseconds start_{0};
};

// The pace of a device, from its construction.
class Pace {
public:
	uint64_t start() const noexcept { return start_; }
	void wait(int packets = 1) noexcept
	{
		packets_ += static_cast<uint64_t>(packets);
		os_sleepto_ns(start_ + packets_ * static_cast<uint64_t>(kPacket.count()));
	}

private:
	uint64_t start_ = os_gettime_ns();
	uint64_t packets_ = 0;
};

// A source with a click in every packet, captured as the plugin does and timed by the clock.
class ClickSource {
public:
	struct Click {
		float value = 0.0f;
		// By the clock: of the click, and of the packet it is in.
		Nanoseconds time{0};
		Nanoseconds packetTime{0};
	};
	// How far the OBS clock was from the stamp of a packet, before and after it was sent.
	struct Lateness {
		Nanoseconds least{0};
		Nanoseconds most{0};
	};

	// The clicks of a second source are negative and a sample later, so that the program has
	// both.
	ClickSource(const char *name, uint32_t channel, bool second = false,
		    const char *id = tapeloop::test::kSilenceId)
		: source_(obs_source_create(id, name, nullptr, nullptr)),
		  feed_(source_, kStereo),
		  second_(second),
		  ring_(mixFormat())
	{
		obs_set_output_source(channel, source_);
	}
	~ClickSource() { obs_source_remove_audio_capture_callback(source_, captureAudio, &ring_); }
	ClickSource(const ClickSource &) = delete;
	ClickSource &operator=(const ClickSource &) = delete;

	obs_source_t *source() const { return source_; }
	void capture() { obs_source_add_audio_capture_callback(source_, captureAudio, &ring_); }
	uint64_t stamp() const noexcept { return feed_.stamp(); }
	void setStamp(uint64_t stamp) noexcept { feed_.setStamp(stamp); }

	Lateness push()
	{
		// Never on the first or the last frame, where the audio of another packet can
		// take its place by a sample.
		const size_t frame = 1 + sent_ * 137 % (feed_.frames() - 3) + (second_ ? 1 : 0);
		++sent_;
		value_ = static_cast<float>(sent_) / (second_ ? -8192 : 8192);
		into_ = framesToTime(frame, kStereo.sampleRate);
		feed_.samples()[frame] = value_;
		const Lateness lateness = send();
		feed_.samples()[frame] = 0.0f;
		return lateness;
	}
	// The end of the audio of a source that stops never plays.
	void pushSilence(Pace &pace)
	{
		for (int i = 0; i < 5; ++i) {
			send();
			pace.wait();
		}
	}

	// Of the packets captured.
	const std::vector<Click> &clicks() const { return clicks_; }
	// The last one sent, with its packet at this time.
	Click last(Nanoseconds packetTime) const { return {value_, packetTime + into_, packetTime}; }

private:
	Lateness send()
	{
		const auto late = [stamp = feed_.stamp()] {
			return Nanoseconds(static_cast<int64_t>(os_gettime_ns() - stamp));
		};
		Lateness lateness;
		lateness.least = late();
		feed_.push();
		lateness.most = late();
		while (const RawAudioPacket *packet = ring_.front()) {
			take(*packet);
			ring_.pop();
		}
		return lateness;
	}
	void take(const RawAudioPacket &packet)
	{
		const std::optional<TimedAudio> timed = clock_.place(packet.captured);
		REQUIRE(timed);
		std::vector<float> samples(packet.captured.frames);
		REQUIRE(ring_.copySamples(0, 0, samples) == samples.size());
		for (size_t i = 0; i < samples.size(); ++i) {
			if (samples[i] != 0.0f) {
				clicks_.push_back(
					{samples[i], timed->time + framesToTime(i, kStereo.sampleRate), timed->time});
			}
		}
	}

	OBSSourceAutoRelease source_;
	AudioFeed feed_;
	bool second_;
	RawAudioRing ring_;
	AudioClock clock_;
	size_t sent_ = 0;
	float value_ = 0.0f;
	Nanoseconds into_{0};
	std::vector<Click> clicks_;
};

// A device on a clock an hour ahead of OBS's, which sends from a thread that starts as it is
// created. Its first packets are held up and come all at once, and the others when they are
// due. After those of its own thread, whoever has the source goes on.
class LateAudio {
public:
	static constexpr const char *kId = "tapeloop_test_late_audio";
	static constexpr Nanoseconds kHeld = 200ms;

	explicit LateAudio(obs_source_t *source) : thread_([this, source] { send(source); }) {}
	~LateAudio() { thread_.join(); }
	LateAudio(const LateAudio &) = delete;
	LateAudio &operator=(const LateAudio &) = delete;

	static void registerSource()
	{
		obs_source_info info = {};
		info.id = kId;
		info.type = OBS_SOURCE_TYPE_INPUT;
		info.output_flags = OBS_SOURCE_AUDIO;
		info.get_name = [](void *) {
			return "Tapeloop test late audio";
		};
		info.create = [](obs_data_t *, obs_source_t *source) -> void * {
			return std::make_unique<LateAudio>(source).release();
		};
		info.destroy = [](void *data) {
			const std::unique_ptr<LateAudio> late(static_cast<LateAudio *>(data));
		};
		obs_register_source(&info);
	}
	static const LateAudio &of(obs_source_t *source)
	{
		return *static_cast<const LateAudio *>(obs_obj_get_data(source));
	}

	bool done() const { return done_; }
	// Once it is done: of its first packet, and where the next one starts.
	ClickSource::Lateness first() const { return first_; }
	uint64_t stamp() const { return stamp_; }

private:
	void send(obs_source_t *source)
	{
		constexpr int kPackets = 40;
		const Pace pace;
		AudioFeed feed(source, kStereo);
		feed.setStamp(pace.start() + kHour);
		const auto late = [&, stamp = feed.stamp()] {
			return Nanoseconds(static_cast<int64_t>(os_gettime_ns() - stamp));
		};
		os_sleepto_ns(pace.start() + static_cast<uint64_t>(kHeld.count()));
		first_.least = late();
		feed.push();
		first_.most = late();
		for (int i = 1; i < kPackets; ++i) {
			os_sleepto_ns(feed.stamp() - kHour);
			feed.push();
		}
		stamp_ = feed.stamp();
		done_ = true;
	}

	ClickSource::Lateness first_;
	uint64_t stamp_ = 0;
	std::atomic<bool> done_{false};
	std::thread thread_;
};

// Clicks with the times that the manager's own capture works out.
struct Timed {
	// Of the packet before them.
	ClickSource::Lateness before;
	std::vector<ClickSource::Click> clicks;
};

Timed sendTimed(const CaptureManager &manager, ClickSource &source, int packets)
{
	const auto stats = [&] {
		return manager.replayAudioStats().value_or(AudioIntakeStats{});
	};
	// What was sent before may still be on its way.
	const Nanoseconds start(static_cast<int64_t>(os_gettime_ns()));
	Timed timed;
	timed.before = source.push();
	REQUIRE(waitFor([&] { return stats().lastArrival >= start; }, 20s));

	std::optional<Nanoseconds> last = stats().lastTime;
	for (int i = 0; i < packets; ++i) {
		source.push();
		REQUIRE(waitFor([&] { return stats().lastTime != last; }, 20s));
		last = stats().lastTime;
		timed.clicks.push_back(source.last(*last));
	}
	return timed;
}

// Once a LateAudio has sent what its own thread does, goes on from there until it is on time.
void takeOver(ClickSource &source)
{
	const LateAudio &late = LateAudio::of(source.source());
	REQUIRE(waitFor([&] { return late.done(); }, 20s));
	source.setStamp(late.stamp());
	while (source.stamp() < os_gettime_ns() + kHour) {
		source.push();
	}
}

// How far the clock may be off the program, later if positive.
struct Error {
	Nanoseconds least{0};
	Nanoseconds most{0};
};

// Checks the clicks [from, to) against the program, and returns how many of them it had to
// have. It does not have what came before its first audio, nor what a later packet timed
// before it took the place of.
int check(const Program &program, const std::vector<ClickSource::Click> &clicks, size_t from, size_t to,
	  Error allowed = {})
{
	REQUIRE(from < to);
	REQUIRE(to <= clicks.size());
	Nanoseconds replaced = Nanoseconds::max();
	for (size_t i = clicks.size(); i > to; --i) {
		replaced = std::min(replaced, clicks[i - 1].packetTime);
	}
	int checked = 0;
	for (size_t i = to; i > from; --i) {
		const ClickSource::Click &click = clicks[i - 1];
		if (click.packetTime >= program.start() && click.time < replaced) {
			const std::optional<Nanoseconds> played = program.played(click.value);
			CAPTURE(i - 1);
			REQUIRE(played);
			const Nanoseconds error = click.time - *played;
			CHECK(error >= allowed.least - kRounding);
			CHECK(error <= allowed.most + kSample + kRounding);
			++checked;
		}
		replaced = std::min(replaced, click.packetTime);
	}
	return checked;
}

} // namespace

TEST_CASE_METHOD(ProgramFixture, "the clock times captured audio where the program plays it", "[obs][audio][program]")
{
	struct Case {
		const char *name;
		// Of the first packet: from the OBS clock, or as it is.
		uint64_t ahead;
		uint64_t stamp;
		Nanoseconds offset;
		Nanoseconds offsetAfter;
		// Of the first half, that the second takes the place of.
		int replaced;
	};
	const Case tested = GENERATE(Case{"on the OBS clock", 0, 0, 0ms, 0ms, 0},
				     Case{"an hour ahead of it", kHour, 0, 0ms, 0ms, 0},
				     Case{"from the start of its own", 0, 10'000'000, 0ms, 0ms, 0},
				     Case{"with less offset later", 0, 0, 200ms, -100ms, 30},
				     Case{"with more offset later", 0, 0, -100ms, 200ms, 0},
				     Case{"with less offset later, an hour ahead", kHour, 0, 200ms, -100ms, 30},
				     // libobs goes on without the first offset a running source gets.
				     Case{"with an offset it had not", 0, 0, 0ms, 150ms, 0});
	CAPTURE(tested.name);
	constexpr int kPackets = 60;
	const Program program;
	ClickSource source("Mic", 0);
	Pace pace;
	source.setStamp(tested.stamp != 0 ? tested.stamp : pace.start() + tested.ahead);
	source.capture();
	for (const Nanoseconds offset : {tested.offset, tested.offsetAfter}) {
		obs_source_set_sync_offset(source.source(), offset.count());
		for (int i = 0; i < kPackets; ++i) {
			source.push();
			pace.wait();
		}
	}
	source.pushSilence(pace);
	REQUIRE(source.clicks().size() == 2 * kPackets);
	REQUIRE(program.waitFor(source.clicks().back().value));

	// The first packets can be from before the program.
	const int first = check(program, source.clicks(), 0, kPackets);
	CHECK(first > 0);
	CHECK(first <= kPackets - tested.replaced);
	CHECK(check(program, source.clicks(), kPackets, 2 * kPackets) == kPackets);
}

TEST_CASE_METHOD(ProgramFixture, "the clock times muted audio as if it were heard", "[obs][audio][program]")
{
	constexpr int kPackets = 60;
	const Program program;
	ClickSource heard("Heard", 0);
	ClickSource muted("Muted", 1, true);
	heard.capture();
	muted.capture();
	obs_source_set_muted(muted.source(), true);

	Pace pace;
	const auto run = [&](uint64_t stamp) {
		heard.setStamp(stamp);
		muted.setStamp(stamp);
		for (int i = 0; i < kPackets; ++i) {
			heard.push();
			muted.push();
			pace.wait();
		}
	};
	run(pace.start());
	obs_source_set_muted(muted.source(), false);
	// Far enough from where the last packet ended to be placed by its own time, and all of it
	// after the unmuting.
	uint64_t later = heard.stamp() + 100'000'000;
	while (later < os_gettime_ns()) {
		later += static_cast<uint64_t>(kPacket.count());
	}
	run(later);
	pace.wait(10);
	heard.pushSilence(pace);
	muted.pushSilence(pace);

	REQUIRE(heard.clicks().size() == 2 * kPackets);
	REQUIRE(muted.clicks().size() == 2 * kPackets);
	REQUIRE(program.waitFor(heard.clicks().back().value));
	CHECK(check(program, heard.clicks(), 0, kPackets) > 0);
	CHECK(check(program, heard.clicks(), kPackets, 2 * kPackets) == kPackets);
	CHECK(check(program, muted.clicks(), kPackets, 2 * kPackets) == kPackets);
	for (size_t i = 0; i < 2 * kPackets; ++i) {
		CAPTURE(i);
		CHECK(muted.clicks()[i].packetTime == heard.clicks()[i].packetTime);
		CHECK(program.played(muted.clicks()[i].value).has_value() == (i >= kPackets));
	}
}

TEST_CASE_METHOD(ProgramFixture, "the clock times a source it meets while it runs", "[obs][audio][program]")
{
	const bool obsClock = GENERATE(true, false);
	CAPTURE(obsClock);
	constexpr int kPackets = 60;
	const Program program;
	ClickSource source("Mic", 0);
	Pace pace;
	source.setStamp(pace.start() + (obsClock ? 0 : kHour));
	const ClickSource::Lateness first = source.push();
	for (int i = 1; i < kPackets; ++i) {
		pace.wait();
		source.push();
	}
	pace.wait();
	source.capture();
	const ClickSource::Lateness met = source.push();
	for (int i = 1; i < kPackets; ++i) {
		pace.wait();
		source.push();
	}
	pace.wait();
	source.pushSilence(pace);
	REQUIRE(source.clicks().size() == kPackets);
	REQUIRE(program.waitFor(source.clicks().back().value));

	// libobs took what sets the source's clock apart from its own from the first packet, and
	// the clock can only take it from the first it gets, which was later or earlier than
	// that one by its own.
	const Error allowed = obsClock ? Error{} : Error{met.least - first.most, met.most - first.least};
	CHECK(check(program, source.clicks(), 0, kPackets, allowed) == kPackets);
}

TEST_CASE_METHOD(ProgramFixture, "the clock finds a source again after a while of monitoring only",
		 "[obs][audio][program]")
{
	// A short while leaves audio in the source's buffer, a long one empties it.
	const bool emptied = GENERATE(false, true);
	CAPTURE(emptied);
	constexpr int kPackets = 40;
	const Program program;
	ClickSource source("Mic", 0);
	source.capture();
	Pace pace;
	source.setStamp(pace.start());
	const auto run = [&](int packets) {
		for (int i = 0; i < packets; ++i) {
			source.push();
			pace.wait();
		}
	};
	run(kPackets);
	source.pushSilence(pace);

	obs_source_set_monitoring_type(source.source(), OBS_MONITORING_TYPE_MONITOR_ONLY);
	run(kPackets);
	if (emptied) {
		const uint64_t giveUp = os_gettime_ns() + 60'000'000'000;
		while (obs_source_get_audio_timestamp(source.source()) != 0) {
			REQUIRE(os_gettime_ns() < giveUp);
			run(1);
		}
	}
	const size_t back = source.clicks().size();
	obs_source_set_monitoring_type(source.source(), OBS_MONITORING_TYPE_NONE);
	run(kPackets);
	// libobs places audio by its own time again after a pause this long.
	source.setStamp(source.stamp() + 100'000'000);
	pace.wait(10);
	run(kPackets);
	source.pushSilence(pace);
	REQUIRE(source.clicks().size() == back + 2 * kPackets);
	REQUIRE(program.waitFor(source.clicks().back().value));

	CHECK(check(program, source.clicks(), 0, kPackets) > 0);
	for (size_t i = kPackets; i < back; ++i) {
		CAPTURE(i);
		CHECK_FALSE(program.played(source.clicks()[i].value));
	}
	// libobs appends to what is left in the buffer, without a trace of what it left out. The
	// clock has the audio later by as much.
	const Nanoseconds leftOut = emptied ? 0ms : kPackets * kPacket;
	CHECK(check(program, source.clicks(), back, back + kPackets, {leftOut, leftOut}) == kPackets);
	CHECK(check(program, source.clicks(), back + kPackets, back + 2 * kPackets) == kPackets);
}

TEST_CASE_METHOD(ProgramFixture, "audio after the buffers start is timed with all that came before it",
		 "[obs][audio][program]")
{
	// What 50 parts per million add up to in little more than an hour.
	constexpr Nanoseconds kDrift = 200ms;
	constexpr int kPackets = 5;
	const bool again = GENERATE(false, true);
	CAPTURE(again);
	const Program program;
	ClickSource source("Mic", 0);
	IdleHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.load(collectionWithAudio(obs_source_get_uuid(source.source()), "Mic"));

	// On a clock of its own, which runs fast.
	source.setStamp(os_gettime_ns() + kHour);
	while (source.stamp() < os_gettime_ns() + kHour + static_cast<uint64_t>(kDrift.count())) {
		source.push();
		os_sleep_ms(5);
	}
	REQUIRE(manager.manualStart());
	if (again) {
		REQUIRE(manager.manualStop());
		REQUIRE(manager.manualStart());
	}
	const std::vector<ClickSource::Click> clicks = sendTimed(manager, source, kPackets).clicks;
	Pace pace;
	source.pushSilence(pace);
	REQUIRE(program.waitFor(clicks.back().value));
	CHECK(check(program, clicks, 0, kPackets) == kPackets);
}

TEST_CASE_METHOD(ProgramFixture, "audio is timed right only from the first packet of a source that begins late",
		 "[obs][audio][program]")
{
	constexpr int kPackets = 5;
	const bool fromCreation = GENERATE(true, false);
	CAPTURE(fromCreation);
	LateAudio::registerSource();
	const Program program;
	IdleHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	OBSDataAutoRelease collection = collectionWithAudio("4f8beeda-0000-4000-8000-000000000001", "Mic");
	if (fromCreation) {
		manager.preload(collection);
	}
	ClickSource source("Mic", 0, false, LateAudio::kId);
	takeOver(source);

	manager.load(collection);
	REQUIRE(manager.manualStart());
	const Timed timed = sendTimed(manager, source, kPackets);
	Pace pace;
	source.pushSilence(pace);
	REQUIRE(program.waitFor(timed.clicks.back().value));

	// From the load the clock takes what sets the source's clock apart from a packet that was
	// on time, and libobs took it from one that was not.
	const ClickSource::Lateness first = LateAudio::of(source.source()).first();
	const Error allowed = fromCreation ? Error{}
					   : Error{timed.before.least - first.most, timed.before.most - first.least};
	CHECK(check(program, timed.clicks, 0, kPackets, allowed) == kPackets);
}

TEST_CASE_METHOD(ProgramFixture, "audio is timed right from a source that begins late after the load",
		 "[obs][audio][program]")
{
	constexpr int kPackets = 5;
	const bool running = GENERATE(true, false);
	CAPTURE(running);
	LateAudio::registerSource();
	const Program program;
	IdleHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.load(collectionWithAudio("4f8beeda-0000-4000-8000-000000000001", "Mic"));
	if (running) {
		REQUIRE(manager.manualStart());
	}
	ClickSource source("Mic", 0, false, LateAudio::kId);
	takeOver(source);
	manager.poll();
	if (!running) {
		REQUIRE(manager.manualStart());
	}
	const std::vector<ClickSource::Click> clicks = sendTimed(manager, source, kPackets).clicks;
	Pace pace;
	source.pushSilence(pace);
	REQUIRE(program.waitFor(clicks.back().value));
	CHECK(check(program, clicks, 0, kPackets) == kPackets);
}
