// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/FileIo.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <utility>

#ifdef TAPELOOP_FILE_HOOK
#include <atomic>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#if defined(__linux__)
#include <cstdio>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <sys/resource.h>
#endif
#endif

namespace tapeloop {
namespace {

// Large enough that a GOP is one call, small enough for the 32-bit sizes of the Windows
// calls.
constexpr size_t kMaxTransfer = size_t{1} << 30;

std::string describe(std::string_view what, const std::filesystem::path &path)
{
	std::string text(what);
	text += " ";
	text += utf8FromPath(path);
	return text;
}

#ifdef TAPELOOP_FILE_HOOK

std::atomic<FileHook> &fileHook() noexcept
{
	static std::atomic<FileHook> hook{nullptr};
	return hook;
}

void beforeStep(FileStep step, uint64_t offset, size_t size)
{
	if (const FileHook hook = fileHook().load()) {
		hook(step, offset, size);
	}
}

std::atomic<OpenHook> &openHook() noexcept
{
	static std::atomic<OpenHook> hook{nullptr};
	return hook;
}

void beforeReading(const std::filesystem::path &path)
{
	if (const OpenHook hook = openHook().load()) {
		hook(path);
	}
}

#ifdef _WIN32

std::atomic<HandleHook> &handleHook() noexcept
{
	static std::atomic<HandleHook> hook{nullptr};
	return hook;
}

void afterOpening(const std::filesystem::path &path, void *handle) noexcept
{
	if (const HandleHook hook = handleHook().load()) {
		hook(path, handle);
	}
}

#endif

std::atomic<ClaimHook> &claimHook() noexcept
{
	static std::atomic<ClaimHook> hook{nullptr};
	return hook;
}

// Whether the test's hook makes the call fail, with the error set where the call itself
// would set it.
bool failedByHook(std::string_view call, const std::filesystem::path &path)
{
	const ClaimHook hook = claimHook().load();
	const int error = hook != nullptr ? hook(call, path) : 0;
	if (error == 0) {
		return false;
	}
#ifdef _WIN32
	SetLastError(static_cast<DWORD>(error));
#else
	errno = error;
#endif
	return true;
}

#else

void beforeReading(const std::filesystem::path &) noexcept {}

#ifdef _WIN32
void afterOpening(const std::filesystem::path &, void *) noexcept {}
#endif

bool failedByHook(std::string_view, const std::filesystem::path &) noexcept
{
	return false;
}

#endif

#ifdef _WIN32

// Of the calling thread: whether the files it opens ask for low I/O priority, and whether
// one opened to write was refused it.
thread_local bool opensAtLowPriority = false;
thread_local bool writesAtNormalPriority = false;

// The priority goes with this handle alone: another one on the same file keeps its own.
bool lowerIoPriority(HANDLE handle, const std::filesystem::path &path) noexcept
{
	// The system takes the structure only on this boundary, which its own type lacks.
	alignas(LONGLONG) FILE_IO_PRIORITY_HINT_INFO hint{};
	hint.PriorityHint = IoPriorityHintLow;
	return !failedByHook("low priority", path) &&
	       SetFileInformationByHandle(handle, FileIoPriorityHintInfo, &hint, sizeof(hint)) != 0;
}

// The code is read before the message is built, which can change it.
[[noreturn]] void throwLastError(std::string_view what, const std::filesystem::path *path = nullptr)
{
	const auto code = static_cast<int>(GetLastError());
	throw std::system_error(code, std::system_category(), path ? describe(what, *path) : std::string(what));
}

// There is nothing to flush here, so only a test's hook fails, with an errno.
std::error_code flushDirectory(const std::filesystem::path &directory) noexcept
{
	if (failedByHook("directory flush", directory)) {
		return {static_cast<int>(GetLastError()), std::generic_category()};
	}
	return {};
}

#else

// The code is read before the message is built, which can change it.
[[noreturn]] void throwErrno(std::string_view what, const std::filesystem::path *path = nullptr)
{
	const int code = errno;
	throw std::system_error(code, std::generic_category(), path ? describe(what, *path) : std::string(what));
}

int openFile(const std::filesystem::path &path, int flags)
{
	int fd = -1;
	do {
		// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open takes the mode of a new file as a variadic argument.
		fd = ::open(path.c_str(), flags | O_CLOEXEC, 0644);
	} while (fd < 0 && errno == EINTR);
	return fd;
}

[[noreturn]] void closeAndThrow(int fd, int code, std::string_view what, const std::filesystem::path &path)
{
	::close(fd);
	throw std::system_error(code, std::generic_category(), describe(what, path));
}

// A non-blocking open of a file under a lease fails at once while the kernel asks the
// holder to let go, and NFS and Samba servers take leases for the clients that have a
// file open. A blocking open would wait for as long as the kernel gives the holder, 45 s
// by default, with the captures behind it waiting too, so the open is tried again for
// this long at most.
constexpr auto kLeaseBreakWait = std::chrono::seconds(2);
constexpr auto kLeaseRetryEvery = std::chrono::milliseconds(10);

// A named pipe put where a replay file was would hold the open until a writer came, and
// what a path was when it was listed says nothing of what is there now. So the open
// neither waits for a writer nor takes a terminal as the controlling one, and the type
// comes from the descriptor.
int openRegularFile(const std::filesystem::path &path, int flags)
{
	flags |= O_NONBLOCK | O_NOCTTY;
	const auto deadline = std::chrono::steady_clock::now() + kLeaseBreakWait;
	int fd = openFile(path, flags);
	int error = fd < 0 ? errno : 0;
	while (error == EWOULDBLOCK && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(kLeaseRetryEvery);
		fd = openFile(path, flags);
		error = fd < 0 ? errno : 0;
	}
	if (fd < 0) {
		throw std::system_error(error, std::generic_category(), describe("cannot open", path));
	}
	struct stat info{};
	if (::fstat(fd, &info) != 0) {
		closeAndThrow(fd, errno, "cannot open", path);
	}
	if (!S_ISREG(info.st_mode)) {
		closeAndThrow(fd, EINVAL, "not a regular file:", path);
	}
	// Only the open is kept from waiting: reads and writes wait as they did.
	// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl takes its argument as a variadic one.
	const int status = ::fcntl(fd, F_GETFL);
	// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl takes its argument as a variadic one.
	if (status < 0 || ::fcntl(fd, F_SETFL, status & ~O_NONBLOCK) != 0) {
		closeAndThrow(fd, errno, "cannot open", path);
	}
	return fd;
}

std::error_code flushDirectory(const std::filesystem::path &directory) noexcept
{
	const auto lastError = [] {
		return std::error_code(errno, std::generic_category());
	};
	if (failedByHook("directory flush", directory)) {
		return lastError();
	}
	const int fd = openFile(directory, O_RDONLY | O_DIRECTORY);
	if (fd < 0) {
		return lastError();
	}
#ifdef __APPLE__
	// As for a file: plain fsync leaves the rename in the drive's cache.
	// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl takes its argument as a variadic one.
	int result = ::fcntl(fd, F_FULLFSYNC);
	if (result != 0) {
		result = ::fsync(fd);
	}
#else
	const int result = ::fsync(fd);
#endif
	const std::error_code error = result != 0 ? lastError() : std::error_code();
	::close(fd);
	return error;
}

// Ends a rename that was made in the folder. Nothing after it may fail the call: the file
// has its new name.
RenameResult endRename(const std::filesystem::path &folder, std::error_code *flushError) noexcept
{
	const std::error_code error = flushDirectory(folder);
	if (!error) {
		return RenameResult::Durable;
	}
	if (flushError != nullptr) {
		*flushError = error;
	}
	return RenameResult::NotDurable;
}

#endif

} // namespace

#ifdef TAPELOOP_FILE_HOOK
void setFileHook(FileHook hook) noexcept
{
	fileHook().store(hook);
}

void setOpenHook(OpenHook hook) noexcept
{
	openHook().store(hook);
}

#ifdef _WIN32
void setHandleHook(HandleHook hook) noexcept
{
	handleHook().store(hook);
}
#endif
#endif

#ifdef _WIN32

std::filesystem::path pathFromUtf8(std::string_view utf8)
{
	if (utf8.empty()) {
		return {};
	}
	if (utf8.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
		throw std::length_error("path too long");
	}
	const int length = static_cast<int>(utf8.size());
	const int size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), length, nullptr, 0);
	std::wstring wide(static_cast<size_t>(size), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.data(), length, wide.data(), size);
	return {wide};
}

