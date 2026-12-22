/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <LibWeb/Forward.h>
#include <LibWebCommon/PixelUnits.h>
#include <LibWebCommon/UIEvents/KeyCode.h>

namespace Web::HTML {

// What an <app> element hands the compositor for the producer of the external surface that it draws: the input that
// the page leaves to it, and the sizes that the page asks it for. See Rust/src/html/app.rs for the element itself.

// Whether an <app> in the document may draw, size and take input for a surface: only in the Domicile shell's own
// document, the top-level one of the domicile://shell origin in a tab that no page opened. Elsewhere, in a frame, a popup
// (with or without an opener) or an SVG image's document, an <app> is inert: it names no surface.
bool app_element_may_draw_in(DOM::Document const&);

// The handle of the surface that the element's app-id attribute names, as the compositor computes it, or 0.
u64 app_element_surface_handle(HTMLAppElement const&);

// As in ExternalSurfaceClient.ipc.
enum class AppPointerEventKind : u32 {
    Motion = 0,
    Press = 1,
    Release = 2,
    Leave = 3,
    Wheel = 4,
    // A locked pointer moved: no position, only how far, in CSS pixels, where the wheel delta goes.
    Relative = 5,
};

// The position is where the event is in the viewport, which is mapped into the element's content box through every
// transform above it. Returns the handle the event went to, or 0.
u64 forward_pointer_event_to_app_element(HTMLAppElement&, Layout::Node const&, AppPointerEventKind, CSSPixelPoint visual_viewport_position, u32 button, u32 buttons, CSSPixelPoint wheel_delta = {});
void forward_pointer_leave_to_app_surface(Page&, u64 surface_handle);
void forward_key_event_to_app_element(HTMLAppElement&, UIEvents::KeyCode, bool pressed);

}
