// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/ProgramMuter.hpp"

#include "obs/ProgramWalk.hpp"
#include "obs/SourceLookup.hpp"

#include <util/base.h>

#include <iterator>
#include <new>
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

} // namespace

struct ProgramMuter::Pass {
	std::weak_ptr<int> alive;
	ProgramMuter *muter = nullptr;
};

ProgramMuter::ProgramMuter(uint32_t airChannel) : policy_(*this), airChannel_(airChannel) {}

ProgramMuter::~ProgramMuter()
{
	// No pass is asked for after this, and those that wait find the muter gone.
	release();
	alive_.reset();
}

void ProgramMuter::start() noexcept
{
	onAir_ = true;
	const std::vector<WalkedSource> walked = walk();
	tellNotices();
	try {
		policy_.start(walked);
		// NOLINTNEXTLINE(bugprone-empty-catch): the airing has begun all the same, and the next poll mutes the rest.
	} catch (...) {
	}
	logChanges();
}

void ProgramMuter::walkAgain() noexcept
{
	const std::vector<WalkedSource> walked = walk();
	tellNotices();
	try {
		policy_.walkAgain(walked);
		// NOLINTNEXTLINE(bugprone-empty-catch): the next poll walks again.
	} catch (...) {
	}
	logChanges();
}

bool ProgramMuter::restore() noexcept
{
	onAir_ = false;
	const std::vector<WalkedSource> walked = walk();
	tellNotices();
	const bool mutesInFile = policy_.restore(walked);
	logChanges();
	return mutesInFile;
}

void ProgramMuter::poll() noexcept
{
	if (onAir_) {
		walkAgain();
		return;
	}
	tellNotices();
	logChanges();
}

void ProgramMuter::release() noexcept
{
	onAir_ = false;
	// This waits for a handler that is running, and none runs after it.
	for (auto &[uuid, listener] : listeners_) {
		listener.connection.Disconnect();
		listener.signals = nullptr;
	}
	// The program can have been given back over a mute that waits here.
	tellNotices();
	listeners_.clear();
	try {
		policy_.load({}, {});
		// NOLINTNEXTLINE(bugprone-empty-catch): what it still has are UUIDs of sources that are gone.
	} catch (...) {
	}
	logChanges();
}

std::optional<SourceState> ProgramMuter::state(const std::string &uuid) noexcept
{
	const OBSSourceAutoRelease source = presentSource(uuid);
	if (!source) {
		return std::nullopt;
	}
	std::optional<SourceState> state(std::in_place);
	state->muted = obs_source_muted(source);
	try {
		if (const char *name = obs_source_get_name(source)) {
			state->name = name;
		}
		// NOLINTNEXTLINE(bugprone-empty-catch): it is there all the same, without its name.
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

// Without memory for it the walk is empty, and what is held is still given back.
std::vector<WalkedSource> ProgramMuter::walk() noexcept
{
	dropListenersOfGone();
	// Nothing was muted since the collection came.
	if (!onAir_ && listeners_.empty()) {
		return {};
	}
	try {
		const std::vector<OBSSourceAutoRelease> sources = programSources(airChannel_);
		// All of them before the first is looked at, so that a change after that is heard.
		for (const OBSSourceAutoRelease &source : sources) {
			listenTo(source);
		}
		std::vector<WalkedSource> walked;
		walked.reserve(sources.size());
		for (const OBSSourceAutoRelease &source : sources) {
			walked.push_back(walkedSource(source));
		}
		return walked;
	} catch (...) {
		return {};
	}
}

void ProgramMuter::listenTo(obs_source_t *source)
{
	signal_handler_t *signals = obs_source_get_signal_handler(source);
	Listener &listener = listeners_[obs_source_get_uuid(source)];
	if (listener.signals == signals) {
		return;
	}
	listener.muter = this;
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
	if (!pass->alive.expired()) {
		pass->muter->tellNotices();
		pass->muter->logChanges();
	}
}

} // namespace tapeloop::obs
