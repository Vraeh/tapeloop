// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace tapeloop {

// Paths come from OBS as UTF-8 on every platform. A std::filesystem::path built from a
// plain std::string takes the Windows code page instead, so paths are built with these,
// which also work where the plugin's build turns char8_t off.
std::filesystem::path pathFromUtf8(std::string_view utf8);
std::string utf8FromPath(const std::filesystem::path &path);

// A file for positioned reads and writes, which never move a shared file position, so
// one thread can write a file while another reads it. Failures throw std::system_error.
// Only a regular file opens, and on Windows a volume or a whole disk as well: a named
// pipe or another device at the path is refused at once. On POSIX systems an open waits
// up to two seconds for a lease another process holds on the file to be let go, and
// then fails.
class File {
public:
	enum class Mode {
		// Creates the file for reading and writing; fails with std::errc::file_exists
		// when anything has its name, a link included, wherever it leads.
		CreateNew,
		ReadWrite,
		ReadOnly,
	};

	File() = default;
	File(const std::filesystem::path &path, Mode mode);
	~File();

	File(File &&other) noexcept;
	File &operator=(File &&other) noexcept;
	File(const File &) = delete;
	File &operator=(const File &) = delete;

	bool isOpen() const noexcept;
	void writeAt(uint64_t offset, std::span<const uint8_t> bytes);
	// How many bytes were read: fewer than asked only at the end of the file.
	size_t readAt(uint64_t offset, std::span<uint8_t> bytes);
	uint64_t size() const;
	// Returns once everything written so far is on the disk, not only in a cache.
	void flush();
	void close() noexcept;

private:
#ifdef _WIN32
	void *handle_ = nullptr;
#else
	int fd_ = -1;
#endif
};

#ifdef TAPELOOP_FILE_HOOK
// Test builds only: every File calls the hook before each write and each flush, so that a
// test can follow their order, or cut one short by throwing. Null removes it.
enum class FileStep {
	Write,
	Flush,
};
using FileHook = void (*)(FileStep step, uint64_t offset, size_t size);
void setFileHook(FileHook hook) noexcept;

// Test builds only. Called right before a file is opened with ReadOnly, so that a test can
// keep whoever reads it waiting. Null removes it.
using OpenHook = void (*)(const std::filesystem::path &path);
void setOpenHook(OpenHook hook) noexcept;
#endif

// Makes a new or renamed entry of the directory durable. Windows has nothing to do here:
// its renames are written through and its file creation is durable with the file.
void syncDirectory(const std::filesystem::path &directory);

#ifdef TAPELOOP_FILE_HOOK
// Test builds only. Called with each directory syncDirectory flushed, so that a test can
// see which entries were made durable, or fail the flush by throwing. Windows calls it
// too, though it has nothing to flush, so that tests see the same calls on every
// platform. Null removes it.
using DirectorySyncHook = void (*)(const std::filesystem::path &directory);
void setDirectorySyncHook(DirectorySyncHook hook) noexcept;
#endif

// Renames from to to, replacing to if it exists, and returns once the rename is durable.
void renameFile(const std::filesystem::path &from, const std::filesystem::path &to);

// Renames from to to unless anything has the name to, a link to nothing included, and
// returns whether it did once the rename is durable. On a file system that can neither
// rename exclusively nor make hard links, it looks at to first and renames after, and
// whatever another writer puts at to in between is replaced.
bool renameIfFree(const std::filesystem::path &from, const std::filesystem::path &to);

// Whether anything has the name path, a link counting whatever it leads to, or the name
// cannot be checked. Never follows a link, so a loop is taken like any other.
bool nameTaken(const std::filesystem::path &path) noexcept;

// Lowers the I/O priority of the calling thread, so that its writes yield to OBS's own
// recording on a shared disk. Best effort: false where the platform refuses or has no
// such setting.
bool lowerThreadIoPriority() noexcept;

#ifdef TAPELOOP_FILE_HOOK
// Test builds only. Called right before a file is created by CreateNew ("create"),
// renamed without replacing ("exclusive rename") or hard linked ("link"), with the path
// the call makes. It can put something at that path first, as another writer would, and
// makes the call fail by returning an error code (errno, or a Windows error code)
// instead of 0. Exclusive renames are tried on Linux and Windows, links on Linux and
// macOS.
using ClaimHook = int (*)(std::string_view call, const std::filesystem::path &path);
void setClaimHook(ClaimHook hook) noexcept;
#endif

} // namespace tapeloop
