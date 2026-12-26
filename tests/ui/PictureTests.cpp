// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "FakeBackend.hpp"
#include "FakeSurface.hpp"
#include "ui/PlayerPicture.hpp"

#include <catch2/catch_test_macros.hpp>

#include <QApplication>
#include <QScreen>
#include <QWidget>
#include <QWindow>

#include <cmath>
#include <memory>

using tapeloop::test::FakeBackend;
using tapeloop::test::FakeSurface;
using tapeloop::test::SurfaceLog;
using tapeloop::ui::PlayerPicture;

namespace {

// Lets a test take its native window down while the widgets stay.
class Host : public QWidget {
public:
	using QWidget::destroy;
};

uint32_t pixels(const QWidget &widget, int length)
{
	return static_cast<uint32_t>(std::lround(length * widget.devicePixelRatio()));
}

// The platform puts a window on screen after show() returns, and says so in an expose
// event.
void showOnScreen(QWidget &window)
{
	window.show();
	QApplication::processEvents();
	REQUIRE(window.windowHandle()->isExposed());
}

} // namespace

TEST_CASE("the picture draws while shown with a size and follows the widget", "[ui][picture]")
{
	FakeBackend backend;
	QWidget window;
	window.resize(400, 300);
	auto *picture = new PlayerPicture(backend.pictureSurface(), &window);
	picture->setGeometry(0, 0, 320, 180);
	const SurfaceLog &log = backend.surface;
	CHECK(log.attaches == 0);

	showOnScreen(window);
	REQUIRE(log.attached);
	CHECK(log.enabled);
	CHECK(log.window == picture->winId());
	CHECK(log.width == pixels(*picture, 320));
	CHECK(log.height == pixels(*picture, 180));

	picture->resize(200, 100);
	CHECK(log.width == pixels(*picture, 200));
	CHECK(log.height == pixels(*picture, 100));

	picture->hide();
	CHECK_FALSE(log.enabled);
	CHECK(log.attached);
	picture->show();
	CHECK(log.enabled);

	// Minimized, Qt hides the window's children without taking them off screen.
	window.showMinimized();
	CHECK(picture->isVisible());
	CHECK_FALSE(log.enabled);
	window.showNormal();
	CHECK(log.enabled);

	// Drawing nothing at no size.
	picture->resize(0, 0);
	CHECK_FALSE(log.enabled);
	picture->resize(160, 90);
	CHECK(log.enabled);
	CHECK(log.width == pixels(*picture, 160));

	CHECK(log.attaches == 1);
	CHECK(log.detaches == 0);
	delete picture;
	CHECK(log.detaches == 1);
	CHECK(log.destroyed);
	CHECK(log.misuses == 0);
}

TEST_CASE("the picture follows its window to another screen and a new resolution", "[ui][picture]")
{
	SurfaceLog log;
	QWidget window;
	window.resize(400, 300);
	auto *picture = new PlayerPicture(std::make_unique<FakeSurface>(log), &window);
	picture->setGeometry(0, 0, 320, 180);
	showOnScreen(window);
	REQUIRE(log.attached);
	QWindow *native = picture->windowHandle();
	REQUIRE(native);
	QScreen *screen = native->screen();
	REQUIRE(screen);

	// Either changes the pixel ratio, and so the size in device pixels, with no resize of
	// the widget. The offscreen platform has one screen of one ratio, so only the size the
	// surface is given again can be checked.
	int resizes = log.resizes;
	Q_EMIT native->screenChanged(screen);
	CHECK(log.resizes == resizes + 1);
	resizes = log.resizes;
	Q_EMIT screen->logicalDotsPerInchChanged(screen->logicalDotsPerInch());
	QApplication::processEvents();
	CHECK(log.resizes == resizes + 1);
	CHECK(log.width == pixels(*picture, 320));
	CHECK(log.height == pixels(*picture, 180));
	CHECK(log.attaches == 1);
	CHECK(log.misuses == 0);
}

TEST_CASE("the picture takes the color space of the screen it is on", "[ui][picture]")
{
	SurfaceLog log;
	QWidget first;
	first.resize(400, 300);
	auto *dock = new QWidget(&first);
	dock->resize(400, 300);
	auto *picture = new PlayerPicture(std::make_unique<FakeSurface>(log), dock);
	picture->setGeometry(0, 0, 320, 180);
	showOnScreen(first);
	REQUIRE(log.attached);

	// The offscreen platform has one screen, so only that it is asked for again can be
	// checked.
	int updates = log.colorSpaceUpdates;
	first.move(first.pos() + QPoint(50, 40));
	QApplication::processEvents();
	CHECK(log.colorSpaceUpdates > updates);

	updates = log.colorSpaceUpdates;
	Q_EMIT picture->windowHandle()->screenChanged(picture->windowHandle()->screen());
	CHECK(log.colorSpaceUpdates > updates);

	// Floated, a dock is a window of its own, and docked again it is in another one.
	QWidget second;
	second.resize(400, 300);
	showOnScreen(second);
	for (QWidget *parent : {static_cast<QWidget *>(nullptr), &second}) {
		dock->setParent(parent);
		dock->show();
		QApplication::processEvents();
		REQUIRE(log.attached);
		QWidget *host = picture->window();
		CHECK(host != &first);

		updates = log.colorSpaceUpdates;
		host->move(host->pos() + QPoint(50, 40));
		QApplication::processEvents();
		CHECK(log.colorSpaceUpdates > updates);
	}

	// The window it left is not its own any more.
	updates = log.colorSpaceUpdates;
	first.move(first.pos() + QPoint(50, 40));
	QApplication::processEvents();
	CHECK(log.colorSpaceUpdates == updates);
	CHECK(log.misuses == 0);
}

