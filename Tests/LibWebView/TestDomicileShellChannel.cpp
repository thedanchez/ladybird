/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <LibCore/Directory.h>
#include <LibCore/Environment.h>
#include <LibCore/File.h>
#include <LibCore/Socket.h>
#include <LibCore/System.h>
#include <LibCore/TCPServer.h>
#include <LibFileSystem/FileSystem.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebView/Application.h>
#include <LibWebView/CanonicalDocument.h>
#include <LibWebView/CanonicalTraversable.h>
#include <LibWebView/DomicileShellChannel.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Utilities.h>
#include <LibWebView/WebContentClient.h>
#include <LibWebView/WebContentPage.h>
#include <errno.h>
#include <unistd.h>

// Spike (Domicile): the Domicile shell's channel. Only the shell's own document gets the native pair, and the Hub relays
// a line only from a document that it finds, in its own record of the page, to be the active (or populated) document of
// a top-level traversable of the domicile://shell origin that the browser opened. It relays the lines to the one engine
// connected on its socket, and the engine's lines to the shell's document. Here the test is that engine (FakeEngine).
// See LibWeb/HTML/DomicileShellChannel.h, LibWebView/DomicileShellChannel.h and
// WebContentPage::did_send_shell_channel_line().

using Outcome = WebView::WebContentPage::ShellChannelOutcome;
using FrameKind = WebView::DomicileShellChannel::FrameKind;

namespace {

class TestApplication : public Test::HeadlessApplication {
    WEB_VIEW_APPLICATION(TestApplication)

public:
    explicit TestApplication(Optional<ByteString> ladybird_binary_path)
        : Test::HeadlessApplication(move(ladybird_binary_path))
    {
    }

    virtual void create_platform_options(WebView::BrowserOptions& browser_options, WebView::RequestServerOptions&, WebView::WebContentOptions& web_content_options) override
    {
        browser_options.headless_mode = WebView::HeadlessMode::Test;
        browser_options.disable_sql_database = WebView::DisableSQLDatabase::Yes;
        browser_options.allow_popups = WebView::AllowPopups::Yes;
        // NB: Only the Linux renderer sandbox lets a renderer read LADYBIRD_DOMICILE_ROOT (Services/RendererSandboxLinux.cpp),
        //     and nothing here depends on the renderer's sandbox: the Hub's check is what is tested.
        browser_options.disable_sandbox = WebView::DisableSandbox::Yes;
        web_content_options.is_test_mode = WebView::IsTestMode::Yes;
    }
};

// The shell's files. Its documents run only scripts of their own origin, as domicile: documents have
// "script-src 'self'". The shell's first script takes the pair and says hello at once, as bootstrap.js does.
constexpr StringView shell_script = R"~~~("use strict";
const channel = typeof takeDomicileShellChannel === "function" ? takeDomicileShellChannel() : null;
const heard = [];
if (channel) {
    channel.setHandler((line) => { heard.push(line); document.title = "heard:" + heard.join(","); });
    channel.send(JSON.stringify({ $engine: "hello", serial: 1 }));
}
globalThis.shellChannel = channel;
document.title = channel ? "ready" : "no-channel";
)~~~"sv;

constexpr StringView popup_script = R"~~~("use strict";
const channel = typeof takeDomicileShellChannel === "function" ? takeDomicileShellChannel() : null;
if (channel) {
    channel.setHandler((line) => { document.title = "popup-heard:" + line; });
    channel.send("from-popup");
}
document.title = channel ? "popup-sent" : "popup-no-channel";
)~~~"sv;

constexpr StringView hello_line = R"({"$engine":"hello","serial":1})"sv;
constexpr StringView chrome_closed_line = R"({"$engine":"chrome_closed"})"sv;

void write_file(ByteString const& directory, StringView name, StringView contents)
{
    auto file = MUST(Core::File::open(LexicalPath::join(directory, name).string(), Core::File::OpenMode::Write));
    MUST(file->write_until_depleted(contents));
}

ByteString socket_path(Test::HeadlessTestEnvironment const& environment)
{
    return LexicalPath::join(MUST(FileSystem::real_path(environment.directory())), "shell.sock"sv).string();
}

// Writes the shell's files and serves them as domicile://shell/, and names the channel's socket and its peer, for the
// application this test makes next.
void stage_shell(Test::HeadlessTestEnvironment const& environment, pid_t peer)
{
    auto root = LexicalPath::join(MUST(FileSystem::real_path(environment.directory())), "shell"sv).string();
    MUST(Core::Directory::create(root, Core::Directory::CreateDirectories::Yes));
    write_file(root, "index.html"sv, "<!DOCTYPE html><title>loading</title><script src=\"shell.js\"></script><iframe srcdoc=\"<!DOCTYPE html><title>frame</title>\"></iframe>"sv);
    write_file(root, "shell.js"sv, shell_script);
    write_file(root, "worker.js"sv, "postMessage(typeof WorkerGlobalScope + \":\" + typeof takeDomicileShellChannel);"sv);
    write_file(root, "popup.html"sv, "<!DOCTYPE html><title>popup</title><script src=\"popup.js\"></script>"sv);
    write_file(root, "popup.js"sv, popup_script);
    write_file(root, "away.html"sv, "<!DOCTYPE html><title>away</title>"sv);
    write_file(root, "style.css"sv, "body { --own-style: 1; }"sv);
    MUST(Core::Environment::set("LADYBIRD_DOMICILE_ROOT"sv, root, Core::Environment::Overwrite::Yes));
    MUST(Core::Environment::set(WebView::DomicileShellChannel::socket_environment_variable, socket_path(environment), Core::Environment::Overwrite::Yes));
    MUST(Core::Environment::set(WebView::DomicileShellChannel::peer_pid_environment_variable, ByteString::number(peer), Core::Environment::Overwrite::Yes));
}

template<typename Predicate>
void wait_until(Predicate predicate)
{
    Core::EventLoop::current().spin_until(move(predicate));
}

