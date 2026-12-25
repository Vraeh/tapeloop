// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "decode/FFmpegLog.hpp"
#include "decode/FFmpegHeaders.hpp"

#include "core/FailurePacer.hpp"

extern "C" {
#include <libavutil/log.h>
}

#include <array>
#include <cstdarg>
#include <cstddef>
#include <mutex>
#include <optional>

namespace tapeloop::decode {
namespace {

// FFmpeg has one callback for the process and hands it no pointer of ours.
struct Log {
	std::mutex mutex;
	FFmpegLogSink sink = nullptr;
	// Apart, so that a warning does not keep an error from being said.
	FailurePacer errors;
	FailurePacer warnings;
};

Log &ffmpegLog() noexcept
{
	static Log log;
	return log;
}

void forward(void *object, int level, const char *format, va_list args) noexcept
{
	// The bits above the level hold a colour.
	const int severity = level < 0 ? level : level & 0xff;
	if (severity > AV_LOG_WARNING) {
		return;
	}
	Log &log = ffmpegLog();
	FFmpegLogSink sink = nullptr;
	std::optional<uint64_t> unsaid;
	{
		const std::lock_guard lock(log.mutex);
		sink = log.sink;
		if (!sink) {
			return;
		}
		FailurePacer &pacer = severity == AV_LOG_WARNING ? log.warnings : log.errors;
		unsaid = pacer.fail(std::chrono::steady_clock::now().time_since_epoch());
	}
	if (!unsaid) {
		return;
	}

	// FFmpeg logs a few messages in pieces, and each piece counts as a line.
	std::array<char, 512> line{};
	int prefix = 1;
	if (av_log_format_line2(object, severity, format, args, line.data(), static_cast<int>(line.size()), &prefix) <
	    0) {
		return;
	}
	// A line may quote what a file says.
	size_t length = 0;
	size_t kept = 0;
	for (char &c : line) {
		if (c == '\0') {
			break;
		}
		++length;
		if (c != '\n' && c != '\r') {
			kept = length;
		}
		if (c < ' ' || c > '~') {
			c = '?';
		}
	}
	line.at(kept) = '\0';
	sink(line.data(), *unsaid);
}

} // namespace

void sendFFmpegLog(FFmpegLogSink sink, Nanoseconds interval) noexcept
{
	{
		Log &log = ffmpegLog();
		const std::lock_guard lock(log.mutex);
		log.sink = sink;
		log.errors = FailurePacer(interval);
		log.warnings = FailurePacer(interval);
	}
	av_log_set_callback(forward);
}

} // namespace tapeloop::decode
