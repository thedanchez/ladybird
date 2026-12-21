/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteString.h>
#include <AK/HashTable.h>
#include <AK/NumericLimits.h>
#include <Compositor/CompositorState.h>
#include <Compositor/ConnectionFromExternalSurfaceProducer.h>
#include <Compositor/ExternalSurfaceClientEndpoint.h>
#include <Compositor/ExternalSurfaceProducerListener.h>
#include <Compositor/ExternalSurfaceServerEndpoint.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibIPC/ConnectionToServer.h>
#include <Utilities/ExternalSurfaceBridge.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Socket.h>
#include <LibCore/StandardPaths.h>
#include <LibCore/System.h>
#include <LibIPC/Transport.h>
#include <LibIPC/File.h>
#include <LibTest/TestCase.h>
#include <sys/mman.h>
#include <unistd.h>

// The external surface producer: the one process that may create surfaces for <app> elements and hear their input.

static ByteString producer_socket_path(StringView name)
{
    return ByteString::formatted("{}/test-external-surface-{}-{}.sock", Core::StandardPaths::tempfile_directory(), name, getpid());
}

static void pump(Core::EventLoop& loop, Function<bool()> done)
{
    for (int i = 0; i < 200 && !done(); ++i) {
        loop.pump(Core::EventLoop::WaitMode::PollForEvents);
        usleep(1000);
    }
}

// Whether the server closed the connection: a read that ends at once.
static bool closed_by_server(Core::LocalSocket& socket)
{
    MUST(socket.set_blocking(true));
    u8 byte = 0;
    auto read = socket.read_some({ &byte, 1 });
    return !read.is_error() && read.value().is_empty();
}

TEST_CASE(a_connection_from_a_process_other_than_the_producer_is_refused)
{
    Core::EventLoop loop;
    auto path = producer_socket_path("other"sv);
    // The producer is our parent, so this process is someone else.
    MUST(Core::Environment::set(Compositor::ExternalSurfaceProducerListener::producer_pid_environment_variable, ByteString::number(getppid()), Core::Environment::Overwrite::Yes));
    auto listener = MUST(Compositor::ExternalSurfaceProducerListener::listen(path));
    int producers = 0;
    listener->on_producer = [&](NonnullOwnPtr<IPC::Transport>) { ++producers; };

    auto outsider = MUST(Core::LocalSocket::connect(path));
    pump(loop, [] { return false; });
    EXPECT_EQ(producers, 0);
    EXPECT(closed_by_server(*outsider));
    // Refused connections leave the path for the producer.
    EXPECT(!Core::System::stat(path).is_error());
    MUST(Core::Environment::unset(Compositor::ExternalSurfaceProducerListener::producer_pid_environment_variable));
}

TEST_CASE(the_producer_is_admitted_once_and_then_nothing_can_connect)
{
    Core::EventLoop loop;
    auto path = producer_socket_path("producer"sv);
    MUST(Core::Environment::set(Compositor::ExternalSurfaceProducerListener::producer_pid_environment_variable, ByteString::number(getpid()), Core::Environment::Overwrite::Yes));
    auto listener = MUST(Compositor::ExternalSurfaceProducerListener::listen(path));
    int producers = 0;
    listener->on_producer = [&](NonnullOwnPtr<IPC::Transport>) { ++producers; };

    auto producer = MUST(Core::LocalSocket::connect(path));
    pump(loop, [&] { return producers == 1; });
    EXPECT_EQ(producers, 1);
    // The socket's path is gone, so a second process has nothing to connect to.
    EXPECT(Core::System::stat(path).is_error());
    EXPECT(Core::LocalSocket::connect(path).is_error());
    pump(loop, [] { return false; });
    EXPECT_EQ(producers, 1);
    MUST(Core::Environment::unset(Compositor::ExternalSurfaceProducerListener::producer_pid_environment_variable));
}

// A producer, as the adapter is one: what it hears of its surfaces.
class Producer final : public IPC::ConnectionToServer<ExternalSurfaceClientEndpoint, ExternalSurfaceServerEndpoint> {
    C_OBJECT_ABSTRACT(Producer)

public:
    explicit Producer(NonnullOwnPtr<IPC::Transport> transport)
        : IPC::ConnectionToServer<ExternalSurfaceClientEndpoint, ExternalSurfaceServerEndpoint>(*this, move(transport))
    {
    }