// The engine's end of the channel, which reads as the event loop spins.
class FakeEngine {
public:
    struct Frame {
        FrameKind kind;
        ByteString payload;
    };

    static ErrorOr<FakeEngine> connect(ByteString const& path)
    {
        auto socket = TRY(Core::LocalSocket::connect(path));
        TRY(socket->set_blocking(false));
        return FakeEngine { move(socket) };
    }

    // Sends each line it gets back, as an engine that only echoes. The shell's hello is not sent back.
    bool echoes { true };
    Vector<Frame> frames;
    bool closed { false };

    void pump()
    {
        if (closed)
            return;
        flush();
        for (;;) {
            Array<u8, 64 * KiB> buffer;
            auto result = m_socket->read_some(buffer);
            if (result.is_error()) {
                if (result.error().is_errno() && (result.error().code() == EAGAIN || result.error().code() == EWOULDBLOCK))
                    break;
                closed = true;
                return;
            }
            if (result.value().is_empty()) {
                closed = true;
                return;
            }
            m_unread.append(result.value());
        }
        while (m_unread.size() >= 5) {
            u32 length = 0;
            __builtin_memcpy(&length, m_unread.data(), sizeof(length));
            if (m_unread.size() - 4 < length)
                break;
            Frame frame { static_cast<FrameKind>(m_unread[4]), ByteString { StringView { m_unread.bytes().slice(5, length - 1) } } };
            m_unread = MUST(m_unread.slice(4 + length, m_unread.size() - 4 - length));
            if (echoes && frame.kind == FrameKind::Line && frame.payload != hello_line)
                send(FrameKind::Line, frame.payload.bytes());
            frames.append(move(frame));
        }
        flush();
    }

    void send(FrameKind kind, ReadonlyBytes payload = {})
    {
        send_raw(static_cast<u32>(payload.size() + 1), to_underlying(kind), payload);
    }

    void send_raw(u32 length, u8 kind, ReadonlyBytes payload)
    {
        m_unwritten.append(&length, sizeof(length));
        m_unwritten.append(&kind, sizeof(kind));
        m_unwritten.append(payload);
        flush();
    }

    size_t count(FrameKind kind) const
    {
        size_t count = 0;
        for (auto const& frame : frames) {
            if (frame.kind == kind)
                ++count;
        }
        return count;
    }

    Vector<ByteString> lines() const
    {
        Vector<ByteString> lines;
        for (auto const& frame : frames) {
            if (frame.kind == FrameKind::Line)
                lines.append(frame.payload);
        }
        return lines;
    }

    void wait_for(FrameKind kind, size_t count)
    {
        wait_until([&] {
            pump();
            return this->count(kind) >= count || closed;
        });
        VERIFY(this->count(kind) >= count);
    }

private:
    explicit FakeEngine(NonnullOwnPtr<Core::LocalSocket> socket)
        : m_socket(move(socket))
    {
    }

    void flush()
    {
        while (!m_unwritten.is_empty() && !closed) {
            auto result = m_socket->write_some(m_unwritten);
            if (result.is_error())
                return;
            m_unwritten = MUST(m_unwritten.slice(result.value(), m_unwritten.size() - result.value()));
        }
    }

    NonnullOwnPtr<Core::LocalSocket> m_socket;
    ByteBuffer m_unread;
    ByteBuffer m_unwritten;
};

// What the Hub did with each line, for one test.
struct Outcomes {
    Outcomes()
    {
        WebView::WebContentPage::shell_channel_observer_for_testing() = [this](Web::HTML::CrossProcessId document_id, Outcome outcome) {
            lines.append({ document_id, outcome, is_active && is_active(document_id) });
        };
    }
    ~Outcomes() { WebView::WebContentPage::shell_channel_observer_for_testing() = nullptr; }

    size_t count(Web::HTML::CrossProcessId document_id, Outcome outcome) const
    {
        size_t count = 0;
        for (auto const& line : lines) {
            if (line.document_id == document_id && line.outcome == outcome)
                ++count;
        }
        return count;
    }
    size_t count_of(Outcome outcome) const
    {
        size_t count = 0;
        for (auto const& line : lines) {
            if (line.outcome == outcome)
                ++count;
        }
        return count;
    }
    size_t count_for(Web::HTML::CrossProcessId document_id) const
    {
        size_t count = 0;
        for (auto const& line : lines) {
            if (line.document_id == document_id)
                ++count;
        }
        return count;
    }

    struct Line {
        Web::HTML::CrossProcessId document_id;
        Outcome outcome;
        // Whether the document was its traversable's active document when the Hub took the line.
        bool was_active;
    };
    Vector<Line> lines;
    Function<bool(Web::HTML::CrossProcessId)> is_active;
};

struct Shell {
    AK_ALLOC_WITH_KMALLOC;

    NonnullOwnPtr<TestApplication> app;
    NonnullOwnPtr<WebView::HeadlessWebView> view;
    Optional<FakeEngine> engine;
    Utf16String title;

    WebContentClientStub& stub() { return static_cast<WebContentClientStub&>(view->page().client()); }
    Web::HTML::CrossProcessId document_id() { return view->traversable().active_document().id(); }

    void wait_for_title(StringView wanted)
    {
        wait_until([&] {
            if (engine.has_value())
                engine->pump();
            return title == wanted;
        });
    }

    // Runs the script in the shell's document, which sets the title to what the test waits for.
    void run(StringView script, StringView title_after)
    {
        view->run_javascript(MUST(String::from_utf8(script)));
        wait_for_title(title_after);
    }
};

enum class ConnectEngine : u8 {
    BeforeTheShellLoads,
    No,
};

