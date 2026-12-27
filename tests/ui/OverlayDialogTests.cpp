// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "FakeBackend.hpp"
#include "LocaleText.hpp"

#include "ui/OverlayDialog.hpp"
#include "ui/TapeloopDock.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QBoxLayout>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QKeyEvent>
#include <QLabel>
#include <QList>
#include <QListWidget>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QTableWidget>
#include <QTest>
#include <QWheelEvent>

#include <chrono>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::CanvasSize;
using tapeloop::OverlayMode;
using tapeloop::OverlayPreset;
using tapeloop::OverlayScene;
using tapeloop::test::FakeBackend;
using tapeloop::test::localeText;
using tapeloop::ui::DockSource;
using tapeloop::ui::OverlayDialog;
using tapeloop::ui::OverlaySource;
using tapeloop::ui::SourceState;
using tapeloop::ui::TapeloopDock;

namespace {

template<typename Widget> Widget *child(const QWidget &parent, const char *name)
{
	auto *widget = parent.findChild<Widget *>(name);
	REQUIRE(widget);
	return widget;
}

// Score at the bottom, then Logo, then Clock on top, all three sources OBS has.
void addOverlays(FakeBackend &backend)
{
	backend.overlayList = {{"uuid-clock", "Clock", false, 300, 100},
			       {"uuid-logo", "Logo", false, 400, 200},
			       {"uuid-score", "Score", false, 800, 120}};
	backend.current.overlays.items.clear();
	for (auto it = backend.overlayList.rbegin(); it != backend.overlayList.rend(); ++it) {
		backend.current.overlays.items.push_back(
			tapeloop::newOverlay(it->uuid, it->name, it->width, it->height, backend.canvasSize));
	}
}

QStringList rows(const QListWidget &list)
{
	QStringList names;
	for (int row = 0; row < list.count(); ++row) {
		names.append(list.item(row)->text());
	}
	return names;
}

void press(QWidget *widget, int key, Qt::KeyboardModifiers modifiers = Qt::NoModifier, const QString &text = {})
{
	QKeyEvent event(QEvent::KeyPress, key, modifiers, text);
	QApplication::sendEvent(widget, &event);
}

void turnWheel(QWidget *widget, int delta)
{
	const QPointF at = widget->rect().center();
	QWheelEvent wheel(at, widget->mapToGlobal(at), QPoint(), QPoint(0, delta), Qt::NoButton, Qt::NoModifier,
			  Qt::NoScrollPhase, false);
	QApplication::sendEvent(widget, &wheel);
}

QPushButton *dialogButton(const QWidget &dialog, QDialogButtonBox::StandardButton which)
{
	QPushButton *button = child<QDialogButtonBox>(dialog, "overlayButtons")->button(which);
	REQUIRE(button);
	return button;
}

bool holds(QLayout &layout, const QWidget *widget)
{
	for (int index = 0; index < layout.count(); ++index) {
		QLayoutItem *item = layout.itemAt(index);
		if (item->widget() == widget || (item->layout() && holds(*item->layout(), widget))) {
			return true;
		}
	}
	return false;
}

// The widgets right inside `parent` that its layout does not place, which show over the others.
QStringList loose(const QWidget &parent)
{
	REQUIRE(parent.layout());
	QStringList names;
	for (const QWidget *widget : parent.findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly)) {
		if (!widget->isWindow() && !holds(*parent.layout(), widget)) {
			names.append(widget->metaObject()->className() + QString(" ") + widget->objectName());
		}
	}
	return names;
}

OverlayDialog *openOverlays(TapeloopDock &dock)
{
	child<QPushButton>(dock, "overlaySettings")->click();
	// The dialog has no Q_OBJECT, so it is found as a QDialog.
	auto *dialog = static_cast<OverlayDialog *>(dock.findChild<QDialog *>("overlayDialog"));
	REQUIRE(dialog);
	return dialog;
}

QDialog *openPicker(const QWidget &dialog)
{
	child<QPushButton>(dialog, "addOverlay")->click();
	return child<QDialog>(dialog, "overlayPicker");
}

// Picks a row of the picker and closes it, which deletes it at once rather than later.
void pick(QDialog *picker, int row)
{
	child<QListWidget>(*picker, "overlayChoices")->setCurrentRow(row);
	picker->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok)->click();
	delete picker;
}

} // namespace

TEST_CASE("the overlay dialog lists the overlays topmost first")
{
	FakeBackend backend;
	addOverlays(backend);
	backend.current.overlays.items[1].visible = false;
	OverlayDialog dialog(backend, localeText());

	auto *list = child<QListWidget>(dialog, "overlays");
	CHECK(rows(*list) == QStringList{"Clock", "Logo", "Score"});
	CHECK(list->item(0)->checkState() == Qt::Checked);
	CHECK(list->item(1)->checkState() == Qt::Unchecked);
	// The newest overlay is the one shown in the fields.
	CHECK(list->currentRow() == 0);
	CHECK(child<QSpinBox>(dialog, "overlayWidth")->value() == 300);
	CHECK_FALSE(child<QPushButton>(dialog, "moveOverlayUp")->isEnabled());
	CHECK(child<QPushButton>(dialog, "moveOverlayDown")->isEnabled());
}

TEST_CASE("the overlay dialog marks an overlay whose source is gone")
{
	FakeBackend backend;
	addOverlays(backend);
	backend.overlayList.erase(backend.overlayList.begin());
	OverlayDialog dialog(backend, localeText());

	auto *list = child<QListWidget>(dialog, "overlays");
	CHECK(rows(*list) == QStringList{"Clock (not found)", "Logo", "Score"});
	auto *properties = child<QPushButton>(dialog, "overlayProperties");
	CHECK_FALSE(properties->isEnabled());

	list->setCurrentRow(1);
	CHECK(properties->isEnabled());
	properties->click();
	CHECK(backend.propertiesOpened == std::vector<std::string>{"uuid-logo"});
}

TEST_CASE("the overlay dialog tells an overlay with a replay view in it from one that is gone")
{
	FakeBackend backend;
	addOverlays(backend);
	backend.overlayList[1].hasReplayView = true;
	backend.overlayList.erase(backend.overlayList.begin());
	const bool visible = GENERATE(true, false);
	backend.current.overlays.items[1].visible = visible;
	OverlayDialog dialog(backend, localeText());

	auto *list = child<QListWidget>(dialog, "overlays");
	CHECK(rows(*list) == QStringList{"Clock (not found)", "Logo (has a Replay View)", "Score"});
	CHECK(list->item(1)->checkState() == (visible ? Qt::Checked : Qt::Unchecked));
	// The row says why, and says it to a screen reader too.
	CHECK(list->item(1)->toolTip().contains("Tapeloop Replay View"));
	CHECK(list->item(1)->data(Qt::AccessibleDescriptionRole).toString() == list->item(1)->toolTip());
	CHECK(list->item(0)->toolTip().isEmpty());
	CHECK(list->item(2)->toolTip().isEmpty());

	// The source is there, so its properties open as any other's.
	auto *properties = child<QPushButton>(dialog, "overlayProperties");
	CHECK_FALSE(properties->isEnabled());
	list->setCurrentRow(1);
	CHECK(properties->isEnabled());
	properties->click();
	CHECK(backend.propertiesOpened == std::vector<std::string>{"uuid-logo"});
}

