/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Math.h>
#include <AK/Random.h>
#include <AK/StdLibExtras.h>
#include <AK/TemporaryChange.h>
#include <AK/kmalloc.h>
#include <Compositor/BackingStoreFactory.h>
#include <Compositor/CanvasHost.h>
#include <Compositor/CompositorState.h>
#include <Compositor/ConnectionFromExternalSurfaceProducer.h>
#include <Compositor/ConnectionFromPresentation.h>
#include <Compositor/ConnectionFromWebContent.h>
#include <Compositor/ExternalSurfaceImage.h>
#include <Compositor/ExternalSurfaceInput.h>
#include <Compositor/OpenGLContext.h>
#include <Compositor/SkiaUtils.h>
#include <Compositor/VideoFrameSkia.h>
#include <LibCompositing/CanvasColorSpace.h>
#include <LibCompositing/DisplayList/RegisteredImageFrames.h>
#include <LibCompositing/RustFFI.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Platform/ThreadQoS.h>
#include <LibCore/StatsLog.h>
#include <LibCore/Timer.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/ExportFormat.h>
#include <LibIPC/Message.h>
#include <LibIPC/RawAttachment.h>
#include <LibWebCommon/Page/Screenshot.h>
#include <core/SkCanvas.h>
#include <core/SkImage.h>
#include <core/SkSurface.h>

#ifdef USE_DIRECTX
#    include <LibGfx/Direct3DContext.h>
#    include <gpu/ganesh/GrDirectContext.h>
#endif

namespace Compositor {

static constexpr int gpu_completion_check_interval_ms = 1;

static_assert(IsTriviallyCopyable<Gfx::IntRect>);
static_assert(IsTriviallyCopyable<Gfx::IntSize>);
static_assert(IsTriviallyCopyable<Gfx::FloatPoint>);
static_assert(IsTriviallyCopyable<Gfx::FloatRect>);
static_assert(IsTriviallyCopyable<Gfx::Color>);
static_assert(IsTriviallyCopyable<ReadonlyBytes>);

static i64 now_nanoseconds()
{
    return MonotonicTime::now().nanoseconds();
}

bool is_valid_external_surface_size(Gfx::IntSize size)
{
    return size.width() > 0 && size.height() > 0 && size.width() <= maximum_external_surface_side && size.height() <= maximum_external_surface_side;
}

bool external_surface_crop_lies_in(Gfx::IntRect crop, Gfx::IntSize buffer_size)
{
    // NB: With positive sides no longer than the limit, nothing here overflows.
    if (!is_valid_external_surface_size(crop.size()) || !is_valid_external_surface_size(buffer_size))
        return false;
    return crop.x() >= 0 && crop.y() >= 0 && crop.x() <= buffer_size.width() - crop.width() && crop.y() <= buffer_size.height() - crop.height();
}

bool is_valid_external_surface_child_place(Gfx::IntRect place)
{
    return is_valid_external_surface_size(place.size()) && place.x() >= -maximum_external_surface_side && place.x() <= maximum_external_surface_side
        && place.y() >= -maximum_external_surface_side && place.y() <= maximum_external_surface_side;
}

Vector<ExternalSurfacePlacedLayer> place_external_surface_layers(u64 root, Gfx::IntRect picture, Function<ReadonlySpan<ExternalSurfaceChild>(u64)> const& children_of)
{
    Vector<ExternalSurfacePlacedLayer> layers;
    HashTable<u64> met;
    met.set(root);
    auto place = [&](auto& self, u64 handle, Gfx::IntRect at, size_t depth) -> void {
        auto children = depth < maximum_external_surface_nesting ? children_of(handle) : ReadonlySpan<ExternalSurfaceChild> {};
        auto child_layers = [&](bool above) {
            for (auto const& child : children) {
                if (child.above != above || !is_valid_external_surface_child_place(child.place) || met.set(child.handle) != HashSetResult::InsertedNewEntry)
                    continue;
                // NB: Places and offsets are at most 16384 a side, and so are sums of 5 of them.
                self(self, child.handle, child.place.translated(at.location()), depth + 1);
            }
        };
        child_layers(false);
        if (at.intersects(picture))
            layers.append({ handle, at });
        child_layers(true);
    };
    place(place, root, picture, 0);
    return layers;
}

u64 external_surface_handle_for_app_id(StringView app_id)
{
    u64 hash = 0xcbf29ce484222325;
    for (auto byte : app_id.bytes()) {
        hash ^= byte;
        hash *= 0x100000001b3;
    }
    return hash == 0 ? 1 : hash;
}

// Any thread may schedule a wake, and the last reference may go on any thread. The state clears it on its way out, so a
// wake that runs later finds nothing to resume.
class CompositorState::ClientWorkQueueWake final : public AtomicRefCounted<ClientWorkQueueWake> {
    AK_ALLOC_WITH_KMALLOC;

public:
    explicit ClientWorkQueueWake(CompositorState& state)
        : m_state(&state)
    {
    }

    void clear() { m_state = nullptr; }

    RustFFI::FfiClientWorkQueueHost to_ffi_with_one_reference()
    {
        ref();
        return {
            .wake = { .object = this, .destroy = [](void* wake) { static_cast<ClientWorkQueueWake*>(wake)->unref(); } },
            .wake_client = [](void* wake, u64 client) {
                auto& object = *static_cast<ClientWorkQueueWake*>(wake);
                object.schedule(WebContentClientId { client }, [](CompositorState&, ConnectionFromWebContent& connection) {
                    connection.resume_after_preparing_message();
                }); },
            .stack_preparation_completed = [](void* wake, u64 client, u64 context) {
                auto& object = *static_cast<ClientWorkQueueWake*>(wake);
                object.schedule(WebContentClientId { client }, [client, context](CompositorState& state, ConnectionFromWebContent&) {
                    RustFFI::compositor_core_stack_preparation_completed(state.m_core, client, context, now_nanoseconds());
                }); },
            .worker_started = [] {
                if (auto result = Core::Platform::set_current_thread_qos(Core::Platform::ThreadQoS::UserInitiated); result.is_error())
                    warnln("Could not set the QoS of a compositor client worker: {}", result.error()); },
        };
    }

private:
    void schedule(WebContentClientId client, auto callback)
    {
        m_event_loop->deferred_invoke([wake = NonnullRefPtr { *this }, client, callback = move(callback)] {
            auto* state = wake->m_state;
            if (!state)
                return;
            if (auto* connection = state->web_content_client_if_present(client))
                callback(*state, *connection);
        });
    }

