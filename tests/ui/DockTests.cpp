// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "FakeBackend.hpp"
#include "LocaleText.hpp"

#include "core/ReplayLibrary.hpp"
#include "ui/AirSettingsDialog.hpp"
#include "ui/SourceSettingsDialog.hpp"
#include "ui/TapeloopDock.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QKeyEvent>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QMessageBox>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFocusEvent>
#include <QPointer>
#include <QProxyStyle>
#include <QPushButton>
#include <QListWidget>
#include <QMimeData>
#include <QMouseEvent>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSlider>
#include <QSpinBox>
#include <QStyle>
#include <QStyleOptionComboBox>
#include <QStyleOptionFrame>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTextDocument>
#include <QTimer>
#include <QWheelEvent>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AirAudioMode;
using tapeloop::AirMediaKind;
using tapeloop::AirRefusal;
using tapeloop::AirSettings;
using tapeloop::AirSilence;
using tapeloop::BufferSettings;
using tapeloop::PlayerPlace;
using tapeloop::PlayerShows;
using tapeloop::ExportFormat;
using tapeloop::ReplayAudioSource;
using tapeloop::ReplayResolution;
using tapeloop::ReplayState;
using tapeloop::ResolutionMode;
using tapeloop::SourceSettings;
using tapeloop::test::FakeBackend;
using tapeloop::test::localeText;
using tapeloop::ui::AirSettingsDialog;
using tapeloop::ui::AudioSourceChoice;
using tapeloop::ui::DockMutedSource;
using tapeloop::ui::DockSource;
using tapeloop::ui::PlayerControl;
using tapeloop::ui::ReplaySound;
using tapeloop::ui::SourceState;
using tapeloop::ui::TapeloopDock;

namespace {

void addSources(FakeBackend &backend)
{
	backend.shown = {
		{"uuid-camera-1", "Camera 1", false, SourceState::Stopped, 0s, 0},
		{"uuid-camera-2", "Camera 2", false, SourceState::Stopped, 0s, 0},
		{"uuid-scoreboard", "Scoreboard", false, SourceState::Stopped, 0s, 0},
	};
}

void addRunningSources(FakeBackend &backend, int count)
{
	for (int i = 0; i < count; ++i) {
		const std::string name = "Camera " + std::to_string(i);
		backend.shown.push_back({name, name, false, SourceState::Running, 0s, 0});
		backend.current.sources[name].selected = true;
	}
}

// Qt hands a drop only to the target of a drag it runs itself, which a test cannot start
// without blocking in its loop, so the drop goes straight to the table's own handler.
struct TableDrop : QTableWidget {
	static constexpr auto handler = &TableDrop::dropEvent;
};

// The style of the whole application, as OBS sets it, until the end of a test.
class ApplicationStyle {
public:
	explicit ApplicationStyle(const QString &name) { REQUIRE(QApplication::setStyle(name)); }
	~ApplicationStyle() { QApplication::setStyle(before_); }
	ApplicationStyle(const ApplicationStyle &) = delete;
	ApplicationStyle &operator=(const ApplicationStyle &) = delete;

private:
	const QString before_ = QApplication::style()->name();
};

// The style sheet of the whole application, as OBS sets its theme, until the end of a test.
class ApplicationStyleSheet {
public:
	explicit ApplicationStyleSheet(const QString &sheet) { qApp->setStyleSheet(sheet); }
	~ApplicationStyleSheet() { qApp->setStyleSheet({}); }
	ApplicationStyleSheet(const ApplicationStyleSheet &) = delete;
	ApplicationStyleSheet &operator=(const ApplicationStyleSheet &) = delete;
};

// The room OBS's own theme gives a control with the largest font and spacing it offers.
constexpr auto kThemeMeasures = R"(
QWidget { font-size: 12pt; }
QComboBox, QSpinBox, QDoubleSpinBox, QLineEdit { height: 28px; padding: 5px 9px; border: 1px solid; }
QPushButton { height: 28px; padding: 5px 18px; border: 1px solid; }
QComboBox, QSpinBox, QDoubleSpinBox, QPushButton, QCheckBox { margin-top: 2px; margin-bottom: 2px; }
QGroupBox { padding-top: 38px; padding-bottom: 5px; margin-bottom: 4px; }
QGroupBox::title { subcontrol-origin: margin; }
)";

// The same font with the spacing the theme starts with.
constexpr auto kThemeNormalSpacing = R"(
QWidget { font-size: 12pt; }
QComboBox, QSpinBox, QDoubleSpinBox, QLineEdit { height: 26px; padding: 4px 8px; border: 1px solid; }
QPushButton { height: 26px; padding: 4px 16px; border: 1px solid; }
QComboBox, QSpinBox, QDoubleSpinBox, QPushButton, QCheckBox { margin-top: 2px; margin-bottom: 2px; }
QGroupBox { padding-top: 34px; padding-bottom: 4px; margin-bottom: 4px; }
QGroupBox::title { subcontrol-origin: margin; }
)";

// The texts as in a language that needs 1.4 times as many letters.
tapeloop::ui::TextLookup longerText()
{
	return [text = localeText()](const char *key) {
		QStringList lines = text(key).split('\n');
		for (QString &line : lines) {
			line += QString(line.size() * 2 / 5, 'e');
		}
		return lines.join('\n');
	};
}

// The dialog has no Q_OBJECT, so it is found as a QDialog.
tapeloop::ui::SourceSettingsDialog *sourceDialog(const QWidget &dock)
{
	return static_cast<tapeloop::ui::SourceSettingsDialog *>(dock.findChild<QDialog *>("sourceSettingsDialog"));
}

AirSettingsDialog *airDialog(const QWidget &dock)
{
	return static_cast<AirSettingsDialog *>(dock.findChild<QDialog *>("airSettingsDialog"));
}

// Throws from the calls a test says fail.
class FailingBackend : public FakeBackend {
public:
	bool sourcesFail = false;
	bool settingsFail = false;
	bool cacheFails = false;
	bool encodersFail = false;
	bool replaysFail = false;
	bool runningFails = false;
	bool mutedFails = false;
	bool markFails = false;
	bool nextAudioFails = false;
	bool airFails = false;
	bool logFails = false;

	std::vector<DockSource> sources() const override
	{
		failIf(sourcesFail);
		return FakeBackend::sources();
	}
	BufferSettings settings() const override
	{
		failIf(settingsFail);
		return FakeBackend::settings();
	}
	tapeloop::DecodedCacheBounds decodedCacheBounds() const override
	{
		failIf(cacheFails);
		return FakeBackend::decodedCacheBounds();
	}
	std::vector<tapeloop::ui::EncoderChoice> encoderChoices() const override
	{
		failIf(encodersFail);
		return FakeBackend::encoderChoices();
	}
	std::vector<tapeloop::ui::DockReplay> replays(const std::string &tag = {}) const override
	{
		failIf(replaysFail);
		return FakeBackend::replays(tag);
	}
	bool running() const override
	{
		failIf(runningFails);
		return FakeBackend::running();
	}
	std::vector<DockMutedSource> mutedForReplay() const override
	{
		failIf(mutedFails);
		return FakeBackend::mutedForReplay();
	}
	void leaveMuted(const std::string &uuid, bool leave) override
	{
		failIf(markFails);
		FakeBackend::leaveMuted(uuid, leave);
	}
	AirAudioMode nextAirAudio() const override
	{
		failIf(nextAudioFails);
		return FakeBackend::nextAirAudio();
	}
	void chooseNextAirAudio(AirAudioMode mode) override
	{
		failIf(airFails);
		FakeBackend::chooseNextAirAudio(mode);
	}
	void putOnAir() override
	{
		failIf(airFails);
		FakeBackend::putOnAir();
	}
	void putOnAirWithAudio() override
	{
		failIf(airFails);
		FakeBackend::putOnAirWithAudio();
	}
	void takeOffAir() override
	{
		failIf(airFails);
		FakeBackend::takeOffAir();
	}
	void log(const std::string &message) override
	{
		FakeBackend::log(message);
		failIf(logFails);
	}

private:
	static void failIf(bool fails)
	{
		if (fails) {
			throw std::runtime_error("out of order");
		}
	}
};

template<typename Widget> Widget *child(const QWidget &parent, const char *name)
{
	auto *widget = parent.findChild<Widget *>(name);
	REQUIRE(widget);
	return widget;
}

// The rows of the sources that a replay keeps muted, from top to bottom.
std::vector<const QWidget *> mutedRows(const QWidget &dock)
{
	const QLayout *list = child<QScrollArea>(dock, "mutedSources")->widget()->layout();
	std::vector<const QWidget *> rows;
	for (int i = 0; i < list->count(); ++i) {
		rows.push_back(list->itemAt(i)->widget());
	}
	return rows;
}

// What each of them shows, without the places where a long name may break.
QStringList mutedNames(const QWidget &dock)
{
	QStringList names;
	for (const QWidget *row : mutedRows(dock)) {
		names << child<QLabel>(*row, "mutedName")->text().remove(QChar(0x200B));
	}
	return names;
}

QPushButton *leaveMutedButton(const QWidget &dock, size_t row)
{
	return child<QPushButton>(*mutedRows(dock).at(row), "leaveMuted");
}

using Marks = std::vector<std::pair<std::string, bool>>;

} // namespace

TEST_CASE("the dock lists every source with its selection")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.sources["uuid-camera-2"].selected = true;
	TapeloopDock dock(backend, localeText());

	auto *table = child<QTableWidget>(dock, "sources");
	REQUIRE(table->rowCount() == 3);
	CHECK(table->item(0, 0)->text() == "Camera 1");
	CHECK(table->item(0, 0)->checkState() == Qt::Unchecked);
	CHECK(table->item(1, 0)->checkState() == Qt::Checked);
	CHECK(table->item(2, 0)->text() == "Scoreboard");
}

TEST_CASE("checking a source in the dock selects it")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");

	table->item(0, 0)->setCheckState(Qt::Checked);
	CHECK(backend.current.sources.at("uuid-camera-1").selected);
	table->item(0, 0)->setCheckState(Qt::Unchecked);
	CHECK_FALSE(backend.current.sources.at("uuid-camera-1").selected);
}

TEST_CASE("selected sources show the state of their buffer")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].state = SourceState::Running;
	backend.shown[0].buffered = 42'500ms;
	backend.shown[0].bytes = 50'000'000;
	backend.shown[1].state = SourceState::Failed;
	backend.current.sources["uuid-camera-1"].selected = true;
	backend.current.sources["uuid-camera-2"].selected = true;
	backend.current.sources["uuid-scoreboard"].selected = true;
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");

	CHECK(table->item(0, 2)->text() == "42.5 s, 50.0 MB");
	CHECK(table->item(1, 2)->text() == "Encoder failed");
	CHECK(table->item(2, 2)->text() == "Stopped");

	backend.current.sources["uuid-scoreboard"].selected = false;
	dock.refresh();
	CHECK(table->item(2, 2)->text().isEmpty());
}

TEST_CASE("the advanced settings choose the replay encoder and whether other cards may encode")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *advanced = child<QCheckBox>(dock, "advanced");
	auto *settings = child<QWidget>(dock, "advancedSettings");
	CHECK_FALSE(advanced->isChecked());
	CHECK_FALSE(settings->isVisible());
	advanced->setChecked(true);
	CHECK(settings->isVisible());
	// The switch is saved with the settings.
	CHECK(backend.current.showAdvanced);
	CHECK(backend.settingsChanges == 1);

	auto *encoder = child<QComboBox>(dock, "replayEncoder");
	REQUIRE(encoder->count() == 3);
	CHECK(encoder->currentIndex() == 0);
	CHECK(encoder->itemData(0).toString().isEmpty());
	CHECK(encoder->itemText(1) == "NVIDIA NVENC HEVC");
	encoder->setCurrentIndex(2);
	CHECK(backend.current.replayEncoder == "obs_x264");
	CHECK_FALSE(child<QCheckBox>(dock, "forceH264")->isEnabled());
	// Another offered encoder in the settings, as after a scene collection switch.
	backend.current.replayEncoder = "obs_nvenc_hevc_tex";
	dock.refresh();
	CHECK(encoder->currentData().toString() == "obs_nvenc_hevc_tex");
	encoder->setCurrentIndex(0);
	CHECK(backend.current.replayEncoder.empty());

	auto *otherAdapters = child<QCheckBox>(dock, "otherAdapters");
	CHECK(otherAdapters->isChecked());
	otherAdapters->setChecked(false);
	CHECK_FALSE(backend.current.allowOtherAdapters);

	// A choice that is no longer offered stays shown until another is picked, and keeping
	// replays in H.264 waits while an encoder is chosen.
	auto *forceH264 = child<QCheckBox>(dock, "forceH264");
	CHECK(forceH264->isEnabled());
	backend.current.replayEncoder = "obs_qsv11_v2";
	dock.refresh();
	CHECK(encoder->currentData().toString() == "obs_qsv11_v2");
	CHECK(encoder->count() == 4);
	CHECK(forceH264->parentWidget() == settings);
	CHECK_FALSE(forceH264->isEnabled());

	// The list follows what OBS offers.
	backend.choices.push_back({"obs_qsv11_v2", "QuickSync H.264"});
	dock.refresh();
	CHECK(encoder->count() == 4);
	CHECK(encoder->currentText() == "QuickSync H.264");

	// The switch follows the settings, as after a scene collection switch.
	backend.current.showAdvanced = false;
	dock.refresh();
	CHECK_FALSE(advanced->isChecked());
	CHECK_FALSE(settings->isVisible());
	backend.current.showAdvanced = true;
	dock.refresh();
	CHECK(advanced->isChecked());
	CHECK(settings->isVisible());

	// Tab goes through the advanced settings in the order they show.
	const auto nextFocus = [](QWidget *from) {
		QWidget *next = from->nextInFocusChain();
		// Qt's own parts, as a spin box's line edit, come after their control.
		while (next != from && (!(next->focusPolicy() & Qt::TabFocus) || next->objectName().isEmpty() ||
					next->objectName().startsWith("qt_"))) {
			next = next->nextInFocusChain();
		}
		return next->objectName();
	};
	CHECK(nextFocus(advanced) == "replayEncoder");
	CHECK(nextFocus(encoder) == "otherAdapters");
	CHECK(nextFocus(otherAdapters) == "forceH264");
	CHECK(nextFocus(forceH264) == "bufferMemory");
	CHECK(nextFocus(child<QSpinBox>(dock, "bufferMemory")) == "decodedCache");
	CHECK(nextFocus(child<QSpinBox>(dock, "decodedCache")) == "airSettings");
	CHECK(nextFocus(child<QPushButton>(dock, "airSettings")) == "startStop");
}

TEST_CASE("the advanced settings set the memory the buffers may use")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *memory = child<QSpinBox>(dock, "bufferMemory");
	auto *warning = child<QLabel>(dock, "memoryWarning");
	// Automatic until set, and it says how much that is: a quarter of the computer's.
	CHECK(memory->value() == 0);
	CHECK(memory->text() == localeText()("Dock.BufferMemory.Automatic").arg(4096));
	CHECK(memory->maximum() == 16384);
	CHECK_FALSE(warning->isVisible());

	memory->setValue(6144);
	CHECK(backend.current.bufferMemoryMiB == 6144);
	CHECK_FALSE(warning->isVisible());
	// Above half of the computer's memory it warns.
	memory->setValue(9000);
	CHECK(backend.current.bufferMemoryMiB == 9000);
	CHECK(warning->isVisible());
	memory->setValue(0);
	CHECK(backend.current.bufferMemoryMiB == 0);
	CHECK_FALSE(warning->isVisible());

	// The selected sources needing more than the budget says so, before the buffers start
	// too.
	auto *short_ = child<QLabel>(dock, "memoryShort");
	CHECK_FALSE(short_->isVisible());
	backend.needed = (uint64_t{5} << 30) + 1;
	dock.refresh();
	CHECK(short_->isVisible());
	CHECK(short_->text() == localeText()("Dock.MemoryShort").arg(5121).arg(4096));
	backend.needed = uint64_t{4} << 30;
	dock.refresh();
	CHECK_FALSE(short_->isVisible());
	// A replay cued leaves the buffers less than the memory set, and the text says why.
	backend.budget = (uint64_t{4} << 30) - (uint64_t{64} << 20);
	backend.replayTakes = true;
	dock.refresh();
	CHECK(short_->isVisible());
	CHECK(short_->text() ==
	      localeText()("Dock.MemoryShort").arg(4096).arg(4032) + " " + localeText()("Dock.ReplayTakesMemory"));
	backend.budget = uint64_t{4} << 30;
	backend.replayTakes = false;
	dock.refresh();
	CHECK_FALSE(short_->isVisible());

	// With the computer's memory unknown, automatic sets no limit.
	backend.memory = 0;
	dock.refresh();
	CHECK(memory->text() == localeText()("Dock.BufferMemory.AutomaticUnknown"));
	CHECK_FALSE(warning->isVisible());
}

TEST_CASE("the dock says when replays waiting to be written were dropped")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *dropped = child<QLabel>(dock, "writesDropped");
	CHECK_FALSE(dropped->isVisible());
	CHECK(dropped->text() == localeText()("Dock.WritesDropped"));
	// With the advanced settings hidden too, since it is not about a setting.
	backend.dropped = true;
	dock.refresh();
	CHECK(dropped->isVisible());
	// Next to the line about the buffers' share, which a replay cued can bring up.
	backend.needed = backend.budget + 1;
	backend.replayTakes = true;
	dock.refresh();
	const auto *share = child<QLabel>(dock, "memoryShort");
	CHECK(share->isVisible());
	CHECK(share->text().endsWith(localeText()("Dock.ReplayTakesMemory")));
	CHECK(dropped->isVisible());
	CHECK(dropped->text() == localeText()("Dock.WritesDropped"));
	CHECK(dropped->geometry().top() > share->geometry().bottom());
}

TEST_CASE("the memory for buffers steps in large amounts and never to almost nothing")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	TapeloopDock dock(backend, localeText());
	auto *memory = child<QSpinBox>(dock, "bufferMemory");
	memory->stepUp();
	CHECK(backend.current.bufferMemoryMiB == 256);
	memory->stepUp();
	CHECK(backend.current.bufferMemoryMiB == 512);
	// A value below the smallest step is a slip, and gets the smallest step.
	memory->setValue(100);
	CHECK(memory->value() == 256);
	CHECK(backend.current.bufferMemoryMiB == 256);
	memory->setValue(0);
	CHECK(backend.current.bufferMemoryMiB == 0);
}

TEST_CASE("a wheel over a setting of the dock changes it only once it has the focus")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	TapeloopDock dock(backend, localeText());
	dock.show();
	// Every one the dock has, so that a setting added later is covered too. The filter of
	// the replay list is not a setting. The choice for the next replay is not saved, but a
	// wheel is no more meant for it.
	std::vector<QWidget *> settings;
	for (auto *box : dock.findChildren<QAbstractSpinBox *>()) {
		settings.push_back(box);
	}
	for (auto *box : dock.findChildren<QComboBox *>()) {
		if (box->objectName() != "tagFilter") {
			settings.push_back(box);
		}
	}
	REQUIRE(settings.size() >= 6);
	// A real wheel reaches a spin box through its line edit, which does not take it; one
	// sent from a test goes only where it is sent.
	const auto turnWheel = [](QWidget *setting, int delta) {
		const QPointF at(setting->rect().center());
		QWheelEvent wheel(at, setting->mapToGlobal(at), QPoint(), QPoint(0, delta), Qt::NoButton,
				  Qt::NoModifier, Qt::NoScrollPhase, false);
		QApplication::sendEvent(setting, &wheel);
		QApplication::processEvents();
	};
	for (QWidget *setting : settings) {
		INFO(setting->objectName().toStdString());
		CHECK((setting->focusPolicy() & Qt::WheelFocus) != Qt::WheelFocus);
		// The player's window, once its setting opens it, takes the activation.
		dock.activateWindow();
		child<QPushButton>(dock, "captureReplay")->setFocus();
		QApplication::processEvents();
		backend.settingsChanges = 0;
		backend.nextAudioChoices = 0;
		// Both ways: at an end of its range a setting takes only one.
		turnWheel(setting, 120);
		turnWheel(setting, -120);
		CHECK_FALSE(setting->hasFocus());
		CHECK(backend.settingsChanges + backend.nextAudioChoices == 0);

		setting->setFocus();
		QApplication::processEvents();
		REQUIRE(setting->hasFocus());
		turnWheel(setting, 120);
		turnWheel(setting, -120);
		CHECK(backend.settingsChanges + backend.nextAudioChoices > 0);
	}
}

TEST_CASE("a memory for buffers being typed in the dock is not overwritten")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	TapeloopDock dock(backend, localeText());
	dock.show();
	dock.activateWindow();
	auto *memory = child<QSpinBox>(dock, "bufferMemory");
	memory->setFocus();
	QApplication::processEvents();
	REQUIRE(memory->hasFocus());
	const auto type = [&](const char *digits) {
		memory->selectAll();
		for (const char *digit = digits; *digit != '\0'; ++digit) {
			QKeyEvent key(QEvent::KeyPress, Qt::Key_0 + (*digit - '0'), Qt::NoModifier,
				      QString(QChar(*digit)));
			QApplication::sendEvent(memory, &key);
		}
		// The dock refreshes every second, also while a value is being typed.
		dock.refresh();
		QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
		QApplication::sendEvent(memory, &enter);
	};
	// From automatic, and from a value.
	type("8192");
	CHECK(backend.current.bufferMemoryMiB == 8192);
	type("6000");
	CHECK(backend.current.bufferMemoryMiB == 6000);
}

TEST_CASE("a memory for buffers set on a computer with more memory shows as it is")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	backend.current.bufferMemoryMiB = 65536;
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *memory = child<QSpinBox>(dock, "bufferMemory");
	CHECK(memory->value() == 65536);
	CHECK(child<QLabel>(dock, "memoryWarning")->isVisible());
	// Set lower, it is held to this computer's memory again.
	memory->setValue(4096);
	dock.refresh();
	CHECK(memory->maximum() == 16384);
	CHECK(backend.settingsChanges == 1);
}

TEST_CASE("the advanced settings set the memory for decoded frames within what the computer allows")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *cache = child<QSpinBox>(dock, "decodedCache");
	CHECK(cache->parentWidget() == child<QWidget>(dock, "advancedSettings"));
	CHECK(cache->isVisible());
	CHECK(cache->minimum() == 128);
	CHECK(cache->maximum() == 2048);
	CHECK(cache->value() == 512);
	CHECK(cache->text() == "512 MiB");
	// A screen reader names the control by its label.
	const auto labels = dock.findChildren<QLabel *>();
	CHECK(std::any_of(labels.begin(), labels.end(), [&](const QLabel *label) {
		return label->buddy() == cache && label->text() == localeText()("Dock.DecodedCache");
	}));

	cache->stepUp();
	CHECK(backend.current.decodedCacheMiB == 640);
	cache->setValue(128);
	cache->stepDown();
	CHECK(backend.current.decodedCacheMiB == 128);
	cache->setValue(1500);
	CHECK(backend.current.decodedCacheMiB == 1500);

	// The settings of another scene collection.
	backend.current.decodedCacheMiB = 768;
	dock.refresh();
	CHECK(cache->value() == 768);
}

TEST_CASE("a memory for decoded frames set on a larger computer shows what this one uses and is kept")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	backend.current.decodedCacheMiB = 4096;
	TapeloopDock dock(backend, localeText());
	dock.show();
	dock.refresh();
	auto *cache = child<QSpinBox>(dock, "decodedCache");
	CHECK(cache->value() == 2048);
	// The computer allows less once its graphics card cannot be used.
	backend.cacheBounds.mostMiB = 1024;
	dock.refresh();
	CHECK(cache->value() == 1024);
	CHECK(backend.current.decodedCacheMiB == 4096);
	CHECK(backend.settingsChanges == 0);
	cache->setValue(896);
	CHECK(backend.current.decodedCacheMiB == 896);
	CHECK(backend.settingsChanges == 1);
}

TEST_CASE("a wheel or a refresh leaves the memory for decoded frames alone while it should")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	TapeloopDock dock(backend, localeText());
	dock.show();
	dock.activateWindow();
	auto *cache = child<QSpinBox>(dock, "decodedCache");
	const auto turnWheel = [&] {
		const QPointF at(cache->rect().center());
		QWheelEvent wheel(at, cache->mapToGlobal(at), QPoint(), QPoint(0, 120), Qt::NoButton, Qt::NoModifier,
				  Qt::NoScrollPhase, false);
		QApplication::sendEvent(cache, &wheel);
		QApplication::processEvents();
	};
	CHECK((cache->focusPolicy() & Qt::WheelFocus) != Qt::WheelFocus);
	child<QSpinBox>(dock, "length")->setFocus();
	QApplication::processEvents();
	turnWheel();
	CHECK_FALSE(cache->hasFocus());
	CHECK(backend.current.decodedCacheMiB == 512);

	cache->setFocus();
	QApplication::processEvents();
	REQUIRE(cache->hasFocus());
	turnWheel();
	CHECK(backend.current.decodedCacheMiB == 640);

	// The dock refreshes every second, also while a value is being typed.
	cache->selectAll();
	for (const char digit : {'1', '0', '2', '4'}) {
		QKeyEvent key(QEvent::KeyPress, Qt::Key_0 + (digit - '0'), Qt::NoModifier, QString(QChar(digit)));
		QApplication::sendEvent(cache, &key);
		dock.refresh();
	}
	CHECK(backend.current.decodedCacheMiB == 640);
	QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
	QApplication::sendEvent(cache, &enter);
	CHECK(backend.current.decodedCacheMiB == 1024);
}

TEST_CASE("the encoder list holds still while it is open")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	child<QCheckBox>(dock, "advanced")->setChecked(true);
	auto *encoder = child<QComboBox>(dock, "replayEncoder");
	encoder->showPopup();
	REQUIRE(encoder->view()->isVisible());
	encoder->view()->setCurrentIndex(encoder->model()->index(2, 0));
	backend.choices.push_back({"obs_qsv11_v2", "QuickSync H.264"});
	dock.refresh();
	CHECK(encoder->view()->currentIndex().row() == 2);
	CHECK(encoder->count() == 3);
	encoder->hidePopup();
	dock.refresh();
	CHECK(encoder->count() == 4);
}

TEST_CASE("a source on an encoder path that is not the optimal one says so")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].state = SourceState::Running;
	backend.shown[0].encoderPath = tapeloop::EncoderPath::Software;
	backend.shown[1].state = SourceState::Running;
	backend.shown[1].encoderPath = tapeloop::EncoderPath::Readback;
	backend.shown[2].state = SourceState::Running;
	for (const auto &source : backend.shown) {
		backend.current.sources[source.uuid].selected = true;
	}
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");
	CHECK_FALSE(table->item(0, 2)->icon().isNull());
	CHECK(table->item(0, 2)->toolTip().contains("x264"));
	CHECK_FALSE(table->item(1, 2)->icon().isNull());
	CHECK(table->item(1, 2)->toolTip().contains("read back through memory"));
	CHECK(table->item(2, 2)->icon().isNull());
	CHECK(table->item(2, 2)->toolTip().isEmpty());

	// With another note, both show, a paragraph each.
	backend.shown[0].activationLeftOut = true;
	dock.refresh();
	CHECK(table->item(0, 2)->toolTip().contains("unpauses or refreshes when it becomes active"));
	CHECK(table->item(0, 2)->toolTip().contains("x264"));
	CHECK(table->item(0, 2)->toolTip().contains("\n\n"));

	// A source read back through memory says why, in plain words.
	const std::pair<tapeloop::ReadbackReason, const char *> reasons[] = {
		{tapeloop::ReadbackReason::OtherAdapter, "another graphics card"},
		{tapeloop::ReadbackReason::NoTextureInput, "cannot take OBS's textures"},
		{tapeloop::ReadbackReason::NoTextures, "with this graphics card or renderer"},
	};
	for (const auto &[reason, words] : reasons) {
		backend.shown[1].readbackReason = reason;
		dock.refresh();
		const QString note = table->item(1, 2)->toolTip();
		CHECK(note.contains(words));
		CHECK(note.contains("read back through memory"));
		CHECK_FALSE(note.contains("NV12"));
	}

	// Without a reason, as no capture gives, it says no more than it knows.
	backend.shown[1].readbackReason = tapeloop::ReadbackReason::None;
	dock.refresh();
	CHECK(table->item(1, 2)->toolTip() == localeText()("Dock.Status.Readback.Tooltip"));

	// An encoder chosen in the advanced settings on another card explains the path it
	// takes; one OBS gives no textures, or that takes none, would read back in the
	// automatic order too.
	const QString chosenNote = localeText()("Dock.Status.ReadbackChosen.Tooltip");
	backend.shown[1].chosenEncoder = true;
	for (const auto &[reason, words] : reasons) {
		backend.shown[1].readbackReason = reason;
		dock.refresh();
		CAPTURE(words);
		CHECK(table->item(1, 2)->toolTip().endsWith(chosenNote) ==
		      (reason == tapeloop::ReadbackReason::OtherAdapter));
	}
	backend.shown[0].chosenEncoder = true;
	dock.refresh();
	CHECK(table->item(0, 2)->toolTip().contains(localeText()("Dock.Status.SoftwareChosen.Tooltip")));
	CHECK_FALSE(table->item(0, 2)->toolTip().contains("no hardware encoder could take it"));
	CHECK_FALSE(table->item(0, 2)->toolTip().contains(chosenNote));
	backend.shown[0].chosenEncoder = false;
	backend.shown[1].chosenEncoder = false;

	// A buffer the memory budget holds to less than its length.
	backend.shown[2].budgetLimited = true;
	dock.refresh();
	CHECK(table->item(2, 2)->toolTip() == localeText()("Dock.Status.BudgetLimited.Tooltip"));
	backend.replayTakes = true;
	dock.refresh();
	CHECK(table->item(2, 2)->toolTip() ==
	      localeText()("Dock.Status.BudgetLimited.Tooltip") + " " + localeText()("Dock.ReplayTakesMemory"));
	backend.replayTakes = false;
	backend.shown[2].budgetLimited = false;

	// A choice that could not start, whatever path the encoder after it takes.
	backend.shown[2].choiceSkipped = true;
	dock.refresh();
	CHECK_FALSE(table->item(2, 2)->icon().isNull());
	CHECK(table->item(2, 2)->toolTip() == localeText()("Dock.Status.ChoiceSkipped.Tooltip"));
	backend.shown[2].state = SourceState::Failed;
	dock.refresh();
	CHECK(table->item(2, 2)->toolTip().isEmpty());
	backend.shown[2].state = SourceState::Running;
	backend.shown[2].choiceSkipped = false;

	// A buffer that is stopped, failed or waiting has no encoder at work to speak of, and
	// an unselected source no buffer.
	for (const SourceState state : {SourceState::Stopped, SourceState::Failed, SourceState::Waiting}) {
		backend.shown[1].state = state;
		dock.refresh();
		CHECK_FALSE(table->item(1, 2)->toolTip().contains("read back through memory"));
	}
	backend.shown[1].state = SourceState::Running;
	backend.current.sources[backend.shown[1].uuid].selected = false;
	dock.refresh();
	CHECK(table->item(1, 2)->toolTip().isEmpty());
}

