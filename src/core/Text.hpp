// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstddef>
#include <string_view>

namespace tapeloop {

// Zero when no valid sequence starts at text[at].
size_t utf8SequenceLength(std::string_view text, size_t at) noexcept;

// sequence must be one that utf8SequenceLength() measured.
char32_t utf8CodePoint(std::string_view sequence) noexcept;

// Never cut inside a character.
std::string_view utf8Prefix(std::string_view text, size_t maxBytes) noexcept;

// The line and paragraph separators, and the bidirectional controls but the Arabic letter
// mark, which a tag may have. They can make one row of a list pass for two, or for
// another one.
bool isLayoutControl(char32_t code) noexcept;

} // namespace tapeloop
