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
#include <vector>

namespace tapeloop::obs {

struct CaptureSettings {
	ReplayResolution resolution;
	EncoderPreferences encoderPreferences;
	Nanoseconds bufferLength = std::chrono::seconds(60);
	// Best first. Empty means the ones the encoder policy picks from every registered
	// encoder.
	std::vector<EncoderInfo> candidates;
	// Asked right before the view is created, outside the graphics context; false
	// refuses the start. It does not throw.
	std::function<bool(const ViewPlan &)> admitView;
};

// Waiting: the capture's view shows a source that has no size yet. Failed also stands for
// an encoder that never stopped, until the next start.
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
	// The encoder reported an error, rather than a packet that could not be stored or
	// an encoder that did not stop.
	bool encoderFailed = false;
	std::string encoderId;
	// Texture while no encoder runs.
	EncoderPath encoderPath = EncoderPath::Texture;
	ReadbackReason readbackReason = ReadbackReason::None;
	// The encoder running is the one the user chose.
	bool chosenEncoder = false;
	// The user's choice could not start, or OBS does not offer it, so another one
	// runs.
	bool choiceSkipped = false;
	FrameSize outputSize;
	SourceBufferStats buffer;
	Nanoseconds bufferedDuration{0};
};

// Every call runs on the UI thread or a test thread, never inside a render callback or
// with the graphics context entered.
class SourceCapture {
public:
	SourceCapture() = default;
	~SourceCapture();

	SourceCapture(const SourceCapture &) = delete;
	SourceCapture &operator=(const SourceCapture &) = delete;
	SourceCapture(SourceCapture &&) = delete;
	SourceCapture &operator=(SourceCapture &&) = delete;

	// source needs no reference beyond the call. A kept buffer sees the restart as a
	// discontinuity, but a new length or frame rate needs a new one. A source without
	// a size stays shown on the capture's view (see hold), waiting; a later start
	// uses that view, as after ViewRefused. Any other failure leaves the capture
	// stopped, and one before an encoder has initialized leaves the buffer as it was.
	// With the graphics context entered nothing starts, and it gives InsideGraphics.
	StartResult start(obs_source_t *source, const CaptureSettings &settings, bool keepBuffer = false);

	static bool tooLarge(FrameSize size) noexcept;

	// Shows the source on the capture's view without encoding it. Display, window and
	// game captures have no size until something shows them, so this is what lets
	// them get one. Does nothing while running; stop() lets go of the source.
	void hold(obs_source_t *source);

	static constexpr std::chrono::milliseconds kStopTimeout = std::chrono::seconds(5);

	// An encoder that has not stopped after kStopTimeout may never do so, so the
	// capture leaves it, its output and its view to libobs for good and says Failed
	// until it starts again, which it can at once. The buffer keeps its content
	// either way.
	void stop();
	// For tests; reaches every capture.
	static void setStopTimeout(std::chrono::milliseconds timeout) noexcept { stopTimeout_ = timeout; }

	// Running, or failed and still to be stopped.
	bool active() const noexcept { return output_ != nullptr; }
	bool waiting() const noexcept { return view_ && !output_; }

	// False when the source no longer has the size the capture started with; the view
	// does not follow it until a restart.
	bool sourceSizeMatches() const;

	// For the buffer's whole length at the bitrate of the encoder running; zero while
	// none runs. The buffers share the memory budget by these.
	size_t byteNeed() const noexcept { return byteNeed_; }
	// Never more than the buffer's need.
	void limitBytes(size_t bytes);
	// A buffer kept through a restart needs what the encoder before wrote until its
	// whole length has passed.
	void settleByteNeed(Nanoseconds now) noexcept;
	// As start() works it out for the first encoder it tries; zero when nothing could
	// capture the source. A source with no picture yet, as a camera not shown since
	// OBS started, is taken at the size of the canvas.
	static size_t estimateByteNeed(obs_source_t *source, const CaptureSettings &settings);
	CaptureStats stats() const;

	// Null before the first start. The object only changes at a start that needs a
	// new buffer.
	const SourceBuffer *buffer() const noexcept { return buffer_.get(); }
	// The newest of the buffer is older than its window. While a capture runs, that
	// is an encoder that sends no keyframes, or nothing.
	bool bufferOutOfWindow(Nanoseconds now) const;
	// For a buffer that gets no keyframes to evict at. From one that gets them it
	// would take a GOP the window still needs.
	void expireBuffer(Nanoseconds now);

private:
	void leaveEncoder();
	void tearDown();

	static inline std::chrono::milliseconds stopTimeout_ = kStopTimeout;

	std::unique_ptr<SourceBuffer> buffer_;
	SourceBufferConfig bufferConfig_;
	// Null without an output.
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
	size_t byteNeed_ = 0;
	size_t encoderNeed_ = 0;
	Nanoseconds keptNeedUntil_{0};
	bool chosenEncoder_ = false;
	bool choiceSkipped_ = false;
	// The last encoder never stopped.
	bool encoderLeft_ = false;
};

} // namespace tapeloop::obs
