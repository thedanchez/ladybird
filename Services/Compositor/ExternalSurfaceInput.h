/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Types.h>

namespace Compositor {

// The Linux evdev codes that a producer of an external surface hands its input on with, as a Wayland seat does: the
// code of a Web::UIEvents::MouseButton (BTN_LEFT, ...), and of the key a Web::UIEvents::KeyCode names on a US layout
// (KEY_A, ...). A key that has none is 0.
u32 evdev_code_for_mouse_button(u32 button);
u32 evdev_code_for_key(u32 key);

}
