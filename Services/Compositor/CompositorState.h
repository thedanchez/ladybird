/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/DistinctNumeric.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/NonnullRefPtr.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/RefCounted.h>
#include <Compositor/AnimatedImage.h>
#include <Compositor/CanvasSurfaceRegistry.h>
#include <Compositor/CompositorCoreRustFFI.h>
#include <Compositor/ContextRasterTargets.h>
#include <Compositor/Direct3DCompletionFence.h>
#include <Compositor/Forward.h>
#include <Compositor/SkiaBackendContext.h>
#include <Compositor/SkiaPainter.h>
#include <Compositor/VSyncScheduler.h>
#include <Compositor/VideoPresentationClient.h>
#include <LibCompositing/DisplayList/DisplayListResources.h>
#include <LibCompositing/Forward.h>
#include <LibCompositing/Types.h>
#include <LibCore/Forward.h>
#include <LibCore/Notifier.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/LinuxDmaBufHandle.h>
#include <LibGfx/Point.h>
#include <LibGfx/Rect.h>
#include <LibGfx/ShareableBitmap.h>
#include <LibGfx/SharedImage.h>
#include <LibGfx/Size.h>
#include <LibIPC/RawMessage.h>
#include <LibMedia/VideoSinkHandle.h>

namespace Compositor {

AK_TYPEDEF_DISTINCT_ORDERED_ID(u64, WebContentClientId);
AK_TYPEDEF_DISTINCT_ORDERED_ID(u64, PresentationId);

// The handle that display lists draw the external surface of an app by: the 64-bit FNV-1a hash of the UTF-8 bytes of its
// app ID, which is never 0.
u64 external_surface_handle_for_app_id(StringView app_id);

// The longest side, in device pixels, of an external surface's buffer, of its crop, and of a size it is drawn at or asked
// for. A size has positive sides no longer than this.
static constexpr int maximum_external_surface_side = 16384;
bool is_valid_external_surface_size(Gfx::IntSize);
// Whether the crop is a part of a buffer of the size: positive sides, and every pixel in the buffer.
bool external_surface_crop_lies_in(Gfx::IntRect crop, Gfx::IntSize buffer_size);

// A surface that another draws with it (a Wayland subsurface): where, in pixels from the top left of the other's
// picture, and whether over or under it.
struct ExternalSurfaceChild {
    u64 handle { 0 };
    Gfx::IntRect place;
    bool above { false };
};
// At most this many children per surface, nested at most this deep under a surface that an <app> draws.
static constexpr size_t maximum_external_surface_children = 16;
static constexpr size_t maximum_external_surface_nesting = 4;
// Whether a child's place is one: a size, and an offset no further than a side may be long.
bool is_valid_external_surface_child_place(Gfx::IntRect);

// A surface that the surface `root` draws, where in `root`'s picture.
struct ExternalSurfacePlacedLayer {
    u64 handle { 0 };
    Gfx::IntRect place;
    bool operator==(ExternalSurfacePlacedLayer const&) const = default;
};
// What drawing the surface `root` with its picture at `picture` draws, bottom to top: each surface's children under it,
// then the surface, then its children over it, each at its place moved by its parent's. A layer wholly outside the
// picture is left out, as is anything nested deeper than maximum_external_surface_nesting or met a second time.
Vector<ExternalSurfacePlacedLayer> place_external_surface_layers(u64 root, Gfx::IntRect picture, Function<ReadonlySpan<ExternalSurfaceChild>(u64)> const& children_of);

class CompositorState final : public RefCounted<CompositorState> {
public:
    static NonnullRefPtr<CompositorState> create(RefPtr<Gfx::SkiaBackendContext>, bool scrollbars_always_shown = false);
    ~CompositorState();

    using ContextOwnerCheckResult = RustFFI::ContextOwnerCheckResult;

    // Each root context presents to the presentation it is bound to. Unbound contexts keep rendering, but publish nothing.
    PresentationId register_presentation(ConnectionFromPresentation&, RustFFI::FfiPresentationCapabilities const&);
    void unregister_presentation(ConnectionFromPresentation&);
    ConnectionFromPresentation* presentation_for_context(Web::CompositorContextId) const;
    WebContentClientId register_web_content_client(ConnectionFromWebContent&);
    ContextOwnerCheckResult check_context_owner(Web::CompositorContextId, WebContentClientId);
    void destroy_contexts_for_web_content_client(ConnectionFromWebContent&);

