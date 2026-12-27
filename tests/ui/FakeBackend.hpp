// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "FakeOverlayView.hpp"
#include "FakeSurface.hpp"

#include "core/ReplayLibrary.hpp"
#include "ui/DockBackend.hpp"

#include <QPointer>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace tapeloop::test {

// Holds what the dock shows and records what it changes.
class FakeBackend : public tapeloop::ui::DockBackend {
public:
	std::vector<tapeloop::ui::DockSource> shown;
	BufferSettings current;
	// Moved on to stand for another scene collection.
	uint64_t collection = 0;
	uint64_t collections = 0;
	mutable int settingsReads = 0;
	std::vector<std::string> transitionNames;
	bool isRunning = false;
	bool manualEnabled = true;
	int toggles = 0;
	tapeloop::ui::DockPlayer playerState;
	std::vector<std::pair<tapeloop::ui::PlayerControl, bool>> controls;
	std::vector<tapeloop::Nanoseconds> seeks;
	int settingsChanges = 0;
	uint64_t captures = 0;
	uint64_t picked = 0;
	int picks = 0;
	std::vector<tapeloop::ui::DockReplay> captured;
	// The broadcast the next capture belongs to.
	std::string capturing;
	std::vector<std::string> tags;
	uint64_t memory = uint64_t{16} << 30;
	uint64_t needed = 0;
	uint64_t overlayBytes = 0;
	uint64_t budget = uint64_t{4} << 30;
	bool dropped = false;
	bool replayTakes = false;
	tapeloop::DecodedCacheBounds cacheBounds{128, 2048};
	std::vector<tapeloop::ui::EncoderChoice> choices = {{"obs_nvenc_hevc_tex", "NVIDIA NVENC HEVC"},
							    {"obs_x264", "x264"}};
	bool mp4 = true;
	// Whether there is a player, and what the surfaces handed out were asked.
	bool picture = true;
	SurfaceLog surface;
	// What the dock asked to export, and what it is shown of the exports.
	std::vector<std::pair<uint64_t, ExportFormat>> exported;
	std::vector<tapeloop::ui::DockExport> exportList;
	// The rows of the sources the dock asked to move, and of the ones whose places they take.
	std::vector<std::pair<size_t, size_t>> moves;
	tapeloop::AirRefusal refusal = tapeloop::AirRefusal::None;
	std::string introMissing;
	std::string outroMissing;
	std::string introUnplayable;
	std::string outroUnplayable;
	std::vector<std::string> logged;
	std::vector<OverlayScene> sceneList;
	// The scenes a replay view shows in.
	std::vector<std::string> sceneViews;
	std::string sceneMissing;
	std::string sceneWithout;
	std::vector<tapeloop::ui::OverlaySource> overlayList;
	CanvasSize canvasSize;
	// The sources whose properties the dock asked to open.
	std::vector<std::string> propertiesOpened;
	// Whether the overlay editor gets a live picture, and the last one it got.
	bool overlayViews = true;
	QPointer<FakeOverlayView> overlayView;

	std::vector<tapeloop::ui::DockSource> sources() const override
	{
		std::vector<tapeloop::ui::DockSource> sources = shown;
		for (auto &source : sources) {
			const auto found = current.sources.find(source.uuid);
			source.selected = found != current.sources.end() && found->second.selected;
		}
		return sources;
	}

	bool setShown(const std::string &uuid, bool flag) override
	{
		for (auto &source : shown) {
			if (source.uuid == uuid) {
				source.shown = flag;
				return true;
			}
		}
		return false;
	}

	bool moveSource(const std::string &uuid, const std::string &target) override
	{
		const auto indexOf = [&](const std::string &key) {
			return static_cast<size_t>(
				std::find_if(shown.begin(), shown.end(),
					     [&](const auto &source) { return source.uuid == key; }) -
				shown.begin());
		};
		const size_t from = indexOf(uuid);
		const size_t to = indexOf(target);
		if (from >= shown.size() || to >= shown.size()) {
			return false;
		}
		const auto first = shown.begin();
		if (from < to) {
			std::rotate(first + static_cast<ptrdiff_t>(from), first + static_cast<ptrdiff_t>(from) + 1,
				    first + static_cast<ptrdiff_t>(to) + 1);
		} else {
			std::rotate(first + static_cast<ptrdiff_t>(to), first + static_cast<ptrdiff_t>(from),
				    first + static_cast<ptrdiff_t>(from) + 1);
		}
		moves.emplace_back(from, to);
		return true;
	}

	BufferSettings settings() const override
	{
		++settingsReads;
		return current;
	}

	void setSettings(const BufferSettings &settings) override
	{
		current = settings;
		++settingsChanges;
	}

	uint64_t collectionId() const override { return collection; }

	uint64_t collectionsOpened() const override { return collections; }

	std::vector<tapeloop::ui::EncoderChoice> encoderChoices() const override { return choices; }
	std::vector<std::string> transitions() const override { return transitionNames; }

	bool running() const override { return isRunning; }
	bool manualControlEnabled() const override { return manualEnabled; }