TEST_CASE("the overlay dialog writes its copy only on OK or Apply")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	dialog.show();
	QPushButton *apply = dialogButton(dialog, QDialogButtonBox::Apply);
	CHECK_FALSE(apply->isEnabled());

	auto *opacity = child<QSpinBox>(dialog, "opacity");
	opacity->setValue(50);
	CHECK(child<QSlider>(dialog, "opacitySlider")->value() == 50);
	CHECK(dialog.editing().items().back().opacity == 50);
	CHECK(backend.settingsChanges == 0);
	CHECK(apply->isEnabled());

	apply->click();
	CHECK(backend.settingsChanges == 1);
	CHECK(backend.current.overlays.items.back().opacity == 50);
	CHECK_FALSE(apply->isEnabled());
	CHECK(dialog.isVisible());

	child<QSlider>(dialog, "opacitySlider")->setValue(20);
	CHECK(opacity->value() == 20);
	dialogButton(dialog, QDialogButtonBox::Cancel)->click();
	CHECK(backend.settingsChanges == 1);
	CHECK(backend.current.overlays.items.back().opacity == 50);
	CHECK_FALSE(dialog.isVisible());
}

TEST_CASE("OK writes the overlay dialog's copy once, and nothing when it is unchanged")
{
	FakeBackend backend;
	addOverlays(backend);
	{
		OverlayDialog dialog(backend, localeText());
		dialogButton(dialog, QDialogButtonBox::Ok)->click();
		CHECK(backend.settingsChanges == 0);
		CHECK(dialog.result() == QDialog::Accepted);
	}
	{
		OverlayDialog dialog(backend, localeText());
		child<QSpinBox>(dialog, "overlayX")->setValue(10);
		child<QSpinBox>(dialog, "overlayY")->setValue(20);
		dialogButton(dialog, QDialogButtonBox::Ok)->click();
		CHECK(backend.settingsChanges == 1);
		const tapeloop::OverlayBox box =
			tapeloop::boxOf(backend.current.overlays.items.back(), backend.current.overlays.canvas);
		CHECK(box.left == 10);
		CHECK(box.top == 20);
	}
}

TEST_CASE("overlays made on another canvas are shown on this one without a change to write")
{
	FakeBackend backend;
	backend.current.overlays.canvas = {1280, 720};
	backend.current.overlays.items = {tapeloop::newOverlay("uuid-logo", "Logo", 400, 200, {1280, 720})};
	backend.overlayList = {{"uuid-logo", "Logo", false, 400, 200}};
	OverlayDialog dialog(backend, localeText());

	CHECK(child<QSpinBox>(dialog, "overlayWidth")->value() == 600);
	CHECK(child<QSpinBox>(dialog, "overlayHeight")->value() == 300);
	CHECK_FALSE(dialogButton(dialog, QDialogButtonBox::Apply)->isEnabled());
	dialogButton(dialog, QDialogButtonBox::Ok)->click();
	CHECK(backend.settingsChanges == 0);
}

TEST_CASE("overlays opened under another scene collection are dropped")
{
	FakeBackend backend;
	addOverlays(backend);
	SECTION("on Apply, which closes the dialog")
	{
		OverlayDialog dialog(backend, localeText());
		dialog.show();
		child<QSpinBox>(dialog, "opacity")->setValue(50);
		backend.current.overlays.items.pop_back();
		++backend.collection;
		dialogButton(dialog, QDialogButtonBox::Apply)->click();
		CHECK(backend.settingsChanges == 0);
		CHECK(backend.current.overlays.items.size() == 2);
		CHECK_FALSE(dialog.isVisible());
		CHECK(dialog.result() == QDialog::Rejected);
	}
	SECTION("on OK")
	{
		OverlayDialog dialog(backend, localeText());
		child<QSpinBox>(dialog, "opacity")->setValue(50);
		backend.current.overlays.items.pop_back();
		++backend.collection;
		dialogButton(dialog, QDialogButtonBox::Ok)->click();
		CHECK(backend.settingsChanges == 0);
		CHECK(backend.current.overlays.items.size() == 2);
	}
}

TEST_CASE("edits are dropped under another scene collection with the same overlays")
{
	FakeBackend backend;
	backend.current.showAdvanced = true;
	backend.overlayList = {{"uuid-logo", "Logo", false, 400, 200}};
	backend.sceneList = {{"uuid-replays", "Replays"}};
	OverlayDialog dialog(backend, localeText());
	dialog.show();
	SECTION("an overlay added")
	{
		pick(openPicker(dialog), 0);
		REQUIRE(dialog.editing().items().size() == 1);
	}
	SECTION("a replay scene picked")
	{
		auto *scene = child<QComboBox>(dialog, "replayScene");
		scene->setCurrentIndex(scene->findData(QString("uuid-replays")));
		REQUIRE(dialog.editing().settings().mode == OverlayMode::Scene);
	}

	// Two collections without overlays, or one and its duplicate, have the same ones.
	backend.current = tapeloop::BufferSettings{};
	backend.current.length = 77s;
	++backend.collection;
	dialogButton(dialog, QDialogButtonBox::Apply)->click();
	CHECK(backend.settingsChanges == 0);
	CHECK(backend.current.overlays == tapeloop::OverlaySettings{});
	CHECK_FALSE(dialog.isVisible());
	CHECK(dialog.result() == QDialog::Rejected);
}

TEST_CASE("the overlay dialog writes the rest of the settings as they are now")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	child<QSpinBox>(dialog, "opacity")->setValue(50);

	backend.current.length = 77s;
	dialogButton(dialog, QDialogButtonBox::Ok)->click();
	CHECK(backend.settingsChanges == 1);
	CHECK(backend.current.length == 77s);
	CHECK(backend.current.overlays.items.back().opacity == 50);
}

TEST_CASE("the overlay list works from the keyboard")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	auto *list = child<QListWidget>(dialog, "overlays");
	REQUIRE(list->currentRow() == 0);

	press(list, Qt::Key_Space, Qt::NoModifier, " ");
	CHECK(list->item(0)->checkState() == Qt::Unchecked);
	CHECK_FALSE(dialog.editing().items()[2].visible);
	press(list, Qt::Key_Space, Qt::NoModifier, " ");
	CHECK(dialog.editing().items()[2].visible);

	press(list, Qt::Key_Down, Qt::AltModifier);
	CHECK(rows(*list) == QStringList{"Logo", "Clock", "Score"});
	CHECK(list->currentRow() == 1);
	press(list, Qt::Key_Down, Qt::AltModifier | Qt::KeypadModifier);
	CHECK(rows(*list) == QStringList{"Logo", "Score", "Clock"});
	press(list, Qt::Key_Down, Qt::AltModifier);
	CHECK(rows(*list) == QStringList{"Logo", "Score", "Clock"});
	press(list, Qt::Key_Up, Qt::AltModifier);
	CHECK(rows(*list) == QStringList{"Logo", "Clock", "Score"});
	CHECK(list->currentRow() == 1);
	CHECK(dialog.editing().items()[1].uuid == "uuid-clock");

	press(list, Qt::Key_Delete);
	CHECK(rows(*list) == QStringList{"Logo", "Score"});
	// The row below takes the place of the one removed.
	CHECK(list->currentRow() == 1);
	press(list, Qt::Key_Delete);
	CHECK(rows(*list) == QStringList{"Logo"});
	CHECK(list->currentRow() == 0);
	press(list, Qt::Key_Delete);
	CHECK(list->count() == 0);
	CHECK_FALSE(child<QWidget>(dialog, "overlayFields")->isEnabled());
	CHECK_FALSE(child<QPushButton>(dialog, "removeOverlay")->isEnabled());
	press(list, Qt::Key_Delete);

	CHECK(backend.settingsChanges == 0);
}