    // Only the event loop thread reads or clears this pointer.
    CompositorState* m_state;
    NonnullRefPtr<Core::WeakEventLoopReference> const m_event_loop { Core::EventLoop::current_weak() };
};

NonnullRefPtr<CompositorState> CompositorState::create(RefPtr<Gfx::SkiaBackendContext> skia_backend_context, bool scrollbars_always_shown)
{
    return adopt_ref(*new CompositorState(move(skia_backend_context), scrollbars_always_shown));
}

CompositorState::CompositorState(RefPtr<Gfx::SkiaBackendContext> skia_backend_context, bool scrollbars_always_shown)
    : m_skia_backend_context(move(skia_backend_context))
    , m_client_work_queue_wake(make_ref_counted<ClientWorkQueueWake>(*this))
    , m_core(RustFFI::compositor_core_create(core_host(*this), raster_host(*this), m_client_work_queue_wake->to_ffi_with_one_reference(), scrollbars_always_shown, m_skia_backend_context != nullptr))
{
#ifdef USE_DIRECTX
    if (m_skia_backend_context) {
        auto fence = Direct3DCompletionFence::create(m_skia_backend_context->direct3d_context(), [this] {
            check_gpu_completions();
        });
        if (fence.is_error())
            dbgln("Compositor: Polling for finished GPU work, as there is no fence to tell of it: {}", fence.error());
        else
            m_gpu_completion_fence = fence.release_value();
    }
#endif
}

static bool prepares_web_content_message(i32 message_id)
{
    return RustFFI::compositor_core_prepares_web_content_message(message_id);
}

IPC::RawMessage::OutcomeInRust CompositorState::handle_message_from_web_content(WebContentClientId client_id, IPC::RawMessage& message)
{
    bool prepared = prepares_web_content_message(message.message_id());
    return message.hand_to_rust([&](IPC::FfiRawMessage raw_message) {
        if (prepared)
            RustFFI::compositor_core_commit_web_content_message(m_core, client_id.value(), raw_message, now_nanoseconds());
        else
            RustFFI::compositor_core_handle_web_content_message(m_core, client_id.value(), raw_message, now_nanoseconds());
    });
}

void CompositorState::prepare_message_from_web_content(WebContentClientId client_id, IPC::RawMessage& message)
{
    if (!prepares_web_content_message(message.message_id()))
        return;
    message.release_payload([&](IPC::FfiReceivedMessageBytes bytes, ReadonlySpan<IPC::RawAttachment> attachments) {
        RustFFI::compositor_core_prepare_web_content_message(m_core, client_id.value(), bytes, attachments);
    });
}

bool CompositorState::is_web_content_message_ready(WebContentClientId client_id, i32 message_id) const
{
    return !prepares_web_content_message(message_id)
        || RustFFI::compositor_core_has_prepared_web_content_message(m_core, client_id.value());
}

IPC::RawMessage::OutcomeInRust CompositorState::handle_message_from_presentation(PresentationId presentation_id, IPC::RawMessage& message)
{
    return message.hand_to_rust([&](IPC::FfiRawMessage raw_message) {
        RustFFI::compositor_core_handle_presentation_message(m_core, presentation_id.value(), raw_message, now_nanoseconds());
    });
}

IPC::RawMessage::OutcomeInRust CompositorState::handle_message_from_control(IPC::RawMessage& message)
{
    return message.hand_to_rust([&](IPC::FfiRawMessage raw_message) {
        RustFFI::compositor_core_handle_control_message(m_core, raw_message, now_nanoseconds());
    });
}

IPC::RawMessage::OutcomeInRust CompositorState::handle_message_from_render_clock(WebContentClientId client_id, IPC::RawMessage& message)
{
    return message.hand_to_rust([&](IPC::FfiRawMessage raw_message) {
        RustFFI::compositor_core_handle_render_clock_message(m_core, client_id.value(), raw_message, now_nanoseconds());
    });
}

CompositorState::PresentedContext::PresentedContext(CompositorState& state, ConnectionFromWebContent& web_content_client, OwnedCanvasSurfaces canvas_surfaces)
    : web_content_client(web_content_client)
    , raster_targets(canvas_surfaces)
    , page_painter_resources(state.m_skia_backend_context, raster_targets.fonts(), raster_targets.raster_cache(), &raster_targets.image_frames(), &raster_targets.canvas_surfaces(), [&state, &web_content_client](Media::VideoSinkHandle handle) { return state.current_video_frame(web_content_client, handle); }, [&state](u64 handle, Gfx::IntSize drawn_size) { return state.external_surface_content_for_frame(handle, drawn_size); })
    , overlay_painter_resources(state.m_skia_backend_context, raster_targets.overlay_fonts(), raster_targets.overlay_raster_cache())
{
}

CompositorState::~CompositorState()
{
#ifdef USE_DIRECTX
    m_gpu_completion_fence = nullptr;
#endif
    if (m_gpu_completion_timer) {
        m_gpu_completion_timer->on_timeout = {};
        m_gpu_completion_timer->stop();
    }
    m_client_work_queue_wake->clear();
    RustFFI::compositor_core_destroy(m_core);
}

WebContentClientId CompositorState::register_web_content_client(ConnectionFromWebContent& client)
{
    WebContentClientId client_id { m_next_web_content_client_id++ };
    m_web_content_clients.set(client_id, &client);
    RustFFI::compositor_core_register_web_content_client(m_core, client_id.value());
    return client_id;
}

ConnectionFromWebContent* CompositorState::web_content_client_if_present(WebContentClientId client_id) const
{
    return m_web_content_clients.get(client_id).value_or(nullptr);
}

ConnectionFromPresentation* CompositorState::presentation_if_present(PresentationId presentation_id) const
{
    return m_presentations_by_id.get(presentation_id).value_or(nullptr);
}

PresentationId CompositorState::register_presentation(ConnectionFromPresentation& presentation, RustFFI::FfiPresentationCapabilities const& capabilities)
{
    PresentationId presentation_id { m_next_presentation_id++ };
    m_presentations_by_id.set(presentation_id, &presentation);
    RustFFI::compositor_core_register_presentation(m_core, presentation_id.value(), &capabilities);
    return presentation_id;
}

void CompositorState::unregister_presentation(ConnectionFromPresentation& presentation)
{
    RustFFI::compositor_core_unregister_presentation(m_core, presentation.presentation_id().value(), now_nanoseconds());
    m_presentations_by_id.remove(presentation.presentation_id());
}

ConnectionFromPresentation* CompositorState::presentation_for_context(Web::CompositorContextId context_id) const
{
    u64 presentation_id = 0;
    if (!RustFFI::compositor_core_bound_presentation(m_core, context_id.value(), &presentation_id))
        return nullptr;
    return presentation_if_present(PresentationId { presentation_id });
}

CompositorState::ContextOwnerCheckResult CompositorState::check_context_owner(Web::CompositorContextId context_id, WebContentClientId client)
{
    return RustFFI::compositor_core_check_context_owner(m_core, context_id.value(), client.value());
}

void CompositorState::destroy_contexts_for_web_content_client(ConnectionFromWebContent& client)
{
    RustFFI::compositor_core_forget_web_content_client(m_core, client.web_content_client_id().value());
    Vector<Web::CompositorContextId> context_ids;
    for (auto& context : m_presented_contexts) {
        if (context.value->web_content_client.web_content_client_id() == client.web_content_client_id())
            context_ids.append(context.key);
    }

    for (auto context_id : context_ids) {
        destroy_context(context_id);
    }

    m_video_sink_states.remove(&client);
    m_animated_images.remove(&client);
    m_staged_rasterizations.remove(client.web_content_client_id());

    m_placeholder_canvases.remove_all_matching([&](auto canvas_id, auto const& placeholder) {
        if (placeholder.owner != &client)
            return false;
        m_canvas_surface_registry.remove_canvas_surface(canvas_id);
        return true;
    });

    // A process that goes away paints nothing more, and is told of nothing, so the screenshots of its contexts fail.
    m_screenshot_preparations.remove_all_matching([&](auto, auto const& preparation) {
        return preparation.requester == client.web_content_client_id();
    });
    Vector<Compositing::ScreenshotRequestId> failed_screenshots;
    for (auto const& [request_id, screenshot_client] : m_requested_screenshots) {
        if (screenshot_client == client.web_content_client_id())
            failed_screenshots.append(request_id);
    }
    for (auto const& [_, screenshot] : m_pending_screenshots) {
        if (screenshot.frame.client == client.web_content_client_id())
            failed_screenshots.append(screenshot.frame.request_id);
    }
    Vector<u64> preparations_awaiting_client;
    for (auto& [preparation_id, preparation] : m_screenshot_preparations) {
        if (preparation.awaited_painters.remove(client.web_content_client_id()))
            preparations_awaiting_client.append(preparation_id);
    }
    m_web_content_clients.remove(client.web_content_client_id());
    for (auto request_id : failed_screenshots)
        cancel_screenshot(request_id);
    for (auto preparation_id : preparations_awaiting_client)
        finish_screenshot_preparation_if_done(preparation_id);
    paint_screenshots_whose_sinks_have_caught_up();
}

CompositorState::PlaceholderCanvasAllocation CompositorState::allocate_placeholder_canvas(ConnectionFromWebContent& client, Gfx::IntSize size)
{
    auto canvas_id = m_canvas_surface_registry.allocate_canvas_id();
    auto secret = get_random<u64>();
    m_placeholder_canvases.set(canvas_id, { .owner = &client, .secret = secret, .presented_surfaces = {}, .surface = nullptr, .size = size, .origin_clean = true });
    return { canvas_id, secret };
}

void CompositorState::release_placeholder_canvas(ConnectionFromWebContent& client, Compositing::CanvasId canvas_id)
{
    auto it = m_placeholder_canvases.find(canvas_id);
    if (it == m_placeholder_canvases.end() || it->value.owner != &client)
        return;
    m_placeholder_canvases.remove(it);
    m_canvas_surface_registry.remove_canvas_surface(canvas_id);
    RustFFI::compositor_core_canvas_was_destroyed(m_core, client.web_content_client_id().value(), canvas_id.value());
}

void CompositorState::commit_placeholder_canvas(Compositing::CanvasId canvas_id, u64 secret, RefPtr<Gfx::PaintingSurface> source_surface, Gfx::IntSize size, bool origin_clean)
{
    auto it = m_placeholder_canvases.find(canvas_id);
    if (it == m_placeholder_canvases.end() || it->value.secret != secret)
        return;

    auto& placeholder = it->value;
    if (source_surface) {
        auto presented_surface_or_error = placeholder.presented_surfaces.surface_for_next_content(source_surface->size(), m_skia_backend_context);
        if (presented_surface_or_error.is_error()) {
            dbgln("Unable to commit a placeholder canvas: {}", presented_surface_or_error.error());
            return;
        }
        auto presented_surface = presented_surface_or_error.release_value();
        presented_surface->painting_surface().copy_from_surface(*source_surface);
        placeholder.surface = presented_surface->painting_surface();
        m_canvas_surface_registry.set_canvas_surface(placeholder.owner->canvas_surface_owner_id(), canvas_id, *presented_surface);
    } else {
        placeholder.surface = nullptr;
        m_canvas_surface_registry.remove_canvas_surface(canvas_id);
    }
    auto size_changed = exchange(placeholder.size, size) != size;
    auto origin_clean_changed = exchange(placeholder.origin_clean, origin_clean) != origin_clean;
    RustFFI::compositor_core_placeholder_canvas_was_committed(m_core, placeholder.owner->web_content_client_id().value(), canvas_id.value(), now_nanoseconds());

    if (size_changed || origin_clean_changed)
        placeholder.owner->async_placeholder_canvas_committed(canvas_id, size, origin_clean);
}

CompositorState::PlaceholderCanvasPixels CompositorState::read_placeholder_canvas_pixels(ConnectionFromWebContent& client, Compositing::CanvasId canvas_id, Gfx::IntRect rect)
{
    auto it = m_placeholder_canvases.find(canvas_id);
    if (it == m_placeholder_canvases.end() || it->value.owner != &client)
        return {};
    auto& placeholder = it->value;
    if (!placeholder.surface)
        return { .pixels = {}, .origin_clean = placeholder.origin_clean };
    return { .pixels = CanvasHost::read_back_surface(*placeholder.surface, rect), .origin_clean = placeholder.origin_clean };
}

CompositorState::PlaceholderCanvas* CompositorState::placeholder_canvas_of(WebContentClientId client_id, Compositing::CanvasId canvas_id)
{
    auto it = m_placeholder_canvases.find(canvas_id);
    if (it == m_placeholder_canvases.end() || it->value.owner != web_content_client_if_present(client_id))
        return nullptr;
    return &it->value;
}

Optional<Gfx::IntSize> CompositorState::placeholder_canvas_size_for_capture(WebContentClientId client_id, Compositing::CanvasId canvas_id)
{
    auto* placeholder = placeholder_canvas_of(client_id, canvas_id);
    if (!placeholder)
        return {};
    // NB: The owner hears that a frame committed from another process tainted the placeholder only after the commit.
    if (!placeholder->origin_clean)
        return {};
    return placeholder->surface ? placeholder->surface->size() : placeholder->size;
}

Optional<Gfx::IntSize> CompositorState::read_back_placeholder_canvas_for_capture(WebContentClientId client_id, Compositing::CanvasId canvas_id, Bytes pixels)
{
    auto* placeholder = placeholder_canvas_of(client_id, canvas_id);
    if (!placeholder || !placeholder->origin_clean)
        return {};
    if (placeholder->surface)
        return CanvasHost::read_back_surface_into(*placeholder->surface, placeholder->surface->rect(), Gfx::AlphaType::Premultiplied, {}, pixels);
    auto size = placeholder->size;
    if (size.is_empty())
        return {};
    auto byte_count = static_cast<size_t>(size.width()) * static_cast<size_t>(size.height()) * sizeof(u32);
    if (byte_count > pixels.size())
        return {};
    pixels.trim(byte_count).fill(0);
    return size;
}

RefPtr<Compositing::RegisteredImageFrame> CompositorState::registered_image_frame_of(WebContentClientId client_id, Compositing::ImageFrameResourceId image_frame_id) const
{
    auto* client = web_content_client_if_present(client_id);
    if (!client)
        return nullptr;
    return client->registered_image_frames().image_frame(image_frame_id);
}

Optional<Gfx::IntSize> CompositorState::image_frame_size_for_capture(WebContentClientId client_id, Compositing::ImageFrameResourceId image_frame_id) const
{
    if (auto image_frame = registered_image_frame_of(client_id, image_frame_id))
        return image_frame->frame().size();
    return {};
}

Optional<Gfx::IntSize> CompositorState::read_image_frame_for_capture(WebContentClientId client_id, Compositing::ImageFrameResourceId image_frame_id, Bytes pixels) const
{
    if (auto image_frame = registered_image_frame_of(client_id, image_frame_id))
        return CanvasHost::read_image_frame_into(image_frame->frame(), pixels);
    return {};
}

void CompositorState::create_context(Web::CompositorContextId context_id, Optional<u64> page_id, ConnectionFromWebContent& web_content_client)
{
    m_presented_contexts.ensure(context_id, [&] {
        return make<PresentedContext>(*this, web_content_client, OwnedCanvasSurfaces { m_canvas_surface_registry, web_content_client.canvas_surface_owner_id() });
    });
    RustFFI::compositor_core_create_context(m_core, context_id.value(), page_id.has_value(), page_id.value_or(0), web_content_client.web_content_client_id().value(), now_nanoseconds());
}

void CompositorState::destroy_context(Web::CompositorContextId context_id)
{
    VERIFY(presented_context_if_present(context_id));
    RustFFI::compositor_core_destroy_context(m_core, context_id.value(), now_nanoseconds());
    m_presented_contexts.remove(context_id);
    update_unpainted_video_update_scheduling();
}

bool CompositorState::describe_display_list_fonts(Web::CompositorContextId context_id, ReadonlySpan<Compositing::DisplayListFontDescription> fonts, Compositing::RegisteredTypefaces const& registered_typefaces)
{
    return presented_context(context_id).raster_targets.describe_display_list_fonts(fonts, registered_typefaces);
}

CompositorState::VideoSinkState* CompositorState::video_sink_state(ConnectionFromWebContent& client, Media::VideoSinkHandle handle)
{
    auto client_sinks = m_video_sink_states.get(&client);
    if (!client_sinks.has_value())
        return nullptr;
    auto sink_state = client_sinks->get(handle);
    if (!sink_state.has_value())
        return nullptr;
    return &sink_state.value();
}

Optional<RetainedVideoFrame> CompositorState::current_video_frame(ConnectionFromWebContent& client, Media::VideoSinkHandle handle)
{
    auto* sink_state = video_sink_state(client, handle);
    if (!sink_state || !sink_state->sink)
        return {};
    return sink_state->sink->current_frame();
}

void CompositorState::add_video_sink(ConnectionFromWebContent& client, Media::VideoSinkHandle handle)
{
    auto& sinks = m_video_sink_states.ensure(&client, [] { return HashMap<Media::VideoSinkHandle, VideoSinkState> {}; });
    if (sinks.contains(handle))
        return;
    sinks.set(handle, VideoSinkState { .sink = nullptr, .requires_updates = false, .was_ticking = false, .published_frame_is_up_to_date = false, .up_to_date_request_token = {} });
    client.create_video_edge(handle);
}

void CompositorState::create_video_edges(ConnectionFromWebContent& client)
{
    auto client_sinks = m_video_sink_states.get(&client);
    if (!client_sinks.has_value())
        return;
    for (auto& sink_entry : *client_sinks)
        client.create_video_edge(sink_entry.key);
}

void CompositorState::remove_video_sink(ConnectionFromWebContent& client, Media::VideoSinkHandle handle)
{
    if (auto client_sinks = m_video_sink_states.get(&client); client_sinks.has_value()) {
        // The client gave up on the sink, so it isn't waiting for it either.
        if (auto sink_state = client_sinks->get(handle); sink_state.has_value() && sink_state->up_to_date_request_token.has_value())
            client.async_video_sink_is_up_to_date(*sink_state->up_to_date_request_token);
        client_sinks->remove(handle);
    }
    client.release_video_edge(handle);
    paint_screenshots_whose_sinks_have_caught_up();
}

void CompositorState::video_sink_freshness_changed(ConnectionFromWebContent& client, Media::VideoSinkHandle handle)
{
    auto* sink_state = video_sink_state(client, handle);
    if (!sink_state || !sink_state->sink)
        return;
    auto is_ticking = sink_state->sink->is_ticking();
    if (is_ticking != exchange(sink_state->was_ticking, is_ticking)) {
        if (is_ticking)
            present_contexts_drawing_video_sink(client, handle);
        update_unpainted_video_update_scheduling();
    }
    publish_video_sink_freshness(client, handle, *sink_state);
}

void CompositorState::publish_video_sink_freshness(ConnectionFromWebContent& client, Media::VideoSinkHandle handle, VideoSinkState& sink_state)
{
    // Whatever changed the sink's frame may also have finished a screenshot's wait for it.
    paint_screenshots_whose_sinks_have_caught_up();

    auto frame_is_up_to_date = sink_state.sink && sink_state.sink->frame_is_up_to_date();
    if (frame_is_up_to_date != sink_state.published_frame_is_up_to_date) {
        sink_state.published_frame_is_up_to_date = frame_is_up_to_date;
        client.video_sink_frame_freshness_changed(handle, frame_is_up_to_date);
    }
    if (!frame_is_up_to_date)
        return;
    if (auto token = exchange(sink_state.up_to_date_request_token, {}); token.has_value())
        client.async_video_sink_is_up_to_date(*token);
}

void CompositorState::bring_video_sink_up_to_date(ConnectionFromWebContent& client, Media::VideoSinkHandle handle, u64 token)
{
    auto* sink_state = video_sink_state(client, handle);
    if (!sink_state || (sink_state->sink && sink_state->sink->frame_is_up_to_date())) {
        client.async_video_sink_is_up_to_date(token);
        return;
    }
    if (auto superseded_token = exchange(sink_state->up_to_date_request_token, token); superseded_token.has_value())
        client.async_video_sink_is_up_to_date(*superseded_token);
}

// The sink's owner decides on ticking, and the sink hears of it across its edge. A sink with no edge yet cannot be
// ticked, which can only delay ticking rather than stop it.
bool CompositorState::video_sink_updates_are_needed(VideoSinkState const& sink_state)
{
    return sink_state.sink != nullptr && sink_state.sink->is_ticking();
}

void CompositorState::on_video_sink_ready(ConnectionFromWebContent& client, Media::VideoSinkHandle handle, NonnullOwnPtr<VideoPresentationSink> sink)
{
    auto* sink_state = video_sink_state(client, handle);
    if (!sink_state)
        return;
    sink_state->sink = move(sink);
    present_contexts_drawing_video_sink(client, handle);
    update_unpainted_video_update_scheduling();
    publish_video_sink_freshness(client, handle, *sink_state);
}

void CompositorState::apply_video_sink_effect(ConnectionFromWebContent& client, Media::VideoSinkHandle handle, VideoSinkEffect effect)
{
    switch (effect) {
    case VideoSinkEffect::PresentNeeded:
        video_sink_present_needed(client, handle);
        return;
    case VideoSinkEffect::FreshnessChanged:
        video_sink_freshness_changed(client, handle);
        return;
    }
    VERIFY_NOT_REACHED();
}

void CompositorState::video_sink_present_needed(ConnectionFromWebContent& client, Media::VideoSinkHandle handle)
{
    auto* sink_state = video_sink_state(client, handle);
    if (sink_state && sink_state->sink)
        client.video_sink_presented_frame(handle, sink_state->sink->current_frame(), sink_state->sink->take_frame_counts());
    present_contexts_drawing_video_sink(client, handle);
    update_unpainted_video_update_scheduling();
    if (sink_state)
        publish_video_sink_freshness(client, handle, *sink_state);
}

void CompositorState::update_unpainted_video_update_scheduling()
{
    for (auto& client_entry : m_video_sink_states) {
        for (auto& sink_entry : client_entry.value) {
            auto& sink_state = sink_entry.value;
            if (!video_sink_updates_are_needed(sink_state))
                continue;
            if (!video_sink_is_painted_by_any_context(client_entry.key, sink_entry.key)) {
                schedule_unpainted_video_updates();
                return;
            }
        }
    }
}

void CompositorState::add_animated_image(ConnectionFromWebContent& client, Compositing::ImageFrameResourceId id, AnimatedImage::Description description)
{
    m_animated_images.ensure(&client).set(id.value(), make<AnimatedImage>(move(description)));
}

void CompositorState::remove_animated_image(ConnectionFromWebContent& client, Compositing::ImageFrameResourceId id)
{
    if (auto images = m_animated_images.find(&client); images != m_animated_images.end())
        images->value.remove(id.value());
}

AnimatedImage* CompositorState::animated_image_mutable(ConnectionFromWebContent& client, Compositing::ImageFrameResourceId id)
{
    auto images = m_animated_images.find(&client);
    if (images == m_animated_images.end())
        return nullptr;
    auto image = images->value.find(id.value());
    return image == images->value.end() ? nullptr : image->value.ptr();
}

AnimatedImage const* CompositorState::animated_image(ConnectionFromWebContent& client, Compositing::ImageFrameResourceId id) const
{
    return const_cast<CompositorState*>(this)->animated_image_mutable(client, id);
}

AnimatedImage* CompositorState::animated_image_with_session(ConnectionFromWebContent& client, i64 session_id)
{
    auto images = m_animated_images.find(&client);
    if (images == m_animated_images.end())
        return nullptr;
    for (auto& image : images->value) {
        if (image.value->session_id() == session_id)
            return image.value.ptr();
    }
    return nullptr;
}

void CompositorState::start_animated_image(ConnectionFromWebContent& client, Compositing::ImageFrameResourceId id)
{
    if (auto* image = animated_image_mutable(client, id)) {
        image->start(MonotonicTime::now());
        schedule_animated_image_update({});
    }
}

void CompositorState::stop_animated_image(ConnectionFromWebContent& client, Compositing::ImageFrameResourceId id)
{
    if (auto* image = animated_image_mutable(client, id))
        image->stop();
}

void CompositorState::animated_image_frames_decoded(ConnectionFromWebContent& client, i64 session_id, Vector<NonnullRefPtr<Gfx::Bitmap>> bitmaps)
{
    // NB: Frames that brought nothing new must wait for the next tick, or the same request would go out again at once.
    if (auto* image = animated_image_with_session(client, session_id); image && image->receive_frames(move(bitmaps)))
        update_animated_images();
}

void CompositorState::animated_image_decode_failed(ConnectionFromWebContent& client, i64 session_id)
{
    if (auto* image = animated_image_with_session(client, session_id))
        image->decoding_failed();
}

void CompositorState::animated_image_decoder_lost(ConnectionFromWebContent& client)
{
    if (auto images = m_animated_images.find(&client); images != m_animated_images.end()) {
        for (auto& image : images->value)
            image.value->lose_decoder();
    }
}

bool CompositorState::animated_image_is_drawn(ConnectionFromWebContent* client, Compositing::ImageFrameResourceId id)
{
    for (auto& [context_id, context] : m_presented_contexts) {
        if (context->web_content_client.web_content_client_id() == client->web_content_client_id() && context->raster_targets.image_frames().contains(id) && RustFFI::compositor_core_context_is_effectively_visible(m_core, context_id.value()))
            return true;
    }
    return false;
}

void CompositorState::show_animated_image_frame(ConnectionFromWebContent* client, Compositing::ImageFrameResourceId id, Gfx::DecodedImageFrame const& frame)
{
    for (auto& [context_id, context] : m_presented_contexts) {
        auto& image_frames = context->raster_targets.image_frames();
        if (context->web_content_client.web_content_client_id() != client->web_content_client_id() || !image_frames.contains(id))
            continue;
        // NB: Contexts that draw the image frame hold the same one, unless it was registered anew since one took it.
        auto& image_frame = image_frames.image_frame(id);
        if (!image_frame.frame().has_same_pixels_as(frame))
            image_frame.replace_pixels(frame);
        RustFFI::compositor_core_context_content_changed(m_core, context_id.value(), now_nanoseconds());
    }
}

void CompositorState::show_animated_image_frames_in(PresentedContext& context)
{
    auto images = m_animated_images.find(&context.web_content_client);
    if (images == m_animated_images.end())
        return;
    for (auto& image_entry : images->value) {
        Compositing::ImageFrameResourceId id { image_entry.key };
        auto const& frame = image_entry.value->shown_frame();
        auto& image_frames = context.raster_targets.image_frames();
        if (frame.has_value() && image_frames.contains(id) && !image_frames.image_frame(id).frame().has_same_pixels_as(*frame))
            image_frames.image_frame(id).replace_pixels(*frame);
    }
    // An image that nothing drew has been waiting for a context to draw it.
    if (!images->value.is_empty())
        schedule_animated_image_update({});
}

void CompositorState::update_animated_images()
{
    auto now = MonotonicTime::now();
    Optional<MonotonicTime> next_update;
    for (auto& client_entry : m_animated_images) {
        auto* client = client_entry.key;
        for (auto& image_entry : client_entry.value) {
            Compositing::ImageFrameResourceId id { image_entry.key };
            auto& image = *image_entry.value;

            // An image nothing shows costs nothing. It finds its place by the clock once something shows it again.
            if (!animated_image_is_drawn(client, id))
                continue;

            if (image.advance_to(now))
                show_animated_image_frame(client, id, *image.shown_frame());

            auto is_animating = image.is_animating(now);
            if (is_animating || image.shown_frame_index() != image.frame_index_at(now)) {
                if (auto request = image.take_frame_request(now); request.has_value())
                    client->request_animated_image_frames(*request);
            }
            if (is_animating) {
                auto next_frame_time = image.next_frame_time_after(now);
                if (!next_update.has_value() || next_frame_time < *next_update)
                    next_update = next_frame_time;
            }
        }
    }
    if (next_update.has_value())
        schedule_animated_image_update(*next_update - now);
}

void CompositorState::schedule_animated_image_update(AK::Duration delay)
{
    if (!m_animated_image_update_timer) {
        m_animated_image_update_timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(0), [this] {
            update_animated_images();
        });
    }
    m_animated_image_update_timer->restart(delay);
}