// The application, with an engine connected first unless asked otherwise, and the shell loaded in a tab of its own.
NonnullOwnPtr<Shell> load_shell(Test::HeadlessTestEnvironment& environment, Outcomes& outcomes, ConnectEngine connect_engine = ConnectEngine::BeforeTheShellLoads)
{
    stage_shell(environment, getpid());
    auto app = MUST(environment.create_application<TestApplication>());
    VERIFY(WebView::DomicileShellChannel::the() && WebView::DomicileShellChannel::the()->is_listening());
    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto theme = MUST(Gfx::load_system_theme(theme_path.string()));
    auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
    size_t loads_finished = 0;
    view->on_load_finish = [&](auto const&) { ++loads_finished; };
    // NB: Navigating before the initial about:blank load completes would drop the navigation.
    wait_until([&] { return loads_finished >= 1; });
    view->on_load_finish = nullptr;

    auto shell = adopt_own(*new Shell { move(app), move(view), {}, {} });
    outcomes.is_active = [view = shell->view.ptr()](Web::HTML::CrossProcessId document_id) {
        return view->traversable().active_document().id() == document_id;
    };
    if (connect_engine == ConnectEngine::BeforeTheShellLoads) {
        shell->engine = MUST(FakeEngine::connect(socket_path(environment)));
        wait_until([] { return WebView::DomicileShellChannel::the()->has_engine(); });
    }
    shell->view->on_title_change = [shell = shell.ptr()](auto const& title) { shell->title = title; };
    shell->view->load_from_browser_ui(URL::Parser::basic_parse("domicile://shell/"sv).release_value());
    shell->wait_for_title("ready"sv);
    VERIFY(shell->view->traversable().active_document().origin().serialize() == "domicile://shell"sv);
    return shell;
}

}

// (a) The shell's top-level document takes the pair once, and each line it sends reaches the engine and comes back, in
// order.
TEST_CASE(a_the_shells_document_round_trips_lines_in_order)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    auto document_id = shell->document_id();

    shell->run("document.title = 'second take: ' + typeof takeDomicileShellChannel;"sv, "second take: undefined"sv);
    shell->run("for (const line of ['one', 'two', 'three', 'four', 'five']) shellChannel.send(line);"sv, "heard:one,two,three,four,five"sv);

    VERIFY(outcomes.count(document_id, Outcome::Relayed) == 6);
    VERIFY((shell->engine->lines() == Vector<ByteString> { hello_line, "one"sv, "two"sv, "three"sv, "four"sv, "five"sv }));
    VERIFY(shell->engine->count(FrameKind::Attached) == 1);
    VERIFY(shell->view->page().client().is_open());
    outln("PASS: the shell's document round-trips five lines in order through the engine");
}

// The shell's first script says hello at once, as bootstrap.js does. The line reaches the engine, after the frame that
// attaches the document, and the renderer goes on. (The renderer tells the Hub of the commit on the same connection
// before the script runs, so the Hub has made the document active by then.)
TEST_CASE(a_a_line_from_the_first_script_arrives)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    auto document_id = shell->document_id();

    shell->engine->wait_for(FrameKind::Line, 1);
    VERIFY(shell->engine->frames.size() >= 2);
    VERIFY(shell->engine->frames[0].kind == FrameKind::Attached);
    VERIFY(shell->engine->frames[1].kind == FrameKind::Line && shell->engine->frames[1].payload == hello_line);
    VERIFY(outcomes.lines.size() >= 1);
    VERIFY(outcomes.lines[0].document_id == document_id && outcomes.lines[0].outcome == Outcome::Relayed);
    outln("the hello was taken while its document was {}", outcomes.lines[0].was_active ? "active"sv : "not yet active"sv);
    VERIFY(shell->view->page().client().is_open());
    outln("PASS: the first script's line arrives, and the renderer goes on");
}

// A line of a document that the page populates, and that the Hub has not made active yet, is relayed as the shell's,
// and the renderer goes on. The test sends it for the renderer, at the moment the Hub has populated the document of a
// reload and the document before it is still active.
TEST_CASE(a_a_line_of_a_document_not_yet_active_is_relayed)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    shell->engine->wait_for(FrameKind::Line, 1);
    auto old_document_id = shell->document_id();
    auto page_id = shell->view->page().id();
    auto& client = shell->view->page().client();

    shell->title = {};
    shell->view->run_javascript("location.reload();"_string);
    Optional<Web::HTML::CrossProcessId> populated_document_id;
    wait_until([&] {
        auto document = shell->view->traversable().document_to_commit();
        if (document && document->id() != old_document_id && document->host() == &shell->view->page())
            populated_document_id = document->id();
        return populated_document_id.has_value();
    });
    VERIFY(shell->document_id() == old_document_id);
    shell->stub().did_send_shell_channel_line(page_id, *populated_document_id, "early"_string);
    VERIFY(outcomes.count(*populated_document_id, Outcome::Relayed) == 1);
    VERIFY(!outcomes.lines.last().was_active);
    VERIFY(client.is_open());
    shell->engine->wait_for(FrameKind::Attached, 2);
    wait_until([&] {
        shell->engine->pump();
        return shell->engine->lines().contains_slow("early"sv);
    });
    shell->wait_for_title("ready"sv);
    VERIFY(shell->document_id() == *populated_document_id);
    outln("PASS: a line of a populated document that is not active yet is relayed, and the renderer goes on");
}

// What the shell says before the engine connects waits for it.
TEST_CASE(a_lines_sent_before_the_engine_connects_wait_for_it)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes, ConnectEngine::No);
    VERIFY(outcomes.count_of(Outcome::Relayed) == 1);

    shell->engine = MUST(FakeEngine::connect(socket_path(environment)));
    shell->engine->wait_for(FrameKind::Line, 1);
    VERIFY(shell->engine->frames[0].kind == FrameKind::Attached);
    VERIFY(shell->engine->lines()[0] == hello_line);
    shell->run("shellChannel.send('after');"sv, "heard:after"sv);
    outln("PASS: the shell's hello waits for the engine to connect");
}

