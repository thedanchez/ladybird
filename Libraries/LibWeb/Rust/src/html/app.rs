/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The app element, which draws the external surface that a producer process outside the browser commits frames of,
//! named by its app-id attribute. Only a process that exposes experimental interfaces has it: elsewhere an HTML element
//! named app is an HTMLUnknownElement.

use std::borrow::Cow;

use ak::Utf16StringUnits;

use super::presentational_hints::attribute_in_no_namespace;
use crate::dom::element::Element;
use crate::dom::element::as_element;
use crate::dom::hooks;
use crate::dom::hooks::ImageStep;
use crate::dom::node::NodeCell;
use crate::dom::node_ref::NodeRef;
use crate::dom::qualified_name::QualifiedNameImpl;
use crate::dom::strings::BorrowedString;
use crate::painting::display_list::commands::ExternalSurfaceHandle;
use crate::painting::paint_changes::set_external_surface_paint_facts;
use crate::stage::MainThread;

crate::stage::main_thread_ffi_entries!(without_host);

unsafe extern "C" {
    safe fn web_html_expose_experimental_interfaces() -> bool;
    /// Whether the app element may draw: only in the Domicile shell's own top-level document (HTML/AppElement.cpp).
    fn web_html_app_element_may_draw(element: NodeRef) -> bool;
}

const APP_ID: usize = ak::fly_string_raw!("app-id");

/// Whether an HTML element named app is an app element.
pub(crate) fn is_exposed() -> bool {
    web_html_expose_experimental_interfaces()
}

/// The external surface `element` draws: the one its app-id attribute names, or none where it has no such attribute.
fn surface_handle(element: Element<'_>) -> Option<ExternalSurfaceHandle> {
    let app_id = match attribute_in_no_namespace(element, APP_ID)?.units() {
        // NB: The UTF-8 of an ASCII string is its ASCII bytes.
        Utf16StringUnits::Ascii(units) => Cow::Borrowed(core::str::from_utf8(units).expect("ASCII is UTF-8")),
        Utf16StringUnits::Latin1(units) => Cow::Owned(units.iter().map(|&unit| char::from(unit)).collect()),
        Utf16StringUnits::Utf16(units) => Cow::Owned(String::from_utf16_lossy(units)),
    };
    Some(ExternalSurfaceHandle::from_app_id(&app_id))
}

/// The external surface the app element `element` draws.
///
/// # Safety
///
/// `element` must be a live app element, and the call must be made on the main thread.
pub(crate) unsafe fn surface_handle_of(element: &NodeCell) -> Option<ExternalSurfaceHandle> {
    // SAFETY: Guaranteed by the caller.
    let main_thread = unsafe { main_thread() };
    // SAFETY: The element is live.
    let element = unsafe { NodeRef::from_cell(element, &main_thread) };
    // SAFETY: The element is live, and the call is made on the main thread.
    if !unsafe { web_html_app_element_may_draw(element) } {
        return None;
    }
    surface_handle(as_element(&main_thread, element))
}

/// The attribute change steps of an app element, for the external surface its app-id attribute names.
pub(crate) fn attribute_change_steps(
    main_thread: &mut MainThread<'_>,
    element: NodeRef,
    name: &QualifiedNameImpl,
    _old_value: Option<BorrowedString>,
    value_changed: bool,
) {
    if name.namespace().is_some() || !value_changed || name.local_name().raw_identity() != APP_ID {
        return;
    }
    // SAFETY: The element is live, and the call is made on the main thread.
    let may_draw = unsafe { web_html_app_element_may_draw(element) };
    {
        let node = element.read(main_thread);
        let (Some(host), Some(style_node)) = (node.document_core().style_engine_host(), node.core().style_node_id())
        else {
            return;
        };
        let handle = if may_draw { surface_handle(as_element(main_thread, element)) } else { None };
        set_external_surface_paint_facts(host, style_node, handle);
    }
    hooks::image_step(
        main_thread,
        element.document(),
        ImageStep::RequestDocumentRepaint,
        0,
        None,
    );
}