    HashTable<u64> lost;
    bool died { false };

private:
    virtual void die() override { died = true; }
    virtual void buffer_released(u64, u64) override { }
    virtual void frame_presented(u64, u64) override { }
    virtual void configure(u64, Gfx::IntSize, u64) override { }
    virtual void pointer_event(u64, u32, Gfx::FloatPoint, Gfx::FloatSize, u32, u32, Gfx::FloatPoint) override { }
    virtual void key_event(u64, u32, bool) override { }
    virtual void surface_lost(u64 surface) override { lost.set(surface); }
};

// A Compositor without a GPU, with this process as its producer.
struct ProducerSession {
    Core::EventLoop loop;
    NonnullRefPtr<Compositor::CompositorState> state { Compositor::CompositorState::create(nullptr) };
    OwnPtr<Compositor::ExternalSurfaceProducerListener> listener;
    RefPtr<Compositor::ConnectionFromExternalSurfaceProducer> server;
    RefPtr<Producer> producer;

    ProducerSession()
    {
        auto path = producer_socket_path("session"sv);
        MUST(Core::Environment::set(Compositor::ExternalSurfaceProducerListener::producer_pid_environment_variable, ByteString::number(getpid()), Core::Environment::Overwrite::Yes));
        listener = MUST(Compositor::ExternalSurfaceProducerListener::listen(path));
        MUST(Core::Environment::unset(Compositor::ExternalSurfaceProducerListener::producer_pid_environment_variable));
        listener->on_producer = [this](NonnullOwnPtr<IPC::Transport> transport) {
            server = Compositor::ConnectionFromExternalSurfaceProducer::construct(move(transport), state, 1);
        };
        producer = adopt_ref(*new Producer(MUST(IPC::Transport::from_socket(MUST(Core::LocalSocket::connect(path))))));
        pump(loop, [this] { return server; });
        VERIFY(server);
    }

    u64 create_surface(StringView app_id)
    {
        producer->async_create_surface(app_id);
        auto handle = Compositor::external_surface_handle_for_app_id(app_id);
        pump(loop, [&] { return state->has_external_surface(*server, handle); });
        return handle;
    }

    void add_buffer(u64 surface, u64 buffer_id, Gfx::IntSize size, u32 pitch)
    {
        auto pixels = MUST(Core::AnonymousBuffer::create_with_size(static_cast<size_t>(pitch) * size.height()));
        producer->async_add_buffer(surface, buffer_id, pixels, size, pitch);
    }

    // Lets every message that was sent arrive.
    void settle()
    {
        pump(loop, [] { return false; });
    }
};

TEST_CASE(a_buffer_the_compositor_cannot_take_ends_its_surface_only)
{
    ProducerSession session;
    auto bad = session.create_surface("bad"sv);
    auto good = session.create_surface("good"sv);
    session.add_buffer(good, 1, { 4, 4 }, 16);
    // Rows that do not follow one another.
    session.add_buffer(bad, 1, { 4, 4 }, 15);
    session.settle();

    EXPECT(session.producer->lost.contains(bad));
    EXPECT(!session.producer->lost.contains(good));
    EXPECT(!session.state->has_external_surface(*session.server, bad));
    EXPECT(session.state->has_external_surface(*session.server, good));
    EXPECT(session.server->is_open());
    EXPECT(!session.producer->died);

    // What the producer sent for the surface before it heard is ignored; the other surface goes on.
    session.producer->async_commit(bad, 1, 1, {}, 0, {}, {});
    session.producer->async_remove_buffer(bad, 1);
    session.producer->async_commit(good, 1, 1, {}, 0, {}, {});
    session.settle();
    EXPECT(session.server->is_open());
    EXPECT(session.state->has_external_surface(*session.server, good));

    // The app ID may have a surface again.
    EXPECT_EQ(session.create_surface("bad"sv), bad);
    EXPECT(session.state->has_external_surface(*session.server, bad));
}

TEST_CASE(a_commit_of_a_buffer_the_surface_lacks_ends_the_surface_not_the_connection)
{
    ProducerSession session;
    auto surface = session.create_surface("app"sv);
    auto other = session.create_surface("other"sv);
    session.producer->async_commit(surface, 42, 1, {}, 0, {}, {});
    session.settle();
    EXPECT(session.producer->lost.contains(surface));
    EXPECT(session.state->has_external_surface(*session.server, other));
    EXPECT(session.server->is_open());
}

