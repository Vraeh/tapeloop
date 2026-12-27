// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace tapeloop {

struct LocalTime {
	int year = 1970;
	int month = 1;
	int day = 1;
	int hour = 0;
	int minute = 0;
	int second = 0;

	bool operator==(const LocalTime &) const = default;
};

// The epoch when the platform cannot convert the time.
LocalTime localTimeOf(std::chrono::system_clock::time_point time) noexcept;

inline constexpr size_t kMaxFileNameBytes = 120;

// Valid as a file or folder name on Windows, macOS and Linux: what one of them refuses
// becomes '_', as does a leading dot, which would hide it, and trailing spaces and dots
// go, since Windows drops them. Never empty.
std::string safeFileName(std::string_view name, size_t maxBytes = kMaxFileNameBytes);

// "<scene collection> YYYY-MM-DD HH-MM", with the name shortened to fit.
std::string broadcastFolderName(std::string_view sceneCollection, LocalTime time);
// "YYYY-MM-DD HH-MM-SS".
std::string replayFileStem(LocalTime time);
inline constexpr std::string_view kExportFolderName = "Export";

// "<source key>-NNNNNN.tpls".
std::string segmentFileName(std::string_view sourceKey, uint32_t sequence);
std::optional<uint32_t> segmentSequenceOf(std::string_view fileName, std::string_view sourceKey);

} // namespace tapeloop
