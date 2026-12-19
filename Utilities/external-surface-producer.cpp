/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Array.h>
#include <AK/HashMap.h>
#include <AK/QuickSort.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <Compositor/ExternalSurfaceClientEndpoint.h>
#include <Compositor/ExternalSurfaceServerEndpoint.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibCore/ArgsParser.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/File.h>
#include <LibCore/Timer.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/Color.h>
#include <LibGfx/ImageFormats/PNGWriter.h>
#include <LibIPC/ConnectionToServer.h>
#include <LibIPC/Transport.h>
#include <LibMain/Main.h>

#if defined(AK_OS_MACOS)
#    include <LibIPC/TransportBootstrapMach.h>
#else
#    include <LibCore/Socket.h>
#endif

// Produces the pixels of an external surface, which an <app app-id="..."> element draws, for the Compositor whose
// endpoint the environment variable names: a Mach bootstrap service name on macOS, and a Unix domain socket elsewhere.

static constexpr StringView endpoint_environment_variable = "LADYBIRD_EXTERNAL_SURFACE_SOCKET"sv;
static constexpr size_t frames_per_report = 120;

class ProducerConnection final
    : public IPC::ConnectionToServer<ExternalSurfaceClientEndpoint, ExternalSurfaceServerEndpoint> {
    C_OBJECT_ABSTRACT(ProducerConnection)

public:
    explicit ProducerConnection(NonnullOwnPtr<IPC::Transport> transport)
        : IPC::ConnectionToServer<ExternalSurfaceClientEndpoint, ExternalSurfaceServerEndpoint>(*this, move(transport))
    {
    }

    Function<void(u64 buffer_id)> on_buffer_released;
    Function<void(u64 commit_id)> on_frame_presented;

private:
    virtual void die() override
    {
        warnln("The Compositor closed the connection");
        Core::EventLoop::current().quit(1);
    }

    virtual void buffer_released(u64, u64 buffer_id) override
    {
        if (on_buffer_released)
            on_buffer_released(buffer_id);
    }

    virtual void frame_presented(u64, u64 commit_id) override
    {
        if (on_frame_presented)
            on_frame_presented(commit_id);
    }
};

static ErrorOr<NonnullOwnPtr<IPC::Transport>> connect_to_compositor(StringView endpoint)
{
#if defined(AK_OS_MACOS)
    auto ports = TRY(IPC::bootstrap_transport_from_mach_server(endpoint));
    return IPC::Transport::create(move(ports.receive_right), move(ports.send_right));
#else
    auto socket = TRY(Core::LocalSocket::connect(endpoint));
    return IPC::Transport::from_socket(move(socket));
#endif
}

static ErrorOr<Gfx::IntSize> parse_size(StringView size)
{
    auto parts = size.split_view('x');
    if (parts.size() != 2)
        return Error::from_string_literal("The size is WIDTHxHEIGHT");
    auto width = parts[0].to_number<int>();
    auto height = parts[1].to_number<int>();
    if (!width.has_value() || !height.has_value() || *width <= 0 || *height <= 0)
        return Error::from_string_literal("The size is WIDTHxHEIGHT, with both above 0");
    return Gfx::IntSize { *width, *height };
}

static void fill_rect(Gfx::Bitmap& bitmap, Gfx::IntRect rect, Gfx::Color color)
{
    rect.intersect(bitmap.rect());
    for (int y = rect.top(); y < rect.bottom(); ++y) {
        auto* row = bitmap.scanline(y);
        for (int x = rect.left(); x < rect.right(); ++x)
            row[x] = color.value();
    }
}

