// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/BroadcastGroups.hpp"

#include <cstdint>
#include <functional>
#include <numeric>
#include <unordered_map>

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

struct SameName {
	bool operator()(std::string_view a, std::string_view b) const noexcept
	{
		countComparison();
		return a == b;
	}
};

struct Ranked {
	const Replay *replay = nullptr;
	size_t rank = 0;
};

} // namespace

std::vector<const Replay *> replaysByBroadcast(const ReplayLibrary &library, std::string_view tag)
{
	const std::vector<uint64_t> ids = library.list(tag);
	// The list is newest first, so a broadcast's first replay in it is its newest, and
	// broadcasts rank in the order they first appear.
	std::unordered_map<std::string_view, size_t, std::hash<std::string_view>, SameName> ranks;
	std::vector<size_t> places;
	std::vector<Ranked> ranked;
	ranked.reserve(ids.size());
	for (const uint64_t id : ids) {
		const Replay *replay = library.find(id);
		const auto [found, added] = ranks.try_emplace(replay->broadcast, places.size());
		if (added) {
			places.push_back(0);
		}
		++places[found->second];
		ranked.push_back({replay, found->second});
	}
	// From how many replays each broadcast has to where its next one goes.
	std::exclusive_scan(places.begin(), places.end(), places.begin(), size_t{0});
	std::vector<const Replay *> grouped(ranked.size());
	for (const Ranked &entry : ranked) {
		grouped[places[entry.rank]++] = entry.replay;
	}
	return grouped;
}

#ifdef TAPELOOP_COUNT_COMPARISONS
size_t broadcastComparisons() noexcept
{
	return comparisonCount().load(std::memory_order_relaxed);
}
#endif

} // namespace tapeloop
