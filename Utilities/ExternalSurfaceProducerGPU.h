/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/OwnPtr.h>
#include <AK/kmalloc.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/Color.h>
#include <LibGfx/DrmRenderNode.h>
#include <LibGfx/LinuxDmaBufHandle.h>

class ExternalSurfaceProducerGPU {
public:
    AK_ALLOC_WITH_KMALLOC;

    struct Buffer {
        AK_ALLOC_WITH_KMALLOC;

        ~Buffer();
        struct Impl;
        OwnPtr<Impl> impl;
        Gfx::LinuxDmaBufHandle handle;
    };

    static Optional<u32> format_from_name(StringView);
    static bool format_has_alpha(u32 format);

    enum class Allocator {
        // GBM through Mesa's OpenGL driver: buffers that the kernel synchronizes implicitly.
        GBM,
        // Vulkan: on amdgpu, buffers that opt out of the kernel's implicit synchronization, so that a reader's GPU work
        // waits for no writer unless someone waits for a fence.
        Vulkan,
    };

    // A mapped producer allocates linear buffers for the CPU. Otherwise OpenGL ES draws each frame in strips of a slow
    // shader, optionally from a low-priority context so that the Compositor's GPU work can overtake it.
    static ErrorOr<NonnullOwnPtr<ExternalSurfaceProducerGPU>> create(Gfx::DrmRenderNode, Gfx::IntSize, u32 format, ReadonlySpan<u64> modifiers, bool mapped, Allocator, int shader_iterations, int strips, bool low_priority);
    ~ExternalSurfaceProducerGPU();
    ErrorOr<NonnullOwnPtr<Buffer>> allocate_buffer();
    ErrorOr<void> write_mapped_frame(Buffer&, Gfx::Bitmap const& pixels);
    // Returns the native fence of the draw when asked for one. Never waits for the GPU.
    ErrorOr<Optional<IPC::File>> draw_frame(Buffer&, Gfx::Color, bool explicit_fence);
    // Only for measuring how long the GPU takes to draw a frame.
    void wait_for_gpu();

private:
    ExternalSurfaceProducerGPU();
    struct Impl;
    OwnPtr<Impl> m_impl;
};
