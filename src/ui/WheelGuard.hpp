// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <QEvent>
#include <QObject>
#include <QWidget>

namespace tapeloop::ui {

// A wheel turned over a guarded setting does not change it while it lacks the focus, nor
// give it the focus: scrolling past could cut the buffers short in the middle of a match,
// or move the replay above or below a keyer, or an overlay, unnoticed.
class WheelGuard : public QObject {
public:
	using QObject::QObject;

	void guard(QWidget &setting)
	{
		setting.setFocusPolicy(Qt::StrongFocus);
		setting.installEventFilter(this);
	}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		return event->type() == QEvent::Wheel && !static_cast<QWidget *>(watched)->hasFocus();
	}
};

} // namespace tapeloop::ui
