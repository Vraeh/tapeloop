// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayFormat.hpp"

#include "FuzzInput.hpp"
#include "ReplayDamage.hpp"
#include "StoredAudio.hpp"

#include <sanitizer/allocator_interface.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

using tapeloop::AudioBlockBuilder;
using tapeloop::AudioRun;
using tapeloop::AudioSlice;
using tapeloop::ChunkPlace;
using tapeloop::GopKey;
using tapeloop::Nanoseconds;
using tapeloop::saturatingAdd;
using tapeloop::sliceAudio;
using tapeloop::fuzz::AudioBlocks;
using tapeloop::fuzz::damage;
using tapeloop::fuzz::FuzzInput;
using tapeloop::fuzz::packetsTellRuns;
using tapeloop::fuzz::payload;
using tapeloop::fuzz::readAudioBlocks;
using tapeloop::fuzz::readSize;
using tapeloop::fuzz::require;
using tapeloop::fuzz::requireSound;
using tapeloop::fuzz::resealChunk;
using tapeloop::fuzz::sameAudio;

namespace {

// What the code measured has allocated and not freed yet, and the most it has had.
struct Heap {
	bool measured = false;
	size_t bytes = 0;
	size_t peak = 0;
};
Heap heap;

void onMalloc(const volatile void *, size_t size)
{
	if (heap.measured) {
		heap.bytes += size;
		heap.peak = std::max(heap.peak, heap.bytes);
	}
}

void onFree(const volatile void *pointer)
{
	if (heap.measured && pointer) {
		heap.bytes -= __sanitizer_get_allocated_size(pointer);
	}
}

// The payload that holds these blocks and nothing else: 44 bytes and the configuration, which
// are padded to a multiple of 8, then 16 for each packet and what it has.
uint64_t payloadSizeOf(const AudioBlocks &blocks)
{
	uint64_t size = (44 + blocks.front()->run().config.size() + 7) / 8 * 8;
	for (const std::shared_ptr<const tapeloop::AudioBlock> &block : blocks) {
		size += 16 * block->packets().size() + block->byteSize();
	}
	return size;
}

// Decodes a chunk and checks what holds whatever is in it. A chunk decodes only if its
// header can be read on its own, as the reader does first, to the size and the GOP it was
// asked for. It takes in memory a few times its size, plus what its runs and packets do: a
// chunk of a few megabytes could say that each packet starts a run, with a configuration as
// large as itself. One that does not decode takes nothing for them.
AudioBlocks decode(std::span<const uint8_t> chunk, uint32_t headerCrc, const GopKey &key)
{
	heap = {.measured = true};
	AudioBlocks blocks = tapeloop::decodeAudioChunk(chunk, headerCrc, key);
	heap.measured = false;

	constexpr size_t kRunBytes = 256;
	constexpr size_t kPacketBytes = 48;
	size_t overhead = 0;
	if (!blocks.empty()) {
		requireSound(blocks);
		const AudioRun *run = nullptr;
		for (const std::shared_ptr<const tapeloop::AudioBlock> &block : blocks) {
			overhead += kPacketBytes * block->packets().size();
			if (run != &block->run()) {
				run = &block->run();
				overhead += kRunBytes + run->config.size();
			}
		}
		require(overhead <= tapeloop::kMaxAudioChunkSize);

		const std::optional<uint64_t> size =
			tapeloop::audioChunkSizeFromHeader(chunk.first(tapeloop::kChunkHeaderSize), headerCrc);
		require(size && *size <= chunk.size());
		require(tapeloop::peekAudioGopKey(chunk) == key);
		require(tapeloop::fuzz::load64(chunk, 8) == payloadSizeOf(blocks));
	}
	require(heap.peak <= 3 * chunk.size() + overhead + 4096);
	return blocks;
}

// What an export writes of the audio of a chunk is the same audio, however it got into it.
void requireWritesBack(const AudioBlocks &blocks, const GopKey &key)
{
	const AudioSlice slice = sliceAudio(blocks, key.firstTime, Nanoseconds::max());
	std::vector<uint8_t> file;
	const ChunkPlace place = tapeloop::appendAudioChunk(file, 0, key, slice);
	require(file.size() == tapeloop::audioChunkSize(slice) && (place.size == 0) == slice.empty());
	if (!slice.empty()) {
		const std::span<const uint8_t> chunk = std::span<const uint8_t>(file).first(place.size);
		require(sameAudio(sliceAudio(decode(chunk, place.headerCrc, key), key.firstTime, Nanoseconds::max()),
				  slice));
	}
}

GopKey readKey(FuzzInput &input)
{
	GopKey key;
	key.runKey = static_cast<uint32_t>(input.i32());
	key.firstPts = input.i64();
	// An hour into the OBS clock, as a replay of a match is, or anywhere.
	key.firstTime = input.flag() ? Nanoseconds{input.i64()} : Nanoseconds{3'600'000'000'000};
	key.packetCount = 1 + input.byte();
	return key;
}

// The audio that a ring kept for a GOP and what follows it, written the way the writer does.
// Its slice comes back from the chunk packet by packet, and so does that of any part of it, as
// a player asks for them, when the packets tell the runs.
AudioSlice written(FuzzInput &input, const GopKey &key)
{
	constexpr int64_t kLongest = 5'000'000'000;
	const Nanoseconds from = key.firstTime;
	const Nanoseconds to = saturatingAdd(from, Nanoseconds{1 + static_cast<int64_t>(input.below(kLongest))});
	const AudioBlocks blocks = readAudioBlocks(input, from, to);
	const AudioSlice slice = sliceAudio(blocks, from, to);
	std::vector<uint8_t> file;
	const ChunkPlace place = tapeloop::appendAudioChunk(file, 0, key, slice);
	if (slice.empty()) {
		return slice;
	}
	const std::span<const uint8_t> chunk = std::span<const uint8_t>(file).first(place.size);
	const AudioBlocks decoded = decode(chunk, place.headerCrc, key);
	require(!decoded.empty());
	require(sameAudio(sliceAudio(decoded, from, Nanoseconds::max()), slice));
	require(sameAudio(sliceAudio(decoded, from, slice.endTime), slice));
	for (int parts = input.byte() % 4; parts > 0; --parts) {
		const uint64_t length = static_cast<uint64_t>((to - from).count());
		const Nanoseconds start{from.count() + static_cast<int64_t>(input.below(length))};
		const Nanoseconds end{start.count() +
				      static_cast<int64_t>(input.below(static_cast<uint64_t>((to - start).count()))) +
				      1};
		if (packetsTellRuns(blocks, start, end)) {
			require(sameAudio(sliceAudio(decoded, start, end), sliceAudio(blocks, start, end)));
		}
	}
	return slice;
}

// Far more audio than the input has bytes, by a few packets over and over, each at any time
// from the one before.
struct MadeUp {
	std::shared_ptr<const tapeloop::AudioBlock> block;
	AudioSlice slice;
};

MadeUp madeUp(FuzzInput &input, const GopKey &key)
{
	AudioRun run;
	run.format = {48000, 2, 2};
	// Any size there can be would leave the sanitizer's heap with gigabytes in pieces.
	run.config.resize(input.flag() ? 65535 : input.byte() % 8);
	AudioBlockBuilder builder;
	builder.setRun(std::make_shared<const AudioRun>(std::move(run)));
	builder.append({payload(0, 1), key.firstTime, 1024, false});
	MadeUp audio;
	audio.block = builder.snapshot();
	audio.slice.blocks = {audio.block};

	struct Step {
		Nanoseconds step;
		size_t size;
		uint32_t samples;
		bool preroll;
	};
	const size_t count = size_t{1} + readSize(input) % 4096;
	std::vector<Step> steps(1 + input.byte() % 4);
	for (Step &step : steps) {
		const uint8_t kind = input.byte();
		step.samples = kind & 1 ? static_cast<uint32_t>(readSize(input)) : 48;
		// A thousandth of a second, which 48 samples last, or any other time.
		step.step = Nanoseconds{kind & 2 ? input.i64() : 1'000'000};
		step.preroll = (kind & 4) != 0;
		step.size = kind / 8;
	}
	Nanoseconds time = key.firstTime;
	for (size_t i = 0; i < count; ++i) {
		const Step &step = steps[i % steps.size()];
		audio.slice.packets.push_back({payload(i, step.size), time, step.samples, step.preroll});
		audio.slice.byteSize += step.size;
		time = saturatingAdd(time, step.step);
	}
	return audio;
}

// Decodes a chunk with some of its bytes changed, and with its CRCs made to match again or
// not. In that case it returns what it still decodes to.
AudioBlocks damageAndDecode(FuzzInput &input, const GopKey &key, const AudioSlice &slice)
{
	std::vector<uint8_t> file;
	const ChunkPlace place = tapeloop::appendAudioChunk(file, 0, key, slice);
	if (place.size == 0) {
		return {};
	}
	const std::span<uint8_t> chunk = std::span<uint8_t>(file).first(place.size);
	damage(input, chunk);
	const bool reseal = input.flag();
	const uint32_t headerCrc = reseal ? resealChunk(chunk) : place.headerCrc;
	AudioBlocks blocks = decode(chunk, headerCrc, key);
	if (!blocks.empty()) {
		requireWritesBack(blocks, key);
	}
	return reseal ? AudioBlocks{} : blocks;
}

} // namespace

