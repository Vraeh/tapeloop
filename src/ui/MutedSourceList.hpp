// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "ui/DockBackend.hpp"
#include "ui/DockText.hpp"

#include <QSize>
#include <QWidget>

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

class QHideEvent;
class QLabel;
class QPushButton;
class QScrollArea;
class QVBoxLayout;

namespace tapeloop::ui {

// The sources muted for the replay on air, each with its "Leave muted" button. Hidden while
// there are none.
class MutedSourceList : public QWidget {
public:
	// Can call setSources(), which says what came of it.
	using Leave = std::function<void(const std::string &uuid, bool leave)>;

	MutedSourceList(const TextLookup &text, Leave leave, QWidget *parent);
	~MutedSourceList() override;

	MutedSourceList(const MutedSourceList &) = delete;
	MutedSourceList &operator=(const MutedSourceList &) = delete;
	MutedSourceList(MutedSourceList &&) = delete;
	MutedSourceList &operator=(MutedSourceList &&) = delete;

	// Changes nothing while one of the buttons is held down, so that it stays under the
	// pointer.
	void setSources(const std::vector<DockMutedSource> &sources);

	bool hasHeightForWidth() const override;
	QSize sizeHint() const override;
	QSize minimumSizeHint() const override;

protected:
	void hideEvent(QHideEvent *event) override;
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	struct Row {
		DockMutedSource source;
		QWidget *widget = nullptr;
		QLabel *name = nullptr;
		QPushButton *leave = nullptr;
	};

	void addRow(size_t index, const DockMutedSource &source);
	void removeRow(size_t index);
	// True when the text of the row changed.
	bool showSource(Row &row, const DockMutedSource &source);
	void leaveMuted(const std::string &uuid, bool leave);

	TextLookup text_;
	Leave leave_;
	QScrollArea *area_ = nullptr;
	QVBoxLayout *list_ = nullptr;
	std::vector<Row> rows_;
};

} // namespace tapeloop::ui
