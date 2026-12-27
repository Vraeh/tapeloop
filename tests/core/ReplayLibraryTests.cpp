// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayLibrary.hpp"

#include "AllocationCounter.hpp"
#include "StoredReplays.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using tapeloop::Clip;
using tapeloop::FoundReplay;
using tapeloop::Gop;
using tapeloop::Replay;
using tapeloop::ReplayCapture;
using tapeloop::ReplayLibrary;
using tapeloop::ReplayState;
using tapeloop::test::captureOf;
using tapeloop::test::Gops;
using tapeloop::test::makeGops;
using tapeloop::test::sourceOf;

namespace fs = std::filesystem;

namespace {

constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kBase = int64_t{1'791'600'000} * kSecond;

std::chrono::system_clock::time_point wallClock(int64_t seconds)
{
	return std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(
		std::chrono::nanoseconds(kBase + seconds * kSecond)));
}

// A capture of one GOP of a fresh source, made `seconds` after the base time.
ReplayCapture captureAt(int64_t seconds, const Gops &gops = makeGops(1))
{
	ReplayCapture capture = captureOf("Liga 2026-10-09 21-00", {sourceOf("camera", gops)});
	capture.capturedAtUtc = kBase + seconds * kSecond;
	return capture;
}

FoundReplay foundAt(int64_t seconds, std::vector<std::string> tags = {})
{
	FoundReplay found;
	found.manifest = fs::path("Copa") / (std::to_string(seconds) + ".tplp");
	found.broadcast = "Copa";
	found.intact = true;
	found.id = tapeloop::newReplayId();
	found.capturedAtUtc = kBase + seconds * kSecond;
	found.sources = {{"wide", "Wide"}, {"close", "Close"}};
	found.tags = std::move(tags);
	return found;
}

FoundReplay damaged(const std::string &name)
{
	FoundReplay found;
	found.manifest = fs::path("Copa") / name;
	found.broadcast = "Copa";
	return found;
}

std::string repeated(std::string_view text, size_t times)
{
	std::string out;
	for (size_t i = 0; i < times; ++i) {
		out += text;
	}
	return out;
}

std::string utf8(char32_t code)
{
	if (code < 0x80) {
		return std::string(1, static_cast<char>(code));
	}
	if (code < 0x800) {
		return {static_cast<char>(0xC0 | (code >> 6)), static_cast<char>(0x80 | (code & 0x3F))};
	}
	if (code < 0x10000) {
		return {static_cast<char>(0xE0 | (code >> 12)), static_cast<char>(0x80 | ((code >> 6) & 0x3F)),
			static_cast<char>(0x80 | (code & 0x3F))};
	}
	return {static_cast<char>(0xF0 | (code >> 18)), static_cast<char>(0x80 | ((code >> 12) & 0x3F)),
		static_cast<char>(0x80 | ((code >> 6) & 0x3F)), static_cast<char>(0x80 | (code & 0x3F))};
}

std::vector<std::string> numbered(std::string_view prefix, size_t count)
{
	std::vector<std::string> names;
	for (size_t i = 0; i < count; ++i) {
		names.push_back(std::string(prefix) + (i < 10 ? "0" : "") + std::to_string(i));
	}
	return names;
}

} // namespace

TEST_CASE("ReplayLibrary lists replays newest first and plays the newest unless one is picked")
{
	ReplayLibrary library;
	CHECK(library.current() == 0);
	const uint64_t first = library.addCaptured(captureAt(10), "Liga");
	const uint64_t second = library.addCaptured(captureAt(20), "Liga");
	REQUIRE(first != 0);
	REQUIRE(second != 0);
	CHECK(library.list() == std::vector<uint64_t>{second, first});
	CHECK(library.current() == second);
	REQUIRE(library.find(first));
	CHECK(library.find(first)->capturedAt == wallClock(10));
	CHECK(library.find(first)->broadcast == "Liga");
	CHECK(library.find(99) == nullptr);

	CHECK(library.pick(first));
	CHECK(library.picked());
	CHECK(library.current() == first);
	CHECK_FALSE(library.pick(99));
	CHECK(library.current() == first);
	library.unpick();
	CHECK(library.current() == second);

	// A replay just captured is the one to show next, whatever was picked.
	REQUIRE(library.pick(first));
	const uint64_t third = library.addCaptured(captureAt(30), "Liga");
	CHECK_FALSE(library.picked());
	CHECK(library.current() == third);
}

TEST_CASE("ReplayLibrary is unchanged when adding fails")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	const ReplayCapture capture = captureAt(20);
	const FoundReplay found = foundAt(30, {"goals", "fouls"});
	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		ReplayLibrary library;
		const uint64_t kept = library.addCaptured(captureAt(10), "Liga");
		REQUIRE(library.pick(kept));
		REQUIRE(library.createTag("saves"));
		uint64_t captured = 0;
		uint64_t added = 0;
		bool failed = false;
		bool triggered = false;
		{
			tapeloop::test::AllocationFailure failure(skip);
			try {
				captured = library.addCaptured(capture, "Liga");
				added = library.addFound(found);
			} catch (const std::bad_alloc &) {
				failed = true;
			}
			triggered = failure.triggered();
		}
		CHECK(failed == triggered);
		if (failed && captured == 0) {
			CHECK(library.list() == std::vector<uint64_t>{kept});
			CHECK(library.current() == kept);
			// Its id is not taken for one the library has.
			FoundReplay again = foundAt(20);
			again.id = capture.id;
			CHECK(library.addFound(again) != 0);
		} else if (failed) {
			CHECK(library.list() == std::vector<uint64_t>{captured, kept});
			CHECK(library.tags().size() == 1);
			// The tag list and its index agree.
			CHECK(library.createTag("GOALS"));
			// Its manifest is not taken for one the library has.
			FoundReplay unread = found;
			unread.intact = false;
			CHECK(library.addFound(unread) != 0);
			CHECK(library.addFound(found) != 0);
		} else {
			REQUIRE(added != 0);
			CHECK(library.find(added)->capturedAt == wallClock(30));
			CHECK(library.tags().size() == 3);
			CHECK_FALSE(library.createTag("GOALS"));
		}
		CHECK(library.find(kept)->capturedAt == wallClock(10));
		if (!failed) {
			break;
		}
	}
}

