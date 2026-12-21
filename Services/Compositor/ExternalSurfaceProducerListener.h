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
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/Platform.h>
#include <AK/RefPtr.h>
#include <AK/StringView.h>
#include <AK/kmalloc.h>
#include <LibCore/Forward.h>
#include <LibCore/Handle.h>
#include <LibIPC/Forward.h>
#include <sys/types.h>

#if defined(AK_OS_MACOS)
#    include <LibIPC/TransportBootstrapMach.h>
#endif

namespace Compositor {

// Takes the connections of the processes that produce external surfaces, at the endpoint that the environment names: a
// Mach bootstrap service name on macOS, and the path of a Unix domain socket elsewhere.
//
// On Linux it takes one producer, for as long as it runs: a connection of this user's, from the process the environment
// names if it names one. Once that producer is in, the socket's path is removed, so nothing else can connect, and
// connections that came first from anyone else are refused. A producer creates surfaces under app IDs it chooses and
// gets the input of every <app> that shows them, so no other process may be one.
class ExternalSurfaceProducerListener {
    AK_MAKE_NONCOPYABLE(ExternalSurfaceProducerListener);
    AK_MAKE_NONMOVABLE(ExternalSurfaceProducerListener);

public:
    AK_ALLOC_WITH_KMALLOC;

    static constexpr StringView endpoint_environment_variable = "LADYBIRD_EXTERNAL_SURFACE_SOCKET"sv;
    static constexpr StringView producer_pid_environment_variable = "LADYBIRD_EXTERNAL_SURFACE_PRODUCER_PID"sv;

    // Sets the endpoint up, which has to happen before the sandbox is in place. The producers that connect are handed
    // over on the event loop of the calling thread.
    static ErrorOr<NonnullOwnPtr<ExternalSurfaceProducerListener>> listen(ByteString endpoint);
#if !defined(AK_OS_MACOS) && !defined(AK_OS_WINDOWS)
    // listen() in two steps: binding the socket's path, which has to happen before the sandbox confines the file
    // system, and taking connections, on the event loop of the thread that calls start().
    static ErrorOr<NonnullOwnPtr<ExternalSurfaceProducerListener>> bind(ByteString endpoint);
    ErrorOr<void> start();
#endif
    ~ExternalSurfaceProducerListener();

    Function<void(NonnullOwnPtr<IPC::Transport>)> on_producer;

private:
    ExternalSurfaceProducerListener();

    void accept(NonnullOwnPtr<IPC::Transport>);
#if !defined(AK_OS_MACOS) && !defined(AK_OS_WINDOWS)
    void admit(NonnullOwnPtr<Core::LocalSocket>);
    Optional<ByteString> refusal_of(Core::LocalSocket const&) const;
    void stop_listening();
#endif

#if defined(AK_OS_MACOS)
    // NB: The thread of the bootstrap listener uses the server, so the listener goes first.
    IPC::TransportBootstrapMachServer m_transport_bootstrap_server;
    OwnPtr<IPC::MachBootstrapListener> m_bootstrap_listener;
#elif !defined(AK_OS_WINDOWS)
    RefPtr<Core::LocalServer> m_server;
    Optional<Core::SocketHandle> m_bound_socket;
    Optional<pid_t> m_producer_pid;
    bool m_admitted { false };
    ByteString m_endpoint;
    u64 m_socket_device { 0 };
    u64 m_socket_inode { 0 };
#endif
};

}
