// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "obs/AirComposition.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/ReplayHotkeys.hpp"
#include "obs/SequencePlayer.hpp"

#include <obs-frontend-api.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace tapeloop::obs {

// Created and destroyed on the UI thread, at module load and unload, after the replay
// source is registered.
class FrontendBridge : private CaptureHost, private TransitionCatalog {
public:
	FrontendBridge();
	~FrontendBridge() override;

	FrontendBridge(const FrontendBridge &) = delete;
	FrontendBridge &operator=(const FrontendBridge &) = delete;
	FrontendBridge(FrontendBridge &&) = delete;
	FrontendBridge &operator=(FrontendBridge &&) = delete;

	CaptureManager &manager() noexcept { return *manager_; }
	SequencePlayer &sequence() noexcept { return *sequence_; }

private:
	bool streamingActive() const override;
	bool recordingActive() const override;
	void requestSave() override;
	std::string recordingFolder() const override;
	std::string sceneCollectionName() const override;
	void buffersStopped() override;
	uint64_t replayPlaying() const override;
	// Keeps no reference to the transition, so that nothing of the scene collection
	// outlives it.
	std::optional<TransitionTemplate> find(const std::string &name) const override;
	std::vector<std::string> names() const override;
	// The frontend API is gone by the time the module unloads, so the callbacks go at
	// the exit event.
	void removeFrontendCallbacks() noexcept;

	static void handleEvent(obs_frontend_event event, void *data) noexcept;
	static void handleSave(obs_data_t *collection, bool saving, void *data) noexcept;
	static void handleTick(void *data, float seconds) noexcept;
	// Does nothing once the bridge is gone.
	void onUiThread(void (*work)(FrontendBridge &)) noexcept;

	std::unique_ptr<CaptureManager> manager_;
	std::unique_ptr<SequencePlayer> sequence_;
	std::unique_ptr<ReplayHotkeys> hotkeys_;
	bool frontendCallbacks_ = true;
	// Graphics thread only.
	float sincePoll_ = 0.0f;
	std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

} // namespace tapeloop::obs