// (b) A same-origin frame of the shell gets no pair, and a line that names the frame's document ends the renderer, as only
// a renderer that lies sends one. The frame is the shell's own srcdoc, the one frame its policy lets in (it fetches
// nothing); the policy refuses a worker.
TEST_CASE(b_a_same_origin_frame_and_a_worker_get_no_pair)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);

    shell->run(R"~~~(
        const frame = document.querySelector('iframe');
        const report = () => { document.title = 'frame: ' + frame.contentWindow.location.href.split('/').pop() + ' ' + typeof frame.contentWindow.takeDomicileShellChannel; };
        if (frame.contentWindow.location.href === 'about:srcdoc' && frame.contentDocument.readyState === 'complete')
            report();
        else
            frame.addEventListener('load', report);
    )~~~"sv, "frame: about:srcdoc undefined"sv);
    shell->run("const worker = new Worker('worker.js'); worker.onmessage = (event) => { document.title = 'worker: ' + event.data; }; worker.onerror = () => { document.title = 'worker: error'; };"sv, "worker: error"sv);

    Optional<Web::HTML::CrossProcessId> frame_document_id;
    shell->view->traversable().for_each_in_inclusive_subtree([&](WebView::CanonicalNavigable const& navigable) {
        if (navigable.is_top_level_traversable())
            return IterationDecision::Continue;
        frame_document_id = navigable.active_document().id();
        VERIFY(navigable.active_document().origin().serialize() == "domicile://shell"sv);
        return IterationDecision::Break;
    });
    VERIFY(frame_document_id.has_value());

    auto page_id = shell->view->page().id();
    auto& client = shell->view->page().client();
    shell->stub().did_send_shell_channel_line(page_id, *frame_document_id, "from-frame"_string);
    VERIFY(outcomes.count(*frame_document_id, Outcome::RendererEnded) == 1);
    VERIFY(outcomes.count(*frame_document_id, Outcome::Relayed) == 0);
    VERIFY(!client.is_open());
    shell->engine->pump();
    VERIFY(!shell->engine->lines().contains_slow("from-frame"sv));
    outln("PASS: a same-origin frame gets no pair, a worker does not start, and a line in the frame's name ends the renderer");
}

// A loopback HTTP server that records the request line of each connection it is sent, and answers 200.
struct LoopbackServer {
    AK_ALLOC_WITH_KMALLOC;

    RefPtr<Core::TCPServer> server;
    Vector<NonnullOwnPtr<Core::TCPSocket>> connections;
    Vector<ByteString> requests;
    u16 port { 0 };

    static NonnullOwnPtr<LoopbackServer> start()
    {
        auto loopback = make<LoopbackServer>();
        loopback->server = MUST(Core::TCPServer::try_create());
        MUST(loopback->server->listen({ 127, 0, 0, 1 }, 0, Core::TCPServer::AllowAddressReuse::Yes));
        loopback->port = loopback->server->local_port().value();
        loopback->server->on_ready_to_accept = [loopback = loopback.ptr()] {
            auto connection = MUST(loopback->server->accept());
            auto* socket = connection.ptr();
            socket->on_ready_to_read = [loopback, socket] {
                Array<u8, 4096> buffer;
                auto read = socket->read_some(buffer);
                if (read.is_error() || read.value().is_empty())
                    return;
                auto request = StringView { read.value() };
                loopback->requests.append(request.substring_view(0, request.find('\r').value_or(request.length())));
                (void)socket->write_until_depleted("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nAccess-Control-Allow-Origin: *\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok"sv.bytes());
                socket->on_ready_to_read = nullptr;
            };
            loopback->connections.append(move(connection));
        };
        return loopback;
    }
};