std::string utf8FromPath(const std::filesystem::path &path)
{
	const std::wstring &wide = path.native();
	if (wide.empty()) {
		return {};
	}
	if (wide.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
		throw std::length_error("path too long");
	}
	const int length = static_cast<int>(wide.size());
	const int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, nullptr, 0, nullptr, nullptr);
	std::string utf8(static_cast<size_t>(size), '\0');
	WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, utf8.data(), size, nullptr, nullptr);
	return utf8;
}

#else

// The file systems Tapeloop runs on name files in bytes, which OBS gives as UTF-8.
std::filesystem::path pathFromUtf8(std::string_view utf8)
{
	return {std::string(utf8)};
}

std::string utf8FromPath(const std::filesystem::path &path)
{
	return path.string();
}

#endif

void syncDirectory(const std::filesystem::path &directory)
{
	if (const std::error_code error = flushDirectory(directory)) {
		throw std::system_error(error, describe("cannot flush the directory", directory));
	}
}

bool nameTaken(const std::filesystem::path &path) noexcept
{
	std::error_code error;
	const std::filesystem::file_status status = std::filesystem::symlink_status(path, error);
	// A free name gives not_found, with the error set all the same; a name that cannot be
	// read gives an unknown status.
	return !std::filesystem::status_known(status) || std::filesystem::exists(status);
}