    RefPtr<Gfx::SkiaBackendContext> skia_backend_context() const { return m_skia_backend_context; }
    CanvasSurfaceRegistry& canvas_surface_registry() { return m_canvas_surface_registry; }

    void create_context(Web::CompositorContextId, Optional<u64> page_id, ConnectionFromWebContent&);
    void destroy_context(Web::CompositorContextId);

    [[nodiscard]] bool describe_display_list_fonts(Web::CompositorContextId, ReadonlySpan<Compositing::DisplayListFontDescription>, Compositing::RegisteredTypefaces const&);
    // The fonts and image frames that the display list of the next rasterization under the token draws, and the bitmap
    // it is rasterized into, if it is not a snapshot. Answers false for a token in use, for more rasterizations than a
    // client can have in flight, or for resources that a rasterization does not stage.
    bool stage_rasterization(ConnectionFromWebContent&, u64 token, ReadonlySpan<Compositing::DisplayListFontDescription>, ReadonlySpan<Compositing::ImageFrameResourceId>, Compositing::RegisteredTypefaces const&, Optional<Gfx::ShareableBitmap> target_bitmap);
    // The rect of the drag image that the client shows over the outermost context that the context is nested in, and the
    // color of the pixel of its snapshot, if the snapshot has the pixel.
    Optional<Gfx::FloatRect> drag_image_for_testing(ConnectionFromWebContent&, Web::CompositorContextId, Gfx::IntPoint pixel, Optional<Gfx::Color>& pixel_color);
    void add_video_sink(ConnectionFromWebContent&, Media::VideoSinkHandle);
    // For a presentation channel that arrives after the sinks did, or that replaces the one their edges were on.
    void create_video_edges(ConnectionFromWebContent&);
    void remove_video_sink(ConnectionFromWebContent&, Media::VideoSinkHandle);
    void bring_video_sink_up_to_date(ConnectionFromWebContent&, Media::VideoSinkHandle, u64 token);
    void on_video_sink_ready(ConnectionFromWebContent&, Media::VideoSinkHandle, NonnullOwnPtr<VideoPresentationSink>);
    void apply_video_sink_effect(ConnectionFromWebContent&, Media::VideoSinkHandle, VideoSinkEffect);
    VideoPresentationHost const& video_presentation_host() const { return m_video_presentation_host; }
    void add_animated_image(ConnectionFromWebContent&, Compositing::ImageFrameResourceId, AnimatedImage::Description);
    void remove_animated_image(ConnectionFromWebContent&, Compositing::ImageFrameResourceId);
    void start_animated_image(ConnectionFromWebContent&, Compositing::ImageFrameResourceId);
    void stop_animated_image(ConnectionFromWebContent&, Compositing::ImageFrameResourceId);
    void animated_image_frames_decoded(ConnectionFromWebContent&, i64 session_id, Vector<NonnullRefPtr<Gfx::Bitmap>>);
    void animated_image_decode_failed(ConnectionFromWebContent&, i64 session_id);
    // The client's images lost the decoder their sessions were on. Each keeps the frame it shows.
    void animated_image_decoder_lost(ConnectionFromWebContent&);
    AnimatedImage const* animated_image(ConnectionFromWebContent&, Compositing::ImageFrameResourceId) const;
    // The messages of WebContent and of a presentation that the scroll and input logic takes undecoded.
    IPC::RawMessage::OutcomeInRust handle_message_from_web_content(WebContentClientId, IPC::RawMessage&);
    // Hands a message that is prepared on another thread over to that thread as it arrives, payload and all.
    void prepare_message_from_web_content(WebContentClientId, IPC::RawMessage&);
    // Whether the next message of the client can be handled yet: one prepared on another thread can once that is done.
    bool is_web_content_message_ready(WebContentClientId, i32 message_id) const;
    IPC::RawMessage::OutcomeInRust handle_message_from_presentation(PresentationId, IPC::RawMessage&);
    IPC::RawMessage::OutcomeInRust handle_message_from_control(IPC::RawMessage&);
    IPC::RawMessage::OutcomeInRust handle_message_from_render_clock(WebContentClientId, IPC::RawMessage&);
    void did_refresh_display(u64 display_id, MonotonicTime refresh_time, AK::Duration refresh_interval);
    void set_context_visibility(Web::CompositorContextId, Compositing::ContextVisibility);
    // A screenshot for the Browser of a context of the client, which names the context and area once it has handed over
    // their frames. The Browser is answered through on_screenshot_taken.
    void request_screenshot(Compositing::ScreenshotRequestId, ConnectionFromWebContent& client);
    // Has each process that owns a descendant of the context in another process paint it, along with whatever lies below
    // it, and tells the client once every one of them has handed over its frames, or gone away. Only a screenshot that
    // the Browser asked the client for, of a context the client owns, has them paint.
    void prepare_remote_descendants_for_screenshot(ConnectionFromWebContent& client, Compositing::ScreenshotRequestId, Web::CompositorContextId);
    void screenshot_frame_ready(ConnectionFromWebContent& client, Compositing::ScreenshotRequestId, Web::CompositorContextId, Gfx::IntSize, Gfx::IntPoint origin);
    void cancel_screenshot(Compositing::ScreenshotRequestId);
    void did_paint_contexts_for_screenshot(ConnectionFromWebContent& painter, u64 preparation_id);
    Function<void(Compositing::ScreenshotRequestId, Optional<Gfx::ShareableBitmap>)> on_screenshot_taken;
    Optional<Gfx::ShareableBitmap> take_frame_snapshot(Web::CompositorContextId);
    void presented_bitmap_ready_to_paint(Web::CompositorContextId, i32 bitmap_id);

