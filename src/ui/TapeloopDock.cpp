// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "ui/TapeloopDock.hpp"

#include "core/BufferBudget.hpp"
#include "core/ReplayLibrary.hpp"

#include "ui/AirSettingsDialog.hpp"
#include "ui/MiniPlayer.hpp"
#include "ui/MutedSourceList.hpp"
#include "ui/SourceSettingsDialog.hpp"

#include <QAbstractItemView>
#include <QByteArray>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDropEvent>
#include <QFileInfo>
#include <QFont>
#include <QFormLayout>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QResizeEvent>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStringList>
#include <QStyle>
#include <QStyleOptionComboBox>
#include <QTableWidget>
#include <QTimer>
#include <QValidator>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <initializer_list>
#include <limits>
#include <string>
#include <utility>

namespace tapeloop::ui {
namespace {

constexpr int kSourceColumn = 0;
constexpr int kShownColumn = 1;
constexpr int kStatusColumn = 2;
// Below this the buffers would keep little more than a keyframe each, which is a slip
// rather than a budget.
constexpr int kMinBufferMemoryMiB = 256;

int seconds(Nanoseconds length)
{
	return static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(length).count());
}

const char *readbackNote(ReadbackReason reason)
{
	switch (reason) {
	case ReadbackReason::OtherAdapter:
		return "Dock.Status.Readback.OtherAdapter.Tooltip";
	case ReadbackReason::NoTextureInput:
		return "Dock.Status.Readback.NoTextureInput.Tooltip";
	case ReadbackReason::NoTextures:
		return "Dock.Status.Readback.NoTextures.Tooltip";
	case ReadbackReason::None:
		break;
	}
	return "Dock.Status.Readback.Tooltip";
}

QString withHeld(const QString &text, Nanoseconds buffered, uint64_t bytes)
{
	return text.arg(std::chrono::duration<double>(buffered).count(), 0, 'f', 1)
		.arg(static_cast<double>(bytes) / 1'000'000.0, 0, 'f', 1);
}

// A note is its text after the information icon, and stays hidden until there is one.
void setUpNote(QWidget *note, QLabel *text, const QString &name)
{
	note->setObjectName(name);
	auto *icon = new QLabel(note);
	icon->setObjectName(name + "Icon");
	const int iconSize = note->style()->pixelMetric(QStyle::PM_SmallIconSize);
	icon->setPixmap(note->style()->standardIcon(QStyle::SP_MessageBoxInformation).pixmap(iconSize, iconSize));
	text->setObjectName(name + "Text");
	text->setWordWrap(true);
	auto *row = new QHBoxLayout(note);
	row->setContentsMargins(0, 0, 0, 0);
	row->addWidget(icon, 0, Qt::AlignTop);
	row->addWidget(text, 1);
	note->hide();
}

const char *fallbackNote(DecodeFallback fallback)
{
	switch (fallback) {
	case DecodeFallback::NoSharedTextures:
		return "Dock.Player.Fallback.NoSharedTextures";
	case DecodeFallback::TexturesFailed:
		return "Dock.Player.Fallback.TexturesFailed";
	case DecodeFallback::NotDecodedOnGpu:
		return "Dock.Player.Fallback.NotDecodedOnGpu";
	case DecodeFallback::None:
		break;
	}
	return nullptr;
}

const char *silenceText(AirSilence silence)
{
	switch (silence) {
	case AirSilence::NoAudioSource:
		return "Dock.Air.SilentNoSource";
	case AirSilence::NotInReplay:
		return "Dock.Air.SilentReplay";
	case AirSilence::TurnedOff:
		return "Dock.Air.SilentSettings";
	case AirSilence::SceneMode:
		return "Dock.Air.SilentScene";
	case AirSilence::Unsupported:
		return "Dock.Air.SilentSystem";
	case AirSilence::UnplayablePart:
		return "Dock.Air.SilentPart";
	case AirSilence::None:
		break;
	}
	return nullptr;
}

// Why a buffer that should run has not started.
const char *notStartedNote(SourceState state)
{
	switch (state) {
	case SourceState::Waiting:
		return "Dock.Status.Waiting.Tooltip";
	case SourceState::WaitingForVideoMemory:
		return "Dock.Status.WaitingForVideoMemory.Tooltip";
	case SourceState::NoVideoMemory:
		return "Dock.Status.NoVideoMemory.Tooltip";
	case SourceState::TooLarge:
		return "Dock.Status.TooLarge.Tooltip";
	case SourceState::Stopped:
	case SourceState::Running:
	case SourceState::Failed:
		break;
	}
	return nullptr;
}

// Qt cannot let an exception through its event loop; a failed change is dropped and the
// next refresh shows the state as it is.
template<typename Function> void guarded(Function &&function) noexcept
{
	try {
		function();
	} catch (...) {
	}
}

// In the order of the player view list.
constexpr std::array kPlayerShows{PlayerShows::Both, PlayerShows::Controls, PlayerShows::Picture};

PlayerShows showsAt(int index)
{
	return index > 0 && index < static_cast<int>(kPlayerShows.size()) ? kPlayerShows[static_cast<size_t>(index)]
									  : PlayerShows::Both;
}

int indexOfShows(PlayerShows shows)
{
	const auto found = std::find(kPlayerShows.begin(), kPlayerShows.end(), shows);
	return found == kPlayerShows.end() ? 0 : static_cast<int>(found - kPlayerShows.begin());
}

// Qt goes past the rows that cannot be current on the arrow keys only, and ignores Home,
// End or a page key that stops on a heading or a damaged replay; such a move ends on the
// nearest row that can be current instead, back toward where it came from.
class ReplayList : public QListWidget {
public:
	using QListWidget::QListWidget;

protected:
	QModelIndex moveCursor(CursorAction action, Qt::KeyboardModifiers modifiers) override
	{
		const QModelIndex target = QListWidget::moveCursor(action, modifiers);
		if (!target.isValid() || (target.flags() & Qt::ItemIsEnabled)) {
			return target;
		}
		const bool upward = action == MoveHome || action == MovePageUp || action == MoveUp ||
				    action == MoveLeft || action == MovePrevious;
		const int step = upward ? 1 : -1;
		for (int row = target.row() + step; row >= 0 && row < count(); row += step) {
			if (item(row)->flags() & Qt::ItemIsEnabled) {
				return model()->index(row, 0);
			}
		}
		return target;
	}
};

// Ends a tag wider than the closed list with an ellipsis, where Qt would cut it unmarked.
class TagFilter : public QComboBox {
public:
	using QComboBox::QComboBox;

protected:
	void initStyleOption(QStyleOptionComboBox *option) const override
	{
		QComboBox::initStyleOption(option);
		// Styles leave a pixel free on each side of the text.
		const int width =
			style()->subControlRect(QStyle::CC_ComboBox, option, QStyle::SC_ComboBoxEditField, this)
				.width() -
			2;
		option->currentText = option->fontMetrics.elidedText(option->currentText, Qt::ElideRight, width);
	}
};

// Keeps the tag field to the characters a tag may have, counted as the library counts them:
// QLineEdit's own limit takes an emoji for two. Like that limit, it drops the end of what
// was typed or pasted and leaves the rest of the text alone.
class TagLength : public QValidator {
public:
	using QValidator::QValidator;

	State validate(QString &input, int &cursor) const override
	{
		qsizetype over = input.toUcs4().size() - static_cast<qsizetype>(kMaxTagLength);
		for (; over > 0 && cursor > 0; --over) {
			const bool pair = cursor > 1 && input[cursor - 1].isLowSurrogate() &&
					  input[cursor - 2].isHighSurrogate();
			const int units = pair ? 2 : 1;
			cursor -= units;
			input.remove(cursor, units);
		}
		return Acceptable;
	}
};

// A row dragged onto another takes its place. The table only asks for the move: Qt's own
// would move the items and leave the order of the replay behind, so the rows come back
// from the backend instead.
class SourceTable : public QTableWidget {
public:
	SourceTable(std::function<void(int from, int to)> moved, QWidget *parent)
		: QTableWidget(0, 3, parent),
		  moved_(std::move(moved))
	{
		setDragEnabled(true);
		setDragDropMode(QAbstractItemView::InternalMove);
		setDragDropOverwriteMode(false);
		setDefaultDropAction(Qt::MoveAction);
		setDropIndicatorShown(true);
	}

protected:
	// In InternalMove mode Qt refuses a drag from anywhere else before it can drop.
	void dropEvent(QDropEvent *event) override
	{
		const int from = currentRow();
		const int y = event->position().toPoint().y();
		const int over = rowAt(y);
		// Where the row goes in the list without it: before the row under the pointer when
		// over its upper half, after it otherwise, and last below every row.
		int to = rowCount();
		if (over >= 0) {
			to = y < rowViewportPosition(over) + rowHeight(over) / 2 ? over : over + 1;
		}
		if (to > from) {
			--to;
		}
		event->setDropAction(Qt::IgnoreAction);
		event->accept();
		if (from >= 0 && from != to) {
			moved_(from, to);
		}
	}

	// The note under the list makes room for itself out of the list, which would leave the
	// row it belongs to out of view. A row that was out of view already is where the user
	// scrolled away from it, and stays there. Not during a press, so that a row about to be
	// dragged stays under the pointer.
	void resizeEvent(QResizeEvent *event) override
	{
		const QRect row = visualRect(currentIndex());
		const bool inView = row.isValid() && row.top() >= 0 && row.bottom() < event->oldSize().height();
		QTableWidget::resizeEvent(event);
		if (inView && QGuiApplication::mouseButtons() == Qt::NoButton) {
			scrollTo(currentIndex());
		}
	}