#ifdef TAPELOOP_FILE_HOOK

void setClaimHook(ClaimHook hook) noexcept
{
	claimHook().store(hook);
}

#endif

File::File(File &&other) noexcept
#ifdef _WIN32
	: handle_(std::exchange(other.handle_, nullptr))
#else
	: fd_(std::exchange(other.fd_, -1))
#endif
{
}

File &File::operator=(File &&other) noexcept
{
	if (this != &other) {
		close();
#ifdef _WIN32
		handle_ = std::exchange(other.handle_, nullptr);
#else
		fd_ = std::exchange(other.fd_, -1);
#endif
	}
	return *this;
}

File::~File()
{
	close();
}

#ifdef _WIN32

File::File(const std::filesystem::path &path, Mode mode)
{
	const DWORD access = mode == Mode::ReadOnly ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE;
	const DWORD disposition = mode == Mode::CreateNew ? CREATE_NEW : OPEN_EXISTING;
	// Readers share with the writer that appends to the same segment.
	const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
	// Without this, CREATE_NEW follows a link at the name and creates the file it leads
	// to, wherever that is. With it, the link counts as a file that exists, as with O_EXCL
	// on POSIX. It concerns only the last part of the path and only new files: the files
	// read, or written in place, are opened as before.
	const DWORD flags = mode == Mode::CreateNew ? FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT
						    : FILE_ATTRIBUTE_NORMAL;
	if (mode == Mode::ReadOnly) {
		beforeReading(path);
	}
	HANDLE handle = mode == Mode::CreateNew && failedByHook("create", path)
				? INVALID_HANDLE_VALUE
				: CreateFileW(path.c_str(), access, share, nullptr, disposition, flags, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		throwLastError("cannot open", &path);
	}
	// A path can lead to a named pipe or a device, whose reads can wait for a writer
	// with no end, and what the path was when it was listed says nothing of what is
	// there now. So the handle's type is checked instead. The disk type also covers a
	// volume or a whole disk, which POSIX systems refuse as block devices; their reads
	// return, and only an elevated process can open them.
	if (GetFileType(handle) != FILE_TYPE_DISK) {
		CloseHandle(handle);
		throw std::system_error(std::make_error_code(std::errc::invalid_argument),
					describe("not a regular file:", path));
	}
	handle_ = handle;
	// A file system that has no such priority still takes the writes.
	if (opensAtLowPriority && !lowerIoPriority(handle, path) && mode != Mode::ReadOnly) {
		writesAtNormalPriority = true;
	}
	afterOpening(path, handle);
}

bool File::isOpen() const noexcept
{
	return handle_ != nullptr;
}

