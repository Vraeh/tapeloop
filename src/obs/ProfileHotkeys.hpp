// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.h>
#include <util/config-file.h>

namespace tapeloop::obs {

// OBS's settings write the bindings of every frontend hotkey into the profile, section
// Hotkeys, as JSON with the bindings under "bindings", but the frontend reads back only
// its own. Without an entry there the hotkey is left with no bindings. UI thread.
void loadProfileHotkey(obs_hotkey_id id, const char *name, config_t *profile) noexcept;

} // namespace tapeloop::obs
