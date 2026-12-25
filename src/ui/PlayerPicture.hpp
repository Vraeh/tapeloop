// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "ui/PictureSurface.hpp"

#include <QPointer>
#include <QScreen>
#include <QWidget>
#include <QWindow>

#include <memory>

namespace tapeloop::ui {

// The replay player's picture: a native window the surface draws into while the widget
// is shown, on screen and has a size, in device pixels, which change with the widget's
// size, its window's screen and that screen's resolution, and in the color space of the
// screen it is on, as OBS's own displays do. Hidden, minimized or empty, the surface is
// disabled, so the picture costs nothing; it is attached again when the native window is
// replaced, and detached before the window goes. Without a surface it stays blank.
class PlayerPicture : public QWidget {
public:
	explicit PlayerPicture(std::unique_ptr<PictureSurface> surface, QWidget *parent = nullptr);
	~PlayerPicture() override;

	PlayerPicture(const PlayerPicture &) = delete;
	PlayerPicture &operator=(const PlayerPicture &) = delete;
	PlayerPicture(PlayerPicture &&) = delete;
	PlayerPicture &operator=(PlayerPicture &&) = delete;

	// The surface paints the window, not Qt.
	QPaintEngine *paintEngine() const override { return nullptr; }

protected:
	bool event(QEvent *event) override;
	bool eventFilter(QObject *watched, QEvent *event) override;
	bool nativeEvent(const QByteArray &type, void *message, qintptr *result) override;
	void showEvent(QShowEvent *event) override;
	void hideEvent(QHideEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;
	void paintEvent(QPaintEvent *event) override;

private:
	// Brings the surface in line with the widget: attached once it is shown with a size
	// and its window is on screen, then resized with it, given the color space of its
	// screen and enabled only while it can be seen.
	void sync();
	void detach() noexcept;
	void watchWindow();
	void watchScreen();

	std::unique_ptr<PictureSurface> surface_;
	QPointer<QWindow> window_;
	QPointer<QScreen> screen_;
	// Qt keeps a minimized widget visible, so what was last shown or hidden is kept here.
	bool shown_ = false;
	bool attached_ = false;
	// A surface that refused a window is asked again only when the widget is next shown.
	bool refused_ = false;
};

} // namespace tapeloop::ui
