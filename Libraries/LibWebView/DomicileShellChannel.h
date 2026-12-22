/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/Function.h>
#include <AK/OwnPtr.h>
#include <AK/String.h>
#include <AK/Vector.h>
#include <AK/WeakPtr.h>
#include <LibCore/Forward.h>
#include <LibCore/Socket.h>
#include <LibWebCommon/HTML/CrossProcessId.h>
#include <LibWebView/Forward.h>

// Spike (Domicile): the Hub's side of the Domicile shell's channel, between the shell's own document and the process
// that the environment names, Domicile's engine for Ladybird. See WebContentPage::did_send_shell_channel_line() for
// which documents may use it, and LibWeb/HTML/DomicileShellChannel.h for the document's side.
//
// The Hub listens on the Unix domain socket at LADYBIRD_DOMICILE_SHELL_SOCKET, mode 600, and admits one connection:
// one of this user's, from the process that LADYBIRD_DOMICILE_SHELL_PEER_PID names. It then stops listening and removes
// the path, so nothing else can connect.
//
// Each frame is its length in bytes, as a 32-bit integer in the byte order of the machine, then its kind, one byte, then
// the rest of it: the UTF-8 of a line, or nothing.
// - Line: a line of the shell's document, to the engine, or a line from the engine, to the document.
// - Attached: to the engine, before the first line of a document that the lines are of from now on.
// - PageGone: to the engine, once the document that the lines were of went away, as on every reload.
// - Crashed: to the engine, instead of PageGone, once the renderer of the document that the lines were of crashed. As
//   Chromium's engine with Domicile does then, the engine ends, so that Domicile's supervisor starts it again.
// - Navigate: from the engine, to load the shell's traversable again, as after load_shell, whether or not its page lives.
// A frame that is too long, of another kind, or not UTF-8 ends the connection, as does a queue that is too long: the
// engine then knows the Hub is gone, and the Hub sends the shell nothing more.
namespace WebView {

class WEBVIEW_API DomicileShellChannel {
    AK_MAKE_NONCOPYABLE(DomicileShellChannel);
    AK_MAKE_NONMOVABLE(DomicileShellChannel);

public:
    AK_ALLOC_WITH_KMALLOC;

    static constexpr StringView socket_environment_variable = "LADYBIRD_DOMICILE_SHELL_SOCKET"sv;
    static constexpr StringView peer_pid_environment_variable = "LADYBIRD_DOMICILE_SHELL_PEER_PID"sv;
    // As LibWeb/HTML/DomicileShellChannel.h has it.
    static constexpr size_t max_line_size = 16 * MiB;
    // What waits to be written to the engine, or read from it and not yet whole.
    static constexpr size_t max_queued_size = 64 * MiB;

    enum class FrameKind : u8 {
        Line = 0,
        Attached = 1,
        PageGone = 2,
        Navigate = 3,
        Crashed = 4,
    };

    // Listens if the environment names a socket. Replaces the channel of an earlier application in this process.
    static ErrorOr<void> listen_if_asked();
    static void shut_down();
    static DomicileShellChannel* the();

    ~DomicileShellChannel();

    // A line that passed the Hub's check, from the document of the top-level traversable.
    void relay(CanonicalNavigable const& traversable, Web::HTML::CrossProcessId document_id, WebContentClient const& host, String const& line);
    // Whether the document was the shell's, and went away or was replaced: its late lines are dropped.
    bool is_retired(Web::HTML::CrossProcessId document_id, WebContentClient const& host) const;
    void document_did_go_away(CanonicalDocument const&);
    void traversable_did_crash(CanonicalNavigable const&);

    bool has_engine() const { return m_engine; }
    bool is_listening() const { return m_server; }

private:
    DomicileShellChannel() = default;

    ErrorOr<void> bind(ByteString endpoint);
    Optional<ByteString> refusal_of(Core::LocalSocket const&) const;
    void admit(NonnullOwnPtr<Core::LocalSocket>);
    void stop_listening();

    void read_from_engine();
    bool take_frame();
    void did_receive_line(String line);
    void navigate();
    void send(FrameKind, StringView payload = {});
    void flush();
    void end_connection(StringView reason);

    void retire(Web::HTML::CrossProcessId document_id, WebContentClient const* host);
    // Retires the attached document, and tells the engine with the frame, if any.
    void detach(Optional<FrameKind> frame_for_engine);

    struct RetiredDocument {
        Web::HTML::CrossProcessId id;
        WebContentClient const* host;
        bool operator==(RetiredDocument const&) const = default;
    };
    struct Attachment {
        WeakPtr<CanonicalNavigable> traversable;
        Web::HTML::CrossProcessId document_id;
        WebContentClient const* host;
    };

    RefPtr<Core::LocalServer> m_server;
    ByteString m_endpoint;
    u64 m_socket_device { 0 };
    u64 m_socket_inode { 0 };
    Optional<pid_t> m_peer_pid;
    bool m_admitted { false };

    OwnPtr<Core::LocalSocket> m_engine;
    RefPtr<Core::Notifier> m_write_notifier;
    ByteBuffer m_unread;
    ByteBuffer m_unwritten;

    Optional<Attachment> m_attachment;
    // The traversable whose document was attached last, which Navigate loads again.
    WeakPtr<CanonicalNavigable> m_shell_traversable;
    Vector<RetiredDocument> m_retired;
};

}
