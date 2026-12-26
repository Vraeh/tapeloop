// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/SourceBuffer.hpp"

#include <obs.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>

namespace tapeloop::obs {

// Where an output of kCaptureOutputId delivers. The capture and the output share it, since
// libobs can still call an output its capture had to leave.
struct CaptureTarget {
	// Held while a packet is stored, and to take the buffer away from a running output.
	std::mutex mutex;
	// Null once the output was left; it then drops whatever comes.
	SourceBuffer *buffer = nullptr;
	// Empties the buffer once the encoder has initialized, so a start that fails before
	// keeps what the buffer held.
	bool clearOnStart = false;
	// Set on the encoder's thread when the encoder reports an error or a packet cannot
	// be stored; the output stops itself then.
	std::atomic<bool> failed{false};
	// Set with failed when it was the encoder's error.
	std::atomic<bool> encoderFailed{false};
	// Written before encoderFailed is set, and only to be read once it is.
	std::chrono::steady_clock::time_point encoderFailedAt;
};

// An encoded video output that gives its buffer the encoder's codec configuration on
// start and copies every packet into it. Registered once, at module load.
inline constexpr const char *kCaptureOutputId = "tapeloop_capture";

// What registerCaptureOutput registers, for tests that register it with a stop of their own.
obs_output_info captureOutputInfo();
void registerCaptureOutput();

// Creates an output of kCaptureOutputId writing to target. Null when libobs refuses.
obs_output_t *createCaptureOutput(const char *name, std::shared_ptr<CaptureTarget> target);

// Gives an output that does not stop to libobs, with the caller's references to it, to its
// encoder and to the view the encoder draws from. A packet being stored is waited for, and
// nothing reaches the buffer after that. The view and the encoder go only when libobs
// destroys the output, which it does after the threads that use them have ended.
void leaveCaptureOutput(obs_output_t *output, obs_encoder_t *encoder, obs_view_t *view) noexcept;

} // namespace tapeloop::obs
