// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/SourceBuffer.hpp"

#include "AudioRingModel.hpp"
#include "FuzzInput.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioSlice.hpp"
#include "core/GopSource.hpp"
#include "core/MomentCutter.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

using tapeloop::AudioFormat;
using tapeloop::AudioRing;
using tapeloop::AudioRun;
using tapeloop::Clip;
using tapeloop::CodecConfig;
using tapeloop::EncodedAudioPacket;
using tapeloop::EncodedPacket;
using tapeloop::Gop;
using tapeloop::Nanoseconds;
using tapeloop::PacketRecord;
using tapeloop::SourceBuffer;
using tapeloop::VideoCodec;
using tapeloop::fuzz::AudioRingModel;
using tapeloop::fuzz::checkSlice;
using tapeloop::fuzz::ExpectedAudio;
using tapeloop::fuzz::FuzzInput;
using tapeloop::fuzz::require;

namespace {

using GopList = std::vector<std::shared_ptr<const Gop>>;

// Which packets the buffer keeps, as its header describes it, tracked apart from the
// buffer: a run of packets starts at a keyframe and ends at a discontinuity or a new
// codec configuration.
struct SyncModel {
	bool synced = false;
	Nanoseconds lastTime{0};
	int64_t lastDts = 0;
	Nanoseconds gopStart{0};
	uint64_t dropped = 0;
	uint64_t discontinuities = 0;
	uint64_t droppedOpenGops = 0;
	VideoCodec codec = VideoCodec::H264;
	CodecConfig codecConfig;
	// Every codec and configuration set so far, and which of them each kept frame was
	// encoded with, by frame time.
	std::vector<VideoCodec> codecs{VideoCodec::H264};
	std::vector<CodecConfig> configs{CodecConfig{}};
	std::map<Nanoseconds, size_t> configOfFrame;

	void setCodecConfig(VideoCodec newCodec, std::span<const uint8_t> bytes)
	{
		if (synced) {
			++discontinuities;
		}
		synced = false;
		codec = newCodec;
		codecConfig.assign(bytes.begin(), bytes.end());
		codecs.push_back(codec);
		configs.push_back(codecConfig);
	}

	// Shown at its dts or up to kMaxDecodeDelayTicks ticks after, written apart from the
	// buffer's own check.
	static bool wellTimed(const EncodedPacket &packet)
	{
		constexpr auto kDelay = static_cast<int64_t>(tapeloop::kMaxDecodeDelayTicks);
		const int64_t latest = packet.dts > std::numeric_limits<int64_t>::max() - kDelay
					       ? std::numeric_limits<int64_t>::max()
					       : packet.dts + kDelay;
		return packet.pts >= packet.dts && packet.pts <= latest;
	}

	bool breaksRun(const EncodedPacket &packet) const
	{
		return synced && (!wellTimed(packet) || packet.time <= lastTime || packet.dts < lastDts);
	}

	// The GOP being built would span too long with the packet.
	bool outgrowsGop(const EncodedPacket &packet) const
	{
		return synced && !breaksRun(packet) && !packet.keyframe &&
		       tapeloop::saturatingSub(packet.time, gopStart) > tapeloop::kMaxOpenGop;
	}