void CompositorState::present_contexts_drawing_video_sink(ConnectionFromWebContent& client, Media::VideoSinkHandle handle)
{
    for (auto& [context_id, context] : m_presented_contexts) {
        if (context->web_content_client.web_content_client_id() != client.web_content_client_id() || !context->raster_targets.draws_video_sink(handle))
            continue;
        // NB: While the video sinks are updated for a display tick, the tick presents the contexts it is told about.
        if (m_contexts_with_new_video_frames)
            m_contexts_with_new_video_frames->append(context_id.value());
        else
            RustFFI::compositor_core_context_content_changed(m_core, context_id.value(), now_nanoseconds());
    }
}

// NB: Unlike a video frame, a commit arrives from its producer between display ticks, never while the video sinks are
//     updated for one, so each context that draws the surface is presented on its own.
void CompositorState::present_contexts_drawing_external_surface(u64 handle)
{
    for (auto& [context_id, context] : m_presented_contexts) {
        if (context->raster_targets.draws_external_surface(handle))
            RustFFI::compositor_core_context_content_changed(m_core, context_id.value(), now_nanoseconds());
    }
}

CompositorState::ExternalSurface* CompositorState::external_surface_of(ConnectionFromExternalSurfaceProducer& producer, u64 handle)
{
    auto surface = m_external_surfaces.find(handle);
    if (surface == m_external_surfaces.end() || surface->value.producer != &producer)
        return nullptr;
    return &surface->value;
}

u64 CompositorState::create_external_surface(ConnectionFromExternalSurfaceProducer& producer, StringView app_id)
{
    auto handle = external_surface_handle_for_app_id(app_id);
    if (m_external_surfaces.contains(handle))
        return 0;
    ExternalSurface surface;
    surface.producer = &producer;
    m_external_surfaces.set(handle, move(surface));
    // NB: A page that already draws the app ID, or waits on a size for it, asks for frames of that size. The producer
    //     hears of it once it knows the handle.
    Core::deferred_invoke([self = NonnullRefPtr { *this }, handle] {
        auto surface = self->m_external_surfaces.find(handle);
        if (surface == self->m_external_surfaces.end())
            return;
        Optional<Gfx::IntSize> size;
        if (auto drawn_size = self->m_external_surface_drawn_sizes.find(handle); drawn_size != self->m_external_surface_drawn_sizes.end())
            size = drawn_size->value;
        for (auto const& request : self->m_external_surface_configure_requests) {
            if (request.handle == handle)
                size = request.size;
        }
        if (size.has_value())
            self->send_external_surface_configure(handle, surface->value, *size);
    });
    return handle;
}

u64 CompositorState::create_external_child_surface(ConnectionFromExternalSurfaceProducer& producer)
{
    // NB: A child's handle is never an app ID's, which has its top bit clear here, and never comes back.
    u64 handle = 0;
    do {
        handle = (1ull << 63) | m_next_external_child_surface_handle++;
    } while (m_external_surfaces.contains(handle));
    ExternalSurface surface;
    surface.producer = &producer;
    surface.is_child = true;
    m_external_surfaces.set(handle, move(surface));
    return handle;
}

ErrorOr<void> CompositorState::set_external_surface_children(ConnectionFromExternalSurfaceProducer& producer, u64 handle, Vector<ExternalSurfaceChild> children)
{
    auto* surface = external_surface_of(producer, handle);
    VERIFY(surface);
    if (children.size() > maximum_external_surface_children)
        return Error::from_string_literal("More children than a surface may have");
    // How deep the surface is nested, and how deep a child's own children go.
    size_t depth = 0;
    for (auto at = handle; depth <= maximum_external_surface_nesting;) {
        auto found = m_external_surfaces.find(at);
        if (found == m_external_surfaces.end() || !found->value.parent.has_value())
            break;
        at = *found->value.parent;
        ++depth;
    }
    auto nesting_under = [&](auto& self, u64 of, size_t level) -> size_t {
        auto found = m_external_surfaces.find(of);
        if (found == m_external_surfaces.end() || level > maximum_external_surface_nesting)
            return 0;
        size_t deepest = 0;
        for (auto const& child : found->value.next_children)
            deepest = max(deepest, 1 + self(self, child.handle, level + 1));
        return deepest;
    };
    HashTable<u64> listed;
    for (auto const& child : children) {
        if (!is_valid_external_surface_child_place(child.place))
            return Error::from_string_literal("A child's place is not a size, or lies too far away");
        if (child.handle == handle)
            return Error::from_string_literal("A surface cannot be its own child");
        auto* child_surface = external_surface_of(producer, child.handle);
        if (!child_surface)
            return Error::from_string_literal("A child is not a surface of the producer");
        if (!child_surface->is_child)
            return Error::from_string_literal("A child is a surface that an <app> draws");
        if (child_surface->parent.has_value() && *child_surface->parent != handle)
            return Error::from_string_literal("A child is the child of another surface");
        if (listed.set(child.handle) != HashSetResult::InsertedNewEntry)
            return Error::from_string_literal("A child is listed twice");
        // NB: The surface is a child of the child, or of one of its children, if it lies under the child.
        for (auto at = handle;;) {
            auto found = m_external_surfaces.find(at);
            if (found == m_external_surfaces.end() || !found->value.parent.has_value())
                break;
            if (*found->value.parent == child.handle)
                return Error::from_string_literal("A child holds the surface");
            at = *found->value.parent;
        }
        if (depth + 1 + nesting_under(nesting_under, child.handle, 0) > maximum_external_surface_nesting)
            return Error::from_string_literal("Children nest deeper than they may");
    }
    for (auto const& old_child : surface->next_children) {
        if (auto found = m_external_surfaces.find(old_child.handle); found != m_external_surfaces.end() && found->value.parent == handle)
            found->value.parent = {};
    }
    for (auto const& child : children)
        m_external_surfaces.find(child.handle)->value.parent = handle;
    surface->next_children = move(children);
    return {};
}

void CompositorState::remove_external_surface(u64 handle)
{
    auto root = external_surface_root(handle);
    if (auto removed = m_external_surfaces.find(handle); removed != m_external_surfaces.end() && removed->value.parent.has_value()) {
        if (auto parent = m_external_surfaces.find(*removed->value.parent); parent != m_external_surfaces.end())
            parent->value.next_children.remove_all_matching([handle](auto const& child) { return child.handle == handle; });
    }
    for (auto& [other_handle, other] : m_external_surfaces) {
        if (other.parent == handle)
            other.parent = {};
    }
    m_external_surfaces.remove(handle);
    if (root != handle)
        present_contexts_drawing_external_surface(root);
    // NB: Whatever a frame drew of the surface is of no one's concern once it is gone, and a later surface may get its
    //     handle.
    m_external_surfaces_drawn_since_submit.remove(handle);
    for (auto& [token, draws] : m_external_surfaces_drawn_by_frames_in_flight)
        draws.remove_all_matching([handle](auto const& draw) { return draw.handle == handle; });
    for (auto& [context_id, context] : m_presented_contexts)
        context->raster_targets.raster_cache().forget_external_surface(handle);
    present_contexts_drawing_external_surface(handle);
}

bool CompositorState::destroy_external_surface(ConnectionFromExternalSurfaceProducer& producer, u64 handle)
{
    if (!external_surface_of(producer, handle))
        return false;
    remove_external_surface(handle);
    return true;
}

size_t CompositorState::external_surface_count_of(ConnectionFromExternalSurfaceProducer& producer) const
{
    size_t count = 0;
    for (auto const& [handle, surface] : m_external_surfaces) {
        if (surface.producer == &producer)
            ++count;
    }
    return count;
}

size_t CompositorState::external_surface_buffer_count(ConnectionFromExternalSurfaceProducer& producer, u64 handle)
{
    auto* surface = external_surface_of(producer, handle);
    return surface ? surface->buffers.size() : 0;
}

size_t CompositorState::external_surface_pending_commit_count(ConnectionFromExternalSurfaceProducer& producer, u64 handle)
{
    auto* surface = external_surface_of(producer, handle);
    return surface ? surface->pending_commits.size() : 0;
}

void CompositorState::destroy_external_surfaces_of(ConnectionFromExternalSurfaceProducer& producer)
{
    Vector<u64> handles;
    for (auto const& [handle, surface] : m_external_surfaces) {
        if (surface.producer == &producer)
            handles.append(handle);
    }
    for (auto handle : handles)
        remove_external_surface(handle);
}

bool CompositorState::add_external_surface_buffer(ConnectionFromExternalSurfaceProducer& producer, u64 handle, u64 buffer_id, NonnullRefPtr<Gfx::Bitmap> bitmap)
{
    auto* surface = external_surface_of(producer, handle);
    if (!surface || surface->buffers.contains(buffer_id))
        return false;
    surface->buffers.set(buffer_id, ExternalSurfaceBuffer { .bitmap = move(bitmap), .image = {}, .dmabuf = {} });
    return true;
}

ErrorOr<bool> CompositorState::add_external_surface_dmabuf(ConnectionFromExternalSurfaceProducer& producer, u64 handle, u64 buffer_id, Gfx::LinuxDmaBufHandle dmabuf, bool has_alpha)
{
    auto* surface = external_surface_of(producer, handle);
    if (!surface || surface->buffers.contains(buffer_id))
        return false;
    auto image = TRY(ExternalSurfaceImage::import(m_skia_backend_context, dmabuf, has_alpha));
    surface->buffers.set(buffer_id, ExternalSurfaceBuffer { .bitmap = {}, .image = move(image), .dmabuf = move(dmabuf) });
    return true;
}

bool CompositorState::remove_external_surface_buffer(ConnectionFromExternalSurfaceProducer& producer, u64 handle, u64 buffer_id)
{
    auto* surface = external_surface_of(producer, handle);
    if (!surface || !surface->buffers.remove(buffer_id))
        return false;
    surface->pending_commits.remove_all_matching([&](auto const& pending) { return pending.buffer_id == buffer_id; });
    if (surface->held.has_value() && surface->held->buffer_id == buffer_id)
        surface->held = {};
    // NB: A frame that still draws the buffer holds its pixels. The surface shows nothing until the next commit.
    if (surface->current_buffer_id == buffer_id) {
        surface->current_buffer_id = {};
        present_contexts_drawing_external_surface(handle);
    }
    return true;
}

ErrorOr<bool> CompositorState::commit_external_surface(ConnectionFromExternalSurfaceProducer& producer, u64 handle, u64 buffer_id, u64 commit_id, Optional<IPC::File> acquire_fence, u64 configure_id, Gfx::IntSize size, Gfx::IntRect crop)
{
    auto* surface = external_surface_of(producer, handle);
    if (!surface)
        return false;
    auto buffer = surface->buffers.find(buffer_id);
    if (buffer == surface->buffers.end())
        return false;
    auto buffer_size = buffer->value.bitmap ? buffer->value.bitmap->size() : buffer->value.dmabuf->size;
    // NB: An empty size, all zero, is the buffer's own; any other must be a size.
    if (size != Gfx::IntSize {} && !is_valid_external_surface_size(size))
        return Error::from_string_literal("The size the frame is drawn for is not a size");
    // NB: An empty crop, all zero, is the whole buffer, and so is a crop that does not lie in the buffer.
    if (crop != Gfx::IntRect {} && !external_surface_crop_lies_in(crop, buffer_size)) {
        dbgln("Compositor: Showing the whole buffer of an external surface, as its crop does not lie in it");
        crop = {};
    }
    buffer->value.is_held = true;
    auto fence = TRY(external_surface_acquire_fence(buffer->value.dmabuf, move(acquire_fence)));
    // NB: Commits become current in order, each once the GPU work that wrote its buffer is done.
    if (size.is_empty())
        size = buffer_size;
    PendingExternalSurfaceCommit pending { .buffer_id = buffer_id, .commit_id = commit_id, .fence = move(fence), .notifier = {}, .configure_id = configure_id, .size = size, .crop = crop, .children = surface->next_children };
    if (pending.fence.has_value() && !external_surface_fence_is_signaled(pending.fence->fd())) {
        pending.notifier = Core::Notifier::construct(pending.fence->fd(), Core::Notifier::Type::Read);
        pending.notifier->on_activation = [self = NonnullRefPtr { *this }, handle, notifier = pending.notifier.ptr()] {
            notifier->set_enabled(false);
            Core::deferred_invoke([self, handle] { self->apply_ready_external_surface_commits(handle); });
        };
    }
    surface->pending_commits.append(move(pending));
    apply_ready_external_surface_commits(handle);
    return true;
}

void CompositorState::apply_ready_external_surface_commits(u64 handle)
{
    auto surface_entry = m_external_surfaces.find(handle);
    if (surface_entry == m_external_surfaces.end())
        return;
    auto& surface = surface_entry->value;
    bool changed = false;
    while (!surface.pending_commits.is_empty()) {
        auto& pending = surface.pending_commits.first();
        if (pending.fence.has_value() && !external_surface_fence_is_signaled(pending.fence->fd()))
            break;
        auto buffer = surface.buffers.find(pending.buffer_id);
        if (buffer != surface.buffers.end()) {
            if (buffer->value.image)
                buffer->value.image->will_show_new_frame();
            // NB: The commit it replaces stays shown where a page still draws the surface at its size, until a commit
            //     of yet another size, or a frame that shows this one at its own size.
            if (surface.current_buffer_id.has_value() && surface.current_size != pending.size && surface.current_buffer_id != pending.buffer_id)
                surface.held = ExternalSurfaceShownCommit { .buffer_id = *surface.current_buffer_id, .size = surface.current_size, .generation = surface.generation, .commit_id = surface.commit_id, .crop = surface.current_crop, .children = surface.current_children };
            else if (surface.held.has_value() && (surface.held->size == pending.size || surface.held->buffer_id == pending.buffer_id))
                surface.held = {};
            surface.current_buffer_id = pending.buffer_id;
            surface.generation = m_next_external_surface_generation++;
            surface.commit_id = pending.commit_id;
            surface.current_size = pending.size;
            surface.current_crop = pending.crop;
            surface.current_children = move(pending.children);
            changed = true;
        }
        surface.pending_commits.take_first();
    }
    if (!changed)
        return;
    {
        // NB: The frame that shows the commit is drawn as soon as it may be (VSyncScheduler::schedule_for_external_surface).
        TemporaryChange scheduling_external_surface_frame { m_scheduling_external_surface_frame, true };
        present_contexts_drawing_external_surface(handle);
        // NB: A child is drawn by the <app> of the surface it is nested in.
        if (auto root = external_surface_root(handle); root != handle)
            present_contexts_drawing_external_surface(root);
    }
    // NB: The buffer that this commit replaces goes back to the producer at once unless a frame draws it.
    release_external_surface_buffers_out_of_use(handle, surface);
    answer_external_surface_configure_requests(handle);
}