TEST_CASE("the overlay buttons move and remove the selected overlay")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	auto *list = child<QListWidget>(dialog, "overlays");
	list->setCurrentRow(2);

	child<QPushButton>(dialog, "moveOverlayUp")->click();
	CHECK(rows(*list) == QStringList{"Clock", "Score", "Logo"});
	CHECK(list->currentRow() == 1);
	child<QPushButton>(dialog, "moveOverlayDown")->click();
	CHECK(rows(*list) == QStringList{"Clock", "Logo", "Score"});
	CHECK(list->currentRow() == 2);
	CHECK_FALSE(child<QPushButton>(dialog, "moveOverlayDown")->isEnabled());
	child<QPushButton>(dialog, "removeOverlay")->click();
	CHECK(rows(*list) == QStringList{"Clock", "Logo"});
	// At the bottom, the row above takes the selection.
	CHECK(list->currentRow() == 1);
}

TEST_CASE("the overlay picker adds a source or scene on top")
{
	FakeBackend backend;
	addOverlays(backend);
	backend.overlayList.push_back({"uuid-intro", "Intro", true, 0, 0});
	OverlayDialog dialog(backend, localeText());

	QDialog *picker = openPicker(dialog);
	auto *choices = child<QListWidget>(*picker, "overlayChoices");
	// Sources already shown can be added again, at another place or size.
	CHECK(rows(*choices) == QStringList{"Clock", "Logo", "Score", "Intro (scene)"});
	CHECK_FALSE(child<QLabel>(*picker, "overlayChoicesEmpty")->isVisibleTo(picker));
	pick(picker, 1);

	auto *list = child<QListWidget>(dialog, "overlays");
	CHECK(rows(*list) == QStringList{"Logo", "Clock", "Logo", "Score"});
	CHECK(list->currentRow() == 0);
	CHECK(child<QSpinBox>(dialog, "overlayWidth")->value() == 400);
	CHECK(child<QSpinBox>(dialog, "overlayHeight")->value() == 200);

	pick(openPicker(dialog), 3);
	CHECK(rows(*list) == QStringList{"Intro", "Logo", "Clock", "Logo", "Score"});
	// A scene with no size yet starts at a quarter of the canvas.
	CHECK(child<QSpinBox>(dialog, "overlayWidth")->value() == 480);
	CHECK(backend.settingsChanges == 0);
}

TEST_CASE("the overlay picker leaves out the scene replays go on air in")
{
	FakeBackend backend;
	backend.overlayList = {{"uuid-logo", "Logo", false, 400, 200},
			       {"uuid-replays", "Replays", true, 0, 0},
			       {"uuid-intro", "Intro", true, 0, 0}};
	backend.sceneList = {{"uuid-replays", "Replays"}, {"uuid-intro", "Intro"}};
	backend.current.overlays.mode = OverlayMode::Scene;
	backend.current.overlays.scene = {"uuid-replays", "Replays"};
	OverlayDialog dialog(backend, localeText());

	QDialog *picker = openPicker(dialog);
	CHECK(rows(*child<QListWidget>(*picker, "overlayChoices")) == QStringList{"Logo", "Intro (scene)"});
	delete picker;

	SECTION("and offers it once replays go on air with the overlays")
	{
		backend.current.showAdvanced = true;
		OverlayDialog advanced(backend, localeText());
		auto *scene = child<QComboBox>(advanced, "replayScene");
		scene->setCurrentIndex(0);
		picker = openPicker(advanced);
		CHECK(rows(*child<QListWidget>(*picker, "overlayChoices")) ==
		      QStringList{"Logo", "Replays (scene)", "Intro (scene)"});
	}
}

TEST_CASE("the overlay picker leaves out what has a replay view in it")
{
	FakeBackend backend;
	addOverlays(backend);
	backend.overlayList.insert(backend.overlayList.begin(), {"uuid-board", "Board", true, 0, 0, true});
	OverlayDialog dialog(backend, localeText());

	QDialog *picker = openPicker(dialog);
	CHECK(rows(*child<QListWidget>(*picker, "overlayChoices")) == QStringList{"Clock", "Logo", "Score"});
	// A row picked is the source it names.
	pick(picker, 2);
	CHECK(rows(*child<QListWidget>(dialog, "overlays")) == QStringList{"Score", "Clock", "Logo", "Score"});

	backend.overlayList.erase(backend.overlayList.begin() + 1, backend.overlayList.end());
	picker = openPicker(dialog);
	CHECK(child<QListWidget>(*picker, "overlayChoices")->count() == 0);
	CHECK(child<QLabel>(*picker, "overlayChoicesEmpty")->isVisibleTo(picker));
	CHECK_FALSE(picker->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok)->isEnabled());
}

TEST_CASE("the overlay picker says when there is nothing to add")
{
	FakeBackend backend;
	OverlayDialog dialog(backend, localeText());
	QDialog *picker = openPicker(dialog);

	CHECK(child<QListWidget>(*picker, "overlayChoices")->count() == 0);
	CHECK(child<QLabel>(*picker, "overlayChoicesEmpty")->isVisibleTo(picker));
	CHECK_FALSE(picker->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok)->isEnabled());
}

TEST_CASE("no overlay is added past the most there may be")
{
	FakeBackend backend;
	addOverlays(backend);
	while (backend.current.overlays.items.size() < tapeloop::kMaxOverlays) {
		backend.current.overlays.items.push_back(backend.current.overlays.items.front());
	}
	OverlayDialog dialog(backend, localeText());
	auto *add = child<QPushButton>(dialog, "addOverlay");
	CHECK_FALSE(add->isEnabled());
	CHECK(add->toolTip() == "No more overlays fit.");

	child<QPushButton>(dialog, "removeOverlay")->click();
	CHECK(add->isEnabled());
}

TEST_CASE("the overlay fields edit the selected overlay")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	child<QListWidget>(dialog, "overlays")->setCurrentRow(1);
	auto *preset = child<QComboBox>(dialog, "preset");
	CHECK(preset->currentText() == "Custom");

	preset->setCurrentIndex(preset->findData(static_cast<int>(OverlayPreset::FullScreen)));
	CHECK(child<QSpinBox>(dialog, "overlayX")->value() == 0);
	CHECK(child<QSpinBox>(dialog, "overlayY")->value() == 0);
	CHECK(child<QSpinBox>(dialog, "overlayWidth")->value() == 1920);
	CHECK(child<QSpinBox>(dialog, "overlayHeight")->value() == 1080);

	child<QSpinBox>(dialog, "overlayWidth")->setValue(1000);
	CHECK(preset->currentText() == "Custom");
	// Custom is what no preset gives, so picking it leaves the overlay as it is.
	preset->setCurrentIndex(preset->findData(static_cast<int>(OverlayPreset::FullScreen)));
	preset->setCurrentIndex(0);
	CHECK(preset->currentText() == "Full screen");

	child<QComboBox>(dialog, "anchor")->setCurrentIndex(8);
	CHECK(dialog.editing().items()[1].anchor == tapeloop::OverlayAnchor::BottomRight);
	CHECK(child<QSpinBox>(dialog, "overlayX")->value() == 0);
	child<QSpinBox>(dialog, "distanceX")->setValue(40);
	CHECK(child<QSpinBox>(dialog, "overlayX")->value() == -40);
	child<QSpinBox>(dialog, "cropTop")->setValue(12);
	child<QComboBox>(dialog, "fit")->setCurrentIndex(1);
	child<QComboBox>(dialog, "blend")->setCurrentIndex(4);
	const tapeloop::OverlayItem &item = dialog.editing().items()[1];
	CHECK(item.crop.top == 12);
	CHECK(item.fit == tapeloop::OverlayFit::Stretch);
	CHECK(item.blend == tapeloop::OverlayBlend::Multiply);
	CHECK(dialog.editing().items()[2].uuid == "uuid-clock");
	CHECK(dialog.editing().items()[2].opacity == 100);
}

