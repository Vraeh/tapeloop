// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/ReplaySize.hpp"

#include <QString>

#include <functional>
#include <string>

class QComboBox;

namespace tapeloop::ui {

// Looks a string up by its key in data/locale; the plugin passes obs_module_text.
using TextLookup = std::function<QString(const char *key)>;

// Fills combo with the replay resolutions the dock offers.
void addResolutions(QComboBox &combo, const TextLookup &text);
ReplayResolution resolutionAt(int index);
int indexOfResolution(ReplayResolution resolution);

// A folder or file name, or a message that may hold one, as the dock shows it: with
// kLayoutMark in place of every control character, a newline among them, and of every
// character isLayoutControl names, which could draw one row of a list as two or reorder what
// it says. Only for showing; the name itself stays as it is.
inline constexpr char16_t kLayoutMark = u'\uFFFD';
QString shownName(const std::string &name);

// text with a zero-width space after every kLongestWord characters without a space, so that
// a label that wraps can break a long name there instead of growing as wide as the name.
inline constexpr int kLongestWord = 20;
QString breakLongWords(const QString &text);

} // namespace tapeloop::ui
