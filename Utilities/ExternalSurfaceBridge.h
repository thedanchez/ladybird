/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

// A C interface to the Compositor's external surface endpoint (ExternalSurfaceServer.ipc), for a producer that is not
// built with LibIPC, such as a Wayland server written in Rust. The library is built from the same revision as the
// browser, so its messages always match the Compositor's.
//
// The connection runs on a thread of its own. Every function may be called from any one thread at a time; what the
// Compositor sends is queued, and handed over only inside lbes_dispatch(), on the caller's thread. The event fd turns
// readable while events wait, so that a poll loop can wake for them.
//
// Sizes and positions are in the surface's pixels, which are the device pixels that the page draws the <app> at.

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LbesBridge LbesBridge;

#define LBES_MAX_PLANES 4

// A dma-buf image. The fds stay the caller's; the bridge duplicates them.
typedef struct {
    int32_t width;
    int32_t height;
    uint32_t drm_format;
    uint64_t modifier;
    uint32_t plane_count;
    int32_t fds[LBES_MAX_PLANES];
    uint32_t offsets[LBES_MAX_PLANES];
    uint32_t strides[LBES_MAX_PLANES];
} LbesDmabuf;

typedef enum {
    // The Compositor no longer reads the buffer: the producer may write it again (wl_buffer.release).
    LBES_EVENT_BUFFER_RELEASED = 1,
    // A frame that drew the commit was presented (wl_surface.frame done, wp_presentation feedback).
    LBES_EVENT_FRAME_PRESENTED = 2,
    // The page draws the surface at this size now, or asks for it ahead of a layout change (xdg_toplevel.configure).
    LBES_EVENT_CONFIGURE = 3,
    LBES_EVENT_POINTER = 4,
    LBES_EVENT_KEY = 5,
    // The connection to the Compositor is gone. No event follows.
    LBES_EVENT_DISCONNECTED = 6,
    // The Compositor ended the surface, as a buffer or commit for it was one it cannot take. Its buffers are the
    // producer's again; the handle names nothing until lbes_create_surface() returns it again.
    LBES_EVENT_SURFACE_LOST = 7,
} LbesEventKind;

typedef enum {
    LBES_POINTER_MOTION = 0,
    LBES_POINTER_BUTTON_DOWN = 1,
    LBES_POINTER_BUTTON_UP = 2,
    LBES_POINTER_LEAVE = 3,
    LBES_POINTER_WHEEL = 4,
    // The page holds a pointer lock on the <app>: no position, only how far the pointer moved, in CSS pixels, in
    // wheel_x and wheel_y.
    LBES_POINTER_RELATIVE = 5,
} LbesPointerKind;

typedef struct {
    uint32_t kind; // LbesEventKind
    uint64_t surface;
    // LBES_EVENT_BUFFER_RELEASED
    uint64_t buffer_id;
    // LBES_EVENT_FRAME_PRESENTED: the commit's id, and when the bridge heard of it (CLOCK_MONOTONIC).
    uint64_t commit_id;
    uint64_t presented_time_ns;
    // LBES_EVENT_CONFIGURE: the size, and an id that later commits name once they are drawn for it.
    int32_t width;
    int32_t height;
    uint64_t configure_id;
    // LBES_EVENT_POINTER: where in the <app>'s content box, and how big the box is, both in CSS pixels; a server maps
    // the position onto its surface proportionally. The button is a Linux evdev code (BTN_LEFT, ...), and buttons is
    // the set held (bit 0 primary, bit 1 secondary, bit 2 middle). Wheel deltas are in 120ths of a wheel notch, as
    // Wayland's axis_value120 counts them; positive is down and right.
    uint32_t pointer_kind; // LbesPointerKind
    double x;
    double y;
    double box_width;
    double box_height;
    uint32_t button;
    uint32_t buttons;
    double wheel_x;
    double wheel_y;
    // LBES_EVENT_KEY: a Linux evdev key code (KEY_A, ...), which xkb sees as keycode + 8.
    uint32_t keycode;
    uint32_t pressed;
} LbesEvent;

