/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/NeverDestroyed.h>
#include <AK/Utf8View.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/LocalServer.h>
#include <LibCore/Notifier.h>
#include <LibCore/SocketAddress.h>
#include <LibCore/System.h>
#include <LibWebView/CanonicalDocument.h>
#include <LibWebView/CanonicalNavigable.h>
#include <LibWebView/CanonicalTraversable.h>
#include <LibWebView/DomicileShellChannel.h>
#include <LibWebView/ViewImplementation.h>
#include <LibWebView/WebContentClient.h>
#include <LibWebView/WebContentPage.h>

#if !defined(AK_OS_WINDOWS)
#    include <errno.h>
#    include <string.h>
#    include <sys/socket.h>
#    include <sys/stat.h>
#    include <unistd.h>
#endif

namespace WebView {

// The frame's length, then its kind.
static constexpr size_t frame_header_size = sizeof(u32) + sizeof(u8);
// A late line can only come from a document that went away a moment ago.
static constexpr size_t max_retired_documents = 64;

static OwnPtr<DomicileShellChannel>& channel_slot()
{
    static NeverDestroyed<OwnPtr<DomicileShellChannel>> channel;
    return *channel;
}

DomicileShellChannel* DomicileShellChannel::the()
{
    return channel_slot().ptr();
}

ErrorOr<void> DomicileShellChannel::listen_if_asked()
{
    shut_down();
    auto endpoint = Core::Environment::get(socket_environment_variable);
    if (!endpoint.has_value() || endpoint->is_empty())
        return {};
#if defined(AK_OS_WINDOWS)
    return Error::from_string_literal("The Domicile shell's channel needs a Unix domain socket");
#else
    auto channel = adopt_own(*new DomicileShellChannel);
    TRY(channel->bind(ByteString { *endpoint }));
    channel_slot() = move(channel);
    return {};
#endif
}

void DomicileShellChannel::shut_down()
{
    channel_slot() = nullptr;
}

DomicileShellChannel::~DomicileShellChannel()
{
    if (m_engine)
        m_engine->close();
    m_write_notifier = nullptr;
    stop_listening();
}

#if !defined(AK_OS_WINDOWS)
ErrorOr<void> DomicileShellChannel::bind(ByteString endpoint)
{
    auto pid = Core::Environment::get(peer_pid_environment_variable);
    if (!pid.has_value() || pid->is_empty())
        return Error::from_string_literal("The Domicile shell's channel names no peer");
    auto value = pid->to_number<pid_t>();
    if (!value.has_value() || *value <= 0)
        return Error::from_string_literal("The Domicile shell channel's peer pid is malformed");
    m_peer_pid = *value;

    // A socket that an earlier Hub left behind would keep this one from binding to the path.
    if (auto status = Core::System::stat(endpoint); !status.is_error() && S_ISSOCK(status.value().st_mode))
        TRY(Core::System::unlink(endpoint));
    auto address = Core::SocketAddress::local(endpoint).to_sockaddr_un();
    if (!address.has_value())
        return Error::from_string_literal("The Domicile shell channel's socket path is too long");
    auto socket = TRY(Core::System::socket(AF_LOCAL, SOCK_STREAM, 0));
    TRY(Core::System::set_close_on_exec(socket, true));
    TRY(Core::System::set_socket_blocking(socket.fd(), false));
#    if defined(AK_OS_LINUX)
    TRY(Core::System::fchmod(socket.fd(), 0600));
#    endif
    TRY(Core::System::bind(socket.fd(), reinterpret_cast<sockaddr const*>(&address.value()), sizeof(address.value())));
    // NB: The run directory that holds the path is the user's alone, so the moment before this is no wider than that.
    TRY(Core::System::chmod(endpoint, 0600));
    TRY(Core::System::listen(socket.fd(), 5));
    auto status = TRY(Core::System::stat(endpoint));
    m_endpoint = move(endpoint);
    m_socket_device = status.st_dev;
    m_socket_inode = status.st_ino;
    m_server = Core::LocalServer::construct();
    TRY(m_server->take_over_socket(move(socket)));
    m_server->on_accept = [this](NonnullOwnPtr<Core::LocalSocket> socket) {
        admit(move(socket));
    };
    return {};
}

// As ExternalSurfaceProducerListener::refusal_of(): one connection, of this user's, from the process the environment
// names.
Optional<ByteString> DomicileShellChannel::refusal_of(Core::LocalSocket const& socket) const
{
    if (m_admitted)
        return ByteString { "the engine is in already"sv };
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
    if (credentials.pid != *m_peer_pid)
        return ByteString::formatted("it is pid {}, not the engine {}", credentials.pid, *m_peer_pid);
#    else
    uid_t uid = 0;
    gid_t gid = 0;
    if (getpeereid(*fd, &uid, &gid) < 0 || uid != getuid())
        return ByteString { "it is not this user"sv };
    auto pid = socket.peer_pid();
    if (pid.is_error())
        return ByteString::formatted("its pid cannot be read: {}", pid.error());
    if (pid.value() != *m_peer_pid)
        return ByteString::formatted("it is pid {}, not the engine {}", pid.value(), *m_peer_pid);
#    endif
    return {};
}

void DomicileShellChannel::admit(NonnullOwnPtr<Core::LocalSocket> socket)
{
    if (auto refusal = refusal_of(*socket); refusal.has_value()) {
        dbgln("Hub: Refused a connection on the Domicile shell's channel: {}", *refusal);
        return;
    }
    // The one engine is in: nothing can connect from now on.
    m_admitted = true;
    stop_listening();
    if (auto result = socket->set_blocking(false); result.is_error()) {
        dbgln("Hub: Could not take the Domicile shell's channel: {}", result.error());
        return;
    }
    m_engine = move(socket);
    m_engine->on_ready_to_read = [this] { read_from_engine(); };
    dbgln("Hub: The Domicile shell's channel is up");
    flush();
}
#endif

void DomicileShellChannel::stop_listening()
{
    m_server = nullptr;
#if !defined(AK_OS_WINDOWS)
    if (!m_endpoint.is_empty()) {
        // NB: Only the socket this channel made: another Hub may have bound the path since.
        auto status = Core::System::stat(m_endpoint);
        if (!status.is_error() && S_ISSOCK(status.value().st_mode) && static_cast<u64>(status.value().st_dev) == m_socket_device && static_cast<u64>(status.value().st_ino) == m_socket_inode)
            (void)Core::System::unlink(m_endpoint);
    }
#endif
    m_endpoint = {};
}

void DomicileShellChannel::read_from_engine()
{
    while (m_engine) {
        Array<u8, 64 * KiB> buffer;
        auto result = m_engine->read_some(buffer);
        if (result.is_error()) {
            if (result.error().is_errno() && (result.error().code() == EAGAIN || result.error().code() == EWOULDBLOCK))
                return;
            return end_connection("the connection failed"sv);
        }
        if (result.value().is_empty())
            return end_connection("the engine closed the connection"sv);
        if (m_unread.size() + result.value().size() > max_queued_size)
            return end_connection("the engine sent more than a frame may hold"sv);
        if (m_unread.try_append(result.value()).is_error())
            return end_connection("no memory for what the engine sent"sv);
        while (m_engine && take_frame()) { }
    }
}

// Takes the first frame out of what was read, if all of it was. Returns whether there may be another.
bool DomicileShellChannel::take_frame()
{
    if (m_unread.size() < frame_header_size)
        return false;
    u32 length = 0;
    __builtin_memcpy(&length, m_unread.data(), sizeof(length));
    if (length < 1 || length > 1 + max_line_size) {
        end_connection("a frame from the engine is too long or empty"sv);
        return false;
    }
    if (m_unread.size() - sizeof(length) < length)
        return false;
    auto kind = m_unread[sizeof(length)];
    auto payload = m_unread.bytes().slice(frame_header_size, length - 1);

    switch (static_cast<FrameKind>(kind)) {
    case FrameKind::Line: {
        if (!Utf8View { StringView { payload } }.validate()) {
            end_connection("a line from the engine is not UTF-8"sv);
            return false;
        }
        auto line = String::from_utf8_without_validation(payload);
        m_unread = MUST(m_unread.slice(sizeof(length) + length, m_unread.size() - sizeof(length) - length));
        did_receive_line(move(line));
        return true;
    }
    case FrameKind::Navigate:
        if (!payload.is_empty()) {
            end_connection("a navigate frame from the engine is not empty"sv);
            return false;
        }
        m_unread = MUST(m_unread.slice(sizeof(length) + length, m_unread.size() - sizeof(length) - length));
        navigate();
        return true;
    default:
        end_connection("the engine sent a frame of a kind it may not"sv);
        return false;
    }
}

// Finds the page that hosts the attached document, as its active document or the one it populates.
static WebContentPage* host_of(CanonicalNavigable const& traversable, Web::HTML::CrossProcessId document_id)
{
    if (traversable.active_document().id() == document_id)
        return traversable.active_document().host().ptr();
    if (auto document = traversable.document_to_commit(); document && document->id() == document_id)
        return document->host().ptr();
    return nullptr;
}

void DomicileShellChannel::did_receive_line(String line)
{
    if (!m_attachment.has_value() || !m_attachment->traversable) {
        dbgln("Hub: Dropped a line for the Domicile shell, which has no document attached");
        return;
    }
    auto* page = host_of(*m_attachment->traversable, m_attachment->document_id);
    if (!page || !page->is_open()) {
        dbgln("Hub: Dropped a line for the Domicile shell, whose document has no page");
        return;
    }
    page->async_deliver_shell_channel_line(m_attachment->document_id, line);
}

void DomicileShellChannel::navigate()
{
    auto* traversable = m_shell_traversable.ptr();
    if (!traversable) {
        dbgln("Hub: The engine asked to load the Domicile shell again, before any shell document said a word");
        return;
    }
    auto view = traversable->top_level_traversable().view();
    if (!view.has_value()) {
        dbgln("Hub: The Domicile shell's traversable has no view to load the shell in again");
        return;
    }
    view->reload();
}

// NB: What the shell says before the engine connects waits for it, as the engine connects once Ladybird is up, and
//     the shell's first script may already have run by then. Once the engine's connection ended, nothing waits.
void DomicileShellChannel::send(FrameKind kind, StringView payload)
{
    if (!m_engine && !m_server)
        return;
    VERIFY(payload.length() <= max_line_size);
    u32 length = static_cast<u32>(payload.length() + 1);
    if (m_unwritten.size() + frame_header_size + payload.length() > max_queued_size)
        return end_connection("the engine does not read what the Hub sends"sv);
    auto kind_byte = to_underlying(kind);
    if (m_unwritten.try_append(&length, sizeof(length)).is_error()
        || m_unwritten.try_append(&kind_byte, sizeof(kind_byte)).is_error()
        || m_unwritten.try_append(payload.bytes()).is_error())
        return end_connection("no memory for what the Hub sends"sv);
    flush();
}

void DomicileShellChannel::flush()
{
    while (m_engine && !m_unwritten.is_empty()) {
        auto result = m_engine->write_some(m_unwritten);
        if (result.is_error()) {
            if (result.error().is_errno() && (result.error().code() == EAGAIN || result.error().code() == EWOULDBLOCK))
                break;
            return end_connection("the connection failed"sv);
        }
        m_unwritten = MUST(m_unwritten.slice(result.value(), m_unwritten.size() - result.value()));
    }
    if (!m_engine)
        return;
    // NB: The notifier stays, and is only turned off: this may run in its own callback.
    if (!m_write_notifier) {
        if (m_unwritten.is_empty())
            return;
        m_write_notifier = Core::Notifier::construct(*m_engine->fd(), Core::Notifier::Type::Write);
        m_write_notifier->on_activation = [this] { flush(); };
    }
    m_write_notifier->set_enabled(!m_unwritten.is_empty());
}

void DomicileShellChannel::end_connection(StringView reason)
{
    if (!m_engine)
        return;
    dbgln("Hub: Ended the Domicile shell's channel: {}", reason);
    // NB: This may run in the callback of the socket or of the notifier, so they go once that has returned.
    auto engine = m_engine.release_nonnull();
    engine->set_notifications_enabled(false);
    auto notifier = move(m_write_notifier);
    if (notifier)
        notifier->set_enabled(false);
    Core::deferred_invoke([engine = move(engine), notifier = move(notifier)] mutable { engine->close(); });
    m_unread.clear();
    m_unwritten.clear();
    // The shell hears it as Chromium's shell hears its compositor's socket close.
    if (m_attachment.has_value() && m_attachment->traversable) {
        if (auto* page = host_of(*m_attachment->traversable, m_attachment->document_id); page && page->is_open())
            page->async_deliver_shell_channel_line(m_attachment->document_id, R"({"$engine":"chrome_closed"})"_string);
    }
}

void DomicileShellChannel::relay(CanonicalNavigable const& traversable, Web::HTML::CrossProcessId document_id, WebContentClient const& host, String const& line)
{
    if (!m_attachment.has_value() || m_attachment->document_id != document_id || m_attachment->traversable.ptr() != &traversable) {
        // The lines are of this document from now on: the one before them is done, and its late lines are dropped.
        if (m_attachment.has_value())
            retire(m_attachment->document_id, m_attachment->host);
        m_attachment = Attachment { traversable.make_weak_ptr(), document_id, &host };
        m_shell_traversable = traversable.make_weak_ptr();
        send(FrameKind::Attached);
    }
    if (!m_engine && !m_server) {
        dbgln("Hub: Dropped a line of the Domicile shell, as its engine's connection ended");
        return;
    }
    send(FrameKind::Line, line);
}

bool DomicileShellChannel::is_retired(Web::HTML::CrossProcessId document_id, WebContentClient const& host) const
{
    return m_retired.contains_slow(RetiredDocument { document_id, &host });
}

void DomicileShellChannel::retire(Web::HTML::CrossProcessId document_id, WebContentClient const* host)
{
    if (m_retired.contains_slow(RetiredDocument { document_id, host }))
        return;
    if (m_retired.size() == max_retired_documents)
        m_retired.remove(0);
    m_retired.append({ document_id, host });
}

void DomicileShellChannel::detach(Optional<FrameKind> frame_for_engine)
{
    if (!m_attachment.has_value())
        return;
    retire(m_attachment->document_id, m_attachment->host);
    m_attachment.clear();
    if (frame_for_engine.has_value())
        send(*frame_for_engine);
}

void DomicileShellChannel::document_did_go_away(CanonicalDocument const& document)
{
    if (!document.host())
        return;
    if (m_attachment.has_value() && m_attachment->document_id == document.id()) {
        detach(FrameKind::PageGone);
        return;
    }
    if (document.origin().serialize() == "domicile://shell"sv)
        retire(document.id(), &document.host()->client());
}

// NB: Only the shell's traversable: a popup of the shell or another tab is never attached. The document is retired
//     here, so the stand-in that takes its place later sends no PageGone after the Crashed.
void DomicileShellChannel::traversable_did_crash(CanonicalNavigable const& traversable)
{
    if (m_attachment.has_value() && m_attachment->traversable.ptr() == &traversable)
        detach(FrameKind::Crashed);
}

}