TEST_CASE("ReplayLibrary is unchanged when tagging fails")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		ReplayLibrary library;
		const uint64_t replay = library.addCaptured(captureAt(10), "Liga");
		REQUIRE(library.createTag("goals"));
		bool failed = false;
		bool triggered = false;
		{
			tapeloop::test::AllocationFailure failure(skip);
			try {
				library.addTag(replay, "Saves from the line");
			} catch (const std::bad_alloc &) {
				failed = true;
			}
			triggered = failure.triggered();
		}
		CHECK(failed == triggered);
		if (!failed) {
			CHECK(library.tagsOf(replay).size() == 1);
			CHECK_FALSE(library.createTag("SAVES FROM THE LINE"));
			break;
		}
		CHECK(library.tags().size() == 1);
		CHECK(library.tagsOf(replay).empty());
		// The tag list and its index agree.
		CHECK(library.createTag("SAVES FROM THE LINE"));
	}
}

TEST_CASE("ReplayLibrary keeps no replay without frames")
{
	ReplayLibrary library;
	ReplayCapture capture = captureAt(1);
	capture.sources.front().clip = Clip();
	CHECK(library.addCaptured(capture, "Liga") == 0);
	capture.sources.clear();
	CHECK(library.addCaptured(capture, "Liga") == 0);
	CHECK(library.size() == 0);
	CHECK(library.list().empty());
}

TEST_CASE("ReplayLibrary falls back to the newest when the picked replay goes")
{
	ReplayLibrary library;
	const uint64_t first = library.addCaptured(captureAt(10), "Liga");
	const uint64_t second = library.addCaptured(captureAt(20), "Liga");
	REQUIRE(library.pick(first));
	CHECK(library.remove(first));
	CHECK_FALSE(library.remove(first));
	CHECK_FALSE(library.picked());
	CHECK(library.current() == second);
	library.clear();
	CHECK(library.current() == 0);
	CHECK(library.size() == 0);
}

TEST_CASE("ReplayLibrary tags replays and filters by tag")
{
	ReplayLibrary library;
	CHECK(library.createTag("goals"));
	CHECK_FALSE(library.createTag("goals"));
	CHECK_FALSE(library.createTag(""));
	const uint64_t goal = library.addCaptured(captureAt(10), "Liga");
	const uint64_t foul = library.addCaptured(captureAt(20), "Liga");
	const uint64_t both = library.addCaptured(captureAt(30), "Liga");

	CHECK(library.addTag(goal, "goals"));
	CHECK_FALSE(library.addTag(goal, "goals"));
	CHECK(library.addTag(foul, "fouls"));
	CHECK(library.addTag(both, "goals"));
	CHECK(library.addTag(both, "fouls"));
	CHECK_FALSE(library.addTag(99, "goals"));
	CHECK_FALSE(library.addTag(goal, ""));

	CHECK(library.tags().size() == 2);
	CHECK(library.tags()[0] == "fouls");
	CHECK(library.tags()[1] == "goals");
	CHECK(library.list("goals") == std::vector<uint64_t>{both, goal});
	CHECK(library.list("fouls") == std::vector<uint64_t>{both, foul});
	CHECK(library.list("saves").empty());
	REQUIRE(library.tagsOf(both).size() == 2);
	CHECK(library.tagsOf(99).empty());

	CHECK(library.removeTag(both, "goals"));
	CHECK_FALSE(library.removeTag(both, "goals"));
	CHECK(library.list("goals") == std::vector<uint64_t>{goal});

	// Deleting a tag takes it off every replay; a tag with no replay stays until then.
	CHECK(library.deleteTag("fouls"));
	CHECK_FALSE(library.deleteTag("fouls"));
	CHECK(library.list("fouls").empty());
	CHECK(library.tagsOf(both).empty());
	REQUIRE(library.tags().size() == 1);
	CHECK(library.tags()[0] == "goals");
}

TEST_CASE("ReplayLibrary puts on a replay only the tags its file has room for")
{
	ReplayLibrary library;
	const uint64_t replay = library.addCaptured(captureAt(10), "Liga");
	// Tags of 64 characters of four bytes each, 264 bytes with their record's head: a
	// slot has room for 15.
	for (char32_t code = 0x1F600; code < 0x1F60F; ++code) {
		CHECK(library.addTag(replay, repeated(utf8(code), 64)));
	}
	CHECK_FALSE(library.addTag(replay, repeated(utf8(0x1F60F), 64)));
	CHECK(library.tagsOf(replay).size() == 15);
	CHECK(library.tags().size() == 15);
	CHECK(library.addTag(replay, "short"));
	// Another replay has room of its own.
	const uint64_t other = library.addCaptured(captureAt(20), "Liga");
	CHECK(library.addTag(other, repeated(utf8(0x1F60F), 64)));
}

TEST_CASE("ReplayLibrary keeps tag names tidy and tells them apart regardless of case")
{
	ReplayLibrary library;
	const uint64_t replay = library.addCaptured(captureAt(10), "Liga");
	CHECK(library.createTag("  Goals "));
	CHECK_FALSE(library.createTag("goals"));
	CHECK_FALSE(library.createTag(" "));
	CHECK_FALSE(library.createTag(std::string("a\0b", 3)));
	CHECK_FALSE(library.createTag("tab\tinside"));
	REQUIRE(library.tags().size() == 1);
	CHECK(library.tags()[0] == "Goals");

	// Any spelling reaches the tag as it was first written.
	CHECK(library.addTag(replay, "GOALS"));
	CHECK_FALSE(library.addTag(replay, "goals"));
	REQUIRE(library.tagsOf(replay).size() == 1);
	CHECK(library.tagsOf(replay)[0] == "Goals");
	CHECK(library.list("goals") == std::vector<uint64_t>{replay});
	CHECK(library.removeTag(replay, " goals"));
	CHECK(library.deleteTag("gOaLs"));
	CHECK(library.tags().empty());
	CHECK(library.createTag("GOALS"));
	CHECK(library.addTag(replay, "goals"));
	CHECK(library.tagsOf(replay)[0] == "GOALS");
}

