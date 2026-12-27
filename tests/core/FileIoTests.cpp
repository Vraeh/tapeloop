// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/FileIo.hpp"

#include "ClaimHookScope.hpp"
#include "FifoWatchdog.hpp"
#include "LeaseHolder.hpp"
#ifdef _WIN32
#include "OpenedHandles.hpp"
#endif
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/stat.h>
#endif

#ifdef __linux__
#include <sys/syscall.h>
#include <unistd.h>
#endif

using tapeloop::File;
using tapeloop::RenameResult;
using tapeloop::test::ClaimHookScope;
#ifdef _WIN32
using tapeloop::test::OpenedHandle;
using tapeloop::test::OpenedHandles;
#endif
using tapeloop::test::TempDirectory;

namespace {

std::vector<uint8_t> pattern(size_t size, uint8_t seed)
{
	std::vector<uint8_t> bytes(size);
	for (size_t i = 0; i < size; ++i) {
		bytes[i] = static_cast<uint8_t>(seed + i * 7);
	}
	return bytes;
}

std::vector<uint8_t> readAll(File &file)
{
	std::vector<uint8_t> bytes(static_cast<size_t>(file.size()));
	REQUIRE(file.readAt(0, bytes) == bytes.size());
	return bytes;
}

#ifndef _WIN32

// The errors the file hook gives exclusive renames and links, 0 to let them run.
int renameError = 0;
int linkError = 0;

int refusingHook(std::string_view call, const std::filesystem::path &) noexcept
{
	if (call == "exclusive rename") {
		return renameError;
	}
	return call == "link" ? linkError : 0;
}

// The same, with every directory flush failing.
int unflushedHook(std::string_view call, const std::filesystem::path &path) noexcept
{
	return call == "directory flush" ? EIO : refusingHook(call, path);
}

// The same, with the old name of a linked file staying.
int keptNameHook(std::string_view call, const std::filesystem::path &path) noexcept
{
	return call == "unlink" ? EACCES : refusingHook(call, path);
}

// The status flags of the one descriptor this process has open on the file at path.
int statusFlagsOf(const std::filesystem::path &path)
{
	struct stat wanted{};
	REQUIRE(::stat(path.c_str(), &wanted) == 0);
	rlimit limit{};
	REQUIRE(::getrlimit(RLIMIT_NOFILE, &limit) == 0);
	const int end = static_cast<int>(std::min<rlim_t>(limit.rlim_cur, 65536));
	int found = -1;
	for (int fd = 0; fd < end; ++fd) {
		struct stat info{};
		if (::fstat(fd, &info) == 0 && info.st_dev == wanted.st_dev && info.st_ino == wanted.st_ino) {
			REQUIRE(found < 0);
			found = fd;
		}
	}
	REQUIRE(found >= 0);
	const int flags = ::fcntl(found, F_GETFL);
	REQUIRE(flags >= 0);
	return flags;
}

#endif

#ifdef __linux__

// Values of linux/ioprio.h, which not every distribution ships.
constexpr long kIoWhoProcess = 1;
constexpr long kIoBestEffort = 2L << 13;
constexpr long kIoHighest = kIoBestEffort | 0;
constexpr long kIoLowest = kIoBestEffort | 7;

struct IoPriorityCall {
	long result = -1;
	int error = 0;
};

// Both act on the calling thread, which id 0 stands for.
IoPriorityCall setIoPriority(long priority)
{
	const long result = ::syscall(SYS_ioprio_set, kIoWhoProcess, 0L, priority);
	return {result, result < 0 ? errno : 0};
}

IoPriorityCall ioPriority()
{
	const long result = ::syscall(SYS_ioprio_get, kIoWhoProcess, 0L);
	return {result, result < 0 ? errno : 0};
}

struct CpuPriority {
	int policy = -1;
	int nice = 0;

	bool operator==(const CpuPriority &) const = default;
};

// Of the calling thread, which on Linux has a nice value of its own.
CpuPriority cpuPriority()
{
	return {::sched_getscheduler(0), ::getpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)))};
}

