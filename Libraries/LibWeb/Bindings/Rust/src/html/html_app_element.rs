/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The members of HTMLAppElement that are implemented in Rust: configure(), which waits for the producer of the
//! element's external surface to commit a frame of a size, so that a page can resize the element without ever showing
//! a stretched frame. The compositor answers each request, see HTML/AppElement.cpp.

use core::cell::Cell;
use core::ffi::c_void;
use core::ptr::NonNull;
use std::collections::HashMap;

use libjs_rust::api::{EmbedderCell, EmbedderClass, EmbedderValue, Gc, GcRefCell, Trace, Vm};

use crate::bindings::WebIdlResult;
use crate::bindings::dom_node::DomNode;
use crate::bindings::interface::with_temporary_execution_context_and_callbacks;
use crate::bindings::promise::{TaskSource, queue_a_global_task};
use crate::bindings::world::BrandedCallContext;
use crate::bindings::world::StoredPromise;

unsafe extern "C" {
    fn gc_root_create(cell: *mut c_void) -> *mut c_void;
    fn web_html_app_element_configure(
        element: *mut c_void,
        request_id: u64,
        width: u32,
        height: u32,
        timeout_ms: u32,
    ) -> bool;
}

/// The promises of the requests that the compositor has yet to answer, by request id.
#[derive(Trace)]
struct PendingConfigures {
    promises: GcRefCell<HashMap<u64, StoredPromise>>,
}

static PENDING_CONFIGURES_CLASS: EmbedderClass<PendingConfigures> = EmbedderClass::new("PendingConfigures");

impl EmbedderValue for PendingConfigures {
    const CLASS: &'static EmbedderClass<Self> = &PENDING_CONFIGURES_CLASS;
}

type PendingConfiguresRef = Gc<EmbedderCell<PendingConfigures>>;

thread_local! {
    // NB: Keeping the root here lets the leak checker see it as reachable.
    static PENDING_CONFIGURES: Cell<Option<(PendingConfiguresRef, NonNull<c_void>)>> = const { Cell::new(None) };
    static NEXT_REQUEST_ID: Cell<u64> = const { Cell::new(1) };
}

fn pending_configures(vm: &Vm) -> PendingConfiguresRef {
    if let Some((pending, _)) = PENDING_CONFIGURES.get() {
        return pending;
    }
    let pending = PENDING_CONFIGURES_CLASS.allocate(vm, |_| PendingConfigures {
        promises: GcRefCell::new(HashMap::new()),
    });
    // NB: The state lives as long as the thread, which roots its cell.
    // SAFETY: The cell is a live cell of the heap.
    let root = NonNull::new(unsafe { gc_root_create(pending.as_ptr().cast()) }).expect("a root is allocated");
    PENDING_CONFIGURES.set(Some((pending, root)));
    pending
}

/// Queues a task to resolve the promise with whether a frame of the size became current.
fn queue_a_task_to_settle(vm: &Vm, promise: StoredPromise, matched: bool) {
    queue_a_global_task(
        vm,
        promise.realm().global_object(),
        TaskSource::DOMManipulation,
        (promise, u32::from(matched)),
        |vm, (promise, matched)| {
            with_temporary_execution_context_and_callbacks(promise.realm(), || {
                promise.resolve(vm, matched != 0);
            });
        },
    );
}

/// HTMLAppElement.configure(width, height, timeout)
pub(crate) fn configure(
    this: &DomNode,
    cx: &BrandedCallContext<'_>,
    promise: StoredPromise,
    width: u32,
    height: u32,
    timeout: u32,
) -> WebIdlResult<()> {
    let vm = cx.vm();
    let request_id = NEXT_REQUEST_ID.get();
    NEXT_REQUEST_ID.set(request_id + 1);
    pending_configures(vm)
        .promises
        .borrow_mut(vm)
        .insert(request_id, promise);
    // SAFETY: The node is a live app element.
    let asked = unsafe { web_html_app_element_configure(this.as_ptr(), request_id, width, height, timeout) };
    if !asked {
        // NB: Without an app-id or a compositor, no frame of the size can come.
        pending_configures(vm).promises.borrow_mut(vm).remove(&request_id);
        queue_a_task_to_settle(vm, promise, false);
    }
    Ok(())
}

/// The compositor answered the request: whether a frame of the size became current before the timeout.
#[unsafe(no_mangle)]
pub extern "C" fn web_rust_app_element_configured(request_id: u64, matched: bool) {
    let vm = Vm::of_this_thread();
    let Some((pending, _)) = PENDING_CONFIGURES.get() else {
        return;
    };
    let Some(promise) = pending.promises.borrow_mut(vm).remove(&request_id) else {
        return;
    };
    queue_a_task_to_settle(vm, promise, matched);
}
