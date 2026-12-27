// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioSlice.hpp"

#include <algorithm>
#include <cstdint>
#include <new>

namespace tapeloop {
namespace {

// A packet of the slice by its place in the blocks.
struct Chosen {
	size_t block = 0;
	size_t packet = 0;
	bool preroll = false;
};

bool goesOnFrom(const AudioBlock &previous, const AudioBlock &block) noexcept
{
	return &previous.run() == &block.run() &&
	       previous.firstIndex() + previous.packets().size() == block.firstIndex();
}

bool decodeAlike(const AudioRun &a, const AudioRun &b) noexcept
{
	return a.codec == b.codec && a.format == b.format && a.config == b.config;
}

// The blocks from the first that slices of [from, to) need to the last.
std::span<const std::shared_ptr<const AudioBlock>>
neededBlocks(std::span<const std::shared_ptr<const AudioBlock>> blocks, Nanoseconds from, Nanoseconds to) noexcept
{
	const auto needed = [&](size_t b) {
		const AudioBlock &block = *blocks[b];
		const AudioBlock *after = b + 1 < blocks.size() ? blocks[b + 1].get() : nullptr;
		const AudioPacketRecord *next = after && goesOnFrom(block, *after) ? &after->packets().front()
										   : nullptr;
		return sliceNeeds(block.packets(), block.run(), next, from, to);
	};
	size_t first = 0;
	while (first < blocks.size() && !needed(first)) {
		++first;
	}
	size_t end = blocks.size();
	while (end > first && !needed(end - 1)) {
		--end;
	}
	return blocks.subspan(first, end - first);
}

} // namespace

AudioSlice sliceAudio(std::span<const std::shared_ptr<const AudioBlock>> blocks, Nanoseconds from, Nanoseconds to)
{
	AudioSlice slice;
	blocks = neededBlocks(blocks, from, to);

	// The first `settled` are up to the last one heard. Those after them wait for one that
	// needs them.
	std::vector<Chosen> chosen;
	size_t settled = 0;
	const AudioRun *lastRun = nullptr;
	// Whether the last packet was priming of a run that starts in the span.
	bool priming = false;

	for (size_t b = 0; b < blocks.size(); ++b) {
		const AudioBlock &block = *blocks[b];
		const AudioRun &run = block.run();
		const std::span<const AudioPacketRecord> packets = block.packets();

		for (size_t i = 0; i < packets.size(); ++i) {
			const AudioPacketRecord &packet = packets[i];
			const bool follows = i > 0 || (b > 0 && goesOnFrom(*blocks[b - 1], block));
			const bool decodable = follows || block.firstIndex() == 0;
			const Nanoseconds end = endTimeOf(packet, run.format);
			const bool heard = decodable && !packet.preroll &&
					   std::max({packet.time, run.start, from}) < std::min(end, to);

			// One that is heard needs just the one before it, but for the priming of a
			// run that starts in the span.
			const bool afterPriming = priming;
			priming = packet.preroll && run.start >= from;
			if (!follows || !(heard || (priming && afterPriming))) {
				chosen.resize(settled);
			}
			if (!heard) {
				chosen.push_back({b, i, true});
				continue;
			}

			if (settled > 0 && !decodeAlike(*lastRun, run)) {
				chosen.erase(chosen.begin(), chosen.begin() + static_cast<std::ptrdiff_t>(settled));
				settled = 0;
			}
			chosen.push_back({b, i, false});
			slice.endTime = settled == 0 ? end : std::max(slice.endTime, end);
			settled = chosen.size();
			lastRun = &run;
		}
	}

	slice.packets.reserve(settled);
	for (const Chosen &place : std::span(chosen).first(settled)) {
		const std::shared_ptr<const AudioBlock> &block = blocks[place.block];
		if (slice.blocks.empty() || slice.blocks.back() != block) {
			slice.blocks.push_back(block);
		}
		const AudioPacketRecord &packet = block->packets()[place.packet];
		slice.packets.push_back({block->packetData(place.packet), packet.time, packet.samples, place.preroll});
		slice.byteSize += packet.size;
	}
	return slice;
}

AudioSlice sliceAudio(std::span<const std::shared_ptr<const AudioBlock>> blocks, const Gop &gop)
{
	return sliceAudio(blocks, gop.startTime(), gop.endTime());
}

bool sliceNeeds(std::span<const AudioPacketRecord> packets, const AudioRun &run, const AudioPacketRecord *next,
		Nanoseconds from, Nanoseconds to) noexcept
{
	if (from >= to || run.start >= to || packets.front().time >= to) {
		return false;
	}
	if (run.start >= from) {
		return true;
	}
	const auto reaches = [&](const AudioPacketRecord &packet) {
		return endTimeOf(packet, run.format) >= from;
	};
	if (next && reaches(*next)) {
		return true;
	}
	// Most blocks end long before the span, and with the longest packet one division tells.
	const AudioPacketRecord &longest = *std::max_element(
		packets.begin(), packets.end(),
		[](const AudioPacketRecord &a, const AudioPacketRecord &b) { return a.samples < b.samples; });
	const Nanoseconds length = framesToTime(longest.samples, run.format.sampleRate);
	return saturatingAdd(packets.back().time, length) >= from &&
	       std::any_of(packets.begin(), packets.end(), reaches);
}

AudioRead readAudio(std::span<const std::shared_ptr<const AudioBlock>> blocks, Nanoseconds from,
		    Nanoseconds to) noexcept
{
	AudioRead read;
	try {
		read.slice = sliceAudio(blocks, from, to);
	} catch (const std::bad_alloc &) {
		read.unavailable = true;
	}
	return read;
}

} // namespace tapeloop
