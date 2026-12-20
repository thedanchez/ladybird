/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Error.h>
#include <AK/NonnullRefPtr.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/RefCounted.h>
#include <AK/kmalloc.h>
#include <Compositor/Forward.h>
#include <LibGfx/LinuxDmaBufHandle.h>

class SkImage;
template<typename T>
class sk_sp;

namespace Compositor {

// A producer's dma-buf, imported once as a Vulkan image that Skia samples in place for every commit of the buffer.
class ExternalSurfaceImage final : public RefCounted<ExternalSurfaceImage> {
public:
    AK_ALLOC_WITH_KMALLOC;

    // The modifiers of the format that import() accepts on this GPU.
    static Vector<u64> importable_modifiers(Gfx::SkiaBackendContext&, u32 drm_format);
    static ErrorOr<NonnullRefPtr<ExternalSurfaceImage>> import(RefPtr<Gfx::SkiaBackendContext> const&, Gfx::LinuxDmaBufHandle const&, bool has_alpha);
    ~ExternalSurfaceImage();

    sk_sp<SkImage> sk_image() const;
    // The producer wrote the buffer for a new commit, so Skia acquires it from the foreign queue family again.
    void will_show_new_frame();
    // Every frame that sampled the buffer has finished, so its ownership goes back to the foreign queue family.
    void release_to_producer();

private:
    ExternalSurfaceImage();

    struct Impl;
    OwnPtr<Impl> m_impl;
};

// The producer's fence, or else a dma-buf's implicit write fence. Disabled only for the must-tear control.
ErrorOr<Optional<IPC::File>> external_surface_acquire_fence(Optional<Gfx::LinuxDmaBufHandle> const&, Optional<IPC::File> acquire_fence);
bool external_surface_fence_is_signaled(int fd);

}