Optional<CompositorState::ExternalSurfaceShownCommit> CompositorState::external_surface_commit_shown_at(u64 handle, Gfx::IntSize drawn_size) const
{
    auto surface = m_external_surfaces.find(handle);
    if (surface == m_external_surfaces.end() || !surface->value.current_buffer_id.has_value())
        return {};
    auto const& held = surface->value.held;
    if (surface->value.current_size != drawn_size && held.has_value() && held->size == drawn_size)
        return held;
    return ExternalSurfaceShownCommit { .buffer_id = *surface->value.current_buffer_id, .size = surface->value.current_size, .generation = surface->value.generation, .commit_id = surface->value.commit_id, .crop = surface->value.current_crop, .children = surface->value.current_children };
}

Optional<ExternalSurfaceContent> CompositorState::external_surface_content(u64 handle, Gfx::IntSize drawn_size)
{
    return external_surface_content_with_children(handle, drawn_size, false);
}

Optional<ExternalSurfaceContent> CompositorState::external_surface_content_for_frame(u64 handle, Gfx::IntSize drawn_size)
{
    return external_surface_content_with_children(handle, drawn_size, true);
}

Optional<ExternalSurfaceContent> CompositorState::external_surface_own_content(u64 handle, Gfx::IntSize drawn_size, bool for_frame)
{
    note_external_surface_drawn_size(handle, drawn_size);
    auto shown = external_surface_commit_shown_at(handle, drawn_size);
    if (!shown.has_value())
        return {};
    auto const& buffers = m_external_surfaces.find(handle)->value.buffers;
    auto buffer = buffers.find(shown->buffer_id);
    VERIFY(buffer != buffers.end());
    auto content = ExternalSurfaceContent { .bitmap = buffer->value.bitmap, .image = buffer->value.image, .generation = shown->generation, .crop = shown->crop, .layers = {} };
    if (!for_frame)
        return content;
    m_external_surfaces_drawn_since_submit.set(handle, ExternalSurfaceDraw { .handle = handle, .buffer_id = shown->buffer_id, .bitmap = content.bitmap, .image = content.image, .generation = content.generation, .commit_id = shown->commit_id });
    // NB: Once a frame shows the current commit at its own size, nothing waits on the held one any more. It goes back
    //     to the producer after the painting, once no frame reads it.
    auto& surface = m_external_surfaces.find(handle)->value;
    if (surface.held.has_value() && shown->generation == surface.generation && drawn_size == surface.current_size) {
        Core::deferred_invoke([self = NonnullRefPtr { *this }, handle, held_generation = surface.held->generation] {
            auto surface = self->m_external_surfaces.find(handle);
            if (surface == self->m_external_surfaces.end() || !surface->value.held.has_value() || surface->value.held->generation != held_generation)
                return;
            surface->value.held = {};
            self->release_external_surface_buffers_out_of_use(handle, surface->value);
        });
    }
    return content;
}

Optional<ExternalSurfaceContent> CompositorState::external_surface_content_with_children(u64 handle, Gfx::IntSize drawn_size, bool for_frame)
{
    auto content = external_surface_own_content(handle, drawn_size, for_frame);
    if (!content.has_value())
        return {};
    auto shown = *external_surface_commit_shown_at(handle, drawn_size);
    if (shown.children.is_empty())
        return content;
    // NB: The children of a child are those of the commit it shows now.
    auto children_of = [&](u64 of) -> ReadonlySpan<ExternalSurfaceChild> {
        if (of == handle)
            return shown.children.span();
        auto surface = m_external_surfaces.find(of);
        return surface == m_external_surfaces.end() ? ReadonlySpan<ExternalSurfaceChild> {} : surface->value.current_children.span();
    };
    auto buffer_size = content->bitmap ? content->bitmap->size() : m_external_surfaces.find(handle)->value.buffers.find(shown.buffer_id)->value.dmabuf->size;
    Gfx::IntRect picture { {}, content->crop.is_empty() ? buffer_size : content->crop.size() };
    for (auto const& layer : place_external_surface_layers(handle, picture, move(children_of))) {
        if (layer.handle == handle) {
            content->layers.append(ExternalSurfaceLayer { .bitmap = content->bitmap, .image = content->image, .handle = handle, .generation = content->generation, .crop = content->crop, .place = layer.place });
            continue;
        }
        // NB: A child is drawn at its place's size, which is the size its producer is asked for.
        auto child = external_surface_own_content(layer.handle, layer.place.size(), for_frame);
        if (!child.has_value())
            continue;
        content->layers.append(ExternalSurfaceLayer { .bitmap = child->bitmap, .image = child->image, .handle = layer.handle, .generation = child->generation, .crop = child->crop, .place = layer.place });
    }
    return content;
}

u64 CompositorState::external_surface_root(u64 handle) const
{
    for (size_t depth = 0; depth <= maximum_external_surface_nesting; ++depth) {
        auto surface = m_external_surfaces.find(handle);
        if (surface == m_external_surfaces.end() || !surface->value.parent.has_value())
            return handle;
        handle = *surface->value.parent;
    }
    return handle;
}

void CompositorState::note_external_surface_drawn_size(u64 handle, Gfx::IntSize size)
{
    // NB: A producer is asked only for sizes it can make buffers of.
    if (!is_valid_external_surface_size(size))
        return;
    auto& drawn_size = m_external_surface_drawn_sizes.ensure(handle);
    if (drawn_size == size)
        return;
    drawn_size = size;
    if (auto surface = m_external_surfaces.find(handle); surface != m_external_surfaces.end())
        send_external_surface_configure(handle, surface->value, size);
}

void CompositorState::send_external_surface_configure(u64 handle, ExternalSurface& surface, Gfx::IntSize size)
{
    if (surface.configured_size == size)
        return;
    surface.configured_size = size;
    surface.producer->async_configure(handle, size, ++surface.last_configure_id);
}

void CompositorState::forward_pointer_event_to_external_surface(u64 handle, u32 kind, Gfx::FloatPoint position, Gfx::FloatSize box_size, u32 button, u32 buttons, Gfx::FloatPoint wheel_delta)
{
    auto surface = m_external_surfaces.find(handle);
    if (surface == m_external_surfaces.end())
        return;
    surface->value.producer->async_pointer_event(handle, kind, position, box_size, evdev_code_for_mouse_button(button), buttons, wheel_delta);
}

void CompositorState::forward_key_event_to_external_surface(u64 handle, u32 key, bool pressed)
{
    auto surface = m_external_surfaces.find(handle);
    if (surface == m_external_surfaces.end())
        return;
    if (auto keycode = evdev_code_for_key(key); keycode != 0)
        surface->value.producer->async_key_event(handle, keycode, pressed);
}

void CompositorState::configure_external_surface(ConnectionFromWebContent& client, u64 request_id, u64 handle, Gfx::IntSize size, u32 timeout_ms)
{
    if (!is_valid_external_surface_size(size)) {
        client.async_external_surface_configured(request_id, false);
        return;
    }
    auto surface = m_external_surfaces.find(handle);
    if (surface != m_external_surfaces.end() && surface->value.current_buffer_id.has_value() && surface->value.current_size == size) {
        client.async_external_surface_configured(request_id, true);
        return;
    }
    auto timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(timeout_ms), [self = NonnullRefPtr { *this }, request_id, client = &client] {
        self->answer_external_surface_configure_request(request_id, client, false);
    });
    timer->start();
    m_external_surface_configure_requests.append({ .client = &client, .request_id = request_id, .handle = handle, .size = size, .timer = move(timer) });
    if (surface != m_external_surfaces.end())
        send_external_surface_configure(handle, surface->value, size);
}

void CompositorState::answer_external_surface_configure_requests(u64 handle)
{
    auto current_size = m_external_surfaces.find(handle)->value.current_size;
    Vector<ExternalSurfaceConfigureRequest> matched;
    for (auto const& request : m_external_surface_configure_requests) {
        if (request.handle == handle && request.size == current_size)
            matched.append(request);
    }
    for (auto const& request : matched)
        answer_external_surface_configure_request(request.request_id, request.client, true);
}

void CompositorState::answer_external_surface_configure_request(u64 request_id, ConnectionFromWebContent* client, bool matched)
{
    auto index = m_external_surface_configure_requests.find_first_index_if([&](auto const& request) { return request.client == client && request.request_id == request_id; });
    if (!index.has_value())
        return;
    auto request = m_external_surface_configure_requests.take(*index);
    request.timer->stop();
    client->async_external_surface_configured(request_id, matched);
}

void CompositorState::forget_external_surface_configure_requests_of(ConnectionFromWebContent& client)
{
    for (auto const& request : m_external_surface_configure_requests) {
        if (request.client == &client)
            request.timer->stop();
    }
    m_external_surface_configure_requests.remove_all_matching([&](auto const& request) { return request.client == &client; });
}

u64 CompositorState::external_surface_generation(u64 handle) const
{
    auto surface = m_external_surfaces.find(handle);
    if (surface == m_external_surfaces.end() || !surface->value.current_buffer_id.has_value())
        return 0;
    if (surface->value.current_children.is_empty())
        return surface->value.generation;
    // NB: Generations only grow, so a commit of any surface the surface draws makes this one newer.
    u64 newest = 0;
    auto children_of = [&](u64 of) -> ReadonlySpan<ExternalSurfaceChild> {
        auto found = m_external_surfaces.find(of);
        return found == m_external_surfaces.end() ? ReadonlySpan<ExternalSurfaceChild> {} : found->value.current_children.span();
    };
    Gfx::IntRect everywhere { -maximum_external_surface_side * 8, -maximum_external_surface_side * 8, maximum_external_surface_side * 16, maximum_external_surface_side * 16 };
    for (auto const& layer : place_external_surface_layers(handle, everywhere, move(children_of))) {
        if (auto found = m_external_surfaces.find(layer.handle); found != m_external_surfaces.end())
            newest = max(newest, found->value.generation);
    }
    return newest;
}

bool CompositorState::external_surface_buffer_is_drawn(u64 handle, u64 buffer_id) const
{
    auto draws = [&](ExternalSurfaceDraw const& draw) { return draw.handle == handle && draw.buffer_id == buffer_id; };
    // NB: A painting on the GPU reads the pixels when the frame that it is part of is submitted.
    if (auto draw = m_external_surfaces_drawn_since_submit.get(handle); draw.has_value() && draws(*draw))
        return true;
    for (auto const& [token, frame_draws] : m_external_surfaces_drawn_by_frames_in_flight) {
        if (frame_draws.first_matching(draws).has_value())
            return true;
    }
    return false;
}

void CompositorState::release_external_surface_buffers_out_of_use(u64 handle, ExternalSurface& surface)
{
    for (auto& [buffer_id, buffer] : surface.buffers) {
        if (!buffer.is_held || surface.current_buffer_id == buffer_id || (surface.held.has_value() && surface.held->buffer_id == buffer_id) || external_surface_buffer_is_drawn(handle, buffer_id)
            || surface.pending_commits.first_matching([&](auto const& pending) { return pending.buffer_id == buffer_id; }).has_value())
            continue;
        if (buffer.image)
            buffer.image->release_to_producer();
        buffer.is_held = false;
        surface.producer->async_buffer_released(handle, buffer_id);
    }
}

void CompositorState::external_surface_draws_finished(u64 gpu_work_token)
{
    auto draws = m_external_surfaces_drawn_by_frames_in_flight.take(gpu_work_token);
    if (!draws.has_value())
        return;
    for (auto const& draw : *draws) {
        auto surface = m_external_surfaces.find(draw.handle);
        VERIFY(surface != m_external_surfaces.end());
        if (draw.generation > surface->value.presented_generation) {
            surface->value.presented_generation = draw.generation;
            surface->value.producer->async_frame_presented(draw.handle, draw.commit_id);
        }
        release_external_surface_buffers_out_of_use(draw.handle, surface->value);
    }
}

bool CompositorState::video_sink_is_painted_by_any_context(ConnectionFromWebContent* client, Media::VideoSinkHandle handle) const
{
    for (auto const& [_, context] : m_presented_contexts) {
        if (context->web_content_client.web_content_client_id() == client->web_content_client_id() && context->raster_targets.draws_video_sink(handle))
            return true;
    }
    return false;
}

int CompositorState::unpainted_video_update_interval_ms() const
{
    return max(1, static_cast<int>(1000.0 / m_maximum_display_refresh_rate));
}

void CompositorState::set_maximum_display_refresh_rate(double refresh_rate)
{
    if (m_maximum_display_refresh_rate == refresh_rate)
        return;
    m_maximum_display_refresh_rate = refresh_rate;
    if (m_unpainted_video_update_timer)
        m_unpainted_video_update_timer->set_interval(AK::Duration::from_milliseconds(unpainted_video_update_interval_ms()));
}

void CompositorState::schedule_unpainted_video_updates()
{
    if (!m_unpainted_video_update_timer) {
        m_unpainted_video_update_timer = Core::Timer::create_repeating(AK::Duration::from_milliseconds(unpainted_video_update_interval_ms()), [this] {
            update_unpainted_video_sinks();
        });
    }
    if (!m_unpainted_video_update_timer->is_active())
        m_unpainted_video_update_timer->start();
}

void CompositorState::update_unpainted_video_sinks()
{
    if (update_all_video_sinks() == VideoSinkUpdateResult::NoUnpaintedSinkRequiresUpdates && m_unpainted_video_update_timer)
        m_unpainted_video_update_timer->stop();
}

CompositorState::VideoSinkUpdateResult CompositorState::update_all_video_sinks()
{
    auto now = MonotonicTime::now();
    auto result = VideoSinkUpdateResult::NoUnpaintedSinkRequiresUpdates;
    for (auto& client_entry : m_video_sink_states) {
        for (auto& sink_entry : client_entry.value) {
            auto& sink_state = sink_entry.value;
            auto is_painted = video_sink_is_painted_by_any_context(client_entry.key, sink_entry.key);
            sink_state.requires_updates = video_sink_updates_are_needed(sink_state)
                && sink_state.sink->update(now, [&](VideoSinkEffect effect) { apply_video_sink_effect(*client_entry.key, sink_entry.key, effect); }).may_require_updates;
            VideoSinkFrameCounts frame_counts;
            if (sink_state.sink)
                frame_counts = sink_state.sink->take_frame_counts();
            if (!frame_counts.is_zero())
                client_entry.key->video_sink_counted_frames(sink_entry.key, frame_counts);
            publish_video_sink_freshness(*client_entry.key, sink_entry.key, sink_state);
            if (!is_painted && sink_state.requires_updates)
                result = VideoSinkUpdateResult::UnpaintedSinkRequiresUpdates;
        }
    }
    return result;
}

bool CompositorState::context_video_sinks_require_updates(Web::CompositorContextId context_id)
{
    auto* context = presented_context_if_present(context_id);
    if (!context)
        return false;
    for (auto handle : context->raster_targets.drawn_video_sinks()) {
        if (auto* sink_state = video_sink_state(context->web_content_client, handle); sink_state && sink_state->requires_updates)
            return true;
    }
    return false;
}

void CompositorState::set_context_visibility(Web::CompositorContextId context_id, Compositing::ContextVisibility visibility)
{
    if (!presented_context_if_present(context_id))
        return;
    dbgln_if(COMPOSITOR_DEBUG, "[Compositor] Context {} is {}", context_id, visibility == Compositing::ContextVisibility::Visible ? "visible" : "hidden");
    // An image that was hidden finds its place by the clock again.
    if (RustFFI::compositor_core_set_visibility(m_core, context_id.value(), visibility == Compositing::ContextVisibility::Visible, now_nanoseconds()))
        schedule_animated_image_update({});
}

// How long a screenshot waits for the video sinks it draws to catch up to their clocks, after which it shows the frames
// they have.
static constexpr auto SCREENSHOT_VIDEO_SINK_LIMIT = AK::Duration::from_seconds(2);