	// True when the buffer must keep the packet.
	bool push(const EncodedPacket &packet)
	{
		if (breaksRun(packet)) {
			++discontinuities;
			synced = false;
		} else if (outgrowsGop(packet)) {
			++discontinuities;
			++droppedOpenGops;
			synced = false;
		}
		if (!synced && (!packet.keyframe || !wellTimed(packet))) {
			++dropped;
			return false;
		}
		if (packet.keyframe) {
			gopStart = packet.time;
		}
		synced = true;
		lastTime = packet.time;
		lastDts = packet.dts;
		configOfFrame[packet.time] = configs.size() - 1;
		return true;
	}
};

GopList heldGops(const SourceBuffer &buffer)
{
	const Clip all = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
	return {all.gops().begin(), all.gops().end()};
}

std::vector<Nanoseconds> heldTimes(const SourceBuffer &buffer)
{
	return buffer.clip(Nanoseconds::min(), Nanoseconds::max()).frameTimes();
}

void checkClip(const Clip &clip)
{
	if (clip.empty()) {
		require(clip.byteSize() == 0 && clip.frameTimes().empty());
		return;
	}

	const std::vector<Nanoseconds> times = clip.frameTimes();
	require(!times.empty() && times.front() == clip.in() && times.back() == clip.out());
	for (size_t i = 1; i < times.size(); ++i) {
		require(times[i - 1] < times[i]);
	}

	const auto in = clip.locate(clip.in());
	const auto out = clip.locate(clip.out());
	require(clip.gops()[in.gop]->packets()[in.packet].time == clip.in());
	require(clip.gops()[out.gop]->packets()[out.packet].time == clip.out());
	require(clip.gops().front()->packets().front().keyframe);
}

// A clip of [from, to] runs from the first frame held at or after from to the last at
// or before to.
void checkRange(const Clip &clip, const std::vector<Nanoseconds> &held, Nanoseconds from, Nanoseconds to)
{
	checkClip(clip);
	const auto first = std::lower_bound(held.begin(), held.end(), from);
	const auto last = std::upper_bound(held.begin(), held.end(), to);
	if (from > to || first >= last) {
		require(clip.empty());
		return;
	}
	require(!clip.empty() && clip.in() == *first && clip.out() == *(last - 1));
	require(clip.frameTimes().size() == static_cast<size_t>(last - first));
}

// Every frame held is in a GOP with the configuration it was encoded with, a GOP never
// mixes runs, each configuration is counted once, and once the GOPs move on from one
// they never come back to it.
void checkCodecConfigs(const Clip &all, const tapeloop::SourceBufferStats &stats, const SyncModel &model)
{
	for (const auto &gop : all.gops()) {
		const auto first = model.configOfFrame.find(gop->packets().front().time);
		require(first != model.configOfFrame.end());
		for (const PacketRecord &packet : gop->packets()) {
			const auto found = model.configOfFrame.find(packet.time);
			require(found != model.configOfFrame.end() && found->second == first->second);
		}
		require(gop->codec() == model.codecs[first->second]);
		const CodecConfig &expected = model.configs[first->second];
		if (expected.empty()) {
			require(gop->codecConfig() == nullptr);
		} else {
			require(gop->codecConfig() && *gop->codecConfig() == expected);
		}
	}

	std::set<const CodecConfig *> seen;
	size_t configBytes = 0;
	const CodecConfig *previous = nullptr;
	for (const auto &gop : all.gops()) {
		const CodecConfig *config = gop->codecConfig();
		if (config && config != previous) {
			require(seen.insert(config).second);
			configBytes += config->size();
		}
		previous = config;
	}
	require(stats.configBytes == configBytes);
}

// Every GOP held starts with a keyframe, its packet table describes its bytes exactly,
// times increase across the whole buffer, and the statistics agree with what is held
// and with the model.
void checkBuffer(const SourceBuffer &buffer, const SyncModel &model)
{
	const tapeloop::SourceBufferStats stats = buffer.stats();
	const Clip all = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
	checkClip(all);

	require(stats.droppedBeforeKeyframe == model.dropped);
	require(stats.discontinuities == model.discontinuities);
	require(stats.droppedOpenGops == model.droppedOpenGops);
	require(all.gops().size() == stats.gopCount);
	require(all.byteSize() == stats.bytes);
	checkCodecConfigs(all, stats, model);

	if (all.empty()) {
		require(stats.bytes == 0 && stats.oldestTime == Nanoseconds{0} && stats.newestTime == Nanoseconds{0});
		return;
	}
	require(all.in() == stats.oldestTime && all.out() == stats.newestTime);

	bool first = true;
	Nanoseconds previous{0};
	for (const auto &gop : all.gops()) {
		const std::span<const PacketRecord> packets = gop->packets();
		size_t offset = 0;
		for (size_t i = 0; i < packets.size(); ++i) {
			require(packets[i].keyframe == (i == 0));
			require(packets[i].offset == offset);
			offset += packets[i].size;
			require(first || previous < packets[i].time);
			previous = packets[i].time;
			first = false;
		}
		require(offset == gop->byteSize());
		require(tapeloop::saturatingSub(gop->lastTime(), gop->startTime()) <= tapeloop::kMaxOpenGop);
	}
}

// A kept packet is the newest frame held, with its fields and bytes, in a GOP with the
// codec and configuration of its run.
void checkKept(const SourceBuffer &buffer, const EncodedPacket &packet, VideoCodec codec,
	       const CodecConfig &codecConfig)
{
	require(buffer.stats().newestTime == packet.time);
	const Clip newest = buffer.clip(packet.time, packet.time);
	require(!newest.empty());
	const auto at = newest.locate(packet.time);
	const Gop &gop = *newest.gops()[at.gop];
	const PacketRecord &record = gop.packets()[at.packet];
	require(record.time == packet.time && record.pts == packet.pts && record.dts == packet.dts);
	require(record.keyframe == packet.keyframe);
	const std::span<const uint8_t> stored = gop.packetData(at.packet);
	require(std::equal(stored.begin(), stored.end(), packet.data.begin(), packet.data.end()));
	require(gop.codec() == codec);
	if (codecConfig.empty()) {
		require(gop.codecConfig() == nullptr);
	} else {
		require(gop.codecConfig() && *gop.codecConfig() == codecConfig);
	}
}

// What the buffer keeps of a sealed GOP, to compare the GOPs held with those expected.
struct Span {
	Nanoseconds start;
	Nanoseconds last;
	Nanoseconds end;
	size_t bytes;

