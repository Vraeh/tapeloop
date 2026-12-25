// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "StatCounter.hpp"

#include <utility>

#include <fcntl.h>
#include <sys/stat.h>

namespace tapeloop::test {
namespace {

thread_local StatCounter *current = nullptr;

} // namespace

StatCounter::StatCounter(std::vector<std::filesystem::path> files)
	: files_(std::move(files)),
	  previous_(std::exchange(current, this))
{
}

StatCounter::~StatCounter()
{
	current = previous_;
}

void StatCounter::asked(const char *file) noexcept
{
	if (!current) {
		return;
	}
	for (const std::filesystem::path &counted : current->files_) {
		if (counted.native() == file) {
			++current->count_;
		}
	}
}

} // namespace tapeloop::test

extern "C" int stat(const char *__restrict file, struct stat *__restrict status) noexcept
{
	tapeloop::test::StatCounter::asked(file);
	return ::fstatat(AT_FDCWD, file, status, 0);
}