TEST_CASE("ReplayLibrary refuses tag names that are not UTF-8")
{
	ReplayLibrary library;
	const uint64_t replay = library.addCaptured(captureAt(10), "Liga");
	// A lone continuation byte, a lead byte without its continuation, an overlong slash,
	// a surrogate, and a code point past U+10FFFF.
	for (const std::string_view name :
	     {"a\x80z", "goal\xC3", "a\xC0\xAFz", "a\xED\xA0\x80z", "a\xF4\x90\x80\x80z"}) {
		CAPTURE(name);
		CHECK_FALSE(library.createTag(name));
		CHECK_FALSE(library.addTag(replay, name));
	}
	CHECK(library.tags().empty());
	CHECK(library.createTag("F\xC3\xBAtbol \xE2\x9A\xBD"));
	CHECK(library.addTag(replay, "\xF0\x9F\x8E\xA5"));
	CHECK(library.tags().size() == 2);
}

TEST_CASE("ReplayLibrary refuses tag names with characters that change how text is laid out")
{
	ReplayLibrary library;
	const uint64_t replay = library.addCaptured(captureAt(10), "Liga");
	const char32_t layout[] = {0x200E, 0x200F, 0x2028, 0x2029, 0x202A, 0x202B, 0x202C,
				   0x202D, 0x202E, 0x2066, 0x2067, 0x2068, 0x2069};
	for (const char32_t code : layout) {
		CAPTURE(static_cast<unsigned>(code));
		CHECK_FALSE(library.createTag("goal" + utf8(code) + "s"));
		CHECK_FALSE(library.addTag(replay, utf8(code) + "goals"));
	}
	// So does any control character.
	for (const std::string_view name : {"line\nbreak", "bell\x07", "\x1F", "del\x7F"}) {
		CAPTURE(name);
		CHECK_FALSE(library.createTag(name));
	}
	CHECK(library.tags().empty());
	const char32_t neighbors[] = {0x200D, 0x2010, 0x2027, 0x202F, 0x2065, 0x206A};
	for (const char32_t code : neighbors) {
		CHECK(library.createTag("goal" + utf8(code)));
	}
	CHECK(library.tags().size() == 6);
}

TEST_CASE("ReplayLibrary takes tag names of up to 64 characters in any script")
{
	ReplayLibrary library;
	CHECK(library.createTag(repeated("a", 64)));
	CHECK_FALSE(library.createTag(repeated("b", 65)));
	// Characters, not bytes: two bytes each in Spanish, four in emoji.
	CHECK(library.createTag(repeated("\xC3\xB1", 64)));
	CHECK_FALSE(library.createTag(repeated("\xC3\x91", 65)));
	CHECK(library.createTag(repeated("\xF0\x9F\x8E\xA5", 64)));
	CHECK_FALSE(library.createTag(repeated("\xF0\x9F\x8E\xA4", 65)));
	// The spaces trimmed around a name do not count.
	CHECK(library.createTag("  " + repeated("c", 64) + "\t"));
	CHECK(library.tags().size() == 4);
	const uint64_t replay = library.addCaptured(captureAt(10), "Liga");
	CHECK_FALSE(library.addTag(replay, repeated("d", 65)));
	CHECK(library.addTag(replay, repeated("d", 64)));
}

TEST_CASE("ReplayLibrary puts at most 32 tags on a replay")
{
	ReplayLibrary library;
	const uint64_t replay = library.addCaptured(captureAt(10), "Liga");
	for (const std::string &name : numbered("t", 32)) {
		REQUIRE(library.addTag(replay, name));
	}
	CHECK_FALSE(library.addTag(replay, "t32"));
	CHECK(library.tags().size() == 32);
	REQUIRE(library.createTag("t32"));
	CHECK_FALSE(library.addTag(replay, "t32"));
	REQUIRE(library.removeTag(replay, "t00"));
	CHECK(library.addTag(replay, "t32"));
	CHECK(library.tagsOf(replay).size() == 32);
}

TEST_CASE("ReplayLibrary keeps at most 2000 tags")
{
	ReplayLibrary library;
	for (const std::string &name : numbered("t", 2000)) {
		REQUIRE(library.createTag(name));
	}
	CHECK_FALSE(library.createTag("new"));
	const uint64_t replay = library.addCaptured(captureAt(10), "Liga");
	CHECK_FALSE(library.addTag(replay, "new"));
	CHECK(library.tags().size() == 2000);
	// The tags it has still go on replays.
	CHECK(library.addTag(replay, "T05"));
	CHECK(library.tagsOf(replay)[0] == "t05");
	REQUIRE(library.deleteTag("t00"));
	CHECK(library.addTag(replay, "new"));
	CHECK(library.tags().size() == 2000);
}

TEST_CASE("ReplayLibrary leaves out the tags of a replay found on disk past 32")
{
	ReplayLibrary library;
	std::vector<std::string> tags = numbered("t", 40);
	// Another spelling of a tag it has is no tag of its own.
	tags.insert(tags.begin() + 32, "T05");
	tapeloop::LeftOutTags leftOut;
	const uint64_t id = library.addFound(foundAt(10, tags), leftOut);
	CHECK(leftOut.pastReplayLimit == 8);
	CHECK(leftOut.pastLibraryLimit == 0);
	// The first in the file's order.
	CHECK(library.find(id)->tags == numbered("t", 32));
	CHECK(library.tags().size() == 32);
	CHECK(library.list("t32").empty());
	CHECK(library.find(id)->fileOnlyTags == std::vector<std::string>(tags.begin() + 33, tags.end()));

	// The counts add up over the replays of a scan.
	library.addFound(foundAt(20, tags), leftOut);
	CHECK(leftOut.pastReplayLimit == 16);
	CHECK(library.addFound(foundAt(30, tags)) != 0);
	CHECK(leftOut.pastReplayLimit == 16);
}

TEST_CASE("ReplayLibrary leaves out the tags of a replay found on disk past 2000 in all")
{
	ReplayLibrary library;
	for (const std::string &name : numbered("k", 1990)) {
		REQUIRE(library.createTag(name));
	}
	std::vector<std::string> tags = numbered("n", 20);
	// Those it has go on the replay whatever the limit.
	tags.emplace_back("K03");
	tapeloop::LeftOutTags leftOut;
	const uint64_t id = library.addFound(foundAt(10, tags), leftOut);
	CHECK(leftOut.pastReplayLimit == 0);
	CHECK(leftOut.pastLibraryLimit == 10);
	CHECK(library.tags().size() == 2000);
	CHECK(library.tagsOf(id).size() == 11);
	CHECK(library.list("k03") == std::vector<uint64_t>{id});
	CHECK(library.list("n09") == std::vector<uint64_t>{id});
	CHECK(library.list("n10").empty());
	CHECK(library.find(id)->fileOnlyTags == std::vector<std::string>(tags.begin() + 10, tags.end() - 1));

	const uint64_t next = library.addFound(foundAt(20, {"n10", "N00", "new"}), leftOut);
	CHECK(leftOut.pastLibraryLimit == 12);
	CHECK(library.find(next)->tags == std::vector<std::string>{"n00"});
}