void CompositorState::request_screenshot(Compositing::ScreenshotRequestId request_id, ConnectionFromWebContent& client)
{
    // The Browser asks for each screenshot once, and again only of a Compositor that has replaced the one it asked.
    VERIFY(!m_requested_screenshots.contains(request_id));
    m_requested_screenshots.set(request_id, client.web_content_client_id());
}

void CompositorState::screenshot_frame_ready(ConnectionFromWebContent& client, Compositing::ScreenshotRequestId request_id, Web::CompositorContextId context_id, Gfx::IntSize size, Gfx::IntPoint origin)
{
    // A screenshot the Browser didn't ask this client for, or one that it already named the frame of, is not taken.
    auto requested_client = m_requested_screenshots.get(request_id);
    if (!requested_client.has_value() || *requested_client != client.web_content_client_id())
        return;
    m_requested_screenshots.remove(request_id);

    auto is_owned = check_context_owner(context_id, client.web_content_client_id()) == ContextOwnerCheckResult::OwnedByClient;
    auto is_within_limits = !size.is_empty() && size.width() <= Web::maximum_screenshot_dimension && size.height() <= Web::maximum_screenshot_dimension;
    if (!is_owned || !is_within_limits) {
        finish_screenshot(request_id, {});
        return;
    }
    take_screenshot_of_frame({ client.web_content_client_id(), request_id, context_id, size, origin });
}

void CompositorState::cancel_screenshot(Compositing::ScreenshotRequestId request_id)
{
    if (m_requested_screenshots.remove(request_id)) {
        finish_screenshot(request_id, {});
        return;
    }
    for (auto& [screenshot_id, screenshot] : m_pending_screenshots) {
        if (screenshot.frame.request_id != request_id)
            continue;
        screenshot.deadline->stop();
        m_pending_screenshots.remove(screenshot_id);
        finish_screenshot(request_id, {});
        return;
    }
}

void CompositorState::finish_screenshot(Compositing::ScreenshotRequestId request_id, Optional<Gfx::ShareableBitmap> screenshot)
{
    if (on_screenshot_taken)
        on_screenshot_taken(request_id, move(screenshot));
}

void CompositorState::take_screenshot_of_frame(ScreenshotFrame frame)
{
    if (!presented_context_if_present(frame.context_id)) {
        finish_screenshot(frame.request_id, {});
        return;
    }
    auto bitmap_or_error = Gfx::Bitmap::create_shareable(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, frame.size);
    if (bitmap_or_error.is_error()) {
        finish_screenshot(frame.request_id, {});
        return;
    }
    auto target_bitmap = Gfx::ShareableBitmap { bitmap_or_error.release_value(), Gfx::ShareableBitmap::ConstructWithKnownGoodBitmap };

    PendingScreenshot screenshot { frame, move(target_bitmap), {}, {} };
    catch_up_newly_drawn_screenshot_sinks(screenshot);

    auto screenshot_id = m_next_pending_screenshot_id++;
    screenshot.deadline = Core::Timer::create_single_shot(SCREENSHOT_VIDEO_SINK_LIMIT, [this, screenshot_id] {
        paint_pending_screenshot(screenshot_id);
    });
    screenshot.deadline->start();
    m_pending_screenshots.set(screenshot_id, move(screenshot));
    paint_screenshots_whose_sinks_have_caught_up();
}

// The screenshot draws the video sinks of its context and of the contexts nested in it, which can change while it waits.
// Each sink is caught up once, as a sink that isn't ticking falls behind its clock again as soon as it plays on.
void CompositorState::catch_up_newly_drawn_screenshot_sinks(PendingScreenshot& screenshot)
{
    for (auto& sink : screenshot.sinks)
        sink.is_drawn = false;
    HashMap<Web::CompositorContextId, Vector<Web::CompositorContextId>> children;
    for (auto const& [child_id, _] : m_presented_contexts) {
        if (u64 parent_context_id = 0; RustFFI::compositor_core_parent_context(m_core, child_id.value(), &parent_context_id))
            children.ensure(Web::CompositorContextId { parent_context_id }).append(child_id);
    }
    HashTable<Web::CompositorContextId> visited;
    Vector<Web::CompositorContextId> to_visit { screenshot.frame.context_id };
    while (!to_visit.is_empty()) {
        auto id = to_visit.take_last();
        if (visited.set(id) != HashSetResult::InsertedNewEntry)
            continue;
        auto* context = presented_context_if_present(id);
        if (!context)
            continue;
        for (auto handle : context->raster_targets.scene_video_sinks()) {
            auto client_id = context->web_content_client.web_content_client_id();
            auto* sink_state = video_sink_state(context->web_content_client, handle);
            if (!sink_state)
                continue;
            auto index = screenshot.sinks.find_first_index_if([&](auto const& sink) { return sink.client == client_id && sink.handle == handle; });
            if (!index.has_value()) {
                index = screenshot.sinks.size();
                screenshot.sinks.append({ client_id, handle });
            }
            screenshot.sinks[*index].is_drawn = true;
            auto& screenshot_sink = screenshot.sinks[*index];
            // A sink found before its edge attached or its ticking was decided is caught up once it can be.
            if (screenshot_sink.was_asked_to_catch_up || !sink_state->sink || !sink_state->sink->ticking_is_decided())
                continue;
            screenshot_sink.was_asked_to_catch_up = true;
            if (!sink_state->sink->frame_is_up_to_date()) {
                sink_state->sink->catch_up_to_clock([&](VideoSinkEffect effect) {
                    apply_video_sink_effect(context->web_content_client, handle, effect);
                });
            }
        }
        if (auto child_ids = children.find(id); child_ids != children.end())
            to_visit.extend(child_ids->value);
    }
}

CompositorState::VideoSinkState* CompositorState::screenshot_sink_state(ScreenshotSink const& sink)
{
    auto* client = web_content_client_if_present(sink.client);
    if (!client)
        return nullptr;
    return video_sink_state(*client, sink.handle);
}

bool CompositorState::screenshot_sinks_have_caught_up(PendingScreenshot const& screenshot)
{
    return all_of(screenshot.sinks, [&](auto const& sink) {
        if (!sink.is_drawn)
            return true;
        // A sink without an edge, or one whose input has yet to start, has no frame to catch up.
        auto* sink_state = screenshot_sink_state(sink);
        return !sink_state || !sink_state->sink || !sink_state->sink->is_catching_up();
    });
}

// Painting may update the sinks, so it waits until whatever found them caught up is done with them.
void CompositorState::paint_screenshots_whose_sinks_have_caught_up()
{
    if (m_pending_screenshots.is_empty() || m_screenshot_check_is_scheduled)
        return;
    m_screenshot_check_is_scheduled = true;
    Core::deferred_invoke([self = NonnullRefPtr(*this)] {
        self->m_screenshot_check_is_scheduled = false;
        Vector<u64> screenshots_to_paint;
        for (auto& [screenshot_id, screenshot] : self->m_pending_screenshots) {
            self->catch_up_newly_drawn_screenshot_sinks(screenshot);
            if (self->screenshot_sinks_have_caught_up(screenshot))
                screenshots_to_paint.append(screenshot_id);
        }
        for (auto screenshot_id : screenshots_to_paint)
            self->paint_pending_screenshot(screenshot_id);
    });
}

void CompositorState::paint_pending_screenshot(u64 screenshot_id)
{
    auto screenshot = m_pending_screenshots.take(screenshot_id);
    if (!screenshot.has_value())
        return;
    screenshot->deadline->stop();

    auto const& frame = screenshot->frame;
    auto painted = false;
    if (presented_context_if_present(frame.context_id) && screenshot->target_bitmap.is_valid() && screenshot->target_bitmap.bitmap()) {
        auto target_surface = Gfx::PaintingSurface::wrap_bitmap(*screenshot->target_bitmap.bitmap());
        painted = RustFFI::compositor_core_paint_screenshot(m_core, frame.context_id.value(), target_surface.ptr(), frame.origin.x(), frame.origin.y(), now_nanoseconds());
    }

    Optional<Gfx::ShareableBitmap> taken_screenshot;
    if (painted)
        taken_screenshot = move(screenshot->target_bitmap);
    finish_screenshot(frame.request_id, move(taken_screenshot));
}

// How long a screenshot waits for the processes that paint its context's descendants. One whose script never yields
// keeps its connection open without answering, and the screenshot then goes ahead with the frames it last handed over.
static constexpr auto SCREENSHOT_PREPARATION_LIMIT = AK::Duration::from_seconds(10);

void CompositorState::prepare_remote_descendants_for_screenshot(ConnectionFromWebContent& client, Compositing::ScreenshotRequestId request_id, Web::CompositorContextId context_id)
{
    auto requested_client = m_requested_screenshots.get(request_id);
    auto is_requested = requested_client.has_value() && *requested_client == client.web_content_client_id();
    if (!is_requested || check_context_owner(context_id, client.web_content_client_id()) != ContextOwnerCheckResult::OwnedByClient) {
        client.async_remote_descendants_prepared_for_screenshot(request_id);
        return;
    }

    HashMap<Web::CompositorContextId, Vector<Web::CompositorContextId>> children;
    for (auto const& [child_id, _] : m_presented_contexts) {
        if (u64 parent_context_id = 0; RustFFI::compositor_core_parent_context(m_core, child_id.value(), &parent_context_id))
            children.ensure(Web::CompositorContextId { parent_context_id }).append(child_id);
    }

    // From the first context of a branch that another process owns on down, each process paints the contexts it owns
    // there, the client's included. Above that point, the client paints its own once they have.
    HashMap<WebContentClientId, Vector<Web::CompositorContextId>> contexts_by_painter;
    HashTable<Web::CompositorContextId> visited;
    Vector<Web::CompositorContextId> to_visit { context_id };
    HashTable<Web::CompositorContextId> below_another_process;
    while (!to_visit.is_empty()) {
        auto id = to_visit.take_last();
        if (visited.set(id) != HashSetResult::InsertedNewEntry)
            continue;
        auto context = m_presented_contexts.get(id);
        if (!context.has_value())
            continue;
        auto owner = (*context)->web_content_client.web_content_client_id();
        bool painted_by_owner = below_another_process.contains(id) || owner != client.web_content_client_id();
        if (painted_by_owner)
            contexts_by_painter.ensure(owner).append(id);
        auto child_ids = children.find(id);
        if (child_ids == children.end())
            continue;
        for (auto child_id : child_ids->value) {
            if (painted_by_owner)
                below_another_process.set(child_id);
            to_visit.append(child_id);
        }
    }

    if (contexts_by_painter.is_empty()) {
        client.async_remote_descendants_prepared_for_screenshot(request_id);
        return;
    }

    auto preparation_id = m_next_screenshot_preparation_id++;
    ScreenshotPreparation preparation { client.web_content_client_id(), request_id, {}, {} };
    for (auto const& [painter, _] : contexts_by_painter)
        preparation.awaited_painters.set(painter);
    preparation.deadline = Core::Timer::create_single_shot(SCREENSHOT_PREPARATION_LIMIT, [this, preparation_id] {
        finish_screenshot_preparation(preparation_id);
    });
    preparation.deadline->start();
    m_screenshot_preparations.set(preparation_id, move(preparation));
    for (auto const& [painter, context_ids] : contexts_by_painter) {
        if (auto* client = web_content_client_if_present(painter))
            client->async_paint_contexts_for_screenshot(preparation_id, context_ids);
    }
}

void CompositorState::did_paint_contexts_for_screenshot(ConnectionFromWebContent& painter, u64 preparation_id)
{
    auto preparation = m_screenshot_preparations.get(preparation_id);
    if (!preparation.has_value() || !preparation->awaited_painters.remove(painter.web_content_client_id()))
        return;
    finish_screenshot_preparation_if_done(preparation_id);
}

void CompositorState::finish_screenshot_preparation_if_done(u64 preparation_id)
{
    auto preparation = m_screenshot_preparations.get(preparation_id);
    if (!preparation.has_value() || !preparation->awaited_painters.is_empty())
        return;
    finish_screenshot_preparation(preparation_id);
}

void CompositorState::finish_screenshot_preparation(u64 preparation_id)
{
    auto finished = m_screenshot_preparations.take(preparation_id);
    if (!finished.has_value())
        return;
    if (finished->deadline)
        finished->deadline->stop();
    if (auto* requester = web_content_client_if_present(finished->requester))
        requester->async_remote_descendants_prepared_for_screenshot(finished->request_id);
}

Optional<Gfx::ShareableBitmap> CompositorState::take_frame_snapshot(Web::CompositorContextId context_id)
{
    if (!presented_context_if_present(context_id))
        return {};
    Gfx::IntSize frame_size;
    auto const* presented_surface = RustFFI::compositor_core_presented_frame_for_snapshot(m_core, context_id.value(), now_nanoseconds(), &frame_size);
    if (!presented_surface)
        return {};
    auto surface = adopt_ref(const_cast<Gfx::PaintingSurface&>(*presented_surface));

    auto bitmap_or_error = Gfx::Bitmap::create_shareable(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, frame_size);
    if (bitmap_or_error.is_error())
        return {};
    auto bitmap = bitmap_or_error.release_value();
    surface->read_into_bitmap(*bitmap);
    return Gfx::ShareableBitmap { move(bitmap), Gfx::ShareableBitmap::ConstructWithKnownGoodBitmap };
}

void CompositorState::presented_bitmap_ready_to_paint(Web::CompositorContextId context_id, i32 bitmap_id)
{
    if (!presented_context_if_present(context_id))
        return;
    RustFFI::compositor_core_presented_store_released(m_core, context_id.value(), bitmap_id, now_nanoseconds());
}

CompositorState::PresentedContext* CompositorState::presented_context_if_present(Web::CompositorContextId context_id)
{
    auto it = m_presented_contexts.find(context_id);
    if (it == m_presented_contexts.end())
        return nullptr;
    return it->value.ptr();
}

CompositorState::PresentedContext& CompositorState::presented_context(Web::CompositorContextId context_id)
{
    auto* context = presented_context_if_present(context_id);
    VERIFY(context);
    return *context;
}

static Compositing::RustFFI::CanvasAtStart canvas_at_start_of(RustFFI::TargetState const& state)
{
    auto matrix = Gfx::FloatMatrix4x4::identity();
    matrix[0, 0] = state.scale_x;
    matrix[1, 1] = state.scale_y;
    matrix[0, 3] = state.translate_x;
    matrix[1, 3] = state.translate_y;
    return { .matrix = matrix, .clip_bounds = state.device_clip, .allows_lcd_text = false };
}

Compositing::RustFFI::FfiRasterPainter CompositorState::begin_painting(Web::CompositorContextId context_id, Gfx::PaintingSurface& surface, RustFFI::TargetState const& target_state, RustFFI::PaintingResources resources, bool allows_lcd_text, float gain_map_headroom)
{
    auto& context = presented_context(context_id);
    auto const& painter_resources = [&]() -> PainterResources const& {
        switch (resources) {
        case RustFFI::PaintingResources::Page:
            return context.page_painter_resources;
        case RustFFI::PaintingResources::Overlays:
            return context.overlay_painter_resources;
        }
        VERIFY_NOT_REACHED();
    }();
    auto canvas_at_start = canvas_at_start_of(target_state);
    canvas_at_start.allows_lcd_text = allows_lcd_text && surface.canvas().getTopProps().pixelGeometry() != kUnknown_SkPixelGeometry;
    auto painter = make<SkiaPainter>(surface, canvas_at_start, painter_resources, PainterOptions { .gain_map_headroom = gain_map_headroom });
    auto raster_painter = painter->raster_painter();
    // The painter lives until the core ends the painting.
    (void)painter.leak_ptr();
    return raster_painter;
}

void CompositorState::end_painting(void* painter)
{
    (void)adopt_own(*static_cast<SkiaPainter*>(painter));
}

namespace {

// An image of a store that the Rust core holds until it publishes the store.
struct SharedImageToPublish {
    AK_ALLOC_WITH_KMALLOC;

    Gfx::SharedImage image;
};

}