    struct PlaceholderCanvasAllocation {
        Compositing::CanvasId canvas_id;
        u64 secret { 0 };
    };
    PlaceholderCanvasAllocation allocate_placeholder_canvas(ConnectionFromWebContent&, Gfx::IntSize);
    void release_placeholder_canvas(ConnectionFromWebContent&, Compositing::CanvasId);
    void commit_placeholder_canvas(Compositing::CanvasId, u64 secret, RefPtr<Gfx::PaintingSurface> source_surface, Gfx::IntSize, bool origin_clean);
    struct PlaceholderCanvasPixels {
        Gfx::ShareableBitmap pixels;
        bool origin_clean { true };
    };
    PlaceholderCanvasPixels read_placeholder_canvas_pixels(ConnectionFromWebContent&, Compositing::CanvasId, Gfx::IntRect);
    // The size of the frame that a capture of the client's placeholder reads, if it may read it.
    Optional<Gfx::IntSize> placeholder_canvas_size_for_capture(WebContentClientId, Compositing::CanvasId);
    Optional<Gfx::IntSize> read_back_placeholder_canvas_for_capture(WebContentClientId, Compositing::CanvasId, Bytes pixels);
    // The size of an image frame that the client registered, or none if it has not registered one under the id.
    Optional<Gfx::IntSize> image_frame_size_for_capture(WebContentClientId, Compositing::ImageFrameResourceId) const;
    Optional<Gfx::IntSize> read_image_frame_for_capture(WebContentClientId, Compositing::ImageFrameResourceId, Bytes pixels) const;

