// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/Composition.hpp"

#include "obs/OverlayOpacity.hpp"
#include "obs/SourceLookup.hpp"

#include <obs.hpp>
#include <util/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <new>
#include <utility>

namespace tapeloop::obs {
namespace {

constexpr const char *kSceneName = "Tapeloop composition";

struct Layer {
	const OverlayItem *item = nullptr;
	obs_source_t *source = nullptr;
};

// Keeps the items taken out of a scene until its locks are gone, so it must outlive the
// walk or update that takes them out. Letting go of the last reference to an item that OBS
// draws through a texture waits for the graphics thread, which may itself be waiting for
// the scene's lock.
class RemovedItems {
public:
	RemovedItems() = default;
	~RemovedItems()
	{
		for (size_t i = 0; i < count_; ++i) {
			obs_sceneitem_release(items_[i]);
		}
	}

	RemovedItems(const RemovedItems &) = delete;
	RemovedItems &operator=(const RemovedItems &) = delete;
	RemovedItems(RemovedItems &&) = delete;
	RemovedItems &operator=(RemovedItems &&) = delete;

	// Without room for it, the item stays in the scene. False then.
	bool remove(obs_sceneitem_t *item) noexcept
	{
		if (count_ == items_.size()) {
			return false;
		}
		obs_sceneitem_addref(item);
		items_[count_++] = item;
		obs_sceneitem_remove(item);
		return true;
	}

private:
	// Every overlay apply() places, and the replay.
	std::array<obs_sceneitem_t *, kMaxOverlays + 1> items_{};
	size_t count_ = 0;
};

struct Build {
	obs_sceneitem_t *replayItem = nullptr;
	CanvasSize canvas;
	const std::vector<Layer> *layers = nullptr;
	RemovedItems *removed = nullptr;
	// An overlay was left out, as OBS removed its source since it was looked up.
	bool skipped = false;
};

uint32_t alignmentOf(OverlayAnchor anchor)
{
	switch (anchor) {
	case OverlayAnchor::TopLeft:
		return OBS_ALIGN_TOP | OBS_ALIGN_LEFT;
	case OverlayAnchor::Top:
		return OBS_ALIGN_TOP;
	case OverlayAnchor::TopRight:
		return OBS_ALIGN_TOP | OBS_ALIGN_RIGHT;
	case OverlayAnchor::Left:
		return OBS_ALIGN_LEFT;
	case OverlayAnchor::Center:
		return OBS_ALIGN_CENTER;
	case OverlayAnchor::Right:
		return OBS_ALIGN_RIGHT;
	case OverlayAnchor::BottomLeft:
		return OBS_ALIGN_BOTTOM | OBS_ALIGN_LEFT;
	case OverlayAnchor::Bottom:
		return OBS_ALIGN_BOTTOM;
	case OverlayAnchor::BottomRight:
		return OBS_ALIGN_BOTTOM | OBS_ALIGN_RIGHT;
	}
	return OBS_ALIGN_TOP | OBS_ALIGN_LEFT;
}

// Where along one side of its box an item's alignment puts its position.
float shareOf(uint32_t alignment, uint32_t start, uint32_t end)
{
	if ((alignment & start) != 0) {
		return 0.0f;
	}
	return (alignment & end) != 0 ? 1.0f : 0.5f;
}

obs_bounds_type boundsOf(OverlayFit fit)
{
	switch (fit) {
	case OverlayFit::Inner:
		return OBS_BOUNDS_SCALE_INNER;
	case OverlayFit::Stretch:
		return OBS_BOUNDS_STRETCH;
	case OverlayFit::Fill:
		return OBS_BOUNDS_SCALE_OUTER;
	}
	return OBS_BOUNDS_SCALE_INNER;
}

obs_blending_type blendingOf(OverlayBlend blend)
{
	switch (blend) {
	case OverlayBlend::Normal:
		return OBS_BLEND_NORMAL;
	case OverlayBlend::Additive:
		return OBS_BLEND_ADDITIVE;
	case OverlayBlend::Subtract:
		return OBS_BLEND_SUBTRACT;
	case OverlayBlend::Screen:
		return OBS_BLEND_SCREEN;
	case OverlayBlend::Multiply:
		return OBS_BLEND_MULTIPLY;
	case OverlayBlend::Lighten:
		return OBS_BLEND_LIGHTEN;
	case OverlayBlend::Darken:
		return OBS_BLEND_DARKEN;
	}
	return OBS_BLEND_NORMAL;
}

void place(obs_sceneitem_t *sceneItem, const OverlayItem &item, CanvasSize canvas)
{
	// The anchor is OBS's alignment, for the item and for its content within the box, so
	// content that changes size stays at its anchor.
	const OverlayBox box = boxOf(item, canvas);
	const uint32_t alignment = alignmentOf(item.anchor);
	obs_transform_info info = {};
	vec2_set(&info.pos,
		 static_cast<float>(box.left) +
			 static_cast<float>(box.width) * shareOf(alignment, OBS_ALIGN_LEFT, OBS_ALIGN_RIGHT),
		 static_cast<float>(box.top) +
			 static_cast<float>(box.height) * shareOf(alignment, OBS_ALIGN_TOP, OBS_ALIGN_BOTTOM));
	vec2_set(&info.scale, 1.0f, 1.0f);
	info.alignment = alignment;
	info.bounds_type = boundsOf(item.fit);
	info.bounds_alignment = alignment;
	vec2_set(&info.bounds, static_cast<float>(box.width), static_cast<float>(box.height));
	info.crop_to_bounds = item.fit == OverlayFit::Fill;
	obs_sceneitem_set_info2(sceneItem, &info);

	obs_sceneitem_crop crop = {item.crop.left, item.crop.top, item.crop.right, item.crop.bottom};
	obs_sceneitem_set_crop(sceneItem, &crop);
	obs_sceneitem_set_blending_mode(sceneItem, blendingOf(item.blend));
}

struct Clearing {
	// Stays, unless it is null.
	obs_sceneitem_t *replayItem = nullptr;
	RemovedItems *removed = nullptr;
};

bool removeOthers(obs_scene_t *, obs_sceneitem_t *item, void *param) noexcept
{
	const auto &clearing = *static_cast<const Clearing *>(param);
	return item == clearing.replayItem || clearing.removed->remove(item);
}

struct Pruning {
	obs_sceneitem_t *replayItem = nullptr;
	RemovedItems *removed = nullptr;
	bool dropped = false;
};

bool removeIfRemoved(obs_scene_t *, obs_sceneitem_t *item, void *param) noexcept
{
	auto &pruning = *static_cast<Pruning *>(param);
	if (item == pruning.replayItem || !obs_source_removed(overlayTarget(obs_sceneitem_get_source(item)))) {
		return true;
	}
	pruning.dropped = true;
	return pruning.removed->remove(item);
}

struct PruneTask {
	OBSSourceAutoRelease scene;
	// Only compared: it goes with the composition.
	obs_sceneitem_t *replayItem = nullptr;
	std::shared_ptr<std::atomic<bool>> dropped;
};

// Drops the overlays whose source OBS removed, which a scene only does itself while it
// renders: off air, it would hold them through a scene collection switch.
void prune(void *param) noexcept
{
	const std::unique_ptr<PruneTask> task(static_cast<PruneTask *>(param));
	RemovedItems removed;
	Pruning pruning{task->replayItem, &removed, false};
	obs_scene_enum_items(obs_scene_from_source(task->scene), removeIfRemoved, &pruning);
	if (pruning.dropped) {
		*task->dropped = true;
	}
}

void fitReplay(obs_sceneitem_t *replayItem, CanvasSize canvas)
{
	obs_transform_info info = {};
	vec2_set(&info.pos, static_cast<float>(canvas.width) / 2.0f, static_cast<float>(canvas.height) / 2.0f);
	vec2_set(&info.scale, 1.0f, 1.0f);
	info.alignment = OBS_ALIGN_CENTER;
	info.bounds_type = OBS_BOUNDS_SCALE_INNER;
	info.bounds_alignment = OBS_ALIGN_CENTER;
	vec2_set(&info.bounds, static_cast<float>(canvas.width), static_cast<float>(canvas.height));
	obs_sceneitem_set_info2(replayItem, &info);
}

// The overlays, bottom first, each on the item rebuild() added for it.
struct Moving {
	obs_sceneitem_t *replayItem = nullptr;
	CanvasSize canvas;
	const std::vector<Layer> *layers = nullptr;
	size_t next = 0;
	bool matched = true;
};

bool placeNext(obs_scene_t *, obs_sceneitem_t *item, void *param) noexcept
{
	auto &moving = *static_cast<Moving *>(param);
	if (item == moving.replayItem) {
		return true;
	}
	if (moving.next >= moving.layers->size() ||
	    overlayTarget(obs_sceneitem_get_source(item)) != (*moving.layers)[moving.next].source) {
		moving.matched = false;
		return false;
	}
	place(item, *(*moving.layers)[moving.next++].item, moving.canvas);
	return true;
}

void move(void *data, obs_scene_t *scene) noexcept
{
	auto &moving = *static_cast<Moving *>(data);
	obs_scene_enum_items(scene, placeNext, &moving);
	moving.matched = moving.matched && moving.next == moving.layers->size();
}

// The same overlays in the same order, shown or hidden alike and at the same opacity:
// what differs only moves them.
bool sameLayers(const OverlaySettings &a, const OverlaySettings &b)
{
	return std::equal(a.items.begin(), a.items.end(), b.items.begin(), b.items.end(),
			  [](const OverlayItem &x, const OverlayItem &y) {
				  return x.uuid == y.uuid && x.visible == y.visible && x.opacity == y.opacity;
			  });
}

void rebuild(void *data, obs_scene_t *scene) noexcept
{
	auto &build = *static_cast<Build *>(data);
	Clearing clearing{build.replayItem, build.removed};
	obs_scene_enum_items(scene, removeOthers, &clearing);
	fitReplay(build.replayItem, build.canvas);
	// Each one goes on top of the last.
	for (const Layer &layer : *build.layers) {
		// The task that drops removed sources may have been through the scene already.
		if (obs_source_removed(overlayTarget(layer.source))) {
			build.skipped = true;
			continue;
		}
		obs_sceneitem_t *added = obs_scene_add(scene, layer.source);
		if (added) {
			place(added, *layer.item, build.canvas);
		}
	}
}

} // namespace

CanvasSize mainCanvas()
{
	obs_video_info video = {};
	if (!obs_get_video_info(&video)) {
		return {};
	}
	const auto side = [](uint32_t value) {
		return static_cast<int32_t>(std::min(value, static_cast<uint32_t>(kMaxCanvasSize)));
	};
	return clampCanvas({side(video.base_width), side(video.base_height)});
}

Composition::Composition(obs_source_t *replay)
{
	if (!replay) {
		return;
	}
	scene_ = obs_scene_create_private(kSceneName);
	if (!scene_) {
		return;
	}
	replayItem_ = obs_scene_add(scene_, replay);
	if (!replayItem_) {
		obs_scene_release(scene_);
		scene_ = nullptr;
		return;
	}
	signal_handler_connect(obs_get_signal_handler(), "source_remove", handleSourceRemove, this);
	apply();
}

Composition::~Composition()
{
	destroy();
}

obs_source_t *Composition::source() const noexcept
{
	return scene_ ? obs_scene_get_source(scene_) : nullptr;
}

void Composition::setOverlays(const OverlaySettings &overlays)
{
	if (overlays == overlays_) {
		return;
	}
	// Overlays that only move keep their scene items, so a drag in the editor's preview
	// does not hide and show again, on every step, a source that only this scene shows.
	if (sameLayers(overlays, overlays_)) {
		moved_ = true;
	} else {
		stale_ = true;
	}
	overlays_ = overlays;
}

void Composition::apply()
{
	if (!scene_) {
		return;
	}
	// The same source may be back, as when the user undoes its removal.
	if (dropped_->exchange(false)) {
		stale_ = true;
	}
	const CanvasSize canvas = mainCanvas();
	OverlaySettings placed = overlays_;
	if (placed.items.size() > kMaxOverlays) {
		placed.items.resize(kMaxOverlays);
	}
	rescaleOverlays(placed, canvas);

	std::vector<OBSSourceAutoRelease> held;
	std::vector<Layer> layers;
	std::vector<bool> found;
	held.reserve(placed.items.size());
	layers.reserve(placed.items.size());
	for (const OverlayItem &item : placed.items) {
		if (!item.visible) {
			continue;
		}
		OBSSourceAutoRelease source = sourceByUuid(item.uuid.c_str());
		const bool shown = showable(source);
		found.push_back(shown);
		if (shown) {
			layers.push_back({&item, source.Get()});
			held.push_back(std::move(source));
		}
	}
	if (!stale_ && canvas == placedAt_ && found == found_) {
		if (!moved_) {
			return;
		}
		Moving moving{replayItem_, canvas, &layers};
		obs_scene_atomic_update(scene_, move, &moving);
		moved_ = false;
		// Should an overlay have failed to go in when the scene was built, it is built
		// again.
		if (moving.matched) {
			return;
		}
	}

	for (size_t i = 0, layer = 0; i < placed.items.size(); ++i) {
		const OverlayItem &item = placed.items[i];
		if (!item.visible) {
			continue;
		}
		if (!found[layer++]) {
			blog(LOG_INFO, "[tapeloop] The overlay '%s' is not in this scene collection, so it is left out",
			     item.name.empty() ? item.uuid.c_str() : item.name.c_str());
		}
	}
	// Below full opacity an overlay is drawn through a source of its own, made here for
	// this scene only and held by it alone. Should one fail, the overlay shows opaque.
	for (Layer &layer : layers) {
		if (layer.item->opacity >= 100) {
			continue;
		}
		OBSSourceAutoRelease translucent = createOverlayOpacity(layer.source, layer.item->opacity);
		if (translucent) {
			layer.source = translucent.Get();
			held.push_back(std::move(translucent));
		}
	}
	RemovedItems removed;
	Build build{replayItem_, canvas, &layers, &removed};
	obs_scene_atomic_update(scene_, rebuild, &build);
	stale_ = build.skipped;
	moved_ = false;
	placedAt_ = canvas;
	found_ = std::move(found);
}

void Composition::destroy()
{
	if (scene_) {
		// Waits for a handler running now, after which nothing more is queued.
		signal_handler_disconnect(obs_get_signal_handler(), "source_remove", handleSourceRemove, this);
		{
			RemovedItems removed;
			Clearing clearing{nullptr, &removed};
			obs_scene_enum_items(scene_, removeOthers, &clearing);
		}
		obs_scene_release(scene_);
		scene_ = nullptr;
		replayItem_ = nullptr;
	}
	found_.clear();
	stale_ = true;
}

void Composition::handleSourceRemove(void *data, calldata_t *) noexcept
{
	const auto &self = *static_cast<Composition *>(data);
	// Should it fail, the scene lets go of the source when it is next built.
	std::unique_ptr<PruneTask> task(new (std::nothrow) PruneTask);
	if (!task) {
		return;
	}
	task->scene = obs_source_get_ref(self.source());
	task->replayItem = self.replayItem_;
	task->dropped = self.dropped_;
	// OBS can remove a source with its list of sources locked, as it does at a scene
	// collection switch, while a draw that has the scene's lock and the graphics waits for
	// that list. So neither is waited for here, nor on the UI thread, where OBS runs a task
	// queued from it at once. OBS empties the queue of what it destroys before it looks for
	// sources a collection left behind, and before it shuts down.
	obs_queue_task(OBS_TASK_DESTROY, prune, task.release(), false);
}

} // namespace tapeloop::obs
