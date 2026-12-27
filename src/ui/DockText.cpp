// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "ui/DockText.hpp"

#include "core/Text.hpp"

#include <QComboBox>
#include <QList>
#include <QTextBoundaryFinder>

#include <algorithm>
#include <array>

namespace tapeloop::ui {
namespace {

constexpr std::array<uint32_t, 5> kFixedHeights = {360, 480, 720, 1080, 2160};

// It turns the text around it as the marks isLayoutControl names do, but a tag may have it.
constexpr char16_t kArabicLetterMark = u'\u061C';

// The Hangul fillers and the blank Braille pattern: letters and symbols to Unicode, drawn as
// nothing.
constexpr std::array<char32_t, 5> kBlanks = {0x115F, 0x1160, 0x2800, 0x3164, 0xFFA0};

// Marks are drawn on a letter, and some, as the variation selectors, not at all.
bool isSeen(char32_t code)
{
	const QChar::Category category = QChar::category(code);
	return !QChar::isSpace(code) && category != QChar::Other_Format && category != QChar::Mark_NonSpacing &&
	       std::find(kBlanks.begin(), kBlanks.end(), code) == kBlanks.end();
}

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
	// Every one of these characters is in the Basic Multilingual Plane.
	for (QChar &c : shown) {
		if (c.category() == QChar::Other_Control || isLayoutControl(c.unicode()) ||
		    c.unicode() == kArabicLetterMark) {
			c = QChar(kLayoutMark);
		}
	}
	return shown;
}

QString shownSourceName(const std::string &name, const TextLookup &text)
{
	const QString shown = shownName(name);
	const QList<uint> codes = shown.toUcs4();
	return std::any_of(codes.begin(), codes.end(), isSeen) ? shown : text("Dock.Source.Unnamed");
}

QString cutName(const QString &name)
{
	if (name.size() <= kLongestName) {
		return name;
	}
	const bool splits = name[kLongestName - 1].isHighSurrogate();
	return name.left(splits ? kLongestName - 1 : kLongestName) + QChar(0x2026);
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

QString shortened(const QString &text, int length)
{
	QTextBoundaryFinder characters(QTextBoundaryFinder::Grapheme, text);
	qsizetype end = 0;
	for (int i = 0; i < length && end < text.size(); ++i) {
		end = characters.toNextBoundary();
	}
	return end < text.size() ? text.left(end) + QChar(0x2026) : text;
}

} // namespace tapeloop::ui
