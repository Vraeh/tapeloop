// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioBlock.hpp"

#include "AllocationCounter.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <new>
#include <span>
#include <vector>

using tapeloop::AudioBlock;
using tapeloop::AudioBlockBuilder;
using tapeloop::AudioCodec;
using tapeloop::AudioFormat;
using tapeloop::AudioPacketRecord;
using tapeloop::AudioRun;
using tapeloop::kAudioBlockPackets;
using tapeloop::Nanoseconds;
using tapeloop::test::AllocationCounter;

using namespace std::chrono_literals;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr Nanoseconds kStart{5'000'000'000};
constexpr uint32_t kSamples = 1024;

std::shared_ptr<const AudioRun> makeRun(Nanoseconds start = kStart)
{
	return std::make_shared<const AudioRun>(AudioRun{AudioCodec::AacLc, kStereo, {0x11, 0x90}, start});
}

// Appends packets of a run from this one on, all of `size` bytes that say which one it is.
void append(AudioBlockBuilder &builder, int64_t first, size_t count, size_t size)
{
	for (int64_t i = first; i < first + static_cast<int64_t>(count); ++i) {
		const std::vector<uint8_t> data(size, static_cast<uint8_t>(i));
		builder.append({data, builder.run()->timeOf(i * kSamples), kSamples, i < 0});
	}
}

bool allBytes(std::span<const uint8_t> data, uint8_t value)
{
	return std::all_of(data.begin(), data.end(), [value](uint8_t byte) { return byte == value; });
}

} // namespace

TEST_CASE("AudioBlockBuilder copies packets into one block")
{
	const std::shared_ptr<const AudioRun> run = makeRun();
	AudioBlockBuilder builder;
	CHECK(builder.empty());
	CHECK(builder.run() == nullptr);
	builder.setRun(run);

	append(builder, -1, 1, 10);
	append(builder, 0, 2, 300);
	const std::vector<uint8_t> last(20, 0x7f);
	builder.append({last, run->timeOf(2 * kSamples), 100, false});
	CHECK(builder.byteSize() == 630);
	CHECK(builder.packets().size() == 4);

	const std::shared_ptr<const AudioBlock> block = builder.snapshot();
	REQUIRE(block->packets().size() == 4);
	CHECK(&block->run() == run.get());
	CHECK(block->firstIndex() == 0);
	CHECK(block->byteSize() == 630);

	CHECK(block->packets()[0].preroll);
	CHECK_FALSE(block->packets()[1].preroll);
	CHECK(block->packets()[1].offset == 10);
	CHECK(block->packets()[1].size == 300);
	CHECK(block->packets()[1].samples == kSamples);
	CHECK(block->packets()[3].offset == 610);
	CHECK(block->packets()[3].samples == 100);
	CHECK(allBytes(block->packetData(1), 0));
	CHECK(allBytes(block->packetData(2), 1));
	CHECK(block->packetData(3).size() == 20);
	CHECK(allBytes(block->packetData(3), 0x7f));

	CHECK(block->startTime() == kStart - 21'333'333ns);
	CHECK(block->lastTime() == kStart + 42'666'666ns);
	CHECK(block->endTime() == kStart + 44'749'999ns);
	CHECK(builder.startTime() == block->startTime());
	CHECK(builder.lastTime() == block->lastTime());
	CHECK(builder.endTime() == block->endTime());
}

TEST_CASE("The end of a packet can be a nanosecond before the next one")
{
	const std::shared_ptr<const AudioRun> run = makeRun();
	const AudioPacketRecord second{run->timeOf(kSamples), kSamples, false, 0, 0};
	const AudioPacketRecord third{run->timeOf(2 * kSamples), kSamples, false, 0, 0};
	CHECK(tapeloop::endTimeOf(second, kStereo) == run->timeOf(2 * kSamples));
	CHECK(tapeloop::endTimeOf(third, kStereo) == run->timeOf(3 * kSamples) - 1ns);
}

TEST_CASE("The end of a packet never overflows")
{
	const AudioPacketRecord latest{Nanoseconds::max() - 1ns, kSamples, false, 0, 0};
	CHECK(tapeloop::endTimeOf(latest, kStereo) == Nanoseconds::max());
	const AudioPacketRecord earliest{Nanoseconds::min(), kSamples, false, 0, 0};
	CHECK(tapeloop::endTimeOf(earliest, kStereo) == Nanoseconds::min() + 21'333'333ns);
}

TEST_CASE("AudioBlockBuilder does not keep a reference to the packet data")
{
	AudioBlockBuilder builder;
	builder.setRun(makeRun());
	std::vector<uint8_t> data(16, 0xab);
	builder.append({data, 0ns, kSamples, false});
	std::fill(data.begin(), data.end(), uint8_t{0});

	CHECK(allBytes(builder.snapshot()->packetData(0), 0xab));
}