TEST_CASE("the note of a source is read without a mouse")
{
	FakeBackend backend;
	addSources(backend);
	for (DockSource &source : backend.shown) {
		source.state = SourceState::Running;
		backend.current.sources[source.uuid].selected = true;
	}
	backend.shown[1].encoderPath = tapeloop::EncoderPath::Software;
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *table = child<QTableWidget>(dock, "sources");
	auto *line = child<QLabel>(dock, "sourceNote");
	const QString note = localeText()("Dock.Status.Software.Tooltip");

	// What assistive technology reads of each cell.
	const auto described = [&](int row, int column) {
		return table->item(row, column)->data(Qt::AccessibleDescriptionRole).toString();
	};
	CHECK(described(0, 2).isEmpty());
	CHECK(described(1, 2) == note);
	CHECK(described(0, 0) == localeText()("Dock.Source.Capture.Description"));
	CHECK(table->horizontalHeaderItem(0)->data(Qt::AccessibleDescriptionRole).toString() ==
	      localeText()("Dock.Source.Description"));

	CHECK_FALSE(line->isVisible());
	table->setCurrentCell(0, 0);
	CHECK_FALSE(line->isVisible());
	QKeyEvent down(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
	QApplication::sendEvent(table, &down);
	CHECK(line->isVisible());
	CHECK(line->text() == note);
	QApplication::sendEvent(table, &down);
	CHECK_FALSE(line->isVisible());

	// It follows the state of the source and the source itself.
	backend.shown[2].budgetLimited = true;
	dock.refresh();
	CHECK(line->isVisible());
	CHECK(line->text() == localeText()("Dock.Status.BudgetLimited.Tooltip"));
	const std::pair<SourceState, const char *> notStarted[] = {
		{SourceState::WaitingForVideoMemory, "Dock.Status.WaitingForVideoMemory.Tooltip"},
		{SourceState::NoVideoMemory, "Dock.Status.NoVideoMemory.Tooltip"},
		{SourceState::TooLarge, "Dock.Status.TooLarge.Tooltip"},
	};
	for (const auto &[state, reason] : notStarted) {
		CAPTURE(reason);
		backend.shown[2].state = state;
		dock.refresh();
		CHECK(described(2, 2) == localeText()(reason));
		CHECK(line->isVisible());
		CHECK(line->text() == localeText()(reason));
	}
	backend.shown[2].state = SourceState::Running;
	backend.shown[2].budgetLimited = false;
	backend.shown[2].lowVideoMemory = true;
	dock.refresh();
	CHECK(described(2, 2) == localeText()("Dock.Status.LowVideoMemory.Tooltip"));
	CHECK(line->text() == localeText()("Dock.Status.LowVideoMemory.Tooltip"));
	backend.shown[2].lowVideoMemory = false;
	backend.shown[2].budgetLimited = true;
	dock.refresh();
	std::swap(backend.shown[0], backend.shown[2]);
	dock.refresh();
	CHECK(table->currentRow() == 0);
	CHECK(line->text() == localeText()("Dock.Status.BudgetLimited.Tooltip"));
	backend.shown.erase(backend.shown.begin());
	dock.refresh();
	CHECK(table->currentRow() == -1);
	CHECK_FALSE(line->isVisible());
}

TEST_CASE("the note of a source leaves its row in view")
{
	FakeBackend backend;
	addRunningSources(backend, 12);
	TapeloopDock dock(backend, localeText());
	dock.resize(380, 1300);
	dock.show();
	QApplication::processEvents();
	auto *table = child<QTableWidget>(dock, "sources");
	const int height = table->viewport()->height();
	const int last = table->rowAt(height - table->rowHeight(0));
	REQUIRE(last > 0);
	backend.shown[static_cast<size_t>(last)].encoderPath = tapeloop::EncoderPath::Software;
	dock.refresh();

	table->setCurrentCell(last, 0);
	QApplication::processEvents();
	REQUIRE(child<QLabel>(dock, "sourceNote")->isVisible());
	CHECK(table->viewport()->height() < height);
	const QRect row = table->visualItemRect(table->item(last, 0));
	CHECK(row.top() >= 0);
	CHECK(row.bottom() < table->viewport()->height());
}

TEST_CASE("the source list stays where the user scrolled it")
{
	FakeBackend backend;
	addRunningSources(backend, 30);
	TapeloopDock dock(backend, localeText());
	dock.resize(380, 1300);
	dock.show();
	QApplication::processEvents();
	auto *table = child<QTableWidget>(dock, "sources");
	const int height = table->viewport()->height();

	SECTION("when its height changes")
	{
		table->setCurrentCell(0, 0);
		table->verticalScrollBar()->setValue(5);
		dock.resize(380, 1290);
		QApplication::processEvents();
		CHECK(table->viewport()->height() < height);
		CHECK(table->verticalScrollBar()->value() == 5);
		dock.resize(380, 1300);
		QApplication::processEvents();
		CHECK(table->verticalScrollBar()->value() == 5);
	}
	SECTION("when its height changes during a press")
	{
		table->setCurrentCell(0, 0);
		table->verticalScrollBar()->setValue(5);
		const QPoint box = table->viewport()->mapTo(&dock, table->visualItemRect(table->item(6, 0)).topLeft() +
									   QPoint(10, 15));
		QTest::mousePress(dock.windowHandle(), Qt::LeftButton, {}, box);
		REQUIRE(table->currentRow() == 0);
		dock.resize(380, 1290);
		QTest::mouseRelease(dock.windowHandle(), Qt::LeftButton, {}, box);
		CHECK(table->verticalScrollBar()->value() == 5);
	}
	SECTION("when the current source goes away")
	{
		// The source that takes the place of the one removed has a note.
		const int last = table->rowAt(height - table->rowHeight(0));
		REQUIRE(last > 0);
		backend.shown[static_cast<size_t>(last) + 1].encoderPath = tapeloop::EncoderPath::Software;
		dock.refresh();
		table->setCurrentCell(last, 0);
		REQUIRE(table->verticalScrollBar()->value() == 0);
		backend.shown.erase(backend.shown.begin() + last);
		dock.refresh();
		QApplication::processEvents();
		CHECK(table->currentRow() == -1);
		CHECK(table->verticalScrollBar()->value() == 0);
	}
}

TEST_CASE("a source clicked low in the list stays in view beside its note")
{
	FakeBackend backend;
	addRunningSources(backend, 30);
	for (DockSource &source : backend.shown) {
		source.encoderPath = tapeloop::EncoderPath::Software;
	}
	TapeloopDock dock(backend, localeText());
	dock.resize(380, 1300);
	dock.show();
	QApplication::processEvents();
	auto *table = child<QTableWidget>(dock, "sources");
	// The last row is cut in half by the end of the list.
	const int rowHeight = table->rowHeight(0);
	for (int i = 0; i < 2 * rowHeight && table->viewport()->height() % rowHeight != rowHeight / 2; ++i) {
		dock.resize(380, dock.height() + 1);
		QApplication::processEvents();
	}
	const int height = table->viewport()->height();
	REQUIRE(height % rowHeight == rowHeight / 2);
	const int cut = table->rowAt(height - 1);

	for (const int row : {cut - 1, cut}) {
		CAPTURE(row);
		table->setCurrentCell(-1, -1);
		table->verticalScrollBar()->setValue(0);
		QApplication::processEvents();
		REQUIRE(table->viewport()->height() == height);
		const QRect status = table->visualItemRect(table->item(row, 2));
		const QPoint at = table->viewport()->mapTo(&dock, status.topLeft() + QPoint(5, 5));

		// It does not move away from the pointer that may be about to drag it.
		QTest::mousePress(dock.windowHandle(), Qt::LeftButton, {}, at);
		CHECK(table->currentRow() == row);
		CHECK(table->viewport()->height() < height);
		CHECK(table->verticalScrollBar()->value() == 0);

		QTest::mouseRelease(dock.windowHandle(), Qt::LeftButton, {}, at);
		const QRect after = table->visualItemRect(table->item(row, 2));
		CHECK(after.top() >= 0);
		CHECK(after.bottom() < table->viewport()->height());
	}
}

TEST_CASE("the note of a source never widens the dock")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].state = SourceState::Running;
	backend.shown[0].encoderPath = tapeloop::EncoderPath::Software;
	backend.current.sources["uuid-camera-1"].selected = true;
	const QString note = "<b>" + QString(400, 'm') + "</b>";
	TapeloopDock dock(backend, [&](const char *key) {
		return std::string(key) == "Dock.Status.Software.Tooltip" ? note : localeText()(key);
	});
	dock.show();
	const int width = dock.minimumSizeHint().width();
	child<QTableWidget>(dock, "sources")->setCurrentCell(0, 0);
	const auto *line = child<QLabel>(dock, "sourceNote");
	REQUIRE(line->isVisible());
	CHECK(line->text() == note);
	CHECK(line->textFormat() == Qt::PlainText);
	CHECK(dock.minimumSizeHint().width() == width);
}

TEST_CASE("a tag comes off the selected replay, and a deleted one off every replay")
{
	FakeBackend backend;
	addSources(backend);
	backend.captureReplay();
	backend.captureReplay();
	REQUIRE(backend.tagReplay(1, "goal"));
	REQUIRE(backend.tagReplay(2, "goal"));
	REQUIRE(backend.tagReplay(2, "save"));
	TapeloopDock dock(backend, localeText());
	auto *list = child<QListWidget>(dock, "replays");
	auto *name = child<QLineEdit>(dock, "tagName");
	auto *filter = child<QComboBox>(dock, "tagFilter");
	auto *remove = child<QPushButton>(dock, "removeTag");
	auto *erase = child<QPushButton>(dock, "deleteTag");
	REQUIRE(backend.picked == 2u);
	REQUIRE(list->count() == 2);
	CHECK(remove->isEnabled());

	// Off the selected replay only.
	name->setText("goal");
	remove->click();
	CHECK(name->text().isEmpty());
	CHECK(backend.captured[0].tags == std::vector<std::string>{"save"});
	CHECK(backend.captured[1].tags == std::vector<std::string>{"goal"});
	CHECK_FALSE(list->item(0)->text().contains("#goal"));
	// A tag it does not carry stays typed, to be fixed.
	name->setText("foul");
	remove->click();
	CHECK(name->text() == "foul");

	// Deleting needs a tag to filter by, and takes it off every replay.
	CHECK_FALSE(erase->isEnabled());
	filter->setCurrentIndex(filter->findData("goal"));
	REQUIRE(list->count() == 1);
	CHECK(erase->isEnabled());
	// It asks first, and No keeps the tag.
	const auto answer = [&](QMessageBox::StandardButton button) {
		erase->click();
		auto *question = dock.findChild<QMessageBox *>("deleteTagQuestion");
		REQUIRE(question);
		CHECK(question->text().contains("#goal"));
		CHECK(question->textFormat() == Qt::PlainText);
		question->button(button)->click();
		QCoreApplication::processEvents();
	};
	answer(QMessageBox::No);
	CHECK(backend.tags == std::vector<std::string>{"goal", "save"});
	CHECK(backend.captured[1].tags == std::vector<std::string>{"goal"});
	answer(QMessageBox::Yes);
	CHECK(backend.tags == std::vector<std::string>{"save"});
	CHECK(backend.captured[1].tags.empty());
	CHECK(filter->currentIndex() == 0);
	CHECK(filter->findData("goal") == -1);
	CHECK(list->count() == 2);
	CHECK_FALSE(erase->isEnabled());

	// A replay the filter hides takes no tag off.
	filter->setCurrentIndex(filter->findData("save"));
	list->setCurrentRow(-1);
	backend.picked = 1;
	dock.refresh();
	CHECK_FALSE(remove->isEnabled());
}

TEST_CASE("the dock captures replays and picks the one that goes on air")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	auto *capture = child<QPushButton>(dock, "captureReplay");
	auto *list = child<QListWidget>(dock, "replays");
	CHECK(list->count() == 0);

	capture->click();
	capture->click();
	REQUIRE(backend.captures == 2);
	REQUIRE(list->count() == 2);
	// Newest first, and the newest goes on air next.
	CHECK(list->item(0)->data(Qt::UserRole).toULongLong() == 2u);
	CHECK(list->item(0)->text().contains("2 sources"));
	CHECK(list->currentRow() == 0);

	// Picking an older one, from the keyboard as with the mouse, makes it the one on air
	// next, and selects it.
	QKeyEvent down(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
	QApplication::sendEvent(list, &down);
	CHECK(backend.picked == 1u);
	QKeyEvent up(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
	QApplication::sendEvent(list, &up);
	CHECK(backend.picked == 2u);
	list->setCurrentRow(1);
	CHECK(backend.picked == 1u);
	dock.refresh();
	CHECK(list->currentRow() == 1);
	// A tag goes on the selected replay, and the list can show only the replays with it.
	auto *name = child<QLineEdit>(dock, "tagName");
	name->setText("goal");
	child<QPushButton>(dock, "addTag")->click();
	CHECK(name->text().isEmpty());
	REQUIRE(list->count() == 2);
	CHECK(list->item(1)->text().endsWith("#goal"));
	CHECK_FALSE(list->item(0)->text().contains("#goal"));
	auto *filter = child<QComboBox>(dock, "tagFilter");
	REQUIRE(filter->count() == 2);
	filter->setCurrentIndex(1);
	REQUIRE(list->count() == 1);
	CHECK(list->item(0)->data(Qt::UserRole).toULongLong() == 1u);
	filter->setCurrentIndex(0);
	CHECK(list->count() == 2);
	// A blank name tags nothing and stays to be fixed.
	name->setText(" ");
	Q_EMIT name->returnPressed();
	CHECK(name->text() == " ");
	// Enter tags as the button does.
	name->setText("save");
	Q_EMIT name->returnPressed();
	CHECK(name->text().isEmpty());
	CHECK(list->item(1)->text().endsWith("#goal #save"));

	// A replay the filter hides takes no tag.
	list->setCurrentRow(0);
	REQUIRE(backend.picked == 2u);
	filter->setCurrentIndex(1);
	REQUIRE(list->count() == 1);
	CHECK(list->currentRow() == -1);
	CHECK_FALSE(child<QPushButton>(dock, "addTag")->isEnabled());
	CHECK_FALSE(name->isEnabled());
	// Tabbing into the list picks nothing.
	QFocusEvent focusIn(QEvent::FocusIn, Qt::TabFocusReason);
	QApplication::sendEvent(list, &focusIn);
	CHECK(backend.picked == 2u);
	// A capture shows every replay again, since the new one carries no tag yet.
	capture->click();
	CHECK(filter->currentIndex() == 0);
	REQUIRE(list->count() == 3);
	CHECK(list->currentRow() == 0);
	CHECK(child<QPushButton>(dock, "addTag")->isEnabled());
	// So does one made away from the dock, by the hotkey.
	filter->setCurrentIndex(1);
	backend.captureReplay();
	dock.refresh();
	CHECK(filter->currentIndex() == 0);
	CHECK(list->count() == 4);
	// Picking an older replay keeps the filter.
	filter->setCurrentIndex(1);
	REQUIRE(list->count() == 1);
	list->setCurrentRow(0);
	CHECK(backend.picked == 1u);
	CHECK(filter->currentIndex() == 1);
	// The list follows once the pick's event is done with.
	QCoreApplication::processEvents();
	REQUIRE(list->currentItem());
	CHECK(list->currentItem()->data(Qt::UserRole).toULongLong() == 1u);

	// A click on the row still current picks it again after a capture the list has not
	// shown yet.
	backend.captureReplay();
	REQUIRE(backend.picked == 5u);
	Q_EMIT list->itemClicked(list->item(0));
	CHECK(backend.picked == 1u);
	QCoreApplication::processEvents();
	CHECK(filter->currentIndex() == 1);
	// A filter chosen in that time is kept over the capture.
	filter->setCurrentIndex(0);
	backend.captureReplay();
	filter->setCurrentIndex(1);
	CHECK(filter->currentIndex() == 1);

	// Buffers and settings are left alone.
	CHECK(backend.settingsChanges == 0);
	CHECK(backend.toggles == 0);
}

TEST_CASE("the tag field takes as many characters as a tag may have, in any script")
{
	FakeBackend backend;
	addSources(backend);
	backend.captureReplay();
	TapeloopDock dock(backend, localeText());
	auto *name = child<QLineEdit>(dock, "tagName");
	const QString latin(static_cast<qsizetype>(tapeloop::kMaxTagLength), QChar('a'));

	name->insert(latin);
	CHECK(name->text() == latin);
	name->insert("b");
	CHECK(name->text() == latin);
	// Counted in characters, as the library counts them, not in UTF-16 units.
	const QString face = QString::fromUcs4(U"\U0001F600", 1);
	REQUIRE(face.size() == 2);
	QString faces;
	for (size_t i = 0; i < tapeloop::kMaxTagLength; ++i) {
		faces += face;
	}
	name->clear();
	name->insert(faces);
	CHECK(name->text() == faces);
	name->insert(face);
	CHECK(name->text() == faces);
	// A paste past the limit loses its end; the text around it stays.
	name->setText("Gol local");
	name->setCursorPosition(4);
	name->insert(faces);
	CHECK(name->text() == "Gol " + faces.left(2 * (latin.size() - 9)) + "local");
	CHECK(name->cursorPosition() == name->text().size() - 5);

	name->setText(latin);
	child<QPushButton>(dock, "addTag")->click();
	CHECK(name->text().isEmpty());
	CHECK(backend.captured[0].tags == std::vector<std::string>{latin.toStdString()});
}

TEST_CASE("a tag the library refuses stays typed, as one with a control character does")
{
	FakeBackend backend;
	addSources(backend);
	backend.captureReplay();
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *name = child<QLineEdit>(dock, "tagName");
	auto *add = child<QPushButton>(dock, "addTag");
	auto *filter = child<QComboBox>(dock, "tagFilter");
	auto *list = child<QListWidget>(dock, "replays");
	REQUIRE(add->isEnabled());
	const QString row = list->item(0)->text();

	QStringList refused = {QString::fromUtf16(u"x\x01y"), QString::fromUtf16(u"x\u2028 12:34:56, 2 sources")};
	for (const char16_t mark : {u'\u2029', u'\u200E', u'\u200F', u'\u202A', u'\u202B', u'\u202C', u'\u202D',
				    u'\u202E', u'\u2066', u'\u2067', u'\u2068', u'\u2069'}) {
		refused << QStringLiteral("x") + QChar(mark) + QStringLiteral("y");
	}
	for (const QString &tag : refused) {
		CAPTURE(tag.toStdString());
		name->setText(tag);
		add->click();
		CHECK(name->text() == tag);
		name->setFocus();
		QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
		QApplication::sendEvent(name, &enter);
		CHECK(name->text() == tag);
		CHECK(backend.tags.empty());
		CHECK(backend.captured[0].tags.empty());
		CHECK(filter->count() == 1);
		CHECK(list->item(0)->text() == row);
		CHECK(dock.findChildren<QMessageBox *>().isEmpty());
	}
}

TEST_CASE("a folder or file name shows a character that would change its layout as a mark")
{
	using tapeloop::ui::DockExport;
	using tapeloop::ui::DockReplay;
	FakeBackend backend;
	addSources(backend);
	const auto at = std::chrono::system_clock::now();
	const QString mark = QString(QChar(tapeloop::ui::kLayoutMark));
	const auto withMark = [](char16_t code) {
		return QStringLiteral("Liga") + QChar(code) + QStringLiteral("12:00:00, 3 sources");
	};
	std::vector<char16_t> codes = {u'\u2028', u'\u2029', u'\u200E', u'\u200F', u'\u202A', u'\u202B', u'\u202C',
				       u'\u202D', u'\u202E', u'\u2066', u'\u2067', u'\u2068', u'\u2069', u'\u061C'};
	// The control characters, among them the newline a folder name can hold outside Windows.
	for (char16_t code = 0; code <= 0x9F; ++code) {
		if (code < 0x20 || code >= 0x7F) {
			codes.push_back(code);
		}
	}
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *list = child<QListWidget>(dock, "replays");
	for (const char16_t code : codes) {
		CAPTURE(static_cast<int>(code));
		backend.captured = {
			{2,
			 at,
			 1,
			 {},
			 withMark(code).toStdString(),
			 ReplayState::Damaged,
			 (QStringLiteral("2026-10-09 21-01-40") + QChar(code) + QStringLiteral("nwod")).toStdString()},
			{1, at, 1, {}, "Copa 2026-10-10 18-30", ReplayState::Stored, ""},
		};
		dock.refresh();
		REQUIRE(list->count() == 4);
		CHECK(list->item(0)->text() == QStringLiteral("Liga") + mark + QStringLiteral("12:00:00, 3 sources"));
		CHECK(list->item(1)->text() ==
		      localeText()("Dock.Replay.Damaged").arg(QStringLiteral("2026-10-09 21-01-40") + mark + "nwod"));
		// One line high, as the heading of another broadcast.
		CHECK(list->visualItemRect(list->item(0)).height() == list->visualItemRect(list->item(2)).height());
	}

	// The names an export or the on-air settings show.
	auto *exportStatus = child<QLabel>(dock, "exportStatus");
	DockExport running;
	running.replay = 1;
	running.name = "2026-10-10 21-05-42\xE2\x80\xAE";
	running.state = DockExport::State::Running;
	backend.exportList = {running};
	dock.refresh();
	CHECK(exportStatus->text() == localeText()("Dock.Export.Running").arg("2026-10-10 21-05-42" + mark).arg(0));
	DockExport done = running;
	done.state = DockExport::State::Done;
	done.folder = "/media/Liga\xE2\x80\xA8"
		      " 2026-10-10 21-00/Export";
	backend.exportList = {done};
	dock.refresh();
	CHECK(exportStatus->text() == localeText()("Dock.Export.Done")
					      .arg("2026-10-10 21-05-42" + mark)
					      .arg("/media/Liga" + mark + " 2026-10-10 21-00/Export"));
	DockExport failed = running;
	failed.state = DockExport::State::Failed;
	failed.error = "no space in Liga\xE2\x80\xAE";
	backend.exportList = {failed};
	dock.refresh();
	CHECK(exportStatus->text() ==
	      localeText()("Dock.Export.Failed").arg("2026-10-10 21-05-42" + mark).arg("no space in Liga" + mark));
	backend.introMissing = "/videos/intro\xE2\x81\xA6"
			       ".mp4";
	dock.refresh();
	CHECK(child<QLabel>(dock, "airStatus")->text() ==
	      localeText()("Dock.Air.IntroMissing").arg("intro" + mark + ".mp4"));
	backend.introUnplayable = std::exchange(backend.introMissing, {});
	dock.refresh();
	CHECK(child<QLabel>(dock, "airStatus")->text() ==
	      localeText()("Dock.Air.IntroUnplayable").arg("intro" + mark + ".mp4"));
}

namespace {

// Records the label a combo box draws.
class LabelRecorder : public QProxyStyle {
public:
	QString label;

	void drawControl(ControlElement element, const QStyleOption *option, QPainter *painter,
			 const QWidget *widget) const override
	{
		if (element == CE_ComboBoxLabel) {
			if (const auto *combo = qstyleoption_cast<const QStyleOptionComboBox *>(option)) {
				const_cast<LabelRecorder *>(this)->label = combo->currentText;
			}
		}
		QProxyStyle::drawControl(element, option, painter, widget);
	}
};

} // namespace

TEST_CASE("a long tag neither widens the dock nor is cut short unmarked")
{
	// As wide as a tag gets in most fonts.
	const std::string longest(tapeloop::kMaxTagLength, 'W');
	LabelRecorder recorder;
	// The tags arrive after the dock is made, as a scan's do, and the dock is first shown
	// after them, as OBS adds docks hidden; a theme change then restyles it.
	const auto widths = [&](const std::string &tag) {
		FakeBackend backend;
		addSources(backend);
		TapeloopDock dock(backend, localeText());
		backend.captureReplay();
		backend.tagReplay(1, tag);
		dock.refresh();
		dock.show();
		const std::pair shown{dock.minimumSizeHint().width(), dock.sizeHint().width()};
		dock.setStyleSheet("QComboBox { }");
		const std::pair restyled{dock.minimumSizeHint().width(), dock.sizeHint().width()};
		auto *filter = child<QComboBox>(dock, "tagFilter");
		filter->setStyle(&recorder);
		filter->setCurrentIndex(filter->findData(QString::fromStdString(tag)));
		filter->grab();
		filter->setStyle(nullptr);
		return std::pair{shown, restyled};
	};
	const auto [shortShown, shortRestyled] = widths("Gol");
	CHECK(recorder.label == "Gol");
	const auto [longShown, longRestyled] = widths(longest);
	CHECK(longShown == shortShown);
	CHECK(longRestyled == shortRestyled);
	// The filter ends the tag with an ellipsis where it would be cut.
	CHECK(recorder.label.size() > 1);
	CHECK(recorder.label.endsWith(QChar(0x2026)));
	CHECK(QString::fromStdString(longest).startsWith(recorder.label.chopped(1)));
}

TEST_CASE("a long folder or file name does not widen the dock")
{
	using tapeloop::ui::DockExport;
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	const int width = dock.minimumSizeHint().width();
	const std::string longName(200, 'W');

	DockExport job;
	job.replay = 1;
	job.name = longName;
	job.folder = "/" + longName;
	job.error = "cannot write " + longName;
	for (const auto state : {DockExport::State::Running, DockExport::State::Done, DockExport::State::Failed}) {
		CAPTURE(static_cast<int>(state));
		job.state = state;
		backend.exportList = {job};
		dock.refresh();
		REQUIRE(child<QLabel>(dock, "exportStatus")->isVisible());
		CHECK(dock.minimumSizeHint().width() == width);
	}
	backend.exportList.clear();
	backend.introMissing = "/videos/" + longName + ".mp4";
	backend.outroUnplayable = "/videos/" + longName + ".mp4";
	dock.refresh();
	REQUIRE(child<QLabel>(dock, "airStatus")->isVisible());
	CHECK(dock.minimumSizeHint().width() == width);
}

TEST_CASE("long words break between whole characters")
{
	using tapeloop::ui::breakLongWords;
	const QString gap(QChar(0x200B));
	const QString word(tapeloop::ui::kLongestWord, QChar('a'));
	CHECK(breakLongWords("") == "");
	CHECK(breakLongWords(word + " " + word + "\n" + word) == word + " " + word + "\n" + word);
	CHECK(breakLongWords(word + word + "b") == word + gap + word + gap + "b");
	// Neither an emoji's two units nor a letter and its accent come apart.
	const QString face = QString::fromUcs4(U"\U0001F600", 1);
	const QString accented = QString::fromUtf16(u"e\u0301");
	CHECK(breakLongWords(word.chopped(1) + face + accented) == word.chopped(1) + face + gap + accented);
}

TEST_CASE("the dock groups replays by broadcast and says what became of each")
{
	using tapeloop::ReplayState;
	FakeBackend backend;
	addSources(backend);
	const auto at = std::chrono::system_clock::now();
	backend.captured = {
		{5, at, 3, {}, "Copa 2026-10-10 18-30", ReplayState::Stored, "2026-10-10 18-41-02"},
		{4, at, 3, {}, "Copa 2026-10-10 18-30", ReplayState::Writing, ""},
		{3, at, 2, {"goal"}, "Liga 2026-10-09 21-00", ReplayState::NotSaved, ""},
		{9, at, 2, {"goal"}, "Liga 2026-10-09 21-00", ReplayState::Stored, "2026-10-09 21-03-11"},
		{2, at, 0, {}, "Liga 2026-10-09 21-00", ReplayState::Damaged, "2026-10-09 21-01-40"},
		{1, at, 1, {}, "Amistoso 2026-10-01 10-00", ReplayState::Stored, ""},
	};
	backend.tags = {"goal"};
	backend.captures = 5;
	backend.picked = 5;
	TapeloopDock dock(backend, localeText());
	dock.refresh();
	auto *list = child<QListWidget>(dock, "replays");
	REQUIRE(list->count() == 9);
	const auto idAt = [&](int row) {
		return list->item(row)->data(Qt::UserRole).toULongLong();
	};
	CHECK(list->item(0)->text() == "Copa 2026-10-10 18-30");
	CHECK(list->item(0)->flags() == Qt::NoItemFlags);
	CHECK(idAt(0) == 0u);
	CHECK(idAt(1) == 5u);
	CHECK(list->item(1)->text().endsWith(", 3 sources"));
	CHECK(list->item(1)->toolTip().isEmpty());
	CHECK(list->item(2)->text().endsWith(", 3 sources, saving"));
	CHECK(list->item(3)->text() == "Liga 2026-10-09 21-00");
	CHECK(list->item(3)->flags() == Qt::NoItemFlags);
	CHECK(list->item(4)->text().endsWith(", 2 sources, not saved #goal"));
	CHECK(list->item(4)->toolTip() == localeText()("Dock.Replay.NotSaved.Tooltip"));
	CHECK(idAt(5) == 9u);
	CHECK(list->item(6)->text() == "2026-10-09 21-01-40, damaged");
	CHECK_FALSE(list->item(6)->toolTip().isEmpty());
	CHECK(list->item(6)->flags() == Qt::NoItemFlags);
	CHECK(list->currentRow() == 1);

	// Moving down from the last replay of a broadcast skips the row that names the next.
	QKeyEvent down(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
	QApplication::sendEvent(list, &down);
	CHECK(backend.picked == 4u);
	QApplication::sendEvent(list, &down);
	CHECK(backend.picked == 3u);
	CHECK(list->currentRow() == 4);
	// A row naming a broadcast picks nothing.
	const int picks = backend.picks;
	Q_EMIT list->itemClicked(list->item(3));
	CHECK(backend.picks == picks);
	// Down goes past a damaged replay too, to the next broadcast, and back up.
	QApplication::sendEvent(list, &down);
	CHECK(backend.picked == 9u);
	QApplication::sendEvent(list, &down);
	CHECK(backend.picked == 1u);
	CHECK(list->currentRow() == 8);
	QKeyEvent up(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
	QApplication::sendEvent(list, &up);
	CHECK(backend.picked == 9u);
	QCoreApplication::processEvents();
	CHECK(list->currentRow() == 5);

	// Picking a replay found on disk, which has a higher id than the last capture, keeps
	// the filter the user chose.
	auto *filter = child<QComboBox>(dock, "tagFilter");
	filter->setCurrentIndex(1);
	REQUIRE(list->count() == 3);
	list->setCurrentRow(2);
	CHECK(backend.picked == 9u);
	QCoreApplication::processEvents();
	CHECK(filter->currentIndex() == 1);
	CHECK(list->currentRow() == 2);
}

TEST_CASE("a press on a replay picks that replay, whatever the list does meanwhile")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *capture = child<QPushButton>(dock, "captureReplay");
	auto *list = child<QListWidget>(dock, "replays");
	capture->click();
	capture->click();
	capture->click();
	REQUIRE(list->count() == 3);
	QCoreApplication::processEvents();
	// A hotkey capture the list has not shown yet.
	backend.captureReplay();
	const int picks = backend.picks;

	QWidget *viewport = list->viewport();
	const auto send = [&](QEvent::Type type, QPoint at, Qt::MouseButton button, Qt::MouseButtons buttons) {
		QMouseEvent event(type, at, viewport->mapToGlobal(at), button, buttons, Qt::NoModifier);
		QApplication::sendEvent(viewport, &event);
	};
	// The oldest replay, pressed, with the pointer moving a little before the release.
	const QPoint oldest = list->visualItemRect(list->item(2)).center();
	send(QEvent::MouseButtonPress, oldest, Qt::LeftButton, Qt::LeftButton);
	QCoreApplication::processEvents();
	send(QEvent::MouseMove, oldest + QPoint(0, 1), Qt::NoButton, Qt::LeftButton);
	send(QEvent::MouseButtonRelease, oldest + QPoint(0, 1), Qt::LeftButton, Qt::NoButton);
	QCoreApplication::processEvents();
	CHECK(backend.picked == 1u);
	CHECK(backend.picks == picks + 1);
	REQUIRE(list->count() == 4);
	REQUIRE(list->currentItem());
	CHECK(list->currentItem()->data(Qt::UserRole).toULongLong() == 1u);
	REQUIRE(list->selectedItems().size() == 1);
	CHECK(list->selectedItems().front()->data(Qt::UserRole).toULongLong() == 1u);

	// The other buttons pick nothing.
	const QPoint newest = list->visualItemRect(list->item(0)).center();
	send(QEvent::MouseButtonPress, newest, Qt::RightButton, Qt::RightButton);
	send(QEvent::MouseButtonRelease, newest, Qt::RightButton, Qt::NoButton);
	send(QEvent::MouseButtonPress, newest, Qt::MiddleButton, Qt::MiddleButton);
	send(QEvent::MouseButtonRelease, newest, Qt::MiddleButton, Qt::NoButton);
	QCoreApplication::processEvents();
	CHECK(backend.picked == 1u);
}

TEST_CASE("a double click, a drag or a capture during a press does not pick another replay")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *capture = child<QPushButton>(dock, "captureReplay");
	auto *list = child<QListWidget>(dock, "replays");
	for (int i = 0; i < 3; ++i) {
		capture->click();
	}
	REQUIRE(list->count() == 3);
	QCoreApplication::processEvents();
	QWidget *viewport = list->viewport();
	const auto send = [&](QEvent::Type type, QPoint at, Qt::MouseButton button, Qt::MouseButtons buttons) {
		QMouseEvent event(type, at, viewport->mapToGlobal(at), button, buttons, Qt::NoModifier);
		QApplication::sendEvent(viewport, &event);
	};
	const auto rowAt = [&](int row) {
		return list->visualItemRect(list->item(row)).center();
	};
	const auto shown = [&] {
		return list->currentItem() ? list->currentItem()->data(Qt::UserRole).toULongLong() : 0;
	};

	SECTION("a double click after a capture the list has not shown")
	{
		backend.captureReplay();
		const QPoint oldest = rowAt(2);
		send(QEvent::MouseButtonPress, oldest, Qt::LeftButton, Qt::LeftButton);
		send(QEvent::MouseButtonRelease, oldest, Qt::LeftButton, Qt::NoButton);
		REQUIRE(backend.picked == 1u);
		// The first click's refresh puts the new capture on top, under the second press.
		QCoreApplication::processEvents();
		REQUIRE(list->count() == 4);
		send(QEvent::MouseButtonDblClick, oldest, Qt::LeftButton, Qt::LeftButton);
		send(QEvent::MouseButtonRelease, oldest, Qt::LeftButton, Qt::NoButton);
		QCoreApplication::processEvents();
		CHECK(backend.picked == 1u);
		CHECK(shown() == 1u);
	}
	SECTION("a drag with the button held")
	{
		send(QEvent::MouseButtonPress, rowAt(2), Qt::LeftButton, Qt::LeftButton);
		REQUIRE(backend.picked == 1u);
		send(QEvent::MouseMove, rowAt(1), Qt::NoButton, Qt::LeftButton);
		send(QEvent::MouseMove, rowAt(0), Qt::NoButton, Qt::LeftButton);
		send(QEvent::MouseButtonRelease, rowAt(0), Qt::LeftButton, Qt::NoButton);
		QCoreApplication::processEvents();
		CHECK(backend.picked == 1u);
		CHECK(shown() == 1u);
	}
	SECTION("a capture between the press and the release")
	{
		const QPoint oldest = rowAt(2);
		send(QEvent::MouseButtonPress, oldest, Qt::LeftButton, Qt::LeftButton);
		REQUIRE(backend.picked == 1u);
		backend.captureReplay();
		send(QEvent::MouseButtonRelease, oldest, Qt::LeftButton, Qt::NoButton);
		QCoreApplication::processEvents();
		CHECK(backend.picked == 4u);
		CHECK(shown() == 4u);
	}
	SECTION("a capture during the second click of a double click")
	{
		const QPoint oldest = rowAt(2);
		send(QEvent::MouseButtonPress, oldest, Qt::LeftButton, Qt::LeftButton);
		send(QEvent::MouseButtonRelease, oldest, Qt::LeftButton, Qt::NoButton);
		QCoreApplication::processEvents();
		REQUIRE(backend.picked == 1u);
		send(QEvent::MouseButtonDblClick, oldest, Qt::LeftButton, Qt::LeftButton);
		backend.captureReplay();
		send(QEvent::MouseButtonRelease, oldest, Qt::LeftButton, Qt::NoButton);
		QCoreApplication::processEvents();
		CHECK(backend.picked == 4u);
		CHECK(shown() == 4u);
	}
	SECTION("a press whose release never came")
	{
		send(QEvent::MouseButtonPress, rowAt(1), Qt::LeftButton, Qt::LeftButton);
		backend.captureReplay();
		dock.refresh();
		CHECK(list->count() == 3);
		// The pointer moves on with no button down: the list catches up.
		send(QEvent::MouseMove, rowAt(0), Qt::NoButton, Qt::NoButton);
		dock.refresh();
		CHECK(list->count() == 4);
		CHECK(shown() == 4u);
	}
	SECTION("a press whose release went to a dialog")
	{
		send(QEvent::MouseButtonPress, rowAt(1), Qt::LeftButton, Qt::LeftButton);
		backend.captureReplay();
		dock.refresh();
		REQUIRE(list->count() == 3);
		// The dialog takes the focus, and the pointer never comes back over the list.
		QFocusEvent focusOut(QEvent::FocusOut, Qt::ActiveWindowFocusReason);
		QApplication::sendEvent(list, &focusOut);
		dock.refresh();
		CHECK(list->count() == 4);
		CHECK(shown() == 4u);
	}
}

TEST_CASE("a media source left out of activation says why")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].state = SourceState::Waiting;
	backend.shown[0].activationLeftOut = true;
	backend.current.sources["uuid-camera-1"].selected = true;
	TapeloopDock dock(backend, localeText());
	const QTableWidgetItem *status = child<QTableWidget>(dock, "sources")->item(0, 2);
	CHECK_FALSE(status->icon().isNull());
	CHECK(status->toolTip().contains("unpauses or refreshes when it becomes active"));

	// Unselected, it has nothing to explain.
	backend.current.sources["uuid-camera-1"].selected = false;
	dock.refresh();
	const QTableWidgetItem *refreshed = child<QTableWidget>(dock, "sources")->item(0, 2);
	CHECK(refreshed->icon().isNull());
	CHECK(refreshed->toolTip().isEmpty());
}

