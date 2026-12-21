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
#    include <LibCore/Environment.h>
#    include <LibCore/LocalServer.h>
#    include <LibCore/Socket.h>
#    include <LibCore/SocketAddress.h>
#    include <LibCore/System.h>
#    include <errno.h>
#    include <sys/socket.h>
#    include <sys/stat.h>
#    include <unistd.h>
#endif

#if defined(AK_OS_LINUX)
#    include <signal.h>
#    include <string.h>
#    include <sys/prctl.h>
#    include <sys/un.h>
#    include <unistd.h>
#endif

namespace Compositor {

#if defined(AK_OS_LINUX)
static char s_socket_path_to_remove_on_termination[sizeof(sockaddr_un::sun_path)];
static struct stat s_socket_to_remove_on_termination;

static void remove_socket_and_exit(int)
{
    struct stat status {};
    if (lstat(s_socket_path_to_remove_on_termination, &status) == 0 && status.st_dev == s_socket_to_remove_on_termination.st_dev && status.st_ino == s_socket_to_remove_on_termination.st_ino)
        unlink(s_socket_path_to_remove_on_termination);
    _exit(0);
}

// NB: The Compositor is SIGKILLed when the Hub that spawned it exits, which often happens before it sees its connection
//     to the Hub close and could remove the socket. Asking for SIGTERM instead lets it remove the socket on the way out.
static void remove_socket_on_termination(ByteString const& endpoint, struct stat const& socket)
{
    if (endpoint.length() >= sizeof(s_socket_path_to_remove_on_termination))
        return;
    memcpy(s_socket_path_to_remove_on_termination, endpoint.characters(), endpoint.length() + 1);
    s_socket_to_remove_on_termination = socket;
    struct sigaction action {};
    action.sa_handler = remove_socket_and_exit;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, nullptr) < 0 || prctl(PR_SET_PDEATHSIG, SIGTERM) < 0)
        return;
    // NB: The Hub may have gone before the new parent-death signal was in place.
    if (getppid() == 1)
        remove_socket_and_exit(SIGTERM);
}
#endif

ExternalSurfaceProducerListener::ExternalSurfaceProducerListener() = default;

ExternalSurfaceProducerListener::~ExternalSurfaceProducerListener()
{
#if !defined(AK_OS_MACOS) && !defined(AK_OS_WINDOWS)
    m_server.clear();
    stop_listening();
#endif
}

#if !defined(AK_OS_MACOS) && !defined(AK_OS_WINDOWS)
void ExternalSurfaceProducerListener::stop_listening()
{
    // Do not unlink a newer listener's socket if this path was replaced while we were running.
    if (!m_endpoint.is_empty()) {
        auto status = Core::System::stat(m_endpoint);
        if (!status.is_error() && S_ISSOCK(status.value().st_mode)
            && status.value().st_dev == m_socket_device && status.value().st_ino == m_socket_inode)
            (void)Core::System::unlink(m_endpoint);
    }
    m_endpoint = {};
}

Optional<ByteString> ExternalSurfaceProducerListener::refusal_of(Core::LocalSocket const& socket) const
{
    if (m_admitted)
        return ByteString { "the producer is in already"sv };
    auto fd = socket.fd();
    if (!fd.has_value())
        return ByteString { "the connection has no descriptor"sv };
#    if defined(AK_OS_LINUX)
    struct ucred credentials {};
    socklen_t length = sizeof(credentials);
    if (getsockopt(*fd, SOL_SOCKET, SO_PEERCRED, &credentials, &length) < 0)
        return ByteString::formatted("its credentials cannot be read: {}", strerror(errno));
    if (credentials.uid != getuid())
        return ByteString::formatted("it is uid {}, not this user", credentials.uid);
    if (m_producer_pid.has_value() && credentials.pid != *m_producer_pid)
        return ByteString::formatted("it is pid {}, not the producer {}", credentials.pid, *m_producer_pid);
#    else
    uid_t uid = 0;
    gid_t gid = 0;
    if (getpeereid(*fd, &uid, &gid) < 0 || uid != getuid())
        return ByteString { "it is not this user"sv };
    if (m_producer_pid.has_value()) {
        auto pid = socket.peer_pid();
        if (pid.is_error() || pid.value() != *m_producer_pid)
            return ByteString { "it is not the producer"sv };
    }
#    endif
    return {};
}

void ExternalSurfaceProducerListener::admit(NonnullOwnPtr<Core::LocalSocket> socket)
{
    if (auto refusal = refusal_of(*socket); refusal.has_value()) {
        dbgln("Compositor: Refused a connection on the external surface producer socket: {}", *refusal);
        return;
    }
    // The one producer is in: nothing can connect from now on.
    m_admitted = true;
    stop_listening();
    auto transport = IPC::Transport::from_socket(move(socket));
    if (transport.is_error()) {
        dbgln("Compositor: Could not connect external surface producer: {}", transport.error());
        return;
    }
    accept(transport.release_value());
}
#endif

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
    auto listener = TRY(bind(move(endpoint)));
    TRY(listener->start());
    return listener;
#else
    (void)endpoint;
    return Error::from_string_literal("External surface producers cannot connect on this platform");
#endif
}

#if !defined(AK_OS_MACOS) && !defined(AK_OS_WINDOWS)
ErrorOr<NonnullOwnPtr<ExternalSurfaceProducerListener>> ExternalSurfaceProducerListener::bind(ByteString endpoint)
{
    auto listener = adopt_own(*new ExternalSurfaceProducerListener);
    // A socket that an earlier Compositor left behind would keep this one from binding to the path.
    if (auto status = Core::System::stat(endpoint); !status.is_error() && S_ISSOCK(status.value().st_mode))
        TRY(Core::System::unlink(endpoint));
    if (auto pid = Core::Environment::get(producer_pid_environment_variable); pid.has_value() && !pid->is_empty()) {
        auto value = pid->to_number<pid_t>();
        if (!value.has_value() || *value <= 0)
            return Error::from_string_literal("The producer's pid is malformed");
        listener->m_producer_pid = *value;
    }
    auto address = Core::SocketAddress::local(endpoint).to_sockaddr_un();
    if (!address.has_value())
        return Error::from_string_literal("The socket's path is too long");
    auto socket = TRY(Core::System::socket(AF_LOCAL, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    TRY(Core::System::fchmod(socket.fd(), 0600));
    TRY(Core::System::bind(socket.fd(), reinterpret_cast<sockaddr const*>(&address.value()), sizeof(address.value())));
    TRY(Core::System::listen(socket.fd(), 5));
    listener->m_bound_socket = move(socket);
    auto status = TRY(Core::System::stat(endpoint));
    listener->m_endpoint = endpoint;
    listener->m_socket_device = status.st_dev;
    listener->m_socket_inode = status.st_ino;
#    if defined(AK_OS_LINUX)
    remove_socket_on_termination(endpoint, status);
#    endif
    return listener;
}

ErrorOr<void> ExternalSurfaceProducerListener::start()
{
    VERIFY(m_bound_socket.has_value());
    m_server = Core::LocalServer::construct();
    TRY(m_server->take_over_socket(m_bound_socket.release_value()));
    m_server->on_accept = [this](NonnullOwnPtr<Core::LocalSocket> socket) {
        admit(move(socket));
    };
    return {};
}
#endif

void ExternalSurfaceProducerListener::accept(NonnullOwnPtr<IPC::Transport> transport)
{
    if (on_producer)
        on_producer(move(transport));
}

}