	void mousePressEvent(QMouseEvent *event) override
	{
		heightAtPress_ = viewport()->height();
		QTableWidget::mousePressEvent(event);
	}

	// Makes up for a resize during the press. The row pressed may have been in view only in
	// part.
	void mouseReleaseEvent(QMouseEvent *event) override
	{
		QTableWidget::mouseReleaseEvent(event);
		const QRect row = visualRect(currentIndex());
		const bool wasInView = row.isValid() && row.bottom() >= 0 && row.top() < heightAtPress_;
		if (wasInView && viewport()->height() != heightAtPress_) {
			scrollTo(currentIndex());
		}
	}

private:
	std::function<void(int from, int to)> moved_;
	int heightAtPress_ = 0;
};

ReplaySound soundOf(const BufferSettings &settings)
{
	return {settings.replayVolumeDb, settings.slowMotionAudio, settings.replayTracks, settings.airAudioMode};
}

// A wheel turned over the dock does not change a setting that lacks the focus, nor give it
// the focus: it could cut the buffers short in the middle of a match.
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

} // namespace

TapeloopDock::TapeloopDock(DockBackend &backend, TextLookup text, QWidget *mainWindow, QWidget *parent)
	: QWidget(parent),
	  backend_(backend),
	  text_(std::move(text)),
	  sources_(new SourceTable([this](int from, int to) { moveSource(from, to); }, this)),
	  sourceNote_(new QLabel(this)),
	  replayAudio_(new QLabel(this)),
	  sourceSettings_(new QPushButton(text_("Dock.SourceSettings"), this)),
	  length_(new QSpinBox(this)),
	  resolution_(new QComboBox(this)),
	  startWithOutputs_(new QCheckBox(text_("Dock.StartWithOutputs"), this)),
	  activateOffAir_(new QCheckBox(text_("Dock.ActivateOffAir"), this)),
	  playerPlace_(new QComboBox(this)),
	  playerShows_(new QComboBox(this)),
	  forceH264_(new QCheckBox(text_("Dock.ForceH264"), this)),
	  advanced_(new QCheckBox(text_("Dock.Advanced"), this)),
	  advancedSettings_(new QWidget(this)),
	  replayEncoder_(new QComboBox(this)),
	  otherAdapters_(new QCheckBox(text_("Dock.OtherAdapters"), this)),
	  decodedCache_(new QSpinBox(this)),
	  bufferMemory_(new QSpinBox(this)),
	  memoryWarning_(new QLabel(text_("Dock.BufferMemory.Unsafe"), this)),
	  memoryShort_(new QLabel(this)),
	  writesDropped_(new QLabel(text_("Dock.WritesDropped"), this)),
	  airSettings_(new QPushButton(text_("Dock.AirSettings"), this)),
	  note_(new QLabel(text_("Dock.ApplyNote"), this)),
	  startStop_(new QPushButton(this)),
	  followsOutputs_(new QLabel(text_("Dock.FollowsOutputs"), this)),
	  captureReplay_(new QPushButton(text_("Dock.CaptureReplay"), this)),
	  tagFilter_(new TagFilter(this)),
	  deleteTag_(new QPushButton(text_("Dock.DeleteTag"), this)),
	  replays_(new ReplayList(this)),
	  putOnAir_(new QPushButton(text_("Dock.PutOnAir"), this)),
	  putOnAirWithAudio_(new QPushButton(text_("Dock.PutOnAirWithAudio"), this)),
	  nextAirAudio_(new QComboBox(this)),
	  takeOffAir_(new QPushButton(text_("Dock.TakeOffAir"), this)),
	  tagName_(new QLineEdit(this)),
	  addTag_(new QPushButton(text_("Dock.AddTag"), this)),
	  removeTag_(new QPushButton(text_("Dock.RemoveTag"), this)),
	  exportMp4_(new QPushButton(text_("Dock.ExportMp4"), this)),
	  exportReplay_(new QPushButton(text_("Dock.ExportReplay"), this)),
	  showPlayer_(new QPushButton(text_("Dock.Player.ShowWindow"), this)),
	  playerSlot_(new QWidget(this)),
	  decodeNote_(new QWidget(this)),
	  decodeNoteText_(new QLabel(decodeNote_)),
	  exportStatus_(new QLabel(this)),
	  mutedForReplay_(new MutedSourceList(
		  text_,
		  [this](const std::string &uuid, bool leave) {
			  guarded([&] { backend_.leaveMuted(uuid, leave); });
			  refresh();
		  },
		  this)),
	  airStatus_(new QLabel(this)),
	  noAudioSource_(new QLabel(text_("Dock.Air.NoAudioSource"), this)),
	  noReplayAudio_(new QWidget(this)),
	  noReplayAudioText_(new QLabel(noReplayAudio_)),
	  mainWindow_(mainWindow),
	  playerMoved_(new QTimer(this))
{
	sources_->setObjectName("sources");
	sources_->setHorizontalHeaderLabels({text_("Dock.Source"), text_("Dock.Shown"), text_("Dock.Status")});
	sources_->horizontalHeaderItem(kSourceColumn)
		->setData(Qt::AccessibleDescriptionRole, text_("Dock.Source.Description"));
	sources_->horizontalHeaderItem(kShownColumn)->setToolTip(text_("Dock.Shown.Tooltip"));
	sources_->horizontalHeader()->setSectionResizeMode(kSourceColumn, QHeaderView::Stretch);
	sources_->horizontalHeader()->setSectionResizeMode(kShownColumn, QHeaderView::ResizeToContents);
	sources_->horizontalHeader()->setSectionResizeMode(kStatusColumn, QHeaderView::ResizeToContents);
	sources_->verticalHeader()->hide();
	sources_->setSelectionBehavior(QAbstractItemView::SelectRows);
	sources_->setSelectionMode(QAbstractItemView::SingleSelection);
	sources_->setEditTriggers(QAbstractItemView::NoEditTriggers);
	sources_->setTabKeyNavigation(false);
	sources_->installEventFilter(this);
	replays_->installEventFilter(this);
	replays_->viewport()->installEventFilter(this);
	// Moves without a button reach the filter only with tracking on.
	replays_->viewport()->setMouseTracking(true);

	sourceNote_->setObjectName("sourceNote");
	sourceNote_->setWordWrap(true);
	sourceNote_->setTextFormat(Qt::PlainText);
	// A label is at least as wide as its longest word, which would widen the dock.
	QSizePolicy anyWidth = sourceNote_->sizePolicy();
	anyWidth.setHorizontalPolicy(QSizePolicy::Ignored);
	sourceNote_->setSizePolicy(anyWidth);
	sourceNote_->hide();
	replayAudio_->setObjectName("replayAudio");
	replayAudio_->setWordWrap(true);
	replayAudio_->hide();
	sourceSettings_->setObjectName("sourceSettings");
	sourceSettings_->setEnabled(false);
	length_->setObjectName("length");
	length_->setRange(seconds(kMinBufferLength), seconds(kMaxBufferLength));
	length_->setSuffix(text_("Dock.SecondsSuffix"));
	length_->setKeyboardTracking(false);
	resolution_->setObjectName("resolution");
	addResolutions(*resolution_, text_);
	startWithOutputs_->setObjectName("startWithOutputs");
	activateOffAir_->setObjectName("activateOffAir");
	activateOffAir_->setToolTip(text_("Dock.ActivateOffAir.Tooltip"));
	forceH264_->setObjectName("forceH264");
	forceH264_->setToolTip(text_("Dock.ForceH264.Tooltip"));
	advanced_->setObjectName("advanced");
	advanced_->setToolTip(text_("Dock.Advanced.Tooltip"));
	advancedSettings_->setObjectName("advancedSettings");
	advancedSettings_->hide();
	airSettings_->setObjectName("airSettings");
	replayEncoder_->setObjectName("replayEncoder");
	replayEncoder_->setToolTip(text_("Dock.ReplayEncoder.Tooltip"));
	otherAdapters_->setObjectName("otherAdapters");
	bufferMemory_->setObjectName("bufferMemory");
	bufferMemory_->setToolTip(text_("Dock.BufferMemory.Tooltip"));
	bufferMemory_->setSuffix(text_("Dock.MiBSuffix"));
	bufferMemory_->setKeyboardTracking(false);
	bufferMemory_->setSingleStep(kMinBufferMemoryMiB);
	memoryWarning_->setObjectName("memoryWarning");
	memoryWarning_->setWordWrap(true);
	memoryWarning_->hide();
	memoryShort_->setObjectName("memoryShort");
	memoryShort_->setWordWrap(true);
	memoryShort_->hide();
	decodedCache_->setObjectName("decodedCache");
	decodedCache_->setToolTip(text_("Dock.DecodedCache.Tooltip"));
	decodedCache_->setSuffix(text_("Dock.MiBSuffix"));
	decodedCache_->setKeyboardTracking(false);
	decodedCache_->setSingleStep(static_cast<int>(kLeastDecodedCacheMiB));
	writesDropped_->setObjectName("writesDropped");
	writesDropped_->setWordWrap(true);
	writesDropped_->hide();
	otherAdapters_->setToolTip(text_("Dock.OtherAdapters.Tooltip"));
	note_->setObjectName("note");
	note_->setWordWrap(true);
	startStop_->setObjectName("startStop");
	captureReplay_->setObjectName("captureReplay");
	captureReplay_->setToolTip(text_("Dock.CaptureReplay.Tooltip"));
	replays_->setObjectName("replays");
	replays_->setToolTip(text_("Dock.Replays.Tooltip"));
	replays_->setSelectionMode(QAbstractItemView::SingleSelection);
	putOnAir_->setObjectName("putOnAir");
	putOnAir_->setToolTip(text_("Dock.PutOnAir.Tooltip"));
	putOnAirWithAudio_->setObjectName("putOnAirWithAudio");
	putOnAirWithAudio_->setToolTip(text_("Dock.PutOnAirWithAudio.Tooltip"));
	nextAirAudio_->setObjectName("nextAirAudio");
	nextAirAudio_->setAccessibleName(text_("Dock.NextAirAudio.Name"));
	nextAirAudio_->setToolTip(text_("Dock.NextAirAudio.Tooltip"));
	nextAirAudio_->addItem(text_("AirSettings.MuteProgram"), static_cast<int>(AirAudioMode::MuteProgram));
	nextAirAudio_->addItem(text_("AirSettings.PlayOver"), static_cast<int>(AirAudioMode::PlayOver));
	takeOffAir_->setObjectName("takeOffAir");
	takeOffAir_->setToolTip(text_("Dock.TakeOffAir.Tooltip"));
	tagFilter_->setObjectName("tagFilter");
	tagFilter_->setToolTip(text_("Dock.TagFilter.Tooltip"));
	tagFilter_->addItem(text_("Dock.TagFilter.All"), QString());
	// By default the list would be as wide as its longest tag, and the dock with it.
	tagFilter_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
	tagFilter_->setMinimumContentsLength(static_cast<int>(tagFilter_->itemText(0).size()));
	tagName_->setObjectName("tagName");
	tagName_->setValidator(new TagLength(tagName_));
	tagName_->setPlaceholderText(text_("Dock.TagName"));
	addTag_->setObjectName("addTag");
	addTag_->setToolTip(text_("Dock.AddTag.Tooltip"));
	removeTag_->setObjectName("removeTag");
	removeTag_->setToolTip(text_("Dock.RemoveTag.Tooltip"));
	deleteTag_->setObjectName("deleteTag");
	deleteTag_->setToolTip(text_("Dock.DeleteTag.Tooltip"));
	exportMp4_->setObjectName("exportMp4");
	exportMp4_->setToolTip(text_("Dock.ExportMp4.Tooltip"));
	exportReplay_->setObjectName("exportReplay");
	exportReplay_->setToolTip(text_("Dock.ExportReplay.Tooltip"));
	exportStatus_->setObjectName("exportStatus");
	exportStatus_->setWordWrap(true);
	// Names and errors come from files and the system, and are not markup.
	exportStatus_->setTextFormat(Qt::PlainText);
	exportStatus_->hide();
	setUpNote(decodeNote_, decodeNoteText_, "decodeNote");
	mutedForReplay_->setObjectName("mutedForReplay");
	airStatus_->setObjectName("airStatus");
	airStatus_->setWordWrap(true);
	// It may name a file.
	airStatus_->setTextFormat(Qt::PlainText);
	airStatus_->hide();
	noAudioSource_->setObjectName("noAudioSource");
	noAudioSource_->setWordWrap(true);
	noAudioSource_->hide();
	setUpNote(noReplayAudio_, noReplayAudioText_, "noReplayAudio");
	// It names a source.
	noReplayAudioText_->setTextFormat(Qt::PlainText);
	playerPlace_->setObjectName("playerPlace");
	playerPlace_->addItem(text_("Dock.Player.InDock"));
	playerPlace_->addItem(text_("Dock.Player.InWindow"));
	playerShows_->setObjectName("playerShows");
	playerShows_->addItem(text_("Dock.Player.ControlsAndPicture"));
	playerShows_->addItem(text_("Dock.Player.ControlsOnly"));
	playerShows_->addItem(text_("Dock.Player.PictureOnly"));
	showPlayer_->setObjectName("showPlayer");
	showPlayer_->hide();
	playerSlot_->setObjectName("playerSlot");
	auto *slotLayout = new QVBoxLayout(playerSlot_);
	slotLayout->setContentsMargins(0, 0, 0, 0);
	playerMoved_->setSingleShot(true);
	playerMoved_->setInterval(1000);
	connect(playerMoved_, &QTimer::timeout, this, [this] { savePlayerGeometry(); });
	if (mainWindow_) {
		mainWindow_->installEventFilter(this);
	}
	followsOutputs_->setObjectName("followsOutputs");
	followsOutputs_->setWordWrap(true);
	followsOutputs_->hide();

	auto *wheelGuard = new WheelGuard(this);
	for (QWidget *setting :
	     std::initializer_list<QWidget *>{length_, resolution_, playerPlace_, playerShows_, replayEncoder_,
					      bufferMemory_, decodedCache_, nextAirAudio_}) {
		wheelGuard->guard(*setting);
	}

	auto *form = new QFormLayout;
	form->addRow(text_("Dock.Length"), length_);
	form->addRow(text_("Dock.Resolution"), resolution_);
	form->addRow(startWithOutputs_);
	form->addRow(activateOffAir_);
	form->addRow(text_("Dock.Player.Place"), playerPlace_);
	form->addRow(text_("Dock.Player.Show"), playerShows_);
	form->addRow(advanced_);

	// The settings few need, shown by the switch above.
	auto *advanced = new QFormLayout(advancedSettings_);
	advanced->setContentsMargins(0, 0, 0, 0);
	advanced->addRow(text_("Dock.ReplayEncoder"), replayEncoder_);
	advanced->addRow(otherAdapters_);
	advanced->addRow(forceH264_);
	advanced->addRow(text_("Dock.BufferMemory"), bufferMemory_);
	advanced->addRow(memoryWarning_);
	advanced->addRow(text_("Dock.DecodedCache"), decodedCache_);

	auto *layout = new QVBoxLayout(this);
	layout->addWidget(sources_, 1);
	layout->addWidget(sourceNote_);
	layout->addWidget(replayAudio_);
	layout->addWidget(sourceSettings_);
	layout->addLayout(form);
	layout->addWidget(advancedSettings_);
	layout->addWidget(airSettings_);
	layout->addWidget(note_);
	layout->addWidget(memoryShort_);
	layout->addWidget(writesDropped_);
	layout->addWidget(startStop_);
	layout->addWidget(followsOutputs_);
	layout->addWidget(captureReplay_);
	auto *filtering = new QHBoxLayout;
	filtering->addWidget(tagFilter_, 1);
	filtering->addWidget(deleteTag_);
	layout->addLayout(filtering);
	layout->addWidget(replays_, 1);
	auto *airing = new QGridLayout;
	airing->addWidget(putOnAir_, 0, 0);
	airing->addWidget(putOnAirWithAudio_, 0, 1);
	airing->addWidget(takeOffAir_, 1, 0);
	airing->addWidget(nextAirAudio_, 1, 1);
	layout->addLayout(airing);
	auto *tagging = new QHBoxLayout;
	tagging->addWidget(tagName_, 1);
	tagging->addWidget(addTag_);
	tagging->addWidget(removeTag_);
	layout->addLayout(tagging);
	auto *exporting = new QHBoxLayout;
	exporting->addWidget(exportMp4_);
	exporting->addWidget(exportReplay_);
	layout->addLayout(exporting);
	layout->addWidget(showPlayer_);
	layout->addWidget(playerSlot_);
	layout->addWidget(decodeNote_);
	layout->addWidget(mutedForReplay_);
	layout->addWidget(airStatus_);
	layout->addWidget(noAudioSource_);
	layout->addWidget(noReplayAudio_);
	layout->addWidget(exportStatus_);

	connect(sources_, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *item) {
		if (item->column() != kSourceColumn && item->column() != kShownColumn) {
			return;
		}
		guarded([&] {
			const std::string uuid = uuidAt(item->row());
			const bool checked = item->checkState() == Qt::Checked;
			if (item->column() == kShownColumn) {
				backend_.setShown(uuid, checked);
				return;
			}
			BufferSettings settings = backend_.settings();
			settings.sources[uuid].selected = checked;
			backend_.setSettings(settings);
		});
		refresh();
	});
	// The current cell stays off the status, so that Space toggles a checkbox: on every cell
	// but the name of a missing source, which has none and where Space does nothing.
	connect(sources_, &QTableWidget::currentCellChanged, this, [this](int row, int column) {
		sourceSettings_->setEnabled(hasSettings(row));
		if (row >= 0 && column == kStatusColumn) {
			sources_->setCurrentCell(row, kShownColumn);
		}
		guarded([this] { updateSourceNote(); });
	});
	connect(sourceSettings_, &QPushButton::clicked, this, [this] { openSourceSettings(sources_->currentRow()); });
	connect(length_, &QSpinBox::valueChanged, this, [this](int value) {
		changeSettings([](BufferSettings &settings,
				  int seconds) { settings.length = std::chrono::seconds(seconds); },
			       value);
	});
	connect(resolution_, &QComboBox::currentIndexChanged, this, [this](int index) {
		changeSettings([](BufferSettings &settings, int chosen) { settings.resolution = resolutionAt(chosen); },
			       index);
	});
	connect(startWithOutputs_, &QCheckBox::toggled, this, [this](bool checked) {
		changeSettings([](BufferSettings &settings, int on) { settings.startWithOutputs = on != 0; },
			       checked ? 1 : 0);
	});
	connect(activateOffAir_, &QCheckBox::toggled, this, [this](bool checked) {
		changeSettings([](BufferSettings &settings, int on) { settings.activateOffAir = on != 0; },
			       checked ? 1 : 0);
	});
	connect(playerPlace_, &QComboBox::currentIndexChanged, this, [this](int index) {
		changeSettings(
			[](BufferSettings &settings, int chosen) {
				settings.playerPlace = chosen == 1 ? PlayerPlace::Window : PlayerPlace::Dock;
			},
			index);
	});
	connect(playerShows_, &QComboBox::currentIndexChanged, this, [this](int index) {
		changeSettings([](BufferSettings &settings, int chosen) { settings.playerShows = showsAt(chosen); },
			       index);
	});
	connect(showPlayer_, &QPushButton::clicked, this, [this] { showPlayerWindow(); });
	connect(advanced_, &QCheckBox::toggled, this, [this](bool checked) {
		changeSettings([](BufferSettings &settings, int on) { settings.showAdvanced = on != 0; },
			       checked ? 1 : 0);
	});
	connect(replayEncoder_, &QComboBox::currentIndexChanged, this, [this](int index) {
		guarded([&] {
			BufferSettings settings = backend_.settings();
			settings.replayEncoder = replayEncoder_->itemData(index).toString().toStdString();
			backend_.setSettings(settings);
		});
		refresh();
	});
	// The advanced settings follow the switch, before the controls after them.
	setTabOrder(advanced_, replayEncoder_);
	setTabOrder(replayEncoder_, otherAdapters_);
	setTabOrder(otherAdapters_, forceH264_);
	setTabOrder(forceH264_, bufferMemory_);
	setTabOrder(bufferMemory_, decodedCache_);
	setTabOrder(decodedCache_, airSettings_);
	setTabOrder(airSettings_, startStop_);
	connect(airSettings_, &QPushButton::clicked, this, [this] { openAirSettings(); });
	connect(decodedCache_, &QSpinBox::valueChanged, this, [this](int value) {
		changeSettings([](BufferSettings &settings, int set) { settings.decodedCacheMiB = set; }, value);
	});
	connect(bufferMemory_, &QSpinBox::valueChanged, this, [this](int value) {
		const int mib = value == 0 ? 0 : std::max(value, kMinBufferMemoryMiB);
		if (mib != value) {
			const QSignalBlocker block(bufferMemory_);
			bufferMemory_->setValue(mib);
		}
		changeSettings([](BufferSettings &settings, int set) { settings.bufferMemoryMiB = set; }, mib);
	});
	connect(otherAdapters_, &QCheckBox::toggled, this, [this](bool checked) {
		changeSettings([](BufferSettings &settings, int on) { settings.allowOtherAdapters = on != 0; },
			       checked ? 1 : 0);
	});
	connect(forceH264_, &QCheckBox::toggled, this, [this](bool checked) {
		changeSettings([](BufferSettings &settings, int on) { settings.forceH264 = on != 0; }, checked ? 1 : 0);
	});
	connect(captureReplay_, &QPushButton::clicked, this, [this] {
		guarded([this] { backend_.captureReplay(); });
		refresh();
	});
	connect(putOnAir_, &QPushButton::clicked, this, [this] {
		guarded([this] { backend_.putOnAir(); });
		refresh();
	});
	connect(putOnAirWithAudio_, &QPushButton::clicked, this, [this] {
		guarded([this] { backend_.putOnAirWithAudio(); });
		refresh();
	});
	connect(takeOffAir_, &QPushButton::clicked, this, [this] {
		guarded([this] { backend_.takeOffAir(); });
		refresh();
	});
	connect(nextAirAudio_, &QComboBox::currentIndexChanged, this, [this] {
		guarded([this] {
			backend_.chooseNextAirAudio(static_cast<AirAudioMode>(nextAirAudio_->currentData().toInt()));
		});
		refresh();
	});
	connect(tagFilter_, &QComboBox::currentIndexChanged, this, [this] {
		// A filter chosen after a capture the list has not shown yet is the user's choice
		// over that capture.
		guarded([this] { lastCaptureSeen_ = std::max(lastCaptureSeen_, backend_.lastCapture()); });
		refresh();
	});
	const auto addTag = [this] {
		const std::string tag = tagName_->text().toStdString();
		bool added = false;
		guarded([&] { added = backend_.tagReplay(backend_.currentReplay(), tag); });
		if (added) {
			tagName_->clear();
		}
		refresh();
	};
	connect(addTag_, &QPushButton::clicked, this, addTag);
	const auto exportCurrent = [this](ExportFormat format) {
		guarded([&] { backend_.exportReplay(backend_.currentReplay(), format); });
		refresh();
	};
	connect(exportMp4_, &QPushButton::clicked, this, [exportCurrent] { exportCurrent(ExportFormat::Mp4); });
	connect(exportReplay_, &QPushButton::clicked, this, [exportCurrent] { exportCurrent(ExportFormat::Replay); });
	connect(tagName_, &QLineEdit::returnPressed, this, addTag);
	connect(removeTag_, &QPushButton::clicked, this, [this] {
		const std::string tag = tagName_->text().toStdString();
		bool removed = false;
		guarded([&] { removed = backend_.untagReplay(backend_.currentReplay(), tag); });
		if (removed) {
			tagName_->clear();
		}
		refresh();
	});
	// The tag the list is filtered by goes from every replay, on disk too, so the dock
	// asks first; not with exec(), for the reason the source settings dialog gives. The
	// list then shows every replay again.
	connect(deleteTag_, &QPushButton::clicked, this, [this] {
		const QString tag = tagFilter_->currentData().toString();
		if (tag.isEmpty()) {
			return;
		}
		auto *question = new QMessageBox(QMessageBox::Question, text_("Dock.DeleteTag"),
						 text_("Dock.DeleteTag.Question").arg(tag),
						 QMessageBox::Yes | QMessageBox::No, this);
		question->setObjectName("deleteTagQuestion");
		question->setTextFormat(Qt::PlainText);
		question->setDefaultButton(QMessageBox::No);
		question->setAttribute(Qt::WA_DeleteOnClose);
		connect(question, &QMessageBox::finished, this, [this, tag](int answer) {
			if (answer == QMessageBox::Yes) {
				guarded([&] { backend_.deleteTag(tag.toStdString()); });
			}
			refresh();
		});
		question->open();
	});
	// Moving through the list with the keyboard picks as a click does, and a click on the
	// row already current picks it again after a capture the list has not shown yet. The
	// list is refreshed once the view is done with the event, since a rebuild inside it
	// would leave the view selecting the row now under the pointer.
	const auto pick = [this](QListWidgetItem *item, bool clicked) {
		if (!item) {
			return;
		}
		guarded([&] {
			const uint64_t id = item->data(Qt::UserRole).toULongLong();
			const uint64_t current = backend_.currentReplay();
			// A replay captured during the press is the one to show next, over the click
			// that ends it.
			const bool capturedDuringPress = clicked && currentAtPress_ && current != *currentAtPress_;
			if (id != 0 && id != current && !capturedDuringPress) {
				backend_.pickReplay(id);
			}
		});
		if (clicked) {
			currentAtPress_.reset();
		}
		if (!refreshQueued_) {
			refreshQueued_ = true;
			QMetaObject::invokeMethod(
				this,
				[this] {
					refreshQueued_ = false;
					refresh();
				},
				Qt::QueuedConnection);
		}
	};
	connect(replays_, &QListWidget::currentItemChanged, this, [pick](QListWidgetItem *item) { pick(item, false); });
	connect(replays_, &QListWidget::itemClicked, this, [pick](QListWidgetItem *item) { pick(item, true); });
	connect(startStop_, &QPushButton::clicked, this, [this] {
		guarded([this] { backend_.toggleRunning(); });
		refresh();
	});

	// OBS adds docks hidden; a hidden dock has nothing to show but the player's window.
	auto *timer = new QTimer(this);
	connect(timer, &QTimer::timeout, this, [this] {
		if (isVisible()) {
			refresh();
		} else if ((playerWindow_ && playerWindow_->isVisible()) ||
			   (mainWindow_ && mainWindow_->isVisible() &&
			    backend_.collectionsOpened() != collectionsSeen_)) {
			guarded([this] { updatePlayer(backend_.settings()); });
		}
	});
	timer->start(1000);
	refresh();
}