TEST_CASE("the overlay position fields reach a box anchored far past the other side")
{
	FakeBackend backend;
	backend.overlayList = {{"uuid-logo", "Logo", false, 400, 200}};
	tapeloop::OverlayItem item = tapeloop::newOverlay("uuid-logo", "Logo", 400, 200, backend.canvasSize);
	item.anchor = tapeloop::OverlayAnchor::BottomRight;
	item.x = tapeloop::kMaxOverlayExtent;
	item.y = tapeloop::kMaxOverlayExtent;
	item.width = tapeloop::kMaxOverlayExtent;
	item.height = tapeloop::kMaxOverlayExtent;
	backend.current.overlays.items = {item};
	OverlayDialog dialog(backend, localeText());
	const tapeloop::OverlayBox box = tapeloop::boxOf(dialog.editing().items()[0], dialog.editing().canvas());
	REQUIRE(box.left == 1920 - 2 * tapeloop::kMaxOverlayExtent);

	auto *x = child<QSpinBox>(dialog, "overlayX");
	auto *y = child<QSpinBox>(dialog, "overlayY");
	CHECK(x->value() == box.left);
	CHECK(y->value() == box.top);
	x->stepBy(1);
	CHECK(tapeloop::boxOf(dialog.editing().items()[0], dialog.editing().canvas()).left == box.left + 1);
}

TEST_CASE("the overlay dialog shows the advanced fields only with the advanced settings")
{
	FakeBackend backend;
	addOverlays(backend);
	TapeloopDock dock(backend, localeText());
	OverlayDialog *dialog = openOverlays(dock);
	CHECK(dialog->isVisible());
	CHECK(child<QWidget>(*dialog, "overlayFields")->isVisible());
	CHECK(child<QWidget>(*dialog, "overlayPreview")->isVisible());
	CHECK_FALSE(child<QWidget>(*dialog, "advancedFields")->isVisible());
	CHECK_FALSE(child<QWidget>(*dialog, "sceneBox")->isVisible());

	backend.current.showAdvanced = true;
	dock.refresh();
	CHECK(child<QWidget>(*dialog, "advancedFields")->isVisible());
	CHECK(child<QWidget>(*dialog, "sceneBox")->isVisible());

	backend.current.showAdvanced = false;
	dock.refresh();
	CHECK_FALSE(child<QWidget>(*dialog, "advancedFields")->isVisible());
	CHECK_FALSE(child<QWidget>(*dialog, "sceneBox")->isVisible());
}

TEST_CASE("the dock opens one overlay dialog at a time")
{
	FakeBackend backend;
	TapeloopDock dock(backend, localeText());
	const QPointer<OverlayDialog> dialog = openOverlays(dock);
	child<QPushButton>(dock, "overlaySettings")->click();
	CHECK(dock.findChildren<QDialog *>("overlayDialog").size() == 1);

	dialog->reject();
	QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
	CHECK(dialog.isNull());
	CHECK(openOverlays(dock) != nullptr);
}

TEST_CASE("the overlay dialog says when the replay scene will not show the replay")
{
	FakeBackend backend;
	backend.current.showAdvanced = true;
	backend.sceneList = {{"uuid-replays", "Replays"}, {"uuid-intro", "Intro"}};
	backend.sceneViews = {"uuid-intro"};
	backend.current.overlays.mode = OverlayMode::Scene;
	backend.current.overlays.scene = {"uuid-gone", "Old replays"};
	OverlayDialog dialog(backend, localeText());
	auto *scene = child<QComboBox>(dialog, "replayScene");
	auto *warning = child<QLabel>(dialog, "sceneWarning");

	CHECK(scene->currentText() == "Old replays (not found)");
	CHECK(warning->isVisibleTo(&dialog));
	CHECK(warning->text() == "The scene Old replays is not there, so replays go on air with the overlays above.");

	scene->setCurrentIndex(scene->findData(QString("uuid-replays")));
	CHECK(dialog.editing().settings().scene == OverlayScene{"uuid-replays", "Replays"});
	CHECK(warning->text() ==
	      "The scene Replays shows no Tapeloop Replay View, so it goes on air without the replay. Add one to the "
	      "scene, or show it if it is hidden.");

	scene->setCurrentIndex(scene->findData(QString("uuid-intro")));
	CHECK_FALSE(warning->isVisibleTo(&dialog));

	scene->setCurrentIndex(0);
	CHECK(dialog.editing().settings().mode == OverlayMode::Simple);
	CHECK(dialog.editing().settings().scene == OverlayScene{});
	CHECK_FALSE(warning->isVisibleTo(&dialog));

	scene->setCurrentIndex(scene->count() - 1);
	CHECK(dialog.editing().settings().mode == OverlayMode::Scene);
	CHECK(dialog.editing().settings().scene == OverlayScene{"uuid-gone", "Old replays"});
	CHECK_FALSE(dialogButton(dialog, QDialogButtonBox::Apply)->isEnabled());
}

TEST_CASE("the overlay dialog's sentences show a scene's name on one line and in order")
{
	FakeBackend backend;
	// A line break, an override of the text's direction and a word wider than the dialog.
	const std::string hostile = "Old\nreplays \u202E" + std::string(45, 'x');
	const QString gap(QChar(0x200B));
	const QString shown = QStringLiteral("Old\uFFFDreplays \uFFFD") + QString(19, 'x') + gap + QString(20, 'x') +
			      gap + QString(6, 'x');
	backend.current.overlays.mode = OverlayMode::Scene;
	backend.current.overlays.scene = {"uuid-replays", hostile};
	const auto text = localeText();

	SECTION("a scene not found")
	{
		const OverlayDialog dialog(backend, text);
		CHECK(child<QLabel>(dialog, "sceneNote")->text() == text("Overlays.SceneNote").arg(shown));
		CHECK(child<QLabel>(dialog, "sceneWarning")->text() ==
		      text("Overlays.ReplayScene.MissingWarning").arg(shown));
	}
	SECTION("a scene without the replay")
	{
		backend.sceneList = {{"uuid-replays", hostile}};
		const OverlayDialog dialog(backend, text);
		CHECK(child<QLabel>(dialog, "sceneWarning")->text() ==
		      text("Overlays.ReplayScene.NoReplayView").arg(shown));
	}
}

