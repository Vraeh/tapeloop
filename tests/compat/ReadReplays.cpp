// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/FileIo.hpp"
#include "core/GopReader.hpp"
#include "core/ReplayFormat.hpp"
#include "core/ReplayWriter.hpp"

#include "Listing.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>

namespace {

namespace fs = std::filesystem;
using namespace tapeloop;

// Where what was read differs from what was written, empty if it does not.
std::string firstDifference(std::istream &read, std::istream &written)
{
	for (int number = 1;; ++number) {
		std::string readLine;
		std::string writtenLine;
		const bool moreRead = static_cast<bool>(std::getline(read, readLine));
		const bool moreWritten = static_cast<bool>(std::getline(written, writtenLine));
		if (!moreRead && !moreWritten) {
			return {};
		}
		if (moreRead != moreWritten || readLine != writtenLine) {
			return "line " + std::to_string(number) + " of its listing is \"" + writtenLine +
			       "\", and it reads as \"" + readLine + '"';
		}
	}
}

// Why this build cannot play the replay as it was written, empty if it can.
std::string problemOf(const FoundReplay &replay)
{
	const std::optional<ReplayIndex> index = readReplayIndex(replay.manifest);
	if (!index) {
		return "its manifest is refused";
	}
	if (!replay.intact) {
		return "it is listed as damaged";
	}
	std::stringstream read;
	compat::listReplay(read, index->capturedAtUtc, index->capturedAtClock, index->start, index->end);
	for (const std::string &tag : replay.tags) {
		compat::listTag(read, tag);
	}
	GopReader reader;
	for (const StoredSource &source : index->sources) {
		compat::listSource(read, source.key, source.name, source.in, source.out);
		for (size_t i = 0; i < source.gops.size(); ++i) {
			const GopRead stored = reader.read(replay.manifest, source, i);
			if (!stored) {
				return "GOP " + std::to_string(i) + " of " + source.name +
				       " cannot be read: " + stored.reason;
			}
			compat::listGop(read, *stored.gop);
		}
	}
	std::ifstream written(compat::listingOf(replay.manifest), std::ios::binary);
	if (!written) {
		return "it has no listing";
	}
	return firstDifference(read, written);
}

bool readReplays(const fs::path &base)
{
	bool good = true;
	const auto fail = [&good](const std::string &what) {
		std::fprintf(stderr, "%s\n", what.c_str());
		good = false;
	};

	const auto listings =
		std::count_if(fs::recursive_directory_iterator(base), fs::recursive_directory_iterator(),
			      [](const fs::directory_entry &entry) { return entry.path().extension() == ".txt"; });
	const ReplayScan scan = scanReplays(base);
	for (const std::string &error : scan.errors) {
		fail(error);
	}
	for (const fs::path &path : scan.removed) {
		fail(utf8FromPath(path) + ": taken for half written, and deleted");
	}
	if (listings == 0 || !std::cmp_equal(listings, scan.replays.size())) {
		fail(std::to_string(listings) + " replays were written, and " + std::to_string(scan.replays.size()) +
		     " are listed");
	}
	for (const FoundReplay &replay : scan.replays) {
		const std::string name = utf8FromPath(replay.manifest.lexically_relative(base));
		if (const std::string problem = problemOf(replay); !problem.empty()) {
			fail(name + ": " + problem);
		} else {
			std::printf("%s: reads as it was written\n", name.c_str());
		}
	}
	return good;
}

} // namespace

int main(int argc, char **argv)
{
	if (argc != 2) {
		std::fprintf(stderr, "usage: read-replays <folder>\n");
		return 2;
	}
	try {
		return readReplays(argv[1]) ? 0 : 1;
	} catch (const std::exception &e) {
		std::fprintf(stderr, "Cannot read the replays: %s\n", e.what());
		return 1;
	}
}
