// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "ui/MiniPlayer.hpp"

#include "ui/PlayerPicture.hpp"

#include <QEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <utility>

namespace tapeloop::ui {
namespace {

constexpr int kRefreshMs = 100;
// About a frame at 60 fps.
constexpr int kSeekDelayMs = 16;
constexpr int kSeekStepMs = 100;
constexpr int kSeekPageMs = 1000;

template<typename Function> void guarded(Function &&function) noexcept
{
	try {
		function();
	} catch (...) {
	}
}

int milliseconds(Nanoseconds time)
{
	const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(time).count();
	return static_cast<int>(std::clamp<int64_t>(ms, 0, std::numeric_limits<int>::max()));
}

QString seconds(Nanoseconds time)
{
	return QString::number(static_cast<double>(milliseconds(time)) / 1000.0, 'f', 1);
}

bool isSliderKey(int key)
{
	switch (key) {
	case Qt::Key_Left:
	case Qt::Key_Right:
	case Qt::Key_Up:
	case Qt::Key_Down:
	case Qt::Key_PageUp:
	case Qt::Key_PageDown:
	case Qt::Key_Home:
	case Qt::Key_End:
		return true;
	default:
		return false;
	}
}

// Keeps the picture at 16:9 of the width it is given.
class PictureFrame : public QWidget {
public:
	explicit PictureFrame(QWidget *parent) : QWidget(parent)
	{
		QSizePolicy policy(QSizePolicy::Preferred, QSizePolicy::Preferred);
		policy.setHeightForWidth(true);
		setSizePolicy(policy);
	}

