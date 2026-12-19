/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Compositor/ExternalSurfaceProducerListener.h>
#include <LibCore/EventLoop.h>
#include <LibIPC/Transport.h>

#if defined(AK_OS_MACOS)
#    include <LibIPC/MachBootstrapListener.h>
#elif !defined(AK_OS_WINDOWS)
#    include <LibCore/LocalServer.h>
#    include <LibCore/Socket.h>
#    include <LibCore/System.h>
#    include <sys/stat.h>
#endif

namespace Compositor {

ExternalSurfaceProducerListener::ExternalSurfaceProducerListener() = default;

ExternalSurfaceProducerListener::~ExternalSurfaceProducerListener() = default;

ErrorOr<NonnullOwnPtr<ExternalSurfaceProducerListener>> ExternalSurfaceProducerListener::listen(ByteString endpoint)
{
#if defined(AK_OS_MACOS)
    auto listener = adopt_own(*new ExternalSurfaceProducerListener);
    listener->m_bootstrap_listener = make<IPC::MachBootstrapListener>(move(endpoint));
    if (!listener->m_bootstrap_listener->is_initialized())
        return Error::from_string_literal("Could not register the Mach bootstrap service");
    // NB: This runs on the thread of the bootstrap listener, which the listener stops before it goes.
    listener->m_bootstrap_listener->on_bootstrap_request = [&self = *listener, event_loop = Core::EventLoop::current_weak()](IPC::MachBootstrapListener::BootstrapRequest request) {
        auto result = self.m_transport_bootstrap_server.handle_bootstrap_request(request.pid, move(request.reply_port));
        if (result.is_error()) {
            dbgln("Compositor: Could not connect external surface producer {}: {}", request.pid, result.error());
            return;
        }
        result.release_value().visit(
            [](IPC::TransportBootstrapMachServer::ChildTransportHandled) {
                VERIFY_NOT_REACHED();
            },
            [&](IPC::TransportBootstrapMachServer::OnDemandTransport& transport) {
                event_loop->deferred_invoke([&self, ports = move(transport.ports)]() mutable {
                    auto producer_transport = IPC::Transport::create(move(ports.receive_right), move(ports.send_right));
                    if (producer_transport.is_error()) {
                        dbgln("Compositor: Could not connect external surface producer: {}", producer_transport.error());
                        return;
                    }
                    self.accept(producer_transport.release_value());
                });
            });
    };
    return listener;
#elif !defined(AK_OS_WINDOWS)
    auto listener = adopt_own(*new ExternalSurfaceProducerListener);
    // A socket that an earlier Compositor left behind would keep this one from binding to the path.
    if (auto status = Core::System::stat(endpoint); !status.is_error() && S_ISSOCK(status.value().st_mode))
        TRY(Core::System::unlink(endpoint));
    listener->m_server = Core::LocalServer::construct();
    if (!listener->m_server->listen(endpoint))
        return Error::from_string_literal("Could not listen on the socket");
    listener->m_server->on_accept = [&self = *listener](NonnullOwnPtr<Core::LocalSocket> socket) {
        auto transport = IPC::Transport::from_socket(move(socket));
        if (transport.is_error()) {
            dbgln("Compositor: Could not connect external surface producer: {}", transport.error());
            return;
        }
        self.accept(transport.release_value());
    };
    return listener;
#else
    (void)endpoint;
    return Error::from_string_literal("External surface producers cannot connect on this platform");
#endif
}

void ExternalSurfaceProducerListener::accept(NonnullOwnPtr<IPC::Transport> transport)
{
    if (on_producer)
        on_producer(move(transport));
}

}
