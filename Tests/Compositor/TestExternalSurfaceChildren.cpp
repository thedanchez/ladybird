/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/NumericLimits.h>
#include <Compositor/CompositorState.h>
#include <Compositor/ConnectionFromExternalSurfaceProducer.h>
#include <Compositor/ExternalSurfaceClientEndpoint.h>
#include <Compositor/ExternalSurfaceProducerListener.h>
#include <Compositor/ExternalSurfaceServerEndpoint.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Socket.h>
#include <LibCore/StandardPaths.h>
#include <LibIPC/ConnectionToServer.h>
#include <LibIPC/Transport.h>
#include <LibTest/TestCase.h>
#include <unistd.h>

// The children of an external surface (Wayland subsurfaces): where they are drawn, and which lists the Compositor
// refuses. A refused list ends that one surface; the producer's connection and its other surfaces go on.

using Compositor::ExternalSurfaceChild;
using Compositor::ExternalSurfacePlacedLayer;

static Vector<ExternalSurfacePlacedLayer> place(u64 root, Gfx::IntRect picture, HashMap<u64, Vector<ExternalSurfaceChild>> const& children)
{
    return Compositor::place_external_surface_layers(root, picture, [&](u64 of) -> ReadonlySpan<ExternalSurfaceChild> {
        auto found = children.find(of);
        return found == children.end() ? ReadonlySpan<ExternalSurfaceChild> {} : found->value.span();
    });
}

TEST_CASE(children_are_drawn_under_or_over_their_parent_at_their_places)
{
    HashMap<u64, Vector<ExternalSurfaceChild>> children;
    // Bottom to top: 2 under the root, 3 over it, and 4 over 3, which is placed from 3's top left.
    children.set(1, { { 2, { 2, 3, 4, 4 }, false }, { 3, { 10, 0, 4, 4 }, true }, { 5, { 200, 200, 4, 4 }, true } });
    children.set(3, { { 4, { 1, 1, 2, 2 }, true } });
    auto layers = place(1, { 0, 0, 100, 50 }, children);
    Vector<ExternalSurfacePlacedLayer> expected { { 2, { 2, 3, 4, 4 } }, { 1, { 0, 0, 100, 50 } }, { 3, { 10, 0, 4, 4 } }, { 4, { 11, 1, 2, 2 } } };
    // 5 lies wholly outside the picture, so nothing of it is drawn.
    EXPECT_EQ(layers, expected);
}

TEST_CASE(a_child_partly_outside_keeps_its_place_and_the_picture_clips_it)
{
    HashMap<u64, Vector<ExternalSurfaceChild>> children;
    children.set(1, { { 2, { -2, -2, 4, 4 }, true } });
    auto layers = place(1, { 0, 0, 10, 10 }, children);
    Vector<ExternalSurfacePlacedLayer> expected { { 1, { 0, 0, 10, 10 } }, { 2, { -2, -2, 4, 4 } } };
    EXPECT_EQ(layers, expected);
}

TEST_CASE(placement_stops_at_a_cycle_and_at_the_nesting_limit)
{
    HashMap<u64, Vector<ExternalSurfaceChild>> children;
    // 2 lists the root again, which is drawn once.
    children.set(1, { { 2, { 0, 0, 4, 4 }, true } });
    children.set(2, { { 1, { 0, 0, 4, 4 }, true } });
    auto layers = place(1, { 0, 0, 10, 10 }, children);
    EXPECT_EQ(layers.size(), 2u);

    // A chain six deep: the root and four levels of children are drawn.
    HashMap<u64, Vector<ExternalSurfaceChild>> chain;
    for (u64 level = 10; level < 16; ++level)
        chain.set(level, { { level + 1, { 0, 0, 4, 4 }, true } });
    EXPECT_EQ(place(10, { 0, 0, 10, 10 }, chain).size(), 1u + Compositor::maximum_external_surface_nesting);
}

