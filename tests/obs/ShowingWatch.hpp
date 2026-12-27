// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.h>

#include <utility>
#include <vector>

namespace tapeloop::test {

// Counts how often one of these sources is not shown as an item is added to or taken out of
// a scene. libobs tells a source that it is hidden, and then shown, only if a frame starts
// between the two, so its own signals miss most of the times it could happen. Takes sources
// that are shown and outlive it, as the scene does.
class ShowingWatch {
public:
	ShowingWatch(obs_source_t *scene, std::vector<obs_source_t *> sources)
		: handler_(obs_source_get_signal_handler(scene)),
		  sources_(std::move(sources))
	{
		signal_handler_connect(handler_, "item_add", look, this);
		signal_handler_connect(handler_, "item_remove", look, this);
	}
	~ShowingWatch()
	{
		signal_handler_disconnect(handler_, "item_add", look, this);
		signal_handler_disconnect(handler_, "item_remove", look, this);
	}

	ShowingWatch(const ShowingWatch &) = delete;
	ShowingWatch &operator=(const ShowingWatch &) = delete;
	ShowingWatch(ShowingWatch &&) = delete;
	ShowingWatch &operator=(ShowingWatch &&) = delete;

	int gaps() const noexcept { return gaps_; }

private:
	static void look(void *data, calldata_t *) noexcept
	{
		auto &self = *static_cast<ShowingWatch *>(data);
		for (obs_source_t *source : self.sources_) {
			self.gaps_ += obs_source_showing(source) ? 0 : 1;
		}
	}

	signal_handler_t *handler_;
	std::vector<obs_source_t *> sources_;
	int gaps_ = 0;
};

} // namespace tapeloop::test