typedef void (*LbesEventCallback)(void* user_data, LbesEvent const* event);

// Connects to the Compositor's endpoint, a Unix domain socket path. Null if it cannot.
LbesBridge* lbes_connect(char const* socket_path);
// Ends the connection and frees the bridge. The Compositor destroys the bridge's surfaces.
void lbes_disconnect(LbesBridge*);

// Readable while events wait for lbes_dispatch(). The bridge owns it.
int lbes_event_fd(LbesBridge*);
// Calls the callback for each waiting event, in order, and returns how many there were.
size_t lbes_dispatch(LbesBridge*, LbesEventCallback, void* user_data);

// The render node that the Compositor imports dma-bufs of the format on ("/dev/dri/renderD129"), and the modifiers it
// can import them with. Returns the number of modifiers it wrote, up to max_modifiers, or -1 if it imports no dma-bufs
// of the format.
int lbes_gpu_device(LbesBridge*, uint32_t drm_format, char* render_node_path, size_t render_node_path_size, uint64_t* modifiers, size_t max_modifiers);

// A surface that <app app-id="app_id"> elements draw. Returns its handle, or 0 if the app ID already has a surface or
// the Compositor is gone. No call aborts once the Compositor is gone: those that answer answer 0 or -1.
uint64_t lbes_create_surface(LbesBridge*, char const* app_id);
void lbes_destroy_surface(LbesBridge*, uint64_t surface);

// A surface that no <app> names, which another surface draws as one of its children (a Wayland subsurface). Returns its
// handle, or 0 if the Compositor refuses it or is gone.
uint64_t lbes_create_child_surface(LbesBridge*);

// One child of a surface: where, in pixels from the top left of the surface's picture (its crop, or its whole buffer),
// and whether drawn over the surface (above nonzero) or under it.
typedef struct {
    uint64_t surface;
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    int32_t above;
} LbesChild;

// The surface's children, bottom to top, from its next commit on. At most 16; children are surfaces made by
// lbes_create_child_surface() and are the children of one surface at a time, nested at most 4 deep. A list the
// Compositor cannot take ends the surface (LBES_EVENT_SURFACE_LOST). Returns -1 for more than 16 children.
int lbes_set_children(LbesBridge*, uint64_t surface, LbesChild const* children, uint32_t count);

// Shared memory of `size` bytes holding BGRA pixels with premultiplied alpha, rows `pitch` bytes apart, at offset 0.
// The fd stays the caller's; the bridge duplicates it, and seals it against shrinking (a memfd made without
// MFD_ALLOW_SEALING is refused). Returns 0 on success.
int lbes_add_shm_buffer(LbesBridge*, uint64_t surface, uint64_t buffer_id, int fd, size_t size, int32_t width, int32_t height, uint32_t pitch);
int lbes_add_dmabuf_buffer(LbesBridge*, uint64_t surface, uint64_t buffer_id, LbesDmabuf const*, int has_alpha);
void lbes_remove_buffer(LbesBridge*, uint64_t surface, uint64_t buffer_id);

// Shows the buffer from now on; the producer leaves it alone until LBES_EVENT_BUFFER_RELEASED. The acquire fence is a
// sync_file fd or -1, which the bridge duplicates. configure_id names the last configure that the client had acked
// (0 for none), and width/height are the size the frame is drawn for (0 for the buffer's own size).
void lbes_commit(LbesBridge*, uint64_t surface, uint64_t buffer_id, uint64_t commit_id, int acquire_fence, uint64_t configure_id, int32_t width, int32_t height);
// The same, showing only the crop: the part of the buffer that is the picture, in buffer pixels, as a client's window
// geometry leaves out its shadow (all 0 for the whole buffer).
void lbes_commit_cropped(LbesBridge*, uint64_t surface, uint64_t buffer_id, uint64_t commit_id, int acquire_fence, uint64_t configure_id, int32_t width, int32_t height, int32_t crop_x, int32_t crop_y, int32_t crop_width, int32_t crop_height);

#ifdef __cplusplus
}
#endif
