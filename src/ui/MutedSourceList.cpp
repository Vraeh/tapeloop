// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "ui/MutedSourceList.hpp"

#include <QEvent>
#include <QFocusEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include <algorithm>
#include <cstddef>
#include <utility>

namespace tapeloop::ui {
namespace {

// The rest are scrolled to, so that the dock's lists keep their room.
constexpr int kRowsShown = 4;

// As high as its rows, up to a few of them.
class RowArea : public QScrollArea {
public:
	explicit RowArea(QWidget *parent) : QScrollArea(parent)
	{
		setFrameShape(QFrame::NoFrame);
		setWidgetResizable(true);
		// Tab goes to the buttons.
		setFocusPolicy(Qt::ClickFocus);
		setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
	}

	QSize sizeHint() const override
	{
		const int spacing = widget()->layout()->spacing();
		return {widget()->sizeHint().width() + verticalScrollBar()->sizeHint().width(),
			std::min(widget()->heightForWidth(width()), kRowsShown * (rowHeight() + spacing) - spacing)};
	}
	QSize minimumSizeHint() const override
	{
		return {widget()->minimumSizeHint().width() + verticalScrollBar()->sizeHint().width(), rowHeight()};
	}

protected:
	void resizeEvent(QResizeEvent *event) override
	{
		QScrollArea::resizeEvent(event);
		if (event->oldSize().width() != width()) {
			updateGeometry();
		}
	}

private:
	// That of a name on one line. The buttons are all alike.
	int rowHeight() const
	{
		const auto *button = widget()->findChild<QPushButton *>();
		return button ? button->sizeHint().height() : 0;
	}
};

} // namespace

MutedSourceList::MutedSourceList(const TextLookup &text, Leave leave, QWidget *parent)
	: QWidget(parent),
	  text_(text),
	  leave_(std::move(leave))
{
	const QString headingText = text_("Dock.Muted");
	auto *heading = new QLabel(headingText, this);
	heading->setObjectName("mutedHeading");
	heading->setWordWrap(true);
	area_ = new RowArea(this);
	area_->setObjectName("mutedSources");
	area_->setAccessibleName(headingText);
	auto *content = new QWidget(area_);
	list_ = new QVBoxLayout(content);
	list_->setContentsMargins(0, 0, 0, 0);
	area_->setWidget(content);
	// They would draw the window's color over the dock's.
	content->setAutoFillBackground(false);
	area_->viewport()->setAutoFillBackground(false);
	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->addWidget(heading);
	layout->addWidget(area_);
	hide();
}

MutedSourceList::~MutedSourceList() = default;

void MutedSourceList::setSources(const std::vector<DockMutedSource> &sources)
{
	if (std::any_of(rows_.begin(), rows_.end(), [](const Row &row) { return row.leave->isDown(); })) {
		return;
	}
	const auto isListed = [&](const Row &row) {
		return std::any_of(sources.begin(), sources.end(),
				   [&](const DockMutedSource &source) { return source.uuid == row.source.uuid; });
	};
	// Qt would hand the focus of a button that goes to the next one, where the same key marks
	// another source.
	QWidget *focused = window()->focusWidget();
	if (sources.empty() && isAncestorOf(focused)) {
		parentWidget()->setFocus();
	}
	bool changed = false;
	for (size_t i = rows_.size(); i-- > 0;) {
		if (isListed(rows_[i])) {
			continue;
		}
		if (!sources.empty() && rows_[i].leave == focused) {
			area_->setFocus();
		}
		removeRow(i);
		changed = true;
	}

	bool moved = false;
	for (size_t i = 0; i < sources.size(); ++i) {
		const auto place = rows_.begin() + static_cast<ptrdiff_t>(i);
		const auto row = std::find_if(place, rows_.end(),
					      [&](const Row &known) { return known.source.uuid == sources[i].uuid; });
		if (row == rows_.end()) {
			addRow(i, sources[i]);
			moved = true;
			continue;
		}
		if (row != place) {
			list_->insertWidget(static_cast<int>(i), row->widget);
			std::rotate(place, row, row + 1);
			moved = true;
		}
		changed = showSource(rows_[i], sources[i]) || changed;
	}
	if (moved) {
		// A new widget is the last of its window that Tab reaches.
		QWidget *previous = area_;
		for (const Row &row : rows_) {
			setTabOrder(previous, row.leave);
			previous = row.leave;
		}
	}
	setVisible(!rows_.empty());
	if (moved || changed) {
		area_->updateGeometry();
	}
}

void MutedSourceList::addRow(size_t index, const DockMutedSource &source)
{
	rows_.reserve(rows_.size() + 1);
	auto *widget = new QWidget(area_->widget());
	auto *name = new QLabel(widget);
	name->setObjectName("mutedName");
	name->setTextFormat(Qt::PlainText);
	name->setWordWrap(true);
	// It takes the width that the button leaves, however long the name is.
	name->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	auto *leave = new QPushButton(text_("Dock.LeaveMuted"), widget);
	leave->setObjectName("leaveMuted");
	leave->setCheckable(true);
	leave->setToolTip(text_("Dock.LeaveMuted.Tooltip"));
	leave->installEventFilter(this);
	// What a screen reader presses toggles without a click.
	connect(leave, &QPushButton::toggled, this,
		[this, uuid = source.uuid](bool checked) { leaveMuted(uuid, checked); });
	auto *row = new QHBoxLayout(widget);
	row->setContentsMargins(0, 0, 0, 0);
	row->addWidget(name, 1);
	row->addWidget(leave, 0, Qt::AlignTop);
	list_->insertWidget(static_cast<int>(index), widget);
	const auto added = rows_.insert(rows_.begin() + static_cast<ptrdiff_t>(index),
					Row{.source = {}, .widget = widget, .name = name, .leave = leave});
	showSource(*added, source);
}

void MutedSourceList::removeRow(size_t index)
{
	// The press of its button can be what removes it.
	QWidget *widget = rows_[index].widget;
	widget->hide();
	list_->removeWidget(widget);
	widget->deleteLater();
	rows_.erase(rows_.begin() + static_cast<ptrdiff_t>(index));
}

bool MutedSourceList::showSource(Row &row, const DockMutedSource &source)
{
	row.source = source;
	const QSignalBlocker blocker(row.leave);
	row.leave->setChecked(source.leftMuted);
	const QString name = shownSourceName(source.name, text_);
	const QString shown = breakLongWords(source.leftMuted ? text_("Dock.Muted.Left").arg(name) : name);
	if (row.name->text() == shown) {
		return false;
	}
	row.name->setText(shown);
	row.leave->setAccessibleName(text_("Dock.LeaveMuted.Name").arg(name));
	return true;
}

void MutedSourceList::leaveMuted(const std::string &uuid, bool leave)
{
	leave_(uuid, leave);
	// The button shows what came of it, also when nothing did.
	for (const Row &row : rows_) {
		if (row.source.uuid == uuid) {
			const QSignalBlocker blocker(row.leave);
			row.leave->setChecked(row.source.leftMuted);
		}
	}
}

// A layout takes the height for a width as the least that will do, and in a low dock it would
// squeeze the other controls to give the list all of it.
bool MutedSourceList::hasHeightForWidth() const
{
	return false;
}

QSize MutedSourceList::sizeHint() const
{
	return {layout()->sizeHint().width(), layout()->heightForWidth(width())};
}

QSize MutedSourceList::minimumSizeHint() const
{
	return {layout()->minimumSize().width(), layout()->minimumHeightForWidth(width())};
}

void MutedSourceList::hideEvent(QHideEvent *event)
{
	// The release of a button that is hidden while it is held down never comes.
	for (const Row &row : rows_) {
		row.leave->setDown(false);
	}
	QWidget::hideEvent(event);
}

// The area scrolls to what Tab reaches from one of its buttons, but not from outside it. A
// button that is clicked stays where it is.
bool MutedSourceList::eventFilter(QObject *watched, QEvent *event)
{
	if (event->type() == QEvent::FocusIn &&
	    static_cast<const QFocusEvent *>(event)->reason() != Qt::MouseFocusReason) {
		area_->ensureWidgetVisible(static_cast<QWidget *>(watched), 0, 0);
	}
	return QWidget::eventFilter(watched, event);
}

} // namespace tapeloop::ui
