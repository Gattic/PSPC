// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <android/native_window.h>

#include "common/common.h"

namespace androidhost {
// Takes ownership of one ANativeWindow reference (or null). Blocks briefly until the renderer
// has detached the previous surface, so SurfaceHolder.surfaceDestroyed can return safely.
void SetWindow(ANativeWindow *window);
// PSP_CTRL_* bits and analog axes (0-255, 128 centred), from touch or a physical gamepad.
void SetInput(u32 buttons, int lx, int ly);
void SetVolumeLive(int volume);
// Captures the next rendered GL frame to a BMP in the configured screenshot directory.
void RequestScreenshot();
}