TEST_CASE("ReplayLibrary keeps in a replay's file the tags it leaves out")
{
	ReplayLibrary library;
	const std::string notUtf8 = "goal\xC3";
	const std::string twoLines = "line\xE2\x80\xA8"
				     "break";
	std::vector<std::string> tags = numbered("t", 33);
	tags.insert(tags.begin(), {"Goals", notUtf8, "goals", twoLines, " ", std::string("a\0b", 3)});
	const uint64_t id = library.addFound(foundAt(10, tags));
	const Replay *replay = library.find(id);
	REQUIRE(replay);
	CHECK(replay->tags.size() == 32);
	CHECK(replay->tags.front() == "Goals");
	CHECK(replay->tags.back() == "t30");
	const std::vector<std::string> leftOut = {notUtf8, twoLines, " ", std::string("a\0b", 3), "t31", "t32"};
	CHECK(replay->fileOnlyTags == leftOut);

	// What the file is to hold: the replay's tags, then those left out as the file has them.
	std::vector<std::string> written = replay->tags;
	written.insert(written.end(), leftOut.begin(), leftOut.end());
	CHECK(tapeloop::tagsToWrite(*replay) == written);
	REQUIRE(library.removeTag(id, "goals"));
	written.erase(written.begin());
	CHECK(tapeloop::tagsToWrite(*library.find(id)) == written);
}

TEST_CASE("ReplayLibrary counts the tags longer than 64 characters it leaves out")
{
	ReplayLibrary library;
	const std::string tooLong = repeated("\xC3\xB1", 65);
	const std::vector<std::string> tags = {"goal", tooLong, repeated("a", 65) + "\n", "  " + repeated("b", 64)};
	tapeloop::LeftOutTags leftOut;
	const uint64_t id = library.addFound(foundAt(10, tags), leftOut);
	// The third is not valid whatever its length.
	CHECK(leftOut.tooLong == 1);
	CHECK(leftOut.pastReplayLimit == 0);
	CHECK(leftOut.pastLibraryLimit == 0);
	CHECK(library.tagsOf(id).size() == 2);
	CHECK(library.find(id)->fileOnlyTags == std::vector<std::string>{tags[1], tags[2]});

	library.addFound(foundAt(20, {tooLong}), leftOut);
	CHECK(leftOut.tooLong == 2);
}

TEST_CASE("ReplayLibrary lists a tag it had left out once it is added")
{
	ReplayLibrary library;
	std::vector<std::string> tags = numbered("t", 32);
	tags.insert(tags.end(), {" T32", "t33", "t32"});
	const uint64_t id = library.addFound(foundAt(10, tags));
	REQUIRE(library.find(id)->fileOnlyTags == std::vector<std::string>{" T32", "t33", "t32"});
	// While there is no room for it, it stays where it is.
	CHECK_FALSE(library.addTag(id, "t32"));
	CHECK(library.find(id)->fileOnlyTags.size() == 3);

	REQUIRE(library.removeTag(id, "t00"));
	REQUIRE(library.addTag(id, "t32"));
	CHECK(library.find(id)->fileOnlyTags == std::vector<std::string>{"t33"});
	std::vector<std::string> written = numbered("t", 34);
	written.erase(written.begin());
	CHECK(tapeloop::tagsToWrite(*library.find(id)) == written);

	// Taken off again, it is gone from the file too.
	REQUIRE(library.removeTag(id, "T32"));
	written.erase(written.end() - 2);
	CHECK(tapeloop::tagsToWrite(*library.find(id)) == written);
}

TEST_CASE("ReplayLibrary takes no more room for a tag the file already holds")
{
	ReplayLibrary library;
	for (const std::string &name : numbered("t", 2000)) {
		REQUIRE(library.createTag(name));
	}
	// As many tags of this size as a file has room for.
	std::vector<std::string> tags;
	for (char32_t code = 0x1F600; code < 0x1F60F; ++code) {
		tags.push_back(repeated(utf8(code), 64));
	}
	const uint64_t id = library.addFound(foundAt(10, tags));
	REQUIRE(library.find(id)->fileOnlyTags == tags);
	for (const std::string &name : numbered("t", 15)) {
		REQUIRE(library.deleteTag(name));
	}
	for (const std::string &tag : tags) {
		CHECK(library.addTag(id, tag));
	}
	CHECK(library.find(id)->tags == tags);
	CHECK(library.find(id)->fileOnlyTags.empty());
}

TEST_CASE("ReplayLibrary deletes a tag from the replays that hold it past a limit too")
{
	ReplayLibrary library;
	const uint64_t listed = library.addFound(foundAt(10, {"Fouls", "goals"}));
	std::vector<std::string> tags = numbered("t", 32);
	const std::string notUtf8 = "fouls\xC3";
	tags.insert(tags.end(), {"fouls", "offside", " FOULS ", notUtf8, "fouls 2"});
	const uint64_t past = library.addFound(foundAt(20, tags));
	const uint64_t without = library.addFound(foundAt(30, {"goals", notUtf8}));
	REQUIRE(library.list("fouls") == std::vector<uint64_t>{listed});

	CHECK(library.heldBy("fOULS") == std::vector<uint64_t>{listed, past});
	CHECK(library.heldBy("goals") == std::vector<uint64_t>{listed, without});
	CHECK(library.heldBy("offside") == std::vector<uint64_t>{past});
	CHECK(library.heldBy(notUtf8).empty());
	CHECK(library.heldBy("").empty());

	REQUIRE(library.deleteTag("fouls"));
	CHECK(library.heldBy("fouls").empty());
	CHECK(tapeloop::tagsToWrite(*library.find(listed)) == std::vector<std::string>{"goals"});
	std::vector<std::string> written = numbered("t", 32);
	written.insert(written.end(), {"offside", notUtf8, "fouls 2"});
	CHECK(tapeloop::tagsToWrite(*library.find(past)) == written);
	CHECK(tapeloop::tagsToWrite(*library.find(without)) == std::vector<std::string>{"goals", notUtf8});
}