void TapeloopDock::refresh()
{
	// What the operator acts on during a match comes first.
	refreshPart(Part::StartStop, [this] { updateStartStop(); });
	refreshPart(Part::AirStatus, [this] { updateAirStatus(); });
	refreshPart(Part::NextAirAudio, [this] { updateNextAirAudio(); });
	refreshPart(Part::MutedForReplay, [this] { updateMutedForReplay(); });
	refreshPart(Part::Sources, [this] {
		const std::vector<DockSource> sources = backend_.sources();
		std::vector<std::string> uuids;
		std::vector<std::string> names;
		std::vector<bool> missing;
		for (const DockSource &source : sources) {
			uuids.push_back(source.uuid);
			names.push_back(source.name);
			missing.push_back(source.missing);
		}
		if (uuids != shownUuids_ || names != shownNames_ || missing != shownMissing_) {
			rebuildSources(sources);
			shownUuids_ = std::move(uuids);
			shownNames_ = std::move(names);
			shownMissing_ = std::move(missing);
		} else {
			updateSources(sources);
			updateSourceNote();
		}
	});
	refreshPart(Part::Settings, [this] {
		const BufferSettings settings = backend_.settings();
		const QSignalBlocker blockLength(length_);
		const QSignalBlocker blockResolution(resolution_);
		const QSignalBlocker blockStart(startWithOutputs_);
		const QSignalBlocker blockActivate(activateOffAir_);
		const QSignalBlocker blockForceH264(forceH264_);
		const QSignalBlocker blockEncoder(replayEncoder_);
		const QSignalBlocker blockOtherAdapters(otherAdapters_);
		const QSignalBlocker blockAdvanced(advanced_);
		const QSignalBlocker blockCache(decodedCache_);
		const QSignalBlocker blockMemory(bufferMemory_);
		const QSignalBlocker blockPlace(playerPlace_);
		const QSignalBlocker blockShows(playerShows_);
		// A value being typed is not overwritten.
		if (!length_->hasFocus()) {
			length_->setValue(seconds(settings.length));
		}
		resolution_->setCurrentIndex(indexOfResolution(settings.resolution));
		startWithOutputs_->setChecked(settings.startWithOutputs);
		activateOffAir_->setChecked(settings.activateOffAir);
		updateReplayAudio(settings.replayAudio);
		forceH264_->setChecked(settings.forceH264);
		// A chosen encoder decides the codec itself.
		forceH264_->setEnabled(settings.replayEncoder.empty());
		otherAdapters_->setChecked(settings.allowOtherAdapters);
		advanced_->setChecked(settings.showAdvanced);
		playerPlace_->setCurrentIndex(settings.playerPlace == PlayerPlace::Window ? 1 : 0);
		playerShows_->setCurrentIndex(indexOfShows(settings.playerShows));
		refreshPart(Part::Player, [&] { updatePlayer(settings); });
		advancedSettings_->setVisible(settings.showAdvanced);
		refreshPart(Part::DecodedCache, [&] { updateDecodedCache(settings.decodedCacheMiB); });
		refreshPart(Part::Memory, [&] { updateMemory(settings.bufferMemoryMiB); });
		// The encoders are looked up only while the advanced settings show them.
		if (settings.showAdvanced) {
			refreshPart(Part::Encoders, [&] { updateEncoders(settings.replayEncoder); });
		}
	});
	refreshPart(Part::Replays, [this] { updateReplays(); });
	refreshPart(Part::Exports, [this] { updateExports(); });
	refreshPart(Part::DecodeNote, [this] { updateDecodeNote(); });
}

