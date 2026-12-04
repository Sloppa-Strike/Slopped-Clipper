#pragma once

#include "common.h"

namespace sc {

// Small "Clip saved" popup in the top-right corner of the monitor the foreground window is on.
// Click-through, never takes focus, closes itself after ~2 s, and is excluded from screen
// capture (WDA_EXCLUDEFROMCAPTURE) so it never appears in clips. Main thread only.
void ShowOverlay(const std::wstring& text, bool error);

// Plays `file` (.wav) or the Windows "Asterisk" sound if empty/unplayable. Asynchronous.
// Our process is excluded from audio capture, so this never ends up in clips either.
void PlayClipSound(const std::wstring& file);

}  // namespace sc
