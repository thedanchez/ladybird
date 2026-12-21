/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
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

private:
    ConnectionFromExternalSurfaceProducer(NonnullOwnPtr<IPC::Transport>, NonnullRefPtr<CompositorState>, int client_id);

    virtual void die() override;

    virtual Messages::ExternalSurfaceServer::GpuDeviceResponse gpu_device(u32 drm_format) override;
    virtual Messages::ExternalSurfaceServer::CreateSurfaceResponse create_surface(String app_id) override;
    virtual void destroy_surface(u64 surface_handle) override;
    virtual void add_buffer(u64 surface_handle, u64 buffer_id, Core::AnonymousBuffer pixels, Gfx::IntSize size, u32 pitch) override;
    virtual void add_dmabuf_buffer(u64 surface_handle, u64 buffer_id, Gfx::LinuxDmaBufHandle dmabuf, bool has_alpha) override;
    virtual void remove_buffer(u64 surface_handle, u64 buffer_id) override;
    virtual void commit(u64 surface_handle, u64 buffer_id, u64 commit_id, Optional<IPC::File> acquire_fence, u64 configure_id, Gfx::IntSize size, Gfx::IntRect crop) override;

    NonnullRefPtr<CompositorState> m_compositor_state;
    Function<void()> m_on_death;
};

}