#endif

#ifdef _WIN32

int refuseLowPriority(std::string_view call, const std::filesystem::path &) noexcept
{
	return call == "low priority" ? ERROR_INVALID_PARAMETER : 0;
}

#endif

} // namespace

TEST_CASE("a new file is written and read back at any offset")
{
	TempDirectory dir;
	const auto path = dir.path() / "segment";
	const std::vector<uint8_t> head = pattern(100, 1);
	const std::vector<uint8_t> tail = pattern(300, 2);
	File file(path, File::Mode::CreateNew);
	REQUIRE(file.isOpen());
	file.writeAt(0, head);
	file.writeAt(8192, tail);
	file.flush();
	REQUIRE(file.size() == 8192 + tail.size());

	std::vector<uint8_t> read(tail.size());
	REQUIRE(file.readAt(8192, read) == tail.size());
	CHECK(read == tail);
	read.resize(head.size());
	REQUIRE(file.readAt(0, read) == head.size());
	CHECK(read == head);
	// Nothing was written between them.
	std::vector<uint8_t> gap(16, 0xFF);
	REQUIRE(file.readAt(4096, gap) == gap.size());
	CHECK(gap == std::vector<uint8_t>(16, 0));
}

TEST_CASE("reading at the end of a file returns what is there")
{
	TempDirectory dir;
	File file(dir.path() / "short", File::Mode::CreateNew);
	file.writeAt(0, pattern(50, 3));
	std::vector<uint8_t> read(100);
	CHECK(file.readAt(40, read) == 10);
	CHECK(file.readAt(50, read) == 0);
	CHECK(file.readAt(5000, read) == 0);
}

TEST_CASE("a new file is never one that exists")
{
	TempDirectory dir;
	const auto path = dir.path() / "taken";
	{
		File first(path, File::Mode::CreateNew);
		first.writeAt(0, pattern(10, 4));
	}
	try {
		File(path, File::Mode::CreateNew).close();
		FAIL("created a file that exists");
	} catch (const std::system_error &e) {
		CHECK(e.code() == std::errc::file_exists);
	}
	File again(path, File::Mode::ReadOnly);
	CHECK(readAll(again) == pattern(10, 4));
}

TEST_CASE("a new file is never made through a link at its name")
{
	TempDirectory dir;
	const auto path = dir.path() / "taken";
	std::error_code error;
	std::filesystem::create_symlink(dir.path() / "nothing", path, error);
	if (error) {
		SKIP("links cannot be made here: " << error.message());
	}
	try {
		File(path, File::Mode::CreateNew).close();
		FAIL("created a file through a link");
	} catch (const std::system_error &e) {
		CHECK(e.code() == std::errc::file_exists);
	}
	CHECK(std::filesystem::is_symlink(path));
	CHECK_FALSE(std::filesystem::exists(dir.path() / "nothing"));
}

TEST_CASE("a name is taken by anything that has it, without following links")
{
	TempDirectory dir;
	CHECK_FALSE(tapeloop::nameTaken(dir.path() / "free"));
	File(dir.path() / "file", File::Mode::CreateNew).close();
	CHECK(tapeloop::nameTaken(dir.path() / "file"));
	CHECK(tapeloop::nameTaken(dir.path()));
	std::error_code error;
	std::filesystem::create_symlink(dir.path() / "nothing", dir.path() / "dangling", error);
	if (error) {
		SKIP("links cannot be made here: " << error.message());
	}
	CHECK(tapeloop::nameTaken(dir.path() / "dangling"));
	std::filesystem::create_symlink("loop", dir.path() / "loop");
	CHECK(tapeloop::nameTaken(dir.path() / "loop"));
#ifndef _WIN32
	// A name the file system refuses cannot be checked.
	CHECK(tapeloop::nameTaken(dir.path() / std::string(300, 'n')));
#endif
}