TEST_CASE("ReplayLibrary counts the tags a file keeps in the room it has")
{
	ReplayLibrary library;
	// A tag left out, of 4000 bytes, leaves room for one of 48.
	const uint64_t id = library.addFound(foundAt(10, {std::string(4000, '\x01')}));
	CHECK(library.tagsOf(id).empty());
	CHECK_FALSE(library.addTag(id, repeated("a", 49)));
	CHECK(library.addTag(id, repeated("a", 48)));
	CHECK(library.tags().size() == 1);
}

TEST_CASE("ReplayLibrary looks a scan's tags up without going through the tag list")
{
	// Every tag of every replay new to the library, so that the list grows to its limit
	// and each tag past it is looked up against all of it.
	constexpr size_t kReplays = 200;
	constexpr size_t kTagsEach = 100;
	ReplayLibrary library;
	tapeloop::LeftOutTags leftOut;
	for (size_t r = 0; r < kReplays; ++r) {
		REQUIRE(library.addFound(foundAt(static_cast<int64_t>(r), numbered(std::to_string(r) + "-", kTagsEach)),
					 leftOut) != 0);
	}
	// 62 replays with 32 tags each, one with the last 16 the list has room for.
	CHECK(library.tags().size() == 2000);
	CHECK(leftOut.pastReplayLimit == 62 * 68);
	CHECK(leftOut.pastLibraryLimit == 84 + 137 * 100);
	// Two binary searches of 2000 names take 22 comparisons at most, where going through
	// the list would take up to 2000.
	constexpr size_t kTags = kReplays * kTagsEach;
	CHECK(library.tagComparisons() >= kTags);
	CHECK(library.tagComparisons() <= kTags * 24);
}

TEST_CASE("ReplayLibrary forgets the pick and the tags of what it lets go of")
{
	ReplayLibrary library;
	const uint64_t first = library.addCaptured(captureAt(10), "Liga");
	library.addCaptured(captureAt(20), "Liga");
	REQUIRE(library.addTag(first, "goals"));
	REQUIRE(library.pick(first));

	REQUIRE(library.remove(first));
	CHECK(library.list("goals").empty());
	CHECK(library.tagsOf(first).empty());

	const uint64_t third = library.addCaptured(captureAt(30), "Liga");
	REQUIRE(library.pick(third));
	library.clear();
	CHECK_FALSE(library.picked());
	CHECK(library.tagsOf(third).empty());
	CHECK(library.find(third) == nullptr);
	// Tags outlive their replays.
	CHECK(library.tags().size() == 1);
}

TEST_CASE("ReplayLibrary follows a captured replay until it is written")
{
	ReplayLibrary library;
	const ReplayCapture capture = captureAt(10, makeGops(3));
	const uint64_t id = library.addCaptured(capture, "Liga");
	const Replay *replay = library.find(id);
	REQUIRE(replay);
	CHECK(replay->state == ReplayState::Writing);
	CHECK(replay->uuid == capture.id);
	CHECK(replay->manifest.empty());
	CHECK(replay->sources == std::vector<tapeloop::ReplaySource>{{"camera", "Camera camera"}});
	REQUIRE(replay->index);
	CHECK(replay->index->sources[0].frameTimes.size() == 3 * tapeloop::test::kGopLength);

	tapeloop::ReplayIndex written = tapeloop::indexOf(capture);
	written.sources[0].gops[0].offset = 4096;
	CHECK(library.stored(id, "Liga/one.tplp", written));
	replay = library.find(id);
	CHECK(replay->state == ReplayState::Stored);
	CHECK(replay->manifest == fs::path("Liga/one.tplp"));
	CHECK(replay->index->sources[0].gops[0].offset == 4096);
	CHECK_FALSE(library.stored(id, "Liga/again.tplp", written));
	CHECK_FALSE(library.notSaved(id, "too late"));
	CHECK_FALSE(library.stored(99, "x.tplp", written));

	const uint64_t failed = library.addCaptured(captureAt(20), "Liga");
	CHECK(library.notSaved(failed, "disk full"));
	CHECK(library.find(failed)->state == ReplayState::NotSaved);
	CHECK(library.find(failed)->error == "disk full");
	CHECK_FALSE(library.notSaved(99, "unknown"));
	// Not saved, it still plays from the buffers, and is tagged in memory.
	CHECK(library.current() == failed);
	CHECK(library.pick(failed));
	CHECK(library.addTag(failed, "goals"));
}

TEST_CASE("ReplayLibrary shares where a captured replay's files are once they are written")
{
	ReplayLibrary library;
	const ReplayCapture capture = captureAt(10);
	const uint64_t id = library.addCaptured(capture, "Liga");
	const std::shared_ptr<tapeloop::ReplayFiles> files = library.find(id)->files;
	REQUIRE(files);
	CHECK_FALSE(files->get());
	// Set here when the store could not set them.
	REQUIRE(library.stored(id, "Liga/one.tplp", tapeloop::indexOf(capture)));
	REQUIRE(files->get());
	CHECK(files->get()->manifest == fs::path("Liga/one.tplp"));
	CHECK(files->get()->index == library.find(id)->index);

	const ReplayCapture second = captureAt(20);
	const uint64_t set = library.addCaptured(second, "Liga");
	const auto written = std::make_shared<const tapeloop::ReplayIndex>(tapeloop::indexOf(second));
	library.find(set)->files->set("Liga/two.tplp", written);
	REQUIRE(library.stored(set, "Liga/two.tplp", tapeloop::indexOf(second)));
	CHECK(library.find(set)->index == written);
	CHECK(library.find(set)->files->get()->index == written);

	CHECK(library.find(library.addFound(foundAt(30)))->files == nullptr);
}

