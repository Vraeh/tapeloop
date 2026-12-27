// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Clip.hpp"
#include "core/Gop.hpp"
#include "core/MediaTime.hpp"

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

namespace tapeloop {

// A damaged GOP reads the same every time; an unavailable one may well be read later.
enum class GopFailure { Damaged, Unavailable };

struct GopRead {
	std::shared_ptr<const Gop> gop;
	GopFailure failure = GopFailure::Damaged;
	// For the log, in the source's own memory: valid until its next read. Never null.
	const char *reason = "";

	explicit operator bool() const noexcept { return gop != nullptr; }
};

// The frames are known without reading a GOP, so a long replay on disk is never all in
// memory.
class GopSource {
public:
	GopSource() = default;
	virtual ~GopSource() = default;

	GopSource(const GopSource &) = delete;
	GopSource &operator=(const GopSource &) = delete;
	GopSource(GopSource &&) = delete;
	GopSource &operator=(GopSource &&) = delete;

	virtual size_t gopCount() const noexcept = 0;
	virtual size_t packetCount(size_t gop) const noexcept = 0;
	virtual FrameLocation locate(Nanoseconds t) const noexcept = 0;
	virtual std::vector<Nanoseconds> frameTimes() const = 0;
	virtual GopRead read(size_t gop) noexcept = 0;
	// Whether reading the GOP needs no file. No is always a safe answer.
	virtual bool inMemory(size_t) const noexcept { return false; }
};

class ClipGops final : public GopSource {
public:
	explicit ClipGops(Clip clip) : clip_(std::move(clip)) {}

	size_t gopCount() const noexcept override { return clip_.gops().size(); }
	size_t packetCount(size_t gop) const noexcept override { return clip_.gops()[gop]->packets().size(); }
	FrameLocation locate(Nanoseconds t) const noexcept override { return clip_.locate(t); }
	std::vector<Nanoseconds> frameTimes() const override { return clip_.frameTimes(); }
	GopRead read(size_t gop) noexcept override { return {clip_.gops()[gop]}; }

private:
	Clip clip_;
};

} // namespace tapeloop
