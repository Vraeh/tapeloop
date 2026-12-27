// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/FileIo.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>

#include <filesystem>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace tapeloop::test {

// The priority hint the system holds for an open file; nothing when it does not say.
// GetFileInformationByHandleEx does not give it, so this asks the call under it.
inline std::optional<PRIORITY_HINT> ioPriorityOf(HANDLE file) noexcept
{
	using Query = NTSTATUS(NTAPI *)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, int);
	constexpr int kFileIoPriorityHintInformation = 43;
	const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	if (ntdll == nullptr) {
		return std::nullopt;
	}
	const auto query =
		reinterpret_cast<Query>(reinterpret_cast<void *>(GetProcAddress(ntdll, "NtQueryInformationFile")));
	IO_STATUS_BLOCK status{};
	alignas(LONGLONG) FILE_IO_PRIORITY_HINT_INFO hint{};
	if (query == nullptr || query(file, &status, &hint, sizeof(hint), kFileIoPriorityHintInformation) < 0) {
		return std::nullopt;
	}
	return hint.PriorityHint;
}

// A file as it was opened: its I/O priority, and the CPU priority of the thread that did.
struct OpenedHandle {
	std::filesystem::path path;
	std::optional<PRIORITY_HINT> ioPriority;
	int cpuPriority = THREAD_PRIORITY_ERROR_RETURN;
};

// Notes every file opened, by any thread, for as long as the object lives. One at a time.
class OpenedHandles {
public:
	OpenedHandles()
	{
		take();
		setHandleHook(note);
	}
	~OpenedHandles() { setHandleHook(nullptr); }

	OpenedHandles(const OpenedHandles &) = delete;
	OpenedHandles &operator=(const OpenedHandles &) = delete;
	OpenedHandles(OpenedHandles &&) = delete;
	OpenedHandles &operator=(OpenedHandles &&) = delete;

	// Those opened since the last call.
	static std::vector<OpenedHandle> take()
	{
		State &opened = state();
		const std::lock_guard lock(opened.mutex);
		return std::exchange(opened.handles, {});
	}

private:
	struct State {
		std::mutex mutex;
		std::vector<OpenedHandle> handles;
	};

	static State &state()
	{
		static State value;
		return value;
	}

	static void note(const std::filesystem::path &path, void *handle) noexcept
	{
		State &opened = state();
		const std::lock_guard lock(opened.mutex);
		opened.handles.push_back({path, ioPriorityOf(handle), GetThreadPriority(GetCurrentThread())});
	}
};

} // namespace tapeloop::test