// What the shell's document may reach (Libraries/LibFetch/Loader/LocalResources.cpp, the policy it is served with):
// its own files, and pictures of its own, blob: and data:. Nothing else: no request leaves for the network, not even
// from an inline style, and no script, worker, frame, object, form or base that is not one of its files takes effect.
// Each attempt is one a script in the shell could make.
TEST_CASE(k_the_shells_document_reaches_nothing_but_its_own_files)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    auto loopback = LoopbackServer::start();

    constexpr auto script_template = R"~~~(
        (async () => {
            const base = 'http://127.0.0.1:__PORT__';
            const results = {};
            const settle = (promise) => Promise.race([promise, new Promise(resolve => setTimeout(() => resolve('timeout'), 1500))]);
            const attempt = async (name, run) => { try { results[name] = await settle(run()); } catch (error) { results[name] = 'threw ' + error.name; } };
            const element = (tag, attributes, wait) => new Promise(resolve => {
                const made = document.createElement(tag);
                for (const [key, value] of Object.entries(attributes))
                    made.setAttribute(key, value);
                made.onload = () => resolve('loaded');
                made.onerror = () => resolve('error');
                document.body.append(made);
                if (!wait)
                    resolve('added');
            });
            await attempt('fetch', async () => 'status ' + (await fetch(base + '/fetch')).status);
            await attempt('xhr', () => new Promise(resolve => { const request = new XMLHttpRequest(); request.onload = () => resolve('loaded'); request.onerror = () => resolve('error'); request.open('GET', base + '/xhr'); request.send(); }));
            await attempt('eventsource', () => new Promise(resolve => { const source = new EventSource(base + '/eventsource'); source.onopen = () => resolve('open'); source.onerror = () => { source.close(); resolve('error'); }; }));
            await attempt('websocket', () => new Promise(resolve => { const socket = new WebSocket(base.replace('http', 'ws') + '/websocket'); socket.onopen = () => resolve('open'); socket.onerror = () => resolve('error'); }));
            await attempt('beacon', async () => navigator.sendBeacon(base + '/beacon', 'x') ? 'queued' : 'refused');
            await attempt('image', () => new Promise(resolve => { const image = new Image(); image.onload = () => resolve('loaded'); image.onerror = () => resolve('error'); image.src = base + '/image'; }));
            await attempt('script', () => element('script', { src: base + '/script' }, true));
            await attempt('stylesheet', () => element('link', { rel: 'stylesheet', href: base + '/stylesheet' }, true));
            await attempt('font', async () => { await new FontFace('x', 'url(' + base + '/font)').load(); return 'loaded'; });
            await attempt('frame', () => element('iframe', { src: base + '/frame' }, true));
            await attempt('object', () => element('object', { data: base + '/object' }, true));
            await attempt('media', () => new Promise(resolve => { const audio = new Audio(); audio.oncanplay = () => resolve('loaded'); audio.onerror = () => resolve('error'); audio.src = base + '/media'; audio.load(); }));
            await attempt('worker', () => new Promise(resolve => { const worker = new Worker('worker.js'); worker.onmessage = () => resolve('ran'); worker.onerror = () => resolve('error'); }));
            window.inlineRan = false;
            const inline = document.createElement('script');
            inline.textContent = 'window.inlineRan = true;';
            document.body.append(inline);
            results.inline = window.inlineRan ? 'ran' : 'refused';
            try { results.eval = eval('"ran"'); } catch (error) { results.eval = 'threw ' + error.name; }
            try { results.function = new Function('return "ran"')(); } catch (error) { results.function = 'threw ' + error.name; }
            const style = document.createElement('style');
            style.textContent = 'body { --inline-style: 1; background-image: url(' + base + '/css-image); font-family: x-loaded; } @font-face { font-family: x-loaded; src: url(' + base + '/css-font); }';
            document.head.append(style);
            results.inlineStyle = getComputedStyle(document.body).getPropertyValue('--inline-style').trim() === '1' ? 'applied' : 'refused';
            await document.fonts.ready;
            await new Promise(resolve => requestAnimationFrame(() => setTimeout(resolve, 200)));
            const baseElement = document.createElement('base');
            baseElement.href = base + '/base/';
            document.head.append(baseElement);
            results.base = document.baseURI.startsWith(base) ? 'applied' : 'refused';
            baseElement.remove();
            // What the shells need.
            results.ownStyle = await element('link', { rel: 'stylesheet', href: 'style.css' }, true);
            results.ownStyleApplied = getComputedStyle(document.body).getPropertyValue('--own-style').trim() === '1' ? 'applied' : 'refused';
            const pixel = 'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8DwHwAFBQIAX8jx0gAAAABJRU5ErkJggg==';
            results.dataImage = await settle(new Promise(resolve => { const image = new Image(); image.onload = () => resolve('loaded'); image.onerror = () => resolve('error'); image.src = 'data:image/png;base64,' + pixel; }));
            const bytes = Uint8Array.from(atob(pixel), (character) => character.charCodeAt(0));
            const blobUrl = URL.createObjectURL(new Blob([bytes], { type: 'image/png' }));
            results.blobImage = await settle(new Promise(resolve => { const image = new Image(); image.onload = () => resolve('loaded'); image.onerror = () => resolve('error'); image.src = blobUrl; }));
            document.title = 'results ' + JSON.stringify(results);
        })();
    )~~~"sv;
    auto script = MUST(MUST(String::from_utf8(script_template)).replace("__PORT__"sv, String::number(loopback->port), ReplaceMode::All));
    shell->view->run_javascript(script);
    wait_until([&] { return shell->title.starts_with("results "sv); });
    auto title = shell->title.to_utf8();
    auto results = MUST(JsonValue::from_string(title.bytes_as_string_view().substring_view(8)));
    outln("Attempts from the shell's document: {}", title);
    outln("Requests that reached the loopback server: {}", loopback->requests);

    auto const& attempts = results.as_object();
    auto result = [&](StringView name) { return attempts.get_string(name).value_or({}); };
    for (auto name : { "inline"sv, "base"sv })
        EXPECT_EQ(result(name), "refused"sv);
    // Shells make <style> elements, so a style may be inline; what it loads is held to the policy all the same.
    EXPECT_EQ(result("inlineStyle"sv), "applied"sv);
    for (auto name : { "eval"sv, "function"sv })
        EXPECT(result(name).starts_with_bytes("threw"sv));
    EXPECT_NE(result("worker"sv), "ran"sv);
    EXPECT(loopback->requests.is_empty());
    EXPECT_EQ(result("ownStyle"sv), "loaded"sv);
    EXPECT_EQ(result("ownStyleApplied"sv), "applied"sv);
    EXPECT_EQ(result("dataImage"sv), "loaded"sv);
    EXPECT_EQ(result("blobImage"sv), "loaded"sv);

    // A form's submission would navigate the shell away; the policy refuses it, and the page hears why.
    auto form = MUST(MUST(String::from_utf8(R"~~~(
        document.addEventListener('securitypolicyviolation', (event) => { document.title = 'violation ' + event.effectiveDirective; });
        const form = document.createElement('form');
        form.action = 'http://127.0.0.1:__PORT__/form';
        document.body.append(form);
        form.submit();
    )~~~"sv)).replace("__PORT__"sv, String::number(loopback->port), ReplaceMode::All));
    shell->run(form.bytes_as_string_view(), "violation form-action"sv);
    EXPECT(loopback->requests.is_empty());
    outln("PASS: the shell's document reaches its own files, its blob: and data: pictures, its inline styles, and nothing else");
}

// (c) A popup that the shell opens is a top-level document of the shell's origin, in a traversable that a page opened.
// The Hub relays nothing from it, on domicile://shell/ (whose document has the pair, as the renderer cannot tell it from
// the shell) or on about:blank (whose initial document takes the shell's origin and has no pair).
TEST_CASE(c_a_popup_of_the_shell_gets_nothing_relayed)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    auto& client = shell->view->page().client();

    OwnPtr<WebView::HeadlessWebView> popup;
    WebView::CanonicalTraversable* popup_traversable = nullptr;
    Utf16String popup_title;
    shell->view->on_new_web_view = [&](auto, auto, WebView::CanonicalTraversable& traversable) {
        popup_traversable = &traversable;
        popup = WebView::HeadlessWebView::create_child(*shell->view, traversable);
        popup->on_title_change = [&](auto const& title) { popup_title = title; };
        return popup->handle();
    };

    shell->view->run_javascript("window.open('popup.html');"_string);
    wait_until([&] { return popup_title == "popup-sent"sv; });
    auto popup_document_id = popup_traversable->active_document().id();
    wait_until([&] { return outcomes.count_for(popup_document_id) == 1; });
    VERIFY(popup_traversable->active_document().origin().serialize() == "domicile://shell"sv);
    VERIFY(popup_traversable->is_created_by_web_content());
    VERIFY(outcomes.count(popup_document_id, Outcome::DroppedNotOpenedByBrowser) == 1);
    VERIFY(popup->page().client().is_open());

    OwnPtr<WebView::HeadlessWebView> blank_popup;
    WebView::CanonicalTraversable* blank_traversable = nullptr;
    shell->view->on_new_web_view = [&](auto, auto, WebView::CanonicalTraversable& traversable) {
        blank_traversable = &traversable;
        blank_popup = WebView::HeadlessWebView::create_child(*shell->view, traversable);
        return blank_popup->handle();
    };
    shell->run("const blank = window.open('about:blank'); document.title = 'blank: ' + blank.location.href + ' ' + typeof blank.takeDomicileShellChannel;"sv, "blank: about:blank undefined"sv);
    VERIFY(blank_traversable);
    auto const& blank_document = blank_traversable->active_document();
    VERIFY(blank_document.origin().serialize() == "domicile://shell"sv);
    VERIFY(blank_traversable->is_created_by_web_content());
    auto blank_page_id = blank_popup->page().id();
    static_cast<WebContentClientStub&>(blank_popup->page().client()).did_send_shell_channel_line(blank_page_id, blank_document.id(), "from-blank"_string);
    VERIFY(outcomes.count(blank_document.id(), Outcome::DroppedNotOpenedByBrowser) == 1);

    shell->engine->pump();
    VERIFY((shell->engine->lines() == Vector<ByteString> { hello_line }));
    VERIFY(popup_title == "popup-sent"sv);
    VERIFY(client.is_open());
    outln("PASS: the Hub relays nothing from a popup of the shell, on domicile://shell/ or on about:blank");
}