    // The surfaces whose pixels other processes produce, which display lists draw by the handles of their app IDs.
    // Answers the handle of the new surface, or 0 where the app ID has one already.
    u64 create_external_surface(ConnectionFromExternalSurfaceProducer&, StringView app_id);
    void destroy_external_surfaces_of(ConnectionFromExternalSurfaceProducer&);
    // These answer false for a surface that is not the producer's, or a buffer that the surface does not have, or has
    // already where it is added.
    [[nodiscard]] bool destroy_external_surface(ConnectionFromExternalSurfaceProducer&, u64 handle);
    bool has_external_surface(ConnectionFromExternalSurfaceProducer& producer, u64 handle) { return external_surface_of(producer, handle); }
    u64 create_external_child_surface(ConnectionFromExternalSurfaceProducer&);
    // Takes the surface's children for its next commits, or says why not.
    ErrorOr<void> set_external_surface_children(ConnectionFromExternalSurfaceProducer&, u64 handle, Vector<ExternalSurfaceChild>);
    size_t external_surface_count_of(ConnectionFromExternalSurfaceProducer&) const;
    // How many buffers the producer's surface has, and how many of its commits wait on their acquire fences.
    size_t external_surface_buffer_count(ConnectionFromExternalSurfaceProducer&, u64 handle);
    size_t external_surface_pending_commit_count(ConnectionFromExternalSurfaceProducer&, u64 handle);
    [[nodiscard]] bool add_external_surface_buffer(ConnectionFromExternalSurfaceProducer&, u64 handle, u64 buffer_id, NonnullRefPtr<Gfx::Bitmap>);
    [[nodiscard]] ErrorOr<bool> add_external_surface_dmabuf(ConnectionFromExternalSurfaceProducer&, u64 handle, u64 buffer_id, Gfx::LinuxDmaBufHandle, bool has_alpha);
    [[nodiscard]] bool remove_external_surface_buffer(ConnectionFromExternalSurfaceProducer&, u64 handle, u64 buffer_id);
    [[nodiscard]] ErrorOr<bool> commit_external_surface(ConnectionFromExternalSurfaceProducer&, u64 handle, u64 buffer_id, u64 commit_id, Optional<IPC::File>, u64 configure_id, Gfx::IntSize size, Gfx::IntRect crop);
    // Input that a page left to an <app>, which goes to the producer of its surface, as configure() and pointer_event()
    // in ExternalSurfaceClient.ipc have it.
    void forward_pointer_event_to_external_surface(u64 handle, u32 kind, Gfx::FloatPoint position, Gfx::FloatSize box_size, u32 button, u32 buttons, Gfx::FloatPoint wheel_delta);
    void forward_key_event_to_external_surface(u64 handle, u32 key, bool pressed);
    // Asks the producer for frames of the size, and answers the client once a commit of that size is current, or when
    // the timeout passes.
    void configure_external_surface(ConnectionFromWebContent&, u64 request_id, u64 handle, Gfx::IntSize, u32 timeout_ms);
    void forget_external_surface_configure_requests_of(ConnectionFromWebContent&);

private:
    CompositorState(RefPtr<Gfx::SkiaBackendContext>, bool scrollbars_always_shown);

    ConnectionFromWebContent* web_content_client_if_present(WebContentClientId) const;

    // What the compositor keeps of a context to paint and present its frames.
    struct PresentedContext {
        AK_MAKE_NONCOPYABLE(PresentedContext);
        AK_MAKE_NONMOVABLE(PresentedContext);

    public:
        AK_ALLOC_WITH_KMALLOC;

        PresentedContext(CompositorState&, ConnectionFromWebContent&, OwnedCanvasSurfaces);

        ConnectionFromWebContent& web_content_client;
        ContextRasterTargets raster_targets;
        // What a painting of the page of the context draws with, and what a painting of the overlays over it does.
        DisplayListPainterResources page_painter_resources;
        DisplayListPainterResources overlay_painter_resources;
    };

    PresentedContext* presented_context_if_present(Web::CompositorContextId);
    PresentedContext& presented_context(Web::CompositorContextId);
    ConnectionFromPresentation* presentation_if_present(PresentationId) const;