TEST_CASE("a source whose HEVC encoder failed says it goes on in H.264")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].state = SourceState::Failed;
	backend.shown[0].hevcFailed = true;
	backend.current.sources["uuid-camera-1"].selected = true;
	TapeloopDock dock(backend, localeText());
	const QTableWidgetItem *status = child<QTableWidget>(dock, "sources")->item(0, 2);
	CHECK(status->text() == localeText()("Dock.Status.Failed"));
	CHECK_FALSE(status->icon().isNull());
	CHECK(status->toolTip() == localeText()("Dock.Status.HevcFailed.Tooltip"));

	// Running again, on the CPU as the order went on to x264, it says both.
	backend.shown[0].state = SourceState::Running;
	backend.shown[0].encoderPath = tapeloop::EncoderPath::Software;
	dock.refresh();
	const QString both = child<QTableWidget>(dock, "sources")->item(0, 2)->toolTip();
	CHECK(both.startsWith(localeText()("Dock.Status.Software.Tooltip")));
	CHECK(both.endsWith(localeText()("Dock.Status.HevcFallback.Tooltip")));

	// Unticked, it has nothing to say.
	backend.current.sources["uuid-camera-1"].selected = false;
	dock.refresh();
	CHECK(child<QTableWidget>(dock, "sources")->item(0, 2)->toolTip().isEmpty());
}

TEST_CASE("a source on its way to H.264 is not said to need a start")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].hevcFailed = true;
	backend.current.sources["uuid-camera-1"].selected = true;
	TapeloopDock dock(backend, localeText());
	const QTableWidgetItem *status = child<QTableWidget>(dock, "sources")->item(0, 2);
	const QString fallback = localeText()("Dock.Status.HevcFallback.Tooltip");
	const std::pair<SourceState, const char *> notes[] = {
		{SourceState::Waiting, "Dock.Status.Waiting.Tooltip"},
		{SourceState::WaitingForVideoMemory, "Dock.Status.WaitingForVideoMemory.Tooltip"},
		{SourceState::NoVideoMemory, "Dock.Status.NoVideoMemory.Tooltip"},
		{SourceState::TooLarge, "Dock.Status.TooLarge.Tooltip"},
	};
	for (const auto &[state, note] : notes) {
		CAPTURE(note);
		backend.shown[0].state = state;
		dock.refresh();
		CHECK(status->toolTip() == localeText()(note) + "\n\n" + fallback);
	}

	backend.shown[0].state = SourceState::Stopped;
	dock.refresh();
	CHECK(status->toolTip() == localeText()("Dock.Status.HevcFailed.Tooltip"));
}

TEST_CASE("the activation checkbox follows the settings")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	auto *activate = child<QCheckBox>(dock, "activateOffAir");
	CHECK_FALSE(activate->isChecked());
	backend.current.activateOffAir = true;
	dock.refresh();
	CHECK(activate->isChecked());
	CHECK(activate->toolTip().contains("monitor"));
	CHECK(backend.settingsChanges == 0);
}

TEST_CASE("a source waiting for a picture says so with an icon and a tooltip")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].state = SourceState::Waiting;
	backend.current.sources["uuid-camera-1"].selected = true;
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");

	const QTableWidgetItem *status = table->item(0, 2);
	CHECK(status->text() == "Waiting for a picture");
	CHECK_FALSE(status->icon().isNull());
	CHECK(status->toolTip().contains("starts its buffer as soon as it has one"));

	backend.shown[0].state = SourceState::Running;
	dock.refresh();
	CHECK(table->item(0, 2)->icon().isNull());
	CHECK(table->item(0, 2)->toolTip().isEmpty());
}

TEST_CASE("a source short of video memory says whether it is tried again or what to do")
{
	FakeBackend backend;
	addSources(backend);
	backend.isRunning = true;
	backend.shown[0].state = SourceState::Waiting;
	backend.current.sources["uuid-camera-1"].selected = true;
	TapeloopDock dock(backend, localeText());
	const QTableWidgetItem *status = child<QTableWidget>(dock, "sources")->item(0, 2);
	const auto turnsTo = [&](SourceState state) {
		backend.shown[0].state = state;
		dock.refresh();
	};

	turnsTo(SourceState::WaitingForVideoMemory);
	CHECK(status->text() == "Waiting for video memory");
	CHECK_FALSE(status->icon().isNull());
	CHECK(status->toolTip() == localeText()("Dock.Status.WaitingForVideoMemory.Tooltip"));
	CHECK(status->toolTip().contains("tries again on its own"));

	turnsTo(SourceState::NoVideoMemory);
	CHECK(status->text() == "Not enough video memory");
	CHECK_FALSE(status->icon().isNull());
	CHECK(status->toolTip() == localeText()("Dock.Status.NoVideoMemory.Tooltip"));
	CHECK(status->toolTip().contains("no longer tries on its own"));
	CHECK(status->toolTip().endsWith("untick this source and tick it again."));

	turnsTo(SourceState::Running);
	CHECK(status->text() == "0.0 s, 0.0 MB");
	CHECK(status->icon().isNull());
	CHECK(status->toolTip().isEmpty());

	turnsTo(SourceState::NoVideoMemory);
	backend.current.sources["uuid-camera-1"].selected = false;
	dock.refresh();
	CHECK(status->text().isEmpty());
	CHECK(status->icon().isNull());
	CHECK(status->toolTip().isEmpty());
}

TEST_CASE("a source too large to capture says so")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].state = SourceState::TooLarge;
	backend.current.sources["uuid-camera-1"].selected = true;
	TapeloopDock dock(backend, localeText());
	const QTableWidgetItem *status = child<QTableWidget>(dock, "sources")->item(0, 2);
	CHECK(status->text() == "Too large to capture");
	CHECK_FALSE(status->icon().isNull());
	CHECK(status->toolTip().contains("over 8192 pixels on a side"));
	CHECK(status->toolTip().contains("open its Properties for a moment while it is smaller"));

	backend.shown[0].state = SourceState::Running;
	dock.refresh();
	CHECK(status->icon().isNull());
	CHECK(status->toolTip().isEmpty());
}

TEST_CASE("what keeps a buffer from starting is not put down to activation")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].activationLeftOut = true;
	backend.current.sources["uuid-camera-1"].selected = true;
	TapeloopDock dock(backend, localeText());
	const QTableWidgetItem *status = child<QTableWidget>(dock, "sources")->item(0, 2);
	const QString activation = localeText()("Dock.Status.NotActivated.Tooltip");
	for (const SourceState state :
	     {SourceState::WaitingForVideoMemory, SourceState::NoVideoMemory, SourceState::TooLarge}) {
		backend.shown[0].state = state;
		dock.refresh();
		CHECK_FALSE(status->toolTip().isEmpty());
		CHECK_FALSE(status->toolTip().contains(activation));
	}
	backend.shown[0].state = SourceState::Running;
	dock.refresh();
	CHECK(status->toolTip() == activation);
}

TEST_CASE("a source running on little video memory says so beside its other notes")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].state = SourceState::Running;
	backend.shown[0].lowVideoMemory = true;
	backend.current.sources["uuid-camera-1"].selected = true;
	TapeloopDock dock(backend, localeText());
	const QTableWidgetItem *status = child<QTableWidget>(dock, "sources")->item(0, 2);
	const QString low = localeText()("Dock.Status.LowVideoMemory.Tooltip");
	CHECK(low.contains("OBS may stutter: it is not the optimal path"));
	CHECK(status->text() == "0.0 s, 0.0 MB");
	CHECK_FALSE(status->icon().isNull());
	CHECK(status->toolTip() == low);

	backend.shown[0].encoderPath = tapeloop::EncoderPath::Software;
	backend.shown[0].budgetLimited = true;
	backend.shown[0].hevcFailed = true;
	dock.refresh();
	CHECK(status->toolTip() == localeText()("Dock.Status.Software.Tooltip") + "\n\n" +
					   localeText()("Dock.Status.BudgetLimited.Tooltip") + "\n\n" +
					   localeText()("Dock.Status.HevcFallback.Tooltip") + "\n\n" + low);
	backend.shown[0].hevcFailed = false;

	// A capture that fails keeps what it was short of, which no longer matters.
	backend.shown[0].state = SourceState::Failed;
	dock.refresh();
	CHECK(status->text() == "Encoder failed");
	CHECK(status->toolTip().isEmpty());

	backend.shown[0].state = SourceState::Running;
	backend.shown[0].lowVideoMemory = false;
	dock.refresh();
	CHECK(status->toolTip().contains("x264"));
	CHECK_FALSE(status->toolTip().contains(low));
}

TEST_CASE("the dock picks up sources that come and go")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");

	backend.shown.pop_back();
	dock.refresh();
	CHECK(table->rowCount() == 2);
	backend.shown.push_back({"uuid-replay", "Replay", false, SourceState::Stopped, 0s, 0});
	dock.refresh();
	REQUIRE(table->rowCount() == 3);
	CHECK(table->item(2, 0)->text() == "Replay");
}

TEST_CASE("Home and End reach the first and last replay that can be picked")
{
	using tapeloop::ReplayState;
	FakeBackend backend;
	addSources(backend);
	const auto at = std::chrono::system_clock::now();
	backend.captured = {
		{3, at, 1, {}, "Copa 2026-10-10 18-30", ReplayState::Stored, "2026-10-10 18-41-02"},
		{2, at, 1, {}, "Liga 2026-10-09 21-00", ReplayState::Stored, "2026-10-09 21-03-11"},
		{1, at, 1, {}, "Liga 2026-10-09 21-00", ReplayState::Damaged, "2026-10-09 21-01-40"},
	};
	backend.captures = 3;
	backend.picked = 3;
	TapeloopDock dock(backend, localeText());
	dock.refresh();
	auto *list = child<QListWidget>(dock, "replays");
	REQUIRE(list->count() == 5);
	REQUIRE(list->currentRow() == 1);

	// The first row names a broadcast and the last is damaged: neither can be current.
	SECTION("End")
	{
		QKeyEvent end(QEvent::KeyPress, Qt::Key_End, Qt::NoModifier);
		QApplication::sendEvent(list, &end);
		CHECK(backend.picked == 2u);
		CHECK(list->currentRow() == 3);
	}
	SECTION("Home")
	{
		backend.picked = 2;
		dock.refresh();
		REQUIRE(list->currentRow() == 3);
		QKeyEvent home(QEvent::KeyPress, Qt::Key_Home, Qt::NoModifier);
		QApplication::sendEvent(list, &home);
		CHECK(backend.picked == 3u);
		CHECK(list->currentRow() == 1);
	}
}

TEST_CASE("the start and stop button follows the buffer lifecycle")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	auto *button = child<QPushButton>(dock, "startStop");

	CHECK(button->text() == "Start buffers");
	CHECK(button->isEnabled());
	button->click();
	CHECK(backend.toggles == 1);
	CHECK(button->text() == "Stop buffers");

	backend.manualEnabled = false;
	dock.refresh();
	CHECK_FALSE(button->isEnabled());
	CHECK_FALSE(button->toolTip().isEmpty());
}

TEST_CASE("the global settings in the dock reach the backend")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());

	auto *length = child<QSpinBox>(dock, "length");
	CHECK(length->value() == 60);
	CHECK(length->minimum() == 10);
	CHECK(length->maximum() == 300);
	length->setValue(90);
	CHECK(backend.current.length == 90s);

	auto *resolution = child<QComboBox>(dock, "resolution");
	REQUIRE(resolution->count() == 7);
	resolution->setCurrentIndex(4);
	CHECK(backend.current.resolution == ReplayResolution{ResolutionMode::Fixed, 720});
	resolution->setCurrentIndex(1);
	CHECK(backend.current.resolution.mode == ResolutionMode::Output);

	auto *startWithOutputs = child<QCheckBox>(dock, "startWithOutputs");
	CHECK(startWithOutputs->isChecked());
	startWithOutputs->setChecked(false);
	CHECK_FALSE(backend.current.startWithOutputs);

	auto *activate = child<QCheckBox>(dock, "activateOffAir");
	CHECK_FALSE(activate->isChecked());
	CHECK_FALSE(activate->toolTip().isEmpty());
	activate->setChecked(true);
	CHECK(backend.current.activateOffAir);
	auto *forceH264 = child<QCheckBox>(dock, "forceH264");
	CHECK_FALSE(forceH264->isChecked());
	CHECK_FALSE(forceH264->toolTip().isEmpty());
	forceH264->setChecked(true);
	CHECK(backend.current.forceH264);
}

TEST_CASE("the source settings dialog sets and clears a source's own settings")
{
	BufferSettings global;
	global.length = 90s;
	SourceSettings current;
	current.selected = true;
	tapeloop::ui::SourceSettingsDialog dialog("Camera 1", current, global, localeText());

	CHECK(dialog.windowTitle() == "Settings for Camera 1");
	auto *length = child<QSpinBox>(dialog, "length");
	CHECK(length->value() == 90);
	CHECK_FALSE(length->isEnabled());
	child<QCheckBox>(dialog, "ownLength")->setChecked(true);
	CHECK(length->isEnabled());
	length->setValue(30);
	child<QCheckBox>(dialog, "ownResolution")->setChecked(true);
	child<QComboBox>(dialog, "resolution")->setCurrentIndex(6);

	auto *activate = child<QCheckBox>(dialog, "activate");
	CHECK_FALSE(activate->isEnabled());
	child<QCheckBox>(dialog, "ownActivation")->setChecked(true);
	CHECK(activate->isEnabled());
	activate->setChecked(true);

	SourceSettings result = dialog.chosen();
	CHECK(result.length == 30s);
	CHECK(result.resolution == ReplayResolution{ResolutionMode::Fixed, 2160});
	CHECK(result.activateOffAir == true);

	child<QCheckBox>(dialog, "ownLength")->setChecked(false);
	child<QCheckBox>(dialog, "ownResolution")->setChecked(false);
	child<QCheckBox>(dialog, "ownActivation")->setChecked(false);
	result = dialog.chosen();
	CHECK_FALSE(result.length);
	CHECK_FALSE(result.resolution);
	CHECK_FALSE(result.activateOffAir);
}

TEST_CASE("the on-air settings dialog starts from the defaults")
{
	const AirSettingsDialog dialog({}, {}, localeText(), {});
	for (const char *part : {"intro", "outro"}) {
		const std::string name(part);
		CHECK(child<QComboBox>(dialog, (name + "Kind").c_str())->currentText() == "None");
		CHECK(child<QComboBox>(dialog, (name + "Transition").c_str())->count() == 1);
		CHECK(child<QComboBox>(dialog, (name + "Transition").c_str())->currentText() == "Default fade");
		CHECK(child<QSpinBox>(dialog, (name + "Duration").c_str())->value() == 300);
		CHECK(child<QDoubleSpinBox>(dialog, (name + "ImageTime").c_str())->value() == 3.0);
	}
	CHECK(dialog.chosen() == AirSettings{});
}

TEST_CASE("the on-air settings dialog gives back what it was given")
{
	AirSettings current;
	current.intro.kind = AirMediaKind::Video;
	current.intro.path = "/media/intro \xC3\xB1.mp4";
	current.into.name = "Swipe";
	current.into.duration = 1250ms;
	current.outro.kind = AirMediaKind::Image;
	current.outro.path = "/media/outro.png";
	current.outro.imageTime = 7500ms;
	current.back.name = "Gone";
	current.back.duration = 50ms;
	const AirSettingsDialog dialog(current, {"Swipe", "Fade"}, localeText(), {});
	CHECK(dialog.chosen() == current);
	CHECK(child<QComboBox>(dialog, "introTransition")->currentText() == "Swipe");
	CHECK(child<QComboBox>(dialog, "outroTransition")->currentText() == "Gone (not found)");

	// A path and an image time kept while the kind does not use them.
	AirSettings unused;
	unused.intro.path = "/media/old.mp4";
	unused.intro.imageTime = 4000ms;
	unused.outro.kind = AirMediaKind::Video;
	unused.outro.imageTime = 9000ms;
	CHECK(AirSettingsDialog(unused, {}, localeText(), {}).chosen() == unused);

	// A saved file can hold an image time finer than the box's tenths, which stays until
	// the box is changed.
	AirSettings fine;
	fine.intro.kind = AirMediaKind::Image;
	fine.intro.imageTime = 1234ms;
	const AirSettingsDialog fineDialog(fine, {}, localeText(), {});
	CHECK(child<QDoubleSpinBox>(fineDialog, "introImageTime")->value() == 1.2);
	CHECK(fineDialog.chosen() == fine);
	child<QDoubleSpinBox>(fineDialog, "introImageTime")->setValue(1.5);
	CHECK(fineDialog.chosen().intro.imageTime == 1500ms);
}

TEST_CASE("the on-air settings dialog changes every part of the settings")
{
	const AirSettingsDialog dialog({}, {"Swipe", "Ghost"}, localeText(), {});
	child<QComboBox>(dialog, "introKind")->setCurrentIndex(1);
	child<QLineEdit>(dialog, "introFile")->setText("/media/intro.mp4");
	child<QComboBox>(dialog, "introTransition")->setCurrentText("Swipe");
	child<QSpinBox>(dialog, "introDuration")->setValue(800);
	child<QComboBox>(dialog, "outroKind")->setCurrentIndex(2);
	child<QLineEdit>(dialog, "outroFile")->setText("/media/outro.png");
	child<QDoubleSpinBox>(dialog, "outroImageTime")->setValue(4.5);
	child<QComboBox>(dialog, "outroTransition")->setCurrentText("Ghost");
	child<QSpinBox>(dialog, "outroDuration")->setValue(900);

	AirSettings expected;
	expected.intro.kind = AirMediaKind::Video;
	expected.intro.path = "/media/intro.mp4";
	expected.into = {"Swipe", 800ms};
	expected.outro.kind = AirMediaKind::Image;
	expected.outro.path = "/media/outro.png";
	expected.outro.imageTime = 4500ms;
	expected.back = {"Ghost", 900ms};
	CHECK(dialog.chosen() == expected);

	child<QComboBox>(dialog, "introTransition")->setCurrentIndex(0);
	CHECK(dialog.chosen().into.name.empty());
}

TEST_CASE("the on-air settings dialog lists the transitions by name, whatever the case")
{
	AirSettings current;
	current.into.name = "Gone";
	const AirSettingsDialog dialog(current, {"swipe", "Ghost", "", "Fade", "cut"}, localeText(), {});

	const auto items = [&](const char *name) {
		QStringList texts;
		const auto *combo = child<QComboBox>(dialog, name);
		for (int i = 0; i < combo->count(); ++i) {
			texts.append(combo->itemText(i));
		}
		return texts;
	};
	// OBS's fade stays first, apart from a transition the user named Fade, and the missing
	// name is on offer only where it was picked.
	CHECK(items("introTransition") ==
	      QStringList{"Default fade", "cut", "Fade", "Ghost", "swipe", "Gone (not found)"});
	CHECK(items("outroTransition") == QStringList{"Default fade", "cut", "Fade", "Ghost", "swipe"});
	CHECK(child<QComboBox>(dialog, "introTransition")->currentText() == "Gone (not found)");
	CHECK(child<QComboBox>(dialog, "outroTransition")->currentIndex() == 0);
}

TEST_CASE("the on-air settings dialog enables what the kind uses")
{
	AirSettings current;
	current.outro.kind = AirMediaKind::Image;
	const AirSettingsDialog dialog(current, {}, localeText(), {});
	auto *kind = child<QComboBox>(dialog, "introKind");
	auto *file = child<QLineEdit>(dialog, "introFile");
	auto *browse = child<QPushButton>(dialog, "introBrowse");
	auto *imageTime = child<QDoubleSpinBox>(dialog, "introImageTime");

	CHECK_FALSE(file->isEnabled());
	CHECK_FALSE(browse->isEnabled());
	CHECK_FALSE(imageTime->isEnabled());
	CHECK(child<QLineEdit>(dialog, "outroFile")->isEnabled());
	CHECK(child<QPushButton>(dialog, "outroBrowse")->isEnabled());
	CHECK(child<QDoubleSpinBox>(dialog, "outroImageTime")->isEnabled());

	kind->setCurrentIndex(1);
	CHECK(file->isEnabled());
	CHECK(browse->isEnabled());
	CHECK_FALSE(imageTime->isEnabled());
	kind->setCurrentIndex(2);
	CHECK(file->isEnabled());
	CHECK(browse->isEnabled());
	CHECK(imageTime->isEnabled());
	kind->setCurrentIndex(0);
	CHECK_FALSE(file->isEnabled());
	CHECK_FALSE(browse->isEnabled());
	CHECK_FALSE(imageTime->isEnabled());

	// The transitions apply with or without an intro or outro.
	CHECK(child<QComboBox>(dialog, "introTransition")->isEnabled());
	CHECK(child<QSpinBox>(dialog, "introDuration")->isEnabled());
}

TEST_CASE("the on-air settings dialog keeps its values in range")
{
	const AirSettingsDialog dialog({}, {}, localeText(), {});
	auto *imageTime = child<QDoubleSpinBox>(dialog, "introImageTime");
	CHECK(imageTime->minimum() == 0.5);
	CHECK(imageTime->maximum() == 60.0);
	CHECK(imageTime->singleStep() == 0.5);
	auto *duration = child<QSpinBox>(dialog, "introDuration");
	CHECK(duration->minimum() == 50);
	CHECK(duration->maximum() == 20000);
	CHECK(duration->singleStep() == 50);
}

TEST_CASE("every control of the on-air settings dialog is reached with the keyboard in order")
{
	AirSettings current;
	current.intro.kind = AirMediaKind::Image;
	current.outro.kind = AirMediaKind::Image;
	AirSettingsDialog dialog(current, {}, localeText(), {{}, {}, true, {}, true});
	dialog.show();
	QCoreApplication::processEvents();
	QStringList order;
	std::vector<const QWidget *> controls;
	QWidget *widget = child<QComboBox>(dialog, "introKind");
	const QWidget *first = widget;
	do {
		if ((widget->focusPolicy() & Qt::TabFocus) != 0 && !widget->objectName().isEmpty() &&
		    !widget->objectName().startsWith("qt_")) {
			order.append(widget->objectName());
			controls.push_back(widget);
		}
		widget = widget->nextInFocusChain();
	} while (widget != first);
	CHECK(order == QStringList{"introKind",         "introFile",       "introBrowse",     "introImageTime",
				   "introTransition",   "introDuration",   "outroKind",       "outroFile",
				   "outroBrowse",       "outroImageTime",  "outroTransition", "outroDuration",
				   "replayAudioSource", "replayAudioMode", "replayVolume",    "slowMotionAudio",
				   "replayTrack1",      "replayTrack2",    "replayTrack3",    "replayTrack4",
				   "replayTrack5",      "replayTrack6"});

	// And it is the order they are read in, box by box.
	for (size_t i = 1; i < controls.size(); ++i) {
		if (controls[i]->parentWidget() != controls[i - 1]->parentWidget()) {
			continue;
		}
		CAPTURE(controls[i]->objectName());
		const QRect before = controls[i - 1]->geometry();
		const QRect after = controls[i]->geometry();
		CHECK((after.top() > before.bottom() || after.left() > before.right()));
	}
}

TEST_CASE("every label of the on-air settings dialog names its control")
{
	const AirSettingsDialog dialog({}, {}, localeText(), {{}, {}, true, {}, true});
	QStringList named;
	QStringList notes;
	for (const QLabel *label : dialog.findChildren<QLabel *>()) {
		if (label->buddy()) {
			named.append(label->text() + " " + label->buddy()->objectName());
		} else {
			notes.append(label->objectName());
		}
	}
	named.sort();
	CHECK(named == QStringList{"Audio tracks replayTrack1", "File introFile", "File outroFile",
				   "Image time introImageTime", "Image time outroImageTime", "Intro introKind",
				   "Outro outroKind", "Replay audio from replayAudioSource",
				   "Replay volume replayVolume", "Transition introTransition",
				   "Transition outroTransition", "With audio replayAudioMode"});
	CHECK(notes == QStringList{"replayAudioModeNote", "slowMotionPitch", "noReplayTracks"});
}

TEST_CASE("the on-air settings dialog browses for a file of the kind picked")
{
	const QTemporaryDir directory;
	REQUIRE(directory.isValid());
	const QString video = directory.filePath("intro.mp4");
	const QString image = directory.filePath("intro.png");
	for (const QString &path : {video, image}) {
		QFile file(path);
		REQUIRE(file.open(QIODevice::WriteOnly));
	}

	AirSettings current;
	current.intro.kind = AirMediaKind::Video;
	current.intro.path = video.toStdString();
	AirSettingsDialog dialog(current, {}, localeText(), {});
	child<QPushButton>(dialog, "introBrowse")->click();
	auto *files = dialog.findChild<QFileDialog *>("airFile");
	REQUIRE(files);
	CHECK(files->isModal());
	CHECK(files->nameFilters().first().startsWith("Video files (*.mp4 "));
	CHECK(files->nameFilters().last() == "All files (*)");
	CHECK(files->directory().absolutePath() == QDir(directory.path()).absolutePath());
	files->reject();
	CHECK(dialog.chosen() == current);
	QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
	CHECK_FALSE(dialog.findChild<QFileDialog *>("airFile"));

	child<QComboBox>(dialog, "introKind")->setCurrentIndex(2);
	child<QPushButton>(dialog, "introBrowse")->click();
	files = dialog.findChild<QFileDialog *>("airFile");
	REQUIRE(files);
	CHECK(files->nameFilters().first().startsWith("Image files (*.bmp "));
	files->selectFile(image);
	static_cast<QDialog *>(files)->accept();
	CHECK(child<QLineEdit>(dialog, "introFile")->text() == image);
	CHECK(child<QLineEdit>(dialog, "outroFile")->text().isEmpty());
	QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
	CHECK_FALSE(dialog.findChild<QFileDialog *>("airFile"));
}

TEST_CASE("the on-air settings button writes only what the dialog changed")
{
	FakeBackend backend;
	backend.collections = 1;
	backend.transitionNames = {"Swipe"};
	backend.current.air.back.name = "Gone";
	TapeloopDock dock(backend, localeText());
	auto *button = child<QPushButton>(dock, "airSettings");
	const auto dialogGone = [&] {
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		return airDialog(dock) == nullptr;
	};

	CHECK(button->text() == "On-air settings...");
	button->click();
	AirSettingsDialog *dialog = airDialog(dock);
	REQUIRE(dialog);
	CHECK(dialog->isModal());
	CHECK(child<QComboBox>(*dialog, "introTransition")->findText("Swipe") >= 0);
	dialog->accept();
	CHECK(backend.settingsChanges == 0);
	CHECK(dialogGone());

	button->click();
	dialog = airDialog(dock);
	REQUIRE(dialog);
	child<QSpinBox>(*dialog, "outroDuration")->setValue(2000);
	dialog->reject();
	CHECK(backend.settingsChanges == 0);
	CHECK(dialogGone());

	button->click();
	dialog = airDialog(dock);
	REQUIRE(dialog);
	child<QComboBox>(*dialog, "introTransition")->setCurrentText("Swipe");
	dialog->accept();
	CHECK(backend.settingsChanges == 1);
	CHECK(backend.current.air.into.name == "Swipe");
	CHECK(backend.current.air.back.name == "Gone");
	CHECK(dialogGone());

	// Set back to what it was, which leaves nothing to save.
	button->click();
	dialog = airDialog(dock);
	REQUIRE(dialog);
	child<QSpinBox>(*dialog, "introDuration")->setValue(1000);
	child<QSpinBox>(*dialog, "introDuration")->setValue(300);
	dialog->accept();
	CHECK(backend.settingsChanges == 1);
	CHECK(dialogGone());
}

