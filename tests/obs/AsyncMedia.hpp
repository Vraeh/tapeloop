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

// Made with a file that holds this, it has yet to open it.
inline constexpr const char *kUnopenedFile = "unopened";
// Made with a file that holds this, it finds a moment later that it cannot open it.
inline constexpr const char *kBrokenFile = "broken";
// Made with a file that holds this, it has no sound.
inline constexpr const char *kSilentFile = "silent";
// Made with a file that holds this, it counts no frames in it, as obs-ffmpeg's does in one
// with no video track.
inline constexpr const char *kTracklessFile = "trackless";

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
// - Its thread takes a stop in late: when it starts again in the same tick, "media_ended"
//   for the play before comes after "media_started", and ahead of the first frame.
// - It takes some ticks to open its file, on that thread. An update before then frees what
//   the thread reads, whatever it changes, so none may come. A stop before then is taken in
//   only as the file opens, however long that takes, with the same "media_ended" if it has
//   started again since.
// - Its length and its time are zero until the file is open. Its time moves with each frame,
//   or block of sound, as it plays, and else is that of the first.
// - It has silence for sound, a block of it as it starts, or once its file is open, and the
//   rest as time goes by. A play is stamped from the last stop or end, whenever it starts,
//   and on a clock of the media's own, for libobs to match with its own.
// Each frame comes when the test gives it, and so do the ends.
class AsyncMedia {
public:
	struct Size {
		uint32_t width = 64;
		uint32_t height = 36;
	};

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
	bool give(uint32_t color, Size size);
	bool give(uint32_t color) { return give(color, Size{}); }
	// Ends the play. False when it is not playing. With its file still to open, that is how it
	// says that it cannot, which it does not when it was stopped before.
	bool finish();
	// Ends the play as when the file cannot be read any more: from then on it only says that it
	// starts. False when it is not playing.
	bool breakOff();
	// Says that end of the play before, once. False when there is none to say.
	bool finishStopped();
	// From now on does nothing when started, as with a file obs-ffmpeg cannot open.
	void refuse();
	// The thread of obs-ffmpeg's can be done with a single frame before the start is said, which
	// as a rule drops that frame.
	void endBeforeStarted(bool keepsFrame);
	// Its file is not open until open().
	void delayOpening();
	void open();
	// Unless told, it has no length to say, as a file muxed live.
	void setLength(int64_t milliseconds);
	void setFrameTime(int64_t milliseconds);

	// Since it was made, each counted once it was said. The play it may begin with and the
	// stop that ends that one are left out.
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
	int64_t length() const;
	int64_t time() const;
	int64_t frames() const;

private:
	enum class Order { Frame, End, StoppedEnd };

	void play();
	void start();
	void playSound();
	bool carryOut(Order order, uint32_t color, Size size);
	void output(uint32_t color, Size size);
	void run();

	obs_source_t *source_;
	// Updated and read by libobs's calls only, which do not overlap.
	bool restartOnActivate_ = false;
	bool made_ = false;
	int ticks_ = 0;
	std::optional<int> stoppedAtTick_;

	mutable std::mutex mutex_;
	std::condition_variable changed_;
	std::optional<Order> order_;
	uint32_t color_ = 0;
	Size size_;
	bool playing_ = false;
	bool stoppedEnd_ = false;
	bool refusing_ = false;
	bool endsFirst_ = false;
	bool keepsFrame_ = false;
	bool opening_ = false;
	bool failing_ = false;
	bool brokenOff_ = false;
	bool silent_ = false;
	bool trackless_ = false;
	bool unread_ = false;
	int64_t length_ = 0;
	int64_t frameTime_ = 40;
	bool closing_ = false;
	// os_gettime_ns() times: of the last stop, end or the making, and of the first play since.
	uint64_t stoppedAt_;
	uint64_t playedFrom_ = 0;
	// Of sound, in nanoseconds since that play started.
	uint64_t soundGiven_ = 0;
	int starts_ = 0;
	int stops_ = 0;
	std::thread thread_;
};

// In place of registerMediaStandIn().
void registerAsyncMedia();

} // namespace tapeloop::test