    // The entry points of the hosts, which the logic in Rust talks to the process, paints and presents through. None of
    // them calls back into that logic.
    static RustFFI::FfiCompositorCoreHost core_host(CompositorState&);
    static RustFFI::FfiRasterHost raster_host(CompositorState&);
    // Makes the painter of a painting, which lives until the painting ends.
    Compositing::RustFFI::FfiRasterPainter begin_painting(Web::CompositorContextId, Gfx::PaintingSurface&, RustFFI::TargetState const&, RustFFI::PaintingResources, bool allows_lcd_text, float gain_map_headroom);
    static void end_painting(void* painter);
    bool create_store(Web::CompositorContextId, RustFFI::StoreKind, Gfx::IntSize, RustFFI::FfiNewStore&);
    void publish_stores(PresentationId, Web::CompositorContextId, bool added, ReadonlySpan<i32> bitmap_ids, ReadonlySpan<void*> images);
    void retire_published_stores(PresentationId, Web::CompositorContextId, ReadonlySpan<i32> bitmap_ids);
    bool take_registered_image_frames(Web::CompositorContextId, ReadonlySpan<u64> image_frame_ids);
    void set_drawn_resources(Web::CompositorContextId, RustFFI::FfiDrawnResources const&);
    bool context_holds_fonts(Web::CompositorContextId, ReadonlySpan<u64> font_ids);
    struct StagedRasterization;
    StagedRasterization* staged_rasterization(WebContentClientId, u64 token);
    bool staged_rasterization_has_resources(WebContentClientId, u64 token, ReadonlySpan<u64> font_ids, ReadonlySpan<u64> image_frame_ids);
    bool begin_staged_rasterization(WebContentClientId, u64 token, Gfx::PaintingSurface* snapshot, Compositing::RustFFI::FfiRasterPainter&);
    void finish_staged_rasterization(WebContentClientId, u64 token);
    CanvasHost& canvas_host_of(WebContentClientId);
    void begin_canvas_2d_painting(WebContentClientId, Compositing::CanvasId, RustFFI::FfiCanvas2DPainter&);
    bool end_canvas_2d_painting_reporting_whether_it_read_gpu_pixels_that_change_outside_skia();
    void report_live_content(Web::CompositorContextId, ReadonlySpan<u64> canvas_ids, ReadonlySpan<u64> video_sink_handles, ReadonlySpan<u64> external_surface_handles, void* receiver, void (*receive)(void*, RustFFI::FfiLiveContent const*));
    bool window_server_gpu_device(RustFFI::FfiWindowServerGpuDevice&);
    Gfx::PaintingSurface const* wrap_d3d12_resource_as_surface(void* resource, Gfx::IntSize);
    void finish_gpu_work();
    u64 submit_frame(Gfx::PaintingSurface*);
    void hand_off_once_gpu_work_is_scheduled(u64 token);
    void release_store_later(Web::CompositorContextId, i32 bitmap_id);
    void gpu_work_finished(u64 token);
    void schedule_gpu_completion_check();
    void check_gpu_completions();

    VSyncScheduler& vsync_scheduler_for_display(Optional<u64> display_id);
    void set_maximum_display_refresh_rate(double);
    void present_contexts_drawing_video_sink(ConnectionFromWebContent&, Media::VideoSinkHandle);
    void present_contexts_drawing_external_surface(u64 handle);
    enum class VideoSinkUpdateResult : u8 {
        NoUnpaintedSinkRequiresUpdates,
        UnpaintedSinkRequiresUpdates,
    };
    VideoSinkUpdateResult update_all_video_sinks();
    bool context_video_sinks_require_updates(Web::CompositorContextId);
    void update_unpainted_video_sinks();
    void schedule_unpainted_video_updates();
    int unpainted_video_update_interval_ms() const;

    HashMap<Web::CompositorContextId, NonnullOwnPtr<PresentedContext>> m_presented_contexts;

    struct StagedRasterization {
        AK_MAKE_NONCOPYABLE(StagedRasterization);
        AK_MAKE_NONMOVABLE(StagedRasterization);

    public:
        AK_ALLOC_WITH_KMALLOC;

        StagedRasterization() = default;

        DrawnFonts fonts;
        DrawnImageFrames image_frames;
        DisplayListRasterCache raster_cache;
        Optional<OwnedCanvasSurfaces> canvas_surfaces;
        Gfx::ShareableBitmap target_bitmap;
        RefPtr<Gfx::PaintingSurface> target_surface;
        // The painter is there while the target is painted into. It rasters a bitmap on the CPU, so the pixels match a
        // raster of the same list in any other process.
        Optional<DisplayListPainterResources> painter_resources;
        OwnPtr<SkiaPainter> painter;
    };
    HashMap<WebContentClientId, HashMap<u64, NonnullOwnPtr<StagedRasterization>>> m_staged_rasterizations;