TEST_CASE("on-air settings opened under another scene collection are dropped")
{
	FakeBackend backend;
	backend.current.air.into.name = "Swipe";
	TapeloopDock dock(backend, localeText());
	child<QPushButton>(dock, "airSettings")->click();
	AirSettingsDialog *dialog = airDialog(dock);
	REQUIRE(dialog);
	child<QSpinBox>(*dialog, "introDuration")->setValue(2000);

	backend.current.air.into.name = "Other";
	dialog->accept();
	CHECK(backend.settingsChanges == 0);
	CHECK(backend.current.air.into.name == "Other");
	CHECK(backend.current.air.into.duration == 300ms);
}

TEST_CASE("on-air settings are dropped under another scene collection with the same settings")
{
	FakeBackend backend;
	backend.audioChoices = {{"uuid-mic", "Mic/Aux"}};
	TapeloopDock dock(backend, localeText());
	child<QPushButton>(dock, "airSettings")->click();
	AirSettingsDialog *dialog = airDialog(dock);
	REQUIRE(dialog);

	SECTION("with a transition changed")
	{
		child<QSpinBox>(*dialog, "introDuration")->setValue(2000);
	}
	SECTION("with a replay audio source picked")
	{
		child<QComboBox>(*dialog, "replayAudioSource")->setCurrentIndex(1);
	}
	SECTION("with the volume changed")
	{
		child<QDoubleSpinBox>(*dialog, "replayVolume")->setValue(-20.0);
	}
	++backend.collections;
	dialog->accept();
	CHECK(backend.settingsChanges == 0);
}

TEST_CASE("the on-air settings write the rest of the settings as they are now")
{
	FakeBackend backend;
	backend.audioChoices = {{"uuid-mic", "Mic/Aux"}};
	TapeloopDock dock(backend, localeText());
	child<QPushButton>(dock, "airSettings")->click();
	AirSettingsDialog *dialog = airDialog(dock);
	REQUIRE(dialog);
	backend.current.length = 77s;

	SECTION("with a transition changed")
	{
		child<QSpinBox>(*dialog, "introDuration")->setValue(2000);
		dialog->accept();
		CHECK(backend.current.air.into.duration == 2000ms);
	}
	SECTION("with a replay audio source picked")
	{
		child<QComboBox>(*dialog, "replayAudioSource")->setCurrentIndex(1);
		dialog->accept();
		CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-mic", "Mic/Aux"});
	}
	CHECK(backend.settingsChanges == 1);
	CHECK(backend.current.length == 77s);
}

TEST_CASE("the on-air settings dialog lists none and then the audio sources as they come")
{
	const std::vector<AudioSourceChoice> sources{{"uuid-mic", "Mic/Aux"}, {"uuid-camera", "Camera 1"}};
	const AirSettingsDialog dialog({}, {}, localeText(), {{}, sources});
	auto *combo = child<QComboBox>(dialog, "replayAudioSource");
	REQUIRE(combo->count() == 3);
	CHECK(combo->itemText(0) == "None");
	CHECK(combo->itemText(1) == "Mic/Aux");
	CHECK(combo->itemText(2) == "Camera 1");
	CHECK(combo->currentIndex() == 0);
	CHECK(combo->isEnabled());
	CHECK_FALSE(dialog.findChild<QLabel *>("replayAudioReason"));
	CHECK(dialog.chosenAudio() == ReplayAudioSource{});

	combo->setCurrentIndex(2);
	CHECK(dialog.chosenAudio() == ReplayAudioSource{"uuid-camera", "Camera 1"});
	combo->setCurrentIndex(0);
	CHECK(dialog.chosenAudio() == ReplayAudioSource{});
}

TEST_CASE("the on-air settings dialog keeps a missing audio source with its name")
{
	const ReplayAudioSource gone{"uuid-gone", "Commentary"};
	const AirSettingsDialog dialog({}, {}, localeText(),
				       {gone, {{"uuid-mic", "Mic/Aux"}, {"uuid-gone", "Commentary", true}}});
	auto *combo = child<QComboBox>(dialog, "replayAudioSource");
	CHECK(combo->currentText() == "Commentary (not found)");
	CHECK(dialog.chosenAudio() == gone);

	combo->setCurrentIndex(1);
	CHECK(dialog.chosenAudio() == ReplayAudioSource{"uuid-mic", "Mic/Aux"});
	combo->setCurrentIndex(2);
	CHECK(dialog.chosenAudio() == gone);
	combo->setCurrentIndex(0);
	CHECK(dialog.chosenAudio() == ReplayAudioSource{});

	// Not even a source missing from the list is lost.
	CHECK(AirSettingsDialog({}, {}, localeText(), {gone, {}}).chosenAudio() == gone);
}

TEST_CASE("the on-air settings dialog tells audio sources of one name apart")
{
	const ReplayAudioSource first{"uuid-1", "Mic"};
	const ReplayAudioSource second{"uuid-2", "Mic"};
	const std::vector<AudioSourceChoice> sources{{"uuid-1", "Mic"}, {"uuid-2", "Mic"}};

	const AirSettingsDialog onFirst({}, {}, localeText(), {first, sources});
	auto *combo = child<QComboBox>(onFirst, "replayAudioSource");
	CHECK(combo->currentIndex() == 1);
	CHECK(onFirst.chosenAudio() == first);
	combo->setCurrentIndex(2);
	CHECK(onFirst.chosenAudio() == second);

	const AirSettingsDialog onSecond({}, {}, localeText(), {second, sources});
	combo = child<QComboBox>(onSecond, "replayAudioSource");
	CHECK(combo->currentIndex() == 2);
	CHECK(onSecond.chosenAudio() == second);
	combo->setCurrentIndex(1);
	CHECK(onSecond.chosenAudio() == first);
}

TEST_CASE("a long name of an audio source does not widen the on-air settings dialog")
{
	const AirSettingsDialog plain({}, {}, localeText(), {});
	// The longest OBS lets a user type, in the widest letter.
	const std::string longest(170, 'W');
	const ReplayAudioSource current{"uuid-1", longest};
	AirSettingsDialog dialog({}, {}, localeText(), {current, {{"uuid-1", longest}, {"uuid-2", "Mic"}}});
	CHECK(dialog.minimumSizeHint().width() == plain.minimumSizeHint().width());
	CHECK(dialog.sizeHint().width() == plain.sizeHint().width());
	auto *combo = child<QComboBox>(dialog, "replayAudioSource");
	CHECK(combo->itemText(1).toStdString() == longest);
	CHECK(dialog.chosenAudio() == current);
}

namespace {

// Whether the closed list shows its entry to the end, where the mark of a missing one is.
bool showsAsMissing(const QComboBox &combo)
{
	QStyleOptionComboBox option;
	option.initFrom(&combo);
	const QRect field =
		combo.style()->subControlRect(QStyle::CC_ComboBox, &option, QStyle::SC_ComboBoxEditField, &combo);
	const QString shown = combo.currentText();
	return shown.endsWith("(not found)") && field.width() > combo.fontMetrics().horizontalAdvance(shown);
}

} // namespace

TEST_CASE("the closed list shows that an audio source OBS named is missing")
{
	const auto *const styleName = GENERATE("Fusion", "Windows");
	const std::string name =
		GENERATE("Audio Output Capture", "Captura de salida de audio", "Application Audio Capture (BETA)");
	CAPTURE(styleName, name);
	const ApplicationStyle style(styleName);
	AirSettingsDialog dialog({}, {}, localeText(), {{"uuid-gone", name}, {{"uuid-gone", name, true}}});
	auto *combo = child<QComboBox>(dialog, "replayAudioSource");
	dialog.resize(dialog.sizeHint());
	dialog.show();
	CHECK(dialog.width() == AirSettingsDialog({}, {}, localeText(), {}).sizeHint().width());
	CHECK(showsAsMissing(*combo));
}

TEST_CASE("the closed list shows that a transition is missing")
{
	const auto *const styleName = GENERATE("Fusion", "Windows");
	const std::string name = GENERATE("Fade to Color", "Replay Stinger", "Stinger to replay");
	CAPTURE(styleName, name);
	const ApplicationStyle style(styleName);
	const ApplicationStyleSheet sheet(GENERATE("", kThemeMeasures));
	AirSettings air;
	air.into.name = name;
	air.back.name = name;
	AirSettingsDialog dialog(air, {"Cut"}, localeText(), {});
	dialog.resize(dialog.sizeHint());
	dialog.show();
	CHECK(showsAsMissing(*child<QComboBox>(dialog, "introTransition")));
	CHECK(showsAsMissing(*child<QComboBox>(dialog, "outroTransition")));
}

TEST_CASE("the list of audio sources has the whole current entry as its tooltip")
{
	const std::string longest(170, 'W');
	const std::string markup = "<b>Mic</b>  & Aux";
	const ReplayAudioSource gone{"uuid-gone", longest};
	const AirSettingsDialog dialog({}, {}, localeText(),
				       {gone, {{"uuid-1", markup}, {"uuid-gone", longest, true}}});
	auto *combo = child<QComboBox>(dialog, "replayAudioSource");
	QTextDocument tip;
	const auto shown = [&] {
		REQUIRE(Qt::mightBeRichText(combo->toolTip()));
		tip.setHtml(combo->toolTip());
		return tip.toPlainText().remove(QChar(0x200B)).toStdString();
	};
	CHECK(shown() == longest + " (not found)");
	CHECK(combo->accessibleDescription().toStdString() == longest + " (not found)");
	// Even a name without a space wraps.
	QLabel label(combo->toolTip());
	label.setWordWrap(true);
	CHECK(label.sizeHint().width() < label.fontMetrics().horizontalAdvance(QString::fromStdString(longest)) / 2);

	combo->setCurrentIndex(1);
	CHECK(shown() == markup);
	CHECK(combo->accessibleDescription().toStdString() == markup);
	combo->setCurrentIndex(0);
	CHECK(shown() == "None");

	const AirSettingsDialog unlisted({}, {}, localeText(), {gone, {}});
	CHECK(child<QComboBox>(unlisted, "replayAudioSource")->toolTip().isEmpty());
}

TEST_CASE("a long name of a transition does not widen the on-air settings dialog")
{
	const std::string longest(170, 'W');
	const AirSettingsDialog plain({}, {}, localeText(), {});
	AirSettings current;
	current.into.name = longest;
	current.back.name = longest;
	const AirSettingsDialog dialog(current, {"Cut"}, localeText(), {});
	CHECK(dialog.minimumSizeHint().width() == plain.minimumSizeHint().width());
	CHECK(dialog.sizeHint().width() == plain.sizeHint().width());
	CHECK(dialog.chosen() == current);

	// What the closed list cuts is in its tooltip.
	for (const char *name : {"introTransition", "outroTransition"}) {
		CAPTURE(name);
		auto *combo = child<QComboBox>(dialog, name);
		CHECK(combo->accessibleDescription().toStdString() == longest + " (not found)");
		QTextDocument tip;
		tip.setHtml(combo->toolTip());
		CHECK(tip.toPlainText().remove(QChar(0x200B)).toStdString() == longest + " (not found)");
		combo->setCurrentIndex(1);
		CHECK(combo->accessibleDescription() == "Cut");
		tip.setHtml(combo->toolTip());
		CHECK(tip.toPlainText() == "Cut");
	}
}

TEST_CASE("the on-air settings dialog fits a small screen in OBS's theme")
{
	const bool longer = GENERATE(false, true);
	const bool supported = GENERATE(true, false);
	const bool advanced = GENERATE(false, true);
	const auto *const measures = GENERATE(kThemeMeasures, kThemeNormalSpacing);
	CAPTURE(longer, supported, advanced, measures);
	const ApplicationStyle style("Fusion");
	const ApplicationStyleSheet sheet(measures);
	AirSettings current;
	current.intro = {AirMediaKind::Video, "C:/Users/Club/Videos/Intro replay 2026.webm"};
	AirSettingsDialog dialog(current, {}, longer ? longerText() : localeText(),
				 {{}, {}, supported, {0.0, false, 0}, advanced});
	dialog.show();
	QCoreApplication::processEvents();
	// A screen 1280 points wide and 720 high, less the taskbar, the title bar and the frame.
	CHECK(dialog.width() <= 1260);
	CHECK(dialog.height() <= 640);
	const auto *over = child<QLabel>(dialog, "replayAudioModeNote");
	CHECK(over->width() >= over->sizeHint().width());
	CHECK(over->height() >= over->sizeHint().height());
	const auto *note = child<QLabel>(dialog, "noReplayTracks");
	CHECK(note->isVisible() == supported);
	CHECK((!supported || note->width() >= note->sizeHint().width()));
	CHECK((!supported || note->height() >= note->sizeHint().height()));
	// The end of the path is what the box shows, and it has the name of the file.
	const auto *file = child<QLineEdit>(dialog, "introFile");
	QStyleOptionFrame option;
	option.initFrom(file);
	const QRect shown = file->style()->subElementRect(QStyle::SE_LineEditContents, &option, file);
	CHECK(shown.width() > file->fontMetrics().horizontalAdvance("Intro replay 2026.webm"));
}

TEST_CASE("the opened lists of names in the on-air settings dialog are wide enough")
{
	// OBS sets Fusion on Linux only. "Windows" does not widen the list by itself, and neither
	// do the styles Qt has on Windows.
	const auto *const styleName = GENERATE("Fusion", "Windows");
	CAPTURE(styleName);
	const ApplicationStyle style(styleName);
	// Of the screen's width, in percent. The first leaves room for the scroll bar and the frame.
	const int share = GENERATE(94, 150);
	const int length = QGuiApplication::primaryScreen()->geometry().width() * share /
			   QFontMetrics(QApplication::font()).horizontalAdvance(QString(100, 'x'));
	const std::string name(static_cast<size_t>(length), 'x');
	// Enough of them for a scroll bar, with the long one out of view.
	std::vector<AudioSourceChoice> sources(30, {"uuid-mic", "Mic"});
	sources.push_back({"uuid-long", name});
	std::vector<std::string> transitions(30, "Cut");
	transitions.push_back(name);
	AirSettingsDialog dialog({}, transitions, localeText(), {{}, sources});
	auto *combo = child<QComboBox>(dialog, GENERATE("replayAudioSource", "introTransition", "outroTransition"));
	dialog.resize(dialog.minimumSizeHint());
	dialog.show();
	const int needed = combo->fontMetrics().horizontalAdvance(QString::fromStdString(name));
	REQUIRE(combo->width() < needed);
	combo->showPopup();
	const QRect screen = combo->screen()->geometry();
	const QRect opened = combo->view()->window()->geometry();
	CHECK(opened.left() >= screen.left());
	CHECK(opened.right() <= screen.right());
	if (share < 100) {
		CHECK(combo->view()->viewport()->width() > needed);
	} else {
		CHECK(opened.width() == screen.width());
	}
	combo->hidePopup();
}

TEST_CASE("the on-air settings dialog cuts an audio source name no user could type")
{
	const ReplayAudioSource gone{"uuid-gone", std::string(1 << 20, 'W')};
	const std::string other(200, 'x');
	const AirSettingsDialog dialog({}, {}, localeText(),
				       {gone, {{"uuid-1", other}, {"uuid-gone", gone.name, true}}});
	auto *combo = child<QComboBox>(dialog, "replayAudioSource");
	const QString ellipsis(QChar(0x2026));
	CHECK(combo->itemText(1) == QString(170, 'x') + ellipsis);
	CHECK(combo->itemText(2) == QString(170, 'W') + ellipsis + " (not found)");

	// What is saved is the whole name.
	CHECK(dialog.chosenAudio() == gone);
	combo->setCurrentIndex(1);
	CHECK(dialog.chosenAudio() == ReplayAudioSource{"uuid-1", other});
}

TEST_CASE("the on-air settings dialog does not cut a character of an audio source name in half")
{
	const QString ellipsis(QChar(0x2026));
	// U+1F3A4, a surrogate pair, across the cut and then right before it.
	const std::string microphone = "\xF0\x9F\x8E\xA4";
	const std::string split = std::string(169, 'x') + microphone + "yz";
	const std::string whole = std::string(168, 'x') + microphone + "yz";
	const AirSettingsDialog dialog({}, {}, localeText(), {{}, {{"uuid-1", split}, {"uuid-2", whole}}});
	auto *combo = child<QComboBox>(dialog, "replayAudioSource");
	CHECK(combo->itemText(1) == QString(169, 'x') + ellipsis);
	CHECK(combo->itemText(2) == QString(168, 'x') + QString::fromStdString(microphone) + ellipsis);
}

TEST_CASE("the on-air settings dialog shows the names of audio sources as they are")
{
	for (const std::string name : {"Mic & Aux", "<b>Mic</b>", "100%1 mic",
				       "Micr\xC3\xB3"
				       "fono"}) {
		CAPTURE(name);
		const AirSettingsDialog dialog({}, {}, localeText(),
					       {{"uuid-gone", name}, {{"uuid-1", name}, {"uuid-gone", name, true}}});
		auto *combo = child<QComboBox>(dialog, "replayAudioSource");
		CHECK(combo->itemText(1).toStdString() == name);
		CHECK(combo->itemText(2).toStdString() == name + " (not found)");
		combo->setCurrentIndex(1);
		CHECK(dialog.chosenAudio() == ReplayAudioSource{"uuid-1", name});
	}
}

TEST_CASE("the list of audio sources marks a character that would change a name's layout")
{
	const QString mark = QString(QChar(tapeloop::ui::kLayoutMark));
	// A newline, and the mark that turns what follows it around.
	const ReplayAudioSource mic{"uuid-mic", "Mic\nAux"};
	const ReplayAudioSource gone{"uuid-gone", "\xE2\x80\xAEyaD"};
	const AirSettingsDialog dialog({}, {}, localeText(),
				       {mic, {{mic.uuid, mic.name}, {gone.uuid, gone.name, true}}});
	auto *combo = child<QComboBox>(dialog, "replayAudioSource");
	CHECK(combo->itemText(1) == "Mic" + mark + "Aux");
	CHECK(combo->itemText(2) == mark + "yaD (not found)");
	CHECK(combo->accessibleDescription() == "Mic" + mark + "Aux");
	CHECK(combo->toolTip().contains("Mic" + mark + "Aux"));

	// What is saved is the name as it is.
	CHECK(dialog.chosenAudio() == mic);
	combo->setCurrentIndex(2);
	CHECK(dialog.chosenAudio() == gone);
}

TEST_CASE("the list of audio sources says that a source has no name")
{
	// Nothing, a space and a zero-width space, which draw as nothing.
	const std::string blank = GENERATE("", " ", "\xE2\x80\x8B");
	const ReplayAudioSource gone{"uuid-gone", blank};
	const AirSettingsDialog dialog({}, {}, localeText(), {gone, {{"uuid-1", blank}, {gone.uuid, blank, true}}});
	auto *combo = child<QComboBox>(dialog, "replayAudioSource");
	CHECK(combo->itemText(1) == "Unnamed source");
	CHECK(combo->itemText(2) == "Unnamed source (not found)");
	CHECK(dialog.chosenAudio() == gone);
	combo->setCurrentIndex(1);
	CHECK(dialog.chosenAudio() == ReplayAudioSource{"uuid-1", blank});
}

TEST_CASE("the on-air settings dialog starts from a replay volume of 0 dB and no slow motion sound")
{
	const AirSettingsDialog dialog({}, {}, localeText(), {});
	auto *volume = child<QDoubleSpinBox>(dialog, "replayVolume");
	CHECK(volume->text() == "0.0 dB");
	CHECK(volume->minimum() == -96.0);
	CHECK(volume->maximum() == 12.0);
	CHECK(volume->singleStep() == 0.5);
	auto *slowMotion = child<QCheckBox>(dialog, "slowMotionAudio");
	CHECK_FALSE(slowMotion->isChecked());
	CHECK(slowMotion->text() == "Sound in slow motion");
	CHECK(child<QLabel>(dialog, "slowMotionPitch")->text() == "It sounds lower in pitch.");
	CHECK(dialog.chosenSound() == ReplaySound{});

	volume->setValue(-6.5);
	CHECK(dialog.chosenSound() == ReplaySound{-6.5, false, 0x3F});
	slowMotion->setChecked(true);
	CHECK(dialog.chosenSound() == ReplaySound{-6.5, true, 0x3F});
	volume->setValue(volume->minimum());
	CHECK(volume->text() == "Silence");
	CHECK(dialog.chosenSound().volumeDb == -96.0);
}

TEST_CASE("the on-air settings dialog gives back a replay volume finer than its box shows")
{
	const auto [saved, shown] = GENERATE(table<double, const char *>(
		{{-7.26, "-7.3 dB"}, {0.04, "0.0 dB"}, {-95.98, "Silence"}, {11.96, "12.0 dB"}}));
	CAPTURE(saved);
	const ReplaySound sound{saved, true, 0x15};
	const AirSettingsDialog dialog({}, {}, localeText(), {{}, {}, true, sound, true});
	auto *volume = child<QDoubleSpinBox>(dialog, "replayVolume");
	CHECK(volume->text() == shown);
	CHECK(dialog.chosenSound() == sound);
	child<QCheckBox>(dialog, "slowMotionAudio")->setChecked(false);
	CHECK(dialog.chosenSound() == ReplaySound{saved, false, 0x15});
	volume->setValue(1.5);
	CHECK(dialog.chosenSound() == ReplaySound{1.5, false, 0x15});
}

TEST_CASE("the on-air settings dialog shows the audio tracks only with the advanced settings")
{
	const ReplaySound sound{0.0, false, 0x22};
	const AirSettingsDialog simple({}, {}, localeText(), {{}, {}, true, sound});
	CHECK_FALSE(simple.findChild<QCheckBox *>("replayTrack1"));
	CHECK(simple.chosenSound() == sound);

	const AirSettingsDialog dialog({}, {}, localeText(), {{}, {}, true, sound, true});
	CHECK(dialog.chosenSound() == sound);
	uint32_t expected = sound.tracks;
	for (int i = 0; i < 6; ++i) {
		CAPTURE(i);
		const QString number = QString::number(i + 1);
		auto *track = child<QCheckBox>(dialog, ("replayTrack" + number).toUtf8().constData());
		CHECK(track->text() == number);
		CHECK(track->accessibleName() == "Track " + number);
		CHECK(track->isChecked() == (i == 1 || i == 5));
		track->toggle();
		expected ^= 1U << i;
		CHECK(dialog.chosenSound() == ReplaySound{0.0, false, expected});
	}
	CHECK_FALSE(dialog.findChild<QCheckBox *>("replayTrack7"));
}

TEST_CASE("the on-air settings dialog says that a replay on no audio track is not heard")
{
	SECTION("with the tracks shown")
	{
		AirSettingsDialog dialog({}, {}, localeText(), {{}, {}, true, {0.0, false, 0x04}, true});
		auto *note = child<QLabel>(dialog, "noReplayTracks");
		auto *third = child<QCheckBox>(dialog, "replayTrack3");
		dialog.show();
		CHECK_FALSE(note->isVisible());
		third->setChecked(false);
		CHECK(note->isVisible());
		CHECK(note->text() == "No track is chosen, so replays will not be heard.");
		CHECK(dialog.chosenSound().tracks == 0);
		child<QCheckBox>(dialog, "replayTrack6")->setChecked(true);
		CHECK_FALSE(note->isVisible());
	}
	SECTION("with the tracks hidden")
	{
		AirSettingsDialog dialog({}, {}, localeText(), {{}, {}, true, {0.0, false, 0}});
		auto *note = child<QLabel>(dialog, "noReplayTracks");
		dialog.show();
		CHECK(note->isVisible());
		CHECK(note->text() == "No track is chosen, so replays will not be heard.\n"
				      "Turn on Advanced settings in the dock to choose the tracks here.");
		CHECK(dialog.chosenSound().tracks == 0);
	}
	SECTION("but not where there is no replay audio at all")
	{
		AirSettingsDialog dialog({}, {}, localeText(), {{}, {}, false, {0.0, false, 0}, true});
		dialog.show();
		CHECK_FALSE(child<QLabel>(dialog, "noReplayTracks")->isVisible());
	}
}

TEST_CASE("the on-air settings dialog says how a replay sounds to a screen reader and in tooltips")
{
	const AirSettingsDialog dialog({}, {}, localeText(), {{}, {}, true, {}, true});
	const auto *slowMotion = child<QCheckBox>(dialog, "slowMotionAudio");
	CHECK(slowMotion->accessibleDescription() == "It sounds lower in pitch. " + slowMotion->toolTip());
	CHECK(slowMotion->toolTip().endsWith("A change applies from the next replay put on air."));
	CHECK(child<QDoubleSpinBox>(dialog, "replayVolume")
		      ->toolTip()
		      .endsWith("A change applies from the next replay put on air."));
	for (const char *track : {"replayTrack1", "replayTrack6"}) {
		CHECK(child<QCheckBox>(dialog, track)->toolTip().endsWith("A change applies at once, on air too."));
	}
}

TEST_CASE("the on-air settings dialog disables replay audio where there is none and says why")
{
	const ReplayAudioSource mic{"uuid-mic", "Mic/Aux"};
	const ReplaySound sound{-3.0, true, 0x05, AirAudioMode::PlayOver};
	const AirSettingsDialog dialog({}, {}, localeText(), {mic, {{"uuid-mic", "Mic/Aux"}}, false, sound, true});
	auto *combo = child<QComboBox>(dialog, "replayAudioSource");
	CHECK_FALSE(combo->isEnabled());
	CHECK(combo->currentText() == "Mic/Aux");
	CHECK(child<QLabel>(dialog, "replayAudioReason")->text() == "Replay audio is not available on this system.");
	CHECK(dialog.chosenAudio() == mic);
	CHECK_FALSE(child<QDoubleSpinBox>(dialog, "replayVolume")->isEnabled());
	CHECK_FALSE(child<QCheckBox>(dialog, "slowMotionAudio")->isEnabled());
	CHECK_FALSE(child<QLabel>(dialog, "slowMotionPitch")->isEnabled());
	for (const char *track :
	     {"replayTrack1", "replayTrack2", "replayTrack3", "replayTrack4", "replayTrack5", "replayTrack6"}) {
		CHECK_FALSE(child<QCheckBox>(dialog, track)->isEnabled());
	}
	CHECK(dialog.chosenSound() == sound);
	CHECK(child<QLabel>(dialog, "replayAudioReason")->isEnabled());
	CHECK(child<QComboBox>(dialog, "introKind")->isEnabled());
	CHECK_FALSE(child<QComboBox>(dialog, "replayAudioMode")->isEnabled());
	CHECK_FALSE(child<QLabel>(dialog, "replayAudioModeNote")->isEnabled());
}

TEST_CASE("the on-air settings dialog offers what an airing with audio does to the program")
{
	const AirSettingsDialog usual({}, {}, localeText(), {});
	auto *combo = child<QComboBox>(usual, "replayAudioMode");
	REQUIRE(combo->count() == 2);
	CHECK(combo->itemText(0) == "Mute the program");
	CHECK(combo->itemText(1) == "Play over the program");
	CHECK(combo->currentIndex() == 0);
	CHECK(usual.chosenSound().mode == AirAudioMode::MuteProgram);
	combo->setCurrentIndex(1);
	CHECK(usual.chosenSound().mode == AirAudioMode::PlayOver);

	const auto *note = child<QLabel>(usual, "replayAudioModeNote");
	CHECK(note->text() == "Over the program, the match sound plays twice\n"
			      "when the chosen source is in the program too.");
	CHECK(combo->accessibleDescription() == "Over the program, the match sound plays twice when the chosen "
						"source is in the program too.");

	const AirSettingsDialog over({}, {}, localeText(), {{}, {}, true, {0.0, false, 0x3F, AirAudioMode::PlayOver}});
	CHECK(child<QComboBox>(over, "replayAudioMode")->currentText() == "Play over the program");
	CHECK(over.chosenSound().mode == AirAudioMode::PlayOver);
}

TEST_CASE("the on-air settings button writes the usual choice of an airing with audio")
{
	FakeBackend backend;
	backend.audioChoices = {{"uuid-mic", "Mic/Aux"}};
	backend.current.length = 77s;
	TapeloopDock dock(backend, localeText());
	const auto edit = [&](int source, int mode, const std::function<void()> &meanwhile) {
		child<QPushButton>(dock, "airSettings")->click();
		AirSettingsDialog *dialog = airDialog(dock);
		REQUIRE(dialog);
		child<QComboBox>(*dialog, "replayAudioSource")->setCurrentIndex(source);
		child<QComboBox>(*dialog, "replayAudioMode")->setCurrentIndex(mode);
		meanwhile();
		dialog->accept();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
	};
	const auto nothing = [] {
	};

	edit(0, 0, nothing);
	CHECK(backend.settingsChanges == 0);
	edit(0, 1, nothing);
	CHECK(backend.settingsChanges == 1);
	CHECK(backend.current.airAudioMode == AirAudioMode::PlayOver);
	CHECK(backend.current.length == 77s);
	edit(1, 0, nothing);
	CHECK(backend.settingsChanges == 2);
	CHECK(backend.current.replayAudio.uuid == "uuid-mic");
	CHECK(backend.current.airAudioMode == AirAudioMode::MuteProgram);
	edit(1, 1, nothing);
	CHECK(backend.settingsChanges == 3);

	// Another collection that differs in nothing else.
	edit(1, 1, [&] { backend.current.airAudioMode = AirAudioMode::MuteProgram; });
	edit(0, 0, [&] { backend.current.airAudioMode = AirAudioMode::PlayOver; });
	CHECK(backend.settingsChanges == 3);
	CHECK(backend.current.replayAudio.uuid == "uuid-mic");
	CHECK(backend.current.airAudioMode == AirAudioMode::PlayOver);
}

TEST_CASE("a replay audio source gone while the dialog was open does not hold back the rest")
{
	FakeBackend backend;
	backend.audioChoices = {{"uuid-mic", "Mic/Aux"}};
	TapeloopDock dock(backend, localeText());
	child<QPushButton>(dock, "airSettings")->click();
	AirSettingsDialog *dialog = airDialog(dock);
	REQUIRE(dialog);
	child<QComboBox>(*dialog, "replayAudioSource")->setCurrentIndex(1);
	child<QComboBox>(*dialog, "replayAudioMode")->setCurrentIndex(1);
	backend.audioChoices.clear();
	dialog->accept();
	CHECK(backend.current.replayAudio == ReplayAudioSource{});
	CHECK(backend.current.airAudioMode == AirAudioMode::PlayOver);
}

TEST_CASE("the on-air settings button writes the replay audio source only when it changed")
{
	FakeBackend backend;
	backend.audioChoices = {{"uuid-mic", "Mic/Aux"}, {"uuid-gone", "Commentary", true}};
	backend.current.replayAudio = {"uuid-gone", "Commentary"};
	backend.current.length = 77s;
	TapeloopDock dock(backend, localeText());
	// Opens the dialog, picks the entry and accepts; -1 leaves the choice alone.
	const auto pick = [&](int index) {
		child<QPushButton>(dock, "airSettings")->click();
		AirSettingsDialog *dialog = airDialog(dock);
		REQUIRE(dialog);
		if (index >= 0) {
			child<QComboBox>(*dialog, "replayAudioSource")->setCurrentIndex(index);
		}
		dialog->accept();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
	};

	pick(-1);
	pick(2);
	CHECK(backend.settingsChanges == 0);
	pick(1);
	CHECK(backend.settingsChanges == 1);
	CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-mic", "Mic/Aux"});
	CHECK(backend.current.air == AirSettings{});
	CHECK(backend.current.length == 77s);
	pick(0);
	CHECK(backend.settingsChanges == 2);
	CHECK(backend.current.replayAudio == ReplayAudioSource{});

	backend.audioSupported = false;
	child<QPushButton>(dock, "airSettings")->click();
	CHECK_FALSE(child<QComboBox>(*airDialog(dock), "replayAudioSource")->isEnabled());
}