extern "C" int LLVMFuzzerInitialize(int *, char ***)
{
	__sanitizer_install_malloc_and_free_hooks(onMalloc, onFree);
	return 0;
}

// The audio of a GOP out of its chunk, alone: one that the input is, one with audio from a
// ring, or a large one made up, the last two damaged a little. Their CRCs are computed again,
// so that what is wrong gets past them. Whatever a chunk has, it is refused or it gives audio
// that everything after it can take, in no more memory than it should need.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	FuzzInput input(data, size);
	switch (input.byte() % 3) {
	case 0: {
		const std::span<const uint8_t> bytes = input.bytes(size);
		std::vector<uint8_t> chunk(bytes.begin(), bytes.end());
		const uint32_t headerCrc = resealChunk(chunk);
		(void)tapeloop::audioChunkSizeFromHeader(chunk, headerCrc);
		const std::optional<GopKey> key = tapeloop::peekAudioGopKey(chunk);
		const AudioBlocks blocks = decode(chunk, headerCrc, key.value_or(GopKey{}));
		if (!blocks.empty()) {
			requireWritesBack(blocks, *key);
		}
		break;
	}
	case 1: {
		const GopKey key = readKey(input);
		const AudioSlice slice = written(input, key);
		// The CRCs let through only what changed nothing.
		const AudioBlocks blocks = damageAndDecode(input, key, slice);
		require(blocks.empty() || sameAudio(sliceAudio(blocks, key.firstTime, Nanoseconds::max()), slice));
		break;
	}
	default: {
		const GopKey key = readKey(input);
		(void)damageAndDecode(input, key, madeUp(input, key).slice);
		break;
	}
	}
	return 0;
}
