// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/ReplaySize.hpp"

#include <QString>

#include <functional>
#include <string>

class QComboBox;

namespace tapeloop::ui {

// By its key in data/locale; the plugin passes obs_module_text.
using TextLookup = std::function<QString(const char *key)>;

void addResolutions(QComboBox &combo, const TextLookup &text);
ReplayResolution resolutionAt(int index);
int indexOfResolution(ReplayResolution resolution);

// Only for showing: kLayoutMark stands for what is not UTF-8 and for every character that
// could draw one row of a list as two or reorder what it says.
inline constexpr char16_t kLayoutMark = u'\uFFFD';
QString shownName(const std::string &name);
// Says that the source has no name when nothing of it would be seen.
QString shownSourceName(const std::string &name, const TextLookup &text);

// With zero-width spaces, so that a label that wraps can break a long name instead of
// growing as wide as the name.
inline constexpr int kLongestWord = 20;
QString breakLongWords(const QString &text);

} // namespace tapeloop::ui