TEST_CASE("opening a file that does not exist fails")
{
	TempDirectory dir;
	CHECK_THROWS_AS(File(dir.path() / "missing", File::Mode::ReadOnly), std::system_error);
	CHECK_THROWS_AS(File(dir.path() / "missing", File::Mode::ReadWrite), std::system_error);
	CHECK_THROWS_AS(File(dir.path() / "no-such-dir" / "file", File::Mode::CreateNew), std::system_error);
	CHECK_FALSE(std::filesystem::exists(dir.path() / "missing"));
}

TEST_CASE("a directory cannot be read as a file")
{
	TempDirectory dir;
	// Windows refuses to open it, POSIX systems refuse to read it.
	const auto readDirectory = [&] {
		File file(dir.path(), File::Mode::ReadOnly);
		std::vector<uint8_t> bytes(16);
		file.readAt(0, bytes);
	};
	CHECK_THROWS_AS(readDirectory(), std::system_error);
}

TEST_CASE("a device is not opened as a file")
{
#ifdef _WIN32
	const std::filesystem::path device = L"\\\\.\\NUL";
#else
	const std::filesystem::path device = "/dev/null";
#endif
	for (const File::Mode mode : {File::Mode::ReadOnly, File::Mode::ReadWrite}) {
		try {
			File file(device, mode);
			FAIL("opened a device as a file");
		} catch (const std::system_error &e) {
			CHECK(e.code() == std::errc::invalid_argument);
		}
	}
}

#ifndef _WIN32
TEST_CASE("a named pipe is refused without waiting for a writer")
{
	TempDirectory dir;
	const auto path = dir.path() / "replay.tplp";
	// The watchdog lets an open that waits for a writer go, so that it fails the test
	// instead of hanging it.
	const tapeloop::test::FifoWatchdog watchdog(path);
	CHECK_THROWS_AS(File(path, File::Mode::ReadOnly), std::system_error);
	CHECK_THROWS_AS(File(path, File::Mode::ReadWrite), std::system_error);
	CHECK_FALSE(watchdog.released());
}

TEST_CASE("only the open of a file is kept from waiting")
{
	TempDirectory dir;
	const auto path = dir.path() / "segment";
	{
		const File created(path, File::Mode::CreateNew);
		CHECK((statusFlagsOf(path) & O_NONBLOCK) == 0);
	}
	for (const File::Mode mode : {File::Mode::ReadOnly, File::Mode::ReadWrite}) {
		const File file(path, mode);
		CHECK((statusFlagsOf(path) & O_NONBLOCK) == 0);
	}
}
#endif

#ifdef __linux__
TEST_CASE("an open waits for a lease on the file to be let go")
{
	using tapeloop::test::LeaseHolder;
	TempDirectory dir;
	const auto path = dir.path() / "replay.tplp";
	File(path, File::Mode::CreateNew).writeAt(0, pattern(40, 8));
	{
		LeaseHolder holder(path, LeaseHolder::Kind::Write, std::chrono::milliseconds(200));
		if (!holder.held()) {
			SKIP("no lease can be taken here");
		}
		File file(path, File::Mode::ReadOnly);
		CHECK(readAll(file) == pattern(40, 8));
		CHECK(holder.letGo());
	}
	{
		LeaseHolder holder(path, LeaseHolder::Kind::Read, std::chrono::milliseconds(200));
		REQUIRE(holder.held());
		File(path, File::Mode::ReadWrite).writeAt(0, pattern(40, 9));
		CHECK(holder.letGo());
	}
	File file(path, File::Mode::ReadOnly);
	CHECK(readAll(file) == pattern(40, 9));
}

TEST_CASE("an open gives up on a lease that is not let go")
{
	using tapeloop::test::LeaseHolder;
	TempDirectory dir;
	const auto path = dir.path() / "replay.tplp";
	File(path, File::Mode::CreateNew).writeAt(0, pattern(40, 8));
	// Longer than the open waits and shorter than the kernel gives a holder by default,
	// so an open that waited for the holder would succeed.
	LeaseHolder holder(path, LeaseHolder::Kind::Write, std::chrono::seconds(10));
	if (!holder.held()) {
		SKIP("no lease can be taken here");
	}
	try {
		File file(path, File::Mode::ReadOnly);
		FAIL("opened a file whose lease was not let go");
	} catch (const std::system_error &e) {
		CHECK(e.code() == std::errc::operation_would_block);
	}
	CHECK(holder.letGo());
}
#endif