	explicit Span(const Gop &gop)
		: start(gop.startTime()),
		  last(gop.lastTime()),
		  end(gop.endTime()),
		  bytes(gop.byteSize())
	{
	}
	bool operator==(const Span &) const = default;
};

// After a kept keyframe at `time`, the sealed GOPs are exactly those held before, `open`
// included when the keyframe sealed it, less what a restart drops from the back (every
// GOP from the first that does not end before the keyframe), less the GOPs that end
// before the window, less the oldest while the rest is over the byte budget, the newest
// always kept.
void checkEviction(const SourceBuffer &buffer, const tapeloop::SourceBufferConfig &config, Nanoseconds time,
		   const GopList &before, const std::optional<Span> &open, bool restarted)
{
	std::deque<Span> expected;
	for (const auto &gop : before) {
		expected.emplace_back(*gop);
	}
	if (open) {
		expected.push_back(*open);
	}
	if (restarted) {
		while (!expected.empty() && expected.back().last >= time) {
			expected.pop_back();
		}
	}
	const Nanoseconds start = tapeloop::saturatingSub(time, config.window);
	while (!expected.empty() && expected.front().end <= start) {
		expected.pop_front();
	}
	size_t bytes = 0;
	for (const Span &span : expected) {
		bytes += span.bytes;
	}
	while (expected.size() > 1 && bytes > buffer.byteBudget()) {
		bytes -= expected.front().bytes;
		expected.pop_front();
	}

	GopList sealed = heldGops(buffer);
	sealed.pop_back();
	require(sealed.size() == expected.size());
	for (size_t i = 0; i < sealed.size(); ++i) {
		require(Span(*sealed[i]) == expected[i]);
	}
}

// One video source: its buffer, what the buffer has to keep, and where its stream has got to.
struct Video {
	tapeloop::SourceBufferConfig config;
	SourceBuffer buffer;
	SyncModel model;
	Nanoseconds time{0};
	int64_t dts = 0;

