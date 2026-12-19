/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Compositor/ConnectionFromExternalSurfaceProducer.h>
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

Messages::ExternalSurfaceServer::CreateSurfaceResponse ConnectionFromExternalSurfaceProducer::create_surface(String app_id)
{
    return { m_compositor_state->create_external_surface(*this, app_id) };
}

void ConnectionFromExternalSurfaceProducer::destroy_surface(u64 surface_handle)
{
    if (!m_compositor_state->destroy_external_surface(*this, surface_handle))
        did_misbehave("destroy_surface: The producer has no such surface");
}

void ConnectionFromExternalSurfaceProducer::add_buffer(u64 surface_handle, u64 buffer_id, Core::AnonymousBuffer pixels, Gfx::IntSize size, u32 pitch)
{
    if (size.is_empty() || pitch != Gfx::Bitmap::minimum_pitch(size.width(), Gfx::BitmapFormat::BGRA8888)) {
        did_misbehave("add_buffer: A buffer holds rows of BGRA pixels that follow one another");
        return;
    }
    auto bitmap = Gfx::Bitmap::create_with_anonymous_buffer(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, move(pixels), size);
    if (bitmap.is_error()) {
        did_misbehave("add_buffer: The buffer does not hold its pixels");
        return;
    }
    if (!m_compositor_state->add_external_surface_buffer(*this, surface_handle, buffer_id, bitmap.release_value()))
        did_misbehave("add_buffer: The producer has no such surface, or the surface already has the buffer");
}

void ConnectionFromExternalSurfaceProducer::remove_buffer(u64 surface_handle, u64 buffer_id)
{
    if (!m_compositor_state->remove_external_surface_buffer(*this, surface_handle, buffer_id))
        did_misbehave("remove_buffer: The producer has no such surface or buffer");
}

void ConnectionFromExternalSurfaceProducer::commit(u64 surface_handle, u64 buffer_id, u64 commit_id)
{
    if (!m_compositor_state->commit_external_surface(*this, surface_handle, buffer_id, commit_id))
        did_misbehave("commit: The producer has no such surface or buffer");
}

}
