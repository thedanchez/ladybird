/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/HashMap.h>
#include <AK/NeverDestroyed.h>
#include <LibGC/Weak.h>
#include <LibWeb/DOM/Document.h>
#include <LibWeb/HTML/DomicileShellChannel.h>
#include <LibWeb/HTML/Scripting/ClassicScript.h>
#include <LibWeb/HTML/Scripting/Environments.h>
#include <LibWeb/HTML/Scripting/TemporaryExecutionContext.h>
#include <LibWeb/HTML/Window.h>
#include <LibWeb/Page/Page.h>
#include <LibWeb/WebIDL/CallbackType.h>

namespace Web::HTML {

// The channel of one document: the handler that its script gave, until the document goes away.
class DomicileShellChannel final : public GC::Cell {
    GC_CELL(DomicileShellChannel, GC::Cell);
    GC_DECLARE_ALLOCATOR(DomicileShellChannel);

public:
    enum class SendResult : u8 {
        Sent = 0,
        TooLong = 1,
        Closed = 2,
    };

    explicit DomicileShellChannel(DOM::Document& document)
        : m_document(document)
    {
    }

    SendResult send(String line)
    {
        if (m_is_closed)
            return SendResult::Closed;
        if (line.bytes().size() > max_domicile_shell_channel_line_size)
            return SendResult::TooLong;
        m_document->page().client().page_did_send_domicile_shell_channel_line(m_document->id(), move(line));
        return SendResult::Sent;
    }

    void set_handler(GC::Ref<WebIDL::CallbackType> handler)
    {
        if (!m_is_closed)
            m_handler = handler;
    }

    void deliver(String const& line);

    void close()
    {
        m_is_closed = true;
        m_handler = nullptr;
    }

private:
    virtual void visit_edges(Visitor& visitor) override
    {
        Base::visit_edges(visitor);
        visitor.visit(m_document);
        visitor.visit(m_handler);
    }

    GC::Ref<DOM::Document> m_document;
    GC::Ptr<WebIDL::CallbackType> m_handler;
    bool m_is_closed { false };
};

GC_DEFINE_ALLOCATOR(DomicileShellChannel);

extern "C" {
// Defined in Bindings/Rust/src/html/domicile_shell_channel.rs.
void domicile_shell_channel_run_surface_script(ClassicScript&, DomicileShellChannel&);
void domicile_shell_channel_call_handler(WebIDL::CallbackType&, FlatPtr line);

// Called by Bindings/Rust/src/html/domicile_shell_channel.rs.
u8 domicile_shell_channel_send(DomicileShellChannel&, FlatPtr line);
void domicile_shell_channel_set_handler(DomicileShellChannel&, WebIDL::CallbackType&);
}

u8 domicile_shell_channel_send(DomicileShellChannel& channel, FlatPtr line)
{
    return to_underlying(channel.send(Utf16String::adopt_raw(line).to_utf8()));
}

void domicile_shell_channel_set_handler(DomicileShellChannel& channel, WebIDL::CallbackType& handler)
{
    channel.set_handler(handler);
}

void DomicileShellChannel::deliver(String const& line)
{
    if (m_handler)
        domicile_shell_channel_call_handler(*m_handler, Utf16String::from_utf8(line).into_raw());
}

// The channel of each document that has one. The document keeps its channel alive.
static HashMap<CrossProcessId, GC::Weak<DomicileShellChannel>>& channels()
{
    static NeverDestroyed<HashMap<CrossProcessId, GC::Weak<DomicileShellChannel>>> channels;
    return *channels;
}

// The surface script: it keeps the native pair to itself until the first script takes it.
static constexpr StringView surface_script_source = R"~~~((function (send, setHandler, global) {
    let taken = false;
    Object.defineProperty(global, "takeDomicileShellChannel", {
        configurable: true,
        value: function takeDomicileShellChannel() {
            delete global.takeDomicileShellChannel;
            if (taken)
                return null;
            taken = true;
            return Object.freeze({ send, setHandler });
        },
    });
}))~~~"sv;

void domicile_shell_document_was_created(DOM::Document& document, bool is_top_level)
{
    // NB: The rule of app_element_may_draw_in(). The document has no navigable yet, so the caller says whether the one
    //     it is made for is the top-level traversable.
    if (!is_top_level || document.origin().serialize() != "domicile://shell"sv)
        return;
    auto window = document.window();
    if (!window || &window->associated_document() != &document)
        return;

    auto channel = document.heap().allocate<DomicileShellChannel>(document);
    document.web_extension_contexts().append(channel);
    channels().set(document.id(), channel);

    auto& settings = document.relevant_settings_object();
    TemporaryExecutionContext execution_context { settings };
    auto script = ClassicScript::create("ladybird-domicile-shell-channel.js", Utf16String::from_utf8(surface_script_source), settings, settings.api_base_url());
    domicile_shell_channel_run_surface_script(script, channel);
}

void domicile_shell_document_is_going_away(DOM::Document& document)
{
    auto channel = channels().take(document.id());
    if (channel.has_value() && *channel)
        (*channel)->close();
}

void deliver_domicile_shell_channel_line(CrossProcessId document_id, String const& line)
{
    auto channel = channels().get(document_id);
    if (channel.has_value() && *channel)
        (*channel)->deliver(line);
}

}
