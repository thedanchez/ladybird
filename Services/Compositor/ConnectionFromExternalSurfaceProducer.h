/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/HashTable.h>
#include <Compositor/CompositorState.h>
#include <Compositor/ExternalSurfaceClientEndpoint.h>
#include <Compositor/ExternalSurfaceServerEndpoint.h>
#include <LibIPC/ConnectionFromClient.h>

namespace Compositor {

// A process that produces the pixels of external surfaces, which pages draw by the app IDs of the surfaces. Its surfaces
// go with it.
class ConnectionFromExternalSurfaceProducer final
    : public IPC::ConnectionFromClient<ExternalSurfaceClientEndpoint, ExternalSurfaceServerEndpoint> {
    C_OBJECT(ConnectionFromExternalSurfaceProducer);

public:
    virtual ~ConnectionFromExternalSurfaceProducer() override;

    void set_on_death(Function<void()> on_death) { m_on_death = move(on_death); }

    // What one producer may hold, so that it cannot run the Compositor out of memory or descriptors: a window has a
    // surface, a Wayland client keeps two to four buffers for one, and waits for a frame before it commits again. Past
    // a limit, create_surface() answers 0, and a buffer or commit ends its surface.
    static constexpr size_t maximum_surfaces = 64;
    static constexpr size_t maximum_buffers_per_surface = 16;
    static constexpr size_t maximum_pending_commits_per_surface = 8;

private:
    ConnectionFromExternalSurfaceProducer(NonnullOwnPtr<IPC::Transport>, NonnullRefPtr<CompositorState>, int client_id);

    virtual void die() override;

    virtual Messages::ExternalSurfaceServer::GpuDeviceResponse gpu_device(u32 drm_format) override;
    virtual Messages::ExternalSurfaceServer::CreateSurfaceResponse create_surface(String app_id) override;
    virtual Messages::ExternalSurfaceServer::CreateChildSurfaceResponse create_child_surface() override;
    virtual void set_children(u64 surface_handle, Vector<u64> children, Vector<Gfx::IntRect> places, u32 above) override;
    virtual void destroy_surface(u64 surface_handle) override;
    virtual void add_buffer(u64 surface_handle, u64 buffer_id, Core::AnonymousBuffer pixels, Gfx::IntSize size, u32 pitch) override;
    virtual void add_dmabuf_buffer(u64 surface_handle, u64 buffer_id, Gfx::LinuxDmaBufHandle dmabuf, bool has_alpha) override;
    virtual void remove_buffer(u64 surface_handle, u64 buffer_id) override;
    virtual void commit(u64 surface_handle, u64 buffer_id, u64 commit_id, Optional<IPC::File> acquire_fence, u64 configure_id, Gfx::IntSize size, Gfx::IntRect crop) override;

    // Whether the message names a surface the producer has. One that ended, which the producer may name until it hears
    // of that, or that it never had, takes nothing.
    bool names_a_surface(u64 surface_handle, StringView message);
    // Ends the surface, for a buffer or message for it that the Compositor cannot take, and tells the producer. The
    // connection and the producer's other surfaces go on.
    void end_surface(u64 surface_handle, StringView reason);

    NonnullRefPtr<CompositorState> m_compositor_state;
    HashTable<u64> m_ended_surfaces;
    Function<void()> m_on_death;
};

}
