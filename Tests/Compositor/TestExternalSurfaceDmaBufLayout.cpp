/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/NumericLimits.h>
#include <LibGfx/LinuxDmaBufHandle.h>
#include <LibTest/TestCase.h>

// A producer says how the pixels of its dma-bufs lie: the Compositor imports only a layout that stays in the buffer.

static constexpr Gfx::IntSize device_maximum { 16384, 16384 };

static bool accepted(Gfx::IntSize size, Vector<Gfx::LinuxDmaBufPlane> planes, u64 object_size, Gfx::IntSize maximum = device_maximum)
{
    return !Gfx::check_linux_dmabuf_layout(size, planes, 4, object_size, maximum).is_error();
}

TEST_CASE(a_layout_within_its_buffer_is_accepted)
{
    EXPECT(accepted({ 640, 480 }, { { .object_index = 0, .offset = 0, .pitch = 2560 } }, 2560ull * 480));
    // Rows may be padded, and the pixels may start further in.
    EXPECT(accepted({ 640, 480 }, { { .object_index = 0, .offset = 4096, .pitch = 2816 } }, 4096 + 2816ull * 480));
    EXPECT(accepted(device_maximum, { { .object_index = 0, .offset = 0, .pitch = 65536 } }, 65536ull * 16384));
}

TEST_CASE(pixels_past_the_end_of_the_buffer_are_refused)
{
    EXPECT(!accepted({ 640, 480 }, { { .object_index = 0, .offset = 0, .pitch = 2560 } }, 2560ull * 480 - 1));
    EXPECT(!accepted({ 640, 480 }, { { .object_index = 0, .offset = 1, .pitch = 2560 } }, 2560ull * 480));
    // A one-page buffer that claims a large image.
    EXPECT(!accepted({ 4096, 4096 }, { { .object_index = 0, .offset = 0, .pitch = 16384 } }, 4096));
}

TEST_CASE(sizes_that_overflow_are_refused)
{
    // pitch * height + offset is more than 32 bits can hold, and wraps to little if computed in them.
    auto pitch = NumericLimits<u32>::max();
    EXPECT(!accepted({ 16384, 16384 }, { { .object_index = 0, .offset = NumericLimits<u32>::max(), .pitch = pitch } }, 4096));
    EXPECT(!accepted({ 65536, 65537 }, { { .object_index = 0, .offset = 0, .pitch = 262144 } }, 4096, { NumericLimits<int>::max(), NumericLimits<int>::max() }));
}

TEST_CASE(rows_shorter_than_a_row_of_pixels_are_refused)
{
    EXPECT(!accepted({ 640, 480 }, { { .object_index = 0, .offset = 0, .pitch = 2559 } }, 1u << 24));
    EXPECT(!accepted({ 640, 480 }, { { .object_index = 0, .offset = 0, .pitch = 0 } }, 1u << 24));
}

TEST_CASE(images_larger_than_the_device_takes_or_empty_are_refused)
{
    EXPECT(!accepted({ 16385, 1 }, { { .object_index = 0, .offset = 0, .pitch = 65540 } }, 1u << 24));
    EXPECT(!accepted({ 1, 16385 }, { { .object_index = 0, .offset = 0, .pitch = 4 } }, 1u << 24));
    EXPECT(!accepted({ 0, 480 }, { { .object_index = 0, .offset = 0, .pitch = 2560 } }, 1u << 24));
    EXPECT(!accepted({ 640, -1 }, { { .object_index = 0, .offset = 0, .pitch = 2560 } }, 1u << 24));
}

TEST_CASE(a_plane_that_starts_past_the_end_is_refused)
{
    Vector<Gfx::LinuxDmaBufPlane> planes { { .object_index = 0, .offset = 0, .pitch = 2560 }, { .object_index = 0, .offset = 2560 * 480, .pitch = 64 } };
    EXPECT(!accepted({ 640, 480 }, planes, 2560ull * 480));
    EXPECT(accepted({ 640, 480 }, planes, 2560ull * 480 + 4096));
    EXPECT(!accepted({ 640, 480 }, {}, 1u << 24));
}