// Eight color bars over the top half, a gray ramp below them, a checkerboard of 8x8 squares at the bottom, and a red
// border, all opaque, so that the pixels are the same whatever the alpha of the buffer is taken to be.
static void draw_test_pattern(Gfx::Bitmap& bitmap)
{
    static constexpr Array bar_colors {
        Gfx::Color(255, 255, 255),
        Gfx::Color(255, 255, 0),
        Gfx::Color(0, 255, 255),
        Gfx::Color(0, 255, 0),
        Gfx::Color(255, 0, 255),
        Gfx::Color(255, 0, 0),
        Gfx::Color(0, 0, 255),
        Gfx::Color(0, 0, 0),
    };
    auto width = bitmap.width();
    auto height = bitmap.height();
    for (int y = 0; y < height; ++y) {
        auto* row = bitmap.scanline(y);
        for (int x = 0; x < width; ++x) {
            Gfx::Color color;
            if (x == 0 || y == 0 || x == width - 1 || y == height - 1) {
                color = Gfx::Color(255, 0, 0);
            } else if (y < height / 2) {
                color = bar_colors[x * bar_colors.size() / width];
            } else if (y < height * 3 / 4) {
                auto level = static_cast<u8>(x * 255 / max(1, width - 1));
                color = Gfx::Color(level, level, level);
            } else {
                color = ((x / 8) + (y / 8)) % 2 == 0 ? Gfx::Color(255, 255, 255) : Gfx::Color(0, 0, 0);
            }
            row[x] = color.value();
        }
    }
}

// The frame number in seven-segment digits, white on black, with its top left corner at the origin.
static void draw_frame_number(Gfx::Bitmap& bitmap, u64 frame_number, Gfx::IntPoint origin, int segment)
{
    // Segments a to g, as bits 0 to 6.
    static constexpr Array<u8, 10> digit_segments { 0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f };
    static constexpr int digit_count = 6;
    auto const s = segment;
    Array<Gfx::IntRect, 7> const segment_rects {
        Gfx::IntRect { s, 0, 3 * s, s },
        Gfx::IntRect { 4 * s, s, s, 3 * s },
        Gfx::IntRect { 4 * s, 5 * s, s, 3 * s },
        Gfx::IntRect { s, 8 * s, 3 * s, s },
        Gfx::IntRect { 0, 5 * s, s, 3 * s },
        Gfx::IntRect { 0, s, s, 3 * s },
        Gfx::IntRect { s, 4 * s, 3 * s, s },
    };
    auto advance = 7 * s;
    fill_rect(bitmap, { origin.x() - s, origin.y() - s, digit_count * advance, 11 * s }, Gfx::Color(0, 0, 0));
    for (int i = digit_count - 1; i >= 0; --i) {
        auto segments = digit_segments[frame_number % 10];
        frame_number /= 10;
        auto digit_origin = origin.translated(i * advance, 0);
        for (size_t bit = 0; bit < segment_rects.size(); ++bit) {
            if (segments & (1 << bit))
                fill_rect(bitmap, segment_rects[bit].translated(digit_origin), Gfx::Color(255, 255, 255));
        }
    }
}

// A gradient that drifts sideways, a white bar that sweeps across it, and the frame number.
static void draw_animated_frame(Gfx::Bitmap& bitmap, u64 frame_number)
{
    auto width = bitmap.width();
    auto height = bitmap.height();
    auto bar_width = max(4, width / 16);
    auto bar_x = static_cast<int>((frame_number * 4) % static_cast<u64>(width + bar_width)) - bar_width;
    auto drift = static_cast<int>(frame_number * 2);
    for (int y = 0; y < height; ++y) {
        auto* row = bitmap.scanline(y);
        auto green = static_cast<u8>(y * 255 / max(1, height - 1));
        for (int x = 0; x < width; ++x) {
            if (x >= bar_x && x < bar_x + bar_width) {
                row[x] = Gfx::Color(255, 255, 255).value();
                continue;
            }
            auto red = static_cast<u8>((x * 255 / max(1, width - 1) + drift) & 0xff);
            row[x] = Gfx::Color(red, green, static_cast<u8>(255 - red)).value();
        }
    }
    auto segment = max(2, min(width, height) / 40);
    draw_frame_number(bitmap, frame_number, { 2 * segment, 2 * segment }, segment);
}

