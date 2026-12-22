/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include <AK/LexicalPath.h>
#include <LibCore/Directory.h>
#include <LibCore/Environment.h>
#include <LibCore/File.h>
#include <LibFileSystem/FileSystem.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebView/Application.h>
#include <LibWebView/CanonicalDocument.h>
#include <LibWebView/CanonicalTraversable.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Utilities.h>
#include <LibWebView/WebContentClient.h>
#include <LibWebView/WebContentPage.h>

// Spike (Domicile): the Domicile shell's channel to the Hub. Only the shell's own document gets the native pair, and
// the Hub relays a line only from a document that it finds, in its own record of the page, to be the active (or
// populated) document of a top-level traversable of the domicile://shell origin that the browser opened. For now the
// Hub echoes each line it relays. See LibWeb/HTML/DomicileShellChannel.h and WebContentPage::did_send_shell_channel_line().

using Outcome = WebView::WebContentPage::ShellChannelOutcome;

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
// "script-src 'self'".
constexpr StringView shell_script = R"~~~("use strict";
const channel = typeof takeDomicileShellChannel === "function" ? takeDomicileShellChannel() : null;
const heard = [];
if (channel)
    channel.setHandler((line) => { heard.push(line); document.title = "heard:" + heard.join(","); });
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

void write_file(ByteString const& directory, StringView name, StringView contents)
{
    auto file = MUST(Core::File::open(LexicalPath::join(directory, name).string(), Core::File::OpenMode::Write));
    MUST(file->write_until_depleted(contents));
}

// Writes the shell's files and serves them as domicile://shell/, for this process and the helpers it starts.
void stage_shell(Test::HeadlessTestEnvironment const& environment)
{
    auto root = LexicalPath::join(MUST(FileSystem::real_path(environment.directory())), "shell"sv).string();
    MUST(Core::Directory::create(root, Core::Directory::CreateDirectories::Yes));
    write_file(root, "index.html"sv, "<!DOCTYPE html><title>loading</title><iframe src=\"frame.html\"></iframe><script src=\"shell.js\"></script>"sv);
    write_file(root, "shell.js"sv, shell_script);
    write_file(root, "frame.html"sv, "<!DOCTYPE html><title>frame</title>"sv);
    write_file(root, "worker.js"sv, "postMessage(typeof WorkerGlobalScope + \":\" + typeof takeDomicileShellChannel);"sv);
    write_file(root, "popup.html"sv, "<!DOCTYPE html><title>popup</title><script src=\"popup.js\"></script>"sv);
    write_file(root, "popup.js"sv, popup_script);
    write_file(root, "away.html"sv, "<!DOCTYPE html><title>away</title>"sv);
    MUST(Core::Environment::set("LADYBIRD_DOMICILE_ROOT"sv, root, Core::Environment::Overwrite::Yes));
}

// What the Hub did with each line, for one test.
struct Outcomes {
    Outcomes()
    {
        WebView::WebContentPage::shell_channel_observer_for_testing() = [this](Web::HTML::CrossProcessId document_id, Outcome outcome) {
            lines.append({ document_id, outcome });
        };
    }
    ~Outcomes() { WebView::WebContentPage::shell_channel_observer_for_testing() = nullptr; }

    size_t count(Web::HTML::CrossProcessId document_id, Outcome outcome) const
    {
        size_t count = 0;
        for (auto const& [id, line_outcome] : lines) {
            if (id == document_id && line_outcome == outcome)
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
    };
    Vector<Line> lines;
};

struct Shell {
    AK_ALLOC_WITH_KMALLOC;

    NonnullOwnPtr<TestApplication> app;
    NonnullOwnPtr<WebView::HeadlessWebView> view;
    Utf16String title;

    WebContentClientStub& stub() { return static_cast<WebContentClientStub&>(view->page().client()); }
    Web::HTML::CrossProcessId document_id() { return view->traversable().active_document().id(); }

    void wait_for_title(StringView wanted)
    {
        Core::EventLoop::current().spin_until([&] { return title == wanted; });
    }

    // Runs the script in the shell's document, which sets the title to what the test waits for.
    void run(StringView script, StringView title_after)
    {
        view->run_javascript(MUST(String::from_utf8(script)));
        wait_for_title(title_after);
    }
};

NonnullOwnPtr<Shell> load_shell(Test::HeadlessTestEnvironment& environment)
{
    stage_shell(environment);
    auto app = MUST(environment.create_application<TestApplication>());
    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto theme = MUST(Gfx::load_system_theme(theme_path.string()));
    auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
    size_t loads_finished = 0;
    view->on_load_finish = [&](auto const&) { ++loads_finished; };
    // NB: Navigating before the initial about:blank load completes would drop the navigation.
    Core::EventLoop::current().spin_until([&] { return loads_finished >= 1; });
    view->on_load_finish = nullptr;

    auto shell = adopt_own(*new Shell { move(app), move(view), {} });
    shell->view->on_title_change = [shell = shell.ptr()](auto const& title) { shell->title = title; };
    shell->view->load_from_browser_ui(URL::Parser::basic_parse("domicile://shell/"sv).release_value());
    shell->wait_for_title("ready"sv);
    VERIFY(shell->view->traversable().active_document().origin().serialize() == "domicile://shell"sv);
    return shell;
}

template<typename Predicate>
void wait_until(Predicate predicate)
{
    Core::EventLoop::current().spin_until(move(predicate));
}

}

