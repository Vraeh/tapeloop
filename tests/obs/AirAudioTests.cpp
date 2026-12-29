// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/HeldFiles.hpp"
#include "AacAudio.hpp"
#include "FakeClipAudio.hpp"
#include "FakeDecoder.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#include "ProgramScenes.hpp"
#include "StoredReplays.hpp"
#include "TempDirectory.hpp"
#include "TestPattern.hpp"
#include "UiTasks.hpp"
#include "ViewComputer.hpp"

#include "core/AudioRing.hpp"
#include "core/BufferSettings.hpp"
#include "core/CapturedAudio.hpp"
#include "core/FileIo.hpp"
#include "core/GopSource.hpp"
#include "core/ReplayExport.hpp"
#include "core/ReplayLibrary.hpp"
#include "core/ReplayPlayerState.hpp"
#include "core/ReplayStore.hpp"
#include "core/ReplayWriter.hpp"
#include "core/SourceBuffer.hpp"
#include "decode/AacDecoder.hpp"
#include "decode/FFmpegDecoder.hpp"
#include "obs/AirAudio.hpp"
#include "obs/AirComposition.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/ProgramMuter.hpp"
#include "obs/ReplayPlayer.hpp"
#include "obs/ReplaySource.hpp"
#include "obs/SequencePlayer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <obs.hpp>
#include <util/platform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AirAudioMode;
using tapeloop::AirMedia;
using tapeloop::AirMediaKind;
using tapeloop::AirPhase;
using tapeloop::AirSettings;
using tapeloop::AirSilence;
using tapeloop::AudioBlock;
using tapeloop::AudioFormat;
using tapeloop::AudioRead;
using tapeloop::BufferSettings;
using tapeloop::CaptureSource;
using tapeloop::Clip;
using tapeloop::ClipGops;
using tapeloop::DecodedFrame;
using tapeloop::DecodeStatus;
using tapeloop::File;
using tapeloop::framesToTime;
using tapeloop::GopRead;
using tapeloop::GopSource;
using tapeloop::kMinReplayVolumeDb;
using tapeloop::Nanoseconds;
using tapeloop::ReplayExporter;
using tapeloop::ReplayLibrary;
using tapeloop::ReplayStore;
using tapeloop::SourceBuffer;
using tapeloop::VideoCodec;
using tapeloop::decode::AacDecoder;
using tapeloop::decode::FFmpegDecoder;
using tapeloop::decode::Picture;
using tapeloop::obs::AirAudio;
using tapeloop::obs::CaptureManager;
using tapeloop::obs::createReplaySource;
using tapeloop::obs::kAirChannel;
using tapeloop::obs::kMissingAudioTime;
using tapeloop::obs::makeGpuPictures;
using tapeloop::obs::PlayerState;
using tapeloop::obs::ProgramMuter;
using tapeloop::obs::putOnAirWithAudio;
using tapeloop::obs::registerReplaySource;
using tapeloop::obs::ReplayPlayer;
using tapeloop::obs::replayPlayer;
using tapeloop::obs::SequencePlayer;
using tapeloop::obs::toggleAirAudio;
using tapeloop::obs::ViewConditions;
using tapeloop::test::captureOf;
using tapeloop::test::FakeAudioDecoder;
using tapeloop::test::FakeClipAudio;
using tapeloop::test::Gops;
using tapeloop::test::HeldWrites;
using tapeloop::test::IdleHost;
using tapeloop::test::kSilenceId;
using tapeloop::test::kToneId;
using tapeloop::test::LogCounter;
using tapeloop::test::makeAacEncoder;
using tapeloop::test::makeGops;
using tapeloop::test::ObsFixture;
using tapeloop::test::OnChannel;
using tapeloop::test::quadTime;
using tapeloop::test::registerFade;
using tapeloop::test::Sound;
using tapeloop::test::sourceOf;
using tapeloop::test::TempDirectory;
using tapeloop::test::UiTasks;
using tapeloop::test::waitFor;

