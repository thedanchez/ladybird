/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Function.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/OwnPtr.h>
#include <AK/Platform.h>
#include <AK/RefPtr.h>
#include <AK/StringView.h>
#include <AK/kmalloc.h>
#include <LibCore/Forward.h>
#include <LibIPC/Forward.h>

#if defined(AK_OS_MACOS)
#    include <LibIPC/TransportBootstrapMach.h>
#endif

namespace Compositor {

// Takes the connections of the processes that produce external surfaces, at the endpoint that the environment names: a
// Mach bootstrap service name on macOS, and the path of a Unix domain socket elsewhere.
class ExternalSurfaceProducerListener {
    AK_MAKE_NONCOPYABLE(ExternalSurfaceProducerListener);
    AK_MAKE_NONMOVABLE(ExternalSurfaceProducerListener);

public:
    AK_ALLOC_WITH_KMALLOC;

    static constexpr StringView endpoint_environment_variable = "LADYBIRD_EXTERNAL_SURFACE_SOCKET"sv;

    // Sets the endpoint up, which has to happen before the sandbox is in place. The producers that connect are handed
    // over on the event loop of the calling thread.
    static ErrorOr<NonnullOwnPtr<ExternalSurfaceProducerListener>> listen(ByteString endpoint);
    ~ExternalSurfaceProducerListener();

    Function<void(NonnullOwnPtr<IPC::Transport>)> on_producer;

private:
    ExternalSurfaceProducerListener();

    void accept(NonnullOwnPtr<IPC::Transport>);

#if defined(AK_OS_MACOS)
    // NB: The thread of the bootstrap listener uses the server, so the listener goes first.
    IPC::TransportBootstrapMachServer m_transport_bootstrap_server;
    OwnPtr<IPC::MachBootstrapListener> m_bootstrap_listener;
#elif !defined(AK_OS_WINDOWS)
    RefPtr<Core::LocalServer> m_server;
    ByteString m_endpoint;
    u64 m_socket_device { 0 };
    u64 m_socket_inode { 0 };
#endif
};

}