TEST_CASE("the replay scene not found is the one the dialog opened with, after an Apply too")
{
	FakeBackend backend;
	backend.current.showAdvanced = true;
	backend.sceneList = {{"uuid-replays", "Replays"}};
	backend.current.overlays.mode = OverlayMode::Scene;
	backend.current.overlays.scene = {"uuid-gone", "Old replays"};
	OverlayDialog dialog(backend, localeText());
	dialog.show();
	auto *scene = child<QComboBox>(dialog, "replayScene");
	const int missing = scene->findData(QString("uuid-gone"));
	REQUIRE(missing > 0);
	SECTION("another scene applied")
	{
		scene->setCurrentIndex(scene->findData(QString("uuid-replays")));
	}
	SECTION("no scene applied")
	{
		scene->setCurrentIndex(0);
	}
	dialogButton(dialog, QDialogButtonBox::Apply)->click();
	REQUIRE(backend.settingsChanges == 1);

	scene->setCurrentIndex(missing);
	CHECK(dialog.editing().settings().mode == OverlayMode::Scene);
	CHECK(dialog.editing().settings().scene == OverlayScene{"uuid-gone", "Old replays"});
	CHECK(dialogButton(dialog, QDialogButtonBox::Apply)->isEnabled());
	CHECK(child<QLabel>(dialog, "sceneWarning")->text() ==
	      "The scene Old replays is not there, so replays go on air with the overlays above.");
}

TEST_CASE("the replay scene list is read again when the combo is reached")
{
	FakeBackend backend;
	backend.current.showAdvanced = true;
	backend.sceneList = {{"uuid-replays", "Replays"}, {"uuid-intro", "Intro"}};
	backend.sceneViews = {"uuid-replays", "uuid-intro", "uuid-highlights"};
	OverlayDialog dialog(backend, localeText());
	dialog.show();
	auto *scene = child<QComboBox>(dialog, "replayScene");
	auto *warning = child<QLabel>(dialog, "sceneWarning");

	SECTION("a scene added and one deleted")
	{
		backend.sceneList = {{"uuid-intro", "Intro"}, {"uuid-highlights", "Highlights"}};
		press(scene, Qt::Key_Down);
		REQUIRE(scene->count() == 3);
		CHECK(scene->itemText(1) == "Intro");
		CHECK(scene->itemText(2) == "Highlights");
		CHECK(dialog.editing().settings().scene == OverlayScene{"uuid-intro", "Intro"});
		CHECK_FALSE(warning->isVisibleTo(&dialog));
	}
	SECTION("the replay scene deleted")
	{
		scene->setCurrentIndex(scene->findData(QString("uuid-replays")));
		backend.sceneList = {{"uuid-intro", "Intro"}};
		QFocusEvent focus(QEvent::FocusIn, Qt::TabFocusReason);
		QApplication::sendEvent(scene, &focus);
		CHECK(scene->currentText() == "Replays (not found)");
		CHECK(dialog.editing().settings().scene == OverlayScene{"uuid-replays", "Replays"});
		CHECK(warning->text() ==
		      "The scene Replays is not there, so replays go on air with the overlays above.");
	}
	SECTION("by a click, with the replay scene renamed")
	{
		backend.sceneViews = {"uuid-intro"};
		scene->setCurrentIndex(scene->findData(QString("uuid-replays")));
		REQUIRE(warning->text().startsWith("The scene Replays shows no"));
		backend.sceneList = {{"uuid-replays", "Renamed"}, {"uuid-intro", "Intro"}};
		QMouseEvent click(QEvent::MouseButtonPress, scene->rect().center(),
				  scene->mapToGlobal(scene->rect().center()), Qt::LeftButton, Qt::LeftButton,
				  Qt::NoModifier);
		QApplication::sendEvent(scene, &click);
		scene->hidePopup();
		CHECK(scene->currentText() == "Renamed");
		CHECK(warning->text().startsWith("The scene Renamed shows no"));
	}
	SECTION("by the wheel, which moves a combo that has the focus already")
	{
		dialog.activateWindow();
		QApplication::processEvents();
		scene->setFocus();
		REQUIRE(scene->hasFocus());
		backend.sceneList = {{"uuid-highlights", "Highlights"}, {"uuid-intro", "Intro"}};
		turnWheel(scene, -120);
		CHECK(dialog.editing().settings().scene == OverlayScene{"uuid-highlights", "Highlights"});
	}
	SECTION("but not before a pick in its open list is set")
	{
		dialog.activateWindow();
		QApplication::processEvents();
		scene->setFocus();
		REQUIRE(scene->hasFocus());
		scene->showPopup();
		backend.sceneList = {{"uuid-highlights", "Highlights"},
				     {"uuid-replays", "Replays"},
				     {"uuid-intro", "Intro"}};
		scene->view()->setCurrentIndex(scene->model()->index(2, 0));
		press(scene->view(), Qt::Key_Return);
		CHECK(dialog.editing().settings().mode == OverlayMode::Scene);
		CHECK(dialog.editing().settings().scene == OverlayScene{"uuid-intro", "Intro"});
	}
}

TEST_CASE("a wheel over a setting of the overlay dialog changes it only once it has the focus")
{
	FakeBackend backend;
	addOverlays(backend);
	backend.current.showAdvanced = true;
	backend.sceneList = {{"uuid-replays", "Replays"}, {"uuid-intro", "Intro"}};
	OverlayDialog dialog(backend, localeText());
	dialog.show();
	dialog.activateWindow();
	QApplication::processEvents();
	// Every one the dialog has, so that a setting added later is covered too.
	QList<QWidget *> settings;
	for (auto *box : dialog.findChildren<QAbstractSpinBox *>()) {
		settings.append(box);
	}
	for (auto *box : dialog.findChildren<QComboBox *>()) {
		settings.append(box);
	}
	for (auto *slider : dialog.findChildren<QSlider *>()) {
		settings.append(slider);
	}
	REQUIRE(settings.size() >= 17);
	// Both ways: at an end of its range a setting takes only one.
	const auto wheelChanges = [&](QWidget *setting) {
		const tapeloop::OverlaySettings before = dialog.editing().settings();
		turnWheel(setting, 120);
		const bool changed = dialog.editing().settings() != before;
		turnWheel(setting, -120);
		return changed || dialog.editing().settings() != before;
	};
	for (QWidget *setting : settings) {
		INFO(setting->objectName().toStdString());
		CHECK((setting->focusPolicy() & Qt::WheelFocus) != Qt::WheelFocus);
		child<QListWidget>(dialog, "overlays")->setFocus();
		REQUIRE_FALSE(setting->hasFocus());
		CHECK_FALSE(wheelChanges(setting));
		CHECK_FALSE(setting->hasFocus());

		setting->setFocus();
		REQUIRE(setting->hasFocus());
		CHECK(wheelChanges(setting));
	}
}

TEST_CASE("the overlay dialog finds a source deleted while it is open")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	auto *list = child<QListWidget>(dialog, "overlays");
	auto *properties = child<QPushButton>(dialog, "overlayProperties");
	list->setCurrentRow(1);
	REQUIRE(properties->isEnabled());
	backend.overlayList.erase(backend.overlayList.begin() + 1);

	SECTION("when its properties are asked for")
	{
		properties->click();
	}
	SECTION("when the picker opens")
	{
		delete openPicker(dialog);
	}
	CHECK(rows(*list) == QStringList{"Clock", "Logo (not found)", "Score"});
	CHECK(list->currentRow() == 1);
	CHECK_FALSE(properties->isEnabled());
}

