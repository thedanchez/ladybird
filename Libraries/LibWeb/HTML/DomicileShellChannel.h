/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/String.h>
#include <LibWeb/Export.h>
#include <LibWeb/Forward.h>
#include <LibWebCommon/HTML/CrossProcessId.h>

// Spike (Domicile): the renderer's side of the Domicile shell's channel to the Hub.
//
// The shell's own document, the top-level one of the domicile://shell origin as app_element_may_draw_in() has it,
// gets two native functions before any script of it runs: send(line), which sends the line to the Hub, and
// setHandler(handler), the function that gets each line that the Hub sends to the document. The first script that
// calls takeDomicileShellChannel() takes them; the global is gone after that. The Hub checks every line, as this
// process runs the page's scripts.
namespace Web::HTML {

// The longest line, in UTF-8 bytes. The Hub takes no longer one, so send() refuses it first.
static constexpr size_t max_domicile_shell_channel_line_size = 16 * MiB;

// The document has its Window and its ID, and no script of it ran yet. Only a document made for a navigation comes
// here: an initial about:blank document, which takes the origin of the document that made it, is never the shell's.
void domicile_shell_document_was_created(DOM::Document&, bool is_top_level);
// The document is being destroyed, and its channel stops working.
void domicile_shell_document_is_going_away(DOM::Document&);

// A line from the Hub to the document's handler, if the document has a channel and gave one.
WEB_API void deliver_domicile_shell_channel_line(CrossProcessId document_id, String const& line);

}
