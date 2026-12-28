// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioSlice.hpp"

#include <algorithm>
#include <cstdint>
#include <new>

#ifdef TAPELOOP_COUNT_COMPARISONS
#include <atomic>
#endif

namespace tapeloop {
namespace {

#ifdef TAPELOOP_COUNT_COMPARISONS
std::atomic<size_t> &comparisonCount() noexcept
{
	static std::atomic<size_t> count{0};
	return count;
}

void countComparison() noexcept
{
	comparisonCount().fetch_add(1, std::memory_order_relaxed);
}
#else
void countComparison() noexcept {}
#endif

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
	// It is asked for every packet, and one read from a file can have a configuration of
	// megabytes.
	if (&a == &b) {
		return true;
	}
	countComparison();
	return a.codec == b.codec && a.format == b.format && a.config == b.config;
}

// A packet of a slice, and the block it is in.
struct Joined {
	EncodedAudioPacket packet;
	const std::shared_ptr<const AudioBlock> *block = nullptr;
};

bool samePacket(const EncodedAudioPacket &a, const EncodedAudioPacket &b) noexcept
{
	return a.time == b.time && a.samples == b.samples &&
	       std::equal(a.data.begin(), a.data.end(), b.data.begin(), b.data.end());
}

// The packets of a slice that sliceAudio or joinSlices made, which are in the order of their
// blocks.
std::vector<Joined> packetsOf(const AudioSlice &slice)
{
	std::vector<Joined> packets;
	packets.reserve(slice.packets.size());
	size_t block = 0;
	size_t record = 0;
	for (const EncodedAudioPacket &packet : slice.packets) {
		while (slice.blocks[block]->packetData(record).data() != packet.data.data() ||
		       slice.blocks[block]->packets()[record].time != packet.time) {
			if (++record == slice.blocks[block]->packets().size()) {
				++block;
				record = 0;
			}
		}
		packets.push_back({packet, &slice.blocks[block]});
	}
	return packets;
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

std::vector<LiveAudioBlock> liveAudioOf(std::span<const std::shared_ptr<const AudioBlock>> blocks)
{
	std::vector<LiveAudioBlock> live;
	live.reserve(blocks.size());
	for (size_t b = 0; b < blocks.size(); ++b) {
		const AudioBlock &block = *blocks[b];
		const AudioRun &run = block.run();
		Nanoseconds until = run.start;
		for (const AudioPacketRecord &packet : block.packets()) {
			until = std::max(until, endTimeOf(packet, run.format));
		}
		if (b + 1 < blocks.size() && goesOnFrom(block, *blocks[b + 1])) {
			until = std::max(until, endTimeOf(blocks[b + 1]->packets().front(), run.format));
		}
		live.push_back({blocks[b], std::max(run.start, block.startTime()), until});
	}
	return live;
}

AudioSlice joinSlices(std::span<const AudioSlice> parts)
{
	std::vector<Joined> joined;
	// Where the packets of the last part that had any start.
	size_t lastPart = 0;
	for (const AudioSlice &part : parts) {
		if (part.empty()) {
			continue;
		}
		if (!joined.empty() && !decodeAlike((*joined.back().block)->run(), *part.run())) {
			joined.clear();
			lastPart = 0;
		}

		const std::vector<Joined> packets = packetsOf(part);
		// It starts with those it repeats, which only the part before can have.
		auto next = packets.begin();
		size_t searched = lastPart;
		size_t firstRepeated = 0;
		for (; next != packets.end(); ++next) {
			const auto found = std::find_if(joined.begin() + static_cast<std::ptrdiff_t>(searched),
							joined.end(), [&](const Joined &other) {
								return samePacket(other.packet, next->packet);
							});
			if (found == joined.end()) {
				break;
			}
			found->packet.preroll = found->packet.preroll && next->packet.preroll;
			searched = static_cast<size_t>(found - joined.begin()) + 1;
			if (next == packets.begin()) {
				firstRepeated = searched - 1;
			}
		}
		const bool repeats = next != packets.begin();
		if (next == packets.end()) {
			lastPart = firstRepeated;
			continue;
		}

		// A slice ends with a packet that is heard.
		const Nanoseconds heard = std::find_if(next, packets.end(), [](const Joined &other) {
						  return !other.packet.preroll;
					  })->packet.time;
		const size_t kept = repeats ? searched : 0;
		while (joined.size() > kept && (joined.back().packet.preroll || joined.back().packet.time >= heard)) {
			joined.pop_back();
		}
		lastPart = repeats ? firstRepeated : joined.size();
		joined.insert(joined.end(), next, packets.end());
	}

	AudioSlice slice;
	slice.packets.reserve(joined.size());
	bool anyHeard = false;
	for (const Joined &place : joined) {
		const EncodedAudioPacket &packet = place.packet;
		if (slice.blocks.empty() || slice.blocks.back() != *place.block) {
			slice.blocks.push_back(*place.block);
		}
		slice.packets.push_back(packet);
		slice.byteSize += packet.data.size();
		if (!packet.preroll) {
			const Nanoseconds end = endTimeOf({.time = packet.time, .samples = packet.samples},
							  (*place.block)->run().format);
			slice.endTime = anyHeard ? std::max(slice.endTime, end) : end;
			anyHeard = true;
		}
	}
	return slice;
}

AudioRead readAudio(std::span<const std::shared_ptr<const AudioBlock>> blocks, Nanoseconds from,
		    Nanoseconds to) noexcept
{
	AudioRead read;
	try {
		read.slice = sliceAudio(blocks, from, to);
	} catch (const std::bad_alloc &) {
		read.unavailable = true;
		read.reason = "out of memory";
	}
	return read;
}

#ifdef TAPELOOP_COUNT_COMPARISONS
size_t audioConfigComparisons() noexcept
{
	return comparisonCount().load(std::memory_order_relaxed);
}
#endif

} // namespace tapeloop
