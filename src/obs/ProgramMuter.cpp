// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/ProgramMuter.hpp"

#include "obs/ProgramWalk.hpp"
#include "obs/SourceLookup.hpp"

#include <util/base.h>

#include <algorithm>
#include <iterator>
#include <new>
#include <string_view>
#include <utility>

namespace tapeloop::obs {
namespace {

// The change of mute that this thread is making, so that its signal is not taken for one of
// someone else's. Whoever listens to that signal can change mutes too, the same source's
// included, so only the first signal that says what was asked is ours.
class OwnChange {
public:
	OwnChange(const obs_source_t *source, bool muted) noexcept : source_(source), muted_(muted), outer_(current_)
	{
		current_ = this;
	}
	~OwnChange() { current_ = outer_; }

	OwnChange(const OwnChange &) = delete;
	OwnChange &operator=(const OwnChange &) = delete;
	OwnChange(OwnChange &&) = delete;
	OwnChange &operator=(OwnChange &&) = delete;

	static bool take(const void *source, bool muted) noexcept
	{
		if (!current_ || current_->source_ != source || current_->muted_ != muted) {
			return false;
		}
		current_->source_ = nullptr;
		return true;
	}

private:
	inline static thread_local OwnChange *current_ = nullptr;

	const obs_source_t *source_;
	bool muted_;
	OwnChange *outer_;
};

// One that was removed is gone, even while someone holds it.
OBSSourceAutoRelease presentSource(const std::string &uuid) noexcept
{
	OBSSourceAutoRelease source = sourceByUuid(uuid);
	return source && obs_source_removed(source) ? nullptr : std::move(source);
}

// OBS does not say what a private copy was made from. It has the type of that source and the
// name it had then, which stays when the user renames the source.
OBSSourceAutoRelease originalOf(obs_source_t *source) noexcept
{
	const char *name = obs_source_get_name(source);
	if (!name || !obs_obj_is_private(source)) {
		return nullptr;
	}
	OBSSourceAutoRelease original = obs_get_source_by_name(name);
	if (!original || std::string_view(obs_source_get_id(original)) != obs_source_get_id(source)) {
		return nullptr;
	}
	return original;
}

void addName(std::string &names, const obs_source_t *source) noexcept
{
	const char *name = obs_source_get_name(source);
	try {
		names += names.empty() ? "'" : ", '";
		names += name ? name : "";
		names += "'";
		// NOLINTNEXTLINE(bugprone-empty-catch): the line in the log goes without it.
	} catch (...) {
	}
}

void setMutedHere(obs_source_t *source, bool muted) noexcept
{
	const OwnChange change(source, muted);
	obs_source_set_muted(source, muted);
}

constexpr const char *kUuidKey = "uuid";
constexpr const char *kNameKey = "name";

// libobs reads a string that is missing, or that is something else, as an empty one, and
// leaves out what is not an object when it reads the file.
std::vector<MuteJournalEntry> readEntries(obs_data_array_t *saved)
{
	std::vector<MuteJournalEntry> entries;
	const size_t count = obs_data_array_count(saved);
	entries.reserve(count);
	for (size_t i = 0; i < count; ++i) {
		const OBSDataAutoRelease entry = obs_data_array_item(saved, i);
		entries.push_back({
			.uuid = obs_data_get_string(entry, kUuidKey),
			.name = obs_data_get_string(entry, kNameKey),
		});
	}
	return entries;
}

} // namespace

struct ProgramMuter::Pass {
	std::weak_ptr<int> alive;
	ProgramMuter *muter = nullptr;
};

ProgramMuter::ProgramMuter(uint32_t airChannel, std::function<void()> requestSave)
	: policy_(*this),
	  airChannel_(airChannel),
	  requestSave_(std::move(requestSave))
{
}

ProgramMuter::~ProgramMuter()
{
	// No pass is asked for after this, and those that wait find the muter gone.
	release();
	alive_.reset();
}

void ProgramMuter::start() noexcept
{
	mute(false);
}

void ProgramMuter::resume() noexcept
{
	mute(true);
}

void ProgramMuter::mute(bool sameReplay) noexcept
{
	onAir_ = true;
	if (!readJournal()) {
		return;
	}
	const std::vector<WalkedSource> walked = walk();
	tellNotices();
	try {
		if (sameReplay) {
			policy_.resume(walked);
		} else {
			policy_.start(walked);
		}
		// NOLINTNEXTLINE(bugprone-empty-catch): the airing has begun all the same, and the next poll mutes the rest.
	} catch (...) {
	}
	logChanges();
}

void ProgramMuter::walkAgain() noexcept
{
	if (unread_) {
		// The policy has not begun the airing yet.
		if (onAir_) {
			start();
		}
		return;
	}
	const std::vector<WalkedSource> walked = walk();
	tellNotices();
	try {
		policy_.walkAgain(walked);
		// NOLINTNEXTLINE(bugprone-empty-catch): the next poll walks again.
	} catch (...) {
	}
	logChanges();
}

void ProgramMuter::restore() noexcept
{
	// A walk is for the copies made during the replay, so one is enough.
	std::vector<WalkedSource> walked;
	if (std::exchange(onAir_, false)) {
		stopHearingProgram();
		walked = walk();
	}
	tellNotices();
	saveNeeded_ = policy_.restore(walked) || saveNeeded_;
	logChanges();
}

void ProgramMuter::programChanged() noexcept
{
	if (onAir_) {
		walkAgain();
	}
}

void ProgramMuter::poll() noexcept
{
	if (onAir_) {
		walkAgain();
	} else {
		readJournal();
		tellNotices();
		logChanges();
	}
	// After a crash the load would open what the user has muted since, or find muted what they
	// have opened.
	saveNeeded_ = saveNeeded_ || policy_.marksChanged() ||
		      std::any_of(journaled_.begin(), journaled_.end(),
				  [&](const std::string &uuid) { return !policy_.holds(uuid); });
	askForSave();
}

// No change that waits is told here: OBS has written the sources as they were, and one
// handed back now would be muted in the file with nothing to say who did it.
void ProgramMuter::save(obs_data_t *collection) noexcept
{
	if (unread_) {
		obs_data_set_array(collection, kMutedKey, unread_);
		return;
	}
	std::vector<std::string> journaled;
	try {
		const OBSDataArrayAutoRelease entries = obs_data_array_create();
		for (const MuteJournalEntry &held : policy_.journal()) {
			const OBSDataAutoRelease entry = obs_data_create();
			obs_data_set_string(entry, kUuidKey, held.uuid.c_str());
			obs_data_set_string(entry, kNameKey, held.name.c_str());
			obs_data_array_push_back(entries, entry);
			journaled.push_back(held.uuid);
		}
		// Empty too: OBS can hand over the data it loaded, with the journal of then in it.
		obs_data_set_array(collection, kMutedKey, entries);
	} catch (...) {
		blog(LOG_ERROR, "[tapeloop] Saving which sources are muted for the replay failed");
		saveNeeded_ = true;
		return;
	}
	policy_.saved();
	journaled_.swap(journaled);
	saveNeeded_ = false;
}

void ProgramMuter::load(obs_data_t *collection) noexcept
{
	release();
	unread_ = obs_data_get_array(collection, kMutedKey);
	if (!readJournal()) {
		blog(LOG_ERROR, "[tapeloop] Giving back what a replay left muted failed, and is tried again");
	}
	logChanges();
}

void ProgramMuter::release() noexcept
{
	onAir_ = false;
	unread_ = nullptr;
	journaled_.clear();
	saveNeeded_ = false;
	// Each waits for a handler that is running, and none runs after it.
	stopHearingProgram();
	for (auto &[uuid, listener] : listeners_) {
		listener.connection.Disconnect();
		listener.signals = nullptr;
	}
	// The program can have been given back over a mute that waits here.
	tellNotices();
	listeners_.clear();
	policy_.forget();
	logChanges();
}

// By weak references, since OBS holds the lock that a lookup takes while it calls back whoever
// goes through its sources.
std::vector<HeldSource> ProgramMuter::held() const
{
	std::map<std::string, HeldSource> held;
	for (const auto &[uuid, listener] : listeners_) {
		if (!policy_.holds(uuid)) {
			continue;
		}
		const OBSSourceAutoRelease source = obs_weak_source_get_source(listener.source);
		if (!source || obs_source_removed(source) || !staysHeld(listener, source)) {
			continue;
		}
		const std::string &original = policy_.originalOf(uuid);
		if (held.contains(original)) {
			continue;
		}
		OBSSourceAutoRelease named;
		if (const auto known = listeners_.find(original); known != listeners_.end()) {
			named = obs_weak_source_get_source(known->second.source);
		} else {
			named = obs_weak_source_get_source(listener.original);
		}
		const char *name = obs_source_get_name(named ? named : source);
		held[original] = {
			.original = original,
			.name = name ? name : "",
			.leftMuted = policy_.leavesMuted(uuid),
		};
	}
	std::vector<HeldSource> listed;
	listed.reserve(held.size());
	for (auto &[original, source] : held) {
		listed.push_back(std::move(source));
	}
	return listed;
}

void ProgramMuter::leaveMuted(const std::string &original, bool leave) noexcept
{
	try {
		// The dock can still list what is gone, or was held in a replay that is over.
		const std::vector<HeldSource> listed = held();
		const auto pressed = std::find_if(listed.begin(), listed.end(), [&](const HeldSource &source) {
			return source.original == original;
		});
		if (pressed == listed.end()) {
			return;
		}
		// It can be muted now for the first time, with only its copies on the program, and
		// what the user does to it after that has to be heard.
		if (const OBSSourceAutoRelease source = presentSource(original)) {
			listenTo(source);
		}
		tellNotices();
		if (policy_.leaveMuted(original, leave)) {
			// A crash is to leave the source muted as well.
			saveNeeded_ = true;
			blog(LOG_INFO, "[tapeloop] '%s' is to be %s when the replay ends", pressed->name.c_str(),
			     leave ? "left muted" : "given back");
		}
		// NOLINTNEXTLINE(bugprone-empty-catch): held() says that it is as it was.
	} catch (...) {
	}
	logChanges();
	askForSave();
}

// Whether a source held now still is once the change that waits is told. One that the user
// muted is theirs, and one that they opened and is muted all the same was muted here later.
bool ProgramMuter::staysHeld(const Listener &listener, const obs_source_t *source) const noexcept
{
	const std::lock_guard lock(mutex_);
	return obs_source_muted(source) && !(listener.notice && listener.notice->muted);
}

std::optional<SourceState> ProgramMuter::state(const std::string &uuid) noexcept
{
	const OBSSourceAutoRelease source = presentSource(uuid);
	if (!source) {
		return std::nullopt;
	}
	std::optional<SourceState> state(std::in_place);
	state->isPrivate = obs_obj_is_private(source);
	state->muted = obs_source_muted(source);
	try {
		if (const char *name = obs_source_get_name(source)) {
			state->name = name;
		}
		if (const char *kind = obs_source_get_id(source)) {
			state->kind = kind;
		}
		// NOLINTNEXTLINE(bugprone-empty-catch): it is there all the same, without them.
	} catch (...) {
	}
	return state;
}

void ProgramMuter::setMuted(const std::string &uuid, bool muted) noexcept
{
	const OBSSourceAutoRelease source = presentSource(uuid);
	if (!source) {
		return;
	}
	setMutedHere(source, muted);
	// OBS signals a change before it hands it to the mix. One made by whoever heard this
	// signal gets there first, and the mix would end with ours while OBS shows theirs.
	if (const bool shown = obs_source_muted(source); shown != muted) {
		setMutedHere(source, shown);
	}
	addName(muted ? mutedNames_ : unmutedNames_, source);
}

// False while there is a journal that could not be read.
bool ProgramMuter::readJournal() noexcept
{
	if (!unread_) {
		return true;
	}
	try {
		const std::vector<MuteJournalEntry> saved = readEntries(unread_);
		std::vector<WalkedSource> sources;
		if (!saved.empty()) {
			sources = listenAndLook(allSources());
		}
		saveNeeded_ = policy_.load(saved, sources);
	} catch (...) {
		return false;
	}
	unread_ = nullptr;
	return true;
}

void ProgramMuter::askForSave() noexcept
{
	if (!saveNeeded_) {
		return;
	}
	try {
		requestSave_();
		// NOLINTNEXTLINE(bugprone-empty-catch): the next poll asks again.
	} catch (...) {
	}
}

// OBS tells of the public sources that go live. The private copies that studio mode shows come
// with a transition, which is looked at again on each walk: the change of the channel it came
// with asked for one, which runs once whoever changed it has also started it. Studio mode is
// only for the main canvas, so the transitions of the others are not listened to, and a
// private source that one of those brings waits for the poll. So does a public one that
// something else had active before it came to the program: OBS tells only of the first.
void ProgramMuter::hearProgram() noexcept
{
	if (!std::exchange(hearsProgram_, true)) {
		signal_handler_t *signals = obs_get_signal_handler();
		channels_.Connect(signals, "channel_change", channelChanged, this);
		activations_.Connect(signals, "source_activate", sourceActivated, this);
		newCanvases_.Connect(signals, "canvas_create", canvasChanged, this);
	}
	hearOtherCanvases();
	const OBSSourceAutoRelease program = obs_get_output_source(0);
	signal_handler_t *signals = program ? obs_source_get_signal_handler(program) : nullptr;
	if (signals == transitionSignals_) {
		return;
	}
	transition_.Disconnect();
	if (signals) {
		transition_.Connect(signals, "transition_start", transitionStarted, this);
	}
	transitionSignals_ = signals;
}

// OBS tells of the main canvas's channels among its own signals, and of another's only among
// that canvas's.
void ProgramMuter::hearOtherCanvases() noexcept
{
	try {
		std::map<signal_handler_t *, OBSSignal> heard;
		for (const OBSCanvasAutoRelease &canvas : programCanvases()) {
			if (isMainCanvas(canvas)) {
				continue;
			}
			signal_handler_t *signals = obs_canvas_get_signal_handler(canvas);
			if (auto known = canvases_.extract(signals)) {
				heard.insert(std::move(known));
			} else {
				heard[signals].Connect(signals, "channel_change", canvasChanged, this);
			}
		}
		// OBS no longer mixes what is left.
		canvases_.swap(heard);
		// NOLINTNEXTLINE(bugprone-empty-catch): the next walk listens to the rest.
	} catch (...) {
	}
}

void ProgramMuter::stopHearingProgram() noexcept
{
	channels_.Disconnect();
	activations_.Disconnect();
	newCanvases_.Disconnect();
	canvases_.clear();
	hearsProgram_ = false;
	transition_.Disconnect();
	transitionSignals_ = nullptr;
}

// Without memory for it the walk is empty, and what is held is still given back.
std::vector<WalkedSource> ProgramMuter::walk() noexcept
{
	dropListenersOfGone();
	// Nothing was muted since the collection came.
	if (!onAir_ && listeners_.empty()) {
		return {};
	}
	if (onAir_) {
		hearProgram();
	}
	try {
		return listenAndLook(programSources(airChannel_));
	} catch (...) {
		return {};
	}
}

std::vector<WalkedSource> ProgramMuter::listenAndLook(const std::vector<OBSSourceAutoRelease> &sources)
{
	// All of them before the first is looked at, so that a change after that is heard.
	for (const OBSSourceAutoRelease &source : sources) {
		listenTo(source);
	}
	std::vector<WalkedSource> walked;
	walked.reserve(sources.size());
	for (const OBSSourceAutoRelease &source : sources) {
		WalkedSource &looked = walked.emplace_back(walkedSource(source));
		looked.copyOf = listeners_.at(looked.uuid).copyOf;
	}
	return walked;
}

void ProgramMuter::listenTo(obs_source_t *source)
{
	signal_handler_t *signals = obs_source_get_signal_handler(source);
	Listener &listener = listeners_[obs_source_get_uuid(source)];
	if (listener.signals == signals) {
		return;
	}
	listener.muter = this;
	listener.source = obs_source_get_weak_source(source);
	const OBSSourceAutoRelease original = originalOf(source);
	listener.copyOf = original ? obs_source_get_uuid(original) : "";
	listener.original = obs_source_get_weak_source(original);
	listener.connection.Connect(signals, "mute", muteChanged, &listener);
	listener.signals = signals;
}

void ProgramMuter::dropListenersOfGone() noexcept
{
	for (auto it = listeners_.begin(); it != listeners_.end();) {
		Listener &listener = it->second;
		if (presentSource(it->first)) {
			++it;
			continue;
		}
		listener.connection.Disconnect();
		listener.signals = nullptr;
		// What the user did last to a source counts if its removal is undone.
		const std::lock_guard lock(mutex_);
		it = listener.notice ? std::next(it) : listeners_.erase(it);
	}
}

// Those that come meanwhile ask for a pass of their own.
void ProgramMuter::tellNotices() noexcept
{
	// What came after the file was loaded is told after it is read.
	if (unread_) {
		return;
	}
	uint64_t upTo = 0;
	{
		const std::lock_guard lock(mutex_);
		passAsked_ = false;
		upTo = lastNotice_;
	}
	std::optional<ToldNotice> told;
	try {
		while ((told = takeNotice(upTo))) {
			policy_.changedOutside(told->uuid, told->notice.muted);
		}
	} catch (...) {
		// It goes back to be told again, and the ones after it wait for it, unless the
		// source has changed again.
		if (!told) {
			return;
		}
		const std::lock_guard lock(mutex_);
		const auto listener = listeners_.find(told->uuid);
		if (listener != listeners_.end() && !listener->second.notice) {
			listener->second.notice = told->notice;
		}
	}
}

// The oldest that waits. Telling one can call back into any of the public functions, so
// each is looked for anew.
std::optional<ProgramMuter::ToldNotice> ProgramMuter::takeNotice(uint64_t upTo)
{
	const std::lock_guard lock(mutex_);
	auto oldest = listeners_.end();
	Notice taken{.number = upTo};
	for (auto it = listeners_.begin(); it != listeners_.end(); ++it) {
		const std::optional<Notice> &notice = it->second.notice;
		if (notice && notice->number <= taken.number) {
			oldest = it;
			taken = *notice;
		}
	}
	if (oldest == listeners_.end()) {
		return std::nullopt;
	}
	ToldNotice told{.uuid = oldest->first, .notice = taken};
	oldest->second.notice.reset();
	return told;
}

void ProgramMuter::logChanges() noexcept
{
	if (!mutedNames_.empty()) {
		blog(LOG_INFO, "[tapeloop] Muted %s", mutedNames_.c_str());
		mutedNames_.clear();
	}
	if (!unmutedNames_.empty()) {
		blog(LOG_INFO, "[tapeloop] Unmuted %s", unmutedNames_.c_str());
		unmutedNames_.clear();
	}
}

// Any thread, with the lock of the signal held.
void ProgramMuter::muteChanged(void *param, calldata_t *data) noexcept
{
	auto &listener = *static_cast<Listener *>(param);
	const bool muted = calldata_bool(data, "muted");
	if (OwnChange::take(calldata_ptr(data, "source"), muted)) {
		return;
	}
	ProgramMuter &muter = *listener.muter;
	bool ask = false;
	{
		const std::lock_guard lock(muter.mutex_);
		listener.notice = Notice{.muted = muted, .number = ++muter.lastNotice_};
		ask = !std::exchange(muter.passAsked_, true);
	}
	if (ask) {
		muter.askForPass();
	}
}

// Any thread, with the lock of the channels held and before the channel has its new source.
void ProgramMuter::channelChanged(void *param, calldata_t *data) noexcept
{
	auto &muter = *static_cast<ProgramMuter *>(param);
	if (calldata_int(data, "channel") != muter.airChannel_) {
		muter.askForWalk();
	}
}

// Any thread, as a canvas is made or, with the lock of its channels held, as one of them
// changes.
void ProgramMuter::canvasChanged(void *param, calldata_t *) noexcept
{
	static_cast<ProgramMuter *>(param)->askForWalk();
}

// The graphics thread, on the frame after the source went live.
void ProgramMuter::sourceActivated(void *param, calldata_t *) noexcept
{
	static_cast<ProgramMuter *>(param)->askForWalk();
}

// Any thread, once both sides of the transition are live.
void ProgramMuter::transitionStarted(void *param, calldata_t *) noexcept
{
	static_cast<ProgramMuter *>(param)->askForWalk();
}

void ProgramMuter::askForWalk() noexcept
{
	bool ask = false;
	{
		const std::lock_guard lock(mutex_);
		ask = !std::exchange(passAsked_, true);
	}
	if (ask) {
		askForPass();
	}
}

// By way of the destruction thread: a UI task asked for on the UI thread runs at once,
// inside whatever is changing the mute, and a graphics one with a lock held that another
// can wait for with the signal's. Without memory for it, the next poll tells.
void ProgramMuter::askForPass() noexcept
{
	std::unique_ptr<Pass> pass(new (std::nothrow) Pass{.alive = alive_, .muter = this});
	if (pass) {
		obs_queue_task(OBS_TASK_DESTROY, toUiThread, pass.release(), false);
	}
}

void ProgramMuter::toUiThread(void *param) noexcept
{
	obs_queue_task(OBS_TASK_UI, runPass, param, false);
}

void ProgramMuter::runPass(void *param) noexcept
{
	const std::unique_ptr<Pass> pass(static_cast<Pass *>(param));
	if (pass->alive.expired()) {
		return;
	}
	ProgramMuter &muter = *pass->muter;
	{
		// First, so that what goes live during the walk asks for another.
		const std::lock_guard lock(muter.mutex_);
		muter.passAsked_ = false;
	}
	if (muter.onAir_) {
		muter.walkAgain();
	} else {
		muter.tellNotices();
		muter.logChanges();
	}
}

} // namespace tapeloop::obs