template<typename Update> void TapeloopDock::refreshPart(Part part, Update &&update) noexcept
{
	try {
		update();
		reported_[static_cast<size_t>(part)] = false;
	} catch (const std::exception &error) {
		reportFailure(part, error.what());
	} catch (...) {
		reportFailure(part, "unknown error");
	}
}

const char *TapeloopDock::partName(Part part)
{
	switch (part) {
	case Part::StartStop:
		return "the start and stop button";
	case Part::AirStatus:
		return "the air status";
	case Part::NextAirAudio:
		return "the audio of the next airing";
	case Part::MutedForReplay:
		return "the sources muted for the replay";
	case Part::Sources:
		return "the sources";
	case Part::Settings:
		return "the settings";
	case Part::Player:
		return "the replay player";
	case Part::DecodedCache:
		return "the memory for smooth reverse";
	case Part::Memory:
		return "the memory for buffers";
	case Part::Encoders:
		return "the list of encoders";
	case Part::Replays:
		return "the replays";
	case Part::Exports:
		return "the exports";
	case Part::DecodeNote:
		return "the note about decoding";
	}
	return "one of its parts";
}

void TapeloopDock::reportFailure(Part part, const char *reason) noexcept
{
	bool &reported = reported_[static_cast<size_t>(part)];
	if (reported) {
		return;
	}
	guarded([&] {
		backend_.log(std::string("The dock could not update ") + partName(part) + ": " + reason);
		reported = true;
	});
}

