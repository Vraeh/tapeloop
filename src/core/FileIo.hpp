// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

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

#ifdef _WIN32
// Test builds only. Called on the thread that opened a file, with its handle, once the file
// is ready to use. Null removes it.
using HandleHook = void (*)(const std::filesystem::path &path, void *handle) noexcept;
void setHandleHook(HandleHook hook) noexcept;
#endif
#endif

// Makes a new or renamed entry of the directory durable. Windows has nothing to do here:
// its renames are written through and its file creation is durable with the file.
void syncDirectory(const std::filesystem::path &directory);

// What became of a rename that did not fail.
enum class RenameResult {
	// Something has the new name already, so nothing was renamed.
	NameTaken,
	Durable,
	// The file has its new name, but its directory could not be flushed, so losing power
	// can still undo the rename. Never on Windows.
	NotDurable,
};

// Renames from to to, replacing to if it exists. Throws only when the file does not have
// its new name. For NotDurable it sets flushError, unless null, to why the directory could
// not be flushed.
RenameResult renameFile(const std::filesystem::path &from, const std::filesystem::path &to,
			std::error_code *flushError = nullptr);

// Renames from to to unless anything has the name to, a link to nothing included. Throws
// only when the file does not have its new name. On a file system that can neither rename
// exclusively nor make hard links, it looks at to first and renames after, and whatever
// another writer puts at to in between is replaced. On one that makes hard links but
// cannot rename exclusively, the old name stays when it cannot be removed. flushError is
// renameFile's.
RenameResult renameIfFree(const std::filesystem::path &from, const std::filesystem::path &to,
			  std::error_code *flushError = nullptr);

// Whether anything has the name path, a link counting whatever it leads to, or the name
// cannot be checked. Never follows a link, so a loop is taken like any other.
bool nameTaken(const std::filesystem::path &path) noexcept;

// Lowers the I/O priority of the calling thread, so that its writes yield to OBS's own
// recording on a shared disk, and leaves its CPU priority alone. Best effort: false where
// the platform refuses or has no such setting. Windows lowers a thread's I/O only together
// with its CPU priority, so there every File the thread opens from then on asks for the
// lower priority instead, and lowPriorityRefused() tells whether one could not have it.
bool lowerThreadIoPriority() noexcept;

// Whether a File the calling thread opened to write since it lowered its I/O priority is
// written at normal priority, because the system refused a lower one for it. Only on
// Windows; never elsewhere.
bool lowPriorityRefused() noexcept;

#ifdef TAPELOOP_FILE_HOOK
// Test builds only. Called right before a file is created by CreateNew ("create"),
// renamed without replacing ("exclusive rename") or hard linked ("link"), with the path
// the call makes, before the old name of a linked file is removed ("unlink"), before a
// directory is flushed ("directory flush"), and on Windows before an open file is given
// the low priority of its thread ("low priority"). It can put something at that path
// first, as another writer would, and makes the call fail by returning an error code
// (errno, or a Windows error code) instead of 0. Exclusive renames are tried on Linux and
// Windows, and links and the removals after them on Linux and macOS. Windows has no
// directory to flush, but syncDirectory calls the hook there as well, and takes an errno
// from it, so that tests see the same on every platform.
using ClaimHook = int (*)(std::string_view call, const std::filesystem::path &path);
void setClaimHook(ClaimHook hook) noexcept;
#endif

} // namespace tapeloop