TEST_CASE(a_place_is_a_size_no_further_off_than_a_side_may_be_long)
{
    EXPECT(Compositor::is_valid_external_surface_child_place({ -16384, 16384, 1, 1 }));
    EXPECT(!Compositor::is_valid_external_surface_child_place({ 16385, 0, 1, 1 }));
    EXPECT(!Compositor::is_valid_external_surface_child_place({ NumericLimits<int>::max(), 0, 1, 1 }));
    EXPECT(!Compositor::is_valid_external_surface_child_place({ NumericLimits<int>::min(), 0, 1, 1 }));
    EXPECT(!Compositor::is_valid_external_surface_child_place({ 0, 0, 0, 1 }));
    EXPECT(!Compositor::is_valid_external_surface_child_place({ 0, 0, 16385, 1 }));
}

class Producer final : public IPC::ConnectionToServer<ExternalSurfaceClientEndpoint, ExternalSurfaceServerEndpoint> {
    C_OBJECT_ABSTRACT(Producer)

public:
    explicit Producer(NonnullOwnPtr<IPC::Transport> transport)
        : IPC::ConnectionToServer<ExternalSurfaceClientEndpoint, ExternalSurfaceServerEndpoint>(*this, move(transport))
    {
    }

    HashTable<u64> lost;

private:
    virtual void die() override { }
    virtual void buffer_released(u64, u64) override { }
    virtual void frame_presented(u64, u64) override { }
    virtual void configure(u64, Gfx::IntSize, u64) override { }
    virtual void pointer_event(u64, u32, Gfx::FloatPoint, Gfx::FloatSize, u32, u32, Gfx::FloatPoint) override { }
    virtual void key_event(u64, u32, bool) override { }
    virtual void surface_lost(u64 surface) override { lost.set(surface); }
};

static void pump(Core::EventLoop& loop, Function<bool()> done)
{
    for (int i = 0; i < 200 && !done(); ++i) {
        loop.pump(Core::EventLoop::WaitMode::PollForEvents);
        usleep(1000);
    }
}

// A Compositor without a GPU, with this process as its producer.
struct Session {
    Core::EventLoop loop;
    NonnullRefPtr<Compositor::CompositorState> state { Compositor::CompositorState::create(nullptr) };
    OwnPtr<Compositor::ExternalSurfaceProducerListener> listener;
    RefPtr<Compositor::ConnectionFromExternalSurfaceProducer> server;
    RefPtr<Producer> producer;
    u64 next_child { 1 };

