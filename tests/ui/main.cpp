// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include <catch2/catch_session.hpp>

#include <QApplication>

#ifdef _WIN32
#include <QAbstractEventDispatcher>

#include <qpa/qwindowsysteminterface.h>
#endif

#ifdef TAPELOOP_QT_DIR
#include <catch2/catch_test_macros.hpp>

#include <QDir>
#include <QLibraryInfo>

// Qt finds its own folder from where its DLL was loaded.
TEST_CASE("the dock runs on the Qt of obs-deps")
{
	const QString loaded = QLibraryInfo::path(QLibraryInfo::PrefixPath);
	CAPTURE(loaded.toStdString(), qVersion());
	CHECK(QDir(loaded) == QDir(QStringLiteral(TAPELOOP_QT_DIR)));
	CHECK(QString(qVersion()) == QT_VERSION_STR);
}
#endif

int main(int argc, char *argv[])
{
	// Only the tests tagged [picture] or [window] show anything, and only on Windows: ctest
	// gives them the platform OBS runs on. The rest need no display.
#ifdef _WIN32
	// The Qt of obs-deps comes without the offscreen platform. The minimal one shows
	// nothing either, but its screen is small and it has no fonts unless asked.
	if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
		qputenv("QT_QPA_PLATFORM", "minimal:enable_fonts");
	}
#else
	qputenv("QT_QPA_PLATFORM", "offscreen");
#endif
	QApplication app(argc, argv);
#ifdef _WIN32
	// Under the minimal platform, Qt's event loop on Windows leaves out what the platform
	// reports, such as an activation, until a window is next shown. On Linux it does not.
	if (QApplication::platformName() == "minimal") {
		QObject::connect(QAbstractEventDispatcher::instance(), &QAbstractEventDispatcher::awake, &app,
				 [] { QWindowSystemInterface::flushWindowSystemEvents(); });
	}
#endif
	// The same style on every system. OBS uses Fusion only on Linux and the system's own style
	// on Windows, so what the dock does in that one is not tested here.
	QApplication::setStyle("Fusion");
	return Catch::Session().run(argc, argv);
}
