// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "Machine.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <ctime>
#endif

#if defined(_M_X64)
#include <intrin.h>
#elif defined(__x86_64__)
#include <cpuid.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace tapeloop::bench {
namespace {

#if defined(_M_X64) || defined(__x86_64__)
std::array<uint32_t, 4> cpuid(uint32_t leaf)
{
	std::array<uint32_t, 4> registers{};
#ifdef _M_X64
	std::array<int, 4> values{};
	__cpuid(values.data(), static_cast<int>(leaf));
	std::memcpy(registers.data(), values.data(), sizeof(registers));
#else
	__get_cpuid(leaf, &registers[0], &registers[1], &registers[2], &registers[3]);
#endif
	return registers;
}
#endif

} // namespace

std::string cpuName()
{
#if defined(_M_X64) || defined(__x86_64__)
	constexpr uint32_t kFirstNameLeaf = 0x80000002;
	constexpr uint32_t kNameLeaves = 3;
	if (cpuid(0x80000000)[0] >= kFirstNameLeaf + kNameLeaves - 1) {
		std::array<char, kNameLeaves * 16 + 1> name{};
		for (uint32_t i = 0; i < kNameLeaves; ++i) {
			const std::array<uint32_t, 4> part = cpuid(kFirstNameLeaf + i);
			std::memcpy(&name[size_t{i} * sizeof(part)], part.data(), sizeof(part));
		}
		const std::string text = name.data();
		// Intel pads the name with spaces, some CPUs on the left.
		const size_t first = text.find_first_not_of(' ');
		if (first != std::string::npos) {
			return text.substr(first, text.find_last_not_of(' ') - first + 1);
		}
	}
#elif defined(__APPLE__)
	std::array<char, 128> name{};
	size_t size = name.size() - 1;
	if (sysctlbyname("machdep.cpu.brand_string", name.data(), &size, nullptr, 0) == 0) {
		return name.data();
	}
#endif
	return "unknown";
}

std::string compilerName()
{
#if defined(_MSC_FULL_VER)
	return "MSVC " + std::to_string(_MSC_FULL_VER);
#elif defined(__clang__)
	return __VERSION__;
#else
	return "GCC " __VERSION__;
#endif
}

double threadCpuSeconds()
{
#ifdef _WIN32
	FILETIME created{};
	FILETIME exited{};
	FILETIME kernel{};
	FILETIME user{};
	if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
		throw std::runtime_error("GetThreadTimes failed");
	}
	const auto seconds = [](const FILETIME &time) {
		const uint64_t ticks = (uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime;
		return static_cast<double>(ticks) * 1e-7;
	};
	return seconds(kernel) + seconds(user);
#else
	timespec time{};
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) != 0) {
		throw std::runtime_error("clock_gettime failed");
	}
	return static_cast<double>(time.tv_sec) + static_cast<double>(time.tv_nsec) * 1e-9;
#endif
}

} // namespace tapeloop::bench
