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

#ifdef EXTERNAL_SURFACE_PRODUCER_HAS_GBM
#    include "ExternalSurfaceProducerGPU.h"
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

    virtual void configure(u64, Gfx::IntSize, u64) override { }
    virtual void pointer_event(u64, u32, Gfx::FloatPoint, Gfx::FloatSize, u32, u32, Gfx::FloatPoint) override { }
    virtual void key_event(u64, u32, bool) override { }
    virtual void surface_lost(u64) override
    {
        warnln("external-surface-producer: The Compositor ended the surface");
        Core::EventLoop::current().quit(1);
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

#ifdef EXTERNAL_SURFACE_PRODUCER_HAS_GBM
// The GPU-drawn frames: solid colors whose order a tearing check knows. Neighbors differ in every channel they can.
static constexpr Array<Gfx::Color, 8> frame_colors {
    Gfx::Color(255, 0, 0),
    Gfx::Color(0, 255, 0),
    Gfx::Color(0, 0, 255),
    Gfx::Color(255, 255, 0),
    Gfx::Color(0, 255, 255),
    Gfx::Color(255, 0, 255),
    Gfx::Color(255, 128, 0),
    Gfx::Color(128, 0, 255),
};
#endif

enum class BufferType {
    SharedMemory,
    Mapped,
    GPUDrawn,
};

struct Buffer {
    u64 id { 0 };
    RefPtr<Gfx::Bitmap> bitmap;
#ifdef EXTERNAL_SURFACE_PRODUCER_HAS_GBM
    OwnPtr<ExternalSurfaceProducerGPU::Buffer> dmabuf;
#endif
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
    StringView buffer_type_name = "shm"sv;
    StringView format_name = "ARGB8888"sv;
    StringView latency_csv_path;
    StringView allocator_name = "gbm"sv;
    bool is_static = false;
    bool explicit_fence = false;
    bool low_priority = false;
    int buffer_count = 3;
    int fallback_milliseconds = 100;
    int shader_iterations = 2000;
    int strips = 1;
    int measure_gpu_frames = 0;

    Core::ArgsParser args_parser;
    args_parser.set_general_help("Produce the pixels of the external surface that <app app-id=...> elements draw.");
    args_parser.add_option(size_string, "Size of the surface in pixels (default 640x400)", "size", 's', "WIDTHxHEIGHT");
    args_parser.add_option(buffer_count, "Number of buffers to cycle through, at least 2 (default 3)", "buffers", 'b', "count");
    args_parser.add_option(fallback_milliseconds, "Commit again after this long without a presented frame (default 100)", "fallback-ms", 0, "milliseconds");
    args_parser.add_option(endpoint, "Endpoint of the Compositor (default: $LADYBIRD_EXTERNAL_SURFACE_SOCKET)", "endpoint", 'e', "endpoint");
    args_parser.add_option(is_static, "Commit the deterministic test pattern once instead of animating", "static");
    args_parser.add_option(pattern_out_path, "Write the test pattern as a PNG, then exit unless --static is given", "pattern-out", 0, "path");
    args_parser.add_option(buffer_type_name, "shm, mapped (linear dma-bufs written by the CPU) or gpu (dma-bufs drawn by OpenGL ES)", "buffer-type", 0, "type");
    args_parser.add_option(format_name, "DRM format of the dma-bufs (default ARGB8888)", "format", 0, "fourcc");
    args_parser.add_option(explicit_fence, "Send each GPU-drawn frame's native fence with its commit", "explicit-fence");
    args_parser.add_option(allocator_name, "Allocate GPU-drawn buffers with gbm (default; implicitly synchronized by the kernel) or vulkan", "allocator", 0, "gbm|vulkan");
    args_parser.add_option(shader_iterations, "Loop iterations per pixel of a GPU-drawn frame (default 2000)", "shader-iterations", 0, "count");
    args_parser.add_option(strips, "Draw and submit each GPU frame as this many horizontal strips (default 1)", "strips", 0, "count");
    args_parser.add_option(low_priority, "Draw from a low-priority OpenGL ES context", "low-priority");
    args_parser.add_option(latency_csv_path, "Write commit-to-present latency for each presented commit", "latency-csv", 0, "path");
    args_parser.add_option(measure_gpu_frames, "Time this many GPU-drawn frames, waiting for each with glFinish, then exit", "measure-gpu-frames", 0, "count");
    args_parser.add_positional_argument(app_id, "App ID of the surface (default demo)", "app-id", Core::ArgsParser::Required::No);
    args_parser.parse(arguments);

    auto size = TRY(parse_size(size_string));
    BufferType buffer_type;
    if (buffer_type_name == "shm"sv)
        buffer_type = BufferType::SharedMemory;
    else if (buffer_type_name == "mapped"sv)
        buffer_type = BufferType::Mapped;
    else if (buffer_type_name == "gpu"sv)
        buffer_type = BufferType::GPUDrawn;
    else
        return Error::from_string_literal("The buffer type is shm, mapped or gpu");
    if (buffer_type == BufferType::GPUDrawn && is_static)
        return Error::from_string_literal("A GPU-drawn surface animates");
    if (explicit_fence && buffer_type != BufferType::GPUDrawn)
        return Error::from_string_literal("Only GPU-drawn frames have a fence to send");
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

    OwnPtr<Core::File> latency_csv;
    if (!latency_csv_path.is_empty()) {
        latency_csv = TRY(Core::File::open(latency_csv_path, Core::File::OpenMode::Write | Core::File::OpenMode::Truncate));
        TRY(latency_csv->write_until_depleted("commit_id,latency_us\n"sv));
    }

#ifdef EXTERNAL_SURFACE_PRODUCER_HAS_GBM
    // NB: Declared before the buffers, which must go before the GBM device and EGL display that they come from.
    OwnPtr<ExternalSurfaceProducerGPU> gpu;
    RefPtr<Gfx::Bitmap> scratch;
#endif
    Vector<Buffer> buffers;
    auto buffers_to_allocate = is_static ? 1 : buffer_count;
#ifdef EXTERNAL_SURFACE_PRODUCER_HAS_GBM
    if (buffer_type != BufferType::SharedMemory) {
        auto format = ExternalSurfaceProducerGPU::format_from_name(format_name);
        if (!format.has_value())
            return Error::from_string_literal("Unknown DRM format");
        auto device = connection->gpu_device(*format);
        if (!device.render_node().has_value())
            return Error::from_string_literal("The Compositor cannot import dma-bufs");
        if (allocator_name != "gbm"sv && allocator_name != "vulkan"sv)
            return Error::from_string_literal("The allocator is gbm or vulkan");
        auto allocator = allocator_name == "vulkan"sv ? ExternalSurfaceProducerGPU::Allocator::Vulkan : ExternalSurfaceProducerGPU::Allocator::GBM;
        if (allocator == ExternalSurfaceProducerGPU::Allocator::Vulkan && buffer_type == BufferType::Mapped)
            return Error::from_string_literal("Mapped buffers come from GBM");
        gpu = TRY(ExternalSurfaceProducerGPU::create(*device.render_node(), size, *format, device.modifiers(), buffer_type == BufferType::Mapped, allocator, shader_iterations, strips, low_priority));
        if (buffer_type == BufferType::Mapped)
            scratch = TRY(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, size));
        for (int i = 0; i < buffers_to_allocate; ++i) {
            auto dmabuf = TRY(gpu->allocate_buffer());
            u64 buffer_id = i + 1;
            if (i == 0)
                outln("Compositor GPU render node {}; {} dma-bufs in {}", device.render_node()->to_byte_string(), buffers_to_allocate, dmabuf->handle.format());
            connection->async_add_dmabuf_buffer(surface_handle, buffer_id, dmabuf->handle, ExternalSurfaceProducerGPU::format_has_alpha(*format));
            Buffer buffer;
            buffer.id = buffer_id;
            buffer.dmabuf = move(dmabuf);
            buffers.append(move(buffer));
        }
        if (buffer_type == BufferType::GPUDrawn && measure_gpu_frames > 0) {
            Vector<i64> microseconds;
            for (int i = 0; i < measure_gpu_frames; ++i) {
                auto start = MonotonicTime::now();
                (void)TRY(gpu->draw_frame(*buffers[i % buffers.size()].dmabuf, frame_colors[i % frame_colors.size()], false));
                gpu->wait_for_gpu();
                microseconds.append((MonotonicTime::now() - start).to_microseconds());
            }
            quick_sort(microseconds);
            outln("GPU time per frame over {} frames (ms): min {:.2}, median {:.2}, max {:.2}", microseconds.size(), microseconds.first() / 1000.0, microseconds[microseconds.size() / 2] / 1000.0, microseconds.last() / 1000.0);
            return 0;
        }
    }
#else
    (void)format_name;
    (void)allocator_name;
    (void)shader_iterations;
    (void)strips;
    (void)low_priority;
    (void)measure_gpu_frames;
    if (buffer_type != BufferType::SharedMemory)
        return Error::from_string_literal("This build has no GBM, so it produces shared memory only");
#endif
    if (buffer_type == BufferType::SharedMemory) {
        auto pitch = static_cast<u32>(Gfx::Bitmap::minimum_pitch(size.width(), Gfx::BitmapFormat::BGRA8888));
        for (int i = 0; i < buffers_to_allocate; ++i) {
            auto pixels = TRY(Core::AnonymousBuffer::create_with_size(Gfx::Bitmap::size_in_bytes(pitch, size.height())));
            auto bitmap = TRY(Gfx::Bitmap::create_with_anonymous_buffer(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, pixels, size));
            u64 buffer_id = i + 1;
            connection->async_add_buffer(surface_handle, buffer_id, pixels, size, pitch);
            Buffer buffer;
            buffer.id = buffer_id;
            buffer.bitmap = move(bitmap);
            buffers.append(move(buffer));
        }
    }

    u64 next_commit_id = 1;
    u64 frame_number = 0;
    Optional<u64> awaited_commit_id;
    HashMap<u64, MonotonicTime> commit_times;
    LatencyReport report;
    RefPtr<Core::Timer> fallback_timer;
    // A GPU-drawn frame is drawn ahead, into a buffer that waits for the frame before it to be presented.
    Optional<size_t> drawn_buffer_index;
    Optional<IPC::File> drawn_fence;

    auto draw = [&](Buffer& buffer, bool test_pattern) -> ErrorOr<void> {
        buffer.is_free = false;
        switch (buffer_type) {
        case BufferType::SharedMemory:
            if (test_pattern)
                draw_test_pattern(*buffer.bitmap);
            else
                draw_animated_frame(*buffer.bitmap, frame_number++);
            return {};
#ifdef EXTERNAL_SURFACE_PRODUCER_HAS_GBM
        case BufferType::Mapped:
            if (test_pattern)
                draw_test_pattern(*scratch);
            else
                draw_animated_frame(*scratch, frame_number++);
            return gpu->write_mapped_frame(*buffer.dmabuf, *scratch);
        case BufferType::GPUDrawn:
            drawn_fence = TRY(gpu->draw_frame(*buffer.dmabuf, frame_colors[frame_number++ % frame_colors.size()], explicit_fence));
            return {};
#endif
        default:
            VERIFY_NOT_REACHED();
        }
    };

    auto commit = [&](Buffer& buffer) {
        auto commit_id = next_commit_id++;
        // NB: Nothing presents the commits while no page draws the surface, so the old ones are forgotten.
        commit_times.remove_all_matching([&](u64 id, auto const&) { return id + 256 < commit_id; });
        commit_times.set(commit_id, MonotonicTime::now());
        awaited_commit_id = commit_id;
        // NB: This producer draws at its own size, whatever the page asks for.
        connection->async_commit(surface_handle, buffer.id, commit_id, drawn_fence, 0, {}, {});
        drawn_fence.clear();
        if (fallback_timer)
            fallback_timer->restart();
    };

    auto draw_ahead_if_possible = [&] {
        if (buffer_type != BufferType::GPUDrawn || drawn_buffer_index.has_value())
            return;
        auto free_buffer = buffers.find_if([](auto const& buffer) { return buffer.is_free; });
        if (free_buffer.is_end())
            return;
        if (auto result = draw(*free_buffer, false); result.is_error()) {
            warnln("Could not draw a frame: {}", result.error());
            Core::EventLoop::current().quit(1);
            return;
        }
        drawn_buffer_index = free_buffer.index();
    };

    // An animation commits a frame once the last one was presented, or a while after it, should nothing draw it, and
    // only into a buffer that the Compositor has released. A GPU-drawn animation starts the next frame right away.
    auto commit_next_frame_if_ready = [&] {
        if (is_static || awaited_commit_id.has_value())
            return;
        draw_ahead_if_possible();
        if (drawn_buffer_index.has_value()) {
            commit(buffers[drawn_buffer_index.release_value()]);
            draw_ahead_if_possible();
            return;
        }
        auto free_buffer = buffers.find_if([](auto const& buffer) { return buffer.is_free; });
        if (free_buffer.is_end())
            return;
        if (auto result = draw(*free_buffer, false); result.is_error()) {
            warnln("Could not draw a frame: {}", result.error());
            Core::EventLoop::current().quit(1);
            return;
        }
        commit(*free_buffer);
    };

    connection->on_buffer_released = [&](u64 buffer_id) {
        if (auto buffer = buffers.find_if([&](auto const& buffer) { return buffer.id == buffer_id; }); !buffer.is_end())
            buffer->is_free = true;
        commit_next_frame_if_ready();
        draw_ahead_if_possible();
    };

    connection->on_frame_presented = [&](u64 commit_id) {
        auto now = MonotonicTime::now();
        if (auto commit_time = commit_times.take(commit_id); commit_time.has_value()) {
            report.add(now - *commit_time);
            if (latency_csv) {
                if (auto result = latency_csv->write_until_depleted(ByteString::formatted("{},{}\n", commit_id, (now - *commit_time).to_microseconds())); result.is_error())
                    warnln("Could not write the latency CSV: {}", result.error());
            }
        }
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
        TRY(draw(buffers.first(), true));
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
