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

// Paths come from OBS as UTF-8 on every platform, but a std::filesystem::path built from
// a std::string takes the Windows code page. These also work where the plugin's build
// turns char8_t off.
std::filesystem::path pathFromUtf8(std::string_view utf8);
std::string utf8FromPath(const std::filesystem::path &path);

// Positioned reads and writes never move a shared file position, so one thread can write
// a file while another reads it. Failures throw std::system_error. Only a regular file
// opens, so that a named pipe at the path cannot block; on Windows a volume or a whole
// disk opens too. On POSIX systems an open waits up to two seconds for a lease another
// process holds on the file, and then fails.
class File {
public:
	enum class Mode {
		// Fails with std::errc::file_exists when anything has its name, a link
		// included.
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
	// Fewer bytes than asked only at the end of the file.
	size_t readAt(uint64_t offset, std::span<uint8_t> bytes);
	uint64_t size() const;
	// To the disk, not only to a cache.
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
// Test builds only. Called before each write and flush, which it can cut short by
// throwing.
enum class FileStep {
	Write,
	Flush,
};
using FileHook = void (*)(FileStep step, uint64_t offset, size_t size);
void setFileHook(FileHook hook) noexcept;

// Test builds only.
using OpenHook = void (*)(const std::filesystem::path &path);
void setOpenHook(OpenHook hook) noexcept;
#endif

// Makes a new or renamed entry durable. Windows needs nothing: its renames are written
// through and its file creation is durable with the file.
void syncDirectory(const std::filesystem::path &directory);

enum class RenameResult {
	NameTaken,
	Durable,
	// Renamed, but its directory could not be flushed, so losing power can still undo
	// it. Never on Windows.
	NotDurable,
};

// Replaces `to`. Throws only when the file does not have its new name. flushError, unless
// null, says why the rename is NotDurable.
RenameResult renameFile(const std::filesystem::path &from, const std::filesystem::path &to,
			std::error_code *flushError = nullptr);

// The same, unless anything has the name `to`. On a file system that can neither rename
// exclusively nor make hard links, what another writer puts at `to` after the check is
// replaced. On one with hard links only, the old name stays when it cannot be removed.
RenameResult renameIfFree(const std::filesystem::path &from, const std::filesystem::path &to,
			  std::error_code *flushError = nullptr);

// True also when the name cannot be checked. Never follows a link.
bool nameTaken(const std::filesystem::path &path) noexcept;

// Of the calling thread, so that its writes yield to OBS's own recording on a shared
// disk.
bool lowerThreadIoPriority() noexcept;

#ifdef TAPELOOP_FILE_HOOK
// Test builds only. Called right before the call named, with its path. It can put
// something there first, as another writer would, or make the call fail by returning an
// errno, or a Windows error code, instead of 0.
using ClaimHook = int (*)(std::string_view call, const std::filesystem::path &path);
void setClaimHook(ClaimHook hook) noexcept;
#endif

} // namespace tapeloop
