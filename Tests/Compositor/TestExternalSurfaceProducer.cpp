/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteString.h>
#include <Compositor/ExternalSurfaceProducerListener.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Socket.h>
#include <LibCore/StandardPaths.h>
#include <LibCore/System.h>
#include <LibIPC/Transport.h>
#include <LibTest/TestCase.h>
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
