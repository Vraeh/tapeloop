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

// The name of a folder, a file or a source, or a message that may hold one, as the dock
// shows it: with kLayoutMark in place of every control character, a newline among them, of
// every character isLayoutControl names and of the Arabic letter mark, which could draw one
// row of a list as two or reorder what it says, and of what is not UTF-8. Only for showing;
// the name itself stays as it is.
inline constexpr char16_t kLayoutMark = u'\uFFFD';
QString shownName(const std::string &name);
// The same for a source, or that it has no name when nothing of it would be seen.
QString shownSourceName(const std::string &name, const TextLookup &text);

// name, already as shown, cut after the longest one OBS lets a user type. Only a script or a
// damaged collection goes past it, and laying out a name of a megabyte would hold OBS for a
// second or more.
inline constexpr int kLongestName = 170;
QString cutName(const QString &name);

// text with a zero-width space after every kLongestWord characters without a space, so that
// a label that wraps can break a long name there instead of growing as wide as the name.
inline constexpr int kLongestWord = 20;
QString breakLongWords(const QString &text);

// text, or its first characters up to length and an ellipsis when it has more, for a line
// that names several and is to stay short.
QString shortened(const QString &text, int length);

} // namespace tapeloop::ui