TEST_CASE("the overlay dialog follows a source deleted and brought back while it is open")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	dialog.show();
	auto *list = child<QListWidget>(dialog, "overlays");
	auto *properties = child<QPushButton>(dialog, "overlayProperties");
	list->setCurrentRow(1);
	REQUIRE(backend.overlayView);
	const int changes = backend.overlayView->changes;
	const std::vector<OverlaySource> all = backend.overlayList;

	backend.overlayList.erase(backend.overlayList.begin() + 1);
	CHECK(QTest::qWaitFor([list] { return rows(*list) == QStringList{"Clock", "Logo (not found)", "Score"}; }));
	CHECK_FALSE(properties->isEnabled());
	CHECK(list->currentRow() == 1);
	// The picture is built again, so that it lets go of the source.
	CHECK(backend.overlayView->changes > changes);

	backend.overlayList = all;
	CHECK(QTest::qWaitFor([list] { return rows(*list) == QStringList{"Clock", "Logo", "Score"}; }));
	CHECK(properties->isEnabled());
	CHECK(backend.settingsChanges == 0);
}

TEST_CASE("the overlay dialog follows a replay view added to a scene and taken out while it is open")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	dialog.show();
	auto *list = child<QListWidget>(dialog, "overlays");
	auto *properties = child<QPushButton>(dialog, "overlayProperties");
	list->setCurrentRow(1);
	REQUIRE(backend.overlayView);
	const int changes = backend.overlayView->changes;

	backend.overlayList[1].hasReplayView = true;
	CHECK(QTest::qWaitFor(
		[list] { return rows(*list) == QStringList{"Clock", "Logo (has a Replay View)", "Score"}; }));
	CHECK(list->currentRow() == 1);
	CHECK(properties->isEnabled());
	// The picture is built again, so that it leaves the overlay out.
	CHECK(backend.overlayView->changes > changes);

	backend.overlayList[1].hasReplayView = false;
	CHECK(QTest::qWaitFor([list] { return rows(*list) == QStringList{"Clock", "Logo", "Score"}; }));
	CHECK(list->currentRow() == 1);
	CHECK(list->item(1)->toolTip().isEmpty());
	CHECK(backend.settingsChanges == 0);
}

TEST_CASE("the overlay dialog follows the replay scene while it is open")
{
	FakeBackend backend;
	backend.current.showAdvanced = true;
	backend.sceneList = {{"uuid-replays", "Replays"}, {"uuid-intro", "Intro"}};
	backend.sceneViews = {"uuid-replays"};
	backend.current.overlays.mode = OverlayMode::Scene;
	backend.current.overlays.scene = {"uuid-replays", "Replays"};
	OverlayDialog dialog(backend, localeText());
	dialog.show();
	auto *scene = child<QComboBox>(dialog, "replayScene");
	auto *warning = child<QLabel>(dialog, "sceneWarning");
	REQUIRE_FALSE(warning->isVisible());

	SECTION("its replay view hidden and shown")
	{
		backend.sceneViews.clear();
		CHECK(QTest::qWaitFor([warning] { return warning->isVisible(); }));
		CHECK(warning->text() == localeText()("Overlays.ReplayScene.NoReplayView").arg("Replays"));
		backend.sceneViews = {"uuid-replays"};
		CHECK(QTest::qWaitFor([warning] { return !warning->isVisible(); }));
	}
	SECTION("the scene deleted")
	{
		backend.sceneViews.clear();
		backend.sceneList = {{"uuid-intro", "Intro"}};
		CHECK(QTest::qWaitFor([warning] { return warning->isVisible(); }));
		CHECK(warning->text() == localeText()("Overlays.ReplayScene.MissingWarning").arg("Replays"));
		CHECK(scene->currentText() == "Replays (not found)");
	}
	SECTION("but not while its list is open")
	{
		scene->showPopup();
		REQUIRE(scene->view()->isVisible());
		backend.sceneList = {{"uuid-replays", "Replays"}};
		QTest::qWait(1500);
		CHECK(scene->count() == 3);
		scene->hidePopup();
		CHECK(QTest::qWaitFor([scene] { return scene->count() == 2; }));
	}
	CHECK(dialog.editing().settings().scene == OverlayScene{"uuid-replays", "Replays"});
	CHECK_FALSE(dialogButton(dialog, QDialogButtonBox::Apply)->isEnabled());
}

TEST_CASE("without the advanced settings the overlay dialog says a scene of the user's goes on air")
{
	FakeBackend backend;
	backend.sceneList = {{"uuid-replays", "Replays"}};
	backend.current.overlays.mode = OverlayMode::Scene;
	backend.current.overlays.scene = {"uuid-replays", "Replays"};
	OverlayDialog dialog(backend, localeText());
	auto *note = child<QLabel>(dialog, "sceneNote");
	CHECK(note->isVisibleTo(&dialog));
	CHECK(note->text().contains("Replays"));

	dialog.showAdvanced(true);
	CHECK_FALSE(note->isVisibleTo(&dialog));
}

TEST_CASE("every control of the overlay dialog is reached with the keyboard in order")
{
	FakeBackend backend;
	backend.current.showAdvanced = true;
	const OverlayDialog dialog(backend, localeText());
	QStringList order;
	QWidget *widget = child<QListWidget>(dialog, "overlays");
	const QWidget *first = widget;
	do {
		if ((widget->focusPolicy() & Qt::TabFocus) != 0 && !widget->objectName().isEmpty() &&
		    !widget->objectName().startsWith("qt_")) {
			order.append(widget->objectName());
		}
		widget = widget->nextInFocusChain();
	} while (widget != first);
	CHECK(order ==
	      QStringList{"overlays",          "addOverlay",    "removeOverlay",  "moveOverlayUp", "moveOverlayDown",
			  "overlayProperties", "preset",        "overlayX",       "overlayY",      "overlayWidth",
			  "overlayHeight",     "opacitySlider", "opacity",        "anchor",        "distanceX",
			  "distanceY",         "fit",           "cropLeft",       "cropTop",       "cropRight",
			  "cropBottom",        "blend",         "overlayPreview", "replayScene"});
}

