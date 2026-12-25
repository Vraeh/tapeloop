// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <string>

namespace tapeloop::bench {

std::string cpuName();
std::string compilerName();

// CPU time the calling thread has used, in seconds. Windows counts it in steps of about
// 16 ms.
double threadCpuSeconds();

} // namespace tapeloop::bench