    Session()
    {
        auto path = ByteString::formatted("{}/test-external-surface-children-{}.sock", Core::StandardPaths::tempfile_directory(), getpid());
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

    u64 window(StringView app_id)
    {
        producer->async_create_surface(app_id);
        auto handle = Compositor::external_surface_handle_for_app_id(app_id);
        pump(loop, [&] { return state->has_external_surface(*server, handle); });
        return handle;
    }

    // NB: Child handles are given in order; nothing else makes them in this Compositor.
    u64 child()
    {
        producer->async_create_child_surface();
        auto handle = (1ull << 63) | next_child++;
        pump(loop, [&] { return state->has_external_surface(*server, handle); });
        return handle;
    }

    void set_children(u64 parent, Vector<ExternalSurfaceChild> const& children)
    {
        Vector<u64> handles;
        Vector<Gfx::IntRect> places;
        u32 above = 0;
        for (size_t i = 0; i < children.size(); ++i) {
            handles.append(children[i].handle);
            places.append(children[i].place);
            if (children[i].above)
                above |= 1u << i;
        }
        producer->async_set_children(parent, handles, places, above);
        settle();
    }

    void settle() { pump(loop, [] { return false; }); }

    // The list ended that one surface: the connection, and the window beside it, go on.
    bool ended_only(u64 surface, u64 bystander)
    {
        return producer->lost.contains(surface) && !state->has_external_surface(*server, surface)
            && state->has_external_surface(*server, bystander) && server->is_open();
    }
};

static Gfx::IntRect const somewhere { 0, 0, 10, 10 };

TEST_CASE(a_list_of_the_producers_child_surfaces_is_taken)
{
    Session session;
    auto window = session.window("app"sv);
    auto under = session.child();
    auto over = session.child();
    session.set_children(window, { { under, somewhere, false }, { over, { 5, 5, 10, 10 }, true } });
    EXPECT(!session.producer->lost.contains(window));
    EXPECT(session.state->has_external_surface(*session.server, window));
    // The same children again, and then none, are taken too.
    session.set_children(window, { { under, somewhere, false } });
    session.set_children(window, {});
    EXPECT(!session.producer->lost.contains(window));
}

TEST_CASE(a_list_longer_than_the_limit_ends_its_surface)
{
    Session session;
    auto window = session.window("app"sv);
    auto bystander = session.window("other"sv);
    Vector<ExternalSurfaceChild> list;
    for (size_t i = 0; i <= Compositor::maximum_external_surface_children; ++i)
        list.append({ session.child(), somewhere, true });
    session.set_children(window, list);
    EXPECT(session.ended_only(window, bystander));
}

TEST_CASE(a_child_the_producer_did_not_make_as_one_ends_the_surface)
{
    Session session;
    auto bystander = session.window("other"sv);
    // A handle no surface has.
    auto window = session.window("app"sv);
    session.set_children(window, { { 0x1234, somewhere, true } });
    EXPECT(session.ended_only(window, bystander));
    // A window, which an <app> draws, as a child.
    auto second = session.window("second"sv);
    auto third = session.window("third"sv);
    session.set_children(second, { { third, somewhere, true } });
    EXPECT(session.ended_only(second, bystander));
    // The surface itself.
    auto fourth = session.window("fourth"sv);
    session.set_children(fourth, { { fourth, somewhere, true } });
    EXPECT(session.ended_only(fourth, bystander));
}

TEST_CASE(a_child_of_another_surface_or_listed_twice_ends_the_surface)
{
    Session session;
    auto bystander = session.window("other"sv);
    auto first = session.window("first"sv);
    auto second = session.window("second"sv);
    auto child = session.child();
    session.set_children(first, { { child, somewhere, true } });
    session.set_children(second, { { child, somewhere, true } });
    EXPECT(session.ended_only(second, bystander));
    EXPECT(!session.producer->lost.contains(first));

    auto third = session.window("third"sv);
    auto twice = session.child();
    session.set_children(third, { { twice, somewhere, true }, { twice, { 1, 1, 2, 2 }, false } });
    EXPECT(session.ended_only(third, bystander));
}

TEST_CASE(a_cycle_ends_the_surface_that_would_close_it)
{
    Session session;
    auto bystander = session.window("app"sv);
    auto outer = session.child();
    auto inner = session.child();
    session.set_children(outer, { { inner, somewhere, true } });
    EXPECT(session.producer->lost.is_empty());
    // inner listing outer, whose child it is, would draw outer inside itself.
    session.set_children(inner, { { outer, somewhere, true } });
    EXPECT(session.ended_only(inner, bystander));
    EXPECT(session.state->has_external_surface(*session.server, outer));
}

TEST_CASE(nesting_deeper_than_the_limit_ends_the_surface)
{
    Session session;
    auto window = session.window("app"sv);
    auto parent = window;
    for (size_t level = 0; level < Compositor::maximum_external_surface_nesting; ++level) {
        auto child = session.child();
        session.set_children(parent, { { child, somewhere, true } });
        parent = child;
    }
    EXPECT(session.producer->lost.is_empty());
    auto one_too_deep = session.child();
    session.set_children(parent, { { one_too_deep, somewhere, true } });
    EXPECT(session.ended_only(parent, window));
}

TEST_CASE(a_place_that_overflows_or_lies_too_far_ends_the_surface)
{
    Session session;
    auto bystander = session.window("other"sv);
    auto window = session.window("app"sv);
    session.set_children(window, { { session.child(), { NumericLimits<int>::max(), 0, 10, 10 }, true } });
    EXPECT(session.ended_only(window, bystander));
    auto second = session.window("second"sv);
    session.set_children(second, { { session.child(), { 0, 0, 0, 10 }, true } });
    EXPECT(session.ended_only(second, bystander));
}

TEST_CASE(a_list_without_a_place_for_each_child_ends_the_surface)
{
    Session session;
    auto bystander = session.window("other"sv);
    auto window = session.window("app"sv);
    auto child = session.child();
    session.producer->async_set_children(window, Vector<u64> { child }, Vector<Gfx::IntRect> {}, 0);
    session.settle();
    EXPECT(session.ended_only(window, bystander));
}