bool CompositorState::create_store(Web::CompositorContextId context_id, RustFFI::StoreKind kind, Gfx::IntSize size, RustFFI::FfiNewStore& new_store)
{
    auto store_or_error = create_backing_store(kind, size, m_skia_backend_context);
    if (store_or_error.is_error()) {
        if (kind == RustFFI::StoreKind::ShownByWindowServer)
            dbgln("Compositor: Failed to allocate a store of context {} that a remote layer shows, which its presentation shows again: {}", context_id, store_or_error.error());
        return false;
    }
    auto store = store_or_error.release_value();
    new_store.surface = &store.surface.leak_ref();
    if (store.window_server_surface)
        new_store.window_server_surface = &store.window_server_surface.release_nonnull().leak_ref();
    if (store.shared_image_buffer) {
        new_store.shared_image_buffer = store.shared_image_buffer.leak_ptr();
        new_store.shared_image_buffer_is_in_use = [](void* buffer) { return shared_image_buffer_is_in_use(*static_cast<Gfx::SharedImageBuffer const*>(buffer)); };
        new_store.destroy_shared_image_buffer = [](void* buffer) { (void)adopt_own(*static_cast<Gfx::SharedImageBuffer*>(buffer)); };
    }
    if (store.shared_image.has_value()) {
        new_store.shared_image = make<SharedImageToPublish>(store.shared_image.release_value()).leak_ptr();
        new_store.destroy_shared_image = [](void* image) { (void)adopt_own(*static_cast<SharedImageToPublish*>(image)); };
    }
    return true;
}

void CompositorState::publish_stores(PresentationId presentation_id, Web::CompositorContextId context_id, bool added, ReadonlySpan<i32> bitmap_ids, ReadonlySpan<void*> images)
{
    Vector<Gfx::SharedImage> shared_images;
    shared_images.ensure_capacity(images.size());
    for (auto* image : images) {
        auto owned_image = adopt_own(*static_cast<SharedImageToPublish*>(image));
        shared_images.unchecked_append(move(owned_image->image));
    }
    auto* presentation = presentation_if_present(presentation_id);
    if (!presentation)
        return;
    Vector<i32> ids { bitmap_ids };
    if (added)
        presentation->async_did_add_backing_stores(context_id, move(ids), move(shared_images));
    else
        presentation->async_did_allocate_backing_stores(context_id, move(ids), move(shared_images));
}

void CompositorState::retire_published_stores(PresentationId presentation_id, Web::CompositorContextId context_id, ReadonlySpan<i32> bitmap_ids)
{
    if (auto* presentation = presentation_if_present(presentation_id))
        presentation->async_did_retire_backing_stores(context_id, Vector<i32> { bitmap_ids });
}

bool CompositorState::take_registered_image_frames(Web::CompositorContextId context_id, ReadonlySpan<u64> image_frame_ids)
{
    auto& context = presented_context(context_id);
    auto& image_frames = context.raster_targets.image_frames();
    auto image_frame_count_before = image_frames.size();
    bool holds_every_image_frame = image_frames.take_registered(image_frame_ids, context.web_content_client.registered_image_frames());
    if (image_frames.size() != image_frame_count_before)
        show_animated_image_frames_in(context);
    return holds_every_image_frame;
}

void CompositorState::set_drawn_resources(Web::CompositorContextId context_id, RustFFI::FfiDrawnResources const& resources)
{
    auto& raster_targets = presented_context(context_id).raster_targets;
    raster_targets.retain_only_fonts(resources.font_ids, resources.keep_described_fonts);
    raster_targets.retain_only_image_frames(resources.image_frame_ids);
    if (raster_targets.set_drawn_video_sinks(resources.video_sink_handles, resources.previous_video_sink_handles))
        update_unpainted_video_update_scheduling();
    raster_targets.set_drawn_external_surfaces(resources.external_surface_handles, resources.previous_external_surface_handles);
    raster_targets.raster_cache().keep_only_clip_paths(resources.clip_path_identities);
    raster_targets.raster_cache().keep_only_layer_filters(resources.layer_filter_cache_keys);
}

bool CompositorState::context_holds_fonts(Web::CompositorContextId context_id, ReadonlySpan<u64> font_ids)
{
    auto const& fonts = presented_context(context_id).raster_targets.fonts();
    for (auto id : font_ids) {
        if (!fonts.contains(Compositing::FontResourceId { id }))
            return false;
    }
    return true;
}

bool CompositorState::stage_rasterization(ConnectionFromWebContent& client, u64 token, ReadonlySpan<Compositing::DisplayListFontDescription> fonts, ReadonlySpan<Compositing::ImageFrameResourceId> image_frame_ids, Compositing::RegisteredTypefaces const& registered_typefaces, Optional<Gfx::ShareableBitmap> target_bitmap)
{
    // WebContent stages each rasterization right before the message that uses it up, so it has only the one in flight per
    // thread that rasterizes.
    static constexpr size_t maximum_staged_rasterizations_per_client = 16;
    auto& staged = m_staged_rasterizations.ensure(client.web_content_client_id());
    if (staged.contains(token) || staged.size() >= maximum_staged_rasterizations_per_client)
        return false;
    auto rasterization = make<StagedRasterization>();
    if (!rasterization->fonts.add_described_fonts_made_of_registered_typefaces(fonts, registered_typefaces))
        return false;
    Vector<u64> ids_of_image_frames;
    ids_of_image_frames.ensure_capacity(image_frame_ids.size());
    for (auto image_frame_id : image_frame_ids)
        ids_of_image_frames.unchecked_append(image_frame_id.value());
    if (!rasterization->image_frames.take_registered(ids_of_image_frames, client.registered_image_frames()))
        return false;
    rasterization->canvas_surfaces = OwnedCanvasSurfaces { m_canvas_surface_registry, client.canvas_surface_owner_id() };
    if (target_bitmap.has_value())
        rasterization->target_bitmap = target_bitmap.release_value();
    staged.set(token, move(rasterization));
    return true;
}

Optional<Gfx::FloatRect> CompositorState::drag_image_for_testing(ConnectionFromWebContent& client, Web::CompositorContextId context_id, Gfx::IntPoint pixel, Optional<Gfx::Color>& pixel_color)
{
    Gfx::FloatRect rect;
    auto const* snapshot_surface = RustFFI::compositor_core_drag_image_for_testing(m_core, client.web_content_client_id().value(), context_id.value(), &rect);
    if (!snapshot_surface)
        return {};
    auto snapshot = adopt_ref(const_cast<Gfx::PaintingSurface&>(*snapshot_surface));
    if (snapshot->rect().contains(pixel)) {
        if (auto bitmap = Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, snapshot->size()); !bitmap.is_error()) {
            snapshot->read_into_bitmap(*bitmap.value());
            pixel_color = bitmap.value()->get_pixel(pixel.x(), pixel.y());
        }
    }
    return rect;
}

CompositorState::StagedRasterization* CompositorState::staged_rasterization(WebContentClientId client, u64 token)
{
    auto staged = m_staged_rasterizations.find(client);
    if (staged == m_staged_rasterizations.end())
        return nullptr;
    auto rasterization = staged->value.find(token);
    if (rasterization == staged->value.end())
        return nullptr;
    return rasterization->value.ptr();
}

bool CompositorState::staged_rasterization_has_resources(WebContentClientId client, u64 token, ReadonlySpan<u64> font_ids, ReadonlySpan<u64> image_frame_ids)
{
    auto* rasterization = staged_rasterization(client, token);
    if (!rasterization)
        return false;
    for (auto id : font_ids) {
        if (!rasterization->fonts.contains(Compositing::FontResourceId { id }))
            return false;
    }
    for (auto id : image_frame_ids) {
        if (!rasterization->image_frames.contains(Compositing::ImageFrameResourceId { id }))
            return false;
    }
    return true;
}

// The largest frame WebContent rasterizes for an SVG image.
static constexpr int max_rasterization_target_dimension = 16384;

CanvasHost& CompositorState::canvas_host_of(WebContentClientId client_id)
{
    auto* client = web_content_client_if_present(client_id);
    VERIFY(client);
    return client->canvas_host();
}

void CompositorState::begin_canvas_2d_painting(WebContentClientId client_id, Compositing::CanvasId canvas_id, RustFFI::FfiCanvas2DPainter& painter)
{
    auto* client = web_content_client_if_present(client_id);
    VERIFY(client);
    VERIFY(!m_canvas_host_painting_2d_context);
    m_canvas_host_painting_2d_context = &client->canvas_host();
    auto& canvas_painter = m_canvas_host_painting_2d_context->begin_2d_painting(canvas_id, client->registered_image_frames());
    painter = {
        .painter = canvas_painter.raster_painter(),
        .canvas_host = m_canvas_host_painting_2d_context,
        .clear = [](void* host, Gfx::Color color) { static_cast<CanvasHost*>(host)->clear_painted_2d_context(color); },
        .put_image_frame = [](void* host, Compositing::ImageFrameResourceId id, Gfx::IntPoint position) { static_cast<CanvasHost*>(host)->put_image_frame_into_painted_2d_context(id, position); },
        .put_pixels = [](void* host, ReadonlySpan<u32> pixels, Gfx::IntPoint position, Gfx::IntSize size, Compositing::Canvas2DColorSpace color_space) { static_cast<CanvasHost*>(host)->put_pixels_into_painted_2d_context(pixels, position, size, color_space); },
    };
}

bool CompositorState::end_canvas_2d_painting_reporting_whether_it_read_gpu_pixels_that_change_outside_skia()
{
    return exchange(m_canvas_host_painting_2d_context, nullptr)->end_2d_painting_reporting_whether_it_read_gpu_pixels_that_change_outside_skia();
}

bool CompositorState::begin_staged_rasterization(WebContentClientId client, u64 token, Gfx::PaintingSurface* snapshot, Compositing::RustFFI::FfiRasterPainter& painter)
{
    auto* rasterization = staged_rasterization(client, token);
    // A snapshot is rasterized into a surface of the compositor, and any other display list into its target bitmap.
    if (!rasterization || rasterization->target_bitmap.is_valid() == (snapshot != nullptr))
        return false;
    if (snapshot) {
        rasterization->target_surface = *snapshot;
    } else {
        if (!rasterization->target_bitmap.bitmap())
            return false;
        auto& target = *rasterization->target_bitmap.bitmap();
        if (target.format() != Gfx::BitmapFormat::BGRA8888 || target.alpha_type() != Gfx::AlphaType::Premultiplied) {
            dbgln("Compositor: Not rasterizing display list from WebContent: Target bitmap is not BGRA8888 with premultiplied alpha");
            return false;
        }
        if (target.width() > max_rasterization_target_dimension || target.height() > max_rasterization_target_dimension) {
            dbgln("Compositor: Not rasterizing display list from WebContent: Target bitmap is too large");
            return false;
        }
        __builtin_memset(target.scanline_u8(0), 0, target.size_in_bytes());
        rasterization->target_surface = Gfx::PaintingSurface::wrap_bitmap(target);
    }
    Function<Optional<RetainedVideoFrame>(Media::VideoSinkHandle)> current_video_frame;
    if (auto web_content_client = m_web_content_clients.get(client); web_content_client.has_value()) {
        current_video_frame = [this, &web_content_client = *web_content_client.value()](Media::VideoSinkHandle handle) {
            return this->current_video_frame(web_content_client, handle);
        };
    }
    // NB: A rasterization for WebContent ends up where WebContent, and so a page, may read it back: an image drawn into
    //     a canvas, say. Another program's window is not the page's to read, so external surfaces draw nothing here, and
    //     the sizes they are drawn at here do not configure them.
    auto current_external_surface = [](u64, Gfx::IntSize) -> Optional<ExternalSurfaceContent> { return {}; };
    rasterization->painter_resources.emplace(rasterization->target_surface->skia_backend_context(), rasterization->fonts, rasterization->raster_cache, &rasterization->image_frames, &*rasterization->canvas_surfaces, move(current_video_frame), move(current_external_surface));
    Compositing::RustFFI::CanvasAtStart whole_surface_as_it_is { .matrix = Gfx::FloatMatrix4x4::identity(), .clip_bounds = rasterization->target_surface->rect(), .allows_lcd_text = false };
    rasterization->painter = make<SkiaPainter>(*rasterization->target_surface, whole_surface_as_it_is, *rasterization->painter_resources, PainterOptions { .gain_map_headroom = 1.f });
    painter = rasterization->painter->raster_painter();
    return true;
}

void CompositorState::finish_staged_rasterization(WebContentClientId client, u64 token)
{
    auto staged = m_staged_rasterizations.find(client);
    if (staged == m_staged_rasterizations.end())
        return;
    auto rasterization = staged->value.take(token);
    if (!rasterization.has_value())
        return;
    if ((*rasterization)->painter) {
        (*rasterization)->painter = nullptr;
        (*rasterization)->target_surface->flush_and_submit();
    }
}

void CompositorState::report_live_content(Web::CompositorContextId context_id, ReadonlySpan<u64> canvas_ids, ReadonlySpan<u64> video_sink_handles, ReadonlySpan<u64> external_surface_handles, void* receiver, void (*receive)(void*, RustFFI::FfiLiveContent const*))
{
    auto& context = presented_context(context_id);
    auto& raster_targets = context.raster_targets;

    // The surfaces are lent for the call.
    Vector<RefPtr<PresentableSurface>> canvas_surfaces;
    canvas_surfaces.ensure_capacity(canvas_ids.size());
    Vector<RustFFI::FfiCanvasContent> canvases;
    canvases.ensure_capacity(canvas_ids.size());
    for (auto id : canvas_ids) {
        Compositing::CanvasId canvas_id { id };
        if (!raster_targets.canvas_surfaces().canvas_surface(canvas_id))
            continue;
        canvas_surfaces.unchecked_append(raster_targets.canvas_surfaces().presentable_canvas_surface(canvas_id));
        canvases.unchecked_append({
            .id = id,
            .content_generation = raster_targets.canvas_surfaces().canvas_content_generation(canvas_id),
            .presentable_surface = canvas_surfaces.last().ptr(),
        });
    }
    Vector<RustFFI::FfiVideoSinkContent> video_sinks;
    video_sinks.ensure_capacity(video_sink_handles.size());
    for (auto id : video_sink_handles) {
        Media::VideoSinkHandle handle { id };
        auto frame = current_video_frame(context.web_content_client, handle);
        video_sinks.unchecked_append({
            .handle = handle.value(),
            .frame = frame.has_value() ? frame.value().retained_for_rust() : nullptr,
        });
    }
    Vector<RustFFI::FfiExternalSurfaceContent> external_surfaces;
    external_surfaces.ensure_capacity(external_surface_handles.size());
    for (auto handle : external_surface_handles)
        external_surfaces.unchecked_append({ .handle = handle, .generation = external_surface_generation(handle) });
    Vector<RustFFI::FfiImageFrameContent> image_frames;
    raster_targets.image_frames().for_each([&](auto id, auto const& image_frame) {
        auto pixel_generation = image_frame.generation_of_replaced_pixels();
        auto const* gain_map = image_frame.frame().gain_map();
        bool has_gain_map = gain_map && gain_map->metadata.base_hdr_headroom < gain_map->metadata.alternate_hdr_headroom;
        if (pixel_generation.has_value() || has_gain_map) {
            image_frames.append({
                .id = id.value(),
                .pixel_generation = pixel_generation.value_or(NumericLimits<u64>::max()),
                .gain_map_headroom = has_gain_map ? AK::exp2(gain_map->metadata.alternate_hdr_headroom) : 1.f,
            });
        }
    });

    RustFFI::FfiLiveContent content {
        .canvases = canvases.span(),
        .video_sinks = video_sinks.span(),
        .image_frames = image_frames.span(),
        .external_surfaces = external_surfaces.span(),
    };
    receive(receiver, &content);
}

bool CompositorState::window_server_gpu_device([[maybe_unused]] RustFFI::FfiWindowServerGpuDevice& device)
{
#ifdef USE_DIRECTX
    auto skia_backend_context = Gfx::SkiaBackendContext::the_main_thread_context();
    if (!skia_backend_context || !skia_backend_context->sk_context() || skia_backend_context->sk_context()->backend() != GrBackendApi::kDirect3D)
        return false;
    auto& direct3d_context = skia_backend_context->direct3d_context();
    device.adapter = direct3d_context.adapter();
    device.queue = direct3d_context.queue();
    device.backend_context = skia_backend_context.ptr();
    return true;
#else
    return false;
#endif
}

Gfx::PaintingSurface const* CompositorState::wrap_d3d12_resource_as_surface([[maybe_unused]] void* resource, [[maybe_unused]] Gfx::IntSize size)
{
#ifdef USE_DIRECTX
    auto skia_backend_context = Gfx::SkiaBackendContext::the_main_thread_context();
    if (!skia_backend_context)
        return nullptr;
    auto surface = Gfx::PaintingSurface::create_over_swap_chain_buffer(skia_backend_context.release_nonnull(), resource, size);
    if (surface.is_error()) {
        dbgln("Compositor: {}", surface.error());
        return nullptr;
    }
    return &surface.release_value().leak_ref();
#else
    return nullptr;
#endif
}