void File::writeAt(uint64_t offset, std::span<const uint8_t> bytes)
{
#ifdef TAPELOOP_FILE_HOOK
	beforeStep(FileStep::Write, offset, bytes.size());
#endif
	while (!bytes.empty()) {
		const auto chunk = static_cast<DWORD>(std::min(bytes.size(), kMaxTransfer));
		OVERLAPPED at{};
		at.Offset = static_cast<DWORD>(offset);
		at.OffsetHigh = static_cast<DWORD>(offset >> 32);
		DWORD written = 0;
		if (!WriteFile(handle_, bytes.data(), chunk, &written, &at)) {
			throwLastError("cannot write");
		}
		offset += written;
		bytes = bytes.subspan(written);
	}
}

size_t File::readAt(uint64_t offset, std::span<uint8_t> bytes)
{
	size_t total = 0;
	while (total < bytes.size()) {
		const auto chunk = static_cast<DWORD>(std::min(bytes.size() - total, kMaxTransfer));
		OVERLAPPED at{};
		at.Offset = static_cast<DWORD>(offset);
		at.OffsetHigh = static_cast<DWORD>(offset >> 32);
		DWORD read = 0;
		if (!ReadFile(handle_, bytes.data() + total, chunk, &read, &at)) {
			if (GetLastError() == ERROR_HANDLE_EOF) {
				break;
			}
			throwLastError("cannot read");
		}
		if (read == 0) {
			break;
		}
		offset += read;
		total += read;
	}
	return total;
}

uint64_t File::size() const
{
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(handle_, &size)) {
		throwLastError("cannot read the size of a file");
	}
	return static_cast<uint64_t>(size.QuadPart);
}

void File::flush()
{
#ifdef TAPELOOP_FILE_HOOK
	beforeStep(FileStep::Flush, 0, 0);
#endif
	if (!FlushFileBuffers(handle_)) {
		throwLastError("cannot flush a file");
	}
}

void File::close() noexcept
{
	if (handle_ != nullptr) {
		CloseHandle(handle_);
		handle_ = nullptr;
	}
}

RenameResult renameFile(const std::filesystem::path &from, const std::filesystem::path &to, std::error_code *)
{
	if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
		throwLastError("cannot rename", &from);
	}
	return RenameResult::Durable;
}

RenameResult renameIfFree(const std::filesystem::path &from, const std::filesystem::path &to, std::error_code *)
{
	if (!failedByHook("exclusive rename", to) && MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) {
		return RenameResult::Durable;
	}
	const DWORD code = GetLastError();
	if (code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS) {
		return RenameResult::NameTaken;
	}
	throw std::system_error(static_cast<int>(code), std::system_category(), describe("cannot rename", from));
}

bool lowerThreadIoPriority() noexcept
{
	// Not THREAD_MODE_BACKGROUND_BEGIN: it lowers the CPU priority too, and on a busy
	// machine the thread would then wait for the CPU, at times holding a lock that the UI
	// thread or the picture on air needs.
	opensAtLowPriority = true;
	return true;
}

bool lowPriorityRefused() noexcept
{
	return writesAtNormalPriority;
}

#else

File::File(const std::filesystem::path &path, Mode mode)
{
	int flags = O_RDONLY;
	if (mode == Mode::CreateNew) {
		flags = O_RDWR | O_CREAT | O_EXCL;
	} else if (mode == Mode::ReadWrite) {
		flags = O_RDWR;
	}
	if (mode == Mode::ReadOnly) {
		beforeReading(path);
	}
	if (mode == Mode::CreateNew && failedByHook("create", path)) {
		throwErrno("cannot open", &path);
	}
	fd_ = openRegularFile(path, flags);
}

bool File::isOpen() const noexcept
{
	return fd_ >= 0;
}

void File::writeAt(uint64_t offset, std::span<const uint8_t> bytes)
{
#ifdef TAPELOOP_FILE_HOOK
	beforeStep(FileStep::Write, offset, bytes.size());
#endif
	while (!bytes.empty()) {
		const ssize_t written =
			::pwrite(fd_, bytes.data(), std::min(bytes.size(), kMaxTransfer), static_cast<off_t>(offset));
		if (written < 0) {
			if (errno == EINTR) {
				continue;
			}
			throwErrno("cannot write");
		}
		offset += static_cast<uint64_t>(written);
		bytes = bytes.subspan(static_cast<size_t>(written));
	}
}