TEST_CASE("a failed call reports the error it got and the path")
{
	TempDirectory dir;
	const auto missing = dir.path() / "missing.tplp";
	try {
		File file(missing, File::Mode::ReadOnly);
		FAIL("opened a file that does not exist");
	} catch (const std::system_error &e) {
		CHECK(e.code() == std::errc::no_such_file_or_directory);
		CHECK(std::string(e.what()).find("missing.tplp") != std::string::npos);
	}
}

TEST_CASE("a file opened read-only refuses writes")
{
	TempDirectory dir;
	const auto path = dir.path() / "manifest";
	File(path, File::Mode::CreateNew).writeAt(0, pattern(20, 5));
	File file(path, File::Mode::ReadOnly);
	CHECK_THROWS_AS(file.writeAt(0, pattern(4, 6)), std::system_error);
	CHECK(readAll(file) == pattern(20, 5));
}

TEST_CASE("an existing file is written in place")
{
	TempDirectory dir;
	const auto path = dir.path() / "manifest";
	File(path, File::Mode::CreateNew).writeAt(0, pattern(4096 * 3, 7));
	{
		File file(path, File::Mode::ReadWrite);
		file.writeAt(4096, pattern(4096, 8));
		file.flush();
	}
	File file(path, File::Mode::ReadOnly);
	std::vector<uint8_t> expected = pattern(4096 * 3, 7);
	const std::vector<uint8_t> slot = pattern(4096, 8);
	std::copy(slot.begin(), slot.end(), expected.begin() + 4096);
	CHECK(readAll(file) == expected);
}

TEST_CASE("a reader sees what a writer appends while both are open")
{
	TempDirectory dir;
	const auto path = dir.path() / "segment";
	File writer(path, File::Mode::CreateNew);
	writer.writeAt(0, pattern(4096, 9));
	File reader(path, File::Mode::ReadOnly);
	CHECK(readAll(reader) == pattern(4096, 9));
	writer.writeAt(4096, pattern(4096, 10));
	std::vector<uint8_t> appended(4096);
	REQUIRE(reader.readAt(4096, appended) == appended.size());
	CHECK(appended == pattern(4096, 10));
}

TEST_CASE("a file moves its handle and closes once")
{
	TempDirectory dir;
	File first(dir.path() / "a", File::Mode::CreateNew);
	File moved(std::move(first));
	CHECK_FALSE(first.isOpen());
	CHECK(moved.isOpen());
	moved.writeAt(0, pattern(8, 11));

	File other(dir.path() / "b", File::Mode::CreateNew);
	other = std::move(moved);
	CHECK_FALSE(moved.isOpen());
	REQUIRE(other.isOpen());
	CHECK(readAll(other) == pattern(8, 11));
	other.close();
	other.close();
	CHECK_FALSE(other.isOpen());
	CHECK_FALSE(File().isOpen());
}

TEST_CASE("a rename replaces the file it lands on")
{
	TempDirectory dir;
	const auto part = dir.path() / "replay.tplp.part";
	const auto published = dir.path() / "replay.tplp";
	File(part, File::Mode::CreateNew).writeAt(0, pattern(30, 12));
	File(published, File::Mode::CreateNew).writeAt(0, pattern(60, 13));
	CHECK(tapeloop::renameFile(part, published) == RenameResult::Durable);
	CHECK_FALSE(std::filesystem::exists(part));
	File file(published, File::Mode::ReadOnly);
	CHECK(readAll(file) == pattern(30, 12));
	CHECK_THROWS_AS(tapeloop::renameFile(part, published), std::system_error);
}