TEST_CASE("the on-air settings button writes how a replay sounds only when it changed")
{
	FakeBackend backend;
	backend.audioChoices = {{"uuid-mic", "Mic/Aux"}};
	backend.current.replayVolumeDb = -7.26;
	backend.current.slowMotionAudio = true;
	backend.current.replayTracks = 0x22;
	backend.current.length = 77s;
	TapeloopDock dock(backend, localeText());
	const auto edit = [&](const auto &change) {
		child<QPushButton>(dock, "airSettings")->click();
		AirSettingsDialog *dialog = airDialog(dock);
		REQUIRE(dialog);
		change(*dialog);
		dialog->accept();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
	};
	const auto sound = [&] {
		return ReplaySound{backend.current.replayVolumeDb, backend.current.slowMotionAudio,
				   backend.current.replayTracks};
	};

	edit([](AirSettingsDialog &dialog) { CHECK_FALSE(dialog.findChild<QCheckBox *>("replayTrack1")); });
	CHECK(backend.settingsChanges == 0);

	edit([](AirSettingsDialog &dialog) { child<QCheckBox>(dialog, "slowMotionAudio")->setChecked(false); });
	CHECK(backend.settingsChanges == 1);
	CHECK(sound() == ReplaySound{-7.26, false, 0x22});

	edit([](AirSettingsDialog &dialog) { child<QDoubleSpinBox>(dialog, "replayVolume")->setValue(3.5); });
	CHECK(backend.settingsChanges == 2);
	CHECK(sound() == ReplaySound{3.5, false, 0x22});

	backend.current.showAdvanced = true;
	edit([](AirSettingsDialog &dialog) { child<QCheckBox>(dialog, "replayTrack2")->setChecked(false); });
	CHECK(backend.settingsChanges == 3);
	CHECK(sound() == ReplaySound{3.5, false, 0x20});

	// With a source picked too, still one write.
	edit([](AirSettingsDialog &dialog) {
		child<QComboBox>(dialog, "replayAudioSource")->setCurrentIndex(1);
		child<QDoubleSpinBox>(dialog, "replayVolume")->setValue(0.0);
	});
	CHECK(backend.settingsChanges == 4);
	CHECK(sound() == ReplaySound{0.0, false, 0x20});
	CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-mic", "Mic/Aux"});
	CHECK(backend.current.air == AirSettings{});
	CHECK(backend.current.length == 77s);
}

TEST_CASE("each control of the replay audio settings changes only its own setting")
{
	FakeBackend backend;
	backend.audioChoices = {{"uuid-mic", "Mic/Aux"}, {"uuid-camera", "Camera 1"}};
	backend.current.length = 77s;
	backend.current.showAdvanced = GENERATE(false, true);
	backend.current.replayAudio = {"uuid-camera", "Camera 1"};
	backend.current.airAudioMode = AirAudioMode::PlayOver;
	backend.current.replayVolumeDb = -7.26;
	backend.current.slowMotionAudio = true;
	backend.current.replayTracks = 0x22;
	backend.current.air.intro = {AirMediaKind::Video, "/videos/intro.webm"};
	backend.current.air.back.duration = 900ms;
	BufferSettings expected = backend.current;
	TapeloopDock dock(backend, localeText());
	child<QPushButton>(dock, "airSettings")->click();
	AirSettingsDialog *dialog = airDialog(dock);
	REQUIRE(dialog);

	SECTION("the audio source")
	{
		child<QComboBox>(*dialog, "replayAudioSource")->setCurrentIndex(1);
		expected.replayAudio = {"uuid-mic", "Mic/Aux"};
	}
	SECTION("what the program's audio does")
	{
		child<QComboBox>(*dialog, "replayAudioMode")->setCurrentIndex(0);
		expected.airAudioMode = AirAudioMode::MuteProgram;
	}
	SECTION("the volume")
	{
		child<QDoubleSpinBox>(*dialog, "replayVolume")->setValue(3.5);
		expected.replayVolumeDb = 3.5;
	}
	SECTION("the sound in slow motion")
	{
		child<QCheckBox>(*dialog, "slowMotionAudio")->setChecked(false);
		expected.slowMotionAudio = false;
	}
	SECTION("a track, where they are shown")
	{
		if (!expected.showAdvanced) {
			return;
		}
		child<QCheckBox>(*dialog, "replayTrack1")->setChecked(true);
		expected.replayTracks = 0x23;
	}
	SECTION("the intro and the rest of going on air")
	{
		child<QSpinBox>(*dialog, "introDuration")->setValue(2000);
		expected.air.into.duration = 2000ms;
	}
	dialog->accept();
	CHECK(backend.settingsChanges == 1);
	CHECK(backend.current == expected);
}

TEST_CASE("the replay audio settings opened under another scene collection are dropped as one")
{
	FakeBackend backend;
	TapeloopDock dock(backend, localeText());
	child<QPushButton>(dock, "airSettings")->click();
	AirSettingsDialog *dialog = airDialog(dock);
	REQUIRE(dialog);

	SECTION("what the program's audio does, over another volume")
	{
		child<QComboBox>(*dialog, "replayAudioMode")->setCurrentIndex(1);
		backend.current.replayVolumeDb = -3.0;
	}
	SECTION("the volume, over another choice for the program's audio")
	{
		child<QDoubleSpinBox>(*dialog, "replayVolume")->setValue(3.5);
		backend.current.airAudioMode = AirAudioMode::PlayOver;
	}
	const BufferSettings expected = backend.current;
	dialog->accept();
	CHECK(backend.settingsChanges == 0);
	CHECK(backend.current == expected);
}

TEST_CASE("the audio sources can change while the on-air settings are open")
{
	FakeBackend backend;
	backend.audioChoices = {{"uuid-mic", "Mic/Aux"}, {"uuid-camera", "Camera 1"}};
	backend.current.replayAudio = {"uuid-mic", "Mic/Aux"};
	TapeloopDock dock(backend, localeText());
	child<QPushButton>(dock, "airSettings")->click();
	AirSettingsDialog *dialog = airDialog(dock);
	REQUIRE(dialog);
	auto *combo = child<QComboBox>(*dialog, "replayAudioSource");
	child<QSpinBox>(*dialog, "introDuration")->setValue(2000);

	SECTION("a renamed source keeps its new name")
	{
		backend.audioChoices[0].name = "Commentary";
		backend.current.replayAudio.name = "Commentary";
		dialog->accept();
		CHECK(backend.settingsChanges == 1);
		CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-mic", "Commentary"});
		CHECK(backend.current.air.into.duration == 2000ms);
	}
	SECTION("a renamed source keeps its new name with the volume changed")
	{
		backend.audioChoices[0].name = "Commentary";
		backend.current.replayAudio.name = "Commentary";
		child<QDoubleSpinBox>(*dialog, "replayVolume")->setValue(-3.0);
		dialog->accept();
		CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-mic", "Commentary"});
		CHECK(backend.current.replayVolumeDb == -3.0);
	}
	SECTION("a picked source is taken with the rest")
	{
		combo->setCurrentIndex(2);
		dialog->accept();
		CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-camera", "Camera 1"});
		CHECK(backend.current.air.into.duration == 2000ms);
	}
	SECTION("a picked source that is gone is not taken, and the rest is")
	{
		combo->setCurrentIndex(2);
		// Another source took its name.
		backend.audioChoices[1].uuid = "uuid-other";
		dialog->accept();
		CHECK(backend.settingsChanges == 1);
		CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-mic", "Mic/Aux"});
		CHECK(backend.current.air.into.duration == 2000ms);
	}
	SECTION("a picked source that is gone does not take the volume with it")
	{
		child<QSpinBox>(*dialog, "introDuration")->setValue(300);
		combo->setCurrentIndex(2);
		child<QDoubleSpinBox>(*dialog, "replayVolume")->setValue(-3.0);
		backend.audioChoices.pop_back();
		dialog->accept();
		CHECK(backend.settingsChanges == 1);
		CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-mic", "Mic/Aux"});
		CHECK(backend.current.replayVolumeDb == -3.0);
	}
	SECTION("nothing is written when all that changed is a source that is gone")
	{
		child<QSpinBox>(*dialog, "introDuration")->setValue(300);
		combo->setCurrentIndex(2);
		backend.audioChoices.pop_back();
		dialog->accept();
		CHECK(backend.settingsChanges == 0);
	}
	SECTION("a source that went missing keeps being the choice")
	{
		backend.audioChoices = {{"uuid-camera", "Camera 1"}, {"uuid-mic", "Mic/Aux", true}};
		dialog->accept();
		CHECK(backend.settingsChanges == 1);
		CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-mic", "Mic/Aux"});
	}
	SECTION("on-air settings of another scene collection keep the choice as it is")
	{
		backend.current.air.into.name = "Other";
		combo->setCurrentIndex(2);
		dialog->accept();
		CHECK(backend.settingsChanges == 0);
		CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-mic", "Mic/Aux"});
	}
	SECTION("how a replay sounds in another scene collection is left alone")
	{
		child<QCheckBox>(*dialog, "slowMotionAudio")->setChecked(true);
		SECTION("with another volume")
		{
			backend.current.replayVolumeDb = -12.0;
		}
		SECTION("with other tracks")
		{
			backend.current.replayTracks = 0x01;
		}
		const BufferSettings other = backend.current;
		dialog->accept();
		CHECK(backend.settingsChanges == 0);
		CHECK(backend.current.replayVolumeDb == other.replayVolumeDb);
		CHECK_FALSE(backend.current.slowMotionAudio);
		CHECK(backend.current.replayTracks == other.replayTracks);
		CHECK(backend.current.air == AirSettings{});
	}
}

TEST_CASE("the on-air settings are kept when the replay audio device came back under another UUID")
{
	FakeBackend backend;
	backend.collections = 1;
	backend.audioChoices = {{"uuid-mic", "Mic/Aux"}, {"uuid-camera", "Camera 1"}};
	backend.current.replayAudio = {"uuid-mic", "Mic/Aux"};
	TapeloopDock dock(backend, localeText());
	child<QPushButton>(dock, "airSettings")->click();
	AirSettingsDialog *dialog = airDialog(dock);
	REQUIRE(dialog);
	auto *combo = child<QComboBox>(*dialog, "replayAudioSource");
	auto *duration = child<QSpinBox>(*dialog, "introDuration");

	backend.audioChoices[0].uuid = "uuid-back";
	backend.current.replayAudio.uuid = "uuid-back";

	SECTION("the device stays as it is now")
	{
		duration->setValue(2000);
		dialog->accept();
		CHECK(backend.settingsChanges == 1);
		CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-back", "Mic/Aux"});
		CHECK(backend.current.air.into.duration == 2000ms);
	}
	SECTION("another source picked is taken")
	{
		duration->setValue(2000);
		combo->setCurrentIndex(2);
		dialog->accept();
		CHECK(backend.current.replayAudio == ReplayAudioSource{"uuid-camera", "Camera 1"});
		CHECK(backend.current.air.into.duration == 2000ms);
	}
	SECTION("picking none is taken")
	{
		duration->setValue(2000);
		combo->setCurrentIndex(0);
		dialog->accept();
		CHECK(backend.current.replayAudio == ReplayAudioSource{});
		CHECK(backend.current.air.into.duration == 2000ms);
	}
	SECTION("nothing is written when nothing changed in the dialog")
	{
		dialog->accept();
		CHECK(backend.settingsChanges == 0);
	}
}

TEST_CASE("another scene collection does not get the on-air settings of the last one")
{
	FakeBackend backend;
	backend.collections = 1;
	backend.audioChoices = {{"uuid-mic", "Mic/Aux"}, {"uuid-camera", "Camera 1"}};
	backend.current.replayAudio = {"uuid-mic", "Mic/Aux"};
	TapeloopDock dock(backend, localeText());
	child<QPushButton>(dock, "airSettings")->click();
	AirSettingsDialog *dialog = airDialog(dock);
	REQUIRE(dialog);
	child<QSpinBox>(*dialog, "introDuration")->setValue(2000);
	child<QComboBox>(*dialog, "replayAudioSource")->setCurrentIndex(2);

	SECTION("with devices of the same names")
	{
		++backend.collections;
		backend.audioChoices[0].uuid = "uuid-other";
		backend.current.replayAudio.uuid = "uuid-other";
	}
	SECTION("with the same settings")
	{
		++backend.collections;
	}
	SECTION("once the dock shows it")
	{
		++backend.collections;
		dock.refresh();
	}
	SECTION("nor does the last one when it is opened again")
	{
		backend.collections += 2;
	}
	const ReplayAudioSource now = backend.current.replayAudio;
	dialog->accept();
	CHECK(backend.settingsChanges == 0);
	CHECK(backend.current.replayAudio == now);
	CHECK(backend.current.air == AirSettings{});
}

TEST_CASE("every control of the dock is reached with the keyboard in order")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	backend.current.playerPlace = PlayerPlace::Window;
	QWidget mainWindow;
	TapeloopDock dock(backend, localeText(), &mainWindow);
	dock.show();
	backend.muted = {{"uuid-mic", "Mic/Aux"}};
	dock.refresh();
	// Only Qt's own parts, such as the table's corner button, a spin box's line edit or the
	// list a combo box opens, may go without a name.
	const auto partOfQt = [](const QWidget *widget) {
		if (widget->objectName().startsWith("qt_")) {
			return true;
		}
		for (const QWidget *in = widget->parentWidget(); in; in = in->parentWidget()) {
			if (qobject_cast<const QAbstractItemView *>(in) || qobject_cast<const QAbstractSpinBox *>(in) ||
			    qobject_cast<const QComboBox *>(in)) {
				return true;
			}
		}
		return false;
	};
	QStringList order;
	QWidget *widget = child<QTableWidget>(dock, "sources");
	const QWidget *first = widget;
	do {
		if ((widget->focusPolicy() & Qt::TabFocus) != 0 && widget->isVisible() && !partOfQt(widget)) {
			order.append(widget->objectName());
		}
		widget = widget->nextInFocusChain();
	} while (widget != first);
	CHECK(order ==
	      QStringList{"sources",        "sourceSettings",    "length",       "resolution",   "startWithOutputs",
			  "activateOffAir", "playerPlace",       "playerShows",  "advanced",     "replayEncoder",
			  "otherAdapters",  "forceH264",         "bufferMemory", "decodedCache", "airSettings",
			  "startStop",      "captureReplay",     "tagFilter",    "deleteTag",    "replays",
			  "putOnAir",       "putOnAirWithAudio", "nextAirAudio", "takeOffAir",   "tagName",
			  "addTag",         "removeTag",         "exportMp4",    "exportReplay", "showPlayer",
			  "leaveMuted"});

	for (const QWidget *control : dock.findChildren<QWidget *>()) {
		if (!partOfQt(control) &&
		    (qobject_cast<const QAbstractButton *>(control) || qobject_cast<const QSpinBox *>(control) ||
		     qobject_cast<const QComboBox *>(control) || qobject_cast<const QAbstractItemView *>(control) ||
		     qobject_cast<const QLineEdit *>(control) || qobject_cast<const QSlider *>(control))) {
			CAPTURE(control->objectName().toStdString(), control->metaObject()->className());
			CHECK(order.contains(control->objectName()));
		}
	}
}

TEST_CASE("every string the dock asks for is in the locale file")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].state = SourceState::Running;
	backend.shown[1].state = SourceState::Failed;
	backend.shown[2].state = SourceState::Waiting;
	for (const auto &source : backend.shown) {
		backend.current.sources[source.uuid].selected = true;
	}
	backend.shown.push_back({"uuid-gone", "", false, SourceState::Stopped, 0s, 0});
	backend.shown.back().missing = true;
	backend.manualEnabled = false;
	backend.shown[0].budgetLimited = true;
	backend.needed = uint64_t{8} << 30;

	std::set<std::string> missing;
	TapeloopDock dock(backend, tapeloop::test::recordingLocaleText(missing));
	dock.show();
	backend.shown[0].lowVideoMemory = true;
	for (const SourceState state :
	     {SourceState::WaitingForVideoMemory, SourceState::NoVideoMemory, SourceState::TooLarge}) {
		backend.shown[2].state = state;
		dock.refresh();
	}
	auto *table = child<QTableWidget>(dock, "sources");
	table->setCurrentCell(0, 0);
	child<QPushButton>(dock, "sourceSettings")->click();
	REQUIRE(sourceDialog(dock));
	// A transition picked earlier that OBS no longer has is the one string shown only then.
	backend.current.air.into.name = "Gone";
	// Without tracks for the replays, which the dialog says in words of its own in each mode.
	backend.current.replayTracks = 0;
	child<QPushButton>(dock, "airSettings")->click();
	REQUIRE(airDialog(dock));
	backend.current.showAdvanced = true;
	child<QPushButton>(dock, "airSettings")->click();
	REQUIRE(dock.findChild<QCheckBox *>("replayTrack1"));
	backend.isRunning = true;
	dock.refresh();
	backend.memory = 0;
	dock.refresh();
	tapeloop::ui::DockExport shown;
	shown.state = tapeloop::ui::DockExport::State::Running;
	backend.exportList = {shown, shown};
	dock.refresh();
	backend.exportList = {shown};
	dock.refresh();
	backend.exportList.front().state = tapeloop::ui::DockExport::State::Done;
	dock.refresh();
	backend.exportList.front().state = tapeloop::ui::DockExport::State::Failed;
	dock.refresh();
	backend.playerState = {true, false, true, -500, 1s, 4s};
	dock.refresh();
	backend.playerState = {true, true, false, 1000, 1s, 4s};
	dock.refresh();
	child<QComboBox>(dock, "playerPlace")->setCurrentIndex(1);
	backend.muted = {{"uuid-desktop", "Desktop"}, {"uuid-mic", "", true}};
	dock.refresh();
	CHECK(missing.empty());

	// The plugin looks the dock's title up itself, when it adds the dock.
	CHECK(tapeloop::test::localeStrings().contains("Dock.Title"));
}

TEST_CASE("a part of the dock that fails leaves the others following the backend")
{
	FailingBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	TapeloopDock dock(backend, localeText());
	dock.show();
	REQUIRE(child<QPushButton>(dock, "startStop")->text() == localeText()("Dock.Start"));

	SECTION("the encoders")
	{
		backend.encodersFail = true;
	}
	SECTION("the settings")
	{
		backend.settingsFail = true;
	}
	SECTION("the sources")
	{
		backend.sourcesFail = true;
	}
	SECTION("the sources muted for the replay")
	{
		backend.mutedFails = true;
	}
	SECTION("the choice for the next replay with audio")
	{
		backend.nextAudioFails = true;
	}

	backend.isRunning = true;
	backend.refusal = AirRefusal::ChannelBusy;
	backend.captureReplay();
	tapeloop::ui::DockExport failed;
	failed.state = tapeloop::ui::DockExport::State::Failed;
	backend.exportList = {failed};
	backend.playerState.fallback = tapeloop::DecodeFallback::TexturesFailed;
	dock.refresh();
	CHECK(child<QPushButton>(dock, "startStop")->text() == localeText()("Dock.Stop"));
	CHECK(child<QLabel>(dock, "airStatus")->text() == localeText()("Dock.Air.ChannelBusy"));
	CHECK(child<QListWidget>(dock, "replays")->count() == 1);
	CHECK_FALSE(child<QLabel>(dock, "exportStatus")->text().isEmpty());
	CHECK(child<QLabel>(dock, "decodeNoteText")->text() == localeText()("Dock.Player.Fallback.TexturesFailed"));
	CHECK(backend.logged.size() == 1);
}

TEST_CASE("the memory for smooth reverse failing leaves the memory for buffers updating")
{
	FailingBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	TapeloopDock dock(backend, localeText());
	backend.cacheFails = true;
	backend.current.bufferMemoryMiB = 3072;
	dock.refresh();
	CHECK(child<QSpinBox>(dock, "bufferMemory")->value() == 3072);
	REQUIRE(backend.logged.size() == 1);
	CHECK(backend.logged[0] == "The dock could not update the memory for smooth reverse: out of order");
}

TEST_CASE("the start and stop button failing leaves the rest of the dock working")
{
	FailingBackend backend;
	addSources(backend);
	backend.runningFails = true;
	TapeloopDock dock(backend, localeText());
	backend.refusal = AirRefusal::ChannelBusy;
	backend.current.length = 120s;
	dock.refresh();
	CHECK(child<QLabel>(dock, "airStatus")->text() == localeText()("Dock.Air.ChannelBusy"));
	CHECK(child<QTableWidget>(dock, "sources")->rowCount() == 3);
	CHECK(child<QSpinBox>(dock, "length")->value() == 120);
}

TEST_CASE("the dock logs a part that fails once until it works again")
{
	FailingBackend backend;
	addSources(backend);
	backend.current.showAdvanced = true;
	TapeloopDock dock(backend, localeText());
	CHECK(backend.logged.empty());

	backend.encodersFail = true;
	dock.refresh();
	dock.refresh();
	REQUIRE(backend.logged.size() == 1);
	CHECK(backend.logged[0] == "The dock could not update the list of encoders: out of order");

	// Another part has a line of its own.
	backend.replaysFail = true;
	dock.refresh();
	dock.refresh();
	REQUIRE(backend.logged.size() == 2);
	CHECK(backend.logged[1] == "The dock could not update the replays: out of order");

	backend.encodersFail = false;
	dock.refresh();
	CHECK(backend.logged.size() == 2);
	backend.encodersFail = true;
	dock.refresh();
	dock.refresh();
	CHECK(backend.logged.size() == 3);
}

TEST_CASE("a log that fails does not stop the dock")
{
	FailingBackend backend;
	addSources(backend);
	backend.logFails = true;
	backend.sourcesFail = true;
	TapeloopDock dock(backend, localeText());
	backend.isRunning = true;
	backend.captureReplay();
	dock.refresh();
	CHECK_FALSE(backend.logged.empty());
	CHECK(child<QPushButton>(dock, "startStop")->text() == localeText()("Dock.Stop"));
	CHECK(child<QListWidget>(dock, "replays")->count() == 1);
}

TEST_CASE("refreshing the dock changes nothing")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.sources["uuid-camera-1"].selected = true;
	backend.current.length = 120s;
	backend.current.resolution = {ResolutionMode::Fixed, 480};
	backend.current.startWithOutputs = false;
	backend.current.forceH264 = true;
	backend.current.playerPlace = PlayerPlace::Window;
	backend.current.playerShows = PlayerShows::Controls;
	backend.playerState = {true, false, true, 1000, 1s, 4s};
	TapeloopDock dock(backend, localeText());
	dock.show();
	dock.refresh();
	dock.refresh();
	CHECK(backend.settingsChanges == 0);
	CHECK(backend.nextAudioChoices == 0);
	CHECK(backend.airings.empty());
	CHECK(child<QComboBox>(dock, "playerPlace")->currentIndex() == 1);
	CHECK(child<QComboBox>(dock, "playerShows")->currentIndex() == 1);
	CHECK(backend.seeks.empty());
	CHECK(child<QCheckBox>(dock, "forceH264")->isChecked());
	CHECK(child<QSpinBox>(dock, "length")->value() == 120);
	CHECK(child<QComboBox>(dock, "resolution")->currentIndex() == 3);
}

TEST_CASE("the dock's source settings change only that source's own settings")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.sources["uuid-scoreboard"].selected = true;
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");
	auto *button = child<QPushButton>(dock, "sourceSettings");
	CHECK_FALSE(button->isEnabled());
	table->setCurrentCell(2, 0);
	REQUIRE(button->isEnabled());
	button->click();

	auto *dialog = sourceDialog(dock);
	REQUIRE(dialog);
	CHECK(dialog->windowTitle() == "Settings for Scoreboard");
	child<QCheckBox>(*dialog, "ownLength")->setChecked(true);
	child<QSpinBox>(*dialog, "length")->setValue(30);
	child<QCheckBox>(*dialog, "ownActivation")->setChecked(true);
	child<QCheckBox>(*dialog, "activate")->setChecked(true);
	// A change made elsewhere while the dialog is open is not undone.
	backend.current.sources["uuid-scoreboard"].selected = false;
	dialog->accept();

	const SourceSettings &scoreboard = backend.current.sources.at("uuid-scoreboard");
	CHECK(scoreboard.length == 30s);
	CHECK_FALSE(scoreboard.resolution);
	CHECK(scoreboard.activateOffAir == true);
	CHECK_FALSE(scoreboard.selected);
}

TEST_CASE("the dock drops a source's settings once the source is gone")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	child<QTableWidget>(dock, "sources")->setCurrentCell(1, 0);
	child<QPushButton>(dock, "sourceSettings")->click();
	auto *dialog = sourceDialog(dock);
	REQUIRE(dialog);
	child<QCheckBox>(*dialog, "ownLength")->setChecked(true);

	// Not refreshed in between, as when the dock is hidden.
	backend.shown.erase(backend.shown.begin() + 1);
	const int changes = backend.settingsChanges;
	dialog->accept();
	CHECK(backend.settingsChanges == changes);
	CHECK_FALSE(backend.current.sources.contains("uuid-camera-2"));
}

TEST_CASE("the current row of the dock follows its source")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");
	table->setCurrentCell(2, 0);

	backend.shown.insert(backend.shown.begin(), {"uuid-aerial", "Aerial", false, SourceState::Stopped, 0s, 0});
	dock.refresh();
	REQUIRE(table->currentRow() == 3);
	CHECK(table->item(table->currentRow(), 0)->text() == "Scoreboard");

	backend.shown.pop_back();
	dock.refresh();
	CHECK(table->currentRow() == -1);
	CHECK_FALSE(child<QPushButton>(dock, "sourceSettings")->isEnabled());
}

TEST_CASE("the source list works from the keyboard")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");
	table->setCurrentCell(0, 0);

	QKeyEvent space(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier, " ");
	QApplication::sendEvent(table, &space);
	CHECK(backend.current.sources["uuid-camera-1"].selected);

	QKeyEvent right(QEvent::KeyPress, Qt::Key_Right, Qt::NoModifier);
	QApplication::sendEvent(table, &right);
	CHECK(table->currentColumn() == 1);
	QApplication::sendEvent(table, &space);
	CHECK_FALSE(backend.shown[0].shown);
	QApplication::sendEvent(table, &right);
	CHECK(table->currentColumn() == 1);

	QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
	QApplication::sendEvent(table, &enter);
	CHECK(sourceDialog(dock));
}

TEST_CASE("the dock shows a source in the replay apart from capturing it")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[1].shown = false;
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");

	REQUIRE(table->columnCount() == 3);
	CHECK(table->horizontalHeaderItem(1)->text() == localeText()("Dock.Shown"));
	CHECK(table->horizontalHeaderItem(1)->toolTip() == localeText()("Dock.Shown.Tooltip"));
	CHECK(table->item(0, 1)->checkState() == Qt::Checked);
	CHECK(table->item(1, 1)->checkState() == Qt::Unchecked);

	table->item(0, 1)->setCheckState(Qt::Unchecked);
	CHECK_FALSE(backend.shown[0].shown);
	CHECK(backend.settingsChanges == 0);
	table->item(1, 1)->setCheckState(Qt::Checked);
	CHECK(backend.shown[1].shown);
	table->item(2, 0)->setCheckState(Qt::Checked);
	CHECK(backend.shown[2].shown);

	backend.shown[2].shown = false;
	dock.refresh();
	CHECK(table->item(2, 1)->checkState() == Qt::Unchecked);
	CHECK(table->item(2, 0)->checkState() == Qt::Checked);
}

TEST_CASE("the dock marks a source that only the replay has")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[1].missing = true;
	backend.shown[1].name = "<b>Camera 2</b>";
	// Settings kept from when OBS had it.
	backend.current.sources["uuid-camera-2"].selected = true;
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");

	const QTableWidgetItem *name = table->item(1, 0);
	CHECK(name->text() == "<b>Camera 2</b>");
	CHECK(name->toolTip().isEmpty());
	CHECK_FALSE(name->flags().testFlag(Qt::ItemIsUserCheckable));
	CHECK(name->data(Qt::CheckStateRole).isNull());
	CHECK(name->flags().testFlag(Qt::ItemIsDragEnabled));
	CHECK(table->item(1, 1)->checkState() == Qt::Checked);
	CHECK(table->item(1, 2)->text() == "Missing");
	CHECK_FALSE(table->item(1, 2)->icon().isNull());
	CHECK(table->item(1, 2)->toolTip() == localeText()("Dock.Status.Missing.Tooltip"));
	CHECK(table->item(0, 2)->text().isEmpty());

	table->item(1, 1)->setCheckState(Qt::Unchecked);
	CHECK_FALSE(backend.shown[1].shown);
	CHECK(backend.settingsChanges == 0);

	// Back in OBS under the same name, and gone again.
	backend.shown[1].missing = false;
	dock.refresh();
	CHECK(table->item(1, 0)->checkState() == Qt::Checked);
	CHECK(table->item(1, 2)->text() == "Stopped");
	CHECK(table->item(1, 2)->icon().isNull());
	CHECK(table->item(1, 2)->toolTip().isEmpty());
	backend.shown[1].missing = true;
	dock.refresh();
	CHECK(table->item(1, 0)->data(Qt::CheckStateRole).isNull());
	CHECK(table->item(1, 2)->text() == "Missing");
	CHECK(backend.settingsChanges == 0);
}

TEST_CASE("a missing source has no settings to open")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[1].missing = true;
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");
	auto *button = child<QPushButton>(dock, "sourceSettings");
	table->setCurrentCell(0, 0);
	CHECK(button->isEnabled());
	table->setCurrentCell(1, 0);
	CHECK_FALSE(button->isEnabled());
	QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
	QApplication::sendEvent(table, &enter);
	CHECK_FALSE(sourceDialog(dock));

	backend.shown[1].missing = false;
	dock.refresh();
	CHECK(button->isEnabled());
	button->click();
	auto *dialog = sourceDialog(dock);
	REQUIRE(dialog);
	child<QCheckBox>(*dialog, "ownLength")->setChecked(true);

	// Deleted while its dialog is open.
	backend.shown[1].missing = true;
	dialog->accept();
	CHECK(backend.settingsChanges == 0);
	CHECK_FALSE(button->isEnabled());
}

TEST_CASE("a missing source is hidden from the keyboard")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[0].missing = true;
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");
	table->setCurrentCell(0, 0);

	QKeyEvent space(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier, " ");
	QApplication::sendEvent(table, &space);
	CHECK(backend.settingsChanges == 0);
	CHECK(backend.shown[0].shown);
	CHECK(table->item(0, 0)->data(Qt::CheckStateRole).isNull());

	QKeyEvent right(QEvent::KeyPress, Qt::Key_Right, Qt::NoModifier);
	QApplication::sendEvent(table, &right);
	QApplication::sendEvent(table, &space);
	CHECK_FALSE(backend.shown[0].shown);
	CHECK(backend.settingsChanges == 0);
}

TEST_CASE("a source's name shows a character that would change its layout as a mark")
{
	FakeBackend backend;
	addSources(backend);
	const QString mark = QString(QChar(tapeloop::ui::kLayoutMark));
	// Spaces and the joiner that emoji are written with stay as they are.
	const std::string runners = "\xF0\x9F\x8F\x83\xE2\x80\x8D\xE2\x99\x82";
	backend.shown[0].name = "one\ntwo\x7F\xE2\x80\x8F\xE2\x80\xAE!";
	backend.shown[1].name = "Goal\xFF \xD8\x9C(2)";
	backend.shown[1].missing = true;
	backend.shown[2].name = "  " + runners + " ";
	backend.shown[2].missing = true;
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");

	CHECK(table->item(0, 0)->text() == "one" + mark + "two" + mark + mark + mark + "!");
	CHECK(table->item(1, 0)->text() == "Goal" + mark + " " + mark + "(2)");
	CHECK(table->item(2, 0)->text() == QString::fromStdString("  " + runners + " "));
}

TEST_CASE("a source whose name shows nothing reads as one without a name")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");
	// Spaces, a no-break space, a zero-width space, a byte order mark, a soft hyphen, a tag
	// outside the Basic Multilingual Plane, a variation selector, the Hangul fillers and the
	// blank Braille pattern.
	const std::string blanks[] = {"",
				      "  ",
				      "\xC2\xA0",
				      "\xE2\x80\x8B",
				      "\xEF\xBB\xBF",
				      "\xC2\xAD",
				      "\xF3\xA0\x81\x81",
				      "\xEF\xB8\x8F",
				      "\xE1\x85\x9F\xE1\x85\xA0",
				      "\xE3\x85\xA4",
				      "\xEF\xBE\xA0",
				      "\xE2\xA0\x80",
				      " \xE2\x80\x8B\xC2\xA0 "};
	for (const std::string &name : blanks) {
		CAPTURE(name);
		backend.shown[0].name = name;
		backend.shown[1].name = name;
		backend.shown[1].missing = true;
		dock.refresh();
		CHECK(table->item(0, 0)->text() == "Unnamed source");
		CHECK(table->item(1, 0)->text() == "Unnamed source");
	}
	// Whatever is seen is enough, a mark in place of something else too.
	for (const char *name : {" . ",
				 "\xE2\x80\x8B"
				 "1",
				 "\xF0\x9F\x8E\xA5", "\n", "\xFF", "\xE2\x80\x8E"}) {
		CAPTURE(name);
		backend.shown[1].name = name;
		dock.refresh();
		CHECK(table->item(1, 0)->text() != "Unnamed source");
	}
}