static ErrorOr<void> write_test_pattern(StringView path, Gfx::IntSize size)
{
    auto bitmap = TRY(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, size));
    draw_test_pattern(*bitmap);
    auto png = TRY(Gfx::PNGWriter::encode(*bitmap));
    auto file = TRY(Core::File::open(path, Core::File::OpenMode::Write | Core::File::OpenMode::Truncate));
    TRY(file->write_until_depleted(png));
    return {};
}

struct Buffer {
    u64 id { 0 };
    NonnullRefPtr<Gfx::Bitmap> bitmap;
    bool is_free { true };
};

struct LatencyReport {
    Vector<i64> latencies_in_microseconds;
    size_t dropped_commits { 0 };
    MonotonicTime window_start { MonotonicTime::now() };

    void add(AK::Duration latency) { latencies_in_microseconds.append(latency.to_microseconds()); }

    void print_if_due()
    {
        if (latencies_in_microseconds.size() < frames_per_report)
            return;
        auto elapsed = MonotonicTime::now() - window_start;
        quick_sort(latencies_in_microseconds);
        i64 total = 0;
        for (auto latency : latencies_in_microseconds)
            total += latency;
        auto count = latencies_in_microseconds.size();
        auto at = [&](size_t percentile) { return latencies_in_microseconds[min(count - 1, count * percentile / 100)] / 1000.0; };
        outln("{} frames presented at {:.1} fps, {} commits dropped; commit to present (ms): min {:.2}, median {:.2}, mean {:.2}, p95 {:.2}, max {:.2}",
            count,
            count * 1000.0 / max<i64>(1, elapsed.to_milliseconds()),
            dropped_commits,
            latencies_in_microseconds.first() / 1000.0,
            at(50),
            total / static_cast<double>(count) / 1000.0,
            at(95),
            latencies_in_microseconds.last() / 1000.0);
        latencies_in_microseconds.clear_with_capacity();
        dropped_commits = 0;
        window_start = MonotonicTime::now();
    }
};

