/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Array.h>
#include <AK/StringBuilder.h>
#include <AK/Vector.h>
#include <LibCore/Environment.h>
#include <LibCore/File.h>
#include <LibCore/Resource.h>
#include <LibFetch/Loader/GeneratedPagesLoader.h>
#include <LibFetch/Loader/LocalResources.h>
#include <LibURL/InternalURLs.h>
#include <LibURL/Parser.h>
#include <LibURL/URL.h>
#include <LibWebCommon/Loader/FileResponseHeaders.h>

namespace Web {

static ErrorOr<ByteBuffer, ByteString> copy_bytes(ReadonlyBytes bytes)
{
    auto buffer = ByteBuffer::copy(bytes);
    if (buffer.is_error())
        return ByteString::formatted("{}", buffer.error());
    return buffer.release_value();
}

ErrorOr<LocalResource, ByteString> load_about_page(URL::URL const& url)
{
    // The scripts of a page that ENUMERATE_INTERNAL_URLS does not list would not run for a user who disabled scripting.
    // That is easy to miss, so such a page does not load at all.
    if (URL::is_webui_url(url)) {
        auto resource = Core::Resource::load_from_uri(ByteString::formatted("resource://ladybird/about-pages/{}.html", url.serialize_path()));
        if (!resource.is_error()) {
            auto data = TRY(copy_bytes(resource.value()->data()));
            return LocalResource {
                .data = move(data),
                .response_headers = HTTP::HeaderList::create({ { "Content-Type"sv, "text/html; charset=UTF-8"sv } }),
            };
        }
    }

    return ByteString::formatted("No such about page: {}", URL::percent_decode(url.serialize_path()));
}

static Optional<ByteString> resource_uri_of(URL::URL const& url)
{
    if (!url.host().has_value())
        return {};

    auto host = URL::percent_decode(url.serialized_host());
    if (host.is_empty() || host.is_one_of("."sv, ".."sv) || host.contains('/') || host.contains('\\') || host.contains('\0'))
        return {};

    auto path = URL::percent_decode(url.serialize_path());
    if (path.contains('\0'))
        return {};

    return ByteString::formatted("resource://{}{}", host, path);
}

ErrorOr<LocalResource, ByteString> load_resource(URL::URL const& url)
{
    auto resource_uri = resource_uri_of(url);
    if (!resource_uri.has_value())
        return ByteString::formatted("No such resource: {}", url);

    auto resource = Core::Resource::load_from_uri(*resource_uri);
    if (resource.is_error())
        return ByteString::formatted("{}", resource.error());
    auto resource_value = resource.release_value();

    if (resource_value->is_directory()) {
        auto directory_url = URL::Parser::basic_parse(resource_value->file_url());
        VERIFY(directory_url.has_value());

        auto page = load_file_directory_page(directory_url.release_value());
        if (page.is_error())
            return ByteString::formatted("{}", page.error());
        auto data = TRY(copy_bytes(page.value().bytes()));
        return LocalResource {
            .data = move(data),
            .response_headers = HTTP::HeaderList::create({ { "Content-Type"sv, "text/html"sv } }),
        };
    }

    auto data = TRY(copy_bytes(resource_value->data()));
    auto response_headers = response_headers_for_file(url.file_path(), data.size(), resource_value->modified_time());
    return LocalResource {
        .data = move(data),
        .response_headers = move(response_headers),
    };
}

static StringView domicile_content_type(StringView file_name)
{
    struct ContentType {
        StringView extension;
        StringView type;
    };
    static constexpr Array content_types {
        ContentType { ".html"sv, "text/html; charset=UTF-8"sv },
        ContentType { ".js"sv, "text/javascript"sv },
        ContentType { ".mjs"sv, "text/javascript"sv },
        ContentType { ".css"sv, "text/css"sv },
        ContentType { ".json"sv, "application/json"sv },
        ContentType { ".wasm"sv, "application/wasm"sv },
        ContentType { ".svg"sv, "image/svg+xml"sv },
        ContentType { ".png"sv, "image/png"sv },
        ContentType { ".woff2"sv, "font/woff2"sv },
    };
    for (auto const& content_type : content_types) {
        if (file_name.ends_with(content_type.extension, CaseSensitivity::CaseInsensitive))
            return content_type.type;
    }
    return "application/octet-stream"sv;
}

static constexpr auto domicile_shell_content_security_policy = "default-src 'none'; script-src 'self' 'wasm-unsafe-eval'; "
                                                               "style-src 'self' 'unsafe-inline'; img-src 'self' blob: data:; font-src 'self'; "
                                                               "connect-src 'none'; frame-src 'none'; object-src 'none'; "
                                                               "worker-src 'none'; form-action 'none'; base-uri 'none'; "
                                                               "frame-ancestors 'none'"sv;

ErrorOr<LocalResource, ByteString> load_domicile_resource(URL::URL const& url)
{
    auto root = Core::Environment::get("LADYBIRD_DOMICILE_ROOT"sv);
    if (!root.has_value() || root->is_empty())
        return ByteString { "domicile: URLs have no files, since LADYBIRD_DOMICILE_ROOT is not set"sv };

    if (url.serialized_host() != "shell"sv)
        return ByteString::formatted("No such domicile: host: '{}', only 'shell' has files", url.serialized_host());

    // NB: Each segment names a file or directory within the root, so none may step out of it, or hide a '/'.
    Vector<ByteString> names;
    for (auto segment : url.path_segments()) {
        auto name = URL::percent_decode(segment);
        if (name.is_one_of("."sv, ".."sv) || name.contains('/') || name.contains('\0'))
            return ByteString::formatted("Refusing domicile: URL {}, whose path leaves {}", url, *root);
        names.append(move(name));
    }
    // A directory, and so the root at /, serves its index.html.
    if (names.is_empty() || names.last().is_empty()) {
        if (!names.is_empty())
            names.take_last();
        names.append(ByteString { "index.html"sv });
    }

    StringBuilder path;
    path.append(*root);
    for (auto const& name : names)
        path.appendff("/{}", name);

    auto read_file = [&] -> ErrorOr<ByteBuffer> {
        auto file = TRY(Core::File::open(path.string_view(), Core::File::OpenMode::Read));
        return file->read_until_eof();
    };
    auto data = read_file();
    if (data.is_error())
        return ByteString::formatted("Cannot read {} for {}: {}", path.string_view(), url, data.error());

    auto const& file_name = names.last();
    auto response_headers = HTTP::HeaderList::create({
        { "Content-Type"sv, domicile_content_type(file_name) },
        { "Content-Length"sv, ByteString::number(data.value().size()) },
        { "Cache-Control"sv, "no-store"sv },
    });
    // Spike (Domicile): The shell's document holds the shell's channel, so it reaches its own files and nothing else: no
    // request leaves for the network, and no frame, object, worker, form target or base is taken. Pictures may also be
    // the page's own blob: and data: URLs. Styles may be inline, as shells make <style> elements (ours, for its fonts and
    // its UI kit); what a style loads is still held to img-src and font-src. A header, which nothing in the page can
    // take away.
    if (file_name.ends_with(".html"sv, CaseSensitivity::CaseInsensitive))
        response_headers->append({ "Content-Security-Policy"sv, domicile_shell_content_security_policy });

    return LocalResource {
        .data = data.release_value(),
        .response_headers = move(response_headers),
    };
}

}
