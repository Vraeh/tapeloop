// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/EncoderPolicy.hpp"
#include "core/ReplaySize.hpp"
#include "core/SourceBuffer.hpp"
#include "obs/CaptureOutput.hpp"
#include "obs/ViewRehearsal.hpp"

#include <obs.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace tapeloop::obs {

struct CaptureSettings {
	ReplayResolution resolution;
	EncoderPreferences encoderPreferences;
	Nanoseconds bufferLength = std::chrono::seconds(60);
	// The encoder candidates to try, best first. Empty means the ones the encoder policy
	// picks from every registered encoder.
	std::vector<EncoderInfo> candidates;
	// Asked right before the view is created, outside the graphics context; false refuses
	// the start. It does not throw. Empty has every view tried.
	std::function<bool(const ViewPlan &)> admitView;
};

// Waiting: the capture's view shows a source that has no size yet. Failed also stands for
// an encoder that never stopped, from the stop that gave up on it to the next start.
enum class CaptureState { Stopped, Waiting, Running, Failed };

// Error stands for running out of memory.
enum class StartResult {
	Started,
	AlreadyRunning,
	NoSourceSize,
	InsideGraphics,
	SourceTooLarge,
	NoOutputSize,
	ViewRefused,
	ViewFailed,
	NoEncoder,
	Error,
};

struct CaptureStats {
	CaptureState state = CaptureState::Stopped;
	// Failed because the encoder reported an error, not because a packet could not be
	// stored or the encoder did not stop.
	bool encoderFailed = false;
	std::string encoderId;
	// Of the encoder running; Texture while none is.
	EncoderPath encoderPath = EncoderPath::Texture;
	ReadbackReason readbackReason = ReadbackReason::None;
	// The encoder running is the one the user chose.
	bool chosenEncoder = false;
	// The user chose an encoder that could not start, or that OBS does not offer, so
	// another one runs.
	bool choiceSkipped = false;
	FrameSize outputSize;
	SourceBufferStats buffer;
	// From the oldest frame held to the newest.
	Nanoseconds bufferedDuration{0};
};

// An encoder that a capture gave up on and left to libobs.
struct LeftEncoder {
	OBSWeakOutputAutoRelease output;
	// Only for one that took raw frames: after a failure one that took textures stays active
	// for good, its output ended or not.
	OBSWeakEncoderAutoRelease encoder;

	// False for one that ended late after all. One that failed first can still have its session
	// on the graphics card then, until libobs destroys the output.
	bool active() const noexcept;
};

// One source rendered on its own view, encoded and kept in a SourceBuffer. Every call
// runs on the UI thread or a test thread, never inside a render callback or with the
// graphics context entered; nothing here throws into libobs.
class SourceCapture {
public:
	SourceCapture() = default;
	~SourceCapture();

	SourceCapture(const SourceCapture &) = delete;
	SourceCapture &operator=(const SourceCapture &) = delete;
	SourceCapture(SourceCapture &&) = delete;
	SourceCapture &operator=(SourceCapture &&) = delete;

	// Starts encoding source, which needs no reference beyond the call. The buffer is
	// emptied once the encoder has started unless keepBuffer is set; a kept buffer takes
	// the new byte budget and sees the restart as a discontinuity. A new length or frame
	// rate needs a new buffer, kept or not. Logs why when it does not start. A source
	// without a size stays shown on the capture's view (see hold), waiting, and gives
	// NoSourceSize; a later start uses that view. So does one that admitView refused,
	// which gives ViewRefused. Any other failure leaves the capture stopped, and one before
	// an encoder has initialized leaves the buffer as it was. With the graphics context
	// entered nothing starts and nothing is let go of, and it gives InsideGraphics; a later
	// start outside them works.
	StartResult start(obs_source_t *source, const CaptureSettings &settings, bool keepBuffer = false);

	// Whether a source of this size gives SourceTooLarge.
	static bool tooLarge(FrameSize size) noexcept;

	// Shows the source on the capture's view, without encoding. Display, window and game
	// captures have no size until something shows them, so this is what lets them get
	// one. Does nothing while running; stop() lets go of the source.
	void hold(obs_source_t *source);

	// How long a stop waits for an encoder.
	static constexpr std::chrono::milliseconds kStopTimeout = std::chrono::seconds(5);
	// The same for one that failed on textures: libobs ends its output within milliseconds or
	// never does, so more would only hold OBS up.
	static constexpr std::chrono::milliseconds kFailedTextureStopTimeout = std::chrono::milliseconds(250);
	// How long after its failure the view of such an encoder stays, even with the output ended:
	// only then does the thread that encoded use the view's mix for the last time, and libobs
	// gives nothing to wait for.
	static constexpr std::chrono::milliseconds kFailedTextureViewTime = std::chrono::milliseconds(100);