	uint64_t captureReplay() override
	{
		const uint64_t id = ++captures;
		tapeloop::ui::DockReplay replay;
		replay.id = id;
		replay.capturedAt = std::chrono::system_clock::now();
		replay.sources = 2;
		replay.broadcast = capturing;
		captured.insert(captured.begin(), replay);
		picked = id;
		return id;
	}
	std::vector<tapeloop::ui::DockReplay> replays(const std::string &tag = {}) const override
	{
		std::vector<tapeloop::ui::DockReplay> listed;
		for (const auto &replay : captured) {
			if (tag.empty() ||
			    std::find(replay.tags.begin(), replay.tags.end(), tag) != replay.tags.end()) {
				listed.push_back(replay);
			}
		}
		return listed;
	}
	std::vector<std::string> replayTags() const override { return tags; }
	uint64_t physicalMemory() const override { return memory; }
	uint64_t memoryNeeded() const override { return needed; }
	uint64_t memoryBudget() const override { return budget; }
	uint64_t overlayVideoMemory() const override { return overlayBytes; }
	bool writesDropped() const override { return dropped; }
	bool replayTakesMemory() const override { return replayTakes; }
	tapeloop::DecodedCacheBounds decodedCacheBounds() const override { return cacheBounds; }
	bool tagReplay(uint64_t id, const std::string &tag) override
	{
		// A name the library refuses, as the real backend's library would.
		if (!tapeloop::ReplayLibrary().createTag(tag)) {
			return false;
		}
		for (auto &replay : captured) {
			if (replay.id == id &&
			    std::find(replay.tags.begin(), replay.tags.end(), tag) == replay.tags.end()) {
				replay.tags.push_back(tag);
				if (std::find(tags.begin(), tags.end(), tag) == tags.end()) {
					tags.push_back(tag);
				}
				return true;
			}
		}
		return false;
	}
	bool untagReplay(uint64_t id, const std::string &tag) override
	{
		for (auto &replay : captured) {
			const auto carried = std::find(replay.tags.begin(), replay.tags.end(), tag);
			if (replay.id == id && carried != replay.tags.end()) {
				replay.tags.erase(carried);
				return true;
			}
		}
		return false;
	}
	bool deleteTag(const std::string &tag) override
	{
		const auto known = std::find(tags.begin(), tags.end(), tag);
		if (known == tags.end()) {
			return false;
		}
		tags.erase(known);
		for (auto &replay : captured) {
			replay.tags.erase(std::remove(replay.tags.begin(), replay.tags.end(), tag), replay.tags.end());
		}
		return true;
	}
	uint64_t currentReplay() const override { return picked; }
	uint64_t lastCapture() const override { return captures; }
	// As the library does, a damaged replay is never picked.
	bool canExport(ExportFormat format) const override { return format == ExportFormat::Replay || mp4; }
	bool exportReplay(uint64_t id, ExportFormat format) override
	{
		exported.emplace_back(id, format);
		return true;
	}
	std::vector<tapeloop::ui::DockExport> exports() const override { return exportList; }
	tapeloop::AirRefusal airRefusal() const override { return refusal; }
	std::string missingIntro() const override { return introMissing; }
	std::string missingOutro() const override { return outroMissing; }
	std::string unplayableIntro() const override { return introUnplayable; }
	std::string unplayableOutro() const override { return outroUnplayable; }
	std::vector<OverlayScene> scenes() const override { return sceneList; }
	bool sceneShowsReplay(const std::string &uuid) const override
	{
		return std::find(sceneViews.begin(), sceneViews.end(), uuid) != sceneViews.end();
	}
	std::string missingScene() const override { return sceneMissing; }
	std::string sceneWithoutReplay() const override { return sceneWithout; }
	std::vector<tapeloop::ui::OverlaySource> overlaySources() const override { return overlayList; }
	CanvasSize canvas() const override { return canvasSize; }
	bool openProperties(const std::string &uuid) override
	{
		propertiesOpened.push_back(uuid);
		return std::any_of(overlayList.begin(), overlayList.end(),
				   [&](const tapeloop::ui::OverlaySource &source) { return source.uuid == uuid; });
	}
	tapeloop::ui::OverlayView *createOverlayView(QWidget *parent) override
	{
		if (!overlayViews) {
			return nullptr;
		}
		auto *view = new FakeOverlayView(parent);
		overlayView = view;
		return view;
	}
	void pickReplay(uint64_t id) override
	{
		++picks;
		for (const auto &replay : captured) {
			if (replay.id == id && replay.state == tapeloop::ReplayState::Damaged) {
				return;
			}
		}
		picked = id;
	}

	std::unique_ptr<tapeloop::ui::PictureSurface> pictureSurface() override
	{
		if (!picture) {
			return nullptr;
		}
		return std::make_unique<FakeSurface>(surface);
	}
	tapeloop::ui::DockPlayer player() const override { return playerState; }
	void controlPlayer(tapeloop::ui::PlayerControl control, bool pressed) override
	{
		controls.emplace_back(control, pressed);
	}
	void seekPlayer(tapeloop::Nanoseconds position, uint64_t clip) override
	{
		if (clip == playerState.clip) {
			seeks.push_back(position);
		}
	}
	void log(const std::string &message) override { logged.push_back(message); }
	bool toggleRunning() override
	{
		if (!manualEnabled) {
			return false;
		}
		isRunning = !isRunning;
		++toggles;
		return true;
	}
};

} // namespace tapeloop::test
