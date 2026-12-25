// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "ui/DockText.hpp"

#include "core/Text.hpp"

#include <QComboBox>
#include <QTextBoundaryFinder>

#include <array>

namespace tapeloop::ui {
namespace {

constexpr std::array<uint32_t, 5> kFixedHeights = {360, 480, 720, 1080, 2160};

} // namespace

void addResolutions(QComboBox &combo, const TextLookup &text)
{
	combo.addItem(text("Dock.Resolution.Canvas"));
	combo.addItem(text("Dock.Resolution.Output"));
	for (const uint32_t height : kFixedHeights) {
		combo.addItem(text("Dock.Resolution.Fixed").arg(height));
	}
}

ReplayResolution resolutionAt(int index)
{
	if (index == 1) {
		return {ResolutionMode::Output, ReplayResolution{}.height};
	}
	if (index >= 2 && static_cast<size_t>(index - 2) < kFixedHeights.size()) {
		return {ResolutionMode::Fixed, kFixedHeights[static_cast<size_t>(index - 2)]};
	}
	return {};
}

int indexOfResolution(ReplayResolution resolution)
{
	switch (resolution.mode) {
	case ResolutionMode::Output:
		return 1;
	case ResolutionMode::Fixed:
		for (size_t i = 0; i < kFixedHeights.size(); ++i) {
			if (kFixedHeights[i] == resolution.height) {
				return static_cast<int>(i) + 2;
			}
		}
		break;
	case ResolutionMode::Canvas:
		break;
	}
	return 0;
}

QString shownName(const std::string &name)
{
	QString shown = QString::fromStdString(name);
	// Every control character and every character isLayoutControl names is in the Basic
	// Multilingual Plane.
	for (QChar &c : shown) {
		if (c.category() == QChar::Other_Control || isLayoutControl(c.unicode())) {
			c = QChar(kLayoutMark);
		}
	}
	return shown;
}

QString breakLongWords(const QString &text)
{
	QString broken;
	// Whole characters as a reader sees them, so that no accent or surrogate is split off.
	QTextBoundaryFinder characters(QTextBoundaryFinder::Grapheme, text);
	int length = 0;
	qsizetype start = 0;
	for (qsizetype end = characters.toNextBoundary(); end > start; end = characters.toNextBoundary()) {
		if (text[start].isSpace()) {
			length = 0;
		} else if (++length > kLongestWord) {
			broken += QChar(0x200B);
			length = 1;
		}
		broken += QStringView(text).mid(start, end - start);
		start = end;
	}
	return broken;
}

} // namespace tapeloop::ui
