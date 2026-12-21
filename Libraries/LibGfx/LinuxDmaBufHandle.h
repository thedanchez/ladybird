/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Format.h>
#include <AK/Vector.h>
#include <LibGfx/Size.h>
#include <LibIPC/File.h>
#include <LibIPC/Forward.h>

namespace Gfx {

struct LinuxDmaBufPlane {
    u32 object_index { 0 };
    u32 offset { 0 };
    u32 pitch { 0 };
};

// How an image's pixels lay out in its dma-buf objects: a DRM fourcc, and a modifier for its tiling or compression.
struct LinuxDmaBufFormat {
    u32 drm_format { 0 };
    u64 modifier { 0 };
};

// An image in one or more dma-buf objects. The format and modifier say how many planes it has and how each lays out
// its pixels, and each plane lies in one of the objects.
struct LinuxDmaBufHandle {
    static constexpr size_t MAXIMUM_PLANE_COUNT = 4;

    IntSize size;
    u32 drm_format { 0 };
    u64 modifier { 0 };
    Vector<IPC::File, MAXIMUM_PLANE_COUNT> objects;
    Vector<LinuxDmaBufPlane, MAXIMUM_PLANE_COUNT> planes;

    LinuxDmaBufFormat format() const { return { drm_format, modifier }; }
};

// Whether an image of `size`, whose pixels have `bytes_per_pixel`, laid out in `planes` of one dma-buf object of
// `object_size` bytes, lies within that object and is no larger than `maximum_size`: the first plane holds every row of
// pixels at its pitch, and every other plane starts in the object. A dma-buf comes from another process, which says how
// its pixels lie, so nothing may be read past its end.
ErrorOr<void> check_linux_dmabuf_layout(IntSize size, ReadonlySpan<LinuxDmaBufPlane> planes, u32 bytes_per_pixel, u64 object_size, IntSize maximum_size);

}

namespace AK {

// The fourcc is given by its characters, and the modifier by its vendor's name and the rest of its value.
template<>
struct Formatter<Gfx::LinuxDmaBufFormat> : StandardFormatter {
    static ErrorOr<void> format(FormatBuilder&, Gfx::LinuxDmaBufFormat);
};

}

namespace IPC {

template<>
ErrorOr<void> encode(Encoder&, Gfx::LinuxDmaBufHandle const&);

template<>
ErrorOr<Gfx::LinuxDmaBufHandle> decode(Decoder&);

}