    // A screenshot whose context has descendants in other processes, which waits for those processes to paint them.
    // The context and area of a screenshot, as named by the client the Browser asked for it.
    struct ScreenshotFrame {
        WebContentClientId client;
        Compositing::ScreenshotRequestId request_id;
        Web::CompositorContextId context_id;
        Gfx::IntSize size;
        Gfx::IntPoint origin;
    };
    void take_screenshot_of_frame(ScreenshotFrame);
    void finish_screenshot(Compositing::ScreenshotRequestId, Optional<Gfx::ShareableBitmap>);
    // The screenshots waiting for their clients to name their frames.
    HashMap<Compositing::ScreenshotRequestId, WebContentClientId> m_requested_screenshots;
    struct ScreenshotPreparation {
        WebContentClientId requester;
        Compositing::ScreenshotRequestId request_id;
        HashTable<WebContentClientId> awaited_painters;
        RefPtr<Core::Timer> deadline;
    };
    void finish_screenshot_preparation_if_done(u64 preparation_id);
    void finish_screenshot_preparation(u64 preparation_id);
    HashMap<u64, ScreenshotPreparation> m_screenshot_preparations;
    u64 m_next_screenshot_preparation_id { 1 };
    u64 m_next_web_content_client_id { 1 };
    HashMap<WebContentClientId, ConnectionFromWebContent*> m_web_content_clients;
    HashMap<u64, NonnullRefPtr<Core::Timer>> m_timers;

    RefPtr<Gfx::SkiaBackendContext> m_skia_backend_context;
    CanvasSurfaceRegistry m_canvas_surface_registry;
    CanvasHost* m_canvas_host_painting_2d_context { nullptr };
    HashMap<Optional<u64>, OwnPtr<VSyncScheduler>> m_vsync_schedulers_by_display;
    bool m_scheduling_external_surface_frame { false };
    double m_maximum_display_refresh_rate { 60.0 };
    HashTable<u64> m_gpu_work_in_flight;
    u64 m_next_gpu_work_token { 1 };
    Optional<u64> m_frame_being_submitted;
    Optional<u64> m_frame_submitted_with_no_gpu_work_in_flight;
    RefPtr<Core::Timer> m_gpu_completion_timer;
#ifdef USE_DIRECTX
    OwnPtr<Direct3DCompletionFence> m_gpu_completion_fence;
#endif
    // The contexts that draw a video sink with a new frame, while the video sinks are updated for a display tick.
    Vector<u64>* m_contexts_with_new_video_frames { nullptr };

    u64 m_next_presentation_id { 1 };
    HashMap<PresentationId, ConnectionFromPresentation*> m_presentations_by_id;

    struct VideoSinkState {
        OwnPtr<VideoPresentationSink> sink;
        bool requires_updates { false };
        bool was_ticking { false };
        bool published_frame_is_up_to_date { false };
        // A client waits for one request at a time, so the request it waits for is the last one it made.
        Optional<u64> up_to_date_request_token;
    };
    VideoSinkState* video_sink_state(ConnectionFromWebContent&, Media::VideoSinkHandle);
    void video_sink_present_needed(ConnectionFromWebContent&, Media::VideoSinkHandle);
    void video_sink_freshness_changed(ConnectionFromWebContent&, Media::VideoSinkHandle);
    void publish_video_sink_freshness(ConnectionFromWebContent&, Media::VideoSinkHandle, VideoSinkState&);

    struct ScreenshotSink {
        WebContentClientId client;
        Media::VideoSinkHandle handle;
        bool was_asked_to_catch_up { false };
        bool is_drawn { false };
    };
    // A screenshot that waits for the video sinks it draws to catch up to their clocks, ticking or not.
    struct PendingScreenshot {
        ScreenshotFrame frame;
        Gfx::ShareableBitmap target_bitmap;
        Vector<ScreenshotSink> sinks;
        RefPtr<Core::Timer> deadline;
    };
    void catch_up_newly_drawn_screenshot_sinks(PendingScreenshot&);
    VideoSinkState* screenshot_sink_state(ScreenshotSink const&);
    bool screenshot_sinks_have_caught_up(PendingScreenshot const&);
    void paint_screenshots_whose_sinks_have_caught_up();
    void paint_pending_screenshot(u64 screenshot_id);
    HashMap<u64, PendingScreenshot> m_pending_screenshots;
    bool m_screenshot_check_is_scheduled { false };
    u64 m_next_pending_screenshot_id { 1 };
    // The frame that a video sink of the client shows now, which is null for a sink that the client does not have or
    // that shows none.
    Optional<RetainedVideoFrame> current_video_frame(ConnectionFromWebContent&, Media::VideoSinkHandle);
    static bool video_sink_updates_are_needed(VideoSinkState const&);
    bool video_sink_is_painted_by_any_context(ConnectionFromWebContent*, Media::VideoSinkHandle) const;
    void update_unpainted_video_update_scheduling();
    HashMap<ConnectionFromWebContent*, HashMap<Media::VideoSinkHandle, VideoSinkState>> m_video_sink_states;
    VideoPresentationHost m_video_presentation_host;