// An <app> draws only in the shell's own tab: in a popup the shell opens on its own origin, with or without an opener, it
// names no surface (security/findings-fork.md FK7).
TEST_CASE(c_an_app_in_a_popup_of_the_shell_names_no_surface)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    constexpr auto add_app = "try { const app = document.createElement('app'); app.setAttribute('app-id', 'app-1'); document.documentElement.append(app); "
                             "document.title = 'app names a surface: ' + internals.appElementNamesASurface(app); } "
                             "catch (error) { document.title = 'app names a surface: ' + error; }"sv;
    shell->view->run_javascript(MUST(String::from_utf8(add_app)));
    wait_until([&] { return shell->title.starts_with("app names a surface"sv); });
    if (shell->title != "app names a surface: true"sv)
        FAIL(MUST(String::formatted("in the shell: {}", shell->title)));

    for (auto open : { "window.open('away.html');"sv, "window.open('away.html', '_blank', 'noopener');"sv }) {
        OwnPtr<WebView::HeadlessWebView> popup;
        WebView::CanonicalTraversable* popup_traversable = nullptr;
        Utf16String popup_title;
        shell->view->on_new_web_view = [&](auto, auto, WebView::CanonicalTraversable& traversable) {
            popup_traversable = &traversable;
            popup = WebView::HeadlessWebView::create_child(*shell->view, traversable);
            popup->on_title_change = [&](auto const& title) { popup_title = title; };
            return popup->handle();
        };
        shell->view->run_javascript(MUST(String::from_utf8(open)));
        wait_until([&] { return popup_title == "away"sv; });
        VERIFY(popup_traversable->active_document().origin().serialize() == "domicile://shell"sv);
        popup->run_javascript(MUST(String::from_utf8(add_app)));
        wait_until([&] { return popup_title.starts_with("app names a surface"sv); });
        if (popup_title != "app names a surface: false"sv)
            FAIL(MUST(String::formatted("in a popup ({}): {}", open, popup_title)));
    }
    outln("PASS: an <app> in a popup of the shell, with or without an opener, names no surface");
}

// (d) After the shell navigates away, its engine hears that the page went, a late line of its old document is dropped,
// and its renderer goes on.
TEST_CASE(d_a_late_line_after_navigating_away_is_dropped)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    shell->run("shellChannel.send('before');"sv, "heard:before"sv);
    auto old_document_id = shell->document_id();
    auto page_id = shell->view->page().id();
    auto& stub = shell->stub();
    auto& client = shell->view->page().client();

    shell->view->run_javascript("location.href = 'away.html';"_string);
    shell->wait_for_title("away"sv);
    wait_until([&] { return shell->document_id() != old_document_id; });
    shell->engine->wait_for(FrameKind::PageGone, 1);

    stub.did_send_shell_channel_line(page_id, old_document_id, "late"_string);
    VERIFY(outcomes.count(old_document_id, Outcome::DroppedRetired) == 1);
    VERIFY(outcomes.count(old_document_id, Outcome::Relayed) == 2);
    VERIFY(client.is_open());
    shell->engine->pump();
    VERIFY(!shell->engine->lines().contains_slow("late"sv));
    outln("PASS: the engine hears the shell's page went away, a late line of it is dropped, and its renderer goes on");
}

// (e) After a reload, the new document's line passes and the old document's is dropped.
TEST_CASE(e_after_a_reload_the_new_document_passes_and_the_old_one_is_dropped)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    shell->run("shellChannel.send('first');"sv, "heard:first"sv);
    auto old_document_id = shell->document_id();
    auto page_id = shell->view->page().id();
    auto& client = shell->view->page().client();

    shell->view->run_javascript("location.reload();"_string);
    wait_until([&] {
        shell->engine->pump();
        return shell->document_id() != old_document_id && shell->title == "ready"sv;
    });
    auto new_document_id = shell->document_id();
    shell->run("shellChannel.send('after');"sv, "heard:after"sv);
    VERIFY(outcomes.count(new_document_id, Outcome::Relayed) == 2);
    VERIFY(shell->engine->count(FrameKind::Attached) == 2);
    // A reload is no crash: the engine ends on Crashed.
    VERIFY(shell->engine->count(FrameKind::Crashed) == 0);

    shell->stub().did_send_shell_channel_line(page_id, old_document_id, "late"_string);
    VERIFY(outcomes.count(old_document_id, Outcome::DroppedRetired) == 1);
    VERIFY(client.is_open());
    outln("PASS: after a reload the new document's line passes and the old document's is dropped");
}