void TapeloopDock::updateStartStop()
{
	startStop_->setText(backend_.running() ? text_("Dock.Stop") : text_("Dock.Start"));
	const bool enabled = backend_.manualControlEnabled();
	startStop_->setEnabled(enabled);
	startStop_->setToolTip(enabled ? QString() : text_("Dock.FollowsOutputs"));
	followsOutputs_->setVisible(!enabled);
}

TapeloopDock::~TapeloopDock()
{
	// The main window owns the player's window and may outlive the dock.
	deletePlayerWindow();
}

void TapeloopDock::deletePlayerWindow()
{
	playerMoved_->stop();
	if (playerWindow_) {
		playerWindow_->removeEventFilter(this);
		delete playerWindow_.data();
	}
}

void TapeloopDock::updatePlayer(const BufferSettings &settings)
{
	const bool inWindow = settings.playerPlace == PlayerPlace::Window;
	showPlayer_->setVisible(inWindow);
	// OBS adds docks hidden, before its main window shows. The player waits for what
	// holds it: the dock, or for its own window the main window, which then opens it with
	// the dock closed.
	const QWidget *holder = inWindow && mainWindow_ ? mainWindow_ : this;
	// Each scene collection starts with a window of its own, so it opens even if the user
	// closed the last one, and nothing of where that one stood is kept in this collection.
	// With OBS in the tray the last one stays until the new one can open.
	const uint64_t collections = backend_.collectionsOpened();
	if (collections != collectionsSeen_ && (!inWindow || holder->isVisible())) {
		collectionsSeen_ = collections;
		deletePlayerWindow();
	}
	if (!inWindow && playerWindow_) {
		playerWindow_->hide();
	}
	if (!holder->isVisible()) {
		return;
	}
	if (inWindow && playerWindow_ && settings.playerGeometry != playerGeometry_) {
		restorePlayerGeometry(settings.playerGeometry);
	}
	if (player_ && player_->shows() == settings.playerShows && playerPlaced_ == settings.playerPlace) {
		player_->refresh();
		return;
	}
	// Only a player moving into the window opens it; one the user closed stays closed.
	const bool opens = !player_ || playerPlaced_ != PlayerPlace::Window;
	delete player_.data();
	playerPlaced_ = settings.playerPlace;
	if (!inWindow) {
		player_ = new MiniPlayer(backend_, text_, settings.playerShows, playerSlot_);
		playerSlot_->layout()->addWidget(player_);
		// A layout shows a widget added to a visible parent only on the next pass of the
		// event loop, and the controls are reached as soon as they are built.
		player_->show();
		playerSlot_->show();
		return;
	}
	playerSlot_->hide();
	if (!playerWindow_) {
		playerWindow_ = new QWidget(mainWindow_ ? mainWindow_ : this, Qt::Tool);
		playerWindow_->setObjectName("playerWindow");
		// It opens on its own after a collection change, maybe while the user types. Qt reads
		// this when it creates the native window; showPlayerWindow() still activates it.
		playerWindow_->setAttribute(Qt::WA_ShowWithoutActivating);
		playerWindow_->setWindowTitle(text_("Dock.Player.Window"));
		new QVBoxLayout(playerWindow_);
		if (!restorePlayerGeometry(settings.playerGeometry)) {
			playerWindow_->resize(playerWindow_->sizeHint());
		}
		playerWindow_->installEventFilter(this);
	}
	player_ = new MiniPlayer(backend_, text_, settings.playerShows, playerWindow_);
	playerWindow_->layout()->addWidget(player_);
	player_->show();
	if (opens) {
		playerWindow_->show();
	}
}

void TapeloopDock::showPlayerWindow()
{
	if (!playerWindow_) {
		return;
	}
	playerWindow_->show();
	playerWindow_->raise();
	playerWindow_->activateWindow();
}

bool TapeloopDock::restorePlayerGeometry(const std::string &geometry)
{
	playerGeometry_ = geometry;
	return playerWindow_->restoreGeometry(QByteArray::fromBase64(QByteArray::fromStdString(geometry)));
}

void TapeloopDock::savePlayerGeometry()
{
	if (!playerWindow_) {
		return;
	}
	guarded([this] {
		// The window is still the last collection's; updatePlayer() replaces it.
		if (backend_.collectionsOpened() != collectionsSeen_) {
			return;
		}
		BufferSettings settings = backend_.settings();
		// Another collection is still loading: its place is not this window's.
		if (settings.playerGeometry != playerGeometry_) {
			restorePlayerGeometry(settings.playerGeometry);
			return;
		}
		std::string geometry = playerWindow_->saveGeometry().toBase64().toStdString();
		if (geometry != settings.playerGeometry) {
			settings.playerGeometry = geometry;
			backend_.setSettings(settings);
			playerGeometry_ = std::move(geometry);
		}
	});
}

void TapeloopDock::showEvent(QShowEvent *event)
{
	QWidget::showEvent(event);
	refresh();
}

bool TapeloopDock::eventFilter(QObject *watched, QEvent *event)
{
	if (watched == mainWindow_) {
		if (event->type() == QEvent::Show) {
			// Once the main window is on screen, for the player's window to open over it.
			QTimer::singleShot(0, this, [this] { guarded([this] { updatePlayer(backend_.settings()); }); });
		}
		return QWidget::eventFilter(watched, event);
	}
	if (watched == playerWindow_) {
		switch (event->type()) {
		case QEvent::Move:
		case QEvent::Resize:
			// Kept once it stops moving, so that a drag saves the collection once.
			if (playerWindow_->isVisible()) {
				playerMoved_->start();
			}
			break;
		case QEvent::Close:
			playerMoved_->stop();
			savePlayerGeometry();
			break;
		default:
			break;
		}
		return QWidget::eventFilter(watched, event);
	}
	if (watched == sources_ && event->type() == QEvent::KeyPress) {
		const int key = static_cast<QKeyEvent *>(event)->key();
		if (key == Qt::Key_Return || key == Qt::Key_Enter) {
			openSourceSettings(sources_->currentRow());
			return true;
		}
	}
	// A dialog that opens during a press takes its release, and the pointer may never come
	// back over the list to end it.
	if (watched == replays_ && event->type() == QEvent::FocusOut) {
		leftButtonHeld_ = false;
	}
	if (watched == replays_->viewport()) {
		const QEvent::Type type = event->type();
		if (type == QEvent::MouseButtonPress || type == QEvent::MouseButtonDblClick ||
		    type == QEvent::MouseButtonRelease) {
			// Qt makes the row under any button current, and the list has no menu, so only
			// the left button picks.
			if (static_cast<QMouseEvent *>(event)->button() != Qt::LeftButton) {
				return true;
			}
			leftButtonHeld_ = type != QEvent::MouseButtonRelease;
			// The second press of a double click ends in a click too.
			if (type != QEvent::MouseButtonRelease) {
				currentAtPress_.reset();
				guarded([this] { currentAtPress_ = backend_.currentReplay(); });
			}
			// The second press of a double click comes after the first click's refresh,
			// which can have put another replay under the pointer; the first click
			// picked already.
			if (type == QEvent::MouseButtonDblClick) {
				return true;
			}
		}
		if (type == QEvent::MouseMove) {
			if (static_cast<QMouseEvent *>(event)->buttons() & Qt::LeftButton) {
				// Dragging would make the row under the pointer current, which another one
				// is once Qt scrolls a row pressed at the edge into view.
				return true;
			}
			// A release that never came, as when a dialog opened during the press.
			leftButtonHeld_ = false;
		}
	}
	return QWidget::eventFilter(watched, event);
}

