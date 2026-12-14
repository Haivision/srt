/*
 * SRT - Secure, Reliable, Transport
 * Copyright (c) 2026 Haivision Systems Inc.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 */

// Tests of fork() in an application using SRT. See the ENABLE_ATFORK_LEAK
// build option for the conditions under which fork() is supported.

#include "gtest/gtest.h"
#include "test_env.h"

#if HAVE_PTHREAD_ATFORK

#include <atomic>
#include <thread>
#include <chrono>
#include <cstring>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

#include "srt.h"
#include "netinet_any.h"

using srt::sockaddr_any;

namespace
{

const int CHILD_TIMEOUT_S = 10;

sockaddr_any loopback(int port)
{
    sockaddr_any sa(AF_INET);
    sa.sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.hport(port);
    return sa;
}

// Creates a listener bound to a system-selected port on the loopback device.
SRTSOCKET makeListener(int& w_port)
{
    SRTSOCKET s = srt_create_socket();
    if (s == SRT_INVALID_SOCK)
        return s;
    sockaddr_any sa = loopback(0);
    if (srt_bind(s, sa.get(), sa.size()) == SRT_ERROR || srt_listen(s, 5) == SRT_ERROR)
    {
        srt_close(s);
        return SRT_INVALID_SOCK;
    }
    sockaddr_any bound;
    int len = (int)bound.storage_size();
    srt_getsockname(s, bound.get(), &len);
    w_port = bound.hport();
    return s;
}

bool makeConnection(SRTSOCKET& w_lsn, SRTSOCKET& w_caller, SRTSOCKET& w_acc)
{
    int port = 0;
    w_lsn = makeListener((port));
    if (w_lsn == SRT_INVALID_SOCK)
        return false;
    w_caller = srt_create_socket();
    sockaddr_any sa = loopback(port);
    if (srt_connect(w_caller, sa.get(), sa.size()) == SRT_ERROR)
        return false;
    sockaddr_any peer;
    int len = (int)peer.storage_size();
    w_acc = srt_accept(w_lsn, peer.get(), &len);
    return w_acc != SRT_INVALID_SOCK;
}

// Run in the child process. Must not use gtest; the result is the exit code.
int childCheck()
{
    alarm(CHILD_TIMEOUT_S);

    SRTSOCKET lsn, caller, acc;
    if (!makeConnection((lsn), (caller), (acc)))
        return 2;

    char buf[1316];
    memset(buf, 'x', sizeof buf);
    if (srt_sendmsg(caller, buf, sizeof buf, -1, false) == SRT_ERROR)
        return 3;
    if (srt_recvmsg(acc, buf, sizeof buf) != (int)sizeof buf)
        return 4;

    srt_close(caller);
    srt_close(acc);
    srt_close(lsn);
    if (srt_cleanup() == SRT_ERROR)
        return 5;
    return 0;
}

// Returns a description of the failure, or empty string on success.
std::string forkAndCheck()
{
    pid_t p = fork();
    if (p == -1)
        return "fork() failed";
    if (p == 0)
        _exit(childCheck());

    // The child has its own timeout, but don't rely on it.
    int st = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(CHILD_TIMEOUT_S + 5);
    for (;;)
    {
        const pid_t r = waitpid(p, &st, WNOHANG);
        if (r == p)
            break;
        if (r == -1)
            return "waitpid() failed";
        if (std::chrono::steady_clock::now() > until)
        {
            kill(p, SIGKILL);
            waitpid(p, &st, 0);
            return "child hung";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (WIFEXITED(st) && WEXITSTATUS(st) == 0)
        return "";
    if (WIFSIGNALED(st))
        return "child killed by signal " + std::to_string(WTERMSIG(st))
            + (WTERMSIG(st) == SIGALRM ? " (hung)" : "");
    return "child exited with code " + std::to_string(WEXITSTATUS(st));
}

}

// Allowed in every build: fork() when SRT sockets exist, but aren't connected.
TEST(Fork, IdleSockets)
{
    srt::TestInit srtinit;

    const SRTSOCKET created = srt_create_socket();
    ASSERT_NE(created, SRT_INVALID_SOCK);

    const SRTSOCKET bound = srt_create_socket();
    ASSERT_NE(bound, SRT_INVALID_SOCK);
    sockaddr_any sa = loopback(0);
    ASSERT_NE(srt_bind(bound, sa.get(), sa.size()), SRT_ERROR);

    int port = 0;
    const SRTSOCKET lsn = makeListener((port));
    ASSERT_NE(lsn, SRT_INVALID_SOCK);

    const int eid = srt_epoll_create();
    ASSERT_NE(eid, -1);
    int events = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    EXPECT_NE(srt_epoll_add_usock(eid, lsn, &events), SRT_ERROR);

    for (int i = 0; i < 5; ++i)
    {
        EXPECT_EQ(forkAndCheck(), "") << "fork #" << i;
    }

    srt_epoll_release(eid);
    srt_close(lsn);
    srt_close(bound);
    srt_close(created);
}

#if SRT_ENABLE_ATFORK_LEAK
// Allowed only with ENABLE_ATFORK_LEAK: fork() during transmission.
TEST(Fork, DuringTransmission)
{
    srt::TestInit srtinit;

    SRTSOCKET lsn, caller, acc;
    ASSERT_TRUE(makeConnection((lsn), (caller), (acc)));

    std::atomic<bool> stop {false};
    std::thread snd([&] {
        char buf[1316] = {};
        while (!stop)
        {
            if (srt_sendmsg(caller, buf, sizeof buf, -1, false) == SRT_ERROR)
                break;
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });
    std::thread rcv([&] {
        char buf[1500];
        while (!stop)
        {
            if (srt_recvmsg(acc, buf, sizeof buf) == SRT_ERROR)
                break;
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    for (int i = 0; i < 20; ++i)
    {
        EXPECT_EQ(forkAndCheck(), "") << "fork #" << i;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    stop = true;
    snd.join();
    srt_close(acc);
    rcv.join();
    srt_close(caller);
    srt_close(lsn);
}
#endif

#endif // HAVE_PTHREAD_ATFORK