TEST_CASE("a missing source without a name or a readable key can be hidden and moved")
{
	FakeBackend backend;
	addSources(backend);
	backend.shown[2].uuid = "key\xFF";
	backend.shown[2].name.clear();
	backend.shown[2].missing = true;
	TapeloopDock dock(backend, localeText());
	dock.resize(380, 900);
	dock.show();
	auto *table = child<QTableWidget>(dock, "sources");
	CHECK(table->item(2, 0)->text() == "Unnamed source");
	table->item(2, 1)->setCheckState(Qt::Unchecked);
	CHECK_FALSE(backend.shown[2].shown);

	table->setCurrentCell(2, 0);
	const std::unique_ptr<QMimeData> data(table->model()->mimeData({table->model()->index(2, 0)}));
	QDropEvent event(QPointF(5, table->rowViewportPosition(0) + 1), Qt::MoveAction, data.get(), Qt::LeftButton,
			 Qt::NoModifier);
	(table->*TableDrop::handler)(&event);
	CHECK(backend.moves == std::vector<std::pair<size_t, size_t>>{{2, 0}});
	CHECK(backend.shown[0].uuid == "key\xFF");
	CHECK(table->item(0, 0)->text() == "Unnamed source");
	CHECK(table->currentRow() == 0);
}

TEST_CASE("dragging a source in the dock changes the order of the replay")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	// A row that becomes current must not scroll the others away from the points below.
	dock.resize(380, 900);
	dock.show();
	auto *table = child<QTableWidget>(dock, "sources");
	REQUIRE(table->verticalScrollBar()->maximum() == 0);
	const auto upperHalf = [&](int row) {
		return QPoint(5, table->rowViewportPosition(row) + 1);
	};
	const auto lowerHalf = [&](int row) {
		return QPoint(5, table->rowViewportPosition(row) + table->rowHeight(row) - 2);
	};
	const auto drop = [&](int from, QPoint point) {
		table->setCurrentCell(from, 0);
		const std::unique_ptr<QMimeData> data(table->model()->mimeData({table->model()->index(from, 0)}));
		QDropEvent event(QPointF(point), Qt::MoveAction, data.get(), Qt::LeftButton, Qt::NoModifier);
		(table->*TableDrop::handler)(&event);
		// Anything but a move keeps Qt from taking the dragged items out of the table.
		CHECK(event.dropAction() == Qt::IgnoreAction);
	};
	const auto names = [&] {
		QStringList listed;
		for (int row = 0; row < table->rowCount(); ++row) {
			listed.append(table->item(row, 0)->text());
		}
		return listed;
	};

	drop(0, lowerHalf(2));
	CHECK(backend.moves == std::vector<std::pair<size_t, size_t>>{{0, 2}});
	CHECK(names() == QStringList{"Camera 2", "Scoreboard", "Camera 1"});
	CHECK(table->currentRow() == 2);

	drop(2, upperHalf(0));
	CHECK(names() == QStringList{"Camera 1", "Camera 2", "Scoreboard"});
	CHECK(table->currentRow() == 0);

	drop(1, upperHalf(2));
	drop(1, lowerHalf(0));
	CHECK(backend.moves.size() == 2);

	drop(0, upperHalf(2));
	CHECK(names() == QStringList{"Camera 2", "Camera 1", "Scoreboard"});
	drop(0, QPoint(5, table->rowViewportPosition(2) + table->rowHeight(2) + 5));
	CHECK(backend.moves.back() == std::pair<size_t, size_t>{0, 2});
	CHECK(names() == QStringList{"Camera 1", "Scoreboard", "Camera 2"});
}

TEST_CASE("the dock takes no drag from outside its source list")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *table = child<QTableWidget>(dock, "sources");
	const QPoint point(5, table->rowViewportPosition(2) + 1);
	const std::unique_ptr<QMimeData> data(table->model()->mimeData({table->model()->index(0, 0)}));

	// Without a drag of Qt's own, the event has no source, as a drag from another
	// application.
	QDragEnterEvent enter(point, Qt::MoveAction, data.get(), Qt::LeftButton, Qt::NoModifier);
	QApplication::sendEvent(table->viewport(), &enter);
	CHECK_FALSE(enter.isAccepted());
}

TEST_CASE("the dock says why the manual control is off")
{
	FakeBackend backend;
	addSources(backend);
	backend.manualEnabled = false;
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *reason = child<QLabel>(dock, "followsOutputs");
	CHECK(reason->isVisible());
	CHECK(reason->text() == "The buffers follow streaming and recording while either runs.");

	backend.manualEnabled = true;
	dock.refresh();
	CHECK_FALSE(reason->isVisible());
}

TEST_CASE("a length being typed in the dock is not overwritten")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	dock.activateWindow();
	auto *length = child<QSpinBox>(dock, "length");
	CHECK_FALSE(length->keyboardTracking());
	length->setFocus();
	QApplication::processEvents();
	REQUIRE(length->hasFocus());

	length->setValue(200);
	backend.current.length = 45s;
	dock.refresh();
	CHECK(length->value() == 200);
}

// Renders the dock in a few states into TAPELOOP_SCREENSHOT_DIR, for review by eye.
TEST_CASE("dock screenshots", "[.screenshots]")
{
	const char *directory = std::getenv("TAPELOOP_SCREENSHOT_DIR");
	REQUIRE(directory);
	const QDir out(directory);

	FakeBackend empty;
	{
		TapeloopDock dock(empty, localeText());
		dock.resize(380, 520);
		CHECK(dock.grab().save(out.filePath("dock-empty.png")));
	}

	FakeBackend backend;
	addSources(backend);
	backend.current.sources["uuid-camera-1"].selected = true;
	backend.current.sources["uuid-scoreboard"].selected = true;
	{
		TapeloopDock dock(backend, localeText());
		dock.resize(380, 520);
		CHECK(dock.grab().save(out.filePath("dock-selected.png")));
	}

	backend.isRunning = true;
	backend.manualEnabled = false;
	backend.shown[0].state = SourceState::Running;
	backend.shown[0].buffered = 58'300ms;
	backend.shown[0].bytes = 214'000'000;
	backend.shown[2].state = SourceState::Running;
	backend.shown[2].buffered = 31'000ms;
	backend.shown[2].bytes = 57'000'000;
	{
		TapeloopDock dock(backend, localeText());
		dock.resize(380, 520);
		CHECK(dock.grab().save(out.filePath("dock-running.png")));
	}
	backend.current.replayAudio = {"uuid-mic", "Mic/Aux"};
	backend.audio = {.buffered = 58'300ms, .bytes = 1'160'000, .gaps = true, .notKept = true};
	{
		TapeloopDock dock(backend, localeText());
		dock.resize(380, 520);
		CHECK(dock.grab().save(out.filePath("dock-replay-audio.png")));
	}
	backend.current.replayAudio = {};
	backend.shown[1].missing = true;
	{
		TapeloopDock dock(backend, localeText());
		dock.resize(380, 520);
		CHECK(dock.grab().save(out.filePath("dock-missing.png")));
	}
	backend.shown[1].missing = false;

	using tapeloop::ReplayState;
	const auto at = std::chrono::system_clock::now();
	backend.captured = {
		{5, at, 3, {}, "Copa 2026-10-10 18-30", ReplayState::Writing, ""},
		{4, at - 95s, 3, {"goal"}, "Copa 2026-10-10 18-30", ReplayState::Stored, ""},
		{3, at - 26h, 2, {"goal", "foul"}, "Liga 2026-10-09 21-00", ReplayState::Stored, ""},
		{2, at - 26h - 4min, 2, {}, "Liga 2026-10-09 21-00", ReplayState::NotSaved, ""},
		{1, at, 0, {}, "Liga 2026-10-09 21-00", ReplayState::Damaged, "2026-10-09 21-01-40"},
	};
	backend.tags = {"foul", "goal"};
	backend.captures = 5;
	backend.picked = 5;
	{
		TapeloopDock dock(backend, localeText());
		dock.resize(380, 640);
		dock.refresh();
		CHECK(dock.grab().save(out.filePath("dock-replays.png")));
	}

	SourceSettings current;
	current.selected = true;
	current.length = 30s;
	tapeloop::ui::SourceSettingsDialog dialog("Camera 1", current, backend.current, localeText());
	dialog.adjustSize();
	CHECK(dialog.grab().save(out.filePath("dock-source-settings.png")));

	AirSettingsDialog missingAudio({}, {}, localeText(),
				       {{"uuid-gone", "Mic & Aux"}, {{"uuid-gone", "Mic & Aux", true}}});
	missingAudio.adjustSize();
	CHECK(missingAudio.grab().save(out.filePath("dock-air-settings-missing-audio.png")));

	AirSettingsDialog noAudio({}, {}, localeText(), {{}, {}, false});
	noAudio.adjustSize();
	CHECK(noAudio.grab().save(out.filePath("dock-air-settings-no-audio.png")));

	const ReplayAudioSource desktop{"uuid-desktop", "Desktop Audio"};
	AirSettingsDialog tracks({}, {}, localeText(),
				 {desktop, {{desktop.uuid, desktop.name}}, true, {-3.0, true, 0x03}, true});
	tracks.adjustSize();
	CHECK(tracks.grab().save(out.filePath("dock-air-settings-tracks.png")));
	AirSettingsDialog noTracks({}, {}, localeText(),
				   {desktop, {{desktop.uuid, desktop.name}}, true, {-96.0, false, 0}, true});
	noTracks.adjustSize();
	CHECK(noTracks.grab().save(out.filePath("dock-air-settings-no-tracks.png")));

	AirSettings air;
	air.intro.kind = AirMediaKind::Image;
	air.intro.path = "/media/intro.png";
	air.into.name = "Swipe";
	air.back.name = "Gone";
	AirSettingsDialog airSettings(air, {"Swipe", "Fade", "Cut"}, localeText(), {});
	airSettings.adjustSize();
	CHECK(airSettings.grab().save(out.filePath("dock-air-settings.png")));
}

TEST_CASE("every kind of edit in the dock writes the settings once")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	auto *table = child<QTableWidget>(dock, "sources");

	const auto writesOnce = [&](const auto &edit) {
		const int before = backend.settingsChanges;
		edit();
		return backend.settingsChanges == before + 1;
	};
	CHECK(writesOnce([&] { table->item(0, 0)->setCheckState(Qt::Checked); }));
	CHECK(writesOnce([&] { child<QSpinBox>(dock, "length")->setValue(45); }));
	CHECK(writesOnce([&] { child<QComboBox>(dock, "resolution")->setCurrentIndex(4); }));
	CHECK(writesOnce([&] { child<QCheckBox>(dock, "startWithOutputs")->setChecked(false); }));
	CHECK(writesOnce([&] { child<QCheckBox>(dock, "activateOffAir")->setChecked(true); }));
	CHECK(writesOnce([&] { child<QCheckBox>(dock, "forceH264")->setChecked(true); }));
	CHECK(writesOnce([&] { child<QComboBox>(dock, "playerPlace")->setCurrentIndex(1); }));
	CHECK(writesOnce([&] { child<QComboBox>(dock, "playerShows")->setCurrentIndex(2); }));
	child<QCheckBox>(dock, "advanced")->setChecked(true);
	CHECK(writesOnce([&] { child<QComboBox>(dock, "replayEncoder")->setCurrentIndex(1); }));
	CHECK(writesOnce([&] { child<QCheckBox>(dock, "otherAdapters")->setChecked(false); }));
	CHECK(writesOnce([&] { child<QSpinBox>(dock, "decodedCache")->setValue(1024); }));
	CHECK(writesOnce([&] {
		table->setCurrentCell(0, 0);
		child<QPushButton>(dock, "sourceSettings")->click();
		auto *dialog = sourceDialog(dock);
		child<QCheckBox>(*dialog, "ownLength")->setChecked(true);
		dialog->accept();
	}));
	CHECK(writesOnce([&] {
		child<QPushButton>(dock, "airSettings")->click();
		auto *dialog = airDialog(dock);
		child<QSpinBox>(*dialog, "introDuration")->setValue(1000);
		dialog->accept();
	}));
	QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
	CHECK(writesOnce([&] {
		child<QPushButton>(dock, "airSettings")->click();
		auto *dialog = airDialog(dock);
		child<QComboBox>(*dialog, "replayAudioMode")->setCurrentIndex(1);
		child<QDoubleSpinBox>(*dialog, "replayVolume")->setValue(-3.0);
		child<QCheckBox>(*dialog, "slowMotionAudio")->setChecked(true);
		child<QCheckBox>(*dialog, "replayTrack1")->setChecked(false);
		dialog->accept();
	}));
}

TEST_CASE("typing a length in the dock writes the settings once, when it is entered")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	auto *length = child<QSpinBox>(dock, "length");
	const int before = backend.settingsChanges;

	// Each keystroke would otherwise write, and save the scene collection, once.
	length->selectAll();
	for (const char digit : {'1', '2', '0'}) {
		QKeyEvent key(QEvent::KeyPress, Qt::Key_0 + (digit - '0'), Qt::NoModifier, QString(QChar(digit)));
		QApplication::sendEvent(length, &key);
	}
	CHECK(backend.settingsChanges == before);
	QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
	QApplication::sendEvent(length, &enter);
	CHECK(length->value() == 120);
	CHECK(backend.settingsChanges == before + 1);
}

TEST_CASE("the dock exports the replay that goes on air next")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *mp4 = child<QPushButton>(dock, "exportMp4");
	auto *replayFile = child<QPushButton>(dock, "exportReplay");
	CHECK_FALSE(mp4->isEnabled());
	CHECK_FALSE(replayFile->isEnabled());
	const uint64_t id = backend.captureReplay();
	dock.refresh();
	REQUIRE(mp4->isEnabled());
	REQUIRE(replayFile->isEnabled());
	mp4->click();
	replayFile->click();
	CHECK(backend.exported ==
	      std::vector<std::pair<uint64_t, ExportFormat>>{{id, ExportFormat::Mp4}, {id, ExportFormat::Replay}});

	// Only a replay on disk exports.
	for (const ReplayState state : {ReplayState::Writing, ReplayState::NotSaved}) {
		backend.captured.front().state = state;
		dock.refresh();
		CHECK_FALSE(mp4->isEnabled());
		CHECK_FALSE(replayFile->isEnabled());
	}
}

TEST_CASE("without MP4 the dock offers only the replay file")
{
	FakeBackend backend;
	addSources(backend);
	backend.mp4 = false;
	TapeloopDock dock(backend, localeText());
	dock.show();
	backend.captureReplay();
	dock.refresh();
	CHECK_FALSE(child<QPushButton>(dock, "exportMp4")->isVisible());
	CHECK(child<QPushButton>(dock, "exportReplay")->isEnabled());
}

TEST_CASE("the dock says how the exports go")
{
	using tapeloop::ui::DockExport;
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *status = child<QLabel>(dock, "exportStatus");
	CHECK_FALSE(status->isVisible());

	DockExport running;
	running.replay = 1;
	running.name = "2026-10-10 21-05-42";
	running.state = DockExport::State::Running;
	running.progress = 0.456;
	DockExport waiting = running;
	waiting.name = "2026-10-10 21-06-10";
	waiting.state = DockExport::State::Waiting;
	waiting.progress = 0.0;
	backend.exportList = {running};
	dock.refresh();
	CHECK(status->isVisible());
	CHECK(status->text() == localeText()("Dock.Export.Running").arg("2026-10-10 21-05-42").arg(45));
	backend.exportList = {running, waiting, waiting};
	dock.refresh();
	CHECK(status->text() == localeText()("Dock.Export.Waiting").arg("2026-10-10 21-05-42").arg(45).arg(2));
	// Before the first one starts.
	backend.exportList = {waiting, waiting};
	dock.refresh();
	CHECK(status->text() == localeText()("Dock.Export.Waiting").arg("2026-10-10 21-06-10").arg(0).arg(1));

	// Once none runs or waits, the one asked for last.
	DockExport done = running;
	done.state = DockExport::State::Done;
	done.folder = "/media/Tapeloop/Liga 2026-10-10 21-00/Export";
	DockExport failed = waiting;
	failed.state = DockExport::State::Failed;
	failed.error = "no space left on the disk";
	backend.exportList = {failed, done};
	dock.refresh();
	CHECK(status->text() ==
	      localeText()("Dock.Export.Done").arg("2026-10-10 21-05-42").arg(QString::fromStdString(done.folder)));
	backend.exportList = {done, failed};
	dock.refresh();
	CHECK(status->text() ==
	      localeText()("Dock.Export.Failed").arg("2026-10-10 21-06-10").arg("no space left on the disk"));

	// A name or an error is shown as it is, though it holds a placeholder or markup.
	CHECK(status->textFormat() == Qt::PlainText);
	const QString odd = QStringLiteral("goal %2 %1 <b>x</b>");
	const QString oddError = QStringLiteral("cannot write <i>here</i> %1");
	running.name = odd.toStdString();
	waiting.name = odd.toStdString();
	backend.exportList = {running, waiting};
	dock.refresh();
	CHECK(status->text().contains(odd));
	CHECK(status->text() ==
	      localeText()("Dock.Export.Waiting").arg(odd, QStringLiteral("45"), QStringLiteral("1")));
	backend.exportList = {running};
	dock.refresh();
	CHECK(status->text() == localeText()("Dock.Export.Running").arg(odd, QStringLiteral("45")));
	done.name = odd.toStdString();
	failed.name = odd.toStdString();
	failed.error = oddError.toStdString();
	backend.exportList = {done};
	dock.refresh();
	CHECK(status->text() == localeText()("Dock.Export.Done").arg(odd, QString::fromStdString(done.folder)));
	backend.exportList = {failed};
	dock.refresh();
	CHECK(status->text().endsWith(oddError));
	CHECK(status->text() == localeText()("Dock.Export.Failed").arg(odd, oddError));
}

TEST_CASE("the dock says why a replay did not go on air")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *status = child<QLabel>(dock, "airStatus");
	CHECK_FALSE(status->isVisible());

	backend.refusal = AirRefusal::ChannelBusy;
	dock.refresh();
	CHECK(status->isVisible());
	CHECK(status->text() == localeText()("Dock.Air.ChannelBusy"));

	backend.refusal = AirRefusal::Unreadable;
	dock.refresh();
	CHECK(status->text() == localeText()("Dock.Air.Unreadable"));

	backend.refusal = AirRefusal::Damaged;
	dock.refresh();
	CHECK(status->text() == localeText()("Dock.Air.Damaged"));

	backend.refusal = AirRefusal::CannotPlay;
	dock.refresh();
	CHECK(status->isVisible());
	CHECK(status->text() == "That replay has no shown source that can play, so it was not shown.");

	backend.refusal = AirRefusal::AlreadyOnAir;
	dock.refresh();
	CHECK(status->isVisible());
	CHECK(status->text() == "A replay is already on air. Take it off air to put another one on.");

	backend.refusal = AirRefusal::NotReady;
	dock.refresh();
	CHECK(status->isVisible());
	CHECK(status->text() ==
	      "That replay is still being read from disk, so it did not go on air. Try again in a moment.");

	backend.refusal = AirRefusal::None;
	dock.refresh();
	CHECK_FALSE(status->isVisible());
	CHECK(status->text().isEmpty());
}

TEST_CASE("the dock says why a replay went on air without its audio")
{
	FakeBackend backend;
	addSources(backend);
	backend.captureReplay();
	TapeloopDock dock(backend, localeText());
	dock.show();
	const auto *status = child<QLabel>(dock, "airStatus");
	const std::pair<AirSilence, const char *> reasons[] = {
		{AirSilence::NoAudioSource,
		 "No replay audio source was chosen, so the replay went on air without audio."},
		{AirSilence::NotInReplay, "That replay has no audio, so it went on air without it."},
		{AirSilence::TurnedOff,
		 "The replay volume or its source's fader is at silence, or no audio track is chosen, so the replay went on air without audio."},
		{AirSilence::SceneMode, "Replays have no audio in scene mode, so the replay went on air without it."},
		{AirSilence::Unsupported,
		 "Replay audio is not available on this system, so the replay went on air without it."},
	};
	// The hotkey tells the dock nothing, so the line comes with the next refresh.
	for (const auto &[silence, line] : reasons) {
		CAPTURE(line);
		backend.silence = silence;
		dock.refresh();
		CHECK(status->isVisible());
		CHECK(status->text() == line);
	}

	// A replay found after its intro to have nothing to show was not on air at all.
	backend.refusal = AirRefusal::CannotPlay;
	dock.refresh();
	CHECK(status->text() == localeText()("Dock.Air.CannotPlay"));

	backend.refusal = AirRefusal::None;
	backend.silence = AirSilence::None;
	dock.refresh();
	CHECK_FALSE(status->isVisible());
	CHECK(status->text().isEmpty());
}

TEST_CASE("the dock says that the replay on air has audio that cannot be played")
{
	FakeBackend backend;
	addSources(backend);
	backend.captureReplay();
	TapeloopDock dock(backend, localeText());
	dock.show();
	const auto *status = child<QLabel>(dock, "airStatus");
	const QString line =
		"This replay has audio that cannot be played. If the program is muted, take the replay off air to hear the program again.";

	backend.silence = AirSilence::UnplayablePart;
	dock.refresh();
	CHECK(status->isVisible());
	CHECK(status->text() == line);

	// It stays true when another replay is refused.
	backend.refusal = AirRefusal::AlreadyOnAir;
	dock.refresh();
	CHECK(status->text() == localeText()("Dock.Air.AlreadyOnAir") + "\n" + line);
}

TEST_CASE("the dock's buttons put the replay on air and take it off")
{
	FakeBackend backend;
	addSources(backend);
	backend.captureReplay();
	TapeloopDock dock(backend, localeText());
	dock.show();
	const auto *status = child<QLabel>(dock, "airStatus");

	QTest::mouseClick(child<QPushButton>(dock, "putOnAir"), Qt::LeftButton);
	CHECK(backend.airings == std::vector<std::string>{"on air"});
	CHECK_FALSE(status->isVisible());
	QTest::mouseClick(child<QPushButton>(dock, "takeOffAir"), Qt::LeftButton);
	CHECK(backend.airings == std::vector<std::string>{"on air", "off air"});
	backend.airings.clear();

	// What came of a press is told at once.
	backend.refusal = AirRefusal::AlreadyOnAir;
	child<QPushButton>(dock, "putOnAir")->click();
	CHECK(status->text() == localeText()("Dock.Air.AlreadyOnAir"));
	backend.refusal = AirRefusal::NotReady;
	child<QPushButton>(dock, "putOnAirWithAudio")->click();
	CHECK(status->text() == localeText()("Dock.Air.NotReady"));
	backend.refusal = AirRefusal::None;
	backend.silence = AirSilence::NoAudioSource;
	child<QPushButton>(dock, "putOnAirWithAudio")->click();
	CHECK(status->text() == localeText()("Dock.Air.SilentNoSource"));
	backend.silence = AirSilence::None;
	child<QPushButton>(dock, "takeOffAir")->click();
	CHECK_FALSE(status->isVisible());
	CHECK(backend.airings ==
	      std::vector<std::string>{"on air", "on air with audio", "on air with audio", "off air"});
	CHECK(backend.settingsChanges == 0);
}

TEST_CASE("the dock puts on air only a replay its list shows")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	const auto *plain = child<QPushButton>(dock, "putOnAir");
	const auto *withAudio = child<QPushButton>(dock, "putOnAirWithAudio");
	const auto *off = child<QPushButton>(dock, "takeOffAir");
	CHECK_FALSE(plain->isEnabled());
	CHECK_FALSE(withAudio->isEnabled());
	CHECK(off->isEnabled());

	backend.captureReplay();
	backend.captureReplay();
	backend.tags = {"goal"};
	dock.refresh();
	CHECK(plain->isEnabled());
	CHECK(withAudio->isEnabled());

	// The current one has no such tag, so nothing on screen says which one would go on air.
	backend.captured[0].tags = {"goal"};
	backend.captured[1].tags.clear();
	backend.picked = backend.captured[1].id;
	auto *filter = child<QComboBox>(dock, "tagFilter");
	filter->setCurrentIndex(filter->findData("goal"));
	REQUIRE(child<QListWidget>(dock, "replays")->count() == 1);
	REQUIRE(child<QListWidget>(dock, "replays")->currentRow() == -1);
	CHECK_FALSE(plain->isEnabled());
	CHECK_FALSE(withAudio->isEnabled());
	CHECK(off->isEnabled());
}

TEST_CASE("the choice for the next replay with audio follows the settings until it is made")
{
	FakeBackend backend;
	addSources(backend);
	backend.captureReplay();
	backend.current.airAudioMode = AirAudioMode::PlayOver;
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *choice = child<QComboBox>(dock, "nextAirAudio");
	CHECK(choice->currentText() == "Play over the program");
	backend.current.airAudioMode = AirAudioMode::MuteProgram;
	dock.refresh();
	CHECK(choice->currentText() == "Mute the program");
	const auto setUsual = [&](int mode) {
		child<QPushButton>(dock, "airSettings")->click();
		AirSettingsDialog *dialog = airDialog(dock);
		REQUIRE(dialog);
		child<QComboBox>(*dialog, "replayAudioMode")->setCurrentIndex(mode);
		dialog->accept();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
	};
	setUsual(1);
	CHECK(choice->currentText() == "Play over the program");
	setUsual(0);
	CHECK(choice->currentText() == "Mute the program");
	CHECK(backend.nextAudioChoices == 0);
	backend.settingsChanges = 0;

	QTest::keyClick(choice, Qt::Key_Down);
	CHECK(choice->currentText() == "Play over the program");
	CHECK(backend.nextAudio == AirAudioMode::PlayOver);
	CHECK(backend.nextAudioChoices == 1);
	CHECK(backend.settingsChanges == 0);
	dock.refresh();
	CHECK(choice->currentText() == "Play over the program");

	SECTION("one with its audio goes back to the settings at once")
	{
		child<QPushButton>(dock, "putOnAirWithAudio")->click();
		CHECK(choice->currentText() == "Mute the program");
	}
	SECTION("a refused one keeps it")
	{
		backend.refusal = AirRefusal::ChannelBusy;
		child<QPushButton>(dock, "putOnAirWithAudio")->click();
		CHECK(choice->currentText() == "Play over the program");
	}
	SECTION("one that went without its audio keeps it")
	{
		backend.silence = AirSilence::NotInReplay;
		child<QPushButton>(dock, "putOnAirWithAudio")->click();
		CHECK(choice->currentText() == "Play over the program");
	}
	SECTION("one put on air by its hotkey goes back with the next refresh")
	{
		backend.nextAudio.reset();
		dock.refresh();
		CHECK(choice->currentText() == "Mute the program");
	}
	// Going back is not a choice.
	CHECK(backend.nextAudioChoices == 1);
}

TEST_CASE("a choice for the next replay that is not taken is not shown as made")
{
	FailingBackend backend;
	addSources(backend);
	backend.airFails = true;
	TapeloopDock dock(backend, localeText());
	auto *choice = child<QComboBox>(dock, "nextAirAudio");
	choice->setCurrentIndex(1);
	CHECK(choice->currentText() == "Mute the program");
}

TEST_CASE("a press on air that fails leaves the dock working")
{
	FailingBackend backend;
	addSources(backend);
	backend.captureReplay();
	TapeloopDock dock(backend, localeText());
	backend.airFails = true;
	const char *name = GENERATE("putOnAir", "putOnAirWithAudio", "takeOffAir");
	backend.isRunning = true;
	child<QPushButton>(dock, name)->click();
	CHECK(backend.airings.empty());
	CHECK(child<QPushButton>(dock, "startStop")->text() == localeText()("Dock.Stop"));
}

TEST_CASE("the choice for the next replay is off where there is no replay audio")
{
	FakeBackend backend;
	addSources(backend);
	backend.captureReplay();
	backend.audioSupported = false;
	const TapeloopDock dock(backend, localeText());
	CHECK_FALSE(child<QComboBox>(dock, "nextAirAudio")->isEnabled());
	// The press says why there is none.
	CHECK(child<QPushButton>(dock, "putOnAirWithAudio")->isEnabled());

	backend.audioSupported = true;
	const TapeloopDock other(backend, localeText());
	CHECK(child<QComboBox>(other, "nextAirAudio")->isEnabled());
}

TEST_CASE("the controls that put a replay on air have names and keep the focus")
{
	FakeBackend backend;
	addSources(backend);
	backend.captureReplay();
	TapeloopDock dock(backend, localeText());
	dock.show();
	const auto [name, spoken] = GENERATE(table<const char *, const char *>({
		{"putOnAir", "Put on air"},
		{"putOnAirWithAudio", "Put on air with audio"},
		{"nextAirAudio", "With audio, for the next replay only"},
		{"takeOffAir", "Take off air"},
	}));
	CAPTURE(name);
	auto *control = child<QWidget>(dock, name);
	const auto *button = qobject_cast<const QPushButton *>(control);
	CHECK((button ? button->text() : control->accessibleName()) == spoken);
	CHECK_FALSE(control->toolTip().isEmpty());

	control->setFocus();
	backend.nextAudio = AirAudioMode::PlayOver;
	dock.refresh();
	CHECK(dock.focusWidget() == control);
	if (button) {
		QTest::keyClick(control, Qt::Key_Space);
		CHECK(backend.airings.size() == 1);
	}
	backend.refusal = AirRefusal::AlreadyOnAir;
	backend.nextAudio.reset();
	dock.refresh();
	QApplication::processEvents();
	CHECK(dock.focusWidget() == control);
}

TEST_CASE("a low and narrow dock shows whole what puts a replay on air")
{
	FakeBackend backend;
	addSources(backend);
	backend.captureReplay();
	backend.current.playerPlace = GENERATE(PlayerPlace::Dock, PlayerPlace::Window);
	backend.silence = AirSilence::SceneMode;
	QWidget mainWindow;
	TapeloopDock dock(backend, localeText(), &mainWindow);
	dock.show();
	dock.refresh();
	const auto settle = [] {
		for (int pass = 0; pass < 4; ++pass) {
			QApplication::processEvents();
		}
	};
	settle();
	dock.resize(dock.minimumSizeHint());
	settle();
	for (const char *name : {"putOnAir", "putOnAirWithAudio", "nextAirAudio", "takeOffAir"}) {
		CAPTURE(name);
		const auto *control = child<QWidget>(dock, name);
		CHECK(control->width() >= control->minimumSizeHint().width());
		CHECK(control->height() >= control->minimumSizeHint().height());
		CHECK(dock.rect().contains(QRect(control->mapTo(&dock, QPoint()), control->size())));
	}
	const auto *status = child<QLabel>(dock, "airStatus");
	CHECK(status->height() >= status->heightForWidth(status->width()));
	const auto *withAudio = child<QPushButton>(dock, "putOnAirWithAudio");
	const auto *choice = child<QComboBox>(dock, "nextAirAudio");
	CHECK(choice->x() == withAudio->x());
	CHECK(choice->y() > withAudio->y());
}

TEST_CASE("the dock says why replays are decoded on the CPU")
{
	using tapeloop::DecodeFallback;
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *note = child<QWidget>(dock, "decodeNote");
	auto *text = child<QLabel>(dock, "decodeNoteText");
	const auto *icon = child<QLabel>(dock, "decodeNoteIcon");
	CHECK_FALSE(note->isVisible());

	const std::pair<DecodeFallback, const char *> reasons[] = {
		{DecodeFallback::NoSharedTextures, "cannot share their pictures"},
		{DecodeFallback::TexturesFailed, "could not be made"},
		{DecodeFallback::NotDecodedOnGpu, "the graphics card did not decode it"},
	};
	// With no replay loaded too, so that it does not come and go between replays.
	for (const bool loaded : {true, false}) {
		backend.playerState.loaded = loaded;
		for (const auto &[reason, words] : reasons) {
			CAPTURE(words);
			backend.playerState.fallback = reason;
			dock.refresh();
			CHECK(note->isVisible());
			CHECK(icon->isVisible());
			CHECK_FALSE(icon->pixmap().isNull());
			CHECK(text->text().contains(words));
			CHECK(text->text().contains("Replays work"));
			CHECK(text->text().contains("not the optimal path"));
			CHECK_FALSE(text->text().contains("NV12"));
		}
	}

	backend.playerState.fallback = DecodeFallback::None;
	dock.refresh();
	CHECK_FALSE(note->isVisible());
	CHECK(text->text().isEmpty());
}