void TapeloopDock::rebuildSources(const std::vector<DockSource> &sources)
{
	const QSignalBlocker block(sources_);
	const int currentRow = sources_->currentRow();
	const std::string current = currentRow >= 0 && static_cast<size_t>(currentRow) < shownUuids_.size()
					    ? shownUuids_[static_cast<size_t>(currentRow)]
					    : std::string();

	sources_->setRowCount(static_cast<int>(sources.size()));
	int restored = -1;
	for (size_t i = 0; i < sources.size(); ++i) {
		const int row = static_cast<int>(i);
		const bool missing = sources[i].missing;
		auto *name = new QTableWidgetItem(shownSourceName(sources[i].name, text_));
		// A missing source cannot be captured, so it has no checkbox for it.
		name->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsDragEnabled |
			       (missing ? Qt::NoItemFlags : Qt::ItemIsUserCheckable));
		if (!missing) {
			name->setData(Qt::AccessibleDescriptionRole, text_("Dock.Source.Capture.Description"));
		}
		// As bytes: the key of a missing source comes from a file and may not be UTF-8.
		name->setData(Qt::UserRole, QByteArray::fromStdString(sources[i].uuid));
		sources_->setItem(row, kSourceColumn, name);
		auto *shown = new QTableWidgetItem;
		shown->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable |
				Qt::ItemIsDragEnabled);
		sources_->setItem(row, kShownColumn, shown);
		auto *status = new QTableWidgetItem;
		status->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsDragEnabled);
		sources_->setItem(row, kStatusColumn, status);
		if (!current.empty() && sources[i].uuid == current) {
			restored = row;
		}
	}
	updateSources(sources);

	// The current row follows its source, not its position.
	if (restored >= 0) {
		sources_->setCurrentCell(restored, kSourceColumn);
	} else {
		sources_->setCurrentCell(-1, -1);
	}
	sourceSettings_->setEnabled(restored >= 0 && !sources[static_cast<size_t>(restored)].missing);
	updateSourceNote();
}

void TapeloopDock::updateSources(const std::vector<DockSource> &sources)
{
	const QSignalBlocker block(sources_);
	for (size_t i = 0; i < sources.size() && static_cast<int>(i) < sources_->rowCount(); ++i) {
		const int row = static_cast<int>(i);
		sources_->item(row, kShownColumn)->setCheckState(sources[i].shown ? Qt::Checked : Qt::Unchecked);
		QTableWidgetItem *status = sources_->item(row, kStatusColumn);
		if (sources[i].missing) {
			status->setText(text_("Dock.Status.Missing"));
			status->setIcon(style()->standardIcon(QStyle::SP_MessageBoxInformation));
			status->setToolTip(text_("Dock.Status.Missing.Tooltip"));
			status->setData(Qt::AccessibleDescriptionRole, text_("Dock.Status.Missing.Tooltip"));
			continue;
		}
		sources_->item(row, kSourceColumn)->setCheckState(sources[i].selected ? Qt::Checked : Qt::Unchecked);
		status->setText(statusText(sources[i]));
		// Left out of activation explains waiting for a picture too, so it takes its place,
		// but not the memory or the size.
		QString note;
		const char *notStarted = sources[i].selected ? notStartedNote(sources[i].state) : nullptr;
		if (sources[i].selected && sources[i].activationLeftOut &&
		    (!notStarted || sources[i].state == SourceState::Waiting)) {
			note = text_("Dock.Status.NotActivated.Tooltip");
		} else if (notStarted) {
			note = text_(notStarted);
		}
		const char *path = nullptr;
		if (sources[i].selected && sources[i].state == SourceState::Running) {
			switch (sources[i].encoderPath) {
			case EncoderPath::Texture:
				break;
			case EncoderPath::Readback:
				path = readbackNote(sources[i].readbackReason);
				break;
			case EncoderPath::Software:
				path = sources[i].chosenEncoder ? "Dock.Status.SoftwareChosen.Tooltip"
								: "Dock.Status.Software.Tooltip";
				break;
			}
		}
		if (path) {
			note += (note.isEmpty() ? QString() : QStringLiteral("\n\n")) + text_(path);
			// Only another card is a choice the automatic order would have made otherwise.
			if (sources[i].chosenEncoder && sources[i].encoderPath == EncoderPath::Readback &&
			    sources[i].readbackReason == ReadbackReason::OtherAdapter) {
				note += QStringLiteral(" ") + text_("Dock.Status.ReadbackChosen.Tooltip");
			}
		}
		if (sources[i].selected && sources[i].state == SourceState::Running && sources[i].choiceSkipped) {
			note += (note.isEmpty() ? QString() : QStringLiteral("\n\n")) +
				text_("Dock.Status.ChoiceSkipped.Tooltip");
		}
		if (sources[i].selected && sources[i].state == SourceState::Running && sources[i].budgetLimited) {
			note += (note.isEmpty() ? QString() : QStringLiteral("\n\n")) +
				text_("Dock.Status.BudgetLimited.Tooltip");
			if (backend_.replayTakesMemory()) {
				note += QStringLiteral(" ") + text_("Dock.ReplayTakesMemory");
			}
		}
		if (sources[i].selected && sources[i].hevcFailed) {
			// The states of a buffer that has not started say what to do themselves.
			const bool ended = sources[i].state == SourceState::Failed ||
					   sources[i].state == SourceState::Stopped;
			note += (note.isEmpty() ? QString() : QStringLiteral("\n\n")) +
				text_(ended ? "Dock.Status.HevcFailed.Tooltip" : "Dock.Status.HevcFallback.Tooltip");
		}
		if (sources[i].selected && sources[i].state == SourceState::Running && sources[i].lowVideoMemory) {
			note += (note.isEmpty() ? QString() : QStringLiteral("\n\n")) +
				text_("Dock.Status.LowVideoMemory.Tooltip");
		}
		status->setIcon(note.isEmpty() ? QIcon() : style()->standardIcon(QStyle::SP_MessageBoxInformation));
		status->setToolTip(note);
		// Assistive technology does not get the tooltip of a cell.
		status->setData(Qt::AccessibleDescriptionRole, note);
	}
}

void TapeloopDock::updateSourceNote()
{
	const QTableWidgetItem *status = sources_->item(sources_->currentRow(), kStatusColumn);
	const QString note = status ? status->toolTip() : QString();
	if (sourceNote_->text() != note) {
		sourceNote_->setText(note);
	}
	sourceNote_->setVisible(!note.isEmpty());
}

QString TapeloopDock::statusText(const DockSource &source) const
{
	if (!source.selected) {
		return {};
	}
	switch (source.state) {
	case SourceState::Running:
		return withHeld(text_("Dock.Status.Running"), source.buffered, source.bytes);
	case SourceState::Failed:
		return text_("Dock.Status.Failed");
	case SourceState::Waiting:
		return text_("Dock.Status.Waiting");
	case SourceState::WaitingForVideoMemory:
		return text_("Dock.Status.WaitingForVideoMemory");
	case SourceState::NoVideoMemory:
		return text_("Dock.Status.NoVideoMemory");
	case SourceState::TooLarge:
		return text_("Dock.Status.TooLarge");
	case SourceState::Stopped:
		break;
	}
	return text_("Dock.Status.Stopped");
}