static void flush_surface_for_presentation([[maybe_unused]] Gfx::PaintingSurface& surface)
{
#ifdef USE_DIRECTX
    surface.flush_for_presentation();
#endif
}

void CompositorState::finish_gpu_work()
{
#ifdef USE_DIRECTX
    if (auto skia_backend_context = Gfx::SkiaBackendContext::the_main_thread_context(); skia_backend_context && skia_backend_context->sk_context())
        skia_backend_context->sk_context()->flushAndSubmit(GrSyncCpu::kYes);
#endif
}

u64 CompositorState::submit_frame(Gfx::PaintingSurface* surface)
{
    auto token = m_next_gpu_work_token++;
    m_gpu_work_in_flight.set(token);
    // NB: The core paints a frame and submits it in the same call, so what was drawn since the last submission is what
    //     this frame draws.
    if (!m_external_surfaces_drawn_since_submit.is_empty()) {
        Vector<ExternalSurfaceDraw> draws;
        draws.ensure_capacity(m_external_surfaces_drawn_since_submit.size());
        for (auto& [handle, draw] : m_external_surfaces_drawn_since_submit)
            draws.unchecked_append(move(draw));
        m_external_surfaces_drawn_since_submit.clear();
        m_external_surfaces_drawn_by_frames_in_flight.set(token, move(draws));
    }
    auto& event_loop = Core::EventLoop::current();
    auto did_finish = [self = NonnullRefPtr { *this }, &event_loop, token] {
        if (self->m_frame_being_submitted == token)
            self->m_frame_submitted_with_no_gpu_work_in_flight = token;
        event_loop.deferred_invoke([self, token] {
            self->gpu_work_finished(token);
        });
    };
    // A flush that finds no GPU work to submit, with none submitted before still in flight, finishes before it returns.
    m_frame_being_submitted = token;
    if (surface)
        surface->flush_and_submit_async(move(did_finish));
    else if (m_skia_backend_context)
        m_skia_backend_context->flush_and_submit_async(move(did_finish));
    else
        did_finish();
    m_frame_being_submitted = {};
    if (m_frame_submitted_with_no_gpu_work_in_flight != token)
        schedule_gpu_completion_check();
    return token;
}

void CompositorState::gpu_work_finished(u64 token)
{
    m_gpu_work_in_flight.remove(token);
    if (m_gpu_work_in_flight.is_empty() && m_gpu_completion_timer)
        m_gpu_completion_timer->stop();
    RustFFI::compositor_core_gpu_work_finished(m_core, token, now_nanoseconds());
    external_surface_draws_finished(token);
}

void CompositorState::hand_off_once_gpu_work_is_scheduled(u64 token)
{
    // The frame waits for no GPU work, and is delivered as finished on the next turn of the event loop.
    if (m_frame_submitted_with_no_gpu_work_in_flight == token)
        return;
#if defined(AK_OS_MACOS) || (defined(AK_OS_WINDOWS) && defined(USE_DIRECTX))
    auto deliver = [self = NonnullRefPtr { *this }, token] {
        RustFFI::compositor_core_frame_ready_for_hand_off(self->m_core, token, now_nanoseconds());
    };
#endif
#ifdef AK_OS_MACOS
    // The window server's reads of an IOSurface wait for GPU work that is already scheduled to write it.
    m_skia_backend_context->metal_context().when_committed_work_is_scheduled(move(deliver));
#elif defined(AK_OS_WINDOWS) && defined(USE_DIRECTX)
    Core::deferred_invoke(move(deliver));
#else
    VERIFY_NOT_REACHED();
#endif
}

void CompositorState::release_store_later(Web::CompositorContextId context_id, i32 bitmap_id)
{
    Core::deferred_invoke([self = NonnullRefPtr { *this }, context_id, bitmap_id] {
        self->presented_bitmap_ready_to_paint(context_id, bitmap_id);
    });
}

static void log_presented_frame(u64 page_id, Gfx::IntRect damage)
{
    auto* log = Core::StatsLog::the();
    if (!log)
        return;
    JsonObject data;
    data.set("page_id"sv, page_id);
    data.set("changed"sv, !damage.is_empty());
    data.set("damage_x"sv, damage.x());
    data.set("damage_y"sv, damage.y());
    data.set("damage_width"sv, damage.width());
    data.set("damage_height"sv, damage.height());
    log->event("frame"sv, move(data));
}

void CompositorState::schedule_gpu_completion_check()
{
    if (!m_skia_backend_context || m_gpu_work_in_flight.is_empty())
        return;
#ifdef USE_DIRECTX
    if (m_gpu_completion_fence) {
        m_gpu_completion_fence->signal_once_submitted_work_completes();
        return;
    }
#endif
    if (!m_gpu_completion_timer) {
        m_gpu_completion_timer = Core::Timer::create_repeating(AK::Duration::from_milliseconds(gpu_completion_check_interval_ms), [this] {
            check_gpu_completions();
        });
    }
    if (!m_gpu_completion_timer->is_active())
        m_gpu_completion_timer->start();
}

void CompositorState::check_gpu_completions()
{
    if (m_gpu_work_in_flight.is_empty()) {
        if (m_gpu_completion_timer)
            m_gpu_completion_timer->stop();
        return;
    }

    if (m_skia_backend_context)
        m_skia_backend_context->check_async_work_completion();

    if (m_gpu_work_in_flight.is_empty() && m_gpu_completion_timer)
        m_gpu_completion_timer->stop();
}

VSyncScheduler& CompositorState::vsync_scheduler_for_display(Optional<u64> display_id)
{
    return *m_vsync_schedulers_by_display.ensure(display_id, [this, display_id] {
        return create_vsync_scheduler(display_id, [this, display_id](MonotonicTime frame_time) {
            RustFFI::compositor_core_vsync(m_core, display_id.has_value(), display_id.value_or(0), frame_time.nanoseconds(), now_nanoseconds());
        });
    });
}

void CompositorState::did_refresh_display(u64 display_id, MonotonicTime refresh_time, AK::Duration refresh_interval)
{
    if (auto scheduler = m_vsync_schedulers_by_display.get(display_id); scheduler.has_value())
        (*scheduler)->did_refresh_display(refresh_time, refresh_interval);
}

namespace {

struct ImageForRust {
    AK_ALLOC_WITH_KMALLOC;

    sk_sp<SkImage> image;
};

struct ConvertedPixelsForRust {
    AK_ALLOC_WITH_KMALLOC;

    ByteBuffer buffer;
};

// NB: `ExportFormat` of libcompositing_rust lists the formats in this order.
static_assert(to_underlying(Gfx::ExportFormat::Luminance8) == 0);
static_assert(to_underlying(Gfx::ExportFormat::Red8) == 3);
static_assert(to_underlying(Gfx::ExportFormat::RGBA8888) == 9);
static_assert(to_underlying(Gfx::ExportFormat::RGBA32F) == 16);
static_assert(to_underlying(Gfx::ExportFormat::RGBA16F) == 23);

struct SharedMemoryMapping {
    AK_ALLOC_WITH_KMALLOC;

    explicit SharedMemoryMapping(Core::AnonymousBuffer buffer)
        : buffer(move(buffer))
    {
    }

    Core::AnonymousBuffer buffer;
};

}

static CompositorState& state_of(void* host)
{
    return *static_cast<CompositorState*>(host);
}

static SkCanvas& canvas_of(Gfx::PaintingSurface const* surface)
{
    return surface->canvas();
}

static Gfx::PaintingSurface& mutable_surface(Gfx::PaintingSurface const* surface)
{
    return const_cast<Gfx::PaintingSurface&>(*surface);
}

static Optional<u64> display_of(bool has_display_id, u64 display_id)
{
    if (!has_display_id)
        return {};
    return display_id;
}

static MonotonicTime time_of(i64 nanoseconds)
{
    return MonotonicTime {} + AK::Duration::from_nanoseconds(nanoseconds);
}

RustFFI::FfiCompositorCoreHost CompositorState::core_host(CompositorState& state)
{
    return {
        .host = &state,
        .post_message_to_web_content = [](void* host, u64 client_id, ReadonlyBytes bytes, ReadonlySpan<IPC::RawAttachment> attachments) {
            auto buffer = IPC::adopt_encoded_message(bytes, attachments);
            if (auto* client = state_of(host).web_content_client_if_present(WebContentClientId { client_id }))
                (void)client->post_message(buffer); },
        .post_message_to_render_clock_of_web_content = [](void* host, u64 client_id, ReadonlyBytes bytes, ReadonlySpan<IPC::RawAttachment> attachments) {
            auto buffer = IPC::adopt_encoded_message(bytes, attachments);
            if (auto* client = state_of(host).web_content_client_if_present(WebContentClientId { client_id }))
                client->post_message_to_render_clock(buffer); },
        .post_message_to_presentation = [](void* host, u64 presentation_id, ReadonlyBytes bytes, ReadonlySpan<IPC::RawAttachment> attachments) {
            auto buffer = IPC::adopt_encoded_message(bytes, attachments);
            if (auto* presentation = state_of(host).presentation_if_present(PresentationId { presentation_id }))
                (void)presentation->post_message(buffer); },
        .set_timer = [](void* host, u64 timer_number, i64 delay_nanoseconds) {
            auto& state = state_of(host);
            auto delay = AK::Duration::from_nanoseconds(delay_nanoseconds);
            auto& timer = state.m_timers.ensure(timer_number, [&] {
                return Core::Timer::create_single_shot(delay, [&state, timer_number] {
                    RustFFI::compositor_core_timer_fired(state.m_core, timer_number, now_nanoseconds());
                });
            });
            timer->restart(delay); },
        .cancel_timer = [](void* host, u64 timer_number) {
            if (auto timer = state_of(host).m_timers.get(timer_number); timer.has_value())
                (*timer)->stop(); },
        .destroy_timer = [](void* host, u64 timer_number) {
            auto timer = state_of(host).m_timers.take(timer_number);
            if (!timer.has_value())
                return;
            (*timer)->stop();
            // NB: The timer may be the one whose callback is running.
            Core::deferred_invoke([timer = timer.release_value()] { }); },
        .shape_overlay_label = [](void* host, u64 context_id, bool has_font_family, ReadonlyBytes font_family, float font_size_in_points, double device_pixel_ratio, ReadonlyBytes text, void* receiver, void (*receive)(void*, RustFFI::FfiOverlayLabel const*)) {
            auto* context = state_of(host).presented_context_if_present(Web::CompositorContextId { context_id });
            if (!context)
                return;
            Optional<StringView> font_family_view;
            if (has_font_family)
                font_family_view = StringView { font_family };
            context->raster_targets.shape_overlay_label(font_family_view, font_size_in_points, device_pixel_ratio, StringView { text }, receiver, receive); },
    };
}