	bool hasHeightForWidth() const override { return true; }
	int heightForWidth(int width) const override { return width * 9 / 16; }
	QSize sizeHint() const override { return {320, 180}; }
};

} // namespace

MiniPlayer::MiniPlayer(DockBackend &backend, const TextLookup &text, PlayerShows shows, QWidget *parent)
	: QWidget(parent),
	  backend_(backend),
	  text_(text),
	  shows_(shows)
{
	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(0, 0, 0, 0);
	if (shows_ != PlayerShows::Controls) {
		auto *frame = new PictureFrame(this);
		frame->setObjectName("pictureFrame");
		auto *frameLayout = new QVBoxLayout(frame);
		frameLayout->setContentsMargins(0, 0, 0, 0);
		picture_ = new PlayerPicture(backend_.pictureSurface(), frame);
		picture_->setObjectName("picture");
		frameLayout->addWidget(picture_);
		layout->addWidget(frame, 1);
	}
	if (shows_ == PlayerShows::Picture) {
		return;
	}

	controls_ = new QWidget(this);
	controls_->setObjectName("playerControls");
	position_ = new QSlider(Qt::Horizontal, controls_);
	position_->setObjectName("position");
	position_->setAccessibleName(text_("Dock.Player.Position"));
	position_->setToolTip(text_("Dock.Player.Position"));
	position_->setRange(0, 0);
	position_->setSingleStep(kSeekStepMs);
	position_->setPageStep(kSeekPageMs);
	state_ = new QLabel(controls_);
	state_->setObjectName("playerState");
	state_->setTextFormat(Qt::PlainText);

	auto *moving = new QHBoxLayout;
	moving->addWidget(addScrubButton("scrubBackward", "Dock.Player.ScrubBackward", "Dock.Player.ScrubBackward.Name",
					 PlayerControl::ScrubBackward));
	moving->addWidget(addButton("previousFrame", "Dock.Player.PreviousFrame", "Dock.Player.PreviousFrame.Name",
				    PlayerControl::PreviousFrame));
	playPause_ = addButton("playPause", "Dock.Player.Play", "Dock.Player.PlayPause", PlayerControl::PlayPause);
	moving->addWidget(playPause_);
	moving->addWidget(addButton("nextFrame", "Dock.Player.NextFrame", "Dock.Player.NextFrame.Name",
				    PlayerControl::NextFrame));
	moving->addWidget(addScrubButton("scrubForward", "Dock.Player.ScrubForward", "Dock.Player.ScrubForward.Name",
					 PlayerControl::ScrubForward));
	auto *speed = new QHBoxLayout;
	speed->addWidget(
		addButton("reverse", "Dock.Player.Reverse", "Dock.Player.Reverse.Name", PlayerControl::Reverse));
	speed->addWidget(addButton("slower", "Dock.Player.Slower", "Dock.Player.Slower.Name", PlayerControl::Slower));
	speed->addWidget(addButton("normalSpeed", "Dock.Player.NormalSpeed", "Dock.Player.NormalSpeed.Name",
				   PlayerControl::NormalSpeed));
	speed->addWidget(addButton("faster", "Dock.Player.Faster", "Dock.Player.Faster.Name", PlayerControl::Faster));

	auto *controlsLayout = new QVBoxLayout(controls_);
	controlsLayout->setContentsMargins(0, 0, 0, 0);
	controlsLayout->addWidget(position_);
	controlsLayout->addWidget(state_);
	controlsLayout->addLayout(moving);
	controlsLayout->addLayout(speed);
	layout->addWidget(controls_);

	// The slider first, then the buttons as they read.
	QWidget *previous = position_;
	for (QPushButton *button : buttons_) {
		setTabOrder(previous, button);
		previous = button;
	}

	seekTimer_ = new QTimer(this);
	seekTimer_->setSingleShot(true);
	connect(seekTimer_, &QTimer::timeout, this, [this] { sendSeek(); });
	// A drag changes the value with every move of the mouse, far more often than the
	// player can show. The timer is not started again while it runs, so that the player
	// follows a drag that never pauses.
	connect(position_, &QSlider::valueChanged, this, [this](int ms) {
		if (heldClip_ && *heldClip_ != shownClip_) {
			return;
		}
		pendingSeek_ = ms;
		if (!seekTimer_->isActive()) {
			seekTimer_->start(kSeekDelayMs);
		}
	});
	connect(position_, &QSlider::sliderReleased, this, [this] { sendSeek(); });
	// The slider lets go when it is disabled, but goes on with the same drag once it is
	// enabled again, so only the mouse says how long it is held.
	position_->installEventFilter(this);
	timer_ = new QTimer(this);
	connect(timer_, &QTimer::timeout, this, [this] { refresh(); });
	refresh();
}

MiniPlayer::~MiniPlayer()
{
	releaseScrub();
}

QPushButton *MiniPlayer::newButton(const char *name, const char *label, const char *accessible)
{
	auto *button = new QPushButton(text_(label), controls_);
	button->setObjectName(name);
	button->setAccessibleName(text_(accessible));
	button->setToolTip(text_(accessible));
	buttons_.push_back(button);
	return button;
}

QPushButton *MiniPlayer::addButton(const char *name, const char *label, const char *accessible, PlayerControl control)
{
	QPushButton *button = newButton(name, label, accessible);
	connect(button, &QPushButton::clicked, this, [this, control] { this->control(control, true); });
	return button;
}

QPushButton *MiniPlayer::addScrubButton(const char *name, const char *label, const char *accessible,
					PlayerControl control)
{
	QPushButton *button = newButton(name, label, accessible);
	// Qt lets go of a held button when the pointer leaves it or it is disabled, but not
	// when it loses focus to another window while Space holds it.
	button->installEventFilter(this);
	connect(button, &QPushButton::pressed, this, [this, control] {
		releaseScrub();
		scrubbing_ = control;
		this->control(control, true);
	});
	connect(button, &QPushButton::released, this, [this, control] {
		if (scrubbing_ == control) {
			releaseScrub();
		}
	});
	return button;
}

void MiniPlayer::control(PlayerControl control, bool pressed) noexcept
{
	// The player takes both in the order they were made.
	sendSeek();
	guarded([&] { backend_.controlPlayer(control, pressed); });
	refresh();
}

void MiniPlayer::releaseScrub() noexcept
{
	if (!scrubbing_) {
		return;
	}
	const PlayerControl held = *scrubbing_;
	scrubbing_.reset();
	guarded([&] { backend_.controlPlayer(held, false); });
}

void MiniPlayer::sendSeek() noexcept
{
	if (!pendingSeek_) {
		return;
	}
	const int ms = *std::exchange(pendingSeek_, std::nullopt);
	guarded([&] {
		seekTimer_->stop();
		backend_.seekPlayer(std::chrono::milliseconds(ms), shownClip_);
	});
}

uint64_t MiniPlayer::playerClip() const noexcept
{
	uint64_t clip = shownClip_;
	guarded([&] { clip = backend_.player().clip; });
	return clip;
}

void MiniPlayer::refresh()
{
	if (!controls_) {
		return;
	}
	guarded([this] {
		const DockPlayer player = backend_.player();
		if (!player.loaded) {
			releaseScrub();
		}
		// Before the slider is disabled, which lets go of a drag.
		if (!player.loaded || player.clip != shownClip_) {
			pendingSeek_.reset();
		}
		shownClip_ = player.clip;
		for (QPushButton *button : buttons_) {
			button->setEnabled(player.loaded);
		}
		position_->setEnabled(player.loaded);
		const QString action = text_(player.playing ? "Dock.Player.Pause" : "Dock.Player.Play");
		playPause_->setText(action);
		// Assistive technology hears of every name and description set, changed or not.
		if (playPause_->accessibleName() != action) {
			playPause_->setAccessibleName(action);
		}
		{
			const QSignalBlocker block(position_);
			position_->setRange(0, milliseconds(player.length));
			// Neither a drag in progress nor a place the player was not asked for yet is
			// pulled back to where the player was.
			if (!position_->isSliderDown() && !pendingSeek_) {
				position_->setValue(milliseconds(player.position));
			}
		}
		// The slider's own value is read as a bare number of milliseconds.
		const QString position = player.loaded ? text_("Dock.Player.Position.Description")
								 .arg(seconds(player.position), seconds(player.length))
						       : QString();
		if (position_->accessibleDescription() != position) {
			position_->setAccessibleDescription(position);
		}
		if (!player.loaded) {
			state_->setText(text_("Dock.Player.Empty"));
			return;
		}
		const QString speed = QString::number(static_cast<double>(std::abs(player.rate)) / 1000.0, 'g', 3);
		state_->setText(text_("Dock.Player.State")
					.arg(text_(player.onAir ? "Dock.Player.OnAir" : "Dock.Player.Cued"),
					     text_(player.playing ? "Dock.Player.Playing" : "Dock.Player.Paused"),
					     text_(player.rate < 0 ? "Dock.Player.SpeedReverse" : "Dock.Player.Speed")
						     .arg(speed),
					     seconds(player.position), seconds(player.length)));
	});
}

void MiniPlayer::showEvent(QShowEvent *event)
{
	QWidget::showEvent(event);
	if (timer_) {
		refresh();
		timer_->start(kRefreshMs);
	}
}

void MiniPlayer::hideEvent(QHideEvent *event)
{
	QWidget::hideEvent(event);
	sendSeek();
	// A disabled slider takes no release and goes on with its drag once it is enabled, so the
	// clip it was pressed in is still needed.
	if (heldClip_ && position_->isEnabled()) {
		// The release may never come, and would leave the slider down, or paging by itself
		// from a press on its groove. Only a release has QSlider end its drag.
		const QPointF at = position_->rect().center();
		QMouseEvent release(QEvent::MouseButtonRelease, at, position_->mapToGlobal(at), Qt::LeftButton,
				    Qt::NoButton, Qt::NoModifier);
		position_->event(&release);
		heldClip_.reset();
	}
	releaseScrub();
	if (timer_) {
		timer_->stop();
	}
}

bool MiniPlayer::eventFilter(QObject *watched, QEvent *event)
{
	if (watched == position_) {
		const QEvent::Type type = event->type();
		if (type == QEvent::MouseButtonPress || type == QEvent::MouseButtonDblClick) {
			const auto *mouse = static_cast<QMouseEvent *>(event);
			if (mouse->buttons() == mouse->button()) {
				heldClip_ = playerClip();
			}
		} else if (type == QEvent::MouseButtonRelease &&
			   static_cast<QMouseEvent *>(event)->buttons() == Qt::NoButton) {
			heldClip_.reset();
		} else if (type == QEvent::KeyPress) {
			const auto *key = static_cast<QKeyEvent *>(event);
			if (isSliderKey(key->key())) {
				// The key may have gone down before the slider had the focus.
				if (!key->isAutoRepeat() || !keyClip_) {
					keyClip_ = playerClip();
				} else if (*keyClip_ != shownClip_) {
					// Held on, End would send one clip after another to its end.
					return true;
				}
			}
		}
	} else if (event->type() == QEvent::FocusOut && scrubbing_) {
		auto *button = qobject_cast<QPushButton *>(watched);
		if (button && button->isDown()) {
			button->setDown(false);
		}
		releaseScrub();
	}
	return QWidget::eventFilter(watched, event);
}

} // namespace tapeloop::ui