TEST_CASE("the dock's stats show each selected buffer with the advanced settings")
{
	FakeBackend backend;
	backend.shown = {{"uuid-camera-1", "Camera 1", false, SourceState::Running, 30s, 120'000'000},
			 {"uuid-camera-2", "Camera 2", false, SourceState::Stopped, 0s, 0},
			 {"uuid-scoreboard", "Scoreboard", false, SourceState::Waiting, 0s, 0}};
	backend.shown[0].totalFrames = 3000;
	backend.shown[0].skippedFrames = 30;
	backend.current.sources["uuid-camera-1"].selected = true;
	backend.current.sources["uuid-scoreboard"].selected = true;
	backend.isRunning = true;
	TapeloopDock dock(backend, localeText());
	auto *stats = child<QTableWidget>(dock, "stats");
	CHECK_FALSE(stats->isVisibleTo(&dock));

	backend.current.showAdvanced = true;
	dock.refresh();
	CHECK(stats->isVisibleTo(&dock));
	REQUIRE(stats->rowCount() == 2);
	CHECK(stats->item(0, 0)->text() == "Camera 1");
	CHECK(stats->item(0, 1)->text() == "114.4 MiB");
	CHECK(stats->item(0, 2)->text() == "Not reported");
	CHECK(stats->item(0, 3)->text() == "30 of 3000 (1.0%)");
	CHECK(stats->item(1, 0)->text() == "Scoreboard");
	CHECK(stats->item(1, 1)->text() == "-");
	CHECK(stats->item(1, 3)->text() == "-");

	backend.current.sources["uuid-camera-1"].selected = false;
	dock.refresh();
	REQUIRE(stats->rowCount() == 1);
	CHECK(stats->item(0, 0)->text() == "Scoreboard");

	// Named as in the list of sources above it.
	backend.shown[2].name = "Score\nboard";
	dock.refresh();
	CHECK(stats->item(0, 0)->text() == child<QTableWidget>(dock, "sources")->item(2, 0)->text());
	CHECK_FALSE(stats->item(0, 0)->text().contains('\n'));

	// A source only the current replay has keeps no buffer, whatever was selected before.
	backend.shown[2].missing = true;
	dock.refresh();
	CHECK(stats->rowCount() == 0);
}

TEST_CASE("every string the overlay dialog asks for is in the locale file")
{
	FakeBackend backend;
	addOverlays(backend);
	backend.overlayList.push_back({"uuid-intro", "Intro", true, 0, 0});
	backend.overlayList.erase(backend.overlayList.begin());
	backend.overlayList.front().hasReplayView = true;
	while (backend.current.overlays.items.size() < tapeloop::kMaxOverlays) {
		backend.current.overlays.items.push_back(backend.current.overlays.items.front());
	}
	backend.sceneList = {{"uuid-replays", "Replays"}};
	backend.current.overlays.mode = OverlayMode::Scene;
	backend.current.overlays.scene = {"uuid-gone", "Old replays"};
	backend.shown = {{"uuid-camera-1", "Camera 1", false, SourceState::Running, 30s, 120'000'000}};
	backend.shown[0].totalFrames = 3000;
	backend.current.sources["uuid-camera-1"].selected = true;
	backend.isRunning = true;

	std::set<std::string> missing;
	TapeloopDock dock(backend, tapeloop::test::recordingLocaleText(missing));
	OverlayDialog *dialog = openOverlays(dock);
	backend.current.showAdvanced = true;
	dock.refresh();
	auto *scene = child<QComboBox>(*dialog, "replayScene");
	scene->setCurrentIndex(scene->findData(QString("uuid-replays")));
	child<QPushButton>(*dialog, "removeOverlay")->click();
	delete openPicker(*dialog);
	backend.overlayList.clear();
	delete openPicker(*dialog);
	CHECK(missing.empty());
}

TEST_CASE("every widget of the overlay dialog and its picker has a place in the layout")
{
	FakeBackend backend;
	addOverlays(backend);
	TapeloopDock dock(backend, localeText());
	const OverlayDialog *dialog = openOverlays(dock);
	CHECK(loose(dock) == QStringList{});
	CHECK(loose(*child<QWidget>(dock, "advancedSettings")) == QStringList{});
	CHECK(loose(*dialog) == QStringList{});
	for (const char *part : {"overlayFields", "advancedFields", "sceneBox"}) {
		CAPTURE(part);
		CHECK(loose(*child<QWidget>(*dialog, part)) == QStringList{});
	}
	CHECK(loose(*openPicker(*dialog)) == QStringList{});
}

TEST_CASE("the overlay dialog explains its settings and gives their units")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	const auto text = localeText();
	CHECK(dialog.windowTitle() == text("Overlays.Title"));
	CHECK(openPicker(dialog)->windowTitle() == text("Overlays.Picker.Title"));

	const std::pair<const char *, const char *> tooltips[] = {
		{"overlays", "Overlays.List.Tooltip"},      {"overlayProperties", "Overlays.Properties.Tooltip"},
		{"overlayX", "Overlays.Position.Tooltip"},  {"overlayY", "Overlays.Position.Tooltip"},
		{"anchor", "Overlays.Anchor.Tooltip"},      {"distanceX", "Overlays.Distance.Tooltip"},
		{"distanceY", "Overlays.Distance.Tooltip"}, {"cropLeft", "Overlays.Crop.Tooltip"},
		{"cropTop", "Overlays.Crop.Tooltip"},       {"cropRight", "Overlays.Crop.Tooltip"},
		{"cropBottom", "Overlays.Crop.Tooltip"},    {"replayScene", "Overlays.ReplayScene.Tooltip"},
	};
	for (const auto &[name, key] : tooltips) {
		CAPTURE(name);
		CHECK(child<QWidget>(dialog, name)->toolTip() == text(key));
	}

	const QList<QSpinBox *> numbers = dialog.findChildren<QSpinBox *>();
	CHECK(numbers.size() == 11);
	for (const QSpinBox *number : numbers) {
		CAPTURE(number->objectName().toStdString());
		CHECK(number->suffix() ==
		      text(number->objectName() == "opacity" ? "Overlays.PercentSuffix" : "Overlays.PixelSuffix"));
		// A number half typed is not an edit.
		CHECK_FALSE(number->keyboardTracking());
	}
}

TEST_CASE("the overlay dialog takes nothing in a scene's name for markup")
{
	FakeBackend backend;
	const OverlayDialog dialog(backend, localeText());
	for (const char *name : {"sceneNote", "sceneWarning"}) {
		CAPTURE(name);
		const auto *label = child<QLabel>(dialog, name);
		CHECK(label->textFormat() == Qt::PlainText);
		CHECK(label->wordWrap());
	}
}

TEST_CASE("the overlay dialog offers every preset, anchor, fit and blend")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	const auto &items = dialog.editing().items();

	auto *preset = child<QComboBox>(dialog, "preset");
	CHECK(preset->count() == 7);
	for (const OverlayPreset each :
	     {OverlayPreset::TopLeft, OverlayPreset::TopRight, OverlayPreset::BottomLeft, OverlayPreset::BottomRight,
	      OverlayPreset::LowerThird, OverlayPreset::FullScreen}) {
		CAPTURE(static_cast<int>(each));
		preset->setCurrentIndex(preset->findData(static_cast<int>(each)));
		CHECK(tapeloop::matchingPreset(items.back(), backend.canvasSize) == each);
	}

	auto *anchor = child<QComboBox>(dialog, "anchor");
	CHECK(anchor->count() == 9);
	auto *fit = child<QComboBox>(dialog, "fit");
	CHECK(fit->count() == 3);
	fit->setCurrentIndex(2);
	CHECK(items.back().fit == tapeloop::OverlayFit::Fill);
	auto *blend = child<QComboBox>(dialog, "blend");
	CHECK(blend->count() == 7);
	blend->setCurrentIndex(6);
	CHECK(items.back().blend == tapeloop::OverlayBlend::Darken);
}

TEST_CASE("the overlay dialog shows and sets full opacity")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	auto *slider = child<QSlider>(dialog, "opacitySlider");
	auto *opacity = child<QSpinBox>(dialog, "opacity");
	CHECK(slider->value() == 100);
	CHECK(opacity->value() == 100);

	slider->setValue(40);
	opacity->setValue(100);
	CHECK(dialog.editing().items().back().opacity == 100);
	opacity->setValue(40);
	slider->setValue(100);
	CHECK(dialog.editing().items().back().opacity == 100);
}