TEST_CASE("AudioBlockBuilder accepts packets without data")
{
	AudioBlockBuilder builder;
	builder.setRun(makeRun());
	append(builder, 0, 2, 0);

	const std::shared_ptr<const AudioBlock> block = builder.snapshot();
	CHECK(block->byteSize() == 0);
	CHECK(block->packets().size() == 2);
	CHECK(block->packetData(1).empty());
}

TEST_CASE("AudioBlockBuilder snapshots are not affected by later packets")
{
	AudioBlockBuilder builder;
	builder.setRun(makeRun());
	append(builder, 0, 3, 100);
	const std::shared_ptr<const AudioBlock> snapshot = builder.snapshot();
	append(builder, 3, 5, 100);

	CHECK(snapshot->packets().size() == 3);
	CHECK(snapshot->byteSize() == 300);
	CHECK(builder.snapshot()->packets().size() == 8);
}

TEST_CASE("AudioBlockBuilder copies only the first packets when asked to")
{
	const std::shared_ptr<const AudioRun> run = makeRun();
	AudioBlockBuilder builder;
	builder.setRun(run);
	append(builder, 0, 24, 7);
	builder.clear();
	for (int64_t i = 24; i < 30; ++i) {
		append(builder, i, 1, static_cast<size_t>(i));
	}

	const std::shared_ptr<const AudioBlock> whole = builder.snapshot();
	REQUIRE(whole->packets().size() == 6);
	for (const auto &front : {builder.snapshot(2), AudioBlockBuilder::trim(*whole, 2)}) {
		REQUIRE(front->packets().size() == 2);
		CHECK(front->byteSize() == 24 + 25);
		CHECK(&front->run() == run.get());
		CHECK(front->firstIndex() == 24);
		CHECK(front->startTime() == run->timeOf(24 * kSamples));
		CHECK(front->lastTime() == run->timeOf(25 * kSamples));
		CHECK(front->packetData(1).size() == 25);
		CHECK(allBytes(front->packetData(1), 25));
	}
	CHECK(builder.packets().size() == 6);
	CHECK(whole->packets().size() == 6);
}

TEST_CASE("AudioBlockBuilder counts the packets of a run across its blocks")
{
	const std::shared_ptr<const AudioRun> first = makeRun();
	AudioBlockBuilder builder;
	builder.setRun(first);

	append(builder, 0, kAudioBlockPackets, 8);
	CHECK(builder.full());
	CHECK(builder.snapshot()->firstIndex() == 0);
	builder.clear();
	CHECK(builder.empty());
	CHECK_FALSE(builder.full());
	CHECK(builder.byteSize() == 0);

	append(builder, 24, 10, 8);
	CHECK(builder.snapshot()->firstIndex() == 24);
	builder.release();
	CHECK(builder.empty());
	append(builder, 34, 1, 8);
	CHECK(builder.snapshot()->firstIndex() == 34);
	// Nothing to let go of, so nothing to count either.
	builder.clear();
	builder.clear();
	append(builder, 35, 1, 8);
	const std::shared_ptr<const AudioBlock> last = builder.snapshot();
	CHECK(last->firstIndex() == 35);
	builder.clear();

	// As alike as two runs can be, it is another one.
	const std::shared_ptr<const AudioRun> second = makeRun();
	builder.setRun(second);
	append(builder, 0, 1, 8);
	CHECK(builder.snapshot()->firstIndex() == 0);
	CHECK(&builder.snapshot()->run() == second.get());
	CHECK(&last->run() == first.get());
	builder.clear();

	// A run that had some packets before those there are.
	builder.setRun(makeRun(), 7);
	append(builder, 0, 2, 8);
	CHECK(builder.snapshot()->firstIndex() == 7);
	builder.clear();
	append(builder, 2, 1, 8);
	CHECK(builder.snapshot()->firstIndex() == 9);
}

TEST_CASE("AudioBlock keeps its run alive")
{
	std::shared_ptr<const AudioBlock> block;
	{
		AudioBlockBuilder builder;
		builder.setRun(makeRun());
		append(builder, 0, 1, 8);
		block = builder.snapshot();
	}
	CHECK(block->run().config == std::vector<uint8_t>{0x11, 0x90});
	CHECK(block->run().start == kStart);
}

