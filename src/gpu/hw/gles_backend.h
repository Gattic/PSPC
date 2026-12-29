// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "gpu/backend.h"
#include <memory>
#include <string>

namespace gpu::hw {
struct GLESOptions {
	int textureFilter = 0;  // 0: game setting, 1: nearest, 2: linear
};
// Hardware GE renderer for Android's OpenGL ES 3.1. It renders offscreen into
// integer textures and writes finished surfaces back to guest memory, so the
// Android host keeps using its existing EGL presenter.
std::unique_ptr<RenderBackend> CreateGLESBackend(const GLESOptions &, std::string *error);
} // namespace gpu::hw
