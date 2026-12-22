/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! Spike (Domicile): the native pair of the Domicile shell's channel, which the surface script keeps for the first
//! script of the shell's document that takes it. See LibWeb/HTML/DomicileShellChannel.h.

use core::ffi::c_void;
use core::ptr::NonNull;

use ak::Utf16String;
use libjs_rust::api::{ErrorKind, MarkedVec, NativeFunction, Object, PropertyKey, ThrowCompletionOr, Value, Vm, call};

use crate::bindings::callback::CallbackFunction;
use crate::bindings::cpp_cell::CppCell;
use crate::bindings::environment_settings_object::current_settings_object;
use crate::html::exception_reporting::report_the_exception;
use crate::html::scripts::javascript_state_of;

unsafe extern "C" {
    // Defined in LibWeb/HTML/DomicileShellChannel.cpp.
    fn domicile_shell_channel_send(channel: *mut c_void, line: usize) -> u8;
    fn domicile_shell_channel_set_handler(channel: *mut c_void, handler: *mut c_void);
}

/// The answers of domicile_shell_channel_send(), as DomicileShellChannel::SendResult has them.
const SENT: u8 = 0;
const TOO_LONG: u8 = 1;

fn send(vm: &Vm, channel: &CppCell) -> ThrowCompletionOr<Value> {
    let line = vm.argument(0).to_utf16_string(vm)?;
    // SAFETY: The function keeps the channel alive, and the string is given up.
    match unsafe { domicile_shell_channel_send(channel.as_ptr(), line.into_raw()) } {
        SENT => Ok(Value::UNDEFINED),
        TOO_LONG => vm.throw_completion_with_utf16_message(ErrorKind::RangeError, Utf16String::from_utf8("The line is too long")),
        _ => vm.throw_completion_with_utf16_message(
            ErrorKind::Error,
            Utf16String::from_utf8("The channel of this document is closed"),
        ),
    }
}

fn set_handler(vm: &Vm, channel: &CppCell) -> ThrowCompletionOr<Value> {
    let handler = vm.argument(0);
    if !handler.is_function() {
        return vm.throw_completion_with_utf16_message(
            ErrorKind::TypeError,
            Utf16String::from_utf8("The handler must be a function"),
        );
    }
    let callback = CallbackFunction::create(vm, handler.as_object(), &current_settings_object(vm));
    // SAFETY: The function keeps the channel alive, and the channel keeps the callback from here on.
    unsafe { domicile_shell_channel_set_handler(channel.as_ptr(), callback.as_ptr()) };
    Ok(Value::UNDEFINED)
}

/// Runs the surface script, a function expression, in the realm of the document, and calls it with the native pair and
/// the global object.
///
/// # Safety
///
/// `script` must be a live HTML::ClassicScript, and `channel` a live DomicileShellChannel.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn domicile_shell_channel_run_surface_script(script: NonNull<c_void>, channel: NonNull<c_void>) {
    let vm = Vm::of_this_thread();
    let state = javascript_state_of(script);
    let realm = state
        .world_realm()
        .unwrap_or_else(|| vm.current_realm().expect("the caller runs the script in a realm"));
    let Some(record) = state.script_record() else {
        report_the_exception(vm, state.parse_error(), realm);
        return;
    };
    // SAFETY: The caller passes a live channel.
    let channel = unsafe { CppCell::from_raw(channel.as_ptr()) };
    let result = vm.run_script(record, None).and_then(|function| {
        let arguments = MarkedVec::new(vm);
        let send = NativeFunction::create(
            vm,
            channel.clone(),
            send,
            1,
            const { &PropertyKey::from_constant_string("send") },
            Some(realm),
            None,
            None,
        );
        arguments.push(Value::from_object(send.upcast::<Object>()));
        let set_handler = NativeFunction::create(
            vm,
            channel,
            set_handler,
            1,
            &PropertyKey::from_utf8("setHandler"),
            Some(realm),
            None,
            None,
        );
        arguments.push(Value::from_object(set_handler.upcast::<Object>()));
        arguments.push(Value::from_object(realm.global_object()));
        call(vm, function, Value::UNDEFINED, &arguments.values())
    });
    if let Err(throw) = result {
        report_the_exception(vm, throw.value(), realm);
    }
}

/// Calls the handler of a channel with a line from the Hub, which the caller gives up.
///
/// # Safety
///
/// `handler` must be a live WebIDL::CallbackType of a callback function.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn domicile_shell_channel_call_handler(handler: NonNull<c_void>, line: usize) {
    let vm = Vm::of_this_thread();
    // SAFETY: The caller gives the string up.
    let line = unsafe { Utf16String::from_raw_owned(line) };
    // SAFETY: The caller passes a live callback function.
    let handler = unsafe { CallbackFunction::from_raw(handler.as_ptr()) };
    handler.invoke_and_report(vm, (), (line,));
}
