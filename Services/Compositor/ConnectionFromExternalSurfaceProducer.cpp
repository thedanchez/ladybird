/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Compositor/ConnectionFromExternalSurfaceProducer.h>
#include <Compositor/ExternalSurfaceImage.h>
#include <Compositor/SkiaBackendContext.h>
#include <LibGfx/Bitmap.h>
#include <LibIPC/Transport.h>

namespace Compositor {

ConnectionFromExternalSurfaceProducer::ConnectionFromExternalSurfaceProducer(NonnullOwnPtr<IPC::Transport> transport, NonnullRefPtr<CompositorState> compositor_state, int client_id)
    : IPC::ConnectionFromClient<ExternalSurfaceClientEndpoint, ExternalSurfaceServerEndpoint>(*this, move(transport), client_id)
    , m_compositor_state(move(compositor_state))
{
}

ConnectionFromExternalSurfaceProducer::~ConnectionFromExternalSurfaceProducer()
{
    m_compositor_state->destroy_external_surfaces_of(*this);
}

void ConnectionFromExternalSurfaceProducer::die()
{
    auto protector = NonnullRefPtr { *this };
    m_compositor_state->destroy_external_surfaces_of(*this);
    if (auto on_death = move(m_on_death))
        on_death();
}

Messages::ExternalSurfaceServer::GpuDeviceResponse ConnectionFromExternalSurfaceProducer::gpu_device([[maybe_unused]] u32 drm_format)
{
#ifdef USE_VULKAN_DMABUF_IMAGES
    if (auto backend = m_compositor_state->skia_backend_context()) {
        auto modifiers = ExternalSurfaceImage::importable_modifiers(*backend, drm_format);
        if (!modifiers.is_empty())
            return { backend->vulkan_context().render_node, move(modifiers) };
    }
#endif
    return { Optional<Gfx::DrmRenderNode> {}, Vector<u64> {} };
}

bool ConnectionFromExternalSurfaceProducer::names_a_surface(u64 surface_handle, StringView message)
{
    if (m_compositor_state->has_external_surface(*this, surface_handle))
        return true;
    if (!m_ended_surfaces.contains(surface_handle))
        dbgln("Compositor: Ignored {} for an external surface the producer does not have", message);
    return false;
}

void ConnectionFromExternalSurfaceProducer::end_surface(u64 surface_handle, StringView reason)
{
    dbgln("Compositor: Ended an external surface: {}", reason);
    (void)m_compositor_state->destroy_external_surface(*this, surface_handle);
    m_ended_surfaces.set(surface_handle);
    async_surface_lost(surface_handle);
}

Messages::ExternalSurfaceServer::CreateSurfaceResponse ConnectionFromExternalSurfaceProducer::create_surface(String app_id)
{
    if (m_compositor_state->external_surface_count_of(*this) >= maximum_surfaces) {
        dbgln("Compositor: Refused an external surface: The producer has {} already", maximum_surfaces);
        return { 0 };
    }
    auto handle = m_compositor_state->create_external_surface(*this, app_id);
    if (handle)
        m_ended_surfaces.remove(handle);
    return { handle };
}

Messages::ExternalSurfaceServer::CreateChildSurfaceResponse ConnectionFromExternalSurfaceProducer::create_child_surface()
{
    if (m_compositor_state->external_surface_count_of(*this) >= maximum_surfaces) {
        dbgln("Compositor: Refused an external child surface: The producer has {} surfaces already", maximum_surfaces);
        return { 0 };
    }
    return { m_compositor_state->create_external_child_surface(*this) };
}

void ConnectionFromExternalSurfaceProducer::set_children(u64 surface_handle, Vector<u64> children, Vector<Gfx::IntRect> places, u32 above)
{
    if (!names_a_surface(surface_handle, "set_children"sv))
        return;
    if (children.size() != places.size())
        return end_surface(surface_handle, "set_children: Not a place for each child"sv);
    if (children.size() > maximum_external_surface_children)
        return end_surface(surface_handle, "set_children: More children than a surface may have"sv);
    Vector<ExternalSurfaceChild> list;
    list.ensure_capacity(children.size());
    for (size_t i = 0; i < children.size(); ++i)
        list.unchecked_append({ .handle = children[i], .place = places[i], .above = ((above >> i) & 1) != 0 });
    if (auto taken = m_compositor_state->set_external_surface_children(*this, surface_handle, move(list)); taken.is_error()) {
        dbgln("Compositor: Refused the children of an external surface: {}", taken.error());
        end_surface(surface_handle, "set_children: The Compositor cannot take the list"sv);
    }
}

void ConnectionFromExternalSurfaceProducer::destroy_surface(u64 surface_handle)
{
    if (m_ended_surfaces.remove(surface_handle) || !names_a_surface(surface_handle, "destroy_surface"sv))
        return;
    (void)m_compositor_state->destroy_external_surface(*this, surface_handle);
}

void ConnectionFromExternalSurfaceProducer::add_buffer(u64 surface_handle, u64 buffer_id, Core::AnonymousBuffer pixels, Gfx::IntSize size, u32 pitch)
{
    if (!names_a_surface(surface_handle, "add_buffer"sv))
        return;
    if (m_compositor_state->external_surface_buffer_count(*this, surface_handle) >= maximum_buffers_per_surface)
        return end_surface(surface_handle, "add_buffer: The surface has as many buffers as it may"sv);
    if (!is_valid_external_surface_size(size))
        return end_surface(surface_handle, "add_buffer: The buffer is not a size, or larger than any may be"sv);
    if (pitch != Gfx::Bitmap::minimum_pitch(size.width(), Gfx::BitmapFormat::BGRA8888))
        return end_surface(surface_handle, "add_buffer: A buffer holds rows of BGRA pixels that follow one another"sv);
    auto bitmap = Gfx::Bitmap::create_with_anonymous_buffer(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, move(pixels), size);
    if (bitmap.is_error())
        return end_surface(surface_handle, "add_buffer: The buffer does not hold its pixels"sv);
    if (!m_compositor_state->add_external_surface_buffer(*this, surface_handle, buffer_id, bitmap.release_value()))
        end_surface(surface_handle, "add_buffer: The surface already has the buffer"sv);
}

void ConnectionFromExternalSurfaceProducer::add_dmabuf_buffer(u64 surface_handle, u64 buffer_id, Gfx::LinuxDmaBufHandle dmabuf, bool has_alpha)
{
    if (!names_a_surface(surface_handle, "add_dmabuf_buffer"sv))
        return;
    if (m_compositor_state->external_surface_buffer_count(*this, surface_handle) >= maximum_buffers_per_surface)
        return end_surface(surface_handle, "add_dmabuf_buffer: The surface has as many buffers as it may"sv);
    if (!is_valid_external_surface_size(dmabuf.size))
        return end_surface(surface_handle, "add_dmabuf_buffer: The buffer is not a size, or larger than any may be"sv);
    auto added = m_compositor_state->add_external_surface_dmabuf(*this, surface_handle, buffer_id, move(dmabuf), has_alpha);
    if (added.is_error()) {
        dbgln("Compositor: Could not import an external surface: {}", added.error());
        end_surface(surface_handle, "add_dmabuf_buffer: Cannot import the dma-buf"sv);
    } else if (!added.value()) {
        end_surface(surface_handle, "add_dmabuf_buffer: The surface already has the buffer"sv);
    }
}

void ConnectionFromExternalSurfaceProducer::remove_buffer(u64 surface_handle, u64 buffer_id)
{
    // NB: A buffer that was never added, as its import was refused before it got here, has nothing to remove.
    if (names_a_surface(surface_handle, "remove_buffer"sv))
        (void)m_compositor_state->remove_external_surface_buffer(*this, surface_handle, buffer_id);
}

void ConnectionFromExternalSurfaceProducer::commit(u64 surface_handle, u64 buffer_id, u64 commit_id, Optional<IPC::File> acquire_fence, u64 configure_id, Gfx::IntSize size, Gfx::IntRect crop)
{
    if (!names_a_surface(surface_handle, "commit"sv))
        return;
    if (m_compositor_state->external_surface_pending_commit_count(*this, surface_handle) >= maximum_pending_commits_per_surface)
        return end_surface(surface_handle, "commit: The surface has as many commits waiting on their fences as it may"sv);
    auto committed = m_compositor_state->commit_external_surface(*this, surface_handle, buffer_id, commit_id, move(acquire_fence), configure_id, size, crop);
    if (committed.is_error()) {
        dbgln("Compositor: Could not take a commit of an external surface: {}", committed.error());
        end_surface(surface_handle, "commit: The commit cannot be taken"sv);
    } else if (!committed.value()) {
        end_surface(surface_handle, "commit: The surface has no such buffer"sv);
    }
}

}
