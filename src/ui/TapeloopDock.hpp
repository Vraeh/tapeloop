// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "ui/DockBackend.hpp"
#include "ui/DockText.hpp"

#include <QPointer>
#include <QWidget>

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTimer;

namespace tapeloop::ui {

class MiniPlayer;
class MutedSourceList;

// The Tapeloop dock: the video sources of the scene collection with a checkbox each and
// the state of the selected ones, the global buffer settings, and the manual start and
// stop. While shown it reads the backend again every second. Everything follows the OBS
// theme. In the source list, Space toggles the current source and Enter opens its
// settings. The replay player is in the dock or in a tool window of mainWindow, as the
// settings choose; that window opens with mainWindow and with each scene collection that
// has the player there, also while the dock is closed.
class TapeloopDock : public QWidget {
public:
	TapeloopDock(DockBackend &backend, TextLookup text, QWidget *mainWindow = nullptr, QWidget *parent = nullptr);
	~TapeloopDock() override;

	TapeloopDock(const TapeloopDock &) = delete;
	TapeloopDock &operator=(const TapeloopDock &) = delete;
	TapeloopDock(TapeloopDock &&) = delete;
	TapeloopDock &operator=(TapeloopDock &&) = delete;

	// Reads the backend again.
	void refresh();
	// The player's own window, null until the settings of the scene collection put the
	// player there.
	QWidget *playerWindow() const { return playerWindow_; }

protected:
	void showEvent(QShowEvent *event) override;
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	// What refresh() updates on its own, so that one part that fails leaves the others
	// following the backend.
	enum class Part {
		StartStop,
		AirStatus,
		NextAirAudio,
		MutedForReplay,
		Sources,
		Settings,
		Player,
		DecodedCache,
		Memory,
		Encoders,
		Replays,
		Exports,
		DecodeNote
	};
	static constexpr size_t kPartCount = 13;

	// Logs a failure once, until the part has worked again.
	template<typename Update> void refreshPart(Part part, Update &&update) noexcept;
	static const char *partName(Part part);
	void reportFailure(Part part, const char *reason) noexcept;
	void updateStartStop();
	void rebuildSources(const std::vector<DockSource> &sources);
	void updateSources(const std::vector<DockSource> &sources);
	// Shows the note of the current source under the list, where the keyboard reaches it too.
	void updateSourceNote();
	void updateReplays();
	void updateExports();
	void updateDecodeNote();
	void updateAirStatus();
	void updateNextAirAudio();
	void updateMutedForReplay();
	// Says that no source is chosen, or that no audio comes from the one that is.
	void updateReplayAudio(const ReplayAudioSource &chosen);
	QString statusText(const DockSource &source) const;
	void updateMemory(int64_t settingMiB);
	void updateDecodedCache(int64_t settingMiB);
	void updateEncoders(const std::string &chosen);
	void changeSettings(void (*change)(BufferSettings &, int), int value);
	void moveSource(int from, int to);
	// The source of the row, as the backend named it.
	std::string uuidAt(int row) const;
	// False for a missing source, which has no settings to change.
	bool hasSettings(int row) const;
	void openSourceSettings(int row);
	void applySourceSettings(const std::string &uuid, const SourceSettings &chosen);
	// False when the settings are not the ones the dialog was opened with any more.
	bool applyReplayAudio(const BufferSettings &opened, const ReplayAudioSource &chosen, AirAudioMode mode);
	void openAirSettings();
	void applyAirSettings(const AirSettings &opened, const AirSettings &chosen);
	// Builds the player again where the settings put it and with what they show, when
	// either changed, and moves its window where they keep it.
	void updatePlayer(const BufferSettings &settings);
	void showPlayerWindow();
	void deletePlayerWindow();
	bool restorePlayerGeometry(const std::string &geometry);
	// Keeps where the player's window is, when it moved since it was last kept, in the
	// settings it was placed from.
	void savePlayerGeometry();

	DockBackend &backend_;
	TextLookup text_;
	std::vector<std::string> shownUuids_;
	// What the encoder list holds, as id and name pairs.
	std::vector<std::pair<std::string, std::string>> shownEncoders_;
	std::vector<std::string> shownNames_;
	std::vector<bool> shownMissing_;
	QTableWidget *sources_;
	QLabel *sourceNote_;
	QPushButton *sourceSettings_;
	QSpinBox *length_;
	QComboBox *resolution_;
	QCheckBox *startWithOutputs_;
	QCheckBox *activateOffAir_;
	QComboBox *playerPlace_;
	QComboBox *playerShows_;
	QCheckBox *forceH264_;
	QCheckBox *advanced_;
	QWidget *advancedSettings_;
	QComboBox *replayEncoder_;
	QCheckBox *otherAdapters_;
	QSpinBox *decodedCache_;
	QSpinBox *bufferMemory_;
	QLabel *memoryWarning_;
	QLabel *memoryShort_;
	QLabel *writesDropped_;
	QPushButton *airSettings_;
	QLabel *note_;
	QPushButton *startStop_;
	QLabel *followsOutputs_;
	QPushButton *captureReplay_;
	QComboBox *tagFilter_;
	QPushButton *deleteTag_;
	QListWidget *replays_;
	QPushButton *putOnAir_;
	QPushButton *putOnAirWithAudio_;
	QComboBox *nextAirAudio_;
	QPushButton *takeOffAir_;
	QLineEdit *tagName_;
	QPushButton *addTag_;
	QPushButton *removeTag_;
	QPushButton *exportMp4_;
	QPushButton *exportReplay_;
	QPushButton *showPlayer_;
	QWidget *playerSlot_;
	QWidget *decodeNote_;
	QLabel *decodeNoteText_;
	QLabel *exportStatus_;
	MutedSourceList *mutedForReplay_;
	QLabel *airStatus_;
	QLabel *noAudioSource_;
	QWidget *noReplayAudio_;
	QLabel *noReplayAudioText_;
	QWidget *mainWindow_;
	QPointer<MiniPlayer> player_;
	PlayerPlace playerPlaced_ = PlayerPlace::Dock;
	QPointer<QWidget> playerWindow_;
	// The backend's collectionsOpened() that the player's window belongs to.
	uint64_t collectionsSeen_ = 0;
	// The place of the window as last taken from the settings or kept in them. Another
	// one in the settings came with a scene collection that is still loading, which
	// collectionsOpened() does not count yet.
	std::string playerGeometry_;
	// Waits for the window to stop moving before its place is kept.
	QTimer *playerMoved_;
	// The ids the replay list shows, newest first, zero for the rows naming a broadcast,
	// and the text and tooltip of each.
	std::vector<uint64_t> shownReplays_;
	std::vector<QString> shownReplayTexts_;
	std::vector<QString> shownReplayTips_;
	std::vector<std::string> shownTags_;
	// The last capture the list has seen, to tell a new capture from a pick.
	uint64_t lastCaptureSeen_ = 0;
	// By part, whether its last failure is in the log already.
	std::array<bool, kPartCount> reported_{};
	bool refreshQueued_ = false;
	bool leftButtonHeld_ = false;
	// The replay to show next when the left button was pressed on the list, until the
	// click of that press is handled.
	std::optional<uint64_t> currentAtPress_;
};

} // namespace tapeloop::ui