// (a) The shell's top-level document takes the pair once, and each line it sends comes back, in order.
TEST_CASE(a_the_shells_document_round_trips_lines_in_order)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment);
    auto document_id = shell->document_id();

    shell->run("document.title = 'second take: ' + typeof takeDomicileShellChannel;"sv, "second take: undefined"sv);
    shell->run("for (const line of ['one', 'two', 'three', 'four', 'five']) shellChannel.send(line);"sv, "heard:one,two,three,four,five"sv);

    VERIFY(outcomes.lines.size() == 5);
    VERIFY(outcomes.count(document_id, Outcome::Relayed) == 5);
    VERIFY(shell->view->page().client().is_open());
    outln("PASS: the shell's document round-trips five lines in order");
}

// (b) A same-origin frame of the shell and a worker of the shell get no pair, and a line that names the frame's document
// ends the renderer, as only a renderer that lies sends one.
TEST_CASE(b_a_same_origin_frame_and_a_worker_get_no_pair)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment);

    shell->run("document.title = 'frame: ' + document.querySelector('iframe').contentWindow.location.href.split('/').pop() + ' ' + typeof document.querySelector('iframe').contentWindow.takeDomicileShellChannel;"sv, "frame: frame.html undefined"sv);
    shell->run("const worker = new Worker('worker.js'); worker.onmessage = (event) => { document.title = 'worker: ' + event.data; }; worker.onerror = () => { document.title = 'worker: error'; };"sv, "worker: function:undefined"sv);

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
    VERIFY(outcomes.count_of(Outcome::Relayed) == 0);
    VERIFY(!client.is_open());
    outln("PASS: a same-origin frame and a worker get no pair, and a line in the frame's name ends the renderer");
}

// (c) A popup that the shell opens is a top-level document of the shell's origin, in a traversable that a page opened.
// The Hub relays nothing from it, on domicile://shell/ (whose document has the pair, as the renderer cannot tell it from
// the shell) or on about:blank (whose initial document takes the shell's origin and has no pair).
TEST_CASE(c_a_popup_of_the_shell_gets_nothing_relayed)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment);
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

    VERIFY(outcomes.count_of(Outcome::Relayed) == 0);
    VERIFY(popup_title == "popup-sent"sv);
    VERIFY(client.is_open());
    outln("PASS: the Hub relays nothing from a popup of the shell, on domicile://shell/ or on about:blank");
}

// (d) After the shell navigates away, a late line of its old document is dropped, and its renderer goes on.
TEST_CASE(d_a_late_line_after_navigating_away_is_dropped)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment);
    shell->run("shellChannel.send('before');"sv, "heard:before"sv);
    auto old_document_id = shell->document_id();
    auto page_id = shell->view->page().id();
    auto& stub = shell->stub();
    auto& client = shell->view->page().client();

    shell->view->run_javascript("location.href = 'away.html';"_string);
    shell->wait_for_title("away"sv);
    wait_until([&] { return shell->document_id() != old_document_id; });

    stub.did_send_shell_channel_line(page_id, old_document_id, "late"_string);
    VERIFY(outcomes.count(old_document_id, Outcome::DroppedRetired) == 1);
    VERIFY(outcomes.count(old_document_id, Outcome::Relayed) == 1);
    VERIFY(client.is_open());
    outln("PASS: a late line of the shell's document after it navigated away is dropped, and its renderer goes on");
}

// (e) After a reload, the new document's line passes and the old document's is dropped.
TEST_CASE(e_after_a_reload_the_new_document_passes_and_the_old_one_is_dropped)
{
    Test::HeadlessTestEnvironment environment { "TestDomicileShellChannel"sv };
    Outcomes outcomes;
    auto shell = load_shell(environment);
    shell->run("shellChannel.send('first');"sv, "heard:first"sv);
    auto old_document_id = shell->document_id();
    auto page_id = shell->view->page().id();
    auto& client = shell->view->page().client();

    shell->view->run_javascript("location.reload();"_string);
    wait_until([&] { return shell->document_id() != old_document_id && shell->title == "ready"sv; });
    auto new_document_id = shell->document_id();
    shell->run("shellChannel.send('after');"sv, "heard:after"sv);
    VERIFY(outcomes.count(new_document_id, Outcome::Relayed) == 1);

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
    auto shell = load_shell(environment);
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
    auto shell = load_shell(environment);
    auto document_id = shell->document_id();
    auto& client = shell->view->page().client();

    shell->run("try { shellChannel.send('x'.repeat(16 * 1024 * 1024 + 1)); document.title = 'sent'; } catch (error) { document.title = 'refused: ' + error.name; }"sv, "refused: RangeError"sv);
    VERIFY(outcomes.lines.is_empty());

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
    stage_shell(environment);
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