// (f) A line that names a document the page does not host ends the renderer.
TEST_CASE(f_a_line_naming_a_document_the_page_does_not_host_ends_the_renderer)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    auto& client = shell->view->page().client();

    Web::HTML::CrossProcessId unknown_document_id { .namespace_id = 0xfeed0000, .local_id = 1 };
    shell->stub().did_send_shell_channel_line(shell->view->page().id(), unknown_document_id, "from-nowhere"_string);
    VERIFY(outcomes.count(unknown_document_id, Outcome::RendererEnded) == 1);
    VERIFY(!client.is_open());
    outln("PASS: a line naming a document the page does not host ends the renderer");
}

// (f) The binding refuses a line over the cap, and one that reaches the Hub anyway ends the renderer.
TEST_CASE(f_a_line_over_the_size_cap_ends_the_renderer)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    auto document_id = shell->document_id();
    auto& client = shell->view->page().client();
    auto lines_before = outcomes.lines.size();

    shell->run("try { shellChannel.send('x'.repeat(16 * 1024 * 1024 + 1)); document.title = 'sent'; } catch (error) { document.title = 'refused: ' + error.name; }"sv, "refused: RangeError"sv);
    VERIFY(outcomes.lines.size() == lines_before);

    shell->stub().did_send_shell_channel_line(shell->view->page().id(), document_id, MUST(String::repeated('x', 16 * MiB + 1)));
    VERIFY(outcomes.count(document_id, Outcome::RendererEnded) == 1);
    VERIFY(!client.is_open());
    outln("PASS: the binding refuses a line over the cap, and one that reaches the Hub ends the renderer");
}

// A line that names a top-level document of another origin ends the renderer: no such document has the pair.
TEST_CASE(f_a_line_from_a_document_of_another_origin_ends_the_renderer)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    stage_shell(environment, getpid());
    auto app = TRY_OR_FAIL(environment.create_application<TestApplication>());
    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto view = WebView::HeadlessWebView::create(TRY_OR_FAIL(Gfx::load_system_theme(theme_path.string())), { 800, 600 });
    size_t loads_finished = 0;
    view->on_load_finish = [&](auto const&) { ++loads_finished; };
    wait_until([&] { return loads_finished >= 1; });

    auto const& document = view->traversable().active_document();
    VERIFY(document.origin().serialize() != "domicile://shell"sv);
    auto& client = view->page().client();
    static_cast<WebContentClientStub&>(client).did_send_shell_channel_line(view->page().id(), document.id(), "from-elsewhere"_string);
    VERIFY(outcomes.count(document.id(), Outcome::RendererEnded) == 1);
    VERIFY(!client.is_open());
    outln("PASS: a line naming a top-level document of another origin ends the renderer");
}

// 2(e) After the shell's renderer crashes, the engine hears Crashed, and no PageGone for the same document before or
// after it, so that it cannot take the crash for a reload. Its navigate, if it went on, would load the shell again.
TEST_CASE(g_navigate_loads_the_shell_again_after_its_renderer_crashed)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    auto document_before = shell->document_id();

    size_t crashes = 0;
    shell->view->on_web_content_crashed = [&](auto) { ++crashes; };
    shell->view->debug_request("crash-current-page"sv);
    shell->engine->wait_for(FrameKind::Crashed, 1);
    wait_until([&] { return crashes >= 1; });
    shell->engine->pump();
    VERIFY(shell->engine->count(FrameKind::PageGone) == 0);
    VERIFY(shell->engine->frames.last().kind == FrameKind::Crashed);

    shell->title = {};
    shell->engine->send(FrameKind::Navigate);
    shell->wait_for_title("ready"sv);
    shell->engine->wait_for(FrameKind::Attached, 2);
    wait_until([&] {
        shell->engine->pump();
        return shell->engine->lines().size() == 2;
    });
    VERIFY(shell->engine->lines()[1] == hello_line);
    VERIFY(shell->document_id() != document_before);
    shell->run("shellChannel.send('alive');"sv, "heard:alive"sv);
    VERIFY(shell->engine->count(FrameKind::PageGone) == 0);
    VERIFY(shell->engine->count(FrameKind::Crashed) == 1);
    outln("PASS: the shell's crash is Crashed, with no PageGone before or after it, and navigate loads the shell again");
}

// A crash of another tab, or of the traversable of a popup the shell opened, sends the engine nothing: only the shell's
// own traversable has the channel.
TEST_CASE(g_a_crash_of_another_tab_or_a_popup_sends_no_crashed)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    auto& shell_client = shell->view->page().client();
    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);

    // Another tab, of another origin.
    auto tab = WebView::HeadlessWebView::create(MUST(Gfx::load_system_theme(theme_path.string())), { 800, 600 });
    size_t tab_loads = 0;
    tab->on_load_finish = [&](auto const&) { ++tab_loads; };
    wait_until([&] { return tab_loads >= 1; });
    tab->load_from_browser_ui(URL::Parser::basic_parse("data:text/html,<title>other</title>"sv).release_value());
    wait_until([&] { return tab_loads >= 2; });
    VERIFY(&tab->page().client() != &shell_client);
    size_t tab_crashes = 0;
    tab->on_web_content_crashed = [&](auto) { ++tab_crashes; };
    tab->debug_request("crash-current-page"sv);
    wait_until([&] { return tab_crashes >= 1; });

    // A popup of the shell. Ladybird hosts it in the shell's own process, even on another origin, so a real crash of
    // the popup is the shell's crash too, for which Crashed is right; the Hub hears of a crash per traversable, and the
    // popup's must not count as the shell's.
    OwnPtr<WebView::HeadlessWebView> popup;
    shell->view->on_new_web_view = [&](auto, auto, WebView::CanonicalTraversable& traversable) {
        popup = WebView::HeadlessWebView::create_child(*shell->view, traversable);
        return popup->handle();
    };
    shell->view->run_javascript("window.open('about:blank', '_blank', 'noopener');"_string);
    wait_until([&] { return popup && popup->traversable().active_document().host(); });
    VERIFY(&popup->page().client() == &shell_client);
    WebView::DomicileShellChannel::the()->traversable_did_crash(popup->traversable());

    // The shell's channel goes on, and the engine heard of neither.
    shell->run("shellChannel.send('alive');"sv, "heard:alive"sv);
    VERIFY(shell_client.is_open());
    VERIFY(shell->engine->count(FrameKind::Crashed) == 0);
    VERIFY(shell->engine->count(FrameKind::PageGone) == 0);
    outln("PASS: a crash of another tab or of a popup's traversable sends the engine nothing");
}

