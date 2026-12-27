// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/Composition.hpp"

#include "obs/OverlayOpacity.hpp"
#include "obs/ReplayView.hpp"
#include "obs/SourceLookup.hpp"

#include <obs.hpp>
#include <util/base.h>

#include <algorithm>
#include <array>
#include <memory>
#include <new>
#include <string>
#include <utility>

namespace tapeloop::obs {
namespace {

constexpr const char *kSceneName = "Tapeloop composition";

struct Layer {
	const OverlayItem *item = nullptr;
	obs_source_t *source = nullptr;
	// The one that shows the source, once rebuild() has found or added it.
	obs_sceneitem_t *sceneItem = nullptr;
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
	std::vector<Layer> *layers = nullptr;
	RemovedItems *removed = nullptr;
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
	setOverlayOpacity(obs_sceneitem_get_source(sceneItem), item.opacity);
}

bool removeItem(obs_scene_t *, obs_sceneitem_t *item, void *param) noexcept
{
	return static_cast<RemovedItems *>(param)->remove(item);
}

struct Clearing {
	// Stays.
	obs_sceneitem_t *replayItem = nullptr;
	RemovedItems *removed = nullptr;
};

bool removeIfRemoved(obs_scene_t *, obs_sceneitem_t *item, void *param) noexcept
{
	const auto &clearing = *static_cast<const Clearing *>(param);
	return item == clearing.replayItem || !obs_source_removed(overlayTarget(obs_sceneitem_get_source(item))) ||
	       clearing.removed->remove(item);
}

struct PruneTask {
	OBSSourceAutoRelease scene;
	// Only compared: it goes with the composition.
	obs_sceneitem_t *replayItem = nullptr;
};

// Drops the overlays whose source OBS removed, which a scene only does itself while it
// renders: off air, it would hold them through a scene collection switch.
void prune(void *param) noexcept
{
	const std::unique_ptr<PruneTask> task(static_cast<PruneTask *>(param));
	RemovedItems removed;
	Clearing clearing{task->replayItem, &removed};
	obs_scene_enum_items(obs_scene_from_source(task->scene), removeIfRemoved, &clearing);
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

// The overlays, bottom first, each on the item rebuild() left for it.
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

// Whether an overlay is drawn through a source of its own.
bool translucent(const OverlayItem &item)
{
	return item.opacity < 100;
}

// The same overlays in the same order, shown or hidden alike and drawn by the same
// sources: what differs only changes how their items are placed and drawn.
bool sameLayers(const OverlaySettings &a, const OverlaySettings &b)
{
	return std::equal(a.items.begin(), a.items.end(), b.items.begin(), b.items.end(),
			  [](const OverlayItem &x, const OverlayItem &y) {
				  return x.uuid == y.uuid && x.visible == y.visible && translucent(x) == translucent(y);
			  });
}

// Tells the overlays of missing sources apart. One can have only a name.
const std::string &keyOf(const OverlayItem &item)
{
	return item.uuid.empty() ? item.name : item.uuid;
}

struct Reuse {
	std::vector<Layer> *layers = nullptr;
	std::vector<OBSSourceAutoRelease> *held = nullptr;
};

// Gives a layer below full opacity the source that already draws its overlay in the scene.
bool reuseTranslucent(obs_scene_t *, obs_sceneitem_t *item, void *param) noexcept
{
	const auto &reuse = *static_cast<const Reuse *>(param);
	obs_source_t *source = obs_sceneitem_get_source(item);
	obs_source_t *target = overlayTarget(source);
	if (target == source) {
		return true;
	}
	for (Layer &layer : *reuse.layers) {
		if (translucent(*layer.item) && layer.source == target) {
			// Held, as the item may go with its overlay before the scene is built.
			reuse.held->emplace_back(obs_source_get_ref(source));
			layer.source = source;
			break;
		}
	}
	return true;
}

// Gives each layer the item that already shows its source.
bool keepItem(obs_scene_t *, obs_sceneitem_t *item, void *param) noexcept
{
	const auto &build = *static_cast<const Build *>(param);
	obs_source_t *source = obs_sceneitem_get_source(item);
	if (item == build.replayItem || obs_source_removed(overlayTarget(source))) {
		return true;
	}
	for (Layer &layer : *build.layers) {
		if (!layer.sceneItem && layer.source == source) {
			layer.sceneItem = item;
			break;
		}
	}
	return true;
}

bool removeUnused(obs_scene_t *, obs_sceneitem_t *item, void *param) noexcept
{
	const auto &build = *static_cast<const Build *>(param);
	const auto shows = [item](const Layer &layer) {
		return layer.sceneItem == item;
	};
	return item == build.replayItem || std::any_of(build.layers->begin(), build.layers->end(), shows) ||
	       build.removed->remove(item);
}

void rebuild(void *data, obs_scene_t *scene) noexcept
{
	auto &build = *static_cast<Build *>(data);
	fitReplay(build.replayItem, build.canvas);
	obs_scene_enum_items(scene, keepItem, &build);
	// The items that are left over go last, so a source that only changes how it is drawn
	// is shown throughout.
	for (Layer &layer : *build.layers) {
		// The task that drops removed sources may have been through the scene already.
		if (!layer.sceneItem && !obs_source_removed(overlayTarget(layer.source))) {
			layer.sceneItem = obs_scene_add(scene, layer.source);
		}
	}
	obs_scene_enum_items(scene, removeUnused, &build);

	std::array<obs_sceneitem_t *, kMaxOverlays + 1> order{build.replayItem};
	size_t count = 1;
	for (const Layer &layer : *build.layers) {
		if (layer.sceneItem) {
			place(layer.sceneItem, *layer.item, build.canvas);
			order[count++] = layer.sceneItem;
		}
	}
	obs_scene_reorder_items(scene, order.data(), count);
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
	// Overlays that only move or fade add and remove no scene item, so a drag in the
	// editor's preview makes nothing again on every step.
	if (!sameLayers(overlays, overlays_)) {
		stale_ = true;
	}
	overlays_ = overlays;
}

void Composition::apply()
{
	if (!scene_) {
		return;
	}
	const CanvasSize canvas = mainCanvas();
	OverlaySettings placed = overlays_;
	if (placed.items.size() > kMaxOverlays) {
		placed.items.resize(kMaxOverlays);
	}
	rescaleOverlays(placed, canvas);

	std::vector<const OverlayItem *> visible;
	// Each visible overlay's source, null for one that is left out, and later the ones that
	// draw them below full opacity.
	std::vector<OBSSourceAutoRelease> held;
	std::vector<obs_source_t *> sources;
	held.reserve(placed.items.size() * 2);
	for (const OverlayItem &item : placed.items) {
		if (!item.visible) {
			continue;
		}
		OBSSourceAutoRelease source = sourceByUuid(item.uuid.c_str());
		// A view in a scene would draw the replay a second time, inside the overlay's box.
		if (!showable(source) || holdsReplayView(source)) {
			source = nullptr;
		}
		visible.push_back(&item);
		sources.push_back(source);
		held.push_back(std::move(source));
	}
	// This scene keeps a source the user deleted alive, and OBS marks nothing on it: only
	// the user's own scenes tell.
	std::vector<bool> found = inUserScenes(sources);
	std::vector<Layer> layers;
	layers.reserve(visible.size());
	for (size_t index = 0; index < visible.size(); ++index) {
		if (found[index]) {
			layers.push_back({visible[index], sources[index]});
		}
	}
	if (!stale_ && canvas == placedAt_ && found == found_) {
		Moving moving{replayItem_, canvas, &layers};
		obs_scene_atomic_update(scene_, move, &moving);
		// The scene is built again when an overlay is not in it: one that failed to go in,
		// or one that went with its source, by our task or as OBS drew the scene, and whose
		// source is back since, as when the user undoes its removal.
		if (moving.matched) {
			return;
		}
	}

	logMissing(placed.items, found);
	// Below full opacity an overlay is drawn through a source of its own, made here for
	// this scene only and held by it alone. Should one fail, the overlay shows opaque.
	Reuse reuse{&layers, &held};
	obs_scene_enum_items(scene_, reuseTranslucent, &reuse);
	for (Layer &layer : layers) {
		if (!translucent(*layer.item) || overlayTarget(layer.source) != layer.source) {
			continue;
		}
		OBSSourceAutoRelease drawer = createOverlayOpacity(layer.source, layer.item->opacity);
		if (drawer) {
			layer.source = drawer.Get();
			held.push_back(std::move(drawer));
		}
	}
	RemovedItems removed;
	Build build{replayItem_, canvas, &layers, &removed};
	obs_scene_atomic_update(scene_, rebuild, &build);
	stale_ = false;
	placedAt_ = canvas;
	found_ = std::move(found);
}

void Composition::logMissing(const std::vector<OverlayItem> &items, const std::vector<bool> &found)
{
	std::erase_if(missing_, [&items](const std::string &key) {
		return std::none_of(items.begin(), items.end(),
				    [&key](const OverlayItem &item) { return keyOf(item) == key; });
	});
	size_t layer = 0;
	for (const OverlayItem &item : items) {
		// A hidden one is not looked for, so what was last known of it stays.
		if (!item.visible) {
			continue;
		}
		const std::string &key = keyOf(item);
		if (found[layer++]) {
			std::erase(missing_, key);
			continue;
		}
		if (std::find(missing_.begin(), missing_.end(), key) != missing_.end()) {
			continue;
		}
		blog(LOG_INFO,
		     "[tapeloop] The overlay '%s' is not in the scenes of this scene collection or has a "
		     "replay view in it, so it is left out",
		     item.name.empty() ? item.uuid.c_str() : item.name.c_str());
		missing_.push_back(key);
	}
}

void Composition::destroy()
{
	if (scene_) {
		// Waits for a handler running now, after which nothing more is queued.
		signal_handler_disconnect(obs_get_signal_handler(), "source_remove", handleSourceRemove, this);
		{
			RemovedItems removed;
			obs_scene_enum_items(scene_, removeItem, &removed);
		}
		obs_scene_release(scene_);
		scene_ = nullptr;
		replayItem_ = nullptr;
	}
	found_.clear();
	missing_.clear();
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
	// OBS can remove a source with its list of sources locked, as it does at a scene
	// collection switch, while a draw that has the scene's lock and the graphics waits for
	// that list. So neither is waited for here, nor on the UI thread, where OBS runs a task
	// queued from it at once. OBS empties the queue of what it destroys before it looks for
	// sources a collection left behind, and before it shuts down.
	obs_queue_task(OBS_TASK_DESTROY, prune, task.release(), false);
}

} // namespace tapeloop::obs