TEST_CASE("the dock says which intro or outro replays go on air without")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *status = child<QLabel>(dock, "airStatus");
	const QString busy = localeText()("Dock.Air.ChannelBusy");
	// A file's name is not markup.
	const QString intro = localeText()("Dock.Air.IntroMissing").arg("<b>intro.mp4");
	const QString outro = localeText()("Dock.Air.OutroMissing").arg("outro.png");
	CHECK(status->textFormat() == Qt::PlainText);

	backend.introMissing = "/videos/<b>intro.mp4";
	dock.refresh();
	CHECK(status->isVisible());
	CHECK(status->text() == intro);

	backend.outroMissing = "/pictures/outro.png";
	dock.refresh();
	CHECK(status->text() == intro + "\n" + outro);

	backend.refusal = AirRefusal::ChannelBusy;
	dock.refresh();
	CHECK(status->text() == busy + "\n" + intro + "\n" + outro);

	backend.refusal = AirRefusal::None;
	backend.introMissing.clear();
	dock.refresh();
	CHECK(status->text() == outro);

	backend.outroMissing.clear();
	dock.refresh();
	CHECK_FALSE(status->isVisible());
	CHECK(status->text().isEmpty());
}

TEST_CASE("the dock lists what a replay keeps muted while it plays its sound")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	const auto *muted = child<QWidget>(dock, "mutedForReplay");
	CHECK_FALSE(muted->isVisible());

	backend.muted = {{"uuid-mic", "Mic/Aux"}};
	dock.refresh();
	CHECK(muted->isVisible());
	CHECK(child<QLabel>(*muted, "mutedHeading")->text() == "Muted while the replay plays its sound:");
	CHECK(mutedNames(dock) == QStringList{"Mic/Aux"});
	CHECK(leaveMutedButton(dock, 0)->isVisible());

	// In the order of the backend, wherever a source comes in, moves or goes.
	backend.muted = {{"uuid-camera", "Camera"}, {"uuid-mic", "Mic/Aux"}, {"uuid-music", "Music"}};
	dock.refresh();
	CHECK(mutedNames(dock) == QStringList{"Camera", "Mic/Aux", "Music"});
	backend.muted = {{"uuid-music", "Alerts"}, {"uuid-desktop", "Desktop"}, {"uuid-camera", "Guest"}};
	dock.refresh();
	CHECK(mutedNames(dock) == QStringList{"Alerts", "Desktop", "Guest"});

	// Beside why another replay did not go on air.
	backend.refusal = AirRefusal::AlreadyOnAir;
	dock.refresh();
	CHECK(muted->isVisible());
	CHECK(child<QLabel>(dock, "airStatus")->text() == localeText()("Dock.Air.AlreadyOnAir"));

	backend.muted.clear();
	dock.refresh();
	CHECK_FALSE(muted->isVisible());
	CHECK(mutedNames(dock).isEmpty());
}

TEST_CASE("the dock leaves a source muted and takes that back")
{
	FakeBackend backend;
	addSources(backend);
	backend.muted = {{"uuid-camera", "Camera"}, {"uuid-mic", "Mic/Aux"}};
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *camera = leaveMutedButton(dock, 0);
	auto *mic = leaveMutedButton(dock, 1);
	CHECK_FALSE(mic->isChecked());
	CHECK(mic->toolTip() == localeText()("Dock.LeaveMuted.Tooltip"));

	SECTION("with the mouse")
	{
		QTest::mouseClick(mic, Qt::LeftButton);
		CHECK(backend.leaveMutedCalls == Marks{{"uuid-mic", true}});
		CHECK(mic->isChecked());
		// It stays in the list, which says so in words too.
		CHECK(mutedNames(dock) == QStringList{"Camera", "Mic/Aux (stays muted)"});
		CHECK_FALSE(camera->isChecked());

		QTest::mouseClick(mic, Qt::LeftButton);
		CHECK(backend.leaveMutedCalls == Marks{{"uuid-mic", true}, {"uuid-mic", false}});
		CHECK_FALSE(mic->isChecked());
		CHECK(mutedNames(dock) == QStringList{"Camera", "Mic/Aux"});
	}
	SECTION("with the keyboard")
	{
		mic->setFocus();
		QTest::keyClick(mic, Qt::Key_Space);
		CHECK(backend.leaveMutedCalls == Marks{{"uuid-mic", true}});
		CHECK(mic->isChecked());
		QTest::keyClick(mic, Qt::Key_Space);
		CHECK(backend.leaveMutedCalls == Marks{{"uuid-mic", true}, {"uuid-mic", false}});
	}
	SECTION("as a screen reader does")
	{
		mic->toggle();
		CHECK(backend.leaveMutedCalls == Marks{{"uuid-mic", true}});
		CHECK(mic->isChecked());
	}
	SECTION("as the backend says it is")
	{
		backend.muted[0].leftMuted = true;
		dock.refresh();
		CHECK(camera->isChecked());
		CHECK(mutedNames(dock) == QStringList{"Camera (stays muted)", "Mic/Aux"});
		backend.muted[0].leftMuted = false;
		dock.refresh();
		CHECK_FALSE(camera->isChecked());
		CHECK(mutedNames(dock) == QStringList{"Camera", "Mic/Aux"});
		CHECK(backend.leaveMutedCalls.empty());
	}
}

TEST_CASE("the dock shows a source as left muted only when it is")
{
	FailingBackend backend;
	addSources(backend);
	backend.muted = {{"uuid-camera", "Camera"}, {"uuid-mic", "Mic/Aux"}};
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *mic = leaveMutedButton(dock, 1);

	SECTION("not when the backend fails")
	{
		backend.markFails = true;
		mic->click();
		CHECK_FALSE(mic->isChecked());
		// Nor when what is muted cannot be told after it.
		backend.mutedFails = true;
		mic->click();
		CHECK_FALSE(mic->isChecked());
		CHECK(backend.leaveMutedCalls.empty());
	}
	SECTION("not when the replay ended before the press")
	{
		backend.muted.clear();
		mic->click();
		CHECK(backend.leaveMutedCalls == Marks{{"uuid-mic", true}});
		CHECK_FALSE(child<QWidget>(dock, "mutedForReplay")->isVisible());
		CHECK(mutedNames(dock).isEmpty());
	}
	SECTION("not when the source went before the press")
	{
		backend.muted.pop_back();
		mic->click();
		CHECK(mutedNames(dock) == QStringList{"Camera"});
		CHECK_FALSE(leaveMutedButton(dock, 0)->isChecked());
	}
	QApplication::processEvents();
	backend.mutedFails = false;
	dock.refresh();
}

TEST_CASE("muted sources that show the same name are left muted apart")
{
	FakeBackend backend;
	addSources(backend);
	// The second has a character in its name that nobody sees.
	backend.muted = {{"uuid-first", "Mic"}, {"uuid-second", "Mic\xE2\x80\x8B"}, {"uuid-third", "Mic"}};
	TapeloopDock dock(backend, localeText());
	dock.show();

	leaveMutedButton(dock, 1)->click();
	CHECK(backend.leaveMutedCalls == Marks{{"uuid-second", true}});
	CHECK_FALSE(leaveMutedButton(dock, 0)->isChecked());
	CHECK(leaveMutedButton(dock, 1)->isChecked());
	CHECK_FALSE(leaveMutedButton(dock, 2)->isChecked());
	// The mark stays with its source when another takes its place in the list.
	backend.muted.erase(backend.muted.begin());
	dock.refresh();
	CHECK(leaveMutedButton(dock, 0)->isChecked());
	CHECK_FALSE(leaveMutedButton(dock, 1)->isChecked());
}

TEST_CASE("the button of a muted source keeps the focus while the list changes")
{
	FakeBackend backend;
	addSources(backend);
	backend.muted = {{"uuid-camera", "Camera"}, {"uuid-mic", "Mic/Aux"}};
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *mic = leaveMutedButton(dock, 1);
	mic->setFocus();

	SECTION("when nothing changed")
	{
		dock.refresh();
		CHECK(leaveMutedButton(dock, 1) == mic);
	}
	SECTION("when others come and go")
	{
		backend.muted = {{"uuid-alerts", "Alerts"}, {"uuid-mic", "Mic/Aux"}};
		dock.refresh();
		CHECK(leaveMutedButton(dock, 1) == mic);
		backend.muted = {{"uuid-mic", "Mic/Aux"}, {"uuid-music", "Music"}};
		dock.refresh();
		CHECK(leaveMutedButton(dock, 0) == mic);
	}
	SECTION("when a new name moves it")
	{
		backend.muted = {{"uuid-mic", "Announcer"}, {"uuid-camera", "Camera"}};
		dock.refresh();
		CHECK(leaveMutedButton(dock, 0) == mic);
		CHECK(mic->accessibleName() == "Leave Announcer muted");
	}
	SECTION("when it is pressed")
	{
		QTest::keyClick(mic, Qt::Key_Space);
		CHECK(mic->isChecked());
	}
	QApplication::processEvents();
	CHECK(dock.focusWidget() == mic);
}

TEST_CASE("Tab goes through the muted sources in the order they are shown in")
{
	FakeBackend backend;
	addSources(backend);
	backend.muted = {{"uuid-camera", "Camera"}, {"uuid-mic", "Mic/Aux"}};
	TapeloopDock dock(backend, localeText());
	dock.show();

	SECTION("with one that comes in above the others")
	{
		backend.muted.insert(backend.muted.begin(), {"uuid-alerts", "Alerts"});
	}
	SECTION("with one that a new name moves")
	{
		backend.muted = {{"uuid-mic", "Announcer"}, {"uuid-camera", "Camera"}};
	}
	dock.refresh();
	QApplication::processEvents();
	child<QPushButton>(dock, "takeOffAir")->setFocus();
	for (size_t row = 0; row < backend.muted.size(); ++row) {
		CAPTURE(row);
		QTest::keyClick(dock.focusWidget(), Qt::Key_Tab);
		CHECK(dock.focusWidget() == leaveMutedButton(dock, row));
	}
}

TEST_CASE("the focus of a muted source that goes is not given to the button of another")
{
	FakeBackend backend;
	addSources(backend);
	backend.muted = {{"uuid-camera", "Camera"}, {"uuid-mic", "Mic/Aux"}, {"uuid-music", "Music"}};
	TapeloopDock dock(backend, localeText());
	dock.show();
	leaveMutedButton(dock, 1)->setFocus();

	SECTION("when others stay")
	{
		backend.muted.erase(backend.muted.begin() + 1);
		dock.refresh();
		QApplication::processEvents();
		REQUIRE(dock.focusWidget());
		QTest::keyClick(dock.focusWidget(), Qt::Key_Space);
		CHECK(backend.leaveMutedCalls.empty());
		// Tab goes on from the list.
		QTest::keyClick(dock.focusWidget(), Qt::Key_Tab);
		CHECK(dock.focusWidget() == leaveMutedButton(dock, 0));
	}
	SECTION("when the list goes")
	{
		backend.muted.clear();
		dock.refresh();
		QApplication::processEvents();
		CHECK(dock.focusWidget() == &dock);
	}
	SECTION("when it was elsewhere")
	{
		auto *start = child<QPushButton>(dock, "startStop");
		start->setFocus();
		backend.muted.erase(backend.muted.begin() + 1);
		dock.refresh();
		CHECK(dock.focusWidget() == start);
		backend.muted.clear();
		dock.refresh();
		QApplication::processEvents();
		CHECK(dock.focusWidget() == start);
	}
}

TEST_CASE("the muted sources stay as they are while one of their buttons is held down")
{
	FakeBackend backend;
	addSources(backend);
	backend.muted = {{"uuid-camera", "Camera"}, {"uuid-mic", "Mic/Aux"}};
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *mic = leaveMutedButton(dock, 1);
	QTest::mousePress(mic, Qt::LeftButton);
	REQUIRE(mic->isDown());

	SECTION("when another comes in above it")
	{
		backend.muted.insert(backend.muted.begin(), {"uuid-alerts", "Alerts"});
		dock.refresh();
		CHECK(mutedNames(dock) == QStringList{"Camera", "Mic/Aux"});
		QTest::mouseRelease(mic, Qt::LeftButton);
		CHECK(backend.leaveMutedCalls == Marks{{"uuid-mic", true}});
		CHECK(mutedNames(dock) == QStringList{"Alerts", "Camera", "Mic/Aux (stays muted)"});
	}
	SECTION("when the replay ends")
	{
		backend.muted.clear();
		dock.refresh();
		CHECK(mutedNames(dock) == QStringList{"Camera", "Mic/Aux"});
		QTest::mouseRelease(mic, Qt::LeftButton);
		CHECK(mutedNames(dock).isEmpty());
		QApplication::processEvents();
	}
	SECTION("when the press is let go outside it")
	{
		backend.muted.erase(backend.muted.begin());
		dock.refresh();
		CHECK(mutedNames(dock) == QStringList{"Camera", "Mic/Aux"});
		QTest::mouseMove(mic, QPoint(-20, 0));
		QTest::mouseRelease(mic, Qt::LeftButton, {}, QPoint(-20, 0));
		dock.refresh();
		CHECK(backend.leaveMutedCalls.empty());
		CHECK(mutedNames(dock) == QStringList{"Mic/Aux"});
	}
	SECTION("until the dock is hidden, which loses the release")
	{
		dock.hide();
		backend.muted.erase(backend.muted.begin());
		dock.show();
		dock.refresh();
		CHECK(mutedNames(dock) == QStringList{"Mic/Aux"});
		CHECK(backend.leaveMutedCalls.empty());
		// Not to leave the button down for the tests that come after.
		QTest::mouseRelease(&dock, Qt::LeftButton);
	}
	CHECK(QGuiApplication::mouseButtons() == Qt::NoButton);
}

TEST_CASE("the dock shows the names of muted sources as they are")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	const QString mark(QChar(tapeloop::ui::kLayoutMark));
	const std::string hebrew = "\xD7\x9E\xD7\x99\xD7\xA7\xD7\xA8\xD7\x95\xD7\xA4\xD7\x95\xD7\x9F";
	const std::vector<std::pair<std::string, QString>> names{
		{"<b>Mic</b>", "<b>Mic</b>"},
		{"%1", "%1"},
		{hebrew, QString::fromStdString(hebrew)},
		// One that would turn what follows it, and one that would start another line.
		{"\xE2\x80\xAEMic", mark + "Mic"},
		{"Mic\nAux", "Mic" + mark + "Aux"},
		{"", localeText()("Dock.Source.Unnamed")},
	};
	for (const auto &[name, shown] : names) {
		CAPTURE(shown.toStdString());
		backend.muted = {{"uuid", name}};
		dock.refresh();
		CHECK(mutedNames(dock) == QStringList{shown});
		CHECK(child<QLabel>(dock, "mutedName")->textFormat() == Qt::PlainText);
		// Every button reads the same, so what a screen reader says of it names the source.
		CHECK(leaveMutedButton(dock, 0)->text() == "Leave muted");
		CHECK(leaveMutedButton(dock, 0)->accessibleName() == "Leave " + shown + " muted");
		backend.muted[0].leftMuted = true;
		dock.refresh();
		CHECK(mutedNames(dock) == QStringList{shown + " (stays muted)"});
		CHECK(leaveMutedButton(dock, 0)->accessibleName() == "Leave " + shown + " muted");
	}
}

TEST_CASE("the list of muted sources takes a few rows and scrolls to the rest")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	const int width = dock.minimumSizeHint().width();
	const int leastHeight = dock.minimumSizeHint().height();
	dock.resize(width, 1400);
	const auto *muted = child<QWidget>(dock, "mutedForReplay");
	const auto addMuted = [&](int count, const std::string &name) {
		backend.muted.clear();
		for (int i = 0; i < count; ++i) {
			backend.muted.push_back({"uuid-" + std::to_string(i), name + std::to_string(i)});
		}
		dock.refresh();
		// The rows, the room that the dock makes for them and the scroll bar follow each other,
		// a pass of the event loop each.
		for (int pass = 0; pass < 4; ++pass) {
			QApplication::processEvents();
		}
	};
	const auto *area = child<QScrollArea>(dock, "mutedSources");
	const auto shows = [&](const QWidget *button) {
		const QRect at(button->mapTo(area->viewport(), QPoint()), button->size());
		return area->viewport()->rect().contains(at);
	};

	addMuted(1, "Mic ");
	const int one = muted->height();
	addMuted(2, "Mic ");
	const int two = muted->height();
	const int row = two - one;
	CHECK(row >= leaveMutedButton(dock, 0)->height());
	addMuted(4, "Mic ");
	CHECK(muted->height() == one + 3 * row);
	CHECK(area->verticalScrollBar()->maximum() == 0);
	CHECK(shows(leaveMutedButton(dock, 3)));

	addMuted(40, "Mic ");
	CHECK(muted->height() == one + 3 * row);
	CHECK_FALSE(shows(leaveMutedButton(dock, 39)));
	// Tab reaches every one of them, and the list follows it.
	child<QListWidget>(dock, "replays")->setFocus();
	size_t reached = 0;
	for (int presses = 0; presses < 60 && reached < 40; ++presses) {
		QTest::keyClick(dock.focusWidget(), Qt::Key_Tab);
		if (dock.focusWidget() == leaveMutedButton(dock, reached)) {
			CAPTURE(reached);
			CHECK(shows(dock.focusWidget()));
			++reached;
		}
	}
	CHECK(reached == 40);
	// Back to the first from after the list.
	leaveMutedButton(dock, 0)->setFocus();
	CHECK(shows(leaveMutedButton(dock, 0)));
	// One that is clicked stays under the pointer, also when part of it is out of view.
	area->verticalScrollBar()->setValue(row / 2);
	auto *halfShown = leaveMutedButton(dock, 0);
	REQUIRE_FALSE(shows(halfShown));
	child<QListWidget>(dock, "replays")->setFocus();
	QTest::mouseClick(halfShown, Qt::LeftButton, {}, QPoint(halfShown->width() / 2, halfShown->height() - 2));
	CHECK(dock.focusWidget() == halfShown);
	CHECK(backend.leaveMutedCalls == Marks{{"uuid-0", true}});
	CHECK(area->verticalScrollBar()->value() == row / 2);

	// A dock without the height for them still shows one, for which it takes more itself.
	CHECK(dock.minimumSizeHint().height() >=
	      leastHeight + child<QLabel>(dock, "mutedHeading")->minimumSizeHint().height() + halfShown->height());
	dock.resize(width, dock.minimumSizeHint().height());
	QApplication::processEvents();
	CHECK(area->height() >= halfShown->height());
	dock.resize(width, 1400);

	// A long name wraps beside its button, and neither widens the list nor makes it any higher.
	const int listWidth = area->minimumSizeHint().width();
	CHECK(listWidth >= halfShown->width() + area->verticalScrollBar()->sizeHint().width());
	addMuted(40, std::string(2000, 'W'));
	CHECK(muted->isVisible());
	CHECK(area->minimumSizeHint().width() == listWidth);
	CHECK(dock.minimumSizeHint().width() == width);
	CHECK(muted->height() <= one + 3 * row);
	CHECK(child<QLabel>(*mutedRows(dock).front(), "mutedName")->height() > 2 * row);
	CHECK(leaveMutedButton(dock, 0)->y() == 0);
}

TEST_CASE("the list of muted sources squeezes no other control in a low dock")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	const auto settle = [] {
		for (int pass = 0; pass < 4; ++pass) {
			QApplication::processEvents();
		}
	};
	const auto controls = [&] {
		std::vector<std::pair<QWidget *, int>> heights;
		for (auto *control : dock.findChildren<QWidget *>()) {
			if (control->isVisible() &&
			    (qobject_cast<QComboBox *>(control) || qobject_cast<QAbstractButton *>(control) ||
			     qobject_cast<QAbstractSpinBox *>(control))) {
				heights.emplace_back(control, control->height());
			}
		}
		return heights;
	};
	dock.resize(dock.minimumSizeHint());
	settle();
	const auto before = controls();
	REQUIRE(before.size() > 10);

	for (int i = 0; i < 40; ++i) {
		backend.muted.push_back({"uuid-" + std::to_string(i), "Mic " + std::to_string(i)});
	}
	dock.refresh();
	settle();
	dock.resize(dock.minimumSizeHint());
	settle();
	for (const auto &[control, height] : before) {
		CAPTURE(control->objectName().toStdString());
		CHECK(control->height() >= height);
	}
	// It still shows one of them whole.
	const auto *area = child<QScrollArea>(dock, "mutedSources");
	const auto *first = leaveMutedButton(dock, 0);
	CHECK(area->viewport()->rect().contains(QRect(first->mapTo(area->viewport(), QPoint()), first->size())));
	const auto *heading = child<QLabel>(dock, "mutedHeading");
	CHECK(heading->height() >= heading->heightForWidth(heading->width()));

	// With more height it shows more of them.
	const int least = area->height();
	dock.resize(dock.width(), 1400);
	settle();
	CHECK(area->height() > 3 * least);
}

TEST_CASE("the list of muted sources follows the width of the dock")
{
	FakeBackend backend;
	addSources(backend);
	const auto text = [known = localeText()](const char *key) {
		return QLatin1String(key) == QLatin1String("Dock.Muted") ? QString("Muted ").repeated(20) : known(key);
	};
	TapeloopDock dock(backend, text);
	dock.show();
	const int narrow = dock.minimumSizeHint().width();
	backend.muted = {{"a", QString("Mic ").repeated(20).toStdString()}, {"b", "Capture card"}};
	dock.refresh();
	const auto resizeTo = [&](int width, int height) {
		dock.resize(width, height);
		for (int pass = 0; pass < 4; ++pass) {
			QApplication::processEvents();
		}
	};
	const auto *heading = child<QLabel>(dock, "mutedHeading");
	const auto *area = child<QScrollArea>(dock, "mutedSources");
	const auto checkShown = [&] {
		CHECK(heading->height() == heading->heightForWidth(heading->width()));
		CHECK(area->height() == area->widget()->heightForWidth(area->widget()->width()));
	};

	resizeTo(3 * narrow, 1400);
	checkShown();
	const int headingLines = heading->height();
	const int rows = area->height();
	resizeTo(narrow, 1400);
	checkShown();
	CHECK(heading->height() > headingLines);
	CHECK(area->height() > rows);
	// The heading is whole in a low dock too.
	resizeTo(narrow, dock.minimumSizeHint().height());
	CHECK(heading->height() >= heading->heightForWidth(heading->width()));
	CHECK(area->height() >= leaveMutedButton(dock, 0)->height());
	resizeTo(3 * narrow, 1400);
	checkShown();
	CHECK(heading->height() == headingLines);
	CHECK(area->height() == rows);
}

TEST_CASE("the dock says that no replay audio source is chosen")
{
	FakeBackend backend;
	addSources(backend);
	backend.audioChoices = {{"uuid-mic", "Mic/Aux"}};
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *line = child<QLabel>(dock, "noAudioSource");
	CHECK(line->isVisible());
	CHECK(line->text() == localeText()("Dock.Air.NoAudioSource"));

	SECTION("beside why a replay did not go on air")
	{
		auto *status = child<QLabel>(dock, "airStatus");
		backend.refusal = AirRefusal::ChannelBusy;
		dock.refresh();
		CHECK(line->isVisible());
		CHECK(status->text() == localeText()("Dock.Air.ChannelBusy"));
		const QLayout *layout = dock.layout();
		CHECK(layout->indexOf(line) == layout->indexOf(status) + 1);
	}
	SECTION("until one is picked in the on-air settings")
	{
		const auto pick = [&](int index) {
			child<QPushButton>(dock, "airSettings")->click();
			AirSettingsDialog *dialog = airDialog(dock);
			REQUIRE(dialog);
			child<QComboBox>(*dialog, "replayAudioSource")->setCurrentIndex(index);
			dialog->accept();
			QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		};
		pick(1);
		CHECK_FALSE(line->isVisible());
		pick(0);
		CHECK(line->isVisible());
	}
	SECTION("beside a replay that is on air with the audio it has")
	{
		backend.captureReplay();
		dock.refresh();
		child<QPushButton>(dock, "putOnAirWithAudio")->click();
		CHECK(backend.airings == std::vector<std::string>{"on air with audio"});
		CHECK_FALSE(child<QLabel>(dock, "airStatus")->isVisible());
		CHECK(line->isVisible());
		CHECK(line->text() == "No replay audio source is chosen in the on-air settings.");
	}
	SECTION("not when the chosen one is missing")
	{
		backend.current.replayAudio = {"uuid-gone", "Commentary"};
		backend.audioChoices.push_back({"uuid-gone", "Commentary", true});
		dock.refresh();
		CHECK_FALSE(line->isVisible());
	}
	SECTION("not where replays cannot have audio")
	{
		backend.audioSupported = false;
		dock.refresh();
		CHECK_FALSE(line->isVisible());
		backend.current.replayAudio = {"uuid-mic", "Mic/Aux"};
		dock.refresh();
		CHECK_FALSE(line->isVisible());
	}
}

TEST_CASE("the dock says that no audio comes from the replay audio source")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.replayAudio = {"uuid-mic", "Mic/Aux"};
	TapeloopDock dock(backend, localeText());
	dock.show();
	const auto *noSource = child<QLabel>(dock, "noAudioSource");
	const auto *note = child<QWidget>(dock, "noReplayAudio");
	const auto *text = child<QLabel>(dock, "noReplayAudioText");
	CHECK_FALSE(note->isVisible());

	backend.noAudioReceived = true;
	dock.refresh();
	CHECK(note->isVisible());
	CHECK(text->isVisible());
	CHECK(text->text() == "No audio received from Mic/Aux, the replay audio source. This is normal while it is "
			      "stopped, paused or has nothing to play. It may also have no audio, or no longer be "
			      "in OBS.");
	const auto *icon = child<QLabel>(dock, "noReplayAudioIcon");
	CHECK(icon->isVisible());
	CHECK_FALSE(icon->pixmap(Qt::ReturnByValue).isNull());
	CHECK_FALSE(noSource->isVisible());

	SECTION("where it says that none is chosen")
	{
		const QLayout *layout = dock.layout();
		CHECK(layout->indexOf(note) == layout->indexOf(noSource) + 1);
	}
	SECTION("beside its icon, across the dock")
	{
		QApplication::processEvents();
		CHECK(icon->geometry().left() == 0);
		CHECK(text->geometry().left() > icon->geometry().right());
		CHECK(text->geometry().right() == note->rect().right());
	}
	SECTION("until some comes")
	{
		backend.noAudioReceived = false;
		dock.refresh();
		CHECK_FALSE(note->isVisible());
		CHECK(text->text().isEmpty());
		CHECK_FALSE(noSource->isVisible());
	}
	SECTION("under the name the source has now")
	{
		backend.current.replayAudio.name = "Commentary";
		dock.refresh();
		CHECK(text->text().startsWith("No audio received from Commentary, "));
	}
	SECTION("not when none is chosen")
	{
		backend.current.replayAudio = {};
		dock.refresh();
		CHECK_FALSE(note->isVisible());
		CHECK(noSource->isVisible());
	}
	SECTION("not where replays cannot have audio")
	{
		backend.audioSupported = false;
		dock.refresh();
		CHECK_FALSE(note->isVisible());
		CHECK_FALSE(noSource->isVisible());
	}
}

TEST_CASE("the dock shows any name of a replay audio source safely")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.replayAudio = {"uuid-mic", "Mic"};
	TapeloopDock dock(backend, localeText());
	dock.show();
	const int width = dock.minimumSizeHint().width();
	const bool received = GENERATE(false, true);
	CAPTURE(received);
	backend.noAudioReceived = !received;
	backend.audio.notKept = received;
	const auto shown = [&](const std::string &name) {
		backend.current.replayAudio.name = name;
		dock.refresh();
		const auto *text = child<QLabel>(dock, "noReplayAudioText");
		REQUIRE(text->isVisible());
		CHECK(text->textFormat() == Qt::PlainText);
		// The dock hears of the new size of a label inside the note by an event.
		QApplication::processEvents();
		CHECK(dock.minimumSizeHint().width() == width);
		// Without the places a long name can wrap at.
		return text->text().remove(QChar(0x200B));
	};
	const auto saying = [&](const QString &name) {
		return localeText()(received ? "Dock.Air.AudioNotKept" : "Dock.Air.NoAudioReceived").arg(name);
	};
	const QString mark = QString(QChar(tapeloop::ui::kLayoutMark));

	CHECK(shown("<b>Mic</b> %1") == saying("<b>Mic</b> %1"));
	CHECK(shown("Mic\n\xE2\x80\xAExuA") == saying("Mic" + mark + mark + "xuA"));
	CHECK(shown(" ") == saying("Unnamed source"));
	const std::string longest(tapeloop::ui::kLongestName, 'W');
	CHECK(shown(longest) == saying(QString::fromStdString(longest)));
	CHECK(shown(longest + "W") == saying(QString::fromStdString(longest) + QChar(0x2026)));
}

TEST_CASE("the dock shows how much replay audio the buffers hold")
{
	FakeBackend backend;
	addSources(backend);
	backend.current.replayAudio = {"uuid-mic", "Mic/Aux"};
	backend.audio.buffered = 58'340ms;
	backend.audio.bytes = 1'160'000;
	TapeloopDock dock(backend, localeText());
	dock.resize(380, 520);
	dock.show();
	const auto *line = child<QLabel>(dock, "replayAudio");
	CHECK_FALSE(line->isVisible());
	const int width = dock.minimumSizeHint().width();

	backend.isRunning = true;
	dock.refresh();
	CHECK(line->isVisible());
	CHECK(line->text() == "Replay audio: 58.3 s, 1.2 MB");
	CHECK_FALSE(child<QWidget>(dock, "noReplayAudio")->isVisible());
	CHECK(dock.minimumSizeHint().width() == width);

	SECTION("below the sources and the note of one of them")
	{
		const QLayout *layout = dock.layout();
		CHECK(layout->indexOf(line) == layout->indexOf(child<QLabel>(dock, "sourceNote")) + 1);
	}
	SECTION("with each refresh")
	{
		backend.audio.buffered = 0s;
		backend.audio.bytes = 0;
		dock.refresh();
		CHECK(line->text() == "Replay audio: 0.0 s, 0.0 MB");
	}
	SECTION("and that some of it was lost, while it holds that time")
	{
		backend.audio.gaps = true;
		dock.refresh();
		CHECK(line->text() == "Replay audio: 58.3 s, 1.2 MB, with gaps");
		// On more lines, a narrow dock shows all of it.
		CHECK(line->heightForWidth(120) > line->heightForWidth(1000));
		CHECK_FALSE(child<QWidget>(dock, "noReplayAudio")->isVisible());
		CHECK(dock.minimumSizeHint().width() == width);
		backend.audio.gaps = false;
		dock.refresh();
		CHECK(line->text() == "Replay audio: 58.3 s, 1.2 MB");
	}
	SECTION("until they stop")
	{
		backend.isRunning = false;
		dock.refresh();
		CHECK_FALSE(line->isVisible());
	}
	SECTION("not when no source is chosen")
	{
		backend.current.replayAudio = {};
		dock.refresh();
		CHECK_FALSE(line->isVisible());
	}
	SECTION("not where replays cannot have audio")
	{
		backend.audioSupported = false;
		dock.refresh();
		CHECK_FALSE(line->isVisible());
	}
}