TEST_CASE("an exclusive rename leaves a file that has the name alone")
{
	TempDirectory dir;
	const auto part = dir.path() / "replay.tplp.part";
	const auto published = dir.path() / "replay.tplp";
	File(part, File::Mode::CreateNew).writeAt(0, pattern(30, 12));
	File(published, File::Mode::CreateNew).writeAt(0, pattern(60, 13));
	CHECK(tapeloop::renameIfFree(part, published) == RenameResult::NameTaken);
	{
		File kept(published, File::Mode::ReadOnly);
		CHECK(readAll(kept) == pattern(60, 13));
		File left(part, File::Mode::ReadOnly);
		CHECK(readAll(left) == pattern(30, 12));
	}
	std::filesystem::remove(published);
	CHECK(tapeloop::renameIfFree(part, published) == RenameResult::Durable);
	CHECK_FALSE(std::filesystem::exists(part));
	{
		File file(published, File::Mode::ReadOnly);
		CHECK(readAll(file) == pattern(30, 12));
	}
	CHECK_THROWS_AS(tapeloop::renameIfFree(part, dir.path() / "other.tplp"), std::system_error);
}

#ifndef _WIN32

TEST_CASE("an exclusive rename claims the name with a link where it cannot rename so")
{
	TempDirectory dir;
	const auto part = dir.path() / "replay.tplp.part";
	const auto published = dir.path() / "replay.tplp";
	File(part, File::Mode::CreateNew).writeAt(0, pattern(30, 12));
	File(published, File::Mode::CreateNew).writeAt(0, pattern(60, 13));
	renameError = EINVAL;
	linkError = 0;
	const ClaimHookScope hook(refusingHook);
	CHECK(tapeloop::renameIfFree(part, published) == RenameResult::NameTaken);
	{
		File kept(published, File::Mode::ReadOnly);
		CHECK(readAll(kept) == pattern(60, 13));
	}
	std::filesystem::remove(published);
	CHECK(tapeloop::renameIfFree(part, published) == RenameResult::Durable);
	CHECK_FALSE(std::filesystem::exists(part));
	File file(published, File::Mode::ReadOnly);
	CHECK(readAll(file) == pattern(30, 12));
}

// File systems refuse what they lack with different errors, and none of them may fail the
// rename.
TEST_CASE("an exclusive rename looks at the name where it can neither rename so nor link")
{
	for (const int refused : {ENOSYS, EPERM, EOPNOTSUPP, EXDEV}) {
		CAPTURE(refused);
		TempDirectory dir;
		const auto part = dir.path() / "replay.tplp.part";
		const auto published = dir.path() / "replay.tplp";
		File(part, File::Mode::CreateNew).writeAt(0, pattern(30, 12));
		renameError = EINVAL;
		linkError = refused;
		const ClaimHookScope hook(refusingHook);
		std::filesystem::create_symlink(dir.path() / "nothing", published);
		CHECK(tapeloop::renameIfFree(part, published) == RenameResult::NameTaken);
		CHECK(std::filesystem::is_symlink(published));
		CHECK_FALSE(std::filesystem::exists(dir.path() / "nothing"));
		std::filesystem::remove(published);
		CHECK(tapeloop::renameIfFree(part, published) == RenameResult::Durable);
		CHECK_FALSE(std::filesystem::exists(part));
		File file(published, File::Mode::ReadOnly);
		CHECK(readAll(file) == pattern(30, 12));
		CHECK_THROWS_AS(tapeloop::renameIfFree(part, dir.path() / "other.tplp"), std::system_error);
	}
}

#endif

#ifndef _WIN32