TEST_CASE("the picture waits for its window to be on screen", "[ui][picture]")
{
	SurfaceLog log;
	QWidget window;
	window.resize(400, 300);
	auto *picture = new PlayerPicture(std::make_unique<FakeSurface>(log), &window);
	picture->setGeometry(0, 0, 320, 180);
	window.show();
	REQUIRE(picture->isVisible());
	REQUIRE_FALSE(picture->windowHandle()->isExposed());
	CHECK(log.attaches == 0);

	// Nothing else happens to the widget: the expose event alone attaches it.
	QApplication::processEvents();
	REQUIRE(picture->windowHandle()->isExposed());
	CHECK(log.attaches == 1);
	CHECK(log.attached);
	CHECK(log.enabled);
	CHECK(log.width == pixels(*picture, 320));
	CHECK(log.misuses == 0);
}

TEST_CASE("the picture waits for a size before it draws", "[ui][picture]")
{
	SurfaceLog log;
	QWidget window;
	window.resize(400, 300);
	auto *picture = new PlayerPicture(std::make_unique<FakeSurface>(log), &window);
	// Its native window comes first: Windows makes one asked for with no size 160 by 160,
	// and Qt gives the widget that size.
	picture->winId();
	picture->setGeometry(0, 0, 0, 0);
	showOnScreen(window);
	REQUIRE(picture->size().isEmpty());
	CHECK(log.attaches == 0);

	// A native window with no size is not on screen until the platform has its new one.
	picture->resize(100, 50);
	QApplication::processEvents();
	REQUIRE(log.attached);
	CHECK(log.enabled);
	CHECK(log.width == pixels(*picture, 100));
	CHECK(log.misuses == 0);
}

TEST_CASE("the picture lets go of a window before it goes", "[ui][picture]")
{
	SurfaceLog log;
	Host window;
	window.resize(400, 300);
	auto *picture = new PlayerPicture(std::make_unique<FakeSurface>(log), &window);
	picture->setGeometry(0, 0, 320, 180);
	showOnScreen(window);
	REQUIRE(log.attached);
	const WId first = picture->winId();
	bool windowThere = false;
	log.onDetach = [&] {
		windowThere = picture->windowHandle() && picture->windowHandle()->handle();
	};

	// Taking the window down takes down the picture's native window with it.
	window.hide();
	window.destroy();
	CHECK_FALSE(log.attached);
	CHECK(log.detaches == 1);
	CHECK(windowThere);
	showOnScreen(window);
	REQUIRE(log.attached);
	CHECK(log.attaches == 2);
	CHECK(log.window == picture->winId());
	CHECK(log.window != first);

	windowThere = false;
	delete picture;
	CHECK(log.detaches == 2);
	CHECK(windowThere);
	CHECK(log.destroyed);
	CHECK(log.misuses == 0);
}

TEST_CASE("a surface that refuses a window is asked again when the picture is shown", "[ui][picture]")
{
	SurfaceLog log;
	log.refuse = true;
	QWidget window;
	window.resize(400, 300);
	auto *picture = new PlayerPicture(std::make_unique<FakeSurface>(log), &window);
	picture->setGeometry(0, 0, 320, 180);
	showOnScreen(window);
	CHECK(log.attaches == 1);
	CHECK_FALSE(log.attached);
	picture->resize(200, 100);
	CHECK(log.attaches == 1);

	log.refuse = false;
	picture->hide();
	picture->show();
	CHECK(log.attaches == 2);
	CHECK(log.attached);
	CHECK(log.misuses == 0);
}

TEST_CASE("without a player the picture stays blank", "[ui][picture]")
{
	FakeBackend backend;
	backend.picture = false;
	CHECK_FALSE(backend.pictureSurface());
	QWidget window;
	auto *picture = new PlayerPicture(backend.pictureSurface(), &window);
	picture->setGeometry(0, 0, 320, 180);
	window.show();
	picture->resize(100, 50);
	picture->hide();
	CHECK(backend.surface.attaches == 0);
}
