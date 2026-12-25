// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <pthread.h>

#include <cstddef>
#include <stdexcept>
#include <system_error>

namespace tapeloop::test {

// While alive, no thread can start: each would need a stack larger than the address
// space of a process.
class NoNewThreads {
public:
	NoNewThreads()
	{
		if (::pthread_getattr_default_np(&before_) != 0) {
			throw std::runtime_error("cannot read the default thread attributes");
		}
		pthread_attr_t huge;
		::pthread_attr_init(&huge);
		::pthread_attr_setstacksize(&huge, size_t{1} << 47);
		const int error = ::pthread_setattr_default_np(&huge);
		::pthread_attr_destroy(&huge);
		if (error != 0) {
			::pthread_attr_destroy(&before_);
			throw std::system_error(error, std::generic_category(), "cannot change the default stack size");
		}
	}
	~NoNewThreads()
	{
		::pthread_setattr_default_np(&before_);
		::pthread_attr_destroy(&before_);
	}

	NoNewThreads(const NoNewThreads &) = delete;
	NoNewThreads &operator=(const NoNewThreads &) = delete;

private:
	pthread_attr_t before_;
};

} // namespace tapeloop::test