void TapeloopDock::updateReplays()
{
	// The filter offers every tag, rebuilt when they change and never while it is open.
	const std::vector<std::string> tags = backend_.replayTags();
	if (tags != shownTags_ && !tagFilter_->view()->isVisible()) {
		const QString chosen = tagFilter_->currentData().toString();
		const QSignalBlocker block(tagFilter_);
		tagFilter_->clear();
		tagFilter_->addItem(text_("Dock.TagFilter.All"), QString());
		for (const std::string &tag : tags) {
			tagFilter_->addItem(QString::fromStdString(tag), QString::fromStdString(tag));
		}
		tagFilter_->setCurrentIndex(std::max(tagFilter_->findData(chosen), 0));
		shownTags_ = tags;
	}
	// A replay just captured is the one to show next and carries no tag yet, so a filter
	// would hide it; unless a replay was picked since, which is the one to show then.
	const uint64_t current = backend_.currentReplay();
	const uint64_t lastCapture = backend_.lastCapture();
	if (lastCapture > lastCaptureSeen_) {
		lastCaptureSeen_ = lastCapture;
		if (current == lastCapture) {
			const QSignalBlocker block(tagFilter_);
			tagFilter_->setCurrentIndex(0);
		}
	}

	const std::vector<DockReplay> replays = backend_.replays(tagFilter_->currentData().toString().toStdString());
	// A row per replay, after a row naming its broadcast; those rows hold id 0.
	std::vector<uint64_t> ids;
	std::vector<QString> texts;
	std::vector<QString> tips;
	std::vector<bool> damaged;
	std::vector<uint64_t> storedReplays;
	for (size_t i = 0; i < replays.size(); ++i) {
		const DockReplay &replay = replays[i];
		if (replay.state == ReplayState::Stored) {
			storedReplays.push_back(replay.id);
		}
		if (!replay.broadcast.empty() && (i == 0 || replays[i - 1].broadcast != replay.broadcast)) {
			ids.push_back(0);
			texts.push_back(shownName(replay.broadcast));
			tips.emplace_back();
			damaged.push_back(false);
		}
		const QDateTime captured = QDateTime::fromMSecsSinceEpoch(
			std::chrono::duration_cast<std::chrono::milliseconds>(replay.capturedAt.time_since_epoch())
				.count());
		const QString time = captured.toString(QStringLiteral("HH:mm:ss"));
		const QString sources = QString::number(static_cast<qulonglong>(replay.sources));
		QString text;
		QString tip;
		switch (replay.state) {
		case ReplayState::Writing:
			text = text_("Dock.Replay.Saving").arg(time, sources);
			break;
		case ReplayState::Stored:
			text = text_("Dock.Replay").arg(time, sources);
			break;
		case ReplayState::NotSaved:
			text = text_("Dock.Replay.NotSaved").arg(time, sources);
			tip = text_("Dock.Replay.NotSaved.Tooltip");
			break;
		case ReplayState::Damaged:
			text = text_("Dock.Replay.Damaged").arg(shownName(replay.fileName));
			tip = text_("Dock.Replay.Damaged.Tooltip");
			break;
		}
		for (const std::string &tag : replay.tags) {
			text += QStringLiteral(" #") + QString::fromStdString(tag);
		}
		ids.push_back(replay.id);
		texts.push_back(std::move(text));
		tips.push_back(std::move(tip));
		damaged.push_back(replay.state == ReplayState::Damaged);
	}
	// Never while the left button is held on the list: moving the pointer then makes the
	// row under it current, which after a rebuild can be another replay.
	if (!leftButtonHeld_ && (ids != shownReplays_ || texts != shownReplayTexts_ || tips != shownReplayTips_)) {
		const QSignalBlocker block(replays_);
		replays_->clear();
		for (size_t i = 0; i < ids.size(); ++i) {
			auto *item = new QListWidgetItem(texts[i], replays_);
			item->setData(Qt::UserRole, static_cast<qulonglong>(ids[i]));
			if (ids[i] == 0) {
				// A heading, which can be neither selected nor made current.
				item->setFlags(Qt::NoItemFlags);
				QFont font = item->font();
				font.setBold(true);
				item->setFont(font);
			}
			if (!tips[i].isEmpty()) {
				item->setToolTip(tips[i]);
			}
			// A damaged replay cannot be picked, and the arrow keys go past it as they go
			// past a heading.
			if (damaged[i]) {
				item->setFlags(Qt::NoItemFlags);
			}
		}
		shownReplays_ = std::move(ids);
		shownReplayTexts_ = std::move(texts);
		shownReplayTips_ = std::move(tips);
	}
	// The replay that goes on air next is the one selected, and the one a tag goes on,
	// which has to be in sight.
	const auto shown = current == 0 ? shownReplays_.end()
					: std::find(shownReplays_.begin(), shownReplays_.end(), current);
	const bool listed = shown != shownReplays_.end();
	const QSignalBlocker block(replays_);
	// Cleared through the view rather than with setCurrentRow(-1), so that the view keeps
	// no current row when it gains focus instead of making its first row current, which
	// would pick that replay.
	replays_->setCurrentIndex(listed ? replays_->model()->index(static_cast<int>(shown - shownReplays_.begin()), 0)
					 : QModelIndex());
	putOnAir_->setEnabled(listed);
	putOnAirWithAudio_->setEnabled(listed);
	addTag_->setEnabled(listed);
	removeTag_->setEnabled(listed);
	tagName_->setEnabled(listed);
	// Only what is on disk exports.
	const bool stored = listed &&
			    std::find(storedReplays.begin(), storedReplays.end(), current) != storedReplays.end();
	exportMp4_->setVisible(backend_.canExport(ExportFormat::Mp4));
	exportMp4_->setEnabled(stored);
	exportReplay_->setEnabled(stored);
	deleteTag_->setEnabled(!tagFilter_->currentData().toString().isEmpty());
}

void TapeloopDock::updateMemory(int64_t settingMiB)
{
	const uint64_t physical = backend_.physicalMemory();
	// Unknown memory sets no limit of its own, so any amount may be set. A setting made on
	// a computer with more memory, which travels with the scene collection, shows as it is.
	const uint64_t most = std::max(physical == 0 ? uint64_t{1} << 24 : physical >> 20,
				       static_cast<uint64_t>(std::max<int64_t>(settingMiB, 0)));
	const int maximum = static_cast<int>(std::min<uint64_t>(most, std::numeric_limits<int>::max()));
	const QString automatic =
		physical == 0 ? text_("Dock.BufferMemory.AutomaticUnknown")
			      : text_("Dock.BufferMemory.Automatic").arg(automaticBufferBudget(physical) >> 20);
	// Either one rewrites the text being typed, so they are set only when they change.
	if (bufferMemory_->maximum() != maximum) {
		bufferMemory_->setRange(0, maximum);
	}
	if (bufferMemory_->specialValueText() != automatic) {
		bufferMemory_->setSpecialValueText(automatic);
	}
	// A value being typed is not overwritten.
	if (!bufferMemory_->hasFocus()) {
		bufferMemory_->setValue(static_cast<int>(std::min<int64_t>(settingMiB, bufferMemory_->maximum())));
	}
	memoryWarning_->setVisible(budgetAboveSafeShare(bufferBudget(settingMiB, physical), physical));

	// Said before the buffers start too, from what a start would give them.
	const uint64_t needed = backend_.memoryNeeded();
	const uint64_t budget = backend_.memoryBudget();
	memoryShort_->setVisible(needed > budget);
	if (needed > budget) {
		QString text = text_("Dock.MemoryShort")
				       .arg(QString::number((needed + (uint64_t{1} << 20) - 1) >> 20))
				       .arg(QString::number(budget >> 20));
		if (backend_.replayTakesMemory()) {
			text += QStringLiteral(" ") + text_("Dock.ReplayTakesMemory");
		}
		memoryShort_->setText(text);
	}
	writesDropped_->setVisible(backend_.writesDropped());
}

void TapeloopDock::updateDecodedCache(int64_t settingMiB)
{
	const DecodedCacheBounds bounds = backend_.decodedCacheBounds();
	const int least = static_cast<int>(bounds.leastMiB);
	const int most = static_cast<int>(bounds.mostMiB);
	// Setting the range rewrites the text being typed, so it is set only when it changes.
	if (decodedCache_->minimum() != least || decodedCache_->maximum() != most) {
		decodedCache_->setRange(least, most);
	}
	// A setting made on a computer with more memory shows as what this one uses of it, and
	// stays as it was until another is entered here.
	if (!decodedCache_->hasFocus()) {
		decodedCache_->setValue(static_cast<int>(std::clamp<int64_t>(settingMiB, least, most)));
	}
}

void TapeloopDock::updateExports()
{
	const std::vector<DockExport> exports = backend_.exports();
	const DockExport *active = nullptr;
	size_t waiting = 0;
	for (const DockExport &export_ : exports) {
		if (export_.state == DockExport::State::Running) {
			active = &export_;
		} else if (export_.state == DockExport::State::Waiting) {
			++waiting;
		}
	}
	// Between two exports the next one has not started yet.
	for (auto it = exports.begin(); !active && it != exports.end(); ++it) {
		if (it->state == DockExport::State::Waiting) {
			active = &*it;
			--waiting;
		}
	}
	QString text;
	if (active) {
		const QString name = shownName(active->name);
		const QString percent =
			QString::number(static_cast<int>(std::clamp(active->progress, 0.0, 1.0) * 100.0));
		// In one call each, so that a name with %2 in it is not taken for a placeholder.
		text = waiting == 0 ? text_("Dock.Export.Running").arg(name, percent)
				    : text_("Dock.Export.Waiting")
					      .arg(name, percent, QString::number(static_cast<qulonglong>(waiting)));
	} else if (!exports.empty()) {
		// None runs or waits, so the one asked for last is the one that finished last.
		const DockExport &last = exports.back();
		const QString name = shownName(last.name);
		text = last.state == DockExport::State::Done
			       ? text_("Dock.Export.Done").arg(name, shownName(last.folder))
			       : text_("Dock.Export.Failed").arg(name, shownName(last.error));
	}
	text = breakLongWords(text);
	exportStatus_->setVisible(!text.isEmpty());
	if (exportStatus_->text() != text) {
		exportStatus_->setText(text);
	}
}

void TapeloopDock::updateDecodeNote()
{
	const char *note = fallbackNote(backend_.player().fallback);
	const QString text = note ? text_(note) : QString();
	decodeNote_->setVisible(note != nullptr);
	if (decodeNoteText_->text() != text) {
		decodeNoteText_->setText(text);
	}
}

