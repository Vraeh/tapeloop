// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tapeloop {

struct SequenceEntry {
	// As MomentClip's.
	std::string sourceKey;
	bool shown = true;

	bool operator==(const SequenceEntry &) const = default;
};

// A hidden source keeps its place, so the order survives hiding it for a while.
class ReplaySequence {
public:
	std::span<const SequenceEntry> entries() const noexcept { return entries_; }
	// A key listed twice keeps its first place and flag; an empty key is left out.
	void setEntries(std::vector<SequenceEntry> entries);
	std::optional<size_t> indexOf(std::string_view sourceKey) const noexcept;
	// The entry ends up at index `to`.
	bool move(size_t from, size_t to) noexcept;
	bool setShown(std::string_view sourceKey, bool shown) noexcept;
	// `available` is sorted.
	std::optional<size_t> nextShown(size_t from, std::span<const std::string> available) const noexcept;

private:
	std::vector<SequenceEntry> entries_;
	// Indexes into entries_ in key order, so that looking up each source of a replay
	// takes no pass over the list.
	std::vector<size_t> byKey_;
};

} // namespace tapeloop