RustFFI::FfiRasterHost CompositorState::raster_host(CompositorState& state)
{
    using Context = Web::CompositorContextId;
    return {
        .host = &state,
        .create_surface = [](void* host, Gfx::IntSize size, Gfx::PaintingSurface const* like, bool inherits_lcd_text, RustFFI::PixelRange pixel_range) -> Gfx::PaintingSurface const* {
            auto skia_backend_context = like ? like->skia_backend_context() : state_of(host).m_skia_backend_context;
            auto text_antialiasing = Gfx::PaintingSurface::TextAntialiasing::Grayscale;
            if (inherits_lcd_text && like && like->sk_surface().props().pixelGeometry() != kUnknown_SkPixelGeometry)
                text_antialiasing = Gfx::PaintingSurface::TextAntialiasing::LCD;
            auto surface = Gfx::PaintingSurface::try_create_with_size(size, Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, skia_backend_context, {}, text_antialiasing, static_cast<Gfx::PixelRange>(pixel_range));
            if (surface.is_error())
                return nullptr;
            return &surface.release_value().leak_ref();
        },
        .surface_clear = [](Gfx::PaintingSurface const* surface, RustFFI::TargetState const* target_state, Gfx::Color color) {
            auto& canvas = canvas_of(surface);
            SkAutoCanvasRestore restore_canvas_when_cleared { &canvas, true };
            SkiaPainter::start_canvas(canvas, canvas_at_start_of(*target_state));
            canvas.clear(Gfx::to_skia_color(color)); },
        .surface_draw_surface = [](Gfx::PaintingSurface const* target, RustFFI::TargetState const* target_state, Gfx::PaintingSurface const* source, Gfx::IntRect source_rect, Gfx::IntRect target_rect, RustFFI::SurfaceBlend blend, RustFFI::SurfaceSampling sampling) {
            auto& canvas = canvas_of(target);
            SkAutoCanvasRestore restore_canvas_when_drawn { &canvas, true };
            SkiaPainter::start_canvas(canvas, canvas_at_start_of(*target_state));
            SkPaint paint;
            paint.setBlendMode(blend == RustFFI::SurfaceBlend::Source ? SkBlendMode::kSrc : SkBlendMode::kSrcOver);
            // Only tiles are drawn filtered.
            return source->draw_into(canvas, source_rect, target_rect, sampling == RustFFI::SurfaceSampling::Linear, paint); },
        .flush_surface = [](Gfx::PaintingSurface const* surface) { mutable_surface(surface).flush_and_submit(); },
        .begin_painting = [](void* host, u64 context_id, Gfx::PaintingSurface const* surface, RustFFI::TargetState const* target_state, RustFFI::PaintingResources resources, bool allows_lcd_text, float gain_map_headroom, Compositing::RustFFI::FfiRasterPainter* painter) { *painter = state_of(host).begin_painting(Context { context_id }, mutable_surface(surface), *target_state, resources, allows_lcd_text, gain_map_headroom); },
        .end_painting = [](void* painter) { end_painting(painter); },
        .create_store = [](void* host, u64 context_id, RustFFI::StoreKind kind, Gfx::IntSize size, RustFFI::FfiNewStore* new_store) { return state_of(host).create_store(Context { context_id }, kind, size, *new_store); },
        .publish_stores = [](void* host, u64 presentation_id, u64 context_id, bool added, ReadonlySpan<i32> bitmap_ids, ReadonlySpan<void*> images) { state_of(host).publish_stores(PresentationId { presentation_id }, Context { context_id }, added, bitmap_ids, images); },
        .retire_published_stores = [](void* host, u64 presentation_id, u64 context_id, ReadonlySpan<i32> bitmap_ids) { state_of(host).retire_published_stores(PresentationId { presentation_id }, Context { context_id }, bitmap_ids); },
        .create_presentable_surface = [](void*, Gfx::IntSize size, Gfx::PaintingSurface const* like, RustFFI::PixelRange pixel_range) -> PresentableSurface const* {
            auto surface = PresentableSurfacePool::create_surface(size, like->skia_backend_context(), static_cast<Gfx::PixelRange>(pixel_range));
            if (surface.is_error())
                return nullptr;
            return &surface.release_value().leak_ref();
        },
        .set_iosurface_content_headroom = []([[maybe_unused]] void* iosurface, [[maybe_unused]] float headroom) {
#ifdef AK_OS_MACOS
            Core::IOSurfaceHandle::from_ref(iosurface).set_content_headroom(headroom);
#endif
        },
        .live_content = [](void* host, u64 context_id, ReadonlySpan<u64> canvas_ids, ReadonlySpan<u64> video_sink_handles, ReadonlySpan<u64> external_surface_handles, void* receiver, void (*receive)(void*, RustFFI::FfiLiveContent const*)) { state_of(host).report_live_content(Context { context_id }, canvas_ids, video_sink_handles, external_surface_handles, receiver, receive); },
        .submit_frame = [](void* host, u64, Gfx::PaintingSurface const* surface) { return state_of(host).submit_frame(const_cast<Gfx::PaintingSurface*>(surface)); },
        .hand_off_once_gpu_work_is_scheduled = [](void* host, u64 token) { state_of(host).hand_off_once_gpu_work_is_scheduled(token); },
        .window_server_gpu_device = [](void* host, RustFFI::FfiWindowServerGpuDevice* device) { return state_of(host).window_server_gpu_device(*device); },
        .wrap_d3d12_resource_as_surface = [](void* host, void* resource, Gfx::IntSize size) { return state_of(host).wrap_d3d12_resource_as_surface(resource, size); },
        .flush_surface_for_presentation = [](Gfx::PaintingSurface const* surface) { flush_surface_for_presentation(mutable_surface(surface)); },
        .finish_gpu_work = [](void* host) { state_of(host).finish_gpu_work(); },
        .purge_unused_gpu_resources_once_idle = [](void*) {
            if (auto skia_backend_context = Gfx::SkiaBackendContext::the_main_thread_context())
                skia_backend_context->purge_unused_resources_once_idle(); },
        .forget_images_of_image_frames = [](void* host, u64 context_id) { state_of(host).presented_context(Context { context_id }).raster_targets.raster_cache().forget_images_of_image_frames(); },
        .log_presented_frame = [](void*, u64 page_id, Gfx::IntRect damage_rect) { log_presented_frame(page_id, damage_rect); },
        .release_store_later = [](void* host, u64 context_id, i32 bitmap_id) { state_of(host).release_store_later(Context { context_id }, bitmap_id); },
        .request_vsync = [](void* host, bool has_display_id, u64 display_id, double refresh_rate) {
            auto& state = state_of(host);
            auto& scheduler = state.vsync_scheduler_for_display(display_of(has_display_id, display_id));
            if (state.m_scheduling_external_surface_frame)
                scheduler.schedule_for_external_surface(refresh_rate);
            else
                scheduler.schedule(refresh_rate);
        },
        .most_recent_tick_time = [](void* host, bool has_display_id, u64 display_id, i64 now_nanoseconds, double refresh_rate, i64* tick_time_nanoseconds) {
            auto tick_time = state_of(host).vsync_scheduler_for_display(display_of(has_display_id, display_id)).most_recent_tick_time(time_of(now_nanoseconds), refresh_rate);
            if (!tick_time.has_value())
                return false;
            *tick_time_nanoseconds = tick_time->nanoseconds();
            return true; },
        .did_receive_input_that_next_frame_shows = [](void* host, bool has_display_id, u64 display_id) { state_of(host).vsync_scheduler_for_display(display_of(has_display_id, display_id)).did_receive_input_that_next_frame_shows(); },
        .update_video_sinks = [](void* host, void* receiver, void (*receive)(void*, ReadonlySpan<u64>)) {
            auto& state = state_of(host);
            Vector<u64> contexts_with_new_video_frames;
            {
                TemporaryChange collecting { state.m_contexts_with_new_video_frames, &contexts_with_new_video_frames };
                (void)state.update_all_video_sinks();
            }
            receive(receiver, contexts_with_new_video_frames.span()); },
        .context_video_sinks_require_updates = [](void* host, u64 context_id) { return state_of(host).context_video_sinks_require_updates(Context { context_id }); },
        .set_maximum_display_refresh_rate = [](void* host, double refresh_rate) { state_of(host).set_maximum_display_refresh_rate(refresh_rate); },
        .shared_memory_mapper = {
            .map = [](Core::Handle::NativeType descriptor, u64 size, u8** data, size_t* data_size) -> void* {
                auto buffer = Core::AnonymousBuffer::create_from_handle(Core::Handle::adopt(descriptor), size);
                if (buffer.is_error()) {
                    dbgln("Compositor: Could not map shared memory from WebContent: {}", buffer.error());
                    return nullptr;
                }
                if (auto validation = buffer.value().validate_backing_size(); validation.is_error()) {
                    dbgln("Compositor: Could not map shared memory from WebContent: {}", validation.error());
                    return nullptr;
                }
                auto mapping = make<SharedMemoryMapping>(buffer.release_value());
                *data = mapping->buffer.data<u8>();
                *data_size = mapping->buffer.bytes().size();
                return mapping.leak_ptr();
            },
            .unmap = [](void* mapping) { delete static_cast<SharedMemoryMapping*>(mapping); },
        },
        .take_registered_image_frames = [](void* host, u64 context_id, ReadonlySpan<u64> image_frame_ids) { return state_of(host).take_registered_image_frames(Context { context_id }, image_frame_ids); },
        .set_drawn_resources = [](void* host, u64 context_id, RustFFI::FfiDrawnResources const* resources) { state_of(host).set_drawn_resources(Context { context_id }, *resources); },
        .context_holds_fonts = [](void* host, u64 context_id, ReadonlySpan<u64> font_ids) { return state_of(host).context_holds_fonts(Context { context_id }, font_ids); },
        .staged_rasterization_has_resources = [](void* host, u64 client, u64 token, ReadonlySpan<u64> font_ids, ReadonlySpan<u64> image_frame_ids) { return state_of(host).staged_rasterization_has_resources(WebContentClientId { client }, token, font_ids, image_frame_ids); },
        .begin_staged_rasterization = [](void* host, u64 client, u64 token, Gfx::PaintingSurface const* snapshot, Compositing::RustFFI::FfiRasterPainter* painter) { return state_of(host).begin_staged_rasterization(WebContentClientId { client }, token, const_cast<Gfx::PaintingSurface*>(snapshot), *painter); },
        .finish_staged_rasterization = [](void* host, u64 client, u64 token) { state_of(host).finish_staged_rasterization(WebContentClientId { client }, token); },
        .reserve_canvas_ids = [](void* host, u64 count) { return state_of(host).m_canvas_surface_registry.reserve_canvas_ids(count).value(); },
        .create_canvas_2d_context = [](void* host, u64 client, Compositing::CanvasId canvas_id, Gfx::IntSize size, bool alpha, bool will_read_frequently, Web::Bindings::PredefinedColorSpace color_space) { return state_of(host).canvas_host_of(WebContentClientId { client }).create_2d_context(canvas_id, size, alpha, will_read_frequently, Compositing::gfx_color_space_for(color_space)); },
        .destroy_canvas_2d_context = [](void* host, u64 client, Compositing::CanvasId canvas_id) { state_of(host).canvas_host_of(WebContentClientId { client }).destroy_2d_context(canvas_id); },
        .read_back_canvas_2d_pixels = [](void* host, u64 client, Compositing::CanvasId canvas_id, Gfx::IntRect rect, u8 alpha_type, Web::Bindings::PredefinedColorSpace color_space, u8* pixels, size_t pixels_size, Gfx::IntSize* size) {
            VERIFY(Gfx::is_valid_alpha_type(alpha_type));
            auto read_size = state_of(host).canvas_host_of(WebContentClientId { client }).read_back_canvas_2d_pixels(canvas_id, rect, static_cast<Gfx::AlphaType>(alpha_type), Compositing::gfx_color_space_for(color_space), { pixels, pixels_size });
            if (!read_size.has_value())
                return false;
            *size = *read_size;
            return true; },
        .begin_canvas_2d_painting = [](void* host, u64 client, Compositing::CanvasId canvas_id, RustFFI::FfiCanvas2DPainter* painter) { state_of(host).begin_canvas_2d_painting(WebContentClientId { client }, canvas_id, *painter); },
        .end_canvas_2d_painting = [](void* host) { return state_of(host).end_canvas_2d_painting_reporting_whether_it_read_gpu_pixels_that_change_outside_skia(); },
        .present_canvas_2d_context = [](void* host, u64 client, Compositing::CanvasId canvas_id) { return state_of(host).canvas_host_of(WebContentClientId { client }).try_present_2d_context(canvas_id); },
        .stop_double_buffering_canvas_2d_context = [](void* host, u64 client, Compositing::CanvasId canvas_id) { return state_of(host).canvas_host_of(WebContentClientId { client }).try_stop_double_buffering_2d_context(canvas_id); },
        .resume_double_buffering_canvas_2d_context = [](void* host, u64 client, Compositing::CanvasId canvas_id) { return state_of(host).canvas_host_of(WebContentClientId { client }).try_resume_double_buffering_2d_context(canvas_id); },
        .flush_canvas_2d_contexts = [](void* host, u64 client, ReadonlySpan<Compositing::CanvasId> canvas_ids) { state_of(host).canvas_host_of(WebContentClientId { client }).flush_2d_contexts(canvas_ids); },
        .gl_proc_address = [](void*, char const* name) { return OpenGLContext::address_of_function(name); },
        .create_webgl_context = [](void* host, u64 client, Compositing::CanvasId canvas_id, RustFFI::ContextOptions options) {
            auto version = options.webgl2 ? Compositing::WebGL::WebGLVersion::WebGL2 : Compositing::WebGL::WebGLVersion::WebGL1;
            return state_of(host).canvas_host_of(WebContentClientId { client }).create_webgl_context(canvas_id, version, { .depth = options.depth, .stencil = options.stencil, .antialias = options.antialias, .premultiplied_alpha = options.premultiplied_alpha || !options.alpha }, options.size); },
        .destroy_webgl_context = [](void* host, u64 client, Compositing::CanvasId canvas_id) { state_of(host).canvas_host_of(WebContentClientId { client }).destroy_webgl_context(canvas_id); },
        .make_webgl_context_current = [](void* host, u64 client, Compositing::CanvasId canvas_id, RustFFI::DefaultBuffers* defaults) {
            auto& gl_context = state_of(host).canvas_host_of(WebContentClientId { client }).webgl_context(canvas_id);
            gl_context.make_current();
            *defaults = { .framebuffer = gl_context.default_framebuffer(), .renderbuffer = gl_context.default_renderbuffer(), .resolve_framebuffer = gl_context.resolve_framebuffer() }; },
        .resolve_webgl_drawing_buffer = [](void* host, u64 client, Compositing::CanvasId canvas_id) { state_of(host).canvas_host_of(WebContentClientId { client }).webgl_context(canvas_id).resolve_drawing_buffer(); },
        .set_webgl_drawing_buffer_size = [](void* host, u64 client, Compositing::CanvasId canvas_id, Gfx::IntSize size) { state_of(host).canvas_host_of(WebContentClientId { client }).webgl_context(canvas_id).set_size(size); },
        .webgl_drawing_buffer_size = [](void* host, u64 client, Compositing::CanvasId canvas_id, Gfx::IntSize* size) {
            auto buffer_size = state_of(host).canvas_host_of(WebContentClientId { client }).webgl_drawing_buffer_size(canvas_id);
            if (!buffer_size.has_value())
                return false;
            *size = *buffer_size;
            return true; },
        .present_webgl_context = [](void* host, u64 client, Compositing::CanvasId canvas_id, bool preserve_drawing_buffer, bool show_presented_frame) { return state_of(host).canvas_host_of(WebContentClientId { client }).present_webgl_context(canvas_id, preserve_drawing_buffer, show_presented_frame); },
        .read_back_webgl_drawing_buffer = [](void* host, u64 client, Compositing::CanvasId canvas_id, bool from_presented_frame, Gfx::IntRect rect, u8* pixels, size_t pixels_size, Gfx::IntSize* size) {
            auto read_size = state_of(host).canvas_host_of(WebContentClientId { client }).read_back_webgl_drawing_buffer(canvas_id, from_presented_frame, rect, { pixels, pixels_size });
            if (!read_size.has_value())
                return false;
            *size = *read_size;
            return true; },
        .webgl_can_copy_images_into_textures = [](void* host, u64 client, Compositing::CanvasId canvas_id) { return state_of(host).canvas_host_of(WebContentClientId { client }).webgl_context(canvas_id).can_copy_images_into_textures(); },
        .placeholder_canvas_size_for_capture = [](void* host, u64 client, Compositing::CanvasId canvas_id, Gfx::IntSize* size) {
            auto capture_size = state_of(host).placeholder_canvas_size_for_capture(WebContentClientId { client }, canvas_id);
            if (!capture_size.has_value())
                return false;
            *size = *capture_size;
            return true; },
        .read_back_placeholder_canvas_for_capture = [](void* host, u64 client, Compositing::CanvasId canvas_id, u8* pixels, size_t pixels_size, Gfx::IntSize* size) {
            auto read_size = state_of(host).read_back_placeholder_canvas_for_capture(WebContentClientId { client }, canvas_id, { pixels, pixels_size });
            if (!read_size.has_value())
                return false;
            *size = *read_size;
            return true; },
        .image_frame_size_for_capture = [](void* host, u64 client, Compositing::ImageFrameResourceId image_frame_id, Gfx::IntSize* size) {
            auto frame_size = state_of(host).image_frame_size_for_capture(WebContentClientId { client }, image_frame_id);
            if (!frame_size.has_value())
                return false;
            *size = *frame_size;
            return true; },
        .read_image_frame_for_capture = [](void* host, u64 client, Compositing::ImageFrameResourceId image_frame_id, u8* pixels, size_t pixels_size, Gfx::IntSize* size) {
            auto read_size = state_of(host).read_image_frame_for_capture(WebContentClientId { client }, image_frame_id, { pixels, pixels_size });
            if (!read_size.has_value())
                return false;
            *size = *read_size;
            return true; },
        .held_video_frame = [](void* host, u64 client, u64 sink_handle, u64 generation, LadybirdMediaRustVideoFrame const** frame, Gfx::IntSize* size) {
            auto held_frame = state_of(host).canvas_host_of(WebContentClientId { client }).held_video_frame(Media::VideoSinkHandle { sink_handle }, generation);
            if (!held_frame.has_value())
                return false;
            *size = size_of(held_frame.value().view());
            *frame = held_frame.value().retained_for_rust();
            return true; },
        .canvas_2d_image = [](void* host, u64 client, Compositing::CanvasId canvas_id, RustFFI::FfiCppObject* image, Gfx::IntSize* size) {
            auto surface = state_of(host).canvas_host_of(WebContentClientId { client }).canvas_2d_surface(canvas_id);
            if (!surface)
                return false;
            auto sk_image = surface->sk_image_snapshot<sk_sp<SkImage>>();
            if (!sk_image)
                return false;
            *size = surface->size();
            image->object = make<ImageForRust>(move(sk_image)).leak_ptr();
            image->destroy = [](void* object) { delete static_cast<ImageForRust*>(object); };
            return true; },
        .video_frame_image = [](void* host, LadybirdMediaRustVideoFrame const* frame, RustFFI::FfiCppObject* image) {
            VideoFrameView view;
            ladybird_media_rust_video_frame_view(frame, &view);
            auto sk_image = sk_image_from_video_frame(view, state_of(host).m_skia_backend_context);
            if (!sk_image)
                return;
            image->object = make<ImageForRust>(move(sk_image)).leak_ptr();
            image->destroy = [](void* object) { delete static_cast<ImageForRust*>(object); }; },
        .copy_image_into_bound_texture = [](void* host, u64 client, Compositing::CanvasId canvas_id, void* image, RustFFI::ImageCopy copy) {
            auto& gl_context = state_of(host).canvas_host_of(WebContentClientId { client }).webgl_context(canvas_id);
            return gl_context.copy_image_into_bound_texture(*static_cast<ImageForRust*>(image)->image, copy.source_size, copy.size, copy.target, copy.level, copy.xoffset, copy.yoffset, copy.flip_y, copy.premultiply_alpha); },
        .convert_image_source_for_webgl = [](void* host, u64 client_id, RustFFI::FfiImageSource source, RustFFI::FfiImageConversion conversion, RustFFI::FfiConvertedPixels* converted) {
            auto* client = state_of(host).web_content_client_if_present(WebContentClientId { client_id });
            VERIFY(client);
            VERIFY(conversion.export_format <= to_underlying(Gfx::ExportFormat::RGBA16F));
            int export_flags = 0;
            if (conversion.flip_y)
                export_flags |= Gfx::ExportFlags::FlipY;
            if (conversion.premultiply_alpha)
                export_flags |= Gfx::ExportFlags::PremultiplyAlpha;
            Gfx::BitmapExportResult pixels;
            auto outcome = client->canvas_host().convert_image_for_webgl_upload(source, client->registered_image_frames(), static_cast<Gfx::ExportFormat>(conversion.export_format), export_flags, pixels);
            if (outcome != RustFFI::FfiImageConversionOutcome::Converted)
                return outcome;
            auto owned_pixels = make<ConvertedPixelsForRust>(move(pixels.buffer));
            *converted = {
                .pixels = { .object = owned_pixels.ptr(), .destroy = [](void* object) { delete static_cast<ConvertedPixelsForRust*>(object); } },
                .data = owned_pixels->buffer.data(),
                .size = owned_pixels->buffer.size(),
                .width = pixels.width,
                .height = pixels.height,
            };
            (void)owned_pixels.leak_ptr();
            return RustFFI::FfiImageConversionOutcome::Converted; },
    };
}

}
