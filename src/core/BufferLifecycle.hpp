// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

namespace tapeloop {

// With startWithOutputs the buffers run while either output is active, and the manual
// start and stop is refused meanwhile.
class BufferLifecycle {
public:
	explicit BufferLifecycle(bool startWithOutputs = true) noexcept : startWithOutputs_(startWithOutputs) {}

	bool running() const noexcept { return running_; }
	bool startWithOutputs() const noexcept { return startWithOutputs_; }
	bool streaming() const noexcept { return streaming_; }
	bool recording() const noexcept { return recording_; }
	bool manualControlEnabled() const noexcept { return !startWithOutputs_ || !outputActive(); }

	void setStartWithOutputs(bool on) noexcept;
	// For another scene collection.
	void reset(bool startWithOutputs, bool streaming, bool recording) noexcept;
	void setStreaming(bool active) noexcept;
	void setRecording(bool active) noexcept;

	bool manualStart() noexcept;
	bool manualStop() noexcept;

private:
	bool outputActive() const noexcept { return streaming_ || recording_; }
	void followOutputs() noexcept;

	bool startWithOutputs_;
	bool streaming_ = false;
	bool recording_ = false;
	bool running_ = false;
};

} // namespace tapeloop