void TapeloopDock::updateAirStatus()
{
	QStringList lines;
	switch (backend_.airRefusal()) {
	case AirRefusal::None:
		break;
	case AirRefusal::ChannelBusy:
		lines << text_("Dock.Air.ChannelBusy");
		break;
	case AirRefusal::Unreadable:
		lines << text_("Dock.Air.Unreadable");
		break;
	case AirRefusal::Damaged:
		lines << text_("Dock.Air.Damaged");
		break;
	case AirRefusal::CannotPlay:
		lines << text_("Dock.Air.CannotPlay");
		break;
	case AirRefusal::AlreadyOnAir:
		lines << text_("Dock.Air.AlreadyOnAir");
		break;
	case AirRefusal::NotReady:
		lines << text_("Dock.Air.NotReady");
		break;
	}
	// A replay that turns out after its intro to have nothing to show gets both, and only
	// the refusal is true of it. What the replay on air cannot play is true beside the refusal
	// of another.
	const AirSilence silence = backend_.airSilence();
	if (const char *key = silenceText(silence); key && (lines.isEmpty() || silence == AirSilence::UnplayablePart)) {
		lines << text_(key);
	}
	const auto fileName = [](const std::string &path) {
		return QFileInfo(shownName(path)).fileName();
	};
	const std::string intro = backend_.missingIntro();
	if (!intro.empty()) {
		lines << text_("Dock.Air.IntroMissing").arg(fileName(intro));
	}
	const std::string outro = backend_.missingOutro();
	if (!outro.empty()) {
		lines << text_("Dock.Air.OutroMissing").arg(fileName(outro));
	}
	const std::string unplayableIntro = backend_.unplayableIntro();
	if (!unplayableIntro.empty()) {
		lines << text_("Dock.Air.IntroUnplayable").arg(fileName(unplayableIntro));
	}
	const std::string unplayableOutro = backend_.unplayableOutro();
	if (!unplayableOutro.empty()) {
		lines << text_("Dock.Air.OutroUnplayable").arg(fileName(unplayableOutro));
	}
	const QString text = breakLongWords(lines.join('\n'));
	airStatus_->setVisible(!text.isEmpty());
	if (airStatus_->text() != text) {
		airStatus_->setText(text);
	}
}

void TapeloopDock::updateNextAirAudio()
{
	const QSignalBlocker block(nextAirAudio_);
	nextAirAudio_->setCurrentIndex(nextAirAudio_->findData(static_cast<int>(backend_.nextAirAudio())));
	nextAirAudio_->setEnabled(backend_.replayAudioSupported());
}

void TapeloopDock::updateMutedForReplay()
{
	mutedForReplay_->setSources(backend_.mutedForReplay());
}

void TapeloopDock::updateReplayAudio(const ReplayAudioSource &chosen)
{
	const bool supported = backend_.replayAudioSupported();
	noAudioSource_->setVisible(supported && !chosen.chosen());
	QString held;
	const char *trouble = nullptr;
	if (supported && chosen.chosen()) {
		const DockReplayAudio audio = backend_.replayAudio();
		// The figures of the sources show only while they run too.
		if (backend_.running()) {
			held = withHeld(text_(audio.gaps ? "Dock.ReplayAudio.Gaps" : "Dock.ReplayAudio"),
					audio.buffered, audio.bytes);
		}
		if (backend_.noReplayAudioReceived()) {
			trouble = "Dock.Air.NoAudioReceived";
		} else if (audio.notKept) {
			trouble = "Dock.Air.AudioNotKept";
		}
	}
	replayAudio_->setText(held);
	replayAudio_->setVisible(!held.isEmpty());

	QString text;
	if (trouble) {
		text = breakLongWords(text_(trouble).arg(cutName(shownSourceName(chosen.name, text_))));
	}
	noReplayAudio_->setVisible(!text.isEmpty());
	if (noReplayAudioText_->text() != text) {
		noReplayAudioText_->setText(text);
	}
}

void TapeloopDock::updateEncoders(const std::string &chosen)
{
	// Not while its list is open, which would move the user off the row they are on.
	if (replayEncoder_->view()->isVisible()) {
		return;
	}
	// OBS may load more encoders, so the list is checked each time and rebuilt when it
	// changes; a choice no longer offered stays, under its id, until another is picked.
	std::vector<std::pair<std::string, std::string>> encoders;
	for (EncoderChoice &choice : backend_.encoderChoices()) {
		encoders.emplace_back(std::move(choice.id), std::move(choice.name));
	}
	const bool offered = chosen.empty() || std::any_of(encoders.begin(), encoders.end(), [&](const auto &encoder) {
				     return encoder.first == chosen;
			     });
	if (!offered) {
		encoders.emplace_back(chosen, chosen);
	}
	if (encoders != shownEncoders_) {
		replayEncoder_->clear();
		replayEncoder_->addItem(text_("Dock.ReplayEncoder.Automatic"), QString());
		for (const auto &[id, name] : encoders) {
			replayEncoder_->addItem(QString::fromStdString(name), QString::fromStdString(id));
		}
		shownEncoders_ = std::move(encoders);
	}
	replayEncoder_->setCurrentIndex(replayEncoder_->findData(QString::fromStdString(chosen)));
}

void TapeloopDock::changeSettings(void (*change)(BufferSettings &, int), int value)
{
	guarded([&] {
		BufferSettings settings = backend_.settings();
		change(settings, value);
		backend_.setSettings(settings);
	});
	refresh();
}

void TapeloopDock::moveSource(int from, int to)
{
	if (from < 0 || to < 0 || from >= sources_->rowCount() || to >= sources_->rowCount()) {
		return;
	}
	guarded([&] { backend_.moveSource(uuidAt(from), uuidAt(to)); });
	refresh();
}

std::string TapeloopDock::uuidAt(int row) const
{
	return sources_->item(row, kSourceColumn)->data(Qt::UserRole).toByteArray().toStdString();
}

bool TapeloopDock::hasSettings(int row) const
{
	return row >= 0 && static_cast<size_t>(row) < shownMissing_.size() && !shownMissing_[static_cast<size_t>(row)];
}

void TapeloopDock::openSourceSettings(int row)
{
	if (row >= sources_->rowCount() || !hasSettings(row)) {
		return;
	}
	guarded([&] {
		const QTableWidgetItem *item = sources_->item(row, kSourceColumn);
		const std::string uuid = uuidAt(row);
		const BufferSettings settings = backend_.settings();
		const auto found = settings.sources.find(uuid);
		const SourceSettings current = found != settings.sources.end() ? found->second : SourceSettings{};

		// Not run with exec(): its nested event loop could outlive the dock if OBS closed it
		// meanwhile. As a child, the dialog goes with the dock.
		auto *dialog = new SourceSettingsDialog(item->text(), current, settings, text_, this);
		dialog->setObjectName("sourceSettingsDialog");
		dialog->setAttribute(Qt::WA_DeleteOnClose);
		connect(dialog, &QDialog::accepted, this,
			[this, dialog, uuid] { applySourceSettings(uuid, dialog->chosen()); });
		dialog->open();
	});
}

void TapeloopDock::applySourceSettings(const std::string &uuid, const SourceSettings &chosen)
{
	// The scene collection can change while the dialog is open, even while the dock is
	// hidden and not refreshing.
	refresh();
	const auto found = std::find(shownUuids_.begin(), shownUuids_.end(), uuid);
	if (found == shownUuids_.end() || !hasSettings(static_cast<int>(found - shownUuids_.begin()))) {
		return;
	}
	guarded([&] {
		BufferSettings settings = backend_.settings();
		SourceSettings &source = settings.sources[uuid];
		source.length = chosen.length;
		source.resolution = chosen.resolution;
		source.activateOffAir = chosen.activateOffAir;
		backend_.setSettings(settings);
	});
	refresh();
}

void TapeloopDock::applyReplayAudio(const BufferSettings &opened, const ReplayAudioSource &source,
				    const ReplaySound &sound)
{
	bool sourceChanged = source != opened.replayAudio;
	if (sourceChanged && source.chosen()) {
		// A source picked just now can be gone already, or be another collection's.
		const std::vector<AudioSourceChoice> sources = backend_.audioSources();
		sourceChanged = std::any_of(sources.begin(), sources.end(),
					    [&](const auto &choice) { return choice.uuid == source.uuid; });
	}
	if (!sourceChanged && sound == soundOf(opened)) {
		return;
	}
	BufferSettings settings = backend_.settings();
	if (sourceChanged) {
		settings.replayAudio = source;
	}
	settings.replayVolumeDb = sound.volumeDb;
	settings.slowMotionAudio = sound.slowMotion;
	settings.replayTracks = sound.tracks;
	settings.airAudioMode = sound.mode;
	backend_.setSettings(settings);
	refresh();
}

void TapeloopDock::openAirSettings()
{
	guarded([&] {
		const uint64_t collections = backend_.collectionsOpened();
		const BufferSettings opened = backend_.settings();
		const ReplayAudioOptions audio{opened.replayAudio, backend_.audioSources(),
					       backend_.replayAudioSupported(), soundOf(opened), opened.showAdvanced};
		auto *dialog = new AirSettingsDialog(opened.air, backend_.transitions(), text_, audio, this);
		dialog->setObjectName("airSettingsDialog");
		dialog->setAttribute(Qt::WA_DeleteOnClose);
		connect(dialog, &QDialog::accepted, this, [this, dialog, opened, collections] {
			guarded([&] {
				// The scene collection can change while the dialog is open, and what the
				// dialog shows is then another collection's. Two can have the same
				// settings, and one that is still loading is not counted as opened yet.
				const BufferSettings now = backend_.settings();
				if (backend_.collectionsOpened() != collections || now.air != opened.air ||
				    soundOf(now) != soundOf(opened)) {
					return;
				}
				applyReplayAudio(opened, dialog->chosenAudio(), dialog->chosenSound());
				applyAirSettings(opened.air, dialog->chosen());
			});
		});
		dialog->open();
	});
}

void TapeloopDock::applyAirSettings(const AirSettings &opened, const AirSettings &chosen)
{
	// Every write saves the scene collection, so a dialog left as it was writes nothing.
	if (chosen == opened) {
		return;
	}
	BufferSettings settings = backend_.settings();
	settings.air = chosen;
	backend_.setSettings(settings);
	refresh();
}

} // namespace tapeloop::ui