    struct ExternalSurfaceBuffer {
        // Shared memory, or else a dma-buf and its import.
        RefPtr<Gfx::Bitmap> bitmap;
        RefPtr<ExternalSurfaceImage> image;
        Optional<Gfx::LinuxDmaBufHandle> dmabuf;
        // From when the producer commits the buffer until it is released to the producer again.
        bool is_held { false };
    };
    struct PendingExternalSurfaceCommit {
        u64 buffer_id { 0 };
        u64 commit_id { 0 };
        Optional<IPC::File> fence;
        RefPtr<Core::Notifier> notifier;
        u64 configure_id { 0 };
        Gfx::IntSize size;
        Gfx::IntRect crop;
        Vector<ExternalSurfaceChild> children;
    };
    // A commit that a surface can show: its buffer, the size it is drawn for, and its generation and ID.
    struct ExternalSurfaceShownCommit {
        u64 buffer_id { 0 };
        Gfx::IntSize size;
        u64 generation { 0 };
        u64 commit_id { 0 };
        // The part of the buffer to show, or empty for all of it.
        Gfx::IntRect crop;
        Vector<ExternalSurfaceChild> children;
    };
    struct ExternalSurface {
        ConnectionFromExternalSurfaceProducer* producer { nullptr };
        HashMap<u64, ExternalSurfaceBuffer> buffers;
        Vector<PendingExternalSurfaceCommit> pending_commits;
        Optional<u64> current_buffer_id;
        // The generation and the ID of the commit of the current buffer. Each commit of any surface has a generation
        // of its own.
        u64 generation { 0 };
        u64 commit_id { 0 };
        // The size the current commit is drawn for, and the part of its buffer it shows.
        Gfx::IntSize current_size;
        Gfx::IntRect current_crop;
        // The children the current commit draws, and those the producer set for its next commits.
        Vector<ExternalSurfaceChild> current_children;
        Vector<ExternalSurfaceChild> next_children;
        // A surface made by create_child_surface(), which only another surface draws, and the one whose children it
        // is now.
        bool is_child { false };
        Optional<u64> parent;
        // The last commit of another size than the current one. A page that still draws the surface at that size, as
        // during a resize that it waits on with configure_external_surface(), shows it rather than a stretched frame.
        Optional<ExternalSurfaceShownCommit> held;
        // The generation of the last commit that the producer heard was presented.
        u64 presented_generation { 0 };
        // The size the producer was last asked for, and the ID of that configure.
        Gfx::IntSize configured_size;
        u64 last_configure_id { 0 };
    };
    struct ExternalSurfaceConfigureRequest {
        ConnectionFromWebContent* client { nullptr };
        u64 request_id { 0 };
        u64 handle { 0 };
        Gfx::IntSize size;
        RefPtr<Core::Timer> timer;
    };
    // A buffer of an external surface that a frame drew, for the commit that it drew it for.
    struct ExternalSurfaceDraw {
        u64 handle { 0 };
        u64 buffer_id { 0 };
        RefPtr<Gfx::Bitmap const> bitmap;
        RefPtr<ExternalSurfaceImage> image;
        u64 generation { 0 };
        u64 commit_id { 0 };
    };
    ExternalSurface* external_surface_of(ConnectionFromExternalSurfaceProducer&, u64 handle);
    void remove_external_surface(u64 handle);
    // The commit that a page drawing the surface at the size shows: the current one, or else the held one if that one
    // is of the size.
    Optional<ExternalSurfaceShownCommit> external_surface_commit_shown_at(u64 handle, Gfx::IntSize drawn_size) const;
    Optional<ExternalSurfaceContent> external_surface_content(u64 handle, Gfx::IntSize drawn_size);
    // The surface's own buffer drawn at the size, and with `for_frame` the note that the next frame draws it. Its
    // children, if it has any, become layers of the content.
    Optional<ExternalSurfaceContent> external_surface_own_content(u64 handle, Gfx::IntSize drawn_size, bool for_frame);
    Optional<ExternalSurfaceContent> external_surface_content_with_children(u64 handle, Gfx::IntSize drawn_size, bool for_frame);
    // The surface whose <app> draws the surface, through its parents.
    u64 external_surface_root(u64 handle) const;
    // The content that a painting of a frame draws, which the frame that is submitted next is the one to present.
    Optional<ExternalSurfaceContent> external_surface_content_for_frame(u64 handle, Gfx::IntSize drawn_size);
    // A page draws the surface at the size: the producer is asked for frames of it if that is new.
    void note_external_surface_drawn_size(u64 handle, Gfx::IntSize);
    void send_external_surface_configure(u64 handle, ExternalSurface&, Gfx::IntSize);
    void answer_external_surface_configure_requests(u64 handle);
    void answer_external_surface_configure_request(u64 request_id, ConnectionFromWebContent*, bool matched);
    u64 external_surface_generation(u64 handle) const;
    void external_surface_draws_finished(u64 gpu_work_token);
    bool external_surface_buffer_is_drawn(u64 handle, u64 buffer_id) const;
    void release_external_surface_buffers_out_of_use(u64 handle, ExternalSurface&);
    void apply_ready_external_surface_commits(u64 handle);
    HashMap<u64, ExternalSurface> m_external_surfaces;
    u64 m_next_external_surface_generation { 1 };
    u64 m_next_external_child_surface_handle { 1 };
    // The size each surface is drawn at, by handle, also before a producer creates it.
    HashMap<u64, Gfx::IntSize> m_external_surface_drawn_sizes;
    Vector<ExternalSurfaceConfigureRequest> m_external_surface_configure_requests;
    // What paintings drew since a frame was last submitted, by surface, and what each submitted frame drew, by the
    // token of its GPU work, until that work is done.
    HashMap<u64, ExternalSurfaceDraw> m_external_surfaces_drawn_since_submit;
    HashMap<u64, Vector<ExternalSurfaceDraw>> m_external_surfaces_drawn_by_frames_in_flight;

