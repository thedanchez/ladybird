/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Math.h>
#include <LibWeb/Compositor/CompositorHost.h>
#include <LibWeb/DOM/Document.h>
#include <LibWeb/HTML/LocalNavigable.h>
#include <LibWeb/HTML/LocalTraversableNavigable.h>
#include <LibWeb/HTML/AppElement.h>
#include <LibWeb/HTML/HTMLAppElement.h>
#include <LibWeb/Page/Page.h>
#include <LibWeb/Painting/BoxViews.h>

namespace Web::HTML {

bool app_element_may_draw_in(DOM::Document const& document)
{
    auto navigable = document.navigable();
    if (!navigable || !navigable->is_top_level_traversable())
        return false;
    // A top-level traversable that a page opened, with or without an opener, is a popup, not the shell's tab.
    // NB: This is the renderer's rule: the Compositor does not check it.
    auto const* traversable = as_if<LocalTraversableNavigable>(*navigable);
    if (!traversable || traversable->is_created_by_web_content())
        return false;
    return document.origin().serialize() == "domicile://shell"sv;
}

u64 app_element_surface_handle(HTMLAppElement const& element)
{
    if (!app_element_may_draw_in(element.document()))
        return 0;
    auto app_id = element.get_attribute("app-id"_utf16_fly_string);
    if (!app_id.has_value())
        return 0;
    // NB: The 64-bit FNV-1a hash of the UTF-8 bytes, as ExternalSurfaceHandle::from_app_id() and the compositor have it.
    u64 hash = 0xcbf29ce484222325;
    auto utf8 = app_id->to_utf8();
    for (auto byte : utf8.bytes()) {
        hash ^= byte;
        hash *= 0x100000001b3;
    }
    return max(hash, 1);
}

static Compositor::CompositorHost* compositor_host_of(Page& page)
{
    if (!page.has_compositor_host())
        return nullptr;
    return &page.compositor_host();
}

u64 forward_pointer_event_to_app_element(HTMLAppElement& element, Layout::Node const& layout_node, AppPointerEventKind kind, CSSPixelPoint visual_viewport_position, u32 button, u32 buttons, CSSPixelPoint wheel_delta)
{
    auto handle = app_element_surface_handle(element);
    auto* compositor_host = compositor_host_of(element.document().page());
    if (!handle || !compositor_host)
        return 0;
    // NB: As an iframe in another process has it, through the transforms of the box and of its ancestors.
    auto content_rect = Painting::absolute_rect(layout_node);
    auto position = Painting::point_to_local(layout_node, visual_viewport_position, Layout::RustFFI::ViewportSpace::VisualViewport) - content_rect.location();
    compositor_host->external_surface_pointer_event(handle, to_underlying(kind), position.to_type<float>(), content_rect.size().to_type<float>(), button, buttons, wheel_delta.to_type<float>());
    return handle;
}

void forward_pointer_leave_to_app_surface(Page& page, u64 surface_handle)
{
    if (auto* compositor_host = compositor_host_of(page))
        compositor_host->external_surface_pointer_event(surface_handle, to_underlying(AppPointerEventKind::Leave), {}, {}, 0, 0, {});
}

void forward_key_event_to_app_element(HTMLAppElement& element, UIEvents::KeyCode key, bool pressed)
{
    auto handle = app_element_surface_handle(element);
    auto* compositor_host = compositor_host_of(element.document().page());
    if (handle && compositor_host)
        compositor_host->external_surface_key_event(handle, key, pressed);
}

}

// Whether the app element `element` draws, for Rust/src/html/app.rs.
extern "C" WEB_API bool web_html_app_element_may_draw(Web::DOM::Node const* element);

bool web_html_app_element_may_draw(Web::DOM::Node const* element)
{
    return Web::HTML::app_element_may_draw_in(element->document());
}

// What HTMLAppElement.configure() in libweb_bindings_rust asks the compositor for: frames of the size, in CSS pixels, of
// the surface the element draws. Returns false if no compositor can answer.
extern "C" WEB_API bool web_html_app_element_configure(Web::HTML::HTMLAppElement* element, u64 request_id, u32 width, u32 height, u32 timeout_ms);

bool web_html_app_element_configure(Web::HTML::HTMLAppElement* element, u64 request_id, u32 width, u32 height, u32 timeout_ms)
{
    auto handle = Web::HTML::app_element_surface_handle(*element);
    auto* compositor_host = Web::HTML::compositor_host_of(element->document().page());
    if (!handle || !compositor_host)
        return false;
    // NB: The compositor draws the surface, and matches commits, in device pixels, and takes no side longer than 16384;
    //     a longer one in CSS pixels is not asked for, and the compositor refuses one that scaling makes too long.
    static constexpr u32 maximum_side = 16384;
    width = min(width, maximum_side);
    height = min(height, maximum_side);
    auto scale = element->document().page().client().device_pixels_per_css_pixel();
    Gfx::IntSize size { static_cast<int>(AK::round(width * scale)), static_cast<int>(AK::round(height * scale)) };
    return compositor_host->configure_external_surface(request_id, handle, size, timeout_ms);
}