	explicit Video(const tapeloop::SourceBufferConfig &bufferConfig) : config(bufferConfig), buffer(config) {}
};

// The audio of the replays, as an encoder gives it to the ring behind the buffers.
struct Audio {
	AudioRing ring;
	AudioRingModel model;
	std::shared_ptr<const AudioRun> run;
	// Of the next packet, counted from the first sample of the run that is heard.
	int64_t sample = 0;
	// How far its packets are from where the run puts them, after a gap or an overlap.
	Nanoseconds shift{0};
	size_t packetCount = 0;
	// What the checks have gone over, in packets.
	size_t work = 0;
};

// A clip taken earlier and what is heard in it, which nothing done since can change.
struct KeptClip {
	Clip clip;
	Nanoseconds from{0};
	Nanoseconds to{0};
	ExpectedAudio audio;
};

// What an input can have held, and what its checks can go over before it ends. They look at all
// the audio for every GOP after every operation, and an operation can take two bytes, so what is
// held alone would let a few thousand bytes run for minutes.
constexpr size_t kMaxAudioPackets = 720;
constexpr size_t kMaxBurstFrames = 400;
constexpr size_t kMaxWork = 2'000'000;

// Counts one check of a span. It goes over every packet, and those in the span cost it several
// times as much, being compared and looked up.
void addWork(Audio &audio, size_t packetsInside)
{
	audio.work += 32 + audio.packetCount + 8 * packetsInside;
}

// Payload for the packets that do not take theirs from the input, different at each offset.
std::span<const uint8_t> payload(size_t packet, size_t size)
{
	static const auto kBytes = [] {
		std::array<uint8_t, 1024> bytes{};
		uint32_t value = 1;
		for (uint8_t &byte : bytes) {
			value = value * 1'103'515'245 + 12'345;
			byte = static_cast<uint8_t>(value >> 16);
		}
		return bytes;
	}();
	return std::span(kBytes).subspan(packet % 701, size);
}

// The slice of the audio of every GOP held.
void checkGopAudio(const SourceBuffer &buffer, Audio &audio)
{
	for (const auto &gop : heldGops(buffer)) {
		const auto blocks = audio.ring.clip(gop->startTime(), gop->endTime());
		audio.model.checkBlocks(blocks, gop->startTime(), gop->endTime());
		const ExpectedAudio expected = audio.model.slice(gop->startTime(), gop->endTime());
		addWork(audio, expected.packets.size());
		checkSlice(tapeloop::sliceAudio(blocks, *gop), expected);
		audio.model.checkWhole(expected, gop->startTime(), gop->endTime());
	}
}

void checkAudio(const Video &first, const std::optional<Video> &second, Audio &audio)
{
	const tapeloop::AudioRingStats stats = audio.ring.stats();
	addWork(audio, stats.packetCount);
	audio.model.checkStats(stats);
	audio.model.checkBlocks(audio.ring.clip(Nanoseconds::min(), Nanoseconds::max()), Nanoseconds::min(),
				Nanoseconds::max());
	checkGopAudio(first.buffer, audio);
	if (second) {
		checkGopAudio(second->buffer, audio);
	}
}

// The same audio out of the ring, of a clip and of its GOPs one read at a time.
void checkSpan(const Clip &clip, Audio &audio, Nanoseconds from, Nanoseconds to)
{
	const ExpectedAudio expected = audio.model.slice(from, to);
	addWork(audio, expected.packets.size());
	checkSlice(tapeloop::sliceAudio(audio.ring.clip(Nanoseconds::min(), Nanoseconds::max()), from, to), expected);
	checkSlice(tapeloop::sliceAudio(clip.audio(), from, to), expected);
	const tapeloop::AudioRead read = tapeloop::ClipGops(clip).readAudio(from, to);
	require(!read.unavailable);
	checkSlice(read.slice, expected);
}

void checkKeptClip(const KeptClip &kept)
{
	checkSlice(tapeloop::sliceAudio(kept.clip.audio(), kept.from, kept.to), kept.audio);
}

// What the audio of a clip covers ends with its out frame, which lasts until the next one.
Nanoseconds audioEnd(const Clip &clip)
{
	const Gop &last = *clip.gops().back();
	for (const PacketRecord &packet : last.packets()) {
		if (packet.time > clip.out()) {
			return packet.time;
		}
	}
	return last.endTime();
}

AudioFormat readFormat(FuzzInput &input)
{
	constexpr std::array<AudioFormat, 4> kFormats{{{48000, 2, 2}, {44100, 2, 2}, {48000, 1, 1}, {8000, 1, 1}}};
	const uint8_t choice = input.byte();
	if (choice % 16 != 15) {
		return kFormats[choice % 16 < 10 ? 0 : choice % kFormats.size()];
	}
	AudioFormat format;
	format.sampleRate = static_cast<uint32_t>(input.i32());
	format.channels = input.byte() % 10;
	format.layout = input.flag() ? format.channels : input.byte() % 10;
	return format;
}

Nanoseconds readEdge(FuzzInput &input, const AudioRingModel &model)
{
	const size_t pick = input.byte() * size_t{256} + input.byte();
	return model.edge(pick, input.byte());
}

void startRun(FuzzInput &input, Audio &audio, Nanoseconds videoTime)
{
	const uint8_t choice = input.byte();
	if (choice % 16 == 14) {
		audio.run = nullptr;
	} else if (choice % 16 != 15) {
		auto run = std::make_shared<AudioRun>();
		run->format = readFormat(input);
		const size_t config = input.byte();
		const std::array<uint8_t, 2> usual{0x11, 0x90};
		if (config % 4 == 3) {
			const std::span<const uint8_t> bytes = input.bytes(config / 4);
			run->config.assign(bytes.begin(), bytes.end());
		} else if (config % 4 != 2) {
			run->config.assign(usual.begin(), usual.end());
		}
		switch (choice / 16 % 4) {
		case 0:
			run->start = audio.model.newestEnd();
			break;
		case 1:
			run->start = tapeloop::saturatingAdd(
				videoTime, Nanoseconds{static_cast<int64_t>(input.below(200'000'000)) - 100'000'000});
			break;
		case 2:
			run->start = readEdge(input, audio.model);
			break;
		default:
			run->start = Nanoseconds{input.i64()};
			break;
		}
		audio.run = std::move(run);
	}
	// Priming of whole packets, of part of one, or none.
	constexpr std::array<int64_t, 4> kPriming{1024, 2048, 1600, 0};
	audio.sample = -kPriming[choice / 64];
	audio.shift = Nanoseconds{0};
	audio.ring.startRun(audio.run);
	audio.model.startRun(audio.run);
}

void pushAudio(FuzzInput &input, Audio &audio)
{
	const size_t count = 1 + input.byte() % 64;
	const size_t size = input.byte() % 64;
	const uint8_t shape = input.byte();
	uint32_t samples = 1024;
	if (shape % 8 == 6) {
		samples = static_cast<uint32_t>(input.below(tapeloop::kMaxAudioPacketSamples + 2));
	} else if (shape % 8 == 7) {
		samples = tapeloop::kMaxAudioPacketSamples;
	}
	const uint8_t place = shape / 8 % 8;
	if (place == 6) {
		audio.shift = tapeloop::saturatingAdd(
			audio.shift, Nanoseconds{static_cast<int64_t>(input.below(100'000'000)) - 50'000'000});
	} else if (place == 7) {
		audio.shift = Nanoseconds{input.i64()};
	}
	const bool flagged = shape / 64 == 3;

	for (size_t i = 0; i < count && audio.packetCount < kMaxAudioPackets; ++i) {
		const Nanoseconds time = audio.run ? audio.run->timeOf(audio.sample) : Nanoseconds{0};
		audio.sample += samples;
		const EncodedAudioPacket packet{payload(audio.packetCount++, size),
						tapeloop::saturatingAdd(time, audio.shift), samples,
						audio.sample <= 0 || flagged};
		const bool kept = audio.ring.push(packet);
		require(audio.model.push(packet) == kept);
	}
}

// Frames as an encoder that skips none gives them, a keyframe every so many.
void pushFrames(FuzzInput &input, Video &video, Nanoseconds audioTime, size_t &frameCount)
{
	const size_t count = 1 + input.byte() % 64;
	const uint8_t shape = input.byte();
	const size_t gopLength = 1 + shape % 32;
	if (shape / 32 == 7) {
		video.time = audioTime;
	}
	for (size_t i = 0; i < count && frameCount < kMaxBurstFrames; ++i) {
		video.time = tapeloop::saturatingAdd(video.time, video.config.frameDuration);
		video.dts = static_cast<int64_t>(static_cast<uint64_t>(video.dts) + 1);
		const EncodedPacket packet{payload(frameCount++, 16), video.dts, video.dts, video.time,
					   i % gopLength == 0};
		video.buffer.push(packet);
		video.model.push(packet);
	}
	checkBuffer(video.buffer, video.model);
}

void evictAudio(FuzzInput &input, Audio &audio, const Video &first, const std::optional<Video> &second)
{
	const uint8_t choice = input.byte();
	Nanoseconds now = std::max(first.time, audio.model.newestEnd());
	if (choice % 4 == 1) {
		now = tapeloop::saturatingAdd(now, Nanoseconds{static_cast<int64_t>(input.below(10'000'000'000))});
	} else if (choice % 4 == 2) {
		now = tapeloop::saturatingAdd(readEdge(input, audio.model), tapeloop::kRecentAudio);
	} else if (choice % 4 == 3) {
		now = Nanoseconds{input.i64()};
	}

	std::array<std::optional<Nanoseconds>, 2> starts;
	std::optional<Nanoseconds> oldest;
	// Now and then as if there were no buffer.
	if (choice / 4 % 8 != 7) {
		starts[0] = first.buffer.oldestStart();
		starts[1] = second ? second->buffer.oldestStart() : std::nullopt;
		for (const std::optional<Nanoseconds> &start : starts) {
			if (start && (!oldest || *start < *oldest)) {
				oldest = start;
			}
		}
	}
	require(tapeloop::earliestStart(starts) == oldest);
	audio.ring.evict(oldest, now);
	audio.model.evict(oldest, now);
}

void cutAudio(FuzzInput &input, Audio &audio, const Video &first, const std::optional<Video> &second,
	      std::optional<KeptClip> &kept)
{
	std::vector<tapeloop::MomentSource> sources{{"0", first.buffer}};
	if (second) {
		sources.push_back({"1", second->buffer});
	}
	const uint8_t choice = input.byte();
	const Nanoseconds anchor = choice % 4 == 0 ? readEdge(input, audio.model) : first.time;
	const Nanoseconds preRoll{static_cast<int64_t>(input.below(20'000'000'000))};
	const tapeloop::MomentCut cut = tapeloop::cutMoment(sources, anchor, preRoll, &audio.ring);
	require(cut.moment.clips.size() + cut.skipped.size() == sources.size());

	const Nanoseconds from = readEdge(input, audio.model);
	const Nanoseconds to = readEdge(input, audio.model);
	for (const tapeloop::MomentClip &source : cut.moment.clips) {
		const Clip &clip = source.clip;
		require(clip.startTime() == clip.gops().front()->startTime() && clip.endTime() == audioEnd(clip));
		audio.model.checkBlocks(clip.audio(), clip.startTime(), clip.endTime());
		checkSpan(clip, audio, clip.startTime(), clip.endTime());
		checkSpan(clip, audio, std::max(from, clip.startTime()), std::min(to, clip.endTime()));
		for (const auto &gop : clip.gops()) {
			checkSpan(clip, audio, gop->startTime(), std::min(gop->endTime(), clip.endTime()));
		}
	}
	if (choice / 4 % 2 != 0 && !cut.moment.clips.empty()) {
		if (kept) {
			checkKeptClip(*kept);
		}
		const Clip &clip = cut.moment.clips.back().clip;
		kept = KeptClip{clip, clip.startTime(), clip.endTime(),
				audio.model.slice(clip.startTime(), clip.endTime())};
	}
}

// Any span of the ring, most of them next to where something changes.
void checkRingSpan(FuzzInput &input, Audio &audio)
{
	const uint8_t choice = input.byte();
	const Nanoseconds from = choice % 8 == 0 ? Nanoseconds{input.i64()} : readEdge(input, audio.model);
	const Nanoseconds to = choice / 8 % 8 == 0 ? Nanoseconds{input.i64()} : readEdge(input, audio.model);
	const auto blocks = audio.ring.clip(from, to);
	audio.model.checkBlocks(blocks, from, to);
	const ExpectedAudio expected = audio.model.slice(from, to);
	addWork(audio, expected.packets.size());
	checkSlice(tapeloop::sliceAudio(blocks, from, to), expected);
	checkSlice(tapeloop::sliceAudio(audio.ring.clip(Nanoseconds::min(), Nanoseconds::max()), from, to), expected);
	audio.model.checkWhole(expected, from, to);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	FuzzInput input(data, size);

	tapeloop::SourceBufferConfig config;
	config.window = Nanoseconds{input.i64()};
	config.maxBytes = input.below(uint64_t{1} << 20);
	config.frameDuration = Nanoseconds{1 + static_cast<int64_t>(input.below(1'000'000'000))};
	Video first(config);
	SourceBuffer &buffer = first.buffer;
	SyncModel &model = first.model;
	std::optional<Video> second;
	Audio audio;
	std::optional<KeptClip> kept;
	size_t burstFrames = 0;

	// Mostly a well-formed stream, with jumps to arbitrary values now and then: it
	// reaches deeper states than independent random fields would.
	Nanoseconds &time = first.time;
	int64_t &dts = first.dts;
	while (!input.empty() && audio.work < kMaxWork) {
		// The seeds of the first six operations were written when there were no others, with
		// a byte below six for each.
		const uint8_t operation = input.byte() % 16;
		switch (operation) {
		case 0:
		case 1: {
			if (input.flag()) {
				time = Nanoseconds{input.i64()};
				dts = input.i64();
			} else {
				time = tapeloop::saturatingAdd(
					time, Nanoseconds{static_cast<int64_t>(input.below(50'000'000))});
				dts = static_cast<int64_t>(static_cast<uint64_t>(dts) + 1);
			}
			// Mostly pts at dts, sometimes around either end of what the buffer keeps.
			const uint8_t offset = input.byte();
			int64_t pts = dts;
			if (offset % 16 == 0) {
				pts = input.i64();
			} else if (offset % 16 == 2) {
				pts = static_cast<int64_t>(static_cast<uint64_t>(dts) + 3 + offset / 16);
			} else if (offset % 16 == 3) {
				pts = static_cast<int64_t>(static_cast<uint64_t>(dts) + 1 - offset / 16);
			}
			const bool keyframe = input.byte() % 8 == 0;
			const std::span<const uint8_t> payload = input.bytes(input.below(256));
			const EncodedPacket packet{payload, pts, dts, time, keyframe};

			const bool restarted = keyframe && (!model.synced || model.breaksRun(packet));
			GopList before = heldGops(buffer);
			// A synced run has a GOP open, which a keyframe seals, as does a packet that
			// breaks the run.
			std::optional<Span> open;
			if (model.synced && !before.empty()) {
				open.emplace(*before.back());
				before.pop_back();
			}

			const bool dropsOpen = model.outgrowsGop(packet);
			buffer.push(packet);
			if (dropsOpen) {
				// Only the GOP being built goes.
				require(heldGops(buffer) == before);
			}
			if (model.push(packet)) {
				checkKept(buffer, packet, model.codec, model.codecConfig);
				if (keyframe) {
					checkEviction(buffer, config, packet.time, before, open, restarted);
				}
			}
			break;
		}
		case 2: {
			const Nanoseconds duration{input.i64()};
			const std::vector<Nanoseconds> held = heldTimes(buffer);
			const Clip clip = buffer.clip(duration);
			if (held.empty()) {
				require(clip.empty());
			} else {
				checkRange(clip, held,
					   tapeloop::saturatingSub(held.back(), std::max(duration, Nanoseconds{0})),
					   held.back());
			}
			break;
		}
		case 3: {
			const Nanoseconds from{input.i64()};
			const Nanoseconds to{input.i64()};
			checkRange(buffer.clip(from, to), heldTimes(buffer), from, to);
			break;
		}
		case 4: {
			buffer.clear();
			// The configuration outlives a clear.
			model.synced = false;
			model.dropped = 0;
			model.discontinuities = 0;
			model.droppedOpenGops = 0;
			model.configOfFrame.clear();
			break;
		}
		case 5: {
			const std::span<const uint8_t> codecConfig = input.bytes(input.below(64));
			// Taken from what was already read rather than from a new input byte, so the
			// seeds still read the same, and not from the bytes alone, so either codec comes
			// with any configuration, none included.
			const VideoCodec codec = ((codecConfig.size() + model.configs.size()) & 1) != 0
							 ? VideoCodec::Hevc
							 : VideoCodec::H264;
			buffer.setCodecConfig(codec, codecConfig);
			model.setCodecConfig(codec, codecConfig);
			break;
		}
		case 6: {
			tapeloop::SourceBufferConfig other;
			other.window = Nanoseconds{static_cast<int64_t>(input.below(20'000'000'000))};
			other.maxBytes = input.below(uint64_t{1} << 20);
			other.frameDuration = Nanoseconds{1 + static_cast<int64_t>(input.below(1'000'000'000))};
			second.emplace(other);
			second->time = first.time;
			break;
		}
		case 7:
			pushFrames(input, first, audio.model.newestEnd(), burstFrames);
			break;
		case 8:
			pushFrames(input, second ? *second : first, audio.model.newestEnd(), burstFrames);
			break;
		case 9:
			startRun(input, audio, first.time);
			break;
		case 10:
		case 11:
			pushAudio(input, audio);
			break;
		case 12:
			evictAudio(input, audio, first, second);
			break;
		case 13:
			cutAudio(input, audio, first, second, kept);
			break;
		case 14:
			checkRingSpan(input, audio);
			break;
		case 15:
			audio.ring.clear();
			audio.model.clear();
			break;
		}
		if (operation < 6) {
			checkBuffer(buffer, model);
		} else if (operation != 13 && operation != 14) {
			// Those two change nothing.
			checkAudio(first, second, audio);
		}
	}
	if (kept) {
		checkKeptClip(*kept);
	}
	return 0;
}