TEST_CASE("without a replay audio source the dock has the size it had")
{
	FakeBackend backend;
	addRunningSources(backend, 2);
	backend.isRunning = true;
	backend.audio = {.buffered = 30s, .bytes = 600'000, .gaps = true, .notKept = true};
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *line = child<QLabel>(dock, "replayAudio");
	CHECK_FALSE(line->isVisible());
	CHECK_FALSE(child<QWidget>(dock, "noReplayAudio")->isVisible());
	const QSize size = dock.minimumSizeHint();
	dock.layout()->removeWidget(line);
	CHECK(dock.minimumSizeHint() == size);
}

TEST_CASE("the dock says that the replay audio cannot be kept")
{
	FakeBackend backend;
	addSources(backend);
	backend.isRunning = true;
	backend.current.replayAudio = {"uuid-mic", "Mic/Aux"};
	backend.audio = {.buffered = 58'340ms, .bytes = 1'160'000, .gaps = true};
	TapeloopDock dock(backend, localeText());
	dock.show();
	const auto *note = child<QWidget>(dock, "noReplayAudio");
	const auto *text = child<QLabel>(dock, "noReplayAudioText");
	CHECK_FALSE(note->isVisible());

	backend.audio.notKept = true;
	dock.refresh();
	CHECK(note->isVisible());
	const QString said = "The audio from Mic/Aux, the replay audio source, cannot be kept, so replays are left "
			     "without it. Their video is not affected.";
	CHECK(text->text() == said);
	CHECK(child<QLabel>(dock, "noReplayAudioIcon")->isVisible());
	CHECK(child<QLabel>(dock, "replayAudio")->text() == "Replay audio: 58.3 s, 1.2 MB, with gaps");

	SECTION("not when none is received either")
	{
		backend.noAudioReceived = true;
		dock.refresh();
		CHECK(text->text().startsWith("No audio received from Mic/Aux, "));
		backend.noAudioReceived = false;
		dock.refresh();
		CHECK(text->text() == said);
	}
	SECTION("until some is kept")
	{
		backend.audio.notKept = false;
		dock.refresh();
		CHECK_FALSE(note->isVisible());
		CHECK(text->text().isEmpty());
	}
	SECTION("not when no source is chosen")
	{
		backend.current.replayAudio = {};
		dock.refresh();
		CHECK_FALSE(note->isVisible());
	}
	SECTION("not where replays cannot have audio")
	{
		backend.audioSupported = false;
		dock.refresh();
		CHECK_FALSE(note->isVisible());
	}
}

TEST_CASE("the dock says which intro or outro could not be played")
{
	FakeBackend backend;
	addSources(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *status = child<QLabel>(dock, "airStatus");
	const QString busy = localeText()("Dock.Air.ChannelBusy");
	const QString missing = localeText()("Dock.Air.OutroMissing").arg("outro.mp4");
	const QString intro = localeText()("Dock.Air.IntroUnplayable").arg("<b>intro.mp4");
	const QString outro = localeText()("Dock.Air.OutroUnplayable").arg("outro.mp4");

	backend.introUnplayable = "/videos/<b>intro.mp4";
	dock.refresh();
	CHECK(status->isVisible());
	CHECK(status->text() == intro);

	backend.refusal = AirRefusal::ChannelBusy;
	backend.outroMissing = "/videos/outro.mp4";
	dock.refresh();
	CHECK(status->text() == busy + "\n" + missing + "\n" + intro);

	backend.refusal = AirRefusal::None;
	backend.outroMissing.clear();
	backend.outroUnplayable = "/videos/outro.mp4";
	dock.refresh();
	CHECK(status->text() == intro + "\n" + outro);

	backend.introUnplayable.clear();
	dock.refresh();
	CHECK(status->text() == outro);

	backend.outroUnplayable.clear();
	dock.refresh();
	CHECK_FALSE(status->isVisible());
	CHECK(status->text().isEmpty());
}

namespace {

const std::initializer_list<std::pair<const char *, PlayerControl>> kPlayerButtons{
	{"scrubBackward", PlayerControl::ScrubBackward},
	{"previousFrame", PlayerControl::PreviousFrame},
	{"playPause", PlayerControl::PlayPause},
	{"nextFrame", PlayerControl::NextFrame},
	{"scrubForward", PlayerControl::ScrubForward},
	{"reverse", PlayerControl::Reverse},
	{"slower", PlayerControl::Slower},
	{"normalSpeed", PlayerControl::NormalSpeed},
	{"faster", PlayerControl::Faster},
};

void loadPlayer(FakeBackend &backend)
{
	backend.playerState = {true, false, false, 1000, 0s, 10s};
}

bool isHold(PlayerControl control)
{
	return control == PlayerControl::ScrubBackward || control == PlayerControl::ScrubForward;
}

// Has the dock's running timers end at once: the one that reads the backend, or the one
// waiting for the player's window to stop moving.
void runTimer(TapeloopDock &dock, bool singleShot = false)
{
	for (QTimer *timer : dock.findChildren<QTimer *>(Qt::FindDirectChildrenOnly)) {
		if (timer->isActive() && timer->isSingleShot() == singleShot) {
			const int interval = timer->interval();
			timer->setInterval(0);
			QApplication::processEvents();
			timer->setInterval(interval);
		}
	}
}

void sendKey(QWidget *widget, QEvent::Type type, Qt::Key key)
{
	QKeyEvent event(type, key, Qt::NoModifier);
	QApplication::sendEvent(widget, &event);
}

// The left button and the pointer, as a mouse has them.
void sendMouse(QWidget *widget, QEvent::Type type, QPointF at)
{
	QMouseEvent event(type, at, widget->mapToGlobal(at), type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
			  type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
	QApplication::sendEvent(widget, &event);
}

// The middle of the slider's handle.
QPointF handleOf(const QSlider *slider)
{
	const int length = slider->style()->pixelMetric(QStyle::PM_SliderLength, nullptr, slider);
	const int left = QStyle::sliderPositionFromValue(slider->minimum(), slider->maximum(), slider->value(),
							 slider->width() - length);
	return {left + length / 2.0, slider->height() / 2.0};
}

template<typename Condition> bool eventually(Condition &&condition)
{
	const auto deadline = std::chrono::steady_clock::now() + 5s;
	while (!condition()) {
		if (std::chrono::steady_clock::now() > deadline) {
			return false;
		}
		QCoreApplication::processEvents();
	}
	return true;
}

// Long enough for a seek still waiting to be sent.
void settle()
{
	const auto end = std::chrono::steady_clock::now() + 60ms;
	while (std::chrono::steady_clock::now() < end) {
		QCoreApplication::processEvents();
	}
}

} // namespace

TEST_CASE("each control of the mini player reaches the player")
{
	FakeBackend backend;
	loadPlayer(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	for (const auto &[name, control] : kPlayerButtons) {
		CAPTURE(name);
		backend.controls.clear();
		child<QPushButton>(dock, name)->click();
		// A click on a scrub button is a press and its release.
		if (isHold(control)) {
			CHECK(backend.controls ==
			      std::vector<std::pair<PlayerControl, bool>>{{control, true}, {control, false}});
		} else {
			CHECK(backend.controls == std::vector<std::pair<PlayerControl, bool>>{{control, true}});
		}
	}
}

TEST_CASE("a scrub button of the mini player scrubs for as long as it is held")
{
	FakeBackend backend;
	loadPlayer(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *forward = child<QPushButton>(dock, "scrubForward");
	auto *backward = child<QPushButton>(dock, "scrubBackward");

	sendKey(forward, QEvent::KeyPress, Qt::Key_Space);
	CHECK(backend.controls == std::vector<std::pair<PlayerControl, bool>>{{PlayerControl::ScrubForward, true}});
	sendKey(forward, QEvent::KeyRelease, Qt::Key_Space);
	CHECK(backend.controls == std::vector<std::pair<PlayerControl, bool>>{{PlayerControl::ScrubForward, true},
									      {PlayerControl::ScrubForward, false}});

	SECTION("losing the focus lets go")
	{
		backend.controls.clear();
		sendKey(backward, QEvent::KeyPress, Qt::Key_Space);
		QFocusEvent focusOut(QEvent::FocusOut, Qt::ActiveWindowFocusReason);
		QApplication::sendEvent(backward, &focusOut);
		CHECK(!backward->isDown());
		CHECK(backend.controls ==
		      std::vector<std::pair<PlayerControl, bool>>{{PlayerControl::ScrubBackward, true},
								  {PlayerControl::ScrubBackward, false}});
	}
	SECTION("the player losing its replay lets go")
	{
		backend.controls.clear();
		sendKey(backward, QEvent::KeyPress, Qt::Key_Space);
		backend.playerState = {};
		dock.refresh();
		CHECK(backend.controls ==
		      std::vector<std::pair<PlayerControl, bool>>{{PlayerControl::ScrubBackward, true},
								  {PlayerControl::ScrubBackward, false}});
	}
	SECTION("hiding the dock lets go")
	{
		backend.controls.clear();
		sendKey(backward, QEvent::KeyPress, Qt::Key_Space);
		dock.hide();
		CHECK(backend.controls ==
		      std::vector<std::pair<PlayerControl, bool>>{{PlayerControl::ScrubBackward, true},
								  {PlayerControl::ScrubBackward, false}});
	}
}

TEST_CASE("the mini player lets go only of a scrub it holds")
{
	// The scrub keys may hold a scrub of their own, which the dock must not end.
	FakeBackend backend;
	loadPlayer(backend);
	{
		TapeloopDock dock(backend, localeText());
		dock.show();
		auto *forward = child<QPushButton>(dock, "scrubForward");
		auto *backward = child<QPushButton>(dock, "scrubBackward");
		sendKey(forward, QEvent::KeyPress, Qt::Key_Space);
		sendKey(forward, QEvent::KeyRelease, Qt::Key_Space);
		backend.controls.clear();

		sendKey(backward, QEvent::KeyRelease, Qt::Key_Space);
		QFocusEvent focusOut(QEvent::FocusOut, Qt::ActiveWindowFocusReason);
		QApplication::sendEvent(forward, &focusOut);
		dock.hide();
		dock.show();
		backend.playerState = {};
		dock.refresh();
		CHECK(backend.controls.empty());
	}
	CHECK(backend.controls.empty());
}

TEST_CASE("the mini player's slider seeks and follows the player")
{
	FakeBackend backend;
	loadPlayer(backend);
	backend.playerState.position = 3s;
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *position = child<QSlider>(dock, "position");
	CHECK(position->maximum() == 10000);
	CHECK(position->value() == 3000);
	CHECK(backend.seeks.empty());

	position->setValue(2500);
	// The player is still at 3 s, and the slider stays where it was put until it seeks.
	dock.refresh();
	CHECK(position->value() == 2500);
	backend.playerState.position = 2500ms;
	CHECK(eventually([&] { return !backend.seeks.empty(); }));
	sendKey(position, QEvent::KeyPress, Qt::Key_Right);
	backend.playerState.position = 2600ms;
	CHECK(eventually([&] { return backend.seeks.size() > 1; }));

	// A click on the groove moves by a page.
	const QPointF groove(position->width() - 2, position->height() / 2);
	sendMouse(position, QEvent::MouseButtonPress, groove);
	sendMouse(position, QEvent::MouseButtonRelease, groove);
	CHECK(eventually([&] { return backend.seeks.size() > 2; }));
	settle();
	CHECK(backend.seeks == std::vector<tapeloop::Nanoseconds>{2500ms, 2600ms, 3600ms});

	backend.playerState.position = 7s;
	dock.refresh();
	CHECK(position->value() == 7000);
	settle();
	CHECK(backend.seeks.size() == 3);
}

TEST_CASE("the mini player's slider stays with the mouse that holds it")
{
	FakeBackend backend;
	loadPlayer(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *position = child<QSlider>(dock, "position");
	const auto nextClip = [&] {
		const uint64_t clip = backend.playerState.clip + 1;
		SECTION("the next clip comes at once") {}
		SECTION("the player is empty in between")
		{
			backend.playerState = {};
			dock.refresh();
		}
		backend.playerState = {true, true, true, 1000, 2s, 12s};
		backend.playerState.clip = clip;
		dock.refresh();
	};

	SECTION("while the player plays on")
	{
		sendMouse(position, QEvent::MouseButtonPress, handleOf(position));
		REQUIRE(position->isSliderDown());
		sendMouse(position, QEvent::MouseMove, position->rect().center());
		CHECK(eventually([&] { return !backend.seeks.empty(); }));
		const int dragged = position->value();
		CHECK(dragged > 3000);
		backend.playerState.position = 1s;
		dock.refresh();
		CHECK(position->value() == dragged);
	}
	SECTION("but a drag does not go on into the next clip")
	{
		sendMouse(position, QEvent::MouseButtonPress, handleOf(position));
		const QPointF middle = position->rect().center();
		sendMouse(position, QEvent::MouseMove, middle);
		CHECK(eventually([&] { return !backend.seeks.empty(); }));
		backend.seeks.clear();
		nextClip();
		sendMouse(position, QEvent::MouseMove, middle + QPointF(5, 0));
		settle();
		CHECK(backend.seeks.empty());
		sendMouse(position, QEvent::MouseButtonRelease, middle + QPointF(5, 0));
		settle();
		CHECK(backend.seeks.empty());
		dock.refresh();
		CHECK(position->value() == 2000);

		sendMouse(position, QEvent::MouseButtonPress, handleOf(position));
		sendMouse(position, QEvent::MouseMove, middle);
		CHECK(eventually([&] { return !backend.seeks.empty(); }));
	}
	SECTION("nor does a press held on the groove")
	{
		const QPointF groove(position->width() - 2, position->height() / 2);
		sendMouse(position, QEvent::MouseButtonPress, groove);
		CHECK(eventually([&] { return !backend.seeks.empty(); }));
		backend.seeks.clear();
		backend.playerState = {true, true, true, 1000, 2s, 12s};
		backend.playerState.clip = 1;
		dock.refresh();
		// The slider moves by a page again and again while the button is down.
		CHECK(eventually([&] { return position->value() > 2000; }));
		settle();
		CHECK(backend.seeks.empty());
		sendMouse(position, QEvent::MouseButtonRelease, groove);
	}
	SECTION("until it is hidden, which loses the release")
	{
		sendMouse(position, QEvent::MouseButtonPress, handleOf(position));
		dock.hide();
		backend.playerState.clip = 1;
		dock.show();
		sendKey(position, QEvent::KeyPress, Qt::Key_Right);
		CHECK(eventually([&] { return !backend.seeks.empty(); }));
	}
}

TEST_CASE("a drag of the mini player's slider seeks at most once a frame")
{
	FakeBackend backend;
	loadPlayer(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *position = child<QSlider>(dock, "position");
	position->setSliderDown(true);
	for (int ms = 10; ms <= 3000; ms += 10) {
		position->setSliderPosition(ms);
	}
	CHECK(backend.seeks.empty());

	SECTION("the player follows to the last place")
	{
		CHECK(eventually([&] { return !backend.seeks.empty(); }));
		settle();
		CHECK(backend.seeks == std::vector<tapeloop::Nanoseconds>{3s});
		// Letting go where the player already is asks for nothing more.
		position->setSliderDown(false);
		settle();
		CHECK(backend.seeks.size() == 1);
	}
	SECTION("the player follows a drag that never pauses")
	{
		CHECK(eventually([&] {
			position->setSliderPosition(position->value() == 3000 ? 4000 : 3000);
			return !backend.seeks.empty();
		}));
	}
	SECTION("letting go seeks at once")
	{
		position->setSliderDown(false);
		CHECK(backend.seeks == std::vector<tapeloop::Nanoseconds>{3s});
		settle();
		CHECK(backend.seeks.size() == 1);
	}
	SECTION("a control acts after the seek made before it")
	{
		child<QPushButton>(dock, "nextFrame")->click();
		CHECK(backend.seeks == std::vector<tapeloop::Nanoseconds>{3s});
		CHECK(backend.controls.size() == 1);
		settle();
		CHECK(backend.seeks.size() == 1);
	}
	SECTION("hiding the dock leaves no seek waiting")
	{
		dock.hide();
		CHECK(backend.seeks == std::vector<tapeloop::Nanoseconds>{3s});
		settle();
		CHECK(backend.seeks.size() == 1);
	}
	SECTION("the player losing its replay drops the seek")
	{
		backend.playerState = {};
		dock.refresh();
		settle();
		CHECK(backend.seeks.empty());
	}
	SECTION("another clip in the player drops the seek")
	{
		backend.playerState.clip = 1;
		SECTION("once the dock has read it")
		{
			dock.refresh();
		}
		SECTION("before the dock has read it") {}
		position->setSliderDown(false);
		settle();
		CHECK(backend.seeks.empty());
		// The slider is back with the player, and seeks in the new clip.
		dock.refresh();
		CHECK(position->value() == 0);
		position->setValue(500);
		CHECK(eventually([&] { return !backend.seeks.empty(); }));
		CHECK(backend.seeks == std::vector<tapeloop::Nanoseconds>{500ms});
	}
}

TEST_CASE("the mini player says what its button does and where it stands without a screen")
{
	FakeBackend backend;
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *position = child<QSlider>(dock, "position");
	auto *playPause = child<QPushButton>(dock, "playPause");
	CHECK(position->accessibleDescription().isEmpty());
	CHECK(playPause->accessibleName() == "Play");

	backend.playerState = {true, false, true, 1000, 12'500ms, 60s};
	dock.refresh();
	CHECK(position->accessibleDescription() == "12.5 of 60.0 s");
	CHECK(playPause->accessibleName() == "Pause");

	backend.playerState = {true, false, false, 1000, 13s, 60s};
	dock.refresh();
	CHECK(position->accessibleDescription() == "13.0 of 60.0 s");
	CHECK(playPause->accessibleName() == "Play");
}

TEST_CASE("the mini player sets a name or a description only when it changes")
{
	FakeBackend backend;
	backend.playerState = {true, false, true, 1000, 12'500ms, 60s};
	// Every text is a copy of its own, so one set again shows as other data.
	TapeloopDock dock(backend, [text = localeText()](const char *key) {
		const QString found = text(key);
		return QString(found.constData(), found.size());
	});
	dock.show();
	const QString name = child<QPushButton>(dock, "playPause")->accessibleName();
	const QString description = child<QSlider>(dock, "position")->accessibleDescription();
	REQUIRE(name == "Pause");
	REQUIRE_FALSE(description.isEmpty());

	dock.refresh();
	CHECK(child<QPushButton>(dock, "playPause")->accessibleName().constData() == name.constData());
	CHECK(child<QSlider>(dock, "position")->accessibleDescription().constData() == description.constData());
}

TEST_CASE("the mini player's controls are off while it holds no replay")
{
	FakeBackend backend;
	TapeloopDock dock(backend, localeText());
	dock.show();
	const auto enabled = [&](bool on) {
		bool all = child<QSlider>(dock, "position")->isEnabled() == on;
		for (const auto &[name, control] : kPlayerButtons) {
			all = all && child<QPushButton>(dock, name)->isEnabled() == on;
		}
		return all;
	};
	CHECK(enabled(false));
	CHECK(child<QLabel>(dock, "playerState")->text() == "No replay to play");

	backend.playerState = {true, true, true, -2000, 1500ms, 4s};
	dock.refresh();
	CHECK(enabled(true));
	CHECK(child<QPushButton>(dock, "playPause")->text() == "Pause");
	CHECK(child<QLabel>(dock, "playerState")->text() == "On air, playing at 2x reverse, 1.5 / 4.0 s");

	backend.playerState = {true, false, false, 500, 0s, 4s};
	dock.refresh();
	CHECK(child<QPushButton>(dock, "playPause")->text() == "Play");
	CHECK(child<QLabel>(dock, "playerState")->text() == "Cued, paused at 0.5x, 0.0 / 4.0 s");
}

TEST_CASE("the mini player is built where the settings place it, with what they show")
{
	FakeBackend backend;
	loadPlayer(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *slot = child<QWidget>(dock, "playerSlot");
	for (const int place : {0, 1, 0}) {
		for (const int shows : {0, 1, 2, 0}) {
			CAPTURE(place, shows);
			child<QComboBox>(dock, "playerPlace")->setCurrentIndex(place);
			child<QComboBox>(dock, "playerShows")->setCurrentIndex(shows);
			auto *window = dock.findChild<QWidget *>("playerWindow");
			QWidget *holder = place == 1 ? window : slot;
			REQUIRE(holder);
			CHECK(holder->isVisible());
			CHECK(child<QPushButton>(dock, "showPlayer")->isVisible() == (place == 1));
			if (place == 0 && window) {
				CHECK(!window->isVisible());
			}
			CHECK(slot->isVisible() == (place == 0));
			CHECK(static_cast<bool>(holder->findChild<QWidget *>("pictureFrame")) == (shows != 1));
			CHECK(static_cast<bool>(holder->findChild<QWidget *>("picture")) == (shows != 1));
			CHECK(static_cast<bool>(holder->findChild<QWidget *>("playerControls")) == (shows != 2));
			// One player at a time.
			CHECK(dock.findChildren<QSlider *>("position").size() == (shows != 2 ? 1 : 0));
		}
	}
	CHECK(backend.current.playerPlace == PlayerPlace::Dock);
	CHECK(backend.current.playerShows == PlayerShows::Both);
}

TEST_CASE("the mini player's settings come back as they were saved")
{
	FakeBackend backend;
	SECTION("older saves have the player in the dock with controls and picture")
	{
		TapeloopDock dock(backend, localeText());
		dock.show();
		CHECK(child<QComboBox>(dock, "playerPlace")->currentIndex() == 0);
		CHECK(child<QComboBox>(dock, "playerShows")->currentIndex() == 0);
		CHECK(child<QWidget>(dock, "playerSlot")->findChild<QWidget *>("pictureFrame"));
		CHECK(child<QWidget>(dock, "playerSlot")->findChild<QWidget *>("playerControls"));
	}
	SECTION("a choice made in one dock is what the next one starts with")
	{
		{
			TapeloopDock dock(backend, localeText());
			child<QComboBox>(dock, "playerPlace")->setCurrentIndex(1);
			child<QComboBox>(dock, "playerShows")->setCurrentIndex(2);
		}
		CHECK(backend.current.playerPlace == PlayerPlace::Window);
		CHECK(backend.current.playerShows == PlayerShows::Picture);
		TapeloopDock dock(backend, localeText());
		dock.show();
		CHECK(child<QComboBox>(dock, "playerPlace")->currentIndex() == 1);
		CHECK(child<QComboBox>(dock, "playerShows")->currentIndex() == 2);
		auto *window = child<QWidget>(dock, "playerWindow");
		CHECK(window->isVisible());
		CHECK(window->findChild<QWidget *>("picture"));
		CHECK(!window->findChild<QWidget *>("playerControls"));
	}
}

TEST_CASE("the mini player's window hides when closed and comes back from the dock")
{
	FakeBackend backend;
	loadPlayer(backend);
	backend.current.playerPlace = PlayerPlace::Window;
	TapeloopDock dock(backend, localeText());
	dock.show();
	auto *window = child<QWidget>(dock, "playerWindow");
	CHECK(window->isWindow());
	CHECK(window->windowFlags().testFlag(Qt::Tool));
	CHECK(!window->isModal());
	CHECK(window->isVisible());
	auto *slider = child<QSlider>(*window, "position");

	window->move(40, 30);
	window->resize(400, 300);
	const int before = backend.settingsChanges;
	CHECK(window->close());
	CHECK(!window->isVisible());
	// Closing keeps where it stood.
	CHECK(backend.settingsChanges == before + 1);
	CHECK(!backend.current.playerGeometry.empty());
	dock.refresh();
	CHECK(!window->isVisible());

	child<QPushButton>(dock, "showPlayer")->click();
	CHECK(window->isVisible());
	CHECK(child<QSlider>(*window, "position") == slider);

	SECTION("the next dock opens the window where it was")
	{
		const QSize size = window->size();
		TapeloopDock next(backend, localeText());
		next.show();
		CHECK(child<QWidget>(next, "playerWindow")->size() == size);
	}
}

TEST_CASE("the mini player's window takes the place each scene collection keeps")
{
	FakeBackend backend;
	loadPlayer(backend);
	backend.current.playerPlace = PlayerPlace::Window;
	TapeloopDock dock(backend, localeText());
	dock.show();
	QWidget *window = dock.playerWindow();
	REQUIRE(window);
	window->resize(700, 500);
	const QSize firstSize = window->size();
	const std::string first = window->saveGeometry().toBase64().toStdString();
	window->resize(600, 400);
	const QSize secondSize = window->size();
	const std::string second = window->saveGeometry().toBase64().toStdString();
	REQUIRE(firstSize != secondSize);

	// Another collection's settings put the window where that collection kept it.
	backend.current.playerGeometry = first;
	++backend.collections;
	dock.refresh();
	window = dock.playerWindow();
	REQUIRE(window);
	CHECK(window->size() == firstSize);
	CHECK(backend.current.playerGeometry == first);

	// Closed while the next collection loads, or before the dock has seen it, the window
	// does not write the place it had over the one that collection kept.
	const bool loaded = GENERATE(false, true);
	CAPTURE(loaded);
	backend.current.playerGeometry = second;
	if (loaded) {
		++backend.collections;
	}
	CHECK(window->close());
	CHECK(backend.current.playerGeometry == second);
	if (!loaded) {
		++backend.collections;
	}
	dock.refresh();
	window = dock.playerWindow();
	REQUIRE(window);
	CHECK(window->isVisible());
	CHECK(window->size() == secondSize);
	CHECK(window->close());

	// Settings that show something else do not open the window the user closed.
	backend.current.playerShows = PlayerShows::Picture;
	dock.refresh();
	CHECK_FALSE(window->isVisible());
	CHECK(window->findChild<QWidget *>("picture"));
	CHECK_FALSE(window->findChild<QSlider *>("position"));
	child<QPushButton>(dock, "showPlayer")->click();
	CHECK(window->isVisible());
}

TEST_CASE("the mini player's window opens with the main window while the dock is closed")
{
	FakeBackend backend;
	loadPlayer(backend);
	backend.current.playerPlace = PlayerPlace::Window;
	QWidget mainWindow;
	TapeloopDock dock(backend, localeText(), &mainWindow);
	CHECK_FALSE(dock.playerWindow());

	mainWindow.show();
	QApplication::processEvents();
	CHECK_FALSE(dock.isVisible());
	QWidget *window = dock.playerWindow();
	REQUIRE(window);
	CHECK(window->isVisible());
	CHECK(window->parentWidget() == &mainWindow);
	CHECK(window->findChild<QSlider *>("position"));

	// Put back in the dock, it closes, and waits for the dock to show.
	backend.current.playerPlace = PlayerPlace::Dock;
	dock.refresh();
	CHECK_FALSE(window->isVisible());
	CHECK_FALSE(child<QWidget>(dock, "playerSlot")->findChild<QSlider *>("position"));
}

TEST_CASE("a scene collection opens the mini player's window while the dock is closed")
{
	FakeBackend backend;
	loadPlayer(backend);
	BufferSettings inDock;
	BufferSettings inWindow;
	inWindow.playerPlace = PlayerPlace::Window;
	QWidget mainWindow;
	TapeloopDock dock(backend, localeText(), &mainWindow);
	const auto open = [&](const BufferSettings &settings) {
		backend.current = settings;
		++backend.collections;
		runTimer(dock);
	};
	const auto windowOpen = [&] {
		return dock.playerWindow() && dock.playerWindow()->isVisible();
	};

	SECTION("from a collection with the player in the dock")
	{
		backend.current = inDock;
		mainWindow.show();
		QApplication::processEvents();
		CHECK_FALSE(windowOpen());
		open(inWindow);
		REQUIRE(windowOpen());
		CHECK(dock.playerWindow()->findChild<QSlider *>("position"));
	}
	SECTION("again after one with the player in the dock")
	{
		backend.current = inWindow;
		mainWindow.show();
		QApplication::processEvents();
		REQUIRE(windowOpen());
		open(inDock);
		CHECK_FALSE(windowOpen());
		runTimer(dock);
		CHECK_FALSE(windowOpen());
		open(inWindow);
		CHECK(windowOpen());
	}
	SECTION("closed by the user, only with the next collection, even with the same settings")
	{
		// OBS opens the first collection before its main window shows.
		backend.current = inWindow;
		++backend.collections;
		mainWindow.show();
		QApplication::processEvents();
		REQUIRE(windowOpen());
		CHECK(dock.playerWindow()->close());
		runTimer(dock);
		runTimer(dock);
		CHECK_FALSE(windowOpen());
		open(backend.current);
		REQUIRE(windowOpen());
		CHECK(dock.playerWindow()->close());
		runTimer(dock);
		CHECK_FALSE(windowOpen());
	}
	SECTION("with the dock open too")
	{
		backend.current = inWindow;
		mainWindow.show();
		dock.show();
		QApplication::processEvents();
		REQUIRE(windowOpen());
		CHECK(dock.playerWindow()->close());
		runTimer(dock);
		CHECK_FALSE(windowOpen());
		open(inWindow);
		CHECK(windowOpen());
		open(inDock);
		CHECK_FALSE(windowOpen());
		CHECK(child<QWidget>(dock, "playerSlot")->findChild<QSlider *>("position"));
		dock.hide();
	}
	SECTION("without taking the keyboard, unlike the button")
	{
		backend.current = inDock;
		mainWindow.show();
		QApplication::processEvents();
		open(inWindow);
		REQUIRE(windowOpen());
		// The offscreen platform activates it all the same.
		CHECK(dock.playerWindow()->testAttribute(Qt::WA_ShowWithoutActivating));
		mainWindow.activateWindow();
		QApplication::processEvents();
		REQUIRE_FALSE(dock.playerWindow()->isActiveWindow());
		child<QPushButton>(dock, "showPlayer")->click();
		QApplication::processEvents();
		CHECK(dock.playerWindow()->isActiveWindow());
	}
	SECTION("while OBS is in the tray, once its main window is back")
	{
		backend.current = inWindow;
		mainWindow.show();
		QApplication::processEvents();
		REQUIRE(windowOpen());
		const QPointer<QWidget> last = dock.playerWindow();
		mainWindow.hide();
		open(inWindow);
		REQUIRE(last);
		CHECK(windowOpen());

		// Closed, there is nothing to read the settings for until then.
		CHECK(last->close());
		const int reads = backend.settingsReads;
		runTimer(dock);
		CHECK(backend.settingsReads == reads);
		mainWindow.show();
		QApplication::processEvents();
		CHECK(windowOpen());
		CHECK_FALSE(last);

		mainWindow.hide();
		open(inDock);
		CHECK_FALSE(windowOpen());
	}
	SECTION("not before the main window shows")
	{
		open(inWindow);
		CHECK_FALSE(windowOpen());
		open(inWindow);
		CHECK_FALSE(windowOpen());
		mainWindow.show();
		QApplication::processEvents();
		CHECK(windowOpen());
	}
	SECTION("not once the main window is gone")
	{
		backend.current = inDock;
		mainWindow.show();
		QApplication::processEvents();
		mainWindow.hide();
		open(inWindow);
		CHECK_FALSE(windowOpen());
	}
	CHECK_FALSE(dock.isVisible());
}

TEST_CASE("the place of the mini player's window stays in its own scene collection")
{
	FakeBackend backend;
	loadPlayer(backend);
	backend.current.playerPlace = PlayerPlace::Window;
	QWidget mainWindow;
	TapeloopDock dock(backend, localeText(), &mainWindow);
	mainWindow.show();
	QApplication::processEvents();
	REQUIRE(dock.playerWindow());
	const QSize usual = dock.playerWindow()->size();
	const QSize moved(usual.width() + 120, usual.height() + 90);

	// Moved, and another collection opens before the place is kept. That one never kept
	// a place either, so the settings do not tell the two apart.
	dock.playerWindow()->resize(moved);
	++backend.collections;
	SECTION("the move ends before the dock sees the collection")
	{
		runTimer(dock, true);
		CHECK(backend.settingsChanges == 0);
	}
	SECTION("the user closes the window before the dock sees the collection")
	{
		CHECK(dock.playerWindow()->close());
		CHECK(backend.settingsChanges == 0);
	}
	SECTION("the dock sees the collection first") {}
	runTimer(dock);
	REQUIRE(dock.playerWindow());
	CHECK(dock.playerWindow()->isVisible());
	CHECK(dock.playerWindow()->size() == usual);
	CHECK(dock.playerWindow()->close());
	CHECK(backend.current.playerGeometry != "");

	// The first collection comes back with a place of its own, and keeps it.
	QWidget elsewhere;
	elsewhere.resize(moved);
	const std::string kept = elsewhere.saveGeometry().toBase64().toStdString();
	backend.current.playerGeometry = kept;
	++backend.collections;
	runTimer(dock);
	REQUIRE(dock.playerWindow());
	CHECK(dock.playerWindow()->isVisible());
	CHECK(dock.playerWindow()->size() == moved);
	CHECK(backend.current.playerGeometry == kept);
}

TEST_CASE("every control of the mini player can be reached with the keyboard in order")
{
	FakeBackend backend;
	loadPlayer(backend);
	TapeloopDock dock(backend, localeText());
	dock.show();
	// What Tab reaches next, past the widgets it skips.
	const auto nextOnTab = [](QWidget *widget) {
		do {
			widget = widget->nextInFocusChain();
		} while ((widget->focusPolicy() & Qt::TabFocus) == 0 || !widget->isVisible());
		return widget;
	};
	QWidget *widget = child<QSlider>(dock, "position");
	CHECK((widget->focusPolicy() & Qt::TabFocus) != 0);
	CHECK(!widget->accessibleName().isEmpty());
	for (const char *name : {"scrubBackward", "previousFrame", "playPause", "nextFrame", "scrubForward", "reverse",
				 "slower", "normalSpeed", "faster"}) {
		CAPTURE(name);
		widget = nextOnTab(widget);
		CHECK(widget->objectName() == name);
		CHECK(!widget->accessibleName().isEmpty());
	}
}
