/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include "PageServer.h"
#include <AK/LexicalPath.h>
#include <LibCore/EventLoop.h>
#include <LibCore/File.h>
#include <LibGfx/ShareableBitmap.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibWebView/Application.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/ProcessManager.h>
#include <LibWebView/Utilities.h>

#if defined(AK_OS_MACOS)
#    include <libproc.h>
#else
#    include <LibCore/DirIterator.h>
#endif

static size_t descriptor_count_of_compositor()
{
    Optional<pid_t> compositor_pid;
    WebView::Application::process_manager().for_each_process([&](WebView::Process& process) {
        if (process.type() == WebView::ProcessType::Compositor)
            compositor_pid = process.pid();
    });
    VERIFY(compositor_pid.has_value());

#if defined(AK_OS_MACOS)
    auto size = proc_pidinfo(*compositor_pid, PROC_PIDLISTFDS, 0, nullptr, 0);
    VERIFY(size > 0);
    Vector<proc_fdinfo> descriptors;
    // NB: Room for a few more, as the Compositor may open some between the two calls.
    descriptors.resize(size / sizeof(proc_fdinfo) + 16);
    size = proc_pidinfo(*compositor_pid, PROC_PIDLISTFDS, 0, descriptors.data(), descriptors.size() * sizeof(proc_fdinfo));
    VERIFY(size > 0);
    return size / sizeof(proc_fdinfo);
#else
    size_t count = 0;
    Core::DirIterator descriptors { ByteString::formatted("/proc/{}/fd", *compositor_pid), Core::DirIterator::SkipDots };
    VERIFY(!descriptors.has_error());
    while (descriptors.has_next()) {
        (void)descriptors.next_path();
        ++count;
    }
    return count;
#endif
}

static constexpr auto page_with_web_font = R"html(<!DOCTYPE html>
<style>
    @font-face { font-family: "Web Font"; src: url("/font.ttf"); }
    body { font-family: "Web Font"; }
</style>
<p>The font of this text is fetched again with each load.</p>
<script>
    document.fonts.ready.then(() => requestAnimationFrame(() => requestAnimationFrame(() => { document.title = "ready"; })));
</script>
)html"sv;

// The font data of a web font reaches the Compositor in shared memory, which takes a descriptor there. Once the page
// that loaded the font is gone and collected, the Compositor lets go of the font data, however often the page is
// reloaded.
TEST_CASE(reloading_a_page_leaves_no_web_font_data_in_the_compositor)
{
    Test::HeadlessTestEnvironment environment { "TestCompositorWebFonts"sv };
    auto app = TRY_OR_FAIL(environment.create_application());

    auto font_path = LexicalPath::join(WebView::s_ladybird_resource_root, "fonts"sv, "SerenitySans-Regular.ttf"sv);
    auto font = TRY_OR_FAIL(TRY_OR_FAIL(Core::File::open(font_path.string(), Core::File::OpenMode::Read))->read_until_eof());
    // NB: The server asks for the font not to be stored, so that each load makes a typeface of its own.
    Test::PageServer server([&](StringView path) -> Test::PageResponse {
        if (path == "/font.ttf"sv)
            return { .content_type = "font/ttf"sv, .body = StringView { font.bytes() } };
        return { .body = page_with_web_font };
    });

    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(theme_path.string()));
    auto view = WebView::HeadlessWebView::create(theme, { 400, 300 });
    auto& loop = Core::EventLoop::current();

    bool ready = false;
    bool collected = false;
    view->on_title_change = [&](auto const& title) {
        if (title == "ready"sv)
            ready = true;
        else if (title == "collected"sv)
            collected = true;
    };

    // Collects the pages that are gone, then paints the page through the Compositor, which by then has heard from the
    // renderer of every typeface that went with them.
    auto collect_garbage_and_paint = [&] {
        collected = false;
        view->run_javascript("internals.gcAsync().then(() => { document.title = 'collected'; })"_string);
        loop.spin_until([&] { return collected; });

        bool painted = false;
        auto request = app->request_screenshot(view->page(), [&](auto screenshot) {
            VERIFY(screenshot.has_value());
            painted = true;
        });
        view->page().async_take_document_screenshot(request, true);
        loop.spin_until([&] { return painted; });
    };

    auto reload = [&] {
        ready = false;
        view->reload();
        loop.spin_until([&] { return ready; });
        collect_garbage_and_paint();
    };

    view->load_from_browser_ui(server.url("127.0.0.1"sv, "/"sv));
    loop.spin_until([&] { return ready; });
    collect_garbage_and_paint();
    reload();
    auto descriptor_count = descriptor_count_of_compositor();

    static constexpr size_t reload_count = 10;
    for (size_t i = 0; i < reload_count; ++i)
        reload();
    EXPECT_EQ(descriptor_count_of_compositor(), descriptor_count);
}