TEST_CASE("a rename whose directory cannot be flushed is told apart from one that failed")
{
	TempDirectory dir;
	const auto part = dir.path() / "replay.tplp.part";
	const auto published = dir.path() / "replay.tplp";
	const ClaimHookScope hook(unflushedHook);
	const auto checkRenamed = [&] {
		CHECK_FALSE(std::filesystem::exists(part));
		File file(published, File::Mode::ReadOnly);
		CHECK(readAll(file) == pattern(30, 12));
	};
	// Exclusively, with a link, and by looking at the name first.
	for (const auto &[renameFails, linkFails] :
	     std::initializer_list<std::pair<int, int>>{{0, 0}, {EINVAL, 0}, {EINVAL, EPERM}}) {
		CAPTURE(renameFails, linkFails);
		renameError = renameFails;
		linkError = linkFails;
		File(part, File::Mode::CreateNew).writeAt(0, pattern(30, 12));
		std::error_code flushError;
		CHECK(tapeloop::renameIfFree(part, published, &flushError) == RenameResult::NotDurable);
		CHECK(flushError == std::errc::io_error);
		checkRenamed();
		std::filesystem::remove(published);
		CHECK_THROWS_AS(tapeloop::renameIfFree(part, published), std::system_error);
	}
	File(part, File::Mode::CreateNew).writeAt(0, pattern(30, 12));
	std::error_code flushError;
	CHECK(tapeloop::renameFile(part, published, &flushError) == RenameResult::NotDurable);
	CHECK(flushError == std::errc::io_error);
	checkRenamed();
	CHECK_THROWS_AS(tapeloop::renameFile(part, published), std::system_error);
	CHECK_THROWS_AS(tapeloop::syncDirectory(dir.path()), std::system_error);
}

TEST_CASE("a rename made with a link holds when the old name cannot be removed")
{
	TempDirectory dir;
	const auto part = dir.path() / "replay.tplp.part";
	const auto published = dir.path() / "replay.tplp";
	File(part, File::Mode::CreateNew).writeAt(0, pattern(30, 12));
	renameError = EINVAL;
	linkError = 0;
	const ClaimHookScope hook(keptNameHook);
	CHECK(tapeloop::renameIfFree(part, published) == RenameResult::Durable);
	CHECK(std::filesystem::exists(part));
	std::filesystem::remove(part);
	File file(published, File::Mode::ReadOnly);
	CHECK(readAll(file) == pattern(30, 12));
}

#endif

TEST_CASE("a directory can be made durable")
{
	TempDirectory dir;
	std::filesystem::create_directory(dir.path() / "data");
	File(dir.path() / "data" / "segment", File::Mode::CreateNew).flush();
	CHECK_NOTHROW(tapeloop::syncDirectory(dir.path() / "data"));
#ifndef _WIN32
	CHECK_THROWS_AS(tapeloop::syncDirectory(dir.path() / "missing"), std::system_error);
#endif
}

TEST_CASE("paths keep their UTF-8 spelling")
{
	TempDirectory dir;
	const std::string name = "F\xC3\xBAtbol 2026-10-09 21-00";
	const std::filesystem::path path = dir.path() / tapeloop::pathFromUtf8(name);
	CHECK(tapeloop::utf8FromPath(path.filename()) == name);
	std::filesystem::create_directory(path);
	std::vector<std::string> found;
	for (const auto &entry : std::filesystem::directory_iterator(dir.path())) {
		found.push_back(tapeloop::utf8FromPath(entry.path().filename()));
	}
	CHECK(found == std::vector<std::string>{name});
	CHECK(tapeloop::utf8FromPath(tapeloop::pathFromUtf8("")).empty());
}

TEST_CASE("a writer thread can lower its I/O priority")
{
	bool lowered = false;
	std::thread([&] { lowered = tapeloop::lowerThreadIoPriority(); }).join();
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
	CHECK(lowered);
#else
	CHECK_FALSE(lowered);
#endif
}

#ifdef __linux__

