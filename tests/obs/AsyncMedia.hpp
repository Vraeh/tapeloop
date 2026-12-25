// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.h>

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>

namespace tapeloop::test {

// Stands in for OBS's media source as registerMediaStandIn()'s does, under the same id, with
// the video of obs-ffmpeg's: asynchronous, so a frame shows once a tick took it in, and
// output from a thread of the source's own. For a file it plays once and neither closes nor
// clears, which is how Tapeloop asks for it:
// - It starts when made or given another file, unless "restart_on_activate" is set, which it
//   is by default; then it starts when it goes active, and stops playing when it goes
//   inactive.
// - A restart starts it only while it is showing. Starting drops the picture it had and
//   then says "media_started", with no frame yet.
// - It keeps its last frame at its end, and drops it when stopped.
// - It takes some ticks to open its file, on that thread. An update before then frees what
//   the thread reads, whatever it changes, so none may come.
// Each frame comes when the test gives it, and so does the end.
class AsyncMedia {
public:
	explicit AsyncMedia(obs_source_t *source);
	~AsyncMedia();

	AsyncMedia(const AsyncMedia &) = delete;
	AsyncMedia &operator=(const AsyncMedia &) = delete;
	AsyncMedia(AsyncMedia &&) = delete;
	AsyncMedia &operator=(AsyncMedia &&) = delete;

	// The one behind a source made with the id, which it lives as long as.
	static AsyncMedia &of(obs_source_t *source);

	// Outputs a frame of one color, 0xAABBGGRR, and returns once libobs has it. False,
	// with nothing output, when it is not playing.
	bool give(uint32_t color);
	// Ends the play. False when it is not playing.
	bool finish();
	// From now on does nothing when started, as with a file obs-ffmpeg cannot open.
	void refuse();

	// Since it was made, without the play it may begin with and the stop that ends that one.
	int starts() const;
	int stops() const;
	bool playing() const;
	// The updates that came to any of them before it had opened, since registerAsyncMedia().
	static int earlyUpdates();

	// What libobs asks of it.
	void update(obs_data_t *settings);
	void activate();
	void deactivate();
	void restart();
	void stop();
	void tick();

private:
	struct Order {
		std::optional<uint32_t> color;
	};

	void play();
	void start();
	bool carryOut(Order order);
	void run();

	obs_source_t *source_;
	// Updated and read by libobs's calls only, which do not overlap.
	bool restartOnActivate_ = false;
	bool made_ = false;
	int ticks_ = 0;

	mutable std::mutex mutex_;
	std::condition_variable changed_;
	std::optional<Order> order_;
	bool playing_ = false;
	bool refusing_ = false;
	bool closing_ = false;
	int starts_ = 0;
	int stops_ = 0;
	std::thread thread_;
};

// In place of registerMediaStandIn().
void registerAsyncMedia();

} // namespace tapeloop::test
