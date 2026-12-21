/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "ExternalSurfaceBridge.h"
#include <AK/ConditionVariable.h>
#include <AK/Mutex.h>
#include <AK/Vector.h>
#include <Compositor/ExternalSurfaceClientEndpoint.h>
#include <Compositor/ExternalSurfaceServerEndpoint.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Socket.h>
#include <LibIPC/ConnectionToServer.h>
#include <LibIPC/Transport.h>
#include <LibThreading/Thread.h>
#include <dirent.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define LBES_EXPORT __attribute__((visibility("default")))

// NB: Each bridge runs its connection on a thread of its own, whose event loop the IPC transport hands messages to.
//     Calls from the producer's thread run there, and what the Compositor sends waits in a queue for lbes_dispatch().

class BridgeConnection;

struct LbesBridge {
    RefPtr<Threading::Thread> thread;
    RefPtr<Core::WeakEventLoopReference> event_loop;
    RefPtr<BridgeConnection> connection;
    Core::EventLoop* loop { nullptr };
    bool connected { false };
    bool started { false };
    Mutex start_mutex;
    ConditionVariable started_condition { start_mutex };

    Mutex event_mutex;
    Vector<LbesEvent> events;
    int event_fd { -1 };

    void push(LbesEvent const& event)
    {
        {
            MutexLocker locker(event_mutex);
            events.append(event);
        }
        u64 one = 1;
        [[maybe_unused]] auto written = write(event_fd, &one, sizeof(one));
    }

    // Runs the steps on the bridge's thread and waits for them.
    template<typename Steps>
    void run_and_wait(Steps&& steps)
    {
        Mutex mutex;
        ConditionVariable condition { mutex };
        bool done = false;
        event_loop->deferred_invoke([&] {
            steps();
            MutexLocker locker(mutex);
            done = true;
            condition.signal();
        });
        MutexLocker locker(mutex);
        while (!done)
            condition.wait();
    }

    // Runs the steps on the bridge's thread, in order with the others.
    void run(Function<void()> steps)
    {
        event_loop->deferred_invoke(move(steps));
    }
};

class BridgeConnection final
    : public IPC::ConnectionToServer<ExternalSurfaceClientEndpoint, ExternalSurfaceServerEndpoint> {
    C_OBJECT_ABSTRACT(BridgeConnection)

public:
    BridgeConnection(NonnullOwnPtr<IPC::Transport> transport, LbesBridge& bridge)
        : IPC::ConnectionToServer<ExternalSurfaceClientEndpoint, ExternalSurfaceServerEndpoint>(*this, move(transport))
        , m_bridge(bridge)
    {
    }

private:
    virtual void die() override
    {
        LbesEvent event {};
        event.kind = LBES_EVENT_DISCONNECTED;
        m_bridge.push(event);
    }

    virtual void buffer_released(u64 surface, u64 buffer_id) override
    {
        LbesEvent event {};
        event.kind = LBES_EVENT_BUFFER_RELEASED;
        event.surface = surface;
        event.buffer_id = buffer_id;
        m_bridge.push(event);
    }

    virtual void frame_presented(u64 surface, u64 commit_id) override
    {
        timespec now {};
        clock_gettime(CLOCK_MONOTONIC, &now);
        LbesEvent event {};
        event.kind = LBES_EVENT_FRAME_PRESENTED;
        event.surface = surface;
        event.commit_id = commit_id;
        event.presented_time_ns = static_cast<u64>(now.tv_sec) * 1'000'000'000 + static_cast<u64>(now.tv_nsec);
        m_bridge.push(event);
    }

    virtual void configure(u64 surface, Gfx::IntSize size, u64 configure_id) override
    {
        LbesEvent event {};
        event.kind = LBES_EVENT_CONFIGURE;
        event.surface = surface;
        event.width = size.width();
        event.height = size.height();
        event.configure_id = configure_id;
        m_bridge.push(event);
    }

    virtual void pointer_event(u64 surface, u32 kind, Gfx::FloatPoint position, Gfx::FloatSize box_size, u32 button, u32 buttons, Gfx::FloatPoint wheel_delta) override
    {
        LbesEvent event {};
        event.kind = LBES_EVENT_POINTER;
        event.surface = surface;
        event.pointer_kind = kind;
        event.x = position.x();
        event.y = position.y();
        event.box_width = box_size.width();
        event.box_height = box_size.height();
        event.button = button;
        event.buttons = buttons;
        event.wheel_x = wheel_delta.x();
        event.wheel_y = wheel_delta.y();
        m_bridge.push(event);
    }

    virtual void surface_lost(u64 surface) override
    {
        LbesEvent event {};
        event.kind = LBES_EVENT_SURFACE_LOST;
        event.surface = surface;
        m_bridge.push(event);
    }

    virtual void key_event(u64 surface, u32 keycode, bool pressed) override
    {
        LbesEvent event {};
        event.kind = LBES_EVENT_KEY;
        event.surface = surface;
        event.keycode = keycode;
        event.pressed = pressed;
        m_bridge.push(event);
    }

    LbesBridge& m_bridge;
};

