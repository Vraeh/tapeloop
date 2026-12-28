// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/DecodePlanner.hpp"
#include "core/GopReader.hpp"
#include "core/ReplayWriter.hpp"
#include "decode/FFmpegDecoder.hpp"
#include "decode/FFmpegVersion.hpp"
#include "decode/Picture.hpp"

#include "../core/TempDirectory.hpp"
#include "FuzzInput.hpp"
#include "StoredReplay.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

using tapeloop::AudioRead;
using tapeloop::AudioRun;
using tapeloop::AudioSlice;
using tapeloop::DecodePlanner;
using tapeloop::DecodePlannerConfig;
using tapeloop::DecodeResult;
using tapeloop::DecodeStatus;
using tapeloop::GopReader;
using tapeloop::LiveAudioBlock;
using tapeloop::Nanoseconds;
using tapeloop::PlayDirection;
using tapeloop::ReplayIndex;
using tapeloop::StoredAudio;
using tapeloop::StoredGops;
using tapeloop::StoredSource;
using tapeloop::decode::FFmpegDecoder;
using tapeloop::decode::Picture;
using tapeloop::decode::PixelLayout;
using tapeloop::fuzz::AudioBlocks;
using tapeloop::fuzz::FuzzInput;
using tapeloop::fuzz::packetsTellRuns;
using tapeloop::fuzz::readSize;
using tapeloop::fuzz::require;
using tapeloop::fuzz::requireSound;
using tapeloop::fuzz::sameAudio;
using tapeloop::fuzz::StoredReplay;
using tapeloop::test::TempDirectory;