TEST_CASE("ReplayLibrary points at the buffers' GOPs only while they live")
{
	ReplayLibrary library;
	uint64_t id = 0;
	{
		const Gops gops = makeGops(2);
		id = library.addCaptured(captureAt(10, gops), "Liga");
		const Replay *replay = library.find(id);
		REQUIRE(replay->live.size() == 1);
		REQUIRE(replay->live[0].size() == 2);
		CHECK(replay->live[0][0].lock() == gops[0]);
		CHECK(replay->live[0][1].lock() == gops[1]);
	}
	for (const std::weak_ptr<const Gop> &gop : library.find(id)->live[0]) {
		CHECK(gop.expired());
	}
}

TEST_CASE("ReplayLibrary forgets the frames of a replay the buffers no longer hold")
{
	ReplayLibrary library;
	Gops kept = makeGops(3);
	uint64_t stored = 0;
	uint64_t unsaved = 0;
	uint64_t writing = 0;
	uint64_t held = 0;
	{
		const Gops dropped = makeGops(2);
		stored = library.addCaptured(captureAt(10, dropped), "Liga");
		unsaved = library.addCaptured(captureAt(20, dropped), "Liga");
		writing = library.addCaptured(captureAt(30, dropped), "Liga");
		held = library.addCaptured(captureAt(40, kept), "Liga");
	}
	REQUIRE(library.stored(stored, "Liga/10.tplp", tapeloop::indexOf(captureAt(10, kept))));
	REQUIRE(library.notSaved(unsaved, "disk full"));
	REQUIRE(library.stored(held, "Liga/40.tplp", tapeloop::indexOf(captureAt(40, kept))));
	// Only the newest GOP of the one the buffers still hold is gone.
	kept.pop_back();

	CHECK(library.releaseExpired() == 2);
	CHECK(library.find(stored)->index == nullptr);
	CHECK(library.find(stored)->live.empty());
	CHECK(library.find(stored)->files == nullptr);
	CHECK(library.find(stored)->state == ReplayState::Stored);
	CHECK(library.find(stored)->sources.size() == 1);
	CHECK(library.find(unsaved)->index == nullptr);
	// Still being written, it needs its index when the store reports it.
	CHECK(library.find(writing)->index != nullptr);
	CHECK(library.find(writing)->files != nullptr);
	CHECK(library.find(held)->index != nullptr);
	CHECK(library.find(held)->files != nullptr);
	CHECK(library.find(held)->live[0].size() == 3);
	CHECK(library.releaseExpired() == 0);
	kept.clear();
	CHECK(library.releaseExpired() == 1);
	CHECK(library.find(held)->index == nullptr);
	CHECK(library.find(held)->files == nullptr);
}

TEST_CASE("ReplayLibrary takes replays found on disk with their tags")
{
	ReplayLibrary library;
	REQUIRE(library.createTag("Goals"));
	const uint64_t id = library.addFound(foundAt(10, {"goals", "Saves", "saves", " "}));
	const Replay *replay = library.find(id);
	REQUIRE(replay);
	CHECK(replay->state == ReplayState::Stored);
	CHECK(replay->capturedAt == wallClock(10));
	CHECK(replay->broadcast == "Copa");
	CHECK(replay->manifest == fs::path("Copa") / "10.tplp");
	CHECK(replay->sources.size() == 2);
	CHECK(replay->index == nullptr);
	CHECK(replay->live.empty());
	CHECK(replay->tags == std::vector<std::string>{"Goals", "Saves"});
	CHECK(std::vector<std::string>(library.tags().begin(), library.tags().end()) ==
	      std::vector<std::string>{"Goals", "Saves"});
	CHECK(library.list("saves") == std::vector<uint64_t>{id});
	CHECK(library.current() == id);
	CHECK(library.pick(id));
}

TEST_CASE("ReplayLibrary lists a damaged replay but never plays it")
{
	ReplayLibrary library;
	const uint64_t broken = library.addFound(damaged("broken.tplp"));
	const Replay *replay = library.find(broken);
	REQUIRE(replay);
	CHECK(replay->state == ReplayState::Damaged);
	CHECK(library.list() == std::vector<uint64_t>{broken});
	CHECK(library.current() == 0);
	CHECK_FALSE(library.pick(broken));
	CHECK_FALSE(library.addTag(broken, "goals"));
	const uint64_t good = library.addFound(foundAt(5));
	CHECK(library.current() == good);
}

TEST_CASE("ReplayLibrary damages a replay that misses a segment once it can no longer play")
{
	ReplayLibrary library;
	Gops gops = makeGops(2);
	ReplayCapture capture = captureAt(10, gops);
	const uint64_t found = library.addFound(foundAt(5));
	const uint64_t id = library.addCaptured(capture, "Copa");
	// Being written, it has no files to miss.
	CHECK_FALSE(library.missesSegment(id));
	CHECK_FALSE(library.missesSegment(99));
	REQUIRE(library.stored(id, "Copa/10.tplp", tapeloop::indexOf(capture)));
	CHECK(library.missesSegment(id));
	// Told once.
	CHECK_FALSE(library.missesSegment(id));
	CHECK(library.find(id)->state == ReplayState::Stored);

	SECTION("While the buffers hold it")
	{
		library.releaseExpired();
		CHECK(library.damageMissing(0) == 0);
		CHECK(library.find(id)->state == ReplayState::Stored);
	}
	capture.sources.clear();
	gops.clear();
	REQUIRE(library.releaseExpired() == 1);
	// While it plays.
	CHECK(library.damageMissing(id) == 0);
	CHECK(library.find(id)->state == ReplayState::Stored);
	CHECK(library.damageMissing(0) == 1);
	CHECK(library.find(id)->state == ReplayState::Damaged);
	CHECK(library.find(id)->capturedAt == wallClock(10));
	CHECK(library.find(found)->state == ReplayState::Stored);
	CHECK(library.damageMissing(0) == 0);
	CHECK_FALSE(library.missesSegment(id));
	// The one to show next does not become another on its own.
	CHECK(library.current() == id);
	CHECK_FALSE(library.pick(id));
	CHECK(library.pick(found));

	// Its files put back, a scan finds it again, and it can be played.
	CHECK(library.addFound(damaged("10.tplp")) == 0);
	FoundReplay back = foundAt(10);
	back.id = capture.id;
	CHECK(library.addFound(back) == id);
	CHECK(library.addFound(back) == 0);
	CHECK(library.size() == 2);
	CHECK(library.find(id)->state == ReplayState::Stored);
	CHECK(library.pick(id));
	// Deleted again, that is found again.
	CHECK(library.missesSegment(id));
	CHECK(library.damageMissing(0) == 1);
	CHECK(library.addFound(back) == id);
	REQUIRE(library.remove(id));
	CHECK(library.addFound(back) != 0);
}