size_t File::readAt(uint64_t offset, std::span<uint8_t> bytes)
{
	size_t total = 0;
	while (total < bytes.size()) {
		const ssize_t read = ::pread(fd_, bytes.data() + total, std::min(bytes.size() - total, kMaxTransfer),
					     static_cast<off_t>(offset));
		if (read < 0) {
			if (errno == EINTR) {
				continue;
			}
			throwErrno("cannot read");
		}
		if (read == 0) {
			break;
		}
		offset += static_cast<uint64_t>(read);
		total += static_cast<size_t>(read);
	}
	return total;
}

uint64_t File::size() const
{
	struct stat info{};
	if (::fstat(fd_, &info) != 0) {
		throwErrno("cannot read the size of a file");
	}
	return static_cast<uint64_t>(info.st_size);
}

void File::flush()
{
#ifdef TAPELOOP_FILE_HOOK
	beforeStep(FileStep::Flush, 0, 0);
#endif
#ifdef __APPLE__
	// fsync on macOS leaves the data in the drive's own cache; F_FULLFSYNC flushes that
	// too, and is refused by some file systems, which fsync then covers.
	// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl takes its argument as a variadic one.
	if (::fcntl(fd_, F_FULLFSYNC) == 0) {
		return;
	}
#endif
	if (::fsync(fd_) != 0) {
		throwErrno("cannot flush a file");
	}
}

void File::close() noexcept
{
	if (fd_ >= 0) {
		::close(fd_);
		fd_ = -1;
	}
}

RenameResult renameFile(const std::filesystem::path &from, const std::filesystem::path &to, std::error_code *flushError)
{
	// Made before the rename, so that running out of memory never fails one that was made.
	const std::filesystem::path folder = to.parent_path();
	if (::rename(from.c_str(), to.c_str()) != 0) {
		throwErrno("cannot rename", &from);
	}
	return endRename(folder, flushError);
}

// Each way below claims the name, finds it taken, or fails otherwise, and then the next
// way decides. File systems that lack a way refuse it with different errors (ENOSYS,
// EINVAL, EPERM on FAT, EOPNOTSUPP, or whatever a FUSE daemon returns), so any error but
// EEXIST goes on, down to the plain rename at the end, whose error is the one reported.
RenameResult renameIfFree(const std::filesystem::path &from, const std::filesystem::path &to,
			  std::error_code *flushError)
{
	// As in renameFile.
	const std::filesystem::path folder = to.parent_path();
#if defined(__linux__)
	if (!failedByHook("exclusive rename", to) &&
	    ::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {
		return endRename(folder, flushError);
	}
	if (errno == EEXIST) {
		return RenameResult::NameTaken;
	}
#endif
	// A hard link cannot land on a name that is taken, so it claims the name; the old one
	// goes after. One that stays is a second name for a file that has the new one, and no
	// reason to fail: both callers use temporary names, which a scan deletes.
	if (!failedByHook("link", to) && ::link(from.c_str(), to.c_str()) == 0) {
		if (!failedByHook("unlink", from)) {
			::unlink(from.c_str());
		}
		return endRename(folder, flushError);
	}
	if (errno == EEXIST) {
		return RenameResult::NameTaken;
	}
	// Without either, all that is left is to look at the name itself, a link there taking
	// it, and rename after. Whatever another writer puts at the name between the look and
	// the rename is replaced: nothing on such a file system closes that gap.
	if (nameTaken(to)) {
		return RenameResult::NameTaken;
	}
	return renameFile(from, to, flushError);
}

bool lowerThreadIoPriority() noexcept
{
#if defined(__linux__)
	// The lowest level of the best-effort class, from linux/ioprio.h, which not every
	// distribution ships; who 1 with id 0 is the calling thread.
	constexpr long kWhoProcess = 1;
	constexpr long kClassBestEffort = 2;
	constexpr long kClassShift = 13;
	constexpr long kLowestLevel = 7;
	// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall takes the call's arguments as variadic ones.
	return ::syscall(SYS_ioprio_set, kWhoProcess, 0L, kClassBestEffort << kClassShift | kLowestLevel) == 0;
#elif defined(__APPLE__)
	return ::setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_THROTTLE) == 0;
#else
	return false;
#endif
}

bool lowPriorityRefused() noexcept
{
	return false;
}

#endif

} // namespace tapeloop