TEST_CASE(the_bridge_answers_with_errors_once_the_compositor_is_gone)
{
    Core::EventLoop loop;
    auto path = producer_socket_path("bridge"sv);
    MUST(Core::Environment::set(Compositor::ExternalSurfaceProducerListener::producer_pid_environment_variable, ByteString::number(getpid()), Core::Environment::Overwrite::Yes));
    auto listener = MUST(Compositor::ExternalSurfaceProducerListener::listen(path));
    MUST(Core::Environment::unset(Compositor::ExternalSurfaceProducerListener::producer_pid_environment_variable));
    bool admitted = false;
    // The Compositor takes the connection and closes it at once, as one that ends does.
    listener->on_producer = [&](NonnullOwnPtr<IPC::Transport>) { admitted = true; };

    auto* bridge = lbes_connect(path.characters());
    VERIFY(bridge);
    pump(loop, [&] { return admitted; });
    EXPECT(admitted);

    char node[64] {};
    u64 modifiers[4] {};
    EXPECT_EQ(lbes_create_surface(bridge, "app"), 0u);
    EXPECT_EQ(lbes_gpu_device(bridge, 0x34325241, node, sizeof(node), modifiers, 4), -1);
    lbes_commit(bridge, 1, 1, 1, -1, 0, 0, 0);

    bool disconnected = false;
    for (int i = 0; i < 200 && !disconnected; ++i) {
        lbes_dispatch(bridge, [](void* user_data, LbesEvent const* event) {
            if (event->kind == LBES_EVENT_DISCONNECTED)
                *static_cast<bool*>(user_data) = true;
        }, &disconnected);
        usleep(1000);
    }
    EXPECT(disconnected);
    lbes_disconnect(bridge);
}

using Limits = Compositor::ConnectionFromExternalSurfaceProducer;

TEST_CASE(a_producer_has_at_most_its_limit_of_surfaces)
{
    ProducerSession session;
    for (size_t i = 0; i < Limits::maximum_surfaces; ++i)
        session.create_surface(ByteString::formatted("app-{}", i));
    EXPECT_EQ(session.state->external_surface_count_of(*session.server), Limits::maximum_surfaces);
    session.producer->async_create_surface("one-more"sv);
    session.settle();
    EXPECT(!session.state->has_external_surface(*session.server, Compositor::external_surface_handle_for_app_id("one-more"sv)));
    EXPECT_EQ(session.state->external_surface_count_of(*session.server), Limits::maximum_surfaces);
    EXPECT(session.server->is_open());
}

TEST_CASE(a_buffer_past_the_limit_ends_its_surface)
{
    ProducerSession session;
    auto surface = session.create_surface("app"sv);
    auto other = session.create_surface("other"sv);
    for (size_t i = 0; i < Limits::maximum_buffers_per_surface; ++i)
        session.add_buffer(surface, i + 1, { 4, 4 }, 16);
    session.settle();
    EXPECT_EQ(session.state->external_surface_buffer_count(*session.server, surface), Limits::maximum_buffers_per_surface);
    EXPECT(!session.producer->lost.contains(surface));
    session.add_buffer(surface, Limits::maximum_buffers_per_surface + 1, { 4, 4 }, 16);
    session.settle();
    EXPECT(session.producer->lost.contains(surface));
    EXPECT(session.state->has_external_surface(*session.server, other));
    EXPECT(session.server->is_open());
}

TEST_CASE(a_commit_past_the_limit_of_those_waiting_on_fences_ends_its_surface)
{
    ProducerSession session;
    auto surface = session.create_surface("app"sv);
    session.add_buffer(surface, 1, { 4, 4 }, 16);
    // A fence that never signals: the read end of a pipe no one writes to.
    int pipe_fds[2];
    VERIFY(pipe(pipe_fds) == 0);
    for (size_t i = 0; i < Limits::maximum_pending_commits_per_surface; ++i)
        session.producer->async_commit(surface, 1, i + 1, MUST(IPC::File::clone_fd(pipe_fds[0])), 0, {}, {});
    session.settle();
    EXPECT_EQ(session.state->external_surface_pending_commit_count(*session.server, surface), Limits::maximum_pending_commits_per_surface);
    EXPECT(!session.producer->lost.contains(surface));
    session.producer->async_commit(surface, 1, Limits::maximum_pending_commits_per_surface + 1, MUST(IPC::File::clone_fd(pipe_fds[0])), 0, {}, {});
    session.settle();
    EXPECT(session.producer->lost.contains(surface));
    EXPECT(session.server->is_open());
    close(pipe_fds[0]);
    close(pipe_fds[1]);
}

TEST_CASE(sizes_are_positive_and_no_longer_than_the_limit)
{
    EXPECT(Compositor::is_valid_external_surface_size({ 1, 1 }));
    EXPECT(Compositor::is_valid_external_surface_size({ 16384, 16384 }));
    EXPECT(!Compositor::is_valid_external_surface_size({ 0, 0 }));
    EXPECT(!Compositor::is_valid_external_surface_size({ -1, 10 }));
    EXPECT(!Compositor::is_valid_external_surface_size({ 10, 16385 }));
    EXPECT(!Compositor::is_valid_external_surface_size({ NumericLimits<int>::max(), 1 }));
}