extern "C" {

LBES_EXPORT LbesBridge* lbes_connect(char const* socket_path)
{
    auto* bridge = new LbesBridge;
    bridge->event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (bridge->event_fd < 0) {
        delete bridge;
        return nullptr;
    }
    ByteString path { socket_path };
    bridge->thread = Threading::Thread::construct("ExternalSurfaceBridge"sv, [bridge, path]() -> intptr_t {
        Core::EventLoop loop;
        {
            MutexLocker locker(bridge->start_mutex);
            bridge->loop = &loop;
            bridge->event_loop = Core::EventLoop::current_weak();
            auto socket = Core::LocalSocket::connect(path);
            if (!socket.is_error()) {
                auto transport = IPC::Transport::from_socket(socket.release_value());
                if (!transport.is_error()) {
                    bridge->connection = adopt_ref(*new BridgeConnection(transport.release_value(), *bridge));
                    bridge->connected = true;
                }
            }
            bridge->started = true;
            bridge->started_condition.signal();
            if (!bridge->connected)
                return 1;
        }
        auto exit_code = loop.exec();
        bridge->connection = nullptr;
        return exit_code;
    });
    bridge->thread->start();
    {
        MutexLocker locker(bridge->start_mutex);
        while (!bridge->started)
            bridge->started_condition.wait();
    }
    if (!bridge->connected) {
        (void)bridge->thread->join();
        close(bridge->event_fd);
        delete bridge;
        return nullptr;
    }
    return bridge;
}

LBES_EXPORT void lbes_disconnect(LbesBridge* bridge)
{
    bridge->run([bridge] {
        if (bridge->connection)
            bridge->connection->shutdown();
        bridge->loop->quit(0);
    });
    (void)bridge->thread->join();
    close(bridge->event_fd);
    delete bridge;
}

LBES_EXPORT int lbes_event_fd(LbesBridge* bridge)
{
    return bridge->event_fd;
}

LBES_EXPORT size_t lbes_dispatch(LbesBridge* bridge, LbesEventCallback callback, void* user_data)
{
    u64 count = 0;
    [[maybe_unused]] auto read_bytes = read(bridge->event_fd, &count, sizeof(count));
    Vector<LbesEvent> events;
    {
        MutexLocker locker(bridge->event_mutex);
        events = move(bridge->events);
    }
    for (auto const& event : events)
        callback(user_data, &event);
    return events.size();
}

// The device file of the render node, from /dev/dri.
static Optional<ByteString> render_node_path(Gfx::DrmRenderNode const& node)
{
    auto* directory = opendir("/dev/dri");
    if (!directory)
        return {};
    Optional<ByteString> path;
    while (auto* entry = readdir(directory)) {
        if (!StringView { entry->d_name, strlen(entry->d_name) }.starts_with("renderD"sv))
            continue;
        auto candidate = ByteString::formatted("/dev/dri/{}", entry->d_name);
        struct stat status {};
        if (stat(candidate.characters(), &status) == 0 && S_ISCHR(status.st_mode) && major(status.st_rdev) == node.major && minor(status.st_rdev) == node.minor) {
            path = candidate;
            break;
        }
    }
    closedir(directory);
    return path;
}

LBES_EXPORT int lbes_gpu_device(LbesBridge* bridge, uint32_t drm_format, char* path_buffer, size_t path_buffer_size, uint64_t* modifiers, size_t max_modifiers)
{
    int result = -1;
    bridge->run_and_wait([&] {
        auto answer = bridge->connection->send_sync_but_allow_failure<Messages::ExternalSurfaceServer::GpuDevice>(drm_format);
        if (!answer)
            return;
        auto& response = *answer;
        auto node = response.render_node();
        if (!node.has_value() || response.modifiers().is_empty())
            return;
        auto path = render_node_path(*node);
        if (!path.has_value() || path->length() + 1 > path_buffer_size)
            return;
        memcpy(path_buffer, path->characters(), path->length() + 1);
        size_t count = min(max_modifiers, response.modifiers().size());
        for (size_t i = 0; i < count; ++i)
            modifiers[i] = response.modifiers()[i];
        result = static_cast<int>(count);
    });
    return result;
}

LBES_EXPORT uint64_t lbes_create_surface(LbesBridge* bridge, char const* app_id)
{
    u64 handle = 0;
    auto app_id_string = String::from_utf8(StringView { app_id, strlen(app_id) });
    if (app_id_string.is_error())
        return 0;
    bridge->run_and_wait([&] {
        if (auto answer = bridge->connection->send_sync_but_allow_failure<Messages::ExternalSurfaceServer::CreateSurface>(app_id_string.value()))
            handle = answer->surface_handle();
    });
    return handle;
}

LBES_EXPORT uint64_t lbes_create_child_surface(LbesBridge* bridge)
{
    u64 handle = 0;
    bridge->run_and_wait([&] {
        if (auto answer = bridge->connection->send_sync_but_allow_failure<Messages::ExternalSurfaceServer::CreateChildSurface>())
            handle = answer->surface_handle();
    });
    return handle;
}

LBES_EXPORT int lbes_set_children(LbesBridge* bridge, uint64_t surface, LbesChild const* children, uint32_t count)
{
    if (count > 16)
        return -1;
    Vector<u64> handles;
    Vector<Gfx::IntRect> places;
    u32 above = 0;
    for (u32 i = 0; i < count; ++i) {
        handles.append(children[i].surface);
        places.append({ children[i].x, children[i].y, children[i].width, children[i].height });
        if (children[i].above)
            above |= 1u << i;
    }
    bridge->run([bridge, surface, handles = move(handles), places = move(places), above]() mutable {
        bridge->connection->async_set_children(surface, move(handles), move(places), above);
    });
    return 0;
}

LBES_EXPORT void lbes_destroy_surface(LbesBridge* bridge, uint64_t surface)
{
    bridge->run([bridge, surface] { bridge->connection->async_destroy_surface(surface); });
}

LBES_EXPORT int lbes_add_shm_buffer(LbesBridge* bridge, uint64_t surface, uint64_t buffer_id, int fd, size_t size, int32_t width, int32_t height, uint32_t pitch)
{
    auto duplicate = dup(fd);
    if (duplicate < 0)
        return -1;
    auto buffer = Core::AnonymousBuffer::create_from_anon_fd(duplicate, size);
    if (buffer.is_error())
        return -1;
    // NB: The Compositor takes shared memory only if it holds `size` bytes and is sealed against shrinking, and a
    //     message it cannot take ends the whole connection; memory that cannot be sealed is refused here instead.
    if (buffer.value().validate_backing_size().is_error())
        return -1;
    bridge->run([bridge, surface, buffer_id, buffer = buffer.release_value(), width, height, pitch] {
        bridge->connection->async_add_buffer(surface, buffer_id, buffer, { width, height }, pitch);
    });
    return 0;
}

LBES_EXPORT int lbes_add_dmabuf_buffer(LbesBridge* bridge, uint64_t surface, uint64_t buffer_id, LbesDmabuf const* dmabuf, int has_alpha)
{
    if (dmabuf->plane_count == 0 || dmabuf->plane_count > LBES_MAX_PLANES)
        return -1;
    Gfx::LinuxDmaBufHandle handle;
    handle.size = { dmabuf->width, dmabuf->height };
    handle.drm_format = dmabuf->drm_format;
    handle.modifier = dmabuf->modifier;
    // NB: Wayland sends an fd per plane, and the planes of one buffer (pixels and compression metadata) arrive as
    //     several fds for the same dma-buf. Those become one object, which is what an importer can bind.
    Vector<struct stat, LBES_MAX_PLANES> objects;
    for (u32 plane = 0; plane < dmabuf->plane_count; ++plane) {
        struct stat status;
        if (fstat(dmabuf->fds[plane], &status) < 0)
            return -1;
        auto object_index = objects.find_first_index_if([&](auto const& object) { return object.st_dev == status.st_dev && object.st_ino == status.st_ino; });
        if (!object_index.has_value()) {
            auto file = IPC::File::clone_fd(dmabuf->fds[plane]);
            if (file.is_error())
                return -1;
            object_index = handle.objects.size();
            handle.objects.append(file.release_value());
            objects.append(status);
        }
        handle.planes.append({ .object_index = static_cast<u32>(*object_index), .offset = dmabuf->offsets[plane], .pitch = dmabuf->strides[plane] });
    }
    bridge->run([bridge, surface, buffer_id, handle = move(handle), has_alpha]() mutable {
        bridge->connection->async_add_dmabuf_buffer(surface, buffer_id, move(handle), has_alpha != 0);
    });
    return 0;
}

LBES_EXPORT void lbes_remove_buffer(LbesBridge* bridge, uint64_t surface, uint64_t buffer_id)
{
    bridge->run([bridge, surface, buffer_id] { bridge->connection->async_remove_buffer(surface, buffer_id); });
}

LBES_EXPORT void lbes_commit(LbesBridge* bridge, uint64_t surface, uint64_t buffer_id, uint64_t commit_id, int acquire_fence, uint64_t configure_id, int32_t width, int32_t height)
{
    lbes_commit_cropped(bridge, surface, buffer_id, commit_id, acquire_fence, configure_id, width, height, 0, 0, 0, 0);
}

LBES_EXPORT void lbes_commit_cropped(LbesBridge* bridge, uint64_t surface, uint64_t buffer_id, uint64_t commit_id, int acquire_fence, uint64_t configure_id, int32_t width, int32_t height, int32_t crop_x, int32_t crop_y, int32_t crop_width, int32_t crop_height)
{
    Optional<IPC::File> fence;
    if (acquire_fence >= 0) {
        auto file = IPC::File::clone_fd(acquire_fence);
        if (!file.is_error())
            fence = file.release_value();
    }
    Gfx::IntRect crop { crop_x, crop_y, crop_width, crop_height };
    bridge->run([bridge, surface, buffer_id, commit_id, fence = move(fence), configure_id, width, height, crop]() mutable {
        bridge->connection->async_commit(surface, buffer_id, commit_id, move(fence), configure_id, { width, height }, crop);
    });
}
}