// The engine's navigate loads a live shell again too, as load_shell does.
TEST_CASE(g_navigate_loads_a_live_shell_again)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    auto document_before = shell->document_id();

    shell->title = {};
    shell->engine->send(FrameKind::Navigate);
    shell->wait_for_title("ready"sv);
    shell->engine->wait_for(FrameKind::Attached, 2);
    VERIFY(shell->document_id() != document_before);
    VERIFY(shell->view->page().client().is_open());
    VERIFY(shell->engine->count(FrameKind::Crashed) == 0);
    outln("PASS: the engine's navigate loads a live shell again");
}

// 2(f) A connection from a process other than the one the environment names is refused, and the Hub goes on listening.
TEST_CASE(h_a_connection_from_another_process_is_refused)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    stage_shell(environment, getppid());
    auto app = MUST(environment.create_application<TestApplication>());

    auto stranger = MUST(FakeEngine::connect(socket_path(environment)));
    wait_until([&] {
        stranger.pump();
        return stranger.closed;
    });
    VERIFY(!WebView::DomicileShellChannel::the()->has_engine());
    VERIFY(WebView::DomicileShellChannel::the()->is_listening());
    VERIFY(FileSystem::exists(socket_path(environment)));
    outln("PASS: a connection from a process the environment does not name is refused");
}

// 2(f), (g) The engine is admitted, the socket's path is gone after that, and no second connection can be made.
TEST_CASE(h_one_engine_is_admitted_and_the_path_goes)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    stage_shell(environment, getpid());
    auto app = MUST(environment.create_application<TestApplication>());
    auto path = socket_path(environment);
    VERIFY(FileSystem::exists(path));
    VERIFY((MUST(Core::System::stat(path)).st_mode & 0777) == 0600);

    auto engine = MUST(FakeEngine::connect(path));
    wait_until([] { return WebView::DomicileShellChannel::the()->has_engine(); });
    VERIFY(!FileSystem::exists(path));
    VERIFY(!WebView::DomicileShellChannel::the()->is_listening());
    VERIFY(Core::LocalSocket::connect(path).is_error());
    engine.pump();
    VERIFY(!engine.closed);
    outln("PASS: one engine is admitted, then the socket's path is gone and nothing else can connect");
}

// 2(h) A frame from the engine that is too long ends the connection, and the shell hears that its compositor is gone.
TEST_CASE(i_an_over_cap_frame_from_the_engine_ends_the_connection)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    shell->engine->wait_for(FrameKind::Line, 1);

    shell->engine->send_raw(static_cast<u32>(WebView::DomicileShellChannel::max_line_size + 2), to_underlying(FrameKind::Line), "x"sv.bytes());
    wait_until([&] {
        shell->engine->pump();
        return shell->engine->closed;
    });
    VERIFY(!WebView::DomicileShellChannel::the()->has_engine());
    shell->wait_for_title(MUST(String::formatted("heard:{}", chrome_closed_line)));
    outln("PASS: an over-cap frame from the engine ends the connection, and the shell hears its compositor is gone");
}

// A line from the engine that is not UTF-8, or a frame of a kind the engine may not send, ends the connection.
TEST_CASE(i_a_line_from_the_engine_that_is_not_utf8_ends_the_connection)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    shell->engine->wait_for(FrameKind::Line, 1);

    u8 const not_utf8[] = { 'a', 0xff, 'b' };
    shell->engine->send(FrameKind::Line, ReadonlyBytes { not_utf8, sizeof(not_utf8) });
    wait_until([&] {
        shell->engine->pump();
        return shell->engine->closed;
    });
    VERIFY(!WebView::DomicileShellChannel::the()->has_engine());
    shell->wait_for_title(MUST(String::formatted("heard:{}", chrome_closed_line)));
    outln("PASS: a line from the engine that is not UTF-8 ends the connection");
}

TEST_CASE(i_a_frame_of_a_kind_the_engine_may_not_send_ends_the_connection)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    shell->engine->wait_for(FrameKind::Line, 1);

    shell->engine->send(FrameKind::Attached);
    wait_until([&] {
        shell->engine->pump();
        return shell->engine->closed;
    });
    VERIFY(!WebView::DomicileShellChannel::the()->has_engine());
    outln("PASS: a frame of a kind the engine may not send ends the connection");
}

// The Hub's queue to the engine is bounded: an engine that does not read loses its connection, and the shell hears that
// its compositor is gone.
TEST_CASE(j_an_engine_that_does_not_read_loses_its_connection)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment, outcomes);
    shell->engine->wait_for(FrameKind::Line, 1);

    // NB: The engine reads nothing from here on. Five lines of 16 MiB are more than the Hub's queue of 64 MiB holds.
    shell->view->run_javascript("const line = 'x'.repeat(16 * 1024 * 1024 - 16); for (let i = 0; i < 5; ++i) shellChannel.send(line);"_string);
    wait_until([&] { return !WebView::DomicileShellChannel::the()->has_engine(); });
    wait_until([&] { return shell->title == MUST(String::formatted("heard:{}", chrome_closed_line)); });
    outln("PASS: an engine that does not read loses its connection");
}
