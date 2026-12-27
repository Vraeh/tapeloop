// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/FileIo.hpp"
#include "core/Gop.hpp"
#include "core/ReplayExport.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <system_error>

struct AVFormatContext;
struct AVIOContext;
struct AVPacket;

namespace tapeloop::decode {

// Writes the packets as they were encoded: H.264 as avc1 and HEVC as hvc1, which
// QuickTime needs. An edit list leaves the frames before the in point, which only serve
// decoding, out of what plays. A sequence parameter set cut short fails before it reaches
// the muxer, which would read past its end. finish() fails when no packet had bytes: the
// muxer leaves such packets out, so the file would have no track.
class Mp4Writer final : public VideoFileWriter {
public:
	Mp4Writer() = default;
	~Mp4Writer() override;

	Mp4Writer(const Mp4Writer &) = delete;
	Mp4Writer &operator=(const Mp4Writer &) = delete;
	Mp4Writer(Mp4Writer &&) = delete;
	Mp4Writer &operator=(Mp4Writer &&) = delete;

	void open(const std::filesystem::path &path, const Gop &first) override;
	// False for another picture size: the sample entry and the track header carry the
	// size of the first GOP.
	bool fits(const Gop &gop) const override;
	void write(const Gop &gop, size_t packet, Nanoseconds time) override;
	void finish() override;

private:
	void close() noexcept;
	// Throws the error of the file when that was the cause.
	[[noreturn]] void fail(const std::string &what, int code) const;
	static int writeIo(void *opaque, const uint8_t *data, int size) noexcept;
	static int64_t seekIo(void *opaque, int64_t offset, int whence) noexcept;

	AVFormatContext *context_ = nullptr;
	AVIOContext *io_ = nullptr;
	File file_;
	// Where the muxer writes next.
	uint64_t position_ = 0;
	std::error_code ioError_;
	AVPacket *packet_ = nullptr;
	CodecConfig config_;
	// The first GOP had no configuration, so the muxer takes the first packet with
	// bytes for it.
	bool configFromPacket_ = false;
	bool bytesWritten_ = false;
	int width_ = 0;
	int height_ = 0;
	int64_t frameTicks_ = 1;
	int64_t lastDts_ = std::numeric_limits<int64_t>::min();
};

} // namespace tapeloop::decode