TEST_CASE("ReplayLibrary lists a replay once when a scan finds its files back")
{
	ReplayLibrary library;
	const uint64_t before = library.addFound(damaged("other.tplp"));
	const uint64_t broken = library.addFound(damaged("10.tplp"));
	const uint64_t playing = library.addFound(foundAt(5, {"saves"}));
	REQUIRE(library.pick(playing));

	FoundReplay back = foundAt(10, {"goals", "Saves"});
	back.segments = {"wide-000001.tpls"};
	CHECK(library.addFound(back) == broken);
	CHECK(library.size() == 3);
	const Replay *replay = library.find(broken);
	REQUIRE(replay);
	CHECK(replay->id == broken);
	CHECK(replay->state == ReplayState::Stored);
	CHECK(replay->uuid == back.id);
	CHECK(replay->capturedAt == wallClock(10));
	CHECK(replay->sources.size() == 2);
	CHECK(replay->segments == back.segments);
	CHECK(replay->tags == std::vector<std::string>{"goals", "saves"});
	CHECK(library.tags().size() == 2);
	CHECK(library.list("goals") == std::vector<uint64_t>{broken});
	CHECK(library.current() == playing);
	CHECK(library.find(before)->state == ReplayState::Damaged);

	// Known by its id and by its file, until it is removed.
	FoundReplay moved = back;
	moved.manifest = fs::path("Copa") / "moved.tplp";
	CHECK(library.addFound(moved) == 0);
	CHECK(library.addFound(damaged("10.tplp")) == 0);
	REQUIRE(library.remove(broken));
	const uint64_t again = library.addFound(damaged("10.tplp"));
	CHECK(again != 0);
	CHECK(again != broken);
	CHECK(library.addFound(moved) != 0);
}

TEST_CASE("ReplayLibrary keeps a damaged replay when its files are back and taking it in fails")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	const FoundReplay back = foundAt(10, {"goals", "fouls"});
	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		REQUIRE(skip < 60);
		ReplayLibrary library;
		const uint64_t broken = library.addFound(damaged("10.tplp"));
		uint64_t added = 0;
		{
			tapeloop::test::AllocationFailure failure(skip);
			try {
				added = library.addFound(back);
			} catch (const std::bad_alloc &) {
			}
		}
		if (added != 0) {
			CHECK(added == broken);
			break;
		}
		CHECK(library.find(broken)->state == ReplayState::Damaged);
		CHECK(library.tags().empty());
		// Its id is not taken for one the library has.
		CHECK(library.addFound(back) == broken);
	}
}

TEST_CASE("ReplayLibrary gives the segments of the stored replays of a folder")
{
	ReplayLibrary library;
	FoundReplay one = foundAt(10);
	one.segments = {"wide-000001.tpls"};
	FoundReplay two = foundAt(20);
	two.segments = {"wide-000001.tpls", "close-000001.tpls"};
	FoundReplay elsewhere = foundAt(30);
	elsewhere.manifest = fs::path("Liga") / "30.tplp";
	elsewhere.segments = {"wide-000001.tpls"};
	const uint64_t first = library.addFound(one);
	const uint64_t second = library.addFound(two);
	REQUIRE(library.addFound(elsewhere) != 0);
	// Without segments of its own, and damaged.
	REQUIRE(library.addFound(foundAt(40)) != 0);
	REQUIRE(library.addFound(damaged("broken.tplp")) != 0);
	// Being written, and not saved.
	const ReplayCapture capture = captureAt(50);
	const uint64_t captured = library.addCaptured(capture, "Copa");
	REQUIRE(library.notSaved(library.addCaptured(captureAt(60), "Copa"), "disk full"));

	std::vector<tapeloop::ReplaySegments> segments = library.segmentsIn("Copa");
	REQUIRE(segments.size() == 2);
	CHECK(segments[0].replay == first);
	CHECK(segments[0].names == one.segments);
	CHECK(segments[1].replay == second);
	CHECK(segments[1].names == two.segments);

	tapeloop::ReplayIndex written = tapeloop::indexOf(capture);
	written.sources[0].gops[0].segment = 3;
	REQUIRE(library.stored(captured, "Copa/50.tplp", std::move(written)));
	REQUIRE(library.missesSegment(first));
	segments = library.segmentsIn("Copa");
	REQUIRE(segments.size() == 2);
	CHECK(segments[0].replay == second);
	CHECK(segments[1].replay == captured);
	CHECK(segments[1].names == std::vector<std::string>{"camera-000003.tpls"});
}

TEST_CASE("ReplayLibrary does not take a replay twice")
{
	ReplayLibrary library;
	const ReplayCapture capture = captureAt(10);
	const uint64_t captured = library.addCaptured(capture, "Liga");
	FoundReplay found = foundAt(10);
	found.id = capture.id;
	CHECK(library.addFound(found) == 0);
	CHECK(library.addFound(damaged("broken.tplp")) != 0);
	CHECK(library.addFound(damaged("broken.tplp")) == 0);
	CHECK(library.addFound(damaged("other.tplp")) != 0);
	CHECK(library.size() == 3);
	CHECK(library.current() == captured);
}

TEST_CASE("ReplayLibrary knows a replay by its id or its file until it lets go of it")
{
	ReplayLibrary library;
	const FoundReplay intact = foundAt(10);
	const FoundReplay broken = damaged("broken.tplp");
	const uint64_t intactId = library.addFound(intact);
	const uint64_t brokenId = library.addFound(broken);
	REQUIRE(intactId != 0);
	REQUIRE(brokenId != 0);
	FoundReplay moved = intact;
	moved.manifest = fs::path("Copa") / "moved.tplp";
	CHECK(library.addFound(intact) == 0);
	CHECK(library.addFound(moved) == 0);
	CHECK(library.addFound(broken) == 0);
	// Damaged since it was listed.
	CHECK(library.addFound(damaged("10.tplp")) == 0);
	CHECK(library.size() == 2);

	SECTION("After removing them")
	{
		REQUIRE(library.remove(intactId));
		REQUIRE(library.remove(brokenId));
	}
	SECTION("After clearing the library")
	{
		library.clear();
	}
	CHECK(library.addFound(damaged("10.tplp")) != 0);
	CHECK(library.addFound(intact) != 0);
	CHECK(library.addFound(broken) != 0);
	CHECK(library.addFound(intact) == 0);
	CHECK(library.addFound(broken) == 0);
	CHECK(library.size() == 2);
}