TEST_CASE("the advanced fields show the overlay that is selected")
{
	FakeBackend backend;
	addOverlays(backend);
	tapeloop::OverlayItem &logo = backend.current.overlays.items[1];
	logo.anchor = tapeloop::OverlayAnchor::BottomRight;
	logo.x = 11;
	logo.y = 12;
	logo.fit = tapeloop::OverlayFit::Fill;
	logo.crop = {1, 2, 3, 4};
	logo.blend = tapeloop::OverlayBlend::Screen;
	OverlayDialog dialog(backend, localeText());
	auto *list = child<QListWidget>(dialog, "overlays");
	const auto number = [&](const char *name) {
		return child<QSpinBox>(dialog, name)->value();
	};
	const auto choice = [&](const char *name) {
		return child<QComboBox>(dialog, name)->currentData().toInt();
	};

	list->setCurrentRow(1);
	CHECK(choice("anchor") == static_cast<int>(logo.anchor));
	CHECK(number("distanceX") == 11);
	CHECK(number("distanceY") == 12);
	CHECK(choice("fit") == static_cast<int>(logo.fit));
	CHECK(number("cropLeft") == 1);
	CHECK(number("cropTop") == 2);
	CHECK(number("cropRight") == 3);
	CHECK(number("cropBottom") == 4);
	CHECK(choice("blend") == static_cast<int>(logo.blend));
	CHECK(dialog.editing().items()[1] == logo);
}

TEST_CASE("hiding an overlay in the list is a change to write and shows in the preview")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	REQUIRE(backend.overlayView);
	CHECK_FALSE(dialogButton(dialog, QDialogButtonBox::Apply)->isEnabled());
	child<QListWidget>(dialog, "overlays")->item(0)->setCheckState(Qt::Unchecked);
	CHECK(dialogButton(dialog, QDialogButtonBox::Apply)->isEnabled());
	CHECK_FALSE(backend.overlayView->overlays.items[2].visible);
}

TEST_CASE("only Alt with the arrows moves an overlay in the list, and never past an end")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	auto *list = child<QListWidget>(dialog, "overlays");

	press(list, Qt::Key_Down);
	CHECK(list->currentRow() == 1);
	CHECK(rows(*list) == QStringList{"Clock", "Logo", "Score"});

	press(list, Qt::Key_Up, Qt::AltModifier);
	CHECK(rows(*list) == QStringList{"Logo", "Clock", "Score"});
	CHECK(list->currentRow() == 0);
	CHECK(dialog.editing().selected() == 2U);
	press(list, Qt::Key_Up, Qt::AltModifier);
	CHECK(rows(*list) == QStringList{"Logo", "Clock", "Score"});
	CHECK(list->currentRow() == 0);
}

TEST_CASE("with no overlay selected in the list its keys change nothing")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	auto *list = child<QListWidget>(dialog, "overlays");
	list->setCurrentRow(1);
	list->setCurrentRow(-1);
	CHECK_FALSE(dialog.editing().selected());
	CHECK_FALSE(child<QWidget>(dialog, "overlayFields")->isEnabled());

	press(list, Qt::Key_Delete);
	press(list, Qt::Key_Up, Qt::AltModifier);
	press(list, Qt::Key_Down, Qt::AltModifier);
	CHECK(rows(*list) == QStringList{"Clock", "Logo", "Score"});
}

TEST_CASE("the overlay picker opens on the first source, and adds it on OK or on Enter")
{
	FakeBackend backend;
	addOverlays(backend);
	OverlayDialog dialog(backend, localeText());
	auto *list = child<QListWidget>(dialog, "overlays");
	child<QSpinBox>(dialog, "overlayX")->setFocus();

	QPointer<QDialog> picker = openPicker(dialog);
	CHECK(picker->isVisible());
	CHECK(picker->isModal());
	auto *buttons = picker->findChild<QDialogButtonBox *>();
	SECTION("on OK")
	{
		buttons->button(QDialogButtonBox::Ok)->click();
		CHECK(rows(*list) == QStringList{"Clock", "Clock", "Logo", "Score"});
		// The next key acts on the overlay just added.
		CHECK(dialog.focusWidget() == list);
	}
	SECTION("on Enter or a double click")
	{
		auto *choices = child<QListWidget>(*picker, "overlayChoices");
		emit choices->itemActivated(choices->item(0));
		CHECK(rows(*list) == QStringList{"Clock", "Clock", "Logo", "Score"});
	}
	SECTION("and not on Cancel")
	{
		buttons->button(QDialogButtonBox::Cancel)->click();
		CHECK(rows(*list) == QStringList{"Clock", "Logo", "Score"});
	}
	// Closed any of the three ways, it does not stay with the dialog.
	REQUIRE(picker);
	CHECK_FALSE(picker->isVisible());
	QApplication::sendPostedEvents(picker, QEvent::DeferredDelete);
	CHECK_FALSE(picker);
}

TEST_CASE("a replay scene not found can be picked again after the list of scenes is reached")
{
	FakeBackend backend;
	backend.current.showAdvanced = true;
	backend.sceneList = {{"uuid-replays", "Replays"}};
	backend.current.overlays.mode = OverlayMode::Scene;
	backend.current.overlays.scene = {"uuid-gone", "Old replays"};
	OverlayDialog dialog(backend, localeText());
	dialog.show();
	auto *scene = child<QComboBox>(dialog, "replayScene");
	scene->setCurrentIndex(scene->findData(QString("uuid-replays")));
	QFocusEvent focus(QEvent::FocusIn, Qt::TabFocusReason);
	QApplication::sendEvent(scene, &focus);

	const int missing = scene->findData(QString("uuid-gone"));
	REQUIRE(missing > 0);
	scene->setCurrentIndex(missing);
	CHECK(dialog.editing().settings().scene == OverlayScene{"uuid-gone", "Old replays"});
}

TEST_CASE("the dock's button brings the overlay dialog that is open to the front")
{
	FakeBackend backend;
	TapeloopDock dock(backend, localeText());
	dock.show();
	const OverlayDialog *dialog = openOverlays(dock);
	QApplication::processEvents();
	REQUIRE(dialog->isActiveWindow());
	dock.activateWindow();
	QApplication::processEvents();
	REQUIRE_FALSE(dialog->isActiveWindow());
	child<QPushButton>(dock, "overlaySettings")->click();
	QApplication::processEvents();
	CHECK(dialog->isActiveWindow());
}

TEST_CASE("a scene kept from before does not show as the replay scene until it is chosen")
{
	FakeBackend backend;
	backend.current.showAdvanced = true;
	backend.sceneList = {{"uuid-replays", "Replays"}};
	backend.current.overlays.mode = OverlayMode::Simple;
	backend.current.overlays.scene = {"uuid-replays", "Replays"};
	OverlayDialog dialog(backend, localeText());
	auto *scene = child<QComboBox>(dialog, "replayScene");
	CHECK(scene->currentIndex() == 0);

	scene->setCurrentIndex(1);
	CHECK(dialog.editing().settings().mode == OverlayMode::Scene);
	CHECK(dialog.editing().settings().scene == OverlayScene{"uuid-replays", "Replays"});
}