// Both threads start at the highest level, because one that never set a priority reads as
// the one it inherits, which under ionice can be the lowest level already.
TEST_CASE("a writer thread's I/O priority reads back as the lowest best-effort level")
{
	IoPriorityCall otherSet;
	IoPriorityCall otherAfter;
	IoPriorityCall writerSet;
	IoPriorityCall writerBefore;
	IoPriorityCall writerAfter;
	CpuPriority cpuBefore;
	CpuPriority cpuAfter;
	bool lowered = false;
	std::thread([&] {
		otherSet = setIoPriority(kIoHighest);
		std::thread([&] {
			writerSet = setIoPriority(kIoHighest);
			writerBefore = ioPriority();
			cpuBefore = cpuPriority();
			lowered = tapeloop::lowerThreadIoPriority();
			writerAfter = ioPriority();
			cpuAfter = cpuPriority();
		}).join();
		otherAfter = ioPriority();
	}).join();

	CHECK(otherSet.error == 0);
	CHECK(writerSet.error == 0);
	CHECK(writerBefore.error == 0);
	CHECK(writerBefore.result == kIoHighest);
	CHECK(lowered);
	CHECK(writerAfter.error == 0);
	CHECK(writerAfter.result == kIoLowest);
	CHECK(otherAfter.error == 0);
	CHECK(otherAfter.result == kIoHighest);
	CHECK(cpuBefore.policy >= 0);
	CHECK(cpuAfter == cpuBefore);
}

#endif

#ifdef _WIN32

TEST_CASE("only the files a lowered thread opens are written at low I/O priority")
{
	TempDirectory dir;
	const auto path = dir.path() / "segment";
	const OpenedHandles opened;
	File(path, File::Mode::CreateNew).writeAt(0, pattern(100, 1));
	std::vector<OpenedHandle> normal = OpenedHandles::take();
	int background = THREAD_PRIORITY_NORMAL;
	bool refused = true;
	std::vector<uint8_t> read(100);
	std::vector<OpenedHandle> low;
	std::thread([&] {
		tapeloop::lowerThreadIoPriority();
		File(dir.path() / "new", File::Mode::CreateNew).writeAt(0, pattern(100, 2));
		File(path, File::Mode::ReadWrite).writeAt(0, pattern(100, 3));
		File file(path, File::Mode::ReadOnly);
		file.readAt(0, read);
		low = OpenedHandles::take();
		refused = tapeloop::lowPriorityRefused();
		// Another thread's handle on the file this one has open.
		std::thread([&] { File(path, File::Mode::ReadOnly).size(); }).join();
	}).join();
	for (OpenedHandle &handle : OpenedHandles::take()) {
		normal.push_back(std::move(handle));
	}
	// What the CPU priority would read as if the thread ran in the background.
	std::thread([&] {
		SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
		background = GetThreadPriority(GetCurrentThread());
	}).join();

	CHECK_FALSE(refused);
	CHECK(read == pattern(100, 3));
	REQUIRE(normal.size() == 2);
	for (const OpenedHandle &handle : normal) {
		CHECK(handle.ioPriority == IoPriorityHintNormal);
	}
	REQUIRE(low.size() == 3);
	for (const OpenedHandle &handle : low) {
		CHECK(handle.ioPriority == IoPriorityHintLow);
		CHECK(handle.cpuPriority == THREAD_PRIORITY_NORMAL);
	}
	CHECK(background != THREAD_PRIORITY_NORMAL);
}

TEST_CASE("a file that refuses the low I/O priority is written at the normal one")
{
	TempDirectory dir;
	const ClaimHookScope hook(refuseLowPriority);
	bool refusedReading = true;
	bool refusedWriting = false;
	std::vector<uint8_t> written(100);
	std::thread([&] {
		tapeloop::lowerThreadIoPriority();
		const auto path = dir.path() / "segment";
		std::thread([&] { File(path, File::Mode::CreateNew).writeAt(0, pattern(10, 1)); }).join();
		File(path, File::Mode::ReadOnly).size();
		refusedReading = tapeloop::lowPriorityRefused();
		File file(path, File::Mode::ReadWrite);
		file.writeAt(0, pattern(100, 2));
		file.flush();
		file.readAt(0, written);
		refusedWriting = tapeloop::lowPriorityRefused();
	}).join();
	CHECK_FALSE(refusedReading);
	CHECK(refusedWriting);
	CHECK(written == pattern(100, 2));
	CHECK_FALSE(tapeloop::lowPriorityRefused());
}

#endif