namespace {

// Two channels, as the program: the gain of a frame, and its number.
constexpr AudioFormat kStereo{48'000, 2, 2};
constexpr int64_t kSecond = 48'000;
constexpr size_t kGopsPerSecond = 60 / static_cast<size_t>(tapeloop::test::kGopLength);
// How far apart the numbers of the frames of two sources are, which tells whose sound is heard.
// OBS limits its mix to full scale, which leaves room for some 170 seconds at the tests' gain.
constexpr int64_t kSourceFrames = 20 * kSecond;

// The gain the tests play with, and what a sound is below only in a fade.
constexpr float kGain = 0.5f;
constexpr float kLoud = 0.4f;
// A fade of 10 ms changes less than this from one sample to the next, and a cut far more.
constexpr float kStep = 0.02f;

// How far a sample may be from the place of the playhead: libobs starts a source at a whole
// sample, the player corrects nothing below a tenth of a millisecond, and the numbers of the
// frames lose some precision in libobs' resampler.
constexpr Nanoseconds kApart = 250us;

// The pictures do not matter, only that there are some.
class StillPictures final : public tapeloop::decode::PictureDecoder {
public:
	DecodeStatus open(VideoCodec codec, std::span<const uint8_t> config) noexcept override
	{
		return decoder_.open(codec, config);
	}
	DecodeStatus send(std::span<const uint8_t> data, int64_t pts, int64_t dts) noexcept override
	{
		return decoder_.send(data, pts, dts);
	}
	DecodeStatus receive(DecodedFrame &frame) noexcept override { return decoder_.receive(frame); }
	DecodeStatus flush() noexcept override { return decoder_.flush(); }
	void reset() noexcept override { decoder_.reset(); }
	void release(const DecodedFrame &frame) noexcept override { decoder_.release(frame); }
	void close() noexcept override { decoder_.close(); }

	std::optional<Picture> picture(const DecodedFrame &) const noexcept override
	{
		Picture picture{.width = 16, .height = 16};
		picture.planes = {bytes_.data(), bytes_.data(), bytes_.data()};
		picture.strides = {16, 8, 8};
		return picture;
	}

private:
	std::array<uint8_t, 256> bytes_{};
	tapeloop::test::FakeDecoder decoder_{[](int64_t pts) { return pts % tapeloop::test::kGopLength == 0; }, 0};
};

void registerWithAudio()
{
	registerReplaySource([](bool) { return std::make_unique<StillPictures>(); }, std::nullopt, makeGpuPictures,
			     [] { return std::make_unique<FakeAudioDecoder>(); });
}

// As the plugin does it.
void registerWithFFmpeg()
{
	registerReplaySource([](bool) { return std::make_unique<FFmpegDecoder>(); }, std::nullopt, makeGpuPictures,
			     [] { return std::make_unique<AacDecoder>(); });
}

// The pictures and the audio of a clip that starts at zero.
class SoundClip final : public GopSource {
public:
	explicit SoundClip(int64_t seconds) : pictures_(clipOf(seconds))
	{
		audio_.addRun(0, seconds * kSecond, kStereo);
	}

	size_t gopCount() const noexcept override { return pictures_.gopCount(); }
	size_t packetCount(size_t gop) const noexcept override { return pictures_.packetCount(gop); }
	tapeloop::FrameLocation locate(Nanoseconds t) const noexcept override { return pictures_.locate(t); }
	std::vector<Nanoseconds> frameTimes() const override { return pictures_.frameTimes(); }
	GopRead read(size_t gop) noexcept override { return pictures_.read(gop); }
	AudioRead readAudio(Nanoseconds from, Nanoseconds to) noexcept override { return audio_.readAudio(from, to); }

private:
	static Clip clipOf(int64_t seconds)
	{
		const auto gops = makeGops(static_cast<size_t>(seconds) * kGopsPerSecond);
		return Clip(gops, gops.front()->startTime(), gops.back()->lastTime());
	}

	ClipGops pictures_;
	FakeClipAudio audio_{0ns};
};

// Where a player's playhead was at each frame of OBS's.
class Playhead {
public:
	struct Tick {
		Nanoseconds video{0};
		PlayerState state;
	};

	explicit Playhead(const ReplayPlayer &player) : player_(player)
	{
		obs_add_main_render_callback(onRender, this);
	}
	~Playhead() { obs_remove_main_render_callback(onRender, this); }
	Playhead(const Playhead &) = delete;
	Playhead &operator=(const Playhead &) = delete;

	std::vector<Tick> ticks() const
	{
		const std::lock_guard lock(mutex_);
		return ticks_;
	}
	// The time of the last frame, once there have been some more.
	Nanoseconds pass(size_t frames) const
	{
		const size_t before = ticks().size();
		REQUIRE(waitFor([&] { return ticks().size() >= before + frames; }, 30s));
		return ticks().back().video;
	}
	Nanoseconds passTime(Nanoseconds time) const
	{
		return pass(static_cast<size_t>(time.count() / static_cast<int64_t>(obs_get_frame_interval_ns())));
	}

private:
	static void onRender(void *param, uint32_t, uint32_t)
	{
		auto *playhead = static_cast<Playhead *>(param);
		const Nanoseconds video(static_cast<int64_t>(obs_get_video_frame_time()));
		const PlayerState state = playhead->player_.state();
		const std::lock_guard lock(playhead->mutex_);
		playhead->ticks_.push_back({video, state});
	}

	const ReplayPlayer &player_;
	mutable std::mutex mutex_;
	std::vector<Tick> ticks_;
};

// What a track of the program plays, sample by sample.
class Program {
public:
	struct Sample {
		Nanoseconds time{0};
		Sound sound;
	};

	explicit Program(size_t track = 0) : track_(track)
	{
		obs_audio_info audio = {};
		REQUIRE(obs_get_audio_info(&audio));
		rate_ = audio.samples_per_sec;
		obs_add_raw_audio_callback(track_, nullptr, onAudio, this);
	}
	~Program() { obs_remove_raw_audio_callback(track_, onAudio, this); }
	Program(const Program &) = delete;
	Program &operator=(const Program &) = delete;

	// Every sample until a time, once it has played.
	std::vector<Sample> until(Nanoseconds time) const
	{
		REQUIRE(waitFor([&] { return end() >= time; }, 30s));
		std::vector<Sample> samples = copy();
		std::erase_if(samples, [time](const Sample &sample) { return sample.time >= time; });
		return samples;
	}
	// The first loud sample from a time on.
	Nanoseconds waitForSound(Nanoseconds from) const
	{
		std::optional<Nanoseconds> first;
		REQUIRE(waitFor(
			[&] {
				const std::lock_guard lock(mutex_);
				const auto found = std::ranges::find_if(samples_, [from](const Sample &sample) {
					return sample.time >= from && sample.sound.gain > kLoud;
				});
				first = found == samples_.end() ? std::nullopt : std::optional(found->time);
				return first.has_value();
			},
			30s));
		return *first;
	}
	// The gain of the loudest sample of [from, to).
	float loudest(Nanoseconds from, Nanoseconds to) const
	{
		float gain = 0.0f;
		for (const Sample &sample : until(to)) {
			gain = sample.time >= from ? std::max(gain, sample.sound.gain) : gain;
		}
		return gain;
	}
	// The longest stretch of [from, to) without a sound.
	Nanoseconds longestSilence(Nanoseconds from, Nanoseconds to) const
	{
		Nanoseconds longest{0};
		Nanoseconds last = from;
		for (const Sample &sample : until(to)) {
			if (sample.time >= from && sample.sound.gain > 0.0f) {
				longest = std::max(longest, sample.time - last);
				last = sample.time;
			}
		}
		return std::max(longest, to - last);
	}

private:
	static void onAudio(void *param, size_t, audio_data *audio)
	{
		auto *program = static_cast<Program *>(param);
		const Nanoseconds time(static_cast<int64_t>(audio->timestamp));
		const auto *gains = reinterpret_cast<const float *>(audio->data[0]);
		const auto *frames = reinterpret_cast<const float *>(audio->data[1]);
		const std::lock_guard lock(program->mutex_);
		for (uint32_t i = 0; i < audio->frames; ++i) {
			program->samples_.push_back(
				{time + framesToTime(i, program->rate_), Sound::of(gains[i], frames[i], 0.0f)});
		}
	}

	Nanoseconds end() const
	{
		const std::lock_guard lock(mutex_);
		return samples_.empty() ? 0ns : samples_.back().time;
	}
	std::vector<Sample> copy() const
	{
		const std::lock_guard lock(mutex_);
		return samples_;
	}

	const size_t track_;
	mutable std::mutex mutex_;
	std::vector<Sample> samples_;
	uint32_t rate_ = 0;
};

// What the program plays on OBS's six tracks.
class Tracks {
public:
	const Program &operator[](size_t track) const { return tracks_[track]; }

	// Every sample from a time on until another, as the loudest of some tracks has it.
	std::vector<Program::Sample> loudest(uint32_t tracks, Nanoseconds from, Nanoseconds to) const
	{
		std::vector<Program::Sample> merged;
		for (size_t track = 0; track < tracks_.size(); ++track) {
			if ((tracks >> track & 1U) == 0) {
				continue;
			}
			std::vector<Program::Sample> samples = tracks_[track].until(to);
			std::erase_if(samples, [from](const auto &sample) { return sample.time < from; });
			if (merged.empty()) {
				merged = std::move(samples);
				continue;
			}
			REQUIRE(samples.size() == merged.size());
			for (size_t i = 0; i < samples.size(); ++i) {
				REQUIRE(samples[i].time == merged[i].time);
				if (samples[i].sound.gain > merged[i].sound.gain) {
					merged[i] = samples[i];
				}
			}
		}
		return merged;
	}

private:
	std::array<Program, MAX_AUDIO_MIXES> tracks_{Program(0), Program(1), Program(2),
						     Program(3), Program(4), Program(5)};
};

// What the program played against the playhead. OBS leaves out frames when the machine is
// busy, and the audio pushed for one frame runs out before the third after it: what was
// missing around such a hole is told apart from what is wrong.
class Judged {
public:
	Judged(std::vector<Program::Sample> samples, std::vector<Playhead::Tick> ticks)
		: samples_(std::move(samples)),
		  ticks_(std::move(ticks)),
		  interval_(static_cast<int64_t>(obs_get_frame_interval_ns()))
	{
	}

	// The loud samples that no tick had the playhead on. The audio of a tick is pushed two
	// frames ahead, so one that the playhead has just left may still play.
	int64_t misplaced() const
	{
		int64_t count = 0;
		for (const Program::Sample &sample : samples_) {
			if (sample.sound.gain < kLoud) {
				continue;
			}
			bool placed = false;
			for (size_t tick = tickAt(sample.time); !placed; --tick) {
				const Playhead::Tick &at = ticks_[tick];
				if (sample.time - at.video > ahead()) {
					break;
				}
				if (at.state.playing && !at.state.ended) {
					const Nanoseconds place =
						at.state.position + (sample.time - at.video) * at.state.rate / 1000;
					const Nanoseconds heard = quadTime(sample.sound.frame % kSourceFrames);
					placed = std::chrono::abs(heard - place) <= kApart;
				}
				if (tick == 0) {
					break;
				}
			}
			count += placed ? 0 : 1;
		}
		return count;
	}

	// The samples of [from, to) that are not loud.
	int64_t missing(Nanoseconds from, Nanoseconds to) const
	{
		return std::ranges::count_if(samples_, [&](const Program::Sample &sample) {
			return sample.time >= from && sample.time < to && sample.sound.gain < kLoud &&
			       !inHole(sample.time);
		});
	}
	// How often the sound came or went without a fade.
	int64_t cuts() const
	{
		int64_t count = 0;
		for (size_t i = 1; i < samples_.size(); ++i) {
			const float step = samples_[i].sound.gain - samples_[i - 1].sound.gain;
			count += std::abs(step) > kStep && !inHole(samples_[i].time) ? 1 : 0;
		}
		return count;
	}
	int64_t heard(Nanoseconds from, Nanoseconds to) const
	{
		return std::ranges::count_if(samples_, [&](const Program::Sample &sample) {
			return sample.time >= from && sample.time < to && sample.sound.gain > 1e-4f;
		});
	}
	// The sources that are heard, as SoundReplay numbers them.
	std::set<int64_t> sources() const
	{
		std::set<int64_t> heard;
		for (const Program::Sample &sample : samples_) {
			if (sample.sound.gain > kLoud) {
				heard.insert(sample.sound.frame / kSourceFrames);
			}
		}
		return heard;
	}

private:
	// How long after a tick its audio may still play, with its fade.
	Nanoseconds ahead() const { return 2 * interval_ + 12ms; }
	size_t tickAt(Nanoseconds time) const
	{
		const auto after = std::ranges::upper_bound(ticks_, time, {}, &Playhead::Tick::video);
		return after == ticks_.begin() ? 0 : static_cast<size_t>(after - ticks_.begin()) - 1;
	}
	bool inHole(Nanoseconds time) const
	{
		for (size_t tick = 1; tick < ticks_.size(); ++tick) {
			const Nanoseconds last = ticks_[tick - 1].video;
			const Nanoseconds next = ticks_[tick].video;
			if (next - last > interval_ * 3 / 2 && time >= last + 2 * interval_ && time <= next + ahead()) {
				return true;
			}
		}
		return false;
	}

	std::vector<Program::Sample> samples_;
	std::vector<Playhead::Tick> ticks_;
	Nanoseconds interval_;
};

// OBS with its fixed audio buffering: what a busy machine pushes late, by up to this, still
// plays at its time.
constexpr uint32_t kBufferingMs = 2000;

struct HeldBack : ObsFixture {
	explicit HeldBack(void (*registerSource)() = registerWithAudio)
	{
		const obs_audio_info2 audio = {kStereo.sampleRate, SPEAKERS_STEREO, kBufferingMs, true};
		REQUIRE(obs_reset_audio2(&audio));
		registerSource();
	}
};

// Runs once on OBS's graphics thread, at the start of a frame.
void onNextTick(const std::function<void()> &run)
{
	struct Once {
		const std::function<void()> &run;
		std::atomic<bool> done{false};
	} once{run};
	const auto tick = [](void *param, float) {
		auto *next = static_cast<Once *>(param);
		if (!next->done) {
			next->run();
			next->done = true;
		}
	};
	obs_add_tick_callback(tick, &once);
	const bool done = waitFor([&] { return once.done.load(); }, 30s);
	obs_remove_tick_callback(tick, &once);
	REQUIRE(done);
}

// The replay's source in the first channel, from its construction.
class OnAir {
public:
	explicit OnAir(int64_t seconds)
	{
		REQUIRE(source);
		REQUIRE(player);
		REQUIRE(player->load(std::make_unique<SoundClip>(seconds)) != 0);
		obs_set_output_source(0, source);
	}
	~OnAir() { obs_set_output_source(0, nullptr); }
	OnAir(const OnAir &) = delete;
	OnAir &operator=(const OnAir &) = delete;

	const OBSSourceAutoRelease source{createReplaySource("replay")};
	ReplayPlayer *const player = replayPlayer(source);
};

// The audio of a source with this number, which starts with its pictures, at zero.
std::vector<std::shared_ptr<const AudioBlock>> soundOf(int64_t number, int64_t seconds)
{
	const int64_t first = number * kSourceFrames;
	FakeClipAudio audio(-quadTime(first));
	audio.addRun(first, first + seconds * kSecond, kStereo);
	return audio.blocks();
}

// A replay just captured, each of its sources with audio, all of it still in the buffers. Its
// first source has the number given, and those after it the next ones.
class SoundReplay {
public:
	SoundReplay(ReplayLibrary &library, const std::vector<std::string> &keys, int64_t seconds, int64_t number = 0)
	{
		std::vector<CaptureSource> sources;
		for (const std::string &key : keys) {
			gops_.push_back(makeGops(static_cast<size_t>(seconds) * kGopsPerSecond));
			audio_.push_back(soundOf(number++, seconds));
			sources.push_back(sourceOf(key, gops_.back()));
			sources.back().clip.setAudio(audio_.back());
		}
		id_ = library.addCaptured(captureOf("unused", std::move(sources)), "Broadcast");
		REQUIRE(id_ != 0);
	}

	uint64_t id() const noexcept { return id_; }

private:
	std::vector<Gops> gops_;
	std::vector<std::vector<std::shared_ptr<const AudioBlock>>> audio_;
	uint64_t id_ = 0;
};

struct AirSound : HeldBack {
	AirSound() = default;
	~AirSound()
	{
		sequence.reset();
		obs_wait_for_destroy_queue();
	}
	AirSound(const AirSound &) = delete;
	AirSound &operator=(const AirSound &) = delete;

	bool waitForPhase(AirPhase phase) const
	{
		return waitFor(
			[&] {
				UiTasks::run();
				return sequence->state().phase() == phase;
			},
			30s);
	}

	bool waitForShown(AirPhase phase) const
	{
		return waitFor(
			[&] {
				UiTasks::run();
				return sequence->air().shown() == phase;
			},
			30s);
	}
	// An image, which the stand-in of OBS's source for them never reads.
	AirMedia image(std::chrono::milliseconds time) const
	{
		const std::filesystem::path path = folder.path() / "image.png";
		std::ofstream(path) << "unread";
		return {AirMediaKind::Image, path.string(), time};
	}
	void setAir(const AirMedia &intro, const AirMedia &outro)
	{
		AirSettings settings;
		settings.intro = intro;
		settings.outro = outro;
		sequence->setAir(settings);
		REQUIRE(waitFor(
			[&] {
				UiTasks::run();
				return sequence->air().hasIntro() == intro.present() &&
				       sequence->air().hasOutro() == outro.present();
			},
			30s));
	}

	const TempDirectory folder;
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence{std::in_place, library, store};
};

// Plays nothing, and notes whether the replay was said to have audio.
class AskedAudio final : public AirAudio {
public:
	AirSilence missing(bool inReplay) const noexcept override
	{
		told = inReplay;
		return AirSilence::NotInReplay;
	}
	void play() noexcept override {}

	mutable std::optional<bool> told;
};

// A busy machine leaves pauses in the tone of the stand-ins, and none as long as this.
constexpr Nanoseconds kPause = 250ms;
constexpr float kIntroLevel = 0.25f;
constexpr float kOutroLevel = 0.125f;

// Replays put on air as the dock does it, over a program with a sound of its own. The program,
// the intro and the outro each have a track, and the replays the first one, so that they can
// be told apart.
struct WholeAiring : AirSound {
	static constexpr size_t kProgramTrack = 1;
	static constexpr size_t kIntroTrack = 2;
	static constexpr size_t kOutroTrack = 3;
	// What OBS mixes of an intro or an outro ends this long before it leaves the air, since it
	// buffers all that and then only plays what is still on the channel.
	static constexpr Nanoseconds kLost = std::chrono::milliseconds(kBufferingMs) + 100ms;

	WholeAiring()
	{
		REQUIRE(desktop);
		obs_source_set_audio_mixers(desktop, 1U << kProgramTrack);
		obs_source_set_volume(mic, kGain);
		settings.replayAudio.uuid = obs_source_get_uuid(mic);
		manager.setSettings(settings);
	}
	~WholeAiring()
	{
		sequence.reset();
		obs_wait_for_destroy_queue();
	}
	WholeAiring(const WholeAiring &) = delete;
	WholeAiring &operator=(const WholeAiring &) = delete;

	// Finds these replays on disk, the first one the oldest, with audio or without, which the
	// silent source never has.
	void load(const std::vector<bool> &withAudio, int64_t seconds = 10,
		  const std::vector<std::string> &keys = {"a"}, const std::string &silent = {})
	{
		const std::filesystem::path broadcast =
			tapeloop::pathFromUtf8(host.recordingFolder()) / "Tapeloop" / "views 2026-10-09 21-00";
		int64_t number = 0;
		for (const bool sounds : withAudio) {
			// One writer would store the pictures they share once, with the audio of the first.
			tapeloop::ReplayWriter writer;
			const Gops gops = makeGops(static_cast<size_t>(seconds) * kGopsPerSecond);
			const auto audio = soundOf(number, sounds ? seconds : 0);
			std::vector<CaptureSource> sources;
			for (const std::string &key : keys) {
				sources.push_back(sourceOf(key, gops));
				if (key != silent) {
					sources.back().clip.setAudio(audio);
				}
			}
			tapeloop::ReplayCapture capture =
				captureOf(broadcast, std::move(sources), std::to_string(number));
			capture.capturedAtUtc += number * 1'000'000'000;
			written.push_back(writer.write(capture));
			++number;
		}
		manager.loadLibrary();
		manager.finishWrites();
		REQUIRE(manager.library().list().size() == withAudio.size());
		sequence.emplace(manager.library(), manager.store());
		sequence->setMuter(&muter);
		obs_source_set_audio_mixers(sequence->source(), 1);
	}
	// The file that has one GOP of the first replay.
	std::filesystem::path segmentOf(size_t source, size_t gop) const
	{
		const tapeloop::StoredSource &stored = written.front().index.sources.at(source);
		return tapeloop::segmentPath(written.front().manifest, stored, stored.gops.at(gop).segment);
	}
	// Breaks the audio stored with one GOP of the first replay.
	void damageAudio(size_t source, size_t gop) const
	{
		const tapeloop::StoredGop &chunk = written.front().index.sources.at(source).gops.at(gop);
		REQUIRE(chunk.audioSize > 0);
		File(segmentOf(source, gop), File::Mode::ReadWrite)
			.writeAt(tapeloop::audioOffsetOf(chunk) + chunk.audioSize - 1, std::vector<uint8_t>{0x5A});
	}
	// Reads one of them, as picking it in the dock does.
	void pick(size_t number)
	{
		const std::vector<uint64_t> ids = manager.library().list();
		REQUIRE(manager.pickReplay(ids[ids.size() - 1 - number]));
		REQUIRE(waitFor(
			[&] {
				UiTasks::run();
				sequence->cueCurrent();
				return sequence->cuedReplay() == manager.library().current();
			},
			30s));
	}
	// The same while another one is on air, which only has it read.
	void readAhead(size_t number)
	{
		const std::vector<uint64_t> ids = manager.library().list();
		REQUIRE(manager.pickReplay(ids[ids.size() - 1 - number]));
		sequence->cueCurrent();
		pass(500ms);
	}
	// Has the first replay end, its sound still to be mixed, once it played for a while.
	void endWithSound(const Program &replay)
	{
		replay.waitForSound(0ns);
		readAhead(1);
		sequence->takeOffAir();
		REQUIRE(sequence->state().phase() == AirPhase::Live);
		REQUIRE(sequence->air().shown() == AirPhase::Source);
	}
	bool waitForSilence(AirSilence silence) const
	{
		return waitFor(
			[&] {
				UiTasks::run();
				return sequence->airSilence() == silence;
			},
			30s);
	}
	void setMode(AirAudioMode mode)
	{
		settings.airAudioMode = mode;
		manager.setSettings(settings);
	}

	AirMedia video(const char *name) const
	{
		const std::filesystem::path path = folder.path() / name;
		std::ofstream(path) << "unread";
		return {AirMediaKind::Video, path.string(), 20000ms};
	}
	// An intro that never says it started, as one whose disk hangs.
	void setStuckIntro()
	{
		setAir(video("intro"), {});
		obs_source_t *intro = sequence->air().partSource(AirPhase::Intro);
		const OBSDataAutoRelease stuck = obs_data_create();
		obs_data_set_bool(stuck, "restart_on_activate", false);
		obs_data_set_int(stuck, "duration_ms", 60000);
		obs_source_update(intro, stuck);
		// The update waits for a tick, and until then the video would say it started.
		REQUIRE(waitFor([&] { return obs_source_media_get_duration(intro) == 60000; }, 30s));
	}
	void setVideos()
	{
		setAir(video("intro"), video("outro"));
		giveSound(AirPhase::Intro, kIntroTrack, kIntroLevel);
		giveSound(AirPhase::Outro, kOutroTrack, kOutroLevel);
	}

	static Nanoseconds now() { return Nanoseconds(static_cast<int64_t>(os_gettime_ns())); }
	// Lets the program go on for a while, and says when that ended.
	static Nanoseconds pass(Nanoseconds time)
	{
		const Nanoseconds end = now() + time;
		REQUIRE(waitFor(
			[end] {
				UiTasks::run();
				return now() >= end;
			},
			30s));
		return now();
	}
	Nanoseconds waitForOffAir() const
	{
		REQUIRE(waitFor(
			[&] {
				UiTasks::run();
				return !sequence->air().onAir();
			},
			30s));
		return now();
	}

	IdleHost host;
	const OBSSourceAutoRelease mic = obs_source_create(kSilenceId, "Mic", nullptr, nullptr);
	const OBSSourceAutoRelease desktop = obs_source_create(kToneId, "Desktop", nullptr, nullptr);
	const OnChannel desktopChannel{3, desktop};
	ProgramMuter muter{kAirChannel, [] {
			   }};
	BufferSettings settings;
	CaptureManager manager{host};
	std::vector<tapeloop::WrittenReplay> written;

private:
	void giveSound(AirPhase part, size_t track, float level) const
	{
		obs_source_t *media = sequence->air().partSource(part);
		REQUIRE(media);
		obs_source_set_audio_mixers(media, 1U << track);
		const OBSDataAutoRelease tone = obs_data_create();
		obs_data_set_double(tone, "tone_level", level);
		obs_source_update(media, tone);
	}
};

// A source of the program, captured with its sound by the plugin's own encoder and put on air
// through its own decoders.
struct CapturedAiring : HeldBack {
	static constexpr size_t kProgramTrack = WholeAiring::kProgramTrack;

	CapturedAiring() : HeldBack(registerWithFFmpeg)
	{
		REQUIRE(camera);
		obs_source_set_audio_mixers(camera, 1U << kProgramTrack);
		open();
	}
	~CapturedAiring()
	{
		sequence.reset();
		obs_wait_for_destroy_queue();
	}
	CapturedAiring(const CapturedAiring &) = delete;
	CapturedAiring &operator=(const CapturedAiring &) = delete;

	void open()
	{
		const std::string uuid = obs_source_get_uuid(camera);
		BufferSettings settings;
		settings.startWithOutputs = false;
		settings.sources[uuid].selected = true;
		settings.replayAudio = {uuid, "Camera"};
		manager.emplace(host, ReplayExporter::WriterFactory{}, ViewConditions{}, makeAacEncoder);
		manager->setSettings(settings);
	}
	// Has the buffers hold this much video, and the audio of all of it.
	void fill(Nanoseconds length)
	{
		REQUIRE(manager->manualStart());
		Nanoseconds until{0};
		REQUIRE(waitFor(
			[&] {
				const SourceBuffer *buffer = manager->buffer(obs_source_get_uuid(camera));
				if (!buffer || buffer->stats().newestTime - buffer->stats().oldestTime < length) {
					return false;
				}
				until = buffer->stats().newestTime;
				return true;
			},
			60s));
		REQUIRE(waitFor([&] { return manager->replayAudio().stats().newestTime > until; }, 60s));
	}
	void cue()
	{
		sequence.emplace(manager->library(), manager->store());
		sequence->setMuter(&muter);
		sequence->setAudioTracks(1);
		const uint64_t replay = manager->library().current();
		REQUIRE(replay != 0);
		REQUIRE(waitFor(
			[&] {
				UiTasks::run();
				sequence->cueCurrent();
				return sequence->cuedReplay() == replay;
			},
			30s));
	}

	const UiTasks ui;
	IdleHost host;
	const OBSSourceAutoRelease camera = obs_source_create(kToneId, "Camera", nullptr, nullptr);
	const OnChannel channel{3, camera};
	ProgramMuter muter{kAirChannel, [] {
			   }};
	std::optional<CaptureManager> manager;
	std::optional<SequencePlayer> sequence;
};

// How many samples of two tracks sound at once.
int64_t together(const std::vector<Program::Sample> &one, const std::vector<Program::Sample> &other)
{
	int64_t count = 0;
	auto at = other.begin();
	for (const Program::Sample &sample : one) {
		at = std::find_if(at, other.end(),
				  [&](const Program::Sample &next) { return next.time >= sample.time; });
		if (at == other.end()) {
			break;
		}
		count += at->time == sample.time && sample.sound.gain > 0.0f && at->sound.gain > 0.0f ? 1 : 0;
	}
	return count;
}

} // namespace

TEST_CASE_METHOD(HeldBack, "the program plays the audio of a replay at the playhead", "[obs][replay][audio]")
{
	const OnAir air(20);
	const Program program;
	const Playhead playhead(*air.player);
	ReplayPlayer &player = *air.player;

	player.startAudio(kGain, true);
	player.play();
	const Nanoseconds first = program.waitForSound(0ns);
	const Nanoseconds paused = playhead.passTime(500ms);
	player.pause();
	// Long enough for libobs to take what follows for a jump of the source's clock.
	const Nanoseconds still = playhead.passTime(2500ms);

	player.play();
	const Nanoseconds again = program.waitForSound(still);
	const Nanoseconds blink = playhead.passTime(300ms);
	// Too short for the audio to stop.
	player.pause();
	playhead.pass(1);
	player.play();
	const Nanoseconds afterBlink = program.waitForSound(playhead.pass(4));
	const Nanoseconds slowed = playhead.passTime(500ms);
	player.setRate(500);
	const Nanoseconds slow = program.waitForSound(playhead.pass(5));
	const Nanoseconds seeking = playhead.passTime(500ms);
	player.seek(player.state().end - 700ms);
	player.setRate(1000);
	REQUIRE(waitFor([&] { return player.state().ended; }, 30s));
	const Nanoseconds ended = playhead.pass(4);
	const Nanoseconds last = playhead.passTime(300ms);

	const Judged played(program.until(last), playhead.ticks());
	CHECK(played.misplaced() == 0);
	CHECK(played.cuts() == 0);
	CHECK(played.missing(first, paused) == 0);
	CHECK(played.heard(paused + 150ms, still) == 0);
	CHECK(played.missing(again, blink) == 0);
	CHECK(played.missing(afterBlink, slowed) == 0);
	CHECK(played.missing(slow, seeking) == 0);
	CHECK(played.heard(ended, last) == 0);
}

TEST_CASE_METHOD(ObsFixture, "a replay's audio never delays the program", "[obs][replay][audio]")
{
	// The audio is pushed a frame before it is due, less what libobs mixes at once. The first
	// audio later than that has libobs hold the whole program back until it is restarted. A
	// frame this long lets a busy machine be late by almost a quarter of a second.
	REQUIRE(resetCanvas({640, 360, 4}) == OBS_VIDEO_SUCCESS);
	registerWithAudio();
	const LogCounter delays("of audio buffering, total audio buffering is now");
	const OnAir air(20);
	const Program program;
	const Playhead playhead(*air.player);
	ReplayPlayer &player = *air.player;

	player.startAudio(kGain, true);
	player.play();
	program.waitForSound(0ns);
	player.pause();
	// As long as libobs takes to forget where the audio was.
	const Nanoseconds still = playhead.passTime(2500ms);
	player.setRate(500);
	player.play();
	program.waitForSound(still);
	player.seek(player.state().end - 400ms);
	player.setRate(1000);
	REQUIRE(waitFor([&] { return player.state().ended; }, 30s));

	const Judged played(program.until(playhead.pass(3)), playhead.ticks());
	CHECK(played.misplaced() == 0);
	CHECK(played.cuts() == 0);
	CHECK(delays.lines == 0);
}

TEST_CASE_METHOD(ObsFixture, "a replay that sounds again in a late frame plays at the playhead", "[obs][replay][audio]")
{
	// As above, frames so long that only this test makes one late.
	REQUIRE(resetCanvas({640, 360, 4}) == OBS_VIDEO_SUCCESS);
	registerWithAudio();
	const LogCounter delays("of audio buffering, total audio buffering is now");
	const OnAir air(20);
	const Program program;
	const Playhead playhead(*air.player);
	ReplayPlayer &player = *air.player;

	player.startAudio(kGain);
	player.play();
	program.waitForSound(0ns);
	// The audio of a tick starts a frame after it. Less than 70 ms later than that, libobs does not
	// look at the time of what follows. The others leave out more audio together than a sound that
	// starts late may.
	for (const Nanoseconds late : {40ms, 150ms, 150ms}) {
		player.pause();
		const Nanoseconds still = playhead.passTime(2500ms);
		const Nanoseconds held = Nanoseconds(static_cast<int64_t>(obs_get_frame_interval_ns())) + late;
		onNextTick([&] {
			player.play();
			std::this_thread::sleep_for(held);
		});
		const Nanoseconds again = program.waitForSound(still);
		const Nanoseconds last = playhead.passTime(1s);

		const Judged played(program.until(last), playhead.ticks());
		CHECK(played.misplaced() == 0);
		CHECK(played.missing(again, last) == 0);
		CHECK(delays.lines == 0);
	}
}

TEST_CASE_METHOD(HeldBack, "a replay sounds where every frame comes late", "[obs][replay][audio]")
{
	// So fast that the audio of a frame is a single chunk: none of it is in time.
	REQUIRE(resetCanvas({640, 360, 60}) == OBS_VIDEO_SUCCESS);
	const OnAir air(20);
	const Program program;
	const Playhead playhead(*air.player);
	ReplayPlayer &player = *air.player;
	// Before the replay's own tick, so that its audio is never pushed before it is due.
	const auto holdUp = [](void *, float) {
		std::this_thread::sleep_for(Nanoseconds(static_cast<int64_t>(obs_get_frame_interval_ns())) * 3 / 2);
	};
	obs_add_tick_callback(holdUp, nullptr);

	player.startAudio(kGain);
	player.play();
	program.waitForSound(0ns);
	player.pause();
	const Nanoseconds still = program.until(playhead.pass(4) + 2500ms).back().time;
	player.play();
	const Nanoseconds again = program.waitForSound(still);
	const std::vector<Program::Sample> samples = program.until(again + 1s);
	obs_remove_tick_callback(holdUp, nullptr);

	CHECK(Judged(samples, playhead.ticks()).misplaced() == 0);
}

TEST_CASE_METHOD(HeldBack, "OBS keeps a replay's source to the plugin", "[obs][replay][audio]")
{
	// What the frontend's mixer listens to for the sources it lists.
	int listed = 0;
	const auto list = [](void *param, calldata_t *) {
		++*static_cast<int *>(param);
	};
	signal_handler_t *signals = obs_get_signal_handler();
	for (const char *signal : {"source_create", "source_activate", "source_audio_activate"}) {
		signal_handler_connect(signals, signal, list, &listed);
	}
	{
		const OnAir air(10);
		REQUIRE(waitFor([&] { return obs_source_active(air.source); }, 30s));
		obs_source_t *source = air.source;
		CHECK((obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO) != 0);
		CHECK(obs_source_audio_active(source));
		CHECK(obs_source_get_volume(source) == 1.0f);
		CHECK_FALSE(obs_source_muted(source));
		CHECK(obs_source_get_audio_mixers(source) == 0xff);
		CHECK(obs_source_get_monitoring_type(source) == OBS_MONITORING_TYPE_NONE);

		int hotkeys = 0;
		obs_enum_hotkeys(
			[](void *param, obs_hotkey_id, obs_hotkey_t *hotkey) {
				*static_cast<int *>(param) += obs_hotkey_get_registerer_type(hotkey) ==
							      OBS_HOTKEY_REGISTERER_SOURCE;
				return true;
			},
			&hotkeys);
		CHECK(hotkeys == 0);
	}
	for (const char *signal : {"source_create", "source_activate", "source_audio_activate"}) {
		signal_handler_disconnect(signals, signal, list, &listed);
	}
	CHECK(listed == 0);
}

TEST_CASE_METHOD(HeldBack, "a replay plays on when the rate of OBS's audio changes", "[obs][replay][audio]")
{
	constexpr uint32_t kSlowRate = 8000;
	const OnAir air(20);
	const Playhead playhead(*air.player);
	ReplayPlayer &player = *air.player;
	player.startAudio(kGain);
	player.play();
	{
		const Program program;
		program.waitForSound(0ns);
		player.stopAudio();
		REQUIRE(waitFor([&] { return player.audioEnd().has_value(); }, 30s));
		// What a source holds when OBS's audio is reset plays at the new rate.
		program.until(*player.audioEnd() + 100ms);
	}

	onNextTick([] {
		const obs_audio_info2 audio = {kSlowRate, SPEAKERS_STEREO, kBufferingMs, true};
		CHECK(obs_reset_audio2(&audio));
	});
	const Program program;
	const Nanoseconds reset = playhead.pass(1);
	// libobs goes on converting what a source declares as before to the rate OBS had, so the
	// next audio has to come at another one.
	player.setRate(500);
	player.startAudio(kGain, true);
	program.waitForSound(reset);
	player.stopAudio();
	REQUIRE(waitFor([&] { return player.audioEnd().has_value(); }, 30s));
	const Nanoseconds end = *player.audioEnd();
	std::vector<Program::Sample> samples = program.until(end);
	std::erase_if(samples, [reset](const Program::Sample &sample) { return sample.time < reset; });
	// libobs mixes this many at once and drops the last of a source that do not fill them, so
	// that much silence follows the fade, at the rate of OBS's audio.
	const auto last = std::ranges::find_if(samples.rbegin(), samples.rend(),
					       [](const Program::Sample &sample) { return sample.sound.gain > 1e-3f; });
	REQUIRE(last != samples.rend());
	CHECK(end - last->time >= framesToTime(AUDIO_OUTPUT_FRAMES, kSlowRate));
	CHECK(Judged(std::move(samples), playhead.ticks()).cuts() == 0);
}

TEST_CASE_METHOD(ObsFixture, "a replay plays its pictures while OBS has no audio", "[obs][replay][audio]")
{
	REQUIRE(removeAudio());
	registerWithAudio();
	const OnAir air(10);
	const Playhead playhead(*air.player);
	air.player->startAudio(kGain);
	air.player->play();
	playhead.passTime(500ms);
	CHECK(air.player->state().drawn);
	air.player->stopAudio();
	REQUIRE(waitFor([&] { return air.player->audioEnd().has_value(); }, 30s));
	CHECK(*air.player->audioEnd() == Nanoseconds::min());
}

TEST_CASE_METHOD(AirSound, "a replay just marked plays the audio of each source", "[obs][replay][audio][air]")
{
	const SoundReplay older(library, {"a", "b"}, 4);
	const SoundReplay current(library, {"a", "b"}, 4, 2);
	const bool cued = GENERATE(false, true);
	CAPTURE(cued);
	if (cued) {
		sequence->cueCurrent();
		REQUIRE(waitFor([&] { return sequence->player()->state().loaded; }, 30s));
	}
	const Program program;
	const Playhead playhead(*sequence->player());

	REQUIRE(sequence->putOnAir(cued ? current.id() : older.id()));
	sequence->player()->startAudio(kGain);
	REQUIRE(waitForPhase(AirPhase::Live));

	const Judged played(program.until(playhead.pass(3)), playhead.ticks());
	CHECK(played.sources() == (cued ? std::set<int64_t>{2, 3} : std::set<int64_t>{0, 1}));
	CHECK(played.misplaced() == 0);
}

TEST_CASE_METHOD(AirSound, "the audio of a replay counts as memory to play it", "[obs][replay][audio][air]")
{
	const SoundReplay replay(library, {"a"}, 4);
	sequence->cueCurrent();
	const uint64_t silent = sequence->playbackBytes();
	REQUIRE(silent > 0);

	ReplayPlayer &player = *sequence->player();
	player.startAudio(kGain);
	REQUIRE(waitFor([&] { return player.audioBytes() > 0; }, 30s));
	CHECK(sequence->playbackBytes() == silent + player.audioBytes());

	player.stopAudio();
	sequence->setEntries({{"a", false}});
	REQUIRE(waitFor([&] { return player.audioBytes() == 0; }, 30s));
	CHECK(sequence->playbackBytes() == 0);
}

TEST_CASE_METHOD(AirSound, "a replay on air plays its audio through its sources and speeds",
		 "[obs][replay][audio][air]")
{
	const SoundReplay replay(library, {"a", "b"}, 4);
	const Program program;
	ReplayPlayer &player = *sequence->player();
	const Playhead playhead(player);

	REQUIRE(sequence->putOnAir(replay.id()));
	sequence->startAudio(kGain, true);
	program.waitForSound(0ns);
	player.setRate(500);
	const Nanoseconds second = [&] {
		REQUIRE(waitFor(
			[&] {
				UiTasks::run();
				return sequence->state().source() == "b";
			},
			30s));
		return playhead.pass(2);
	}();
	const Nanoseconds slow = program.waitForSound(second);
	const Nanoseconds off = playhead.passTime(500ms);
	sequence->stopAudio();
	const Nanoseconds still = playhead.passTime(500ms);
	sequence->startAudio(kGain, true);
	const Nanoseconds again = program.waitForSound(still);
	const Nanoseconds last = playhead.passTime(500ms);

	const Judged played(program.until(last), playhead.ticks());
	CHECK(played.sources() == std::set<int64_t>{0, 1});
	CHECK(played.misplaced() == 0);
	CHECK(played.cuts() == 0);
	CHECK(played.missing(slow, off) == 0);
	CHECK(played.heard(off + 150ms, still) == 0);
	CHECK(played.missing(again, last) == 0);
}

TEST_CASE_METHOD(AirSound, "a replay is silent until its audio is asked for", "[obs][replay][audio][air]")
{
	const SoundReplay replay(library, {"a"}, 4);
	const SoundReplay next(library, {"a"}, 10, 1);
	const Program program;
	ReplayPlayer &player = *sequence->player();
	const Playhead playhead(player);
	sequence->cueCurrent();
	REQUIRE(waitFor([&] { return player.state().loaded; }, 30s));

	// A cue can play, off air.
	sequence->startAudio(kGain);
	player.play();
	const Nanoseconds cued = playhead.passTime(500ms);
	CHECK(player.audioBytes() == 0);

	REQUIRE(sequence->putOnAir(replay.id()));
	sequence->startAudio(kGain);
	const Nanoseconds first = program.waitForSound(cued);
	sequence->takeOffAir();
	REQUIRE(waitForShown(AirPhase::Live));
	sequence->startAudio(kGain);
	const Nanoseconds off = playhead.passTime(500ms);
	REQUIRE(sequence->putOnAir(next.id()));
	const Nanoseconds last = playhead.passTime(1s);
	// OBS drops what it has not mixed when a replay leaves the program.
	const Judged played(program.until(last), playhead.ticks());
	REQUIRE(sequence->state().phase() == AirPhase::Source);
	sequence->takeOffAir();
	CHECK(sequence->air().shown() == AirPhase::Live);

	CHECK(played.sources() == std::set<int64_t>{0});
	CHECK(played.heard(0ns, cued) == 0);
	CHECK(played.heard(first, off) > 0);
	CHECK(played.heard(off, last) == 0);
}

TEST_CASE_METHOD(AirSound, "a replay is heard from its start after an intro", "[obs][replay][audio][air]")
{
	setAir(image(60000ms), {});
	const SoundReplay replay(library, {"a"}, 4);
	const Program program;
	const Playhead playhead(*sequence->player());

	REQUIRE(sequence->putOnAir(replay.id()));
	sequence->startAudio(kGain);
	const Nanoseconds intro = playhead.passTime(1s);
	REQUIRE(sequence->air().shown() == AirPhase::Intro);
	sequence->skip();
	const Nanoseconds first = program.waitForSound(0ns);
	const Nanoseconds last = playhead.passTime(500ms);

	const std::vector<Program::Sample> samples = program.until(last);
	const auto start = std::ranges::find(samples, first, &Program::Sample::time);
	REQUIRE(start != samples.end());
	CHECK(start->sound.frame < framesToTime(1, 4) / framesToTime(1, kStereo.sampleRate));
	const Judged played(samples, playhead.ticks());
	CHECK(played.heard(0ns, intro) == 0);
	CHECK(played.missing(first, last) == 0);
	CHECK(played.cuts() == 0);
}

TEST_CASE_METHOD(AirSound, "the audio of a replay ends before it leaves the air", "[obs][replay][audio][air]")
{
	enum class End { TakenOff, Skipped, SkippedTwice, PlayedOut, Hidden };
	const End end = GENERATE(End::TakenOff, End::Skipped, End::SkippedTwice, End::PlayedOut, End::Hidden);
	const bool outro = GENERATE(false, true);
	CAPTURE(static_cast<int>(end), outro);
	setAir({}, outro ? image(60000ms) : AirMedia());
	const SoundReplay replay(library, {"a"}, 4);
	const SoundReplay current(library, {"a", "b"}, 1);
	const Program program;
	const Playhead playhead(*sequence->player());

	REQUIRE(sequence->putOnAir(replay.id()));
	sequence->startAudio(kGain);
	const Nanoseconds first = program.waitForSound(0ns);
	switch (end) {
	case End::TakenOff:
		sequence->takeOffAir();
		break;
	case End::Skipped:
		sequence->skip();
		break;
	case End::SkippedTwice:
		sequence->skip();
		sequence->skip();
		break;
	case End::PlayedOut:
		break;
	case End::Hidden:
		sequence->setEntries({{"a", false}});
		break;
	}
	const AirPhase next = outro && end != End::SkippedTwice ? AirPhase::Outro : AirPhase::Live;
	REQUIRE(waitForPhase(next));
	CHECK(sequence->air().shown() == AirPhase::Source);
	sequence->cueCurrent();
	CHECK(sequence->cuedReplay() == 0);
	CHECK(sequence->replaySources().size() == 1);
	const Nanoseconds ended = playhead.pass(1);
	REQUIRE(waitForShown(next));
	const Nanoseconds left = playhead.pass(1);
	// Once its audio is mixed, and not for having waited long enough.
	CHECK(left - ended < std::chrono::milliseconds(kBufferingMs) + 1500ms);

	const Judged played(program.until(left), playhead.ticks());
	CHECK(played.heard(first, left) > 0);
	CHECK(played.misplaced() == 0);
	CHECK(played.cuts() == 0);
	if (next == AirPhase::Live && end != End::Hidden) {
		CHECK(sequence->cuedReplay() == current.id());
	}
}

TEST_CASE_METHOD(AirSound, "a replay that loses the air does not wait for its audio", "[obs][replay][audio][air]")
{
	enum class Loss { Black, Closed, Channel };
	const Loss loss = GENERATE(Loss::Black, Loss::Closed, Loss::Channel);
	const bool waiting = GENERATE(false, true);
	CAPTURE(static_cast<int>(loss), waiting);
	const SoundReplay replay(library, {"a"}, 10);
	const Playhead playhead(*sequence->player());
	{
		const Program program;
		REQUIRE(sequence->putOnAir(replay.id()));
		sequence->startAudio(kGain);
		program.waitForSound(0ns);
	}
	if (waiting) {
		sequence->takeOffAir();
		REQUIRE(sequence->air().shown() == AirPhase::Source);
	}

	const Nanoseconds before = playhead.pass(1);
	const OBSSourceAutoRelease other = obs_source_create_private("color_source", "other", nullptr);
	switch (loss) {
	case Loss::Black:
		sequence->programWentBlack();
		CHECK(sequence->air().shown() == AirPhase::Live);
		break;
	case Loss::Closed:
		sequence->close();
		CHECK(sequence->air().shown() == AirPhase::Live);
		break;
	case Loss::Channel:
		obs_set_output_source(kAirChannel, other);
		break;
	}
	REQUIRE(waitForShown(AirPhase::Live));
	CHECK(playhead.pass(1) - before < 1s);
	CHECK(sequence->state().phase() == AirPhase::Live);
	obs_set_output_source(kAirChannel, nullptr);
	if (loss == Loss::Closed) {
		return;
	}
	CHECK(sequence->cuedReplay() == replay.id());

	REQUIRE(sequence->putOnAir(replay.id()));
	const Program program;
	// Past the fade of what played until the loss.
	const Nanoseconds again = playhead.passTime(200ms);
	const Nanoseconds last = playhead.passTime(1s);
	CHECK(Judged(program.until(last), playhead.ticks()).heard(again, last) == 0);
}

TEST_CASE_METHOD(AirSound, "a replay put on air follows the audio of the one before", "[obs][replay][audio][air]")
{
	const bool intro = GENERATE(false, true);
	const bool silent = GENERATE(false, true);
	CAPTURE(intro, silent);
	setAir(intro ? image(500ms) : AirMedia(), {});
	const SoundReplay replay(library, {"a"}, 10);
	const SoundReplay next(library, {"a"}, 10, 1);
	const Program program;
	ReplayPlayer &player = *sequence->player();
	const Playhead playhead(player);

	REQUIRE(sequence->putOnAir(replay.id()));
	sequence->startAudio(kGain);
	REQUIRE(waitForShown(AirPhase::Source));
	program.waitForSound(0ns);
	sequence->takeOffAir();
	REQUIRE(sequence->air().shown() == AirPhase::Source);

	REQUIRE(sequence->putOnAir(next.id()));
	sequence->startAudio(kGain, true);
	if (silent) {
		sequence->stopAudio();
	}
	CHECK(sequence->air().shown() == AirPhase::Source);
	CHECK(sequence->state().phase() == (intro ? AirPhase::Intro : AirPhase::Source));
	if (intro) {
		REQUIRE(waitForShown(AirPhase::Intro));
		REQUIRE(waitForShown(AirPhase::Source));
	}
	player.setRate(500);
	const Nanoseconds last = playhead.passTime(1500ms);
	REQUIRE(sequence->state().phase() == AirPhase::Source);

	const Judged played(program.until(last), playhead.ticks());
	CHECK(played.sources() == (silent ? std::set<int64_t>{0} : std::set<int64_t>{0, 1}));
	CHECK(played.misplaced() == 0);
	CHECK(played.cuts() == 0);
	CHECK((played.heard(last - 500ms, last) > 0) == !silent);
}

TEST_CASE_METHOD(AirSound, "audio asked for while another replay ends is for one airing", "[obs][replay][audio][air]")
{
	enum class Then { Shown, Skipped, TakenOff };
	const Then then = GENERATE(Then::Shown, Then::Skipped, Then::TakenOff);
	CAPTURE(static_cast<int>(then));
	setAir(image(60000ms), {});
	const SoundReplay replay(library, {"a"}, 10);
	const SoundReplay next(library, {"a"}, 10, 1);
	const Program program;
	const Playhead playhead(*sequence->player());

	REQUIRE(sequence->putOnAir(replay.id()));
	sequence->skip();
	sequence->startAudio(kGain);
	program.waitForSound(0ns);
	sequence->takeOffAir();
	REQUIRE(sequence->putOnAir(next.id()));
	sequence->startAudio(then == Then::Shown ? kGain / 2 : kGain);
	REQUIRE(sequence->air().shown() == AirPhase::Source);
	switch (then) {
	case Then::Shown:
		REQUIRE(waitForShown(AirPhase::Intro));
		sequence->startAudio(kGain);
		sequence->skip();
		break;
	case Then::Skipped:
		sequence->skip();
		break;
	case Then::TakenOff:
		sequence->takeOffAir();
		REQUIRE(waitForShown(AirPhase::Live));
		REQUIRE(sequence->putOnAir(next.id()));
		sequence->skip();
		break;
	}
	const Nanoseconds last = playhead.passTime(1500ms);
	REQUIRE(sequence->state().phase() == AirPhase::Source);

	const Judged played(program.until(last), playhead.ticks());
	CHECK(played.misplaced() == 0);
	CHECK(played.cuts() == 0);
	if (then == Then::TakenOff) {
		CHECK(played.sources() == std::set<int64_t>{0});
		CHECK(played.heard(last - 500ms, last) == 0);
	} else {
		CHECK(played.sources() == std::set<int64_t>{0, 1});
		CHECK(played.missing(last - 500ms, last) == 0);
	}
}

TEST_CASE_METHOD(AirSound, "a replay has audio when a source it shows has some", "[obs][replay][audio][air]")
{
	enum class Kind { InTheSecond, InOneNotShown, Dropped };
	const Kind kind = GENERATE(Kind::InTheSecond, Kind::InOneNotShown, Kind::Dropped);
	CAPTURE(static_cast<int>(kind));
	const Gops gops = makeGops(4 * kGopsPerSecond);
	std::vector<std::shared_ptr<const AudioBlock>> sound = soundOf(0, 4);
	const uint64_t replay = [&] {
		CaptureSource sounding = sourceOf("b", gops);
		sounding.clip.setAudio(sound);
		return library.addCaptured(captureOf("unused", {sourceOf("a", gops), std::move(sounding)}),
					   "Broadcast");
	}();
	if (kind == Kind::Dropped) {
		sound.clear();
	}
	sequence->setEntries({{"a", true}, {"b", kind != Kind::InOneNotShown}});

	AskedAudio audio;
	REQUIRE(sequence->putOnAirWithAudio(replay, AirAudioMode::MuteProgram, audio));
	CHECK(audio.told == (kind == Kind::InTheSecond));
}

TEST_CASE_METHOD(WholeAiring, "a replay is heard in place of the program or over it, between its intro and its outro",
		 "[obs][replay][audio][air][mute]")
{
	enum class Kind { MuteAndFade, MuteAndCut, Over };
	const Kind kind = GENERATE(Kind::MuteAndFade, Kind::MuteAndCut, Kind::Over);
	CAPTURE(static_cast<int>(kind));
	if (kind != Kind::MuteAndCut) {
		registerFade();
	}
	setMode(kind == Kind::Over ? AirAudioMode::PlayOver : AirAudioMode::MuteProgram);
	load({true});
	setVideos();
	pick(0);
	const Program program(kProgramTrack);
	const Program intro(kIntroTrack);
	const Program replay;
	const Program outro(kOutroTrack);
	const Playhead playhead(*sequence->player());

	const Nanoseconds live = now();
	const Nanoseconds before = pass(300ms);
	REQUIRE(putOnAirWithAudio(manager, *sequence));
	CHECK(sequence->airSilence() == AirSilence::None);
	const Nanoseconds onAir = now();
	const Nanoseconds introEnd = pass(kLost + 600ms);
	REQUIRE(sequence->air().shown() == AirPhase::Intro);
	sequence->skip();
	const Nanoseconds first = replay.waitForSound(0ns);
	const Nanoseconds replayEnd = pass(500ms);
	sequence->skip();
	REQUIRE(waitForShown(AirPhase::Outro));
	const Nanoseconds outroStart = now();
	const Nanoseconds outroEnd = pass(kLost + 600ms);
	sequence->skip();
	const Nanoseconds off = waitForOffAir();
	const Nanoseconds end = pass(300ms);

	const float own = program.loudest(live, before);
	CHECK(own > kLoud);
	if (kind == Kind::Over) {
		CHECK(program.longestSilence(live, end) < kPause);
	} else {
		CHECK(program.loudest(onAir, outroEnd) == 0.0f);
	}
	CHECK(program.loudest(off, end) == own);

	CHECK(intro.loudest(onAir, introEnd - kLost) == kIntroLevel);
	CHECK(intro.loudest(introEnd, end) == 0.0f);
	CHECK(outro.loudest(live, outroStart) == 0.0f);
	CHECK(outro.loudest(outroStart, outroEnd - kLost) == kOutroLevel);

	const std::vector<Program::Sample> samples = replay.until(end);
	const auto start = std::ranges::find(samples, first, &Program::Sample::time);
	REQUIRE(start != samples.end());
	CHECK(start->sound.frame < kSecond / 4);
	CHECK(std::abs(replay.loudest(live, end) - kGain) < 0.001f);
	const Judged played(samples, playhead.ticks());
	CHECK(played.heard(live, introEnd) == 0);
	CHECK(played.missing(first, replayEnd) == 0);
	CHECK(played.heard(outroStart, end) == 0);
	CHECK(played.misplaced() == 0);
	CHECK(played.cuts() == 0);
}

TEST_CASE_METHOD(WholeAiring, "a replay with nothing to be heard leaves the program as it is",
		 "[obs][replay][audio][air][mute]")
{
	enum class Kind { PutOnAir, NoSource, NoAudio, NoVolume, NoFader, NoTracks };
	const auto [kind, silence] = GENERATE(table<Kind, AirSilence>({
		{Kind::PutOnAir, AirSilence::None},
		{Kind::NoSource, AirSilence::NoAudioSource},
		{Kind::NoAudio, AirSilence::NotInReplay},
		{Kind::NoVolume, AirSilence::TurnedOff},
		{Kind::NoFader, AirSilence::TurnedOff},
		{Kind::NoTracks, AirSilence::TurnedOff},
	}));
	CAPTURE(static_cast<int>(kind));
	if (kind == Kind::NoSource) {
		settings.replayAudio = {};
	} else if (kind == Kind::NoVolume) {
		settings.replayVolumeDb = kMinReplayVolumeDb;
	} else if (kind == Kind::NoFader) {
		obs_source_set_volume(mic, 0.0f);
	} else if (kind == Kind::NoTracks) {
		settings.replayTracks = 0;
	}
	setMode(AirAudioMode::MuteProgram);
	load({kind != Kind::NoSource && kind != Kind::NoAudio});
	pick(0);
	sequence->chooseAirAudio(AirAudioMode::MuteProgram);
	const Program program(kProgramTrack);
	const Program replay;

	const Nanoseconds live = now();
	pass(300ms);
	if (kind == Kind::PutOnAir) {
		REQUIRE(sequence->putOnAir(manager.library().current()));
	} else {
		REQUIRE(putOnAirWithAudio(manager, *sequence));
	}
	CHECK(sequence->airSilence() == silence);
	CHECK(sequence->airAudio(AirAudioMode::PlayOver) == AirAudioMode::MuteProgram);
	pass(700ms);
	CHECK(sequence->air().shown() == AirPhase::Source);
	sequence->takeOffAir();
	waitForOffAir();
	const Nanoseconds end = pass(300ms);

	CHECK(replay.loudest(live, end) == 0.0f);
	CHECK(program.longestSilence(live, end) < kPause);
}

TEST_CASE_METHOD(WholeAiring, "a replay is heard at the replay volume when OBS has no source for its audio",
		 "[obs][replay][audio][air][mute]")
{
	const auto chosen = GENERATE(as<std::string>{}, "", "gone");
	CAPTURE(chosen);
	settings.replayAudio = {chosen, ""};
	settings.replayVolumeDb = -12.0;
	const float gain = settings.replayLevel(1.0f).gain;
	setMode(AirAudioMode::MuteProgram);
	load({true});
	pick(0);
	const Program program(kProgramTrack);
	const Program replay;

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	CHECK(sequence->airSilence() == AirSilence::None);
	const Nanoseconds onAir = now();
	const Nanoseconds end = pass(700ms);

	CHECK(program.loudest(onAir, end) == 0.0f);
	CHECK(std::abs(replay.loudest(onAir, end) - gain) < gain / 100.0f);
}

TEST_CASE_METHOD(WholeAiring, "a replay at the lowest volume above silence is heard in place of the program",
		 "[obs][replay][audio][air][mute]")
{
	const bool fader = GENERATE(false, true);
	CAPTURE(fader);
	if (fader) {
		obs_source_set_volume(mic, obs_db_to_mul(-95.0f));
	} else {
		settings.replayVolumeDb = kMinReplayVolumeDb + 1.0;
	}
	const float gain = settings.replayLevel(obs_source_get_volume(mic)).gain;
	REQUIRE(gain > 0.0f);
	setMode(AirAudioMode::MuteProgram);
	load({true});
	pick(0);
	const Program program(kProgramTrack);
	const Program replay;

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	CHECK(sequence->airSilence() == AirSilence::None);
	const Nanoseconds onAir = now();
	const Nanoseconds end = pass(700ms);

	CHECK(program.loudest(onAir, end) == 0.0f);
	CHECK(std::abs(replay.loudest(onAir, end) - gain) < gain / 100.0f);
}

TEST_CASE_METHOD(WholeAiring, "a replay is heard at the level its source had before the program was muted",
		 "[obs][replay][audio][air][mute]")
{
	setMode(AirAudioMode::MuteProgram);
	load({true});
	pick(0);
	const float gain = settings.replayLevel(kGain).gain;
	const Program program(kProgramTrack);
	const Program replay;
	const OBSSignal lowered(
		obs_source_get_signal_handler(desktop), "mute",
		[](void *fader, calldata_t *) noexcept {
			obs_source_set_volume(static_cast<obs_source_t *>(fader), 0.0f);
		},
		mic.Get());

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	REQUIRE(obs_source_get_volume(mic) == 0.0f);
	CHECK(sequence->airSilence() == AirSilence::None);
	const Nanoseconds onAir = now();
	const Nanoseconds end = pass(700ms);

	CHECK(program.loudest(onAir, end) == 0.0f);
	CHECK(std::abs(replay.loudest(onAir, end) - gain) < gain / 100.0f);
}

TEST_CASE_METHOD(WholeAiring, "a replay says on air that part of its audio cannot be played",
		 "[obs][replay][audio][air][mute]")
{
	load({true, true});
	damageAudio(0, 3 * kGopsPerSecond);
	pick(0);
	const Program program(kProgramTrack);
	const Program replay;

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	CHECK(sequence->airSilence() == AirSilence::None);
	const Nanoseconds onAir = now();
	REQUIRE(waitForSilence(AirSilence::UnplayablePart));
	// The audio is read a second ahead of the pictures.
	CHECK(sequence->player()->state().frame >= 110);
	endWithSound(replay);
	CHECK(program.loudest(onAir, now()) == 0.0f);

	// The next one is on air while the sound of this one ends.
	CHECK(sequence->airSilence() == AirSilence::None);
	REQUIRE(putOnAirWithAudio(manager, *sequence));
	REQUIRE(sequence->air().shown() == AirPhase::Source);
	CHECK(sequence->airSilence() == AirSilence::None);
	pass(std::chrono::milliseconds(kBufferingMs) + 1s);
	REQUIRE(sequence->state().phase() == AirPhase::Source);
	CHECK(sequence->airSilence() == AirSilence::None);
}

TEST_CASE_METHOD(WholeAiring, "audio that cannot be played is told from its source until the replay leaves the air",
		 "[obs][replay][audio][air]")
{
	const auto damaged = GENERATE(as<size_t>{}, 0, 1);
	CAPTURE(damaged);
	load({true}, 10, {"a", "b"});
	damageAudio(damaged, 0);
	setAir(image(60000ms), image(60000ms));
	pick(0);

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	pass(300ms);
	REQUIRE(sequence->state().phase() == AirPhase::Intro);
	CHECK(sequence->airSilence() == AirSilence::None);
	for (size_t source = 0; source < 2; ++source) {
		sequence->skip();
		REQUIRE(sequence->state().phase() == AirPhase::Source);
		if (source < damaged) {
			pass(500ms);
			CHECK(sequence->airSilence() == AirSilence::None);
		} else {
			CHECK(waitForSilence(AirSilence::UnplayablePart));
		}
	}
	sequence->skip();
	CHECK(sequence->state().phase() == AirPhase::Outro);
	CHECK(sequence->airSilence() == AirSilence::UnplayablePart);
	sequence->takeOffAir();
	CHECK(sequence->airSilence() == AirSilence::None);
}

TEST_CASE_METHOD(WholeAiring, "a replay says on air that its audio is gone until it is read after all",
		 "[obs][replay][audio][air][mute]")
{
	const bool beforePress = GENERATE(true, false);
	CAPTURE(beforePress);
	setMode(AirAudioMode::MuteProgram);
	load({true}, 30);
	pick(0);
	const Program program(kProgramTrack);
	const Program replay;
	const std::filesystem::path segment = segmentOf(0, 0);
	std::filesystem::path away = segment;
	away += ".away";
	REQUIRE(written.front().index.sources.front().gops.back().segment ==
		written.front().index.sources.front().gops.front().segment);

	if (beforePress) {
		std::filesystem::rename(segment, away);
	}
	REQUIRE(putOnAirWithAudio(manager, *sequence));
	CHECK(sequence->airSilence() == AirSilence::None);
	const Nanoseconds onAir = now();
	if (!beforePress) {
		replay.waitForSound(0ns);
		pass(1s);
		std::filesystem::rename(segment, away);
	}
	const Nanoseconds gone = now();
	REQUIRE(waitForSilence(AirSilence::UnplayablePart));
	const Nanoseconds told = now();
	CHECK(told - gone > kMissingAudioTime - 100ms);
	CHECK(replay.loudest(told - 1s, told) == 0.0f);

	std::filesystem::rename(away, segment);
	REQUIRE(waitForSilence(AirSilence::None));
	const Nanoseconds back = now();
	const Nanoseconds end = pass(700ms);
	REQUIRE(sequence->state().phase() == AirPhase::Source);
	CHECK(sequence->airSilence() == AirSilence::None);
	CHECK(replay.loudest(back, end) > kLoud);
	CHECK(program.loudest(onAir, end) == 0.0f);
}

TEST_CASE_METHOD(WholeAiring, "audio that is gone is told until the replay leaves the air", "[obs][replay][audio][air]")
{
	load({true});
	setAir({}, image(60000ms));
	pick(0);
	std::filesystem::remove(segmentOf(0, 0));

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	REQUIRE(waitForSilence(AirSilence::UnplayablePart));
	sequence->skip();
	pass(300ms);
	REQUIRE(sequence->state().phase() == AirPhase::Outro);
	CHECK(sequence->airSilence() == AirSilence::UnplayablePart);
	sequence->takeOffAir();
	CHECK(sequence->airSilence() == AirSilence::None);
}

TEST_CASE_METHOD(WholeAiring, "audio that is gone is no longer told of a source that has none",
		 "[obs][replay][audio][air]")
{
	load({true}, 10, {"a", "b"}, "b");
	pick(0);
	std::filesystem::remove(segmentOf(0, 0));

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	REQUIRE(waitForSilence(AirSilence::UnplayablePart));
	sequence->skip();
	REQUIRE(sequence->state().phase() == AirPhase::Source);
	CHECK(waitForSilence(AirSilence::None));
	pass(tapeloop::obs::kMissingAudioTime + 300ms);
	REQUIRE(sequence->state().phase() == AirPhase::Source);
	CHECK(sequence->airSilence() == AirSilence::None);
}

TEST_CASE_METHOD(WholeAiring, "a replay on air without its audio does not say that it cannot be played",
		 "[obs][replay][audio][air]")
{
	load({true});
	damageAudio(0, 0);
	pick(0);
	REQUIRE(putOnAirWithAudio(manager, *sequence));
	REQUIRE(waitForSilence(AirSilence::UnplayablePart));
	sequence->takeOffAir();
	waitForOffAir();

	pick(0);
	REQUIRE(sequence->putOnAir(manager.library().current()));
	pass(700ms);
	REQUIRE(sequence->air().shown() == AirPhase::Source);
	CHECK(sequence->airSilence() == AirSilence::None);
}

TEST_CASE_METHOD(WholeAiring, "what the dock chooses for the sound of a replay is for that one only",
		 "[obs][replay][audio][air][mute]")
{
	const bool usuallyMutes = GENERATE(true, false);
	CAPTURE(usuallyMutes);
	setMode(usuallyMutes ? AirAudioMode::MuteProgram : AirAudioMode::PlayOver);
	load({true, true});
	const Program program(kProgramTrack);
	const Program replay;
	const Playhead playhead(*sequence->player());

	sequence->chooseAirAudio(usuallyMutes ? AirAudioMode::PlayOver : AirAudioMode::MuteProgram);
	for (const bool mutes : {!usuallyMutes, usuallyMutes}) {
		CAPTURE(mutes);
		pick(mutes == usuallyMutes ? 1 : 0);
		REQUIRE(putOnAirWithAudio(manager, *sequence));
		const Nanoseconds onAir = now();
		replay.waitForSound(onAir);
		const Nanoseconds end = pass(500ms);
		sequence->takeOffAir();
		waitForOffAir();

		if (mutes) {
			CHECK(program.loudest(onAir, end) == 0.0f);
		} else {
			CHECK(program.longestSilence(onAir, end) < kPause);
		}
	}
	// The ticks are read last, so that they have the picture of every sample.
	const std::vector<Program::Sample> samples = replay.until(now());
	const Judged played(samples, playhead.ticks());
	CHECK(played.sources() == std::set<int64_t>{0, 1});
	CHECK(played.misplaced() == 0);
	CHECK(played.cuts() == 0);
}

TEST_CASE_METHOD(WholeAiring, "a replay on air is heard in slow motion only when the settings say so",
		 "[obs][replay][audio][air]")
{
	settings.slowMotionAudio = GENERATE(false, true);
	CAPTURE(settings.slowMotionAudio);
	manager.setSettings(settings);
	load({true});
	pick(0);
	const Program replay;

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	replay.waitForSound(0ns);
	sequence->player()->setRate(500);
	const Nanoseconds slow = pass(300ms);
	const Nanoseconds end = pass(500ms);

	CHECK((replay.loudest(slow, end) > kLoud) == settings.slowMotionAudio);
}

TEST_CASE_METHOD(WholeAiring, "the program comes back once the sound of the replay is over",
		 "[obs][replay][audio][air][mute]")
{
	enum class End { Skipped, TakenOff, PlayedOut, Lost };
	const End end = GENERATE(End::Skipped, End::TakenOff, End::PlayedOut, End::Lost);
	CAPTURE(static_cast<int>(end));
	registerFade();
	load({true}, end == End::PlayedOut ? 2 : 10);
	pick(0);
	const Program program(kProgramTrack);
	const Program replay;
	const OBSSourceAutoRelease other = obs_source_create_private("color_source", "other", nullptr);

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	const Nanoseconds onAir = now();
	replay.waitForSound(0ns);
	switch (end) {
	case End::Skipped:
		sequence->skip();
		break;
	case End::TakenOff:
		sequence->takeOffAir();
		break;
	case End::PlayedOut:
		break;
	case End::Lost:
		obs_set_output_source(kAirChannel, other);
		break;
	}
	const Nanoseconds off = waitForOffAir();
	const Nanoseconds last = pass(500ms);
	obs_set_output_source(kAirChannel, nullptr);

	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK(program.longestSilence(off, last) < kPause);
	CHECK(program.longestSilence(onAir, last) > 500ms);
	CHECK(replay.loudest(off, last) == 0.0f);
	CHECK(together(replay.until(last), program.until(last)) == 0);
}

TEST_CASE_METHOD(WholeAiring, "a source left muted during a replay that is heard stays muted after it",
		 "[obs][replay][audio][air][mute]")
{
	constexpr size_t kGuestTrack = 4;
	load({true});
	pick(0);
	const OBSSourceAutoRelease guest = obs_source_create(kToneId, "Guest", nullptr, nullptr);
	obs_source_set_audio_mixers(guest, 1U << kGuestTrack);
	const OnChannel guestChannel{4, guest};
	const Program program(kProgramTrack);
	const Program marked(kGuestTrack);
	const Program replay;
	marked.waitForSound(0ns);

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	const Nanoseconds onAir = now();
	replay.waitForSound(0ns);
	const Nanoseconds pressed = now();
	muter.leaveMuted(obs_source_get_uuid(guest), true);
	const Nanoseconds end = pass(500ms);
	CHECK(replay.loudest(pressed, end) > kLoud);
	CHECK(program.loudest(onAir, end) == 0.0f);

	sequence->takeOffAir();
	const Nanoseconds off = waitForOffAir();
	const Nanoseconds last = pass(500ms);
	CHECK(program.longestSilence(off, last) < kPause);
	CHECK(marked.loudest(onAir, last) == 0.0f);
	CHECK(obs_source_muted(guest));
	CHECK_FALSE(obs_source_muted(desktop));
}

TEST_CASE_METHOD(WholeAiring, "the audio of a replay on air goes off and on again with a fade",
		 "[obs][replay][audio][air][mute]")
{
	const bool mutes = GENERATE(true, false);
	// libobs places a source anew when it was silent for more than two seconds.
	const Nanoseconds silent = GENERATE(Nanoseconds(500ms), Nanoseconds(2500ms));
	CAPTURE(mutes, silent.count());
	setMode(mutes ? AirAudioMode::MuteProgram : AirAudioMode::PlayOver);
	load({true}, 18);
	pick(0);
	const Program program(kProgramTrack);
	const Program replay;
	const Playhead playhead(*sequence->player());

	struct Heard {
		Nanoseconds on;
		Nanoseconds first;
		Nanoseconds off;
	};
	std::vector<Heard> heard;
	REQUIRE(putOnAirWithAudio(manager, *sequence));
	for (int round = 0; round < 2; ++round) {
		Heard &part = heard.emplace_back();
		part.on = now();
		part.first = replay.waitForSound(part.on);
		part.off = pass(500ms);
		toggleAirAudio(manager, *sequence);
		REQUIRE_FALSE(sequence->airAudioOn());
		if (round == 1) {
			break;
		}
		pass(150ms);
		const std::optional<Nanoseconds> pushed = sequence->player()->audioEnd();
		CHECK(pushed);
		pass(silent - 150ms);
		CHECK(sequence->player()->audioEnd() == pushed);
		toggleAirAudio(manager, *sequence);
		REQUIRE(sequence->airAudioOn());
	}
	const Nanoseconds end = pass(500ms);
	REQUIRE(sequence->state().phase() == AirPhase::Source);

	const std::vector<Program::Sample> samples = replay.until(end);
	const Judged played(samples, playhead.ticks());
	for (size_t i = 0; i < heard.size(); ++i) {
		CAPTURE(i);
		const Nanoseconds next = i + 1 < heard.size() ? heard[i + 1].on : end;
		CHECK(played.missing(heard[i].first, heard[i].off) == 0);
		CHECK(played.heard(heard[i].off + 150ms, next) == 0);
		CHECK(program.longestSilence(heard[i].off, next) < kPause);
		if (mutes) {
			CHECK(program.loudest(heard[i].on, heard[i].off) == 0.0f);
		} else {
			CHECK(program.longestSilence(heard[i].on, heard[i].off) < kPause);
		}
	}
	CHECK(played.misplaced() == 0);
	CHECK(played.cuts() == 0);
}

TEST_CASE_METHOD(WholeAiring, "a replay put on air silent is heard once its audio is turned on",
		 "[obs][replay][audio][air][mute]")
{
	const bool intro = GENERATE(false, true);
	CAPTURE(intro);
	load({true});
	if (intro) {
		setAir(image(60000ms), {});
	}
	pick(0);
	const Program program(kProgramTrack);
	const Program replay;
	const Playhead playhead(*sequence->player());

	const Nanoseconds live = now();
	REQUIRE(sequence->putOnAir(manager.library().current()));
	const Nanoseconds on = pass(700ms);
	toggleAirAudio(manager, *sequence);
	const Nanoseconds muted = now();
	if (intro) {
		pass(500ms);
		REQUIRE(sequence->air().shown() == AirPhase::Intro);
		sequence->skip();
	}
	const Nanoseconds first = replay.waitForSound(0ns);
	const Nanoseconds end = pass(500ms);

	const std::vector<Program::Sample> samples = replay.until(end);
	const auto start = std::ranges::find(samples, first, &Program::Sample::time);
	REQUIRE(start != samples.end());
	CHECK((start->sound.frame < kSecond / 4) == intro);
	const Judged played(samples, playhead.ticks());
	CHECK(played.heard(live, on) == 0);
	CHECK(played.missing(first, end) == 0);
	CHECK(played.misplaced() == 0);
	CHECK(played.cuts() == 0);
	CHECK(program.longestSilence(live, on) < kPause);
	CHECK(program.loudest(muted, end) == 0.0f);
}

TEST_CASE_METHOD(WholeAiring, "a replay says that its audio cannot be played only while that is on",
		 "[obs][replay][audio][air][mute]")
{
	setMode(AirAudioMode::MuteProgram);
	load({true});
	damageAudio(0, 0);
	pick(0);
	const Program program(kProgramTrack);

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	REQUIRE(waitForSilence(AirSilence::UnplayablePart));
	toggleAirAudio(manager, *sequence);
	CHECK(sequence->airSilence() == AirSilence::None);
	const Nanoseconds off = now();
	const Nanoseconds on = pass(500ms);
	CHECK(sequence->airSilence() == AirSilence::None);
	toggleAirAudio(manager, *sequence);
	CHECK(sequence->airSilence() == AirSilence::UnplayablePart);
	const Nanoseconds muted = now();
	const Nanoseconds end = pass(500ms);
	REQUIRE(sequence->state().phase() == AirPhase::Source);

	CHECK(program.longestSilence(off, on) < kPause);
	CHECK(program.loudest(muted, end) == 0.0f);
}

TEST_CASE_METHOD(WholeAiring, "audio that is gone is no longer told once it is back, though it was turned off",
		 "[obs][replay][audio][air]")
{
	const bool backWhileOff = GENERATE(true, false);
	CAPTURE(backWhileOff);
	load({true});
	pick(0);
	const Program replay;
	const std::filesystem::path segment = segmentOf(0, 0);
	std::filesystem::path away = segment;
	away += ".away";
	std::filesystem::rename(segment, away);

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	REQUIRE(waitForSilence(AirSilence::UnplayablePart));
	toggleAirAudio(manager, *sequence);
	CHECK(sequence->airSilence() == AirSilence::None);
	if (backWhileOff) {
		std::filesystem::rename(away, segment);
	}
	pass(300ms);
	CHECK(sequence->airSilence() == AirSilence::None);
	toggleAirAudio(manager, *sequence);
	if (!backWhileOff) {
		pass(300ms);
		CHECK(sequence->airSilence() == AirSilence::UnplayablePart);
		std::filesystem::rename(away, segment);
	}
	REQUIRE(waitForSilence(AirSilence::None));
	const Nanoseconds back = now();
	const Nanoseconds end = pass(700ms);
	REQUIRE(sequence->state().phase() == AirPhase::Source);
	CHECK(sequence->airSilence() == AirSilence::None);
	CHECK(replay.loudest(back, end) > kLoud);
}

TEST_CASE_METHOD(WholeAiring, "the time that audio is missing starts anew when it is turned on again",
		 "[obs][replay][audio][air]")
{
	load({true});
	pick(0);
	std::filesystem::remove(segmentOf(0, 0));

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	pass(kMissingAudioTime - 500ms);
	REQUIRE(sequence->airSilence() == AirSilence::None);
	toggleAirAudio(manager, *sequence);
	const Nanoseconds on = pass(300ms);
	toggleAirAudio(manager, *sequence);
	REQUIRE(sequence->airAudioOn());
	REQUIRE(waitForSilence(AirSilence::UnplayablePart));
	CHECK(now() - on > kMissingAudioTime - 100ms);
}

TEST_CASE_METHOD(WholeAiring, "the audio of a replay is not turned on while the fader of its source is at silence",
		 "[obs][replay][audio][air][mute]")
{
	setMode(AirAudioMode::MuteProgram);
	load({true});
	pick(0);
	const Program program(kProgramTrack);
	const Program replay;

	REQUIRE(sequence->putOnAir(manager.library().current()));
	const Nanoseconds live = now();
	obs_source_set_volume(mic, 0.0f);
	toggleAirAudio(manager, *sequence);
	CHECK(sequence->airSilence() == AirSilence::TurnedOff);
	CHECK_FALSE(sequence->airAudioOn());
	const Nanoseconds up = pass(500ms);
	obs_source_set_volume(mic, kGain);
	toggleAirAudio(manager, *sequence);
	CHECK(sequence->airSilence() == AirSilence::None);
	CHECK(sequence->airAudioOn());
	const Nanoseconds muted = now();
	const Nanoseconds end = pass(700ms);

	CHECK(program.longestSilence(live, up) < kPause);
	CHECK(replay.loudest(live, up) == 0.0f);
	CHECK(program.loudest(muted, end) == 0.0f);
	CHECK(replay.loudest(muted, end) > kLoud);
}

TEST_CASE_METHOD(WholeAiring, "a replay sounds from its first picture after an intro that never starts",
		 "[obs][replay][audio][air][mute]")
{
	load({true});
	setStuckIntro();
	pick(0);
	const Program program(kProgramTrack);
	const Program replay;
	const Playhead playhead(*sequence->player());

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	const Nanoseconds onAir = now();
	REQUIRE(waitForShown(AirPhase::Source));
	const Nanoseconds waited = now() - onAir;
	CHECK(waited > 1900ms);
	CHECK(waited < 4500ms);
	const Nanoseconds first = replay.waitForSound(0ns);
	const Nanoseconds end = pass(1s);

	const std::vector<Program::Sample> samples = replay.until(end);
	const auto start = std::ranges::find(samples, first, &Program::Sample::time);
	REQUIRE(start != samples.end());
	CHECK(start->sound.frame < kSecond / 4);
	const Judged played(samples, playhead.ticks());
	CHECK(played.heard(onAir, onAir + 1900ms) == 0);
	CHECK(played.misplaced() == 0);
	CHECK(played.cuts() == 0);
	CHECK(program.loudest(onAir, end) == 0.0f);
}

TEST_CASE_METHOD(WholeAiring, "a replay put on air as another ends mutes the program or gives it back",
		 "[obs][replay][audio][air][mute]")
{
	enum class Next { Silent, NoAudio, Over, Mutes };
	const Next next = GENERATE(Next::Silent, Next::NoAudio, Next::Over, Next::Mutes);
	CAPTURE(static_cast<int>(next));
	load({true, next != Next::NoAudio});
	pick(0);
	const Program program(kProgramTrack);
	const Program replay;

	REQUIRE(putOnAirWithAudio(manager, *sequence));
	const Nanoseconds onAir = now();
	endWithSound(replay);
	if (next == Next::Silent) {
		REQUIRE(sequence->putOnAir(manager.library().current()));
	} else {
		setMode(next == Next::Over ? AirAudioMode::PlayOver : AirAudioMode::MuteProgram);
		REQUIRE(putOnAirWithAudio(manager, *sequence));
	}
	const Nanoseconds taken = now();
	REQUIRE(sequence->air().shown() == AirPhase::Source);
	const Nanoseconds end = pass(std::chrono::milliseconds(kBufferingMs) + 1s);
	REQUIRE(sequence->state().phase() == AirPhase::Source);

	if (next == Next::Mutes) {
		CHECK(program.loudest(onAir, end) == 0.0f);
	} else {
		CHECK(program.longestSilence(taken, end) < kPause);
	}
	CHECK((replay.loudest(end - 500ms, end) > kLoud) == (next == Next::Over || next == Next::Mutes));
}

TEST_CASE_METHOD(WholeAiring, "a silent replay gives its intro all its time to start after one with sound",
		 "[obs][replay][audio][air]")
{
	load({true, true});
	setStuckIntro();
	pick(0);
	const Program replay;
	REQUIRE(putOnAirWithAudio(manager, *sequence));
	sequence->skip();
	endWithSound(replay);
	REQUIRE(sequence->putOnAir(manager.library().current()));
	REQUIRE(sequence->air().shown() == AirPhase::Source);

	REQUIRE(waitForShown(AirPhase::Intro));
	pass(4s);
	CHECK(sequence->air().shown() == AirPhase::Intro);
	CHECK(waitForShown(AirPhase::Source));
}

TEST_CASE_METHOD(AirSound, "a replay leaves the air when its audio never ends", "[obs][replay][audio][air]")
{
	const SoundReplay replay(library, {"a"}, 20);
	{
		const Program program;
		REQUIRE(sequence->putOnAir(replay.id()));
		sequence->startAudio(kGain);
		program.waitForSound(0ns);
	}
	REQUIRE(removeAudio());
	sequence->takeOffAir();
	CHECK(sequence->air().shown() == AirPhase::Source);
	CHECK(waitForShown(AirPhase::Live));
}

TEST_CASE_METHOD(AirSound, "a replay plays at the level it went on air with", "[obs][replay][audio][air]")
{
	const SoundReplay replay(library, {"a"}, 10);
	const OBSSourceAutoRelease mic = obs_source_create(kSilenceId, "Mic", nullptr, nullptr);
	IdleHost host;
	CaptureManager manager(host);
	BufferSettings settings;
	settings.replayAudio.uuid = obs_source_get_uuid(mic);
	// Twice as loud.
	settings.replayVolumeDb = 6.0206;
	manager.setSettings(settings);
	obs_source_set_volume(mic, kGain / 2);
	const Program program;
	ReplayPlayer &player = *sequence->player();
	const Playhead playhead(player);
	const auto loudest = [&](Nanoseconds from, Nanoseconds to) {
		float gain = 0.0f;
		for (const Program::Sample &sample : program.until(to)) {
			gain = sample.time >= from ? std::max(gain, sample.sound.gain) : gain;
		}
		return gain;
	};

	REQUIRE(sequence->putOnAir(replay.id()));
	sequence->startAudio(manager.replayLevel());
	const Nanoseconds first = program.waitForSound(0ns);
	playhead.passTime(200ms);
	obs_source_set_volume(mic, 1.0f);
	settings.replayVolumeDb = -3.0;
	settings.slowMotionAudio = true;
	manager.setSettings(settings);
	const Nanoseconds slowed = playhead.passTime(500ms);
	player.setRate(500);
	const Nanoseconds slow = playhead.passTime(500ms);
	const Judged played(program.until(slow), playhead.ticks());
	CHECK(played.missing(first, slowed) == 0);
	CHECK(std::abs(loudest(first, slowed) - kGain) < 0.001f);
	CHECK(played.heard(slowed + 150ms, slow) == 0);

	// The next time, at the new level and in slow motion too.
	sequence->takeOffAir();
	REQUIRE(waitForShown(AirPhase::Live));
	const Nanoseconds off = playhead.pass(4);
	REQUIRE(sequence->putOnAir(replay.id()));
	sequence->startAudio(manager.replayLevel());
	player.setRate(500);
	const Nanoseconds again = program.waitForSound(off);
	const Nanoseconds last = playhead.passTime(300ms);
	CHECK(std::abs(loudest(again, last) - 0.7079f) < 0.001f);
}

TEST_CASE_METHOD(AirSound, "a replay plays on the tracks chosen, also when they change on air",
		 "[obs][replay][audio][air]")
{
	// The second and the sixth, and then the first and the fourth.
	constexpr uint32_t kBefore = 0b100010;
	constexpr uint32_t kAfter = 0b001001;
	// What OBS mixes at once.
	const Nanoseconds block = framesToTime(AUDIO_OUTPUT_FRAMES, kStereo.sampleRate);
	const SoundReplay replay(library, {"a"}, 20);
	const Tracks tracks;
	const Playhead playhead(*sequence->player());
	const auto heard = [&](uint32_t some, Nanoseconds from, Nanoseconds to) {
		return Judged(tracks.loudest(some, from, to), playhead.ticks()).heard(from, to);
	};

	sequence->setAudioTracks(kBefore);
	REQUIRE(sequence->putOnAir(replay.id()));
	sequence->startAudio(kGain);
	const Nanoseconds first = tracks[1].waitForSound(0ns);
	CHECK(tracks[5].waitForSound(0ns) == first);
	playhead.passTime(200ms);
	sequence->setAudioTracks(kAfter);
	const Nanoseconds moved = tracks[0].waitForSound(first);
	const Nanoseconds last = moved + 300ms;
	CHECK(heard(tapeloop::kAllReplayTracks & ~kBefore, first, moved - block) == 0);
	CHECK(heard(kBefore, moved + block, last) == 0);
	CHECK(heard(tapeloop::kAllReplayTracks & ~(kBefore | kAfter), first, last) == 0);
	CHECK(tracks[3].waitForSound(first) - moved <= block);

	// The replay went on as if nothing had changed, with what already waited to be mixed.
	const Judged whole(tracks.loudest(kBefore | kAfter, first, last), playhead.ticks());
	CHECK(whole.missing(first, last) == 0);
	CHECK(whole.misplaced() == 0);
	CHECK(whole.cuts() == 0);

	// None is a choice too.
	sequence->setAudioTracks(0);
	const Nanoseconds none = playhead.passTime(500ms);
	CHECK(heard(tapeloop::kAllReplayTracks, none - 200ms, none) == 0);
	CHECK(sequence->player()->state().playing);
	sequence->setAudioTracks(tapeloop::kAllReplayTracks);
	const Nanoseconds back = tracks[0].waitForSound(none);
	for (size_t track = 1; track < MAX_AUDIO_MIXES; ++track) {
		CAPTURE(track);
		CHECK(tracks[track].waitForSound(none) - back <= block);
	}
}

TEST_CASE_METHOD(CapturedAiring, "a replay captured with its sound is heard on air in place of the program",
		 "[obs][manager][replay][audio][air][mute]")
{
	const bool fromFiles = GENERATE(false, true);
	CAPTURE(fromFiles);
	fill(2s);
	std::optional<HeldWrites> held;
	if (fromFiles) {
		REQUIRE(manager->captureReplay() != 0);
		manager->finishWrites();
		// As when OBS opens again, with nothing left of the buffers.
		open();
		manager->loadLibrary();
		manager->finishWrites();
	} else {
		held.emplace();
		REQUIRE(manager->captureReplay() != 0);
	}
	cue();
	const Program program(kProgramTrack);
	const Program replay;

	const Nanoseconds live = WholeAiring::now();
	const Nanoseconds before = WholeAiring::pass(300ms);
	REQUIRE(putOnAirWithAudio(*manager, *sequence));
	CHECK(sequence->airSilence() == AirSilence::None);
	const Nanoseconds onAir = WholeAiring::now();
	const Nanoseconds first = replay.waitForSound(0ns);
	REQUIRE(waitFor(
		[&] {
			UiTasks::run();
			return !sequence->air().onAir();
		},
		30s));
	const Nanoseconds off = WholeAiring::now();
	const Nanoseconds end = WholeAiring::pass(300ms);

	const float own = program.loudest(live, before);
	CHECK(own > kLoud);
	CHECK(program.loudest(onAir, first + 1s) == 0.0f);
	CHECK(program.loudest(off, end) == own);
	CHECK(program.longestSilence(off, end) < kPause);

	CHECK(replay.loudest(live, onAir) == 0.0f);
	CHECK(replay.longestSilence(first, first + 1s) < kPause);
	CHECK(std::abs(replay.loudest(first + 500ms, first + 1s) - own) < 0.05f);
	CHECK(replay.loudest(off, end) == 0.0f);
	CHECK(together(replay.until(end), program.until(end)) == 0);
}
