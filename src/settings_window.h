#pragma once

#include "config.h"

#include <functional>

namespace sc {

// Opens the settings window (or focuses it if already open). Main thread only.
// `onSaved` gets the edited config after the user presses Save; `onClosed` runs whenever the
// window closes (after onSaved, if saved). The global hotkey should be unregistered while the
// window is open so the hotkey field can capture it.
void OpenSettings(const Config& current, std::function<void(const Config&)> onSaved, std::function<void()> onClosed);

// Non-null while the window is open; pass to IsDialogMessage in the message loop for Tab/Enter/Esc.
HWND SettingsHwnd();

}  // namespace sc
