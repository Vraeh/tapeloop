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

// A native window the surface draws into. The surface is disabled while the widget is
// hidden, minimized or empty, so that it costs nothing, and detached before the native
// window goes or is replaced. Without a surface it stays blank.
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
	// Brings the surface in line with the widget and its screen.
	void sync();
	void detach() noexcept;
	void watchWindow();
	void watchScreen();

	std::unique_ptr<PictureSurface> surface_;
	QPointer<QWindow> window_;
	QPointer<QScreen> screen_;
	// Qt keeps a minimized widget visible, so what was last shown or hidden is kept
	// here.
	bool shown_ = false;
	bool attached_ = false;
	// A surface that refused a window is asked again only when the widget is next
	// shown.
	bool refused_ = false;
};

} // namespace tapeloop::ui