ErrorOr<int> ladybird_main(Main::Arguments arguments)
{
    StringView app_id = "demo"sv;
    StringView size_string = "640x400"sv;
    StringView endpoint;
    StringView pattern_out_path;
    bool is_static = false;
    int buffer_count = 3;
    int fallback_milliseconds = 100;

    Core::ArgsParser args_parser;
    args_parser.set_general_help("Produce the pixels of the external surface that <app app-id=...> elements draw.");
    args_parser.add_option(size_string, "Size of the surface in pixels (default 640x400)", "size", 's', "WIDTHxHEIGHT");
    args_parser.add_option(buffer_count, "Number of buffers to cycle through, at least 2 (default 3)", "buffers", 'b', "count");
    args_parser.add_option(fallback_milliseconds, "Commit again after this long without a presented frame (default 100)", "fallback-ms", 0, "milliseconds");
    args_parser.add_option(endpoint, "Endpoint of the Compositor (default: $LADYBIRD_EXTERNAL_SURFACE_SOCKET)", "endpoint", 'e', "endpoint");
    args_parser.add_option(is_static, "Commit the deterministic test pattern once instead of animating", "static");
    args_parser.add_option(pattern_out_path, "Write the test pattern as a PNG, then exit unless --static is given", "pattern-out", 0, "path");
    args_parser.add_positional_argument(app_id, "App ID of the surface (default demo)", "app-id", Core::ArgsParser::Required::No);
    args_parser.parse(arguments);

    auto size = TRY(parse_size(size_string));
    // NB: The buffer that a surface shows is only released once another one is committed in its place.
    if (!is_static && buffer_count < 2)
        return Error::from_string_literal("An animation needs at least two buffers");

    if (!pattern_out_path.is_empty()) {
        TRY(write_test_pattern(pattern_out_path, size));
        outln("Wrote the {} test pattern to {}", size, pattern_out_path);
        if (!is_static)
            return 0;
    }

    if (endpoint.is_empty())
        endpoint = Core::Environment::get(endpoint_environment_variable).value_or({});
    if (endpoint.is_empty())
        return Error::from_string_literal("No endpoint: pass --endpoint, or set LADYBIRD_EXTERNAL_SURFACE_SOCKET");

    Core::EventLoop event_loop;
    auto connection = adopt_ref(*new ProducerConnection(TRY(connect_to_compositor(endpoint))));
    auto surface_handle = connection->create_surface(TRY(String::from_utf8(app_id)));
    if (surface_handle == 0)
        return Error::from_string_literal("The Compositor refused the surface, whose app ID another producer has");
    outln("Producing surface {:016x} for app ID \"{}\" at {}", surface_handle, app_id, size);

    auto pitch = static_cast<u32>(Gfx::Bitmap::minimum_pitch(size.width(), Gfx::BitmapFormat::BGRA8888));
    Vector<Buffer> buffers;
    for (int i = 0; i < (is_static ? 1 : buffer_count); ++i) {
        auto pixels = TRY(Core::AnonymousBuffer::create_with_size(Gfx::Bitmap::size_in_bytes(pitch, size.height())));
        auto bitmap = TRY(Gfx::Bitmap::create_with_anonymous_buffer(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, pixels, size));
        u64 buffer_id = i + 1;
        connection->async_add_buffer(surface_handle, buffer_id, pixels, size, pitch);
        buffers.append({ .id = buffer_id, .bitmap = move(bitmap) });
    }

    u64 next_commit_id = 1;
    u64 frame_number = 0;
    Optional<u64> awaited_commit_id;
    HashMap<u64, MonotonicTime> commit_times;
    LatencyReport report;
    RefPtr<Core::Timer> fallback_timer;

    auto commit = [&](Buffer& buffer) {
        buffer.is_free = false;
        auto commit_id = next_commit_id++;
        // NB: Nothing presents the commits while no page draws the surface, so the old ones are forgotten.
        commit_times.remove_all_matching([&](u64 id, auto const&) { return id + 256 < commit_id; });
        commit_times.set(commit_id, MonotonicTime::now());
        awaited_commit_id = commit_id;
        connection->async_commit(surface_handle, buffer.id, commit_id);
        if (fallback_timer)
            fallback_timer->restart();
    };

    // An animation commits a frame once the last one was presented, or a while after it, should nothing draw it, and
    // only into a buffer that the Compositor has released.
    auto commit_next_frame_if_ready = [&] {
        if (is_static || awaited_commit_id.has_value())
            return;
        auto free_buffer = buffers.find_if([](auto const& buffer) { return buffer.is_free; });
        if (free_buffer.is_end())
            return;
        draw_animated_frame(*free_buffer->bitmap, frame_number++);
        commit(*free_buffer);
    };

    connection->on_buffer_released = [&](u64 buffer_id) {
        if (auto buffer = buffers.find_if([&](auto const& buffer) { return buffer.id == buffer_id; }); !buffer.is_end())
            buffer->is_free = true;
        commit_next_frame_if_ready();
    };

    connection->on_frame_presented = [&](u64 commit_id) {
        auto now = MonotonicTime::now();
        if (auto commit_time = commit_times.take(commit_id); commit_time.has_value())
            report.add(now - *commit_time);
        // NB: A commit that a later one replaced before a frame drew it is never presented.
        commit_times.remove_all_matching([&](u64 id, auto const&) {
            if (id >= commit_id)
                return false;
            ++report.dropped_commits;
            return true;
        });
        if (is_static) {
            outln("The test pattern was presented");
            return;
        }
        report.print_if_due();
        if (awaited_commit_id.has_value() && *awaited_commit_id <= commit_id)
            awaited_commit_id.clear();
        commit_next_frame_if_ready();
    };

    if (is_static) {
        draw_test_pattern(*buffers.first().bitmap);
        commit(buffers.first());
    } else {
        fallback_timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(max(1, fallback_milliseconds)), [&] {
            awaited_commit_id.clear();
            commit_next_frame_if_ready();
        });
        commit_next_frame_if_ready();
    }

    return event_loop.exec();
}