namespace {

// Every byte of the picture's planes copied out, as the player copies a picture decoded
// in memory, so that a size or stride the planes do not have reads outside them.
void copyPicture(const Picture &picture, std::vector<uint8_t> &copy)
{
	require(picture.texture == nullptr);
	if (picture.width == 0 || picture.height == 0) {
		return;
	}
	const bool nv12 = picture.layout == PixelLayout::Nv12;
	const uint32_t chromaWidth = (picture.width + 1) / 2;
	const uint32_t chromaHeight = (picture.height + 1) / 2;
	const std::array<uint32_t, 3> rowBytes{picture.width, nv12 ? chromaWidth * 2 : chromaWidth,
					       nv12 ? 0 : chromaWidth};
	const std::array<uint32_t, 3> rows{picture.height, chromaHeight, nv12 ? 0 : chromaHeight};
	for (size_t plane = 0; plane < 3; ++plane) {
		require(rows[plane] == 0 || (picture.planes[plane] && picture.strides[plane] >= rowBytes[plane]));
		copy.resize(rowBytes[plane]);
		for (uint32_t row = 0; row < rows[plane]; ++row) {
			std::memcpy(copy.data(), picture.planes[plane] + size_t{row} * picture.strides[plane],
				    rowBytes[plane]);
		}
	}
}

// A source of the replay played the way the player plays it: frames asked for in order,
// stepped through either way, jumped to, or at times between and beyond them, each one
// copied out when it decodes, and the GOPs ahead decoded after it.
void play(FuzzInput &input, const std::filesystem::path &manifest, const tapeloop::StoredSource &source)
{
	FFmpegDecoder decoder;
	{
		DecodePlannerConfig config;
		// Room for a few frames of the largest pictures the decoders take, so that
		// frames are also dropped and decoded again.
		config.maxBytes = size_t{256} << 20;
		DecodePlanner planner(decoder, config);
		auto gops = std::make_unique<StoredGops>(
			manifest, source, std::vector<std::weak_ptr<const tapeloop::Gop>>{}, size_t{8} << 20);
		const std::vector<Nanoseconds> times = gops->frameTimes();
		planner.load(std::move(gops));
		if (times.empty()) {
			return;
		}
		std::vector<uint8_t> copy;
		size_t frame = 0;
		PlayDirection direction = PlayDirection::Forward;
		// Without moves in the input, the replay plays through once.
		const size_t moves = input.empty() ? times.size() : input.byte();
		for (size_t move = 0; move < moves; ++move) {
			Nanoseconds time = times[frame];
			switch (input.byte() % 4) {
			case 0:
				frame = std::min(frame + 1, times.size() - 1);
				direction = PlayDirection::Forward;
				time = times[frame];
				break;
			case 1:
				frame = frame > 0 ? frame - 1 : 0;
				direction = PlayDirection::Backward;
				time = times[frame];
				break;
			case 2:
				frame = static_cast<size_t>(input.u64() % times.size());
				direction = input.flag() ? PlayDirection::Backward : PlayDirection::Forward;
				time = times[frame];
				break;
			default:
				time = Nanoseconds{input.i64()};
				break;
			}
			const DecodeResult result = planner.frameAt(time);
			if (result.status == DecodeStatus::Ok) {
				if (const std::optional<Picture> picture = decoder.picture(result.frame)) {
					copyPicture(*picture, copy);
				}
			}
			planner.prefetch(direction);
			require(planner.heldBytes() <= config.maxBytes || planner.heldFrames() <= 1);
		}
	}
	// The planner gave back every frame it kept.
	require(decoder.heldFrames() == 0);
}

// A moment near one of these times, or any other.
Nanoseconds readMoment(FuzzInput &input, const std::vector<Nanoseconds> &times)
{
	const uint8_t kind = input.byte();
	if (kind % 4 == 3) {
		return Nanoseconds{input.i64()};
	}
	const Nanoseconds time = times[input.byte() % times.size()];
	return tapeloop::saturatingAdd(time, kind % 4 == 0 ? Nanoseconds{0} : Nanoseconds{int64_t{input.i32()} / 16});
}

// What the audio given takes in memory, if the reader that gave it still has it.
size_t bytesHeld(const std::vector<std::weak_ptr<const AudioBlocks>> &given)
{
	size_t bytes = 0;
	for (const std::weak_ptr<const AudioBlocks> &weak : given) {
		const std::shared_ptr<const AudioBlocks> blocks = weak.lock();
		for (size_t i = 0; blocks && i < blocks->size(); ++i) {
			bytes += (*blocks)[i]->byteSize() + (*blocks)[i]->packets().size_bytes();
		}
	}
	return bytes;
}

// What the blocks of a slice take in memory, at the least.
size_t bytesHeld(const AudioSlice &slice)
{
	size_t bytes = 0;
	const AudioRun *run = nullptr;
	for (const std::shared_ptr<const tapeloop::AudioBlock> &block : slice.blocks) {
		bytes += block->byteSize() + block->packets().size_bytes();
		if (run != &block->run()) {
			run = &block->run();
			bytes += sizeof(AudioRun) + run->config.size();
		}
	}
	return bytes;
}

// The audio of a source asked for as a player does, a span at a time: with all of it still in
// the buffer, with some, and with none, so that it comes from the files. It is sound whatever
// was damaged. It is the slice of what was written too, or the reader says that it is not all
// there, unless the CRCs were made to match the damage.
void listen(FuzzInput &input, const StoredReplay &replay, const ReplayIndex &index)
{
	const size_t s = input.byte() % index.sources.size();
	const StoredSource &source = index.sources[s];
	const std::vector<Nanoseconds> &times = source.frameTimes;
	const AudioBlocks &audio = replay.audio[std::min(s, replay.audio.size() - 1)];
	if (times.empty() || source.gops.empty()) {
		return;
	}
	const std::vector<LiveAudioBlock> all = tapeloop::liveAudioOf(audio);
	std::vector<LiveAudioBlock> some = all;
	for (LiveAudioBlock &live : some) {
		if (input.flag()) {
			live.block.reset();
		}
	}
	StoredGops buffer(replay.manifest, source, {}, 0, all);
	StoredGops partly(replay.manifest, source, {}, 0, std::move(some));
	StoredGops files(replay.manifest, source, {}, 0);

	const size_t cacheBytes = readSize(input);
	GopReader reader(0, cacheBytes);
	std::vector<Nanoseconds> starts;
	for (size_t gop = 0; gop < source.gops.size(); ++gop) {
		starts.push_back(times[tapeloop::firstFrameOf(source, gop)]);
	}
	const Nanoseconds end =
		tapeloop::saturatingAdd(times.back(), source.runs[source.gops.back().run].frameDuration);
	const auto afterOut = std::upper_bound(times.begin(), times.end(), source.out);
	const Nanoseconds last = afterOut != times.end() ? *afterOut : end;
	const bool asWritten = !replay.damaged || !replay.resealed;
	std::vector<std::weak_ptr<const AudioBlocks>> given(source.gops.size());

	for (int spans = 1 + input.byte() % 8; spans > 0; --spans) {
		const size_t gop = input.byte() % source.gops.size();
		StoredAudio stored = reader.readAudio(replay.manifest, source, gop);
		require(replay.damaged || !stored.failure);
		if (stored.blocks) {
			requireSound(*stored.blocks);
		}
		if (asWritten && !stored.failure) {
			const AudioSlice ofGop =
				sliceAudio(audio, starts[gop], gop + 1 < starts.size() ? starts[gop + 1] : end);
			require((stored.blocks != nullptr) == !ofGop.empty());
			require(!stored.blocks ||
				sameAudio(sliceAudio(*stored.blocks, starts[gop], Nanoseconds::max()), ofGop));
		}
		const bool heard = stored.blocks != nullptr;
		given[gop] = stored.blocks;
		stored.blocks.reset();
		require(bytesHeld(given) <= reader.cachedAudioBytes());
		// The last one read stays whatever it takes, and over its size the cache has no other.
		require(!heard || !given[gop].expired());
		const auto held =
			std::count_if(given.begin(), given.end(), [](const auto &blocks) { return !blocks.expired(); });
		require(reader.cachedAudioBytes() <= cacheBytes || held <= 1);

		const Nanoseconds from = readMoment(input, times);
		const Nanoseconds to = readMoment(input, times);
		const AudioRead fromBuffer = buffer.readAudio(from, to);
		const AudioRead fromBoth = partly.readAudio(from, to);
		const AudioRead fromFiles = files.readAudio(from, to);
		for (const AudioRead *read : {&fromBuffer, &fromBoth, &fromFiles}) {
			requireSound(read->slice);
			require(replay.damaged || (!read->unavailable && !read->damaged));
		}
		require(bytesHeld(fromFiles.slice) <= tapeloop::kMaxAudioReadBytes);
		if (!asWritten) {
			continue;
		}

		const Nanoseconds first = std::max(from, times.front());
		const AudioSlice asked = sliceAudio(audio, first, std::min(to, last));
		require(sameAudio(fromBuffer.slice, asked));
		// Each GOP's part of the span comes out of a chunk of its own.
		if (packetsTellRuns(audio, first, std::min(to, last)) &&
		    std::all_of(starts.begin(), starts.end(),
				[&](Nanoseconds start) { return packetsTellRuns(audio, start, start); })) {
			for (const AudioRead *read : {&fromBoth, &fromFiles}) {
				require(read->unavailable || read->damaged || sameAudio(read->slice, asked));
			}
		}
	}
}

} // namespace

extern "C" int LLVMFuzzerInitialize(int *, char ***)
{
	// The decoders report every broken bitstream, which would bury what the fuzzer prints.
	tapeloop::decode::quietFFmpegLog();
	return 0;
}

// A replay written from the input, its bitstreams the input's own, damaged and its CRCs
// computed again as the input says, read back through the reader the player uses and
// decoded by FFmpeg, its audio read too if it has any. Whatever the files hold, nothing reads
// or writes outside its memory and every decoded frame is given back.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	FuzzInput input(data, size);
	const TempDirectory folder;
	const StoredReplay replay = tapeloop::fuzz::writeStoredReplay(input, folder.path());
	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(replay.manifest);
	if (!index || index->sources.empty()) {
		require(replay.damaged);
		return 0;
	}
	if (!replay.audio.empty()) {
		listen(input, replay, *index);
		// FFmpeg takes most of the time, which is better spent on audio when the input says
		// nothing more.
		if (input.empty()) {
			return 0;
		}
	}
	const size_t source = input.byte() % index->sources.size();
	play(input, replay.manifest, index->sources[source]);
	return 0;
}
