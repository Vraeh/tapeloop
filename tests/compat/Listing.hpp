// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Crc32c.hpp"
#include "core/Gop.hpp"
#include "core/MediaTime.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <ostream>
#include <string>

// What a replay holds, as lines of text: the writer puts them beside each replay from what
// it captured, and the reader compares them with what it reads. Both cores build this.
namespace tapeloop::compat {

inline std::filesystem::path listingOf(std::filesystem::path manifest)
{
	return manifest.replace_extension(".txt");
}

inline void listReplay(std::ostream &out, int64_t capturedAtUtc, Nanoseconds capturedAtClock, Nanoseconds start,
		       Nanoseconds end)
{
	out << "captured " << capturedAtUtc << " clock " << capturedAtClock.count() << " from " << start.count()
	    << " to " << end.count() << '\n';
}

inline void listTag(std::ostream &out, const std::string &tag)
{
	out << "tag " << tag << '\n';
}

inline void listSource(std::ostream &out, const std::string &key, const std::string &name, Nanoseconds in,
		       Nanoseconds outTime)
{
	out << "source " << key << " (" << name << ") in " << in.count() << " out " << outTime.count() << '\n';
}

inline void listGop(std::ostream &out, const Gop &gop)
{
	out << "gop " << (gop.codec() == VideoCodec::H264 ? "h264" : "hevc") << " frame duration "
	    << gop.frameDuration().count();
	if (const CodecConfig *config = gop.codecConfig()) {
		out << " config of " << config->size() << " bytes, crc " << crc32c(*config);
	}
	out << '\n';
	for (size_t i = 0; i < gop.packets().size(); ++i) {
		const PacketRecord &packet = gop.packets()[i];
		out << (packet.keyframe ? "keyframe" : "frame") << " pts " << packet.pts << " dts " << packet.dts
		    << " time " << packet.time.count() << ", " << packet.size << " bytes, crc "
		    << crc32c(gop.packetData(i)) << '\n';
	}
}

} // namespace tapeloop::compat