TEST_CASE("ReplayLibrary knows a captured replay when a scan finds it")
{
	ReplayLibrary library;
	const ReplayCapture capture = captureAt(10);
	const uint64_t id = library.addCaptured(capture, "Copa");
	FoundReplay found = foundAt(10);
	found.id = capture.id;
	const FoundReplay broken = damaged("10.tplp");

	SECTION("While it is being written")
	{
		CHECK(library.addFound(found) == 0);
		// Its file is not known yet.
		CHECK(library.addFound(broken) != 0);
		REQUIRE(library.remove(id));
		CHECK(library.addFound(found) != 0);
	}
	SECTION("Once it could not be saved")
	{
		REQUIRE(library.notSaved(id, "disk full"));
		CHECK(library.addFound(found) == 0);
		REQUIRE(library.remove(id));
		CHECK(library.addFound(found) != 0);
	}
	SECTION("Once it is stored")
	{
		// No scan finds a replay without a manifest, but one shows whether the library
		// still goes by the manifest its own replay had, none, before it was stored.
		FoundReplay unnamed = broken;
		unnamed.manifest.clear();
		CHECK(library.addFound(unnamed) == 0);
		REQUIRE(library.stored(id, found.manifest, tapeloop::indexOf(capture)));
		CHECK(library.addFound(unnamed) != 0);
		CHECK(library.addFound(found) == 0);
		CHECK(library.addFound(broken) == 0);
		REQUIRE(library.remove(id));
		CHECK(library.addFound(broken) != 0);
		CHECK(library.addFound(found) != 0);
	}
}

TEST_CASE("ReplayLibrary knows a file two replays share until both are gone")
{
	ReplayLibrary library;
	const FoundReplay found = foundAt(10);
	// Another replay in the file since the first scan.
	FoundReplay replaced = foundAt(20);
	replaced.manifest = found.manifest;
	const FoundReplay broken = damaged("10.tplp");
	const uint64_t first = library.addFound(found);
	const uint64_t second = library.addFound(replaced);
	REQUIRE(first != 0);
	REQUIRE(second != 0);
	CHECK(library.size() == 2);
	SECTION("The first one first")
	{
		REQUIRE(library.remove(first));
		CHECK(library.addFound(broken) == 0);
		REQUIRE(library.remove(second));
	}
	SECTION("The second one first")
	{
		REQUIRE(library.remove(second));
		CHECK(library.addFound(broken) == 0);
		REQUIRE(library.remove(first));
	}
	CHECK(library.addFound(broken) != 0);
}

TEST_CASE("ReplayLibrary is unchanged when noting that a replay is stored fails")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	const ReplayCapture capture = captureAt(10);
	const FoundReplay broken = damaged("a name too long to be kept without an allocation.tplp");
	bool stored = false;
	for (size_t skip = 0; !stored; ++skip) {
		CAPTURE(skip);
		REQUIRE(skip < 40);
		ReplayLibrary library;
		const uint64_t id = library.addCaptured(capture, "Copa");
		fs::path manifest = broken.manifest;
		tapeloop::ReplayIndex index = tapeloop::indexOf(capture);
		{
			tapeloop::test::AllocationFailure failure(skip);
			try {
				stored = library.stored(id, std::move(manifest), std::move(index));
			} catch (const std::bad_alloc &) {
			}
		}
		if (!stored) {
			CHECK(library.find(id)->state == ReplayState::Writing);
			CHECK(library.find(id)->manifest.empty());
		}
		CHECK((library.addFound(broken) == 0) == stored);
	}
}

TEST_CASE("ReplayLibrary takes in what a scan finds without going through the replays it has")
{
	constexpr size_t kReplays = 50'000;
	ReplayLibrary library;
	const size_t before = ReplayLibrary::keyComparisons();
	size_t added = 0;
	for (size_t i = 0; i < kReplays; ++i) {
		const FoundReplay found = i % 2 == 0 ? damaged("empty-" + std::to_string(i) + ".tplp")
						     : foundAt(static_cast<int64_t>(i));
		if (library.addFound(found) != 0) {
			++added;
		}
	}
	const size_t compared = ReplayLibrary::keyComparisons() - before;
	CHECK(added == kReplays);
	// Each is looked up once and goes into at most two maps of up to 50,000 keys, no
	// deeper than 32: fewer than 100 comparisons, where going through the replays takes
	// 25,000 on average.
	CHECK(compared >= kReplays);
	CHECK(compared <= kReplays * 100);
}

TEST_CASE("ReplayLibrary knows the replay captured last")
{
	ReplayLibrary library;
	CHECK(library.lastCaptured() == 0);
	library.addFound(foundAt(5));
	CHECK(library.lastCaptured() == 0);
	const uint64_t first = library.addCaptured(captureAt(10), "Liga");
	CHECK(library.lastCaptured() == first);
	const uint64_t found = library.addFound(foundAt(20));
	REQUIRE(library.pick(found));
	CHECK(library.lastCaptured() == first);
	const uint64_t second = library.addCaptured(captureAt(30), "Liga");
	CHECK(library.lastCaptured() == second);
	ReplayCapture empty = captureAt(40);
	empty.sources.clear();
	library.addCaptured(empty, "Liga");
	CHECK(library.lastCaptured() == second);
}

TEST_CASE("ReplayLibrary orders replays by when they were captured")
{
	ReplayLibrary library;
	const uint64_t captured = library.addCaptured(captureAt(100), "Liga");
	const uint64_t older = library.addFound(foundAt(50));
	CHECK(library.list() == std::vector<uint64_t>{captured, older});
	CHECK(library.current() == captured);
	// A replay with a later capture time, from a clock set ahead: listed first, but the
	// one captured last is still the one to play.
	const uint64_t later = library.addFound(foundAt(200));
	CHECK(library.list() == std::vector<uint64_t>{later, captured, older});
	CHECK(library.current() == captured);
	// With the capture gone, the newest is.
	REQUIRE(library.remove(captured));
	CHECK(library.current() == later);
}