TEST_CASE("AudioBlockBuilder does not allocate per packet in steady state")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("operator new cannot be replaced under this sanitizer");
	}

	AudioBlockBuilder builder;
	builder.setRun(makeRun());
	const std::vector<uint8_t> data(600);
	int64_t next = 0;
	const auto fill = [&] {
		for (size_t i = 0; i < kAudioBlockPackets; ++i) {
			// Sizes go up and down by a fifth, as those of an encoder do.
			const size_t size = 400 + static_cast<size_t>(next * 37 % 160);
			builder.append(
				{std::span(data).first(size), builder.run()->timeOf(next * kSamples), kSamples, false});
			++next;
		}
	};
	// The first blocks size the buffers.
	for (int block = 0; block < 3; ++block) {
		fill();
		builder.clear();
	}

	for (int block = 0; block < 10; ++block) {
		size_t appending = 0;
		size_t sealing = 0;
		{
			const AllocationCounter counter;
			fill();
			appending = counter.count();
		}
		{
			const AllocationCounter counter;
			const std::shared_ptr<const AudioBlock> sealed = builder.snapshot();
			sealing = counter.count();
		}
		builder.clear();
		CHECK(appending == 0);
		// The block, its bytes and its packet table; the run is shared, not copied.
		if (tapeloop::test::kExactAllocationCounts) {
			CHECK(sealing <= 3);
		}
	}
}

TEST_CASE("AudioBlockBuilder makes room for a whole block at its first packet")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("operator new cannot be replaced under this sanitizer");
	}

	AudioBlockBuilder builder;
	builder.setRun(makeRun());
	append(builder, 0, kAudioBlockPackets, 500);
	builder.release();

	// A little more than the last one, without the buffer it had.
	const std::vector<uint8_t> data(600);
	size_t allocations = 0;
	for (int64_t i = 24; i < 48; ++i) {
		AllocationCounter counter;
		builder.append({data, builder.run()->timeOf(i * kSamples), kSamples, false});
		allocations += counter.count();
	}
	CHECK(allocations == 1);
}

TEST_CASE("AudioBlockBuilder keeps its buffer until a block needs far less than it holds")
{
	AudioBlockBuilder builder;
	builder.setRun(makeRun());
	CHECK(builder.takeExcess().capacity() == 0);

	// Blocks of 1 to 2 MB keep it.
	int64_t next = 0;
	for (const size_t count : std::initializer_list<size_t>{20, 10, 20, 10}) {
		CAPTURE(count);
		append(builder, next, count, 100'000);
		next += static_cast<int64_t>(count);
		builder.clear();
		CHECK(builder.takeExcess().capacity() == 0);
	}

	append(builder, next, 1, 500);
	builder.clear();
	CHECK(builder.takeExcess().capacity() >= 2'000'000);

	// What it starts again with is small enough to stay whatever comes.
	append(builder, next + 1, 20, 6'000);
	builder.clear();
	append(builder, next + 21, 1, 10);
	builder.clear();
	CHECK(builder.takeExcess().capacity() == 0);
}

TEST_CASE("AudioBlockBuilder keeps its buffer when it is cleared with nothing in it")
{
	AudioBlockBuilder builder;
	builder.setRun(makeRun());
	append(builder, 0, 20, 100'000);
	builder.clear();
	builder.clear();
	CHECK(builder.takeExcess().capacity() == 0);
}

TEST_CASE("AudioBlockBuilder caps what it reserves for the next block")
{
	AudioBlockBuilder builder;
	builder.setRun(makeRun());
	append(builder, 0, 20, 100'000);
	CHECK(builder.release().capacity() >= 2'000'000);

	append(builder, 20, 1, 100);
	const size_t reserved = builder.release().capacity();
	CHECK(reserved >= 100);
	CHECK(reserved < 1'000'000);
}

TEST_CASE("AudioBlockBuilder loses nothing when an allocation fails")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}

	size_t failures = 0;
	for (const size_t before : {size_t{0}, size_t{5}}) {
		for (size_t skip = 0; skip < 6; ++skip) {
			CAPTURE(before, skip);
			AudioBlockBuilder builder;
			builder.setRun(makeRun());
			append(builder, 0, before, 100);
			const std::vector<uint8_t> data(10'000, static_cast<uint8_t>(before));
			const auto time = builder.run()->timeOf(static_cast<int64_t>(before) * kSamples);

			std::shared_ptr<const AudioBlock> block;
			{
				tapeloop::test::AllocationFailure failure(skip);
				try {
					builder.append({data, time, kSamples, false});
					block = builder.snapshot();
				} catch (const std::bad_alloc &) {
					++failures;
				}
			}
			if (!block) {
				if (builder.packets().size() == before) {
					CHECK(builder.byteSize() == before * 100);
					builder.append({data, time, kSamples, false});
				}
				block = builder.snapshot();
			}

			REQUIRE(block->packets().size() == before + 1);
			CHECK(block->byteSize() == before * 100 + 10'000);
			for (size_t i = 0; i <= before; ++i) {
				CHECK(allBytes(block->packetData(i), static_cast<uint8_t>(i)));
			}
		}
	}
	// Two for the first packet of a builder and one for a larger one later, and three for
	// each of the two snapshots.
	CHECK(failures == 9);
}