	// Stops encoding and tears the view down. An encoder that has not stopped by then may
	// never do so, so the capture lets go of the source, leaves the encoder, its output and
	// its view to libobs for good and says Failed until it starts again, which it can at
	// once. The buffer keeps its content either way.
	void stop();
	// The halves of stop(), for captures that stop together: each is asked first, and then
	// they all share one wait. Nothing else is called on a capture between the two.
	void askToStop();
	struct StopDeadlines {
		std::chrono::steady_clock::time_point failedTextures;
		std::chrono::steady_clock::time_point others;
	};
	void finishStop(const StopDeadlines &deadlines);
	// When a wait for encoders that starts now is over.
	static StopDeadlines stopDeadlines() noexcept;
	// Changes kStopTimeout in every capture, for tests.
	static void setStopTimeout(std::chrono::milliseconds timeout) noexcept { stopTimeout_ = timeout; }

	// Running, or failed and still to be stopped.
	bool active() const noexcept { return output_ != nullptr; }
	bool waiting() const noexcept { return view_ && !output_; }
	// Whether libobs gives the encoder running its frames through memory, which the path in
	// stats() does not always tell: a texture encoder that cannot open can hand over to the
	// one without textures.
	bool takesRawFrames() const noexcept { return rawFrames_; }
	// Gives out the encoder that a stop left, once.
	LeftEncoder takeLeftEncoder() noexcept { return std::move(left_); }

	// False when the source no longer has the size the capture started with; the view
	// does not follow it until a restart.
	bool sourceSizeMatches() const;

	// The bytes the buffer would hold over its whole length at the bitrate of the encoder
	// running; zero while none runs. The buffers share the memory budget by these.
	size_t byteNeed() const noexcept { return byteNeed_; }
	// Has the buffer hold no more than this, nor more than its need.
	void limitBytes(size_t bytes);
	// A buffer kept through a restart needs what the encoder before wrote until its whole
	// length has passed, and from then on what the encoder running writes.
	void settleByteNeed(Nanoseconds now) noexcept;
	// What a buffer started now with these settings would need, as start() works it out
	// for the first encoder it tries; zero when nothing could capture the source. A source
	// with no picture yet, as a camera not shown since OBS started, is taken at the size of
	// the canvas.
	static size_t estimateByteNeed(obs_source_t *source, const CaptureSettings &settings);
	CaptureStats stats() const;

	// Null before the first start. The object only changes at a start that needs a new
	// buffer.
	const SourceBuffer *buffer() const noexcept { return buffer_.get(); }
	// Whether the buffer holds something and the newest of it is older than its window back
	// from now. While a capture runs, that is an encoder that sends no keyframes, or nothing.
	bool bufferOutOfWindow(Nanoseconds now) const;
	// Lets the buffer go of what ends before its window back from now; for a buffer that
	// gets no keyframes to evict at, as its capture is not running or it is out of its
	// window. From one that gets them it would take a GOP the window still needs.
	void expireBuffer(Nanoseconds now);

private:
	void leaveEncoder();
	void tearDown();

	static inline std::chrono::milliseconds stopTimeout_ = kStopTimeout;

	std::unique_ptr<SourceBuffer> buffer_;
	SourceBufferConfig bufferConfig_;
	// Of the output, so null without one.
	std::shared_ptr<CaptureTarget> target_;
	// The view's reference goes when the source is removed.
	OBSWeakSourceAutoRelease source_;
	FrameSize sourceSize_;
	FrameSize outputSize_;
	obs_view_t *view_ = nullptr;
	obs_encoder_t *encoder_ = nullptr;
	obs_output_t *output_ = nullptr;
	std::string encoderId_;
	EncoderPath encoderPath_ = EncoderPath::Texture;
	ReadbackReason readbackReason_ = ReadbackReason::None;
	bool rawFrames_ = false;
	size_t byteNeed_ = 0;
	size_t encoderNeed_ = 0;
	Nanoseconds keptNeedUntil_{0};
	bool chosenEncoder_ = false;
	bool choiceSkipped_ = false;
	// The last encoder never stopped.
	bool encoderLeft_ = false;
	LeftEncoder left_;
};

} // namespace tapeloop::obs