    AnimatedImage* animated_image_mutable(ConnectionFromWebContent&, Compositing::ImageFrameResourceId);
    AnimatedImage* animated_image_with_session(ConnectionFromWebContent&, i64 session_id);
    bool animated_image_is_drawn(ConnectionFromWebContent*, Compositing::ImageFrameResourceId);
    void show_animated_image_frame(ConnectionFromWebContent*, Compositing::ImageFrameResourceId, Gfx::DecodedImageFrame const&);
    // A frame that names an animated image brings frame 0 with it, whichever frame the image is at.
    void show_animated_image_frames_in(PresentedContext&);
    void update_animated_images();
    void schedule_animated_image_update(AK::Duration delay);
    HashMap<ConnectionFromWebContent*, HashMap<u64, NonnullOwnPtr<AnimatedImage>>> m_animated_images;
    RefPtr<Core::Timer> m_animated_image_update_timer;
    RefPtr<Core::Timer> m_unpainted_video_update_timer;

    struct PlaceholderCanvas {
        ConnectionFromWebContent* owner { nullptr };
        u64 secret { 0 };
        PresentableSurfacePool presented_surfaces;
        RefPtr<Gfx::PaintingSurface> surface;
        Gfx::IntSize size;
        bool origin_clean { true };
    };
    HashMap<Compositing::CanvasId, PlaceholderCanvas> m_placeholder_canvases;
    PlaceholderCanvas* placeholder_canvas_of(WebContentClientId, Compositing::CanvasId);
    RefPtr<Compositing::RegisteredImageFrame> registered_image_frame_of(WebContentClientId, Compositing::ImageFrameResourceId) const;

    // What the threads that prepare the messages of WebContent wake the event loop through, to have it resume the
    // connection a message was prepared for.
    class ClientWorkQueueWake;
    NonnullRefPtr<ClientWorkQueueWake> m_client_work_queue_wake;

    // The logic of the compositor, which is Rust (compositor_core): the contexts, their scrolling and input, and when and
    // what of their frames is painted and presented. It is never entered while one of its own calls runs.
    RustFFI::CompositorCore* m_core { nullptr };
};

}