TEST_CASE(a_crop_lies_in_its_buffer)
{
    Gfx::IntSize buffer { 100, 50 };
    EXPECT(Compositor::external_surface_crop_lies_in({ 0, 0, 100, 50 }, buffer));
    EXPECT(Compositor::external_surface_crop_lies_in({ 10, 5, 90, 45 }, buffer));
    EXPECT(!Compositor::external_surface_crop_lies_in({ 11, 5, 90, 45 }, buffer));
    EXPECT(!Compositor::external_surface_crop_lies_in({ -1, 0, 10, 10 }, buffer));
    EXPECT(!Compositor::external_surface_crop_lies_in({ 0, 0, 0, 10 }, buffer));
    EXPECT(!Compositor::external_surface_crop_lies_in({ 0, 0, -5, 10 }, buffer));
    // x + width would overflow.
    EXPECT(!Compositor::external_surface_crop_lies_in({ NumericLimits<int>::max(), 0, NumericLimits<int>::max(), 10 }, buffer));
    EXPECT(!Compositor::external_surface_crop_lies_in({ 1, 0, NumericLimits<int>::max(), 10 }, buffer));
}

TEST_CASE(a_buffer_or_drawn_size_that_is_no_size_ends_its_surface)
{
    ProducerSession session;
    auto huge = session.create_surface("huge"sv);
    auto negative = session.create_surface("negative"sv);
    auto cropped = session.create_surface("cropped"sv);
    session.add_buffer(huge, 1, { 16385, 1 }, 16385 * 4);
    session.add_buffer(negative, 1, { 4, 4 }, 16);
    session.add_buffer(cropped, 1, { 4, 4 }, 16);
    session.producer->async_commit(negative, 1, 1, {}, 0, { -4, 4 }, {});
    // A crop outside the buffer is refused, and the whole buffer shown.
    session.producer->async_commit(cropped, 1, 1, {}, 0, {}, { 2, 2, NumericLimits<int>::max(), 2 });
    session.settle();
    EXPECT(session.producer->lost.contains(huge));
    EXPECT(session.producer->lost.contains(negative));
    EXPECT(!session.producer->lost.contains(cropped));
    EXPECT(session.state->has_external_surface(*session.server, cropped));
    EXPECT(session.server->is_open());
}

TEST_CASE(the_bridge_refuses_shared_memory_the_compositor_cannot_take)
{
    Core::EventLoop loop;
    auto state = Compositor::CompositorState::create(nullptr);
    auto path = producer_socket_path("bridge-shm"sv);
    MUST(Core::Environment::set(Compositor::ExternalSurfaceProducerListener::producer_pid_environment_variable, ByteString::number(getpid()), Core::Environment::Overwrite::Yes));
    auto listener = MUST(Compositor::ExternalSurfaceProducerListener::listen(path));
    MUST(Core::Environment::unset(Compositor::ExternalSurfaceProducerListener::producer_pid_environment_variable));
    RefPtr<Compositor::ConnectionFromExternalSurfaceProducer> server;
    listener->on_producer = [&](NonnullOwnPtr<IPC::Transport> transport) {
        server = Compositor::ConnectionFromExternalSurfaceProducer::construct(move(transport), state, 1);
    };
    auto* bridge = lbes_connect(path.characters());
    VERIFY(bridge);
    pump(loop, [&] { return server; });
    VERIFY(server);

    // A memfd made without MFD_ALLOW_SEALING cannot be sealed against shrinking, which the Compositor's IPC decoder
    // requires: sent, it would end the connection.
    int unsealable = memfd_create("unsealable", MFD_CLOEXEC);
    int sealable = memfd_create("sealable", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    VERIFY(unsealable >= 0 && sealable >= 0);
    VERIFY(ftruncate(unsealable, 64) == 0 && ftruncate(sealable, 64) == 0);
    EXPECT_EQ(lbes_add_shm_buffer(bridge, 1, 1, unsealable, 64, 4, 4, 16), -1);
    EXPECT_EQ(lbes_add_shm_buffer(bridge, 1, 2, sealable, 64, 4, 4, 16), 0);
    pump(loop, [] { return false; });
    EXPECT(server->is_open());
    close(unsealable);
    close(sealable);
    lbes_disconnect(bridge);
}
