// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "obs/CaptureManager.hpp"
#include "obs/SequencePlayer.hpp"
#include "ui/DockBackend.hpp"

namespace tapeloop::obs {

// The dock's view of the capture manager and the sequence player: the video inputs of the
// scene collection with their selection and capture state, and the sources of the current
// replay that OBS does not have, in the order of the sequence and then, for those it does
// not list yet, by name regardless of case. Every edit of the list is saved with the
// settings, which leave out what OBS does not have: a missing source's place and Shown last
// until OBS closes or the scene collection changes. Without a sequence player every source
// is shown, they stay sorted by name and neither changes, and no missing source is listed.
class ManagerDockBackend : public ui::DockBackend {
public:
	explicit ManagerDockBackend(CaptureManager &manager, SequencePlayer *sequence = nullptr)
		: manager_(manager),
		  sequence_(sequence)
	{
	}

	std::vector<ui::DockSource> sources() const override;
	bool setShown(const std::string &uuid, bool shown) override;
	bool moveSource(const std::string &uuid, const std::string &target) override;
	BufferSettings settings() const override { return manager_.settings(); }
	void setSettings(const BufferSettings &settings) override;
	uint64_t collectionsOpened() const override { return manager_.collectionsOpened(); }
	std::vector<ui::EncoderChoice> encoderChoices() const override;
	std::vector<std::string> transitions() const override;
	std::vector<ui::AudioSourceChoice> audioSources() const override;
	bool replayAudioSupported() const override { return kReplayAudioSupported; }
	bool noReplayAudioReceived() const override { return manager_.noReplayAudioReceived(); }
	ui::DockReplayAudio replayAudio() const override;

	bool running() const override { return manager_.running(); }
	bool manualControlEnabled() const override { return manager_.manualControlEnabled(); }
	bool toggleRunning() override { return manager_.running() ? manager_.manualStop() : manager_.manualStart(); }
	// The cue follows the replay captured or picked.
	uint64_t captureReplay() override;
	std::vector<ui::DockReplay> replays(const std::string &tag = {}) const override;
	std::vector<std::string> replayTags() const override;
	uint64_t physicalMemory() const override { return manager_.physicalMemory(); }
	uint64_t memoryNeeded() const override { return manager_.memoryNeeded(); }
	uint64_t memoryBudget() const override { return manager_.memoryBudget(); }
	bool writesDropped() const override { return manager_.writesDropped(); }
	bool replayTakesMemory() const override { return manager_.playbackBytes() > 0; }
	DecodedCacheBounds decodedCacheBounds() const override;
	bool tagReplay(uint64_t id, const std::string &tag) override { return manager_.tagReplay(id, tag); }
	bool untagReplay(uint64_t id, const std::string &tag) override { return manager_.untagReplay(id, tag); }
	bool deleteTag(const std::string &tag) override { return manager_.deleteReplayTag(tag); }
	uint64_t currentReplay() const override { return manager_.library().current(); }
	uint64_t lastCapture() const override { return manager_.library().lastCaptured(); }
	void pickReplay(uint64_t id) override;
	void putOnAir() override;
	void putOnAirWithAudio() override;
	void takeOffAir() override;
	AirRefusal airRefusal() const override { return sequence_ ? sequence_->airRefusal() : AirRefusal::None; }
	AirSilence airSilence() const override { return sequence_ ? sequence_->airSilence() : AirSilence::None; }
	AirAudioMode nextAirAudio() const override;
	void chooseNextAirAudio(AirAudioMode mode) override;
	std::string missingIntro() const override
	{
		return sequence_ ? sequence_->air().missingIntro() : std::string();
	}
	std::string missingOutro() const override
	{
		return sequence_ ? sequence_->air().missingOutro() : std::string();
	}
	std::string unplayableIntro() const override
	{
		return sequence_ ? sequence_->air().unplayableIntro() : std::string();
	}
	std::string unplayableOutro() const override
	{
		return sequence_ ? sequence_->air().unplayableOutro() : std::string();
	}
	std::vector<ui::DockMutedSource> mutedForReplay() const override;
	void leaveMuted(const std::string &uuid, bool leave) override;
	bool canExport(ExportFormat format) const override { return manager_.canExport(format); }
	bool exportReplay(uint64_t id, ExportFormat format) override { return manager_.exportReplay(id, format); }
	std::vector<ui::DockExport> exports() const override;
	std::unique_ptr<ui::PictureSurface> pictureSurface() override;
	ui::DockPlayer player() const override;
	void controlPlayer(ui::PlayerControl control, bool pressed) override;
	void seekPlayer(Nanoseconds position, uint64_t clip) override;
	void log(const std::string &message) override;

private:
	// Adds the listed sources the sequence does not have yet after its own, in the order
	// listed, which is where sources() puts them.
	void enlist(const std::vector<ui::DockSource> &listed);
	// Hands the sequence's list to the manager, which saves it with the settings.
	void keepSequence();

	CaptureManager &manager_;
	SequencePlayer *sequence_;
};

} // namespace tapeloop::obs
