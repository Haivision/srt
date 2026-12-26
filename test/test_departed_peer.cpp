#include <chrono>
#include <cstring>
#include <thread>

#include "test_env.h"
#include "srt.h"
#include "api.h"

using namespace srt;
using srt::sync::count_milliseconds;
using srt::sync::seconds_from;
using srt::sync::steady_clock;

namespace {
const int MSG_COUNT = 20;
}

class DepartedPeer: public srt::Test
{
protected:
    SRTSOCKET m_listener = SRT_INVALID_SOCK;
    SRTSOCKET m_accepted = SRT_INVALID_SOCK;
    steady_clock::time_point m_left;
    TestMockCUDT m_mock;

    void setup() override {}

    void teardown() override
    {
        // The garbage collector may already have closed the accepted socket.
        srt_close(m_accepted);
        EXPECT_NE(srt_close(m_listener), SRT_ERROR);
    }

    void deliverAndLeave(int latency_ms)
    {
        ASSERT_NE(m_listener = srt_create_socket(), SRT_INVALID_SOCK);
        ASSERT_NE(srt_setsockflag(m_listener, SRTO_RCVLATENCY, &latency_ms, sizeof latency_ms), SRT_ERROR);
        sockaddr_any sa = CreateAddr("127.0.0.1", 0, AF_INET);
        ASSERT_NE(srt_bind(m_listener, sa.get(), sa.size()), SRT_ERROR);
        ASSERT_NE(srt_listen(m_listener, 1), SRT_ERROR);
        int salen = sa.storage_size();
        ASSERT_NE(srt_getsockname(m_listener, sa.get(), &salen), SRT_ERROR);

        {
            MAKE_UNIQUE_SOCK(peer, "peer", srt_create_socket());
            // Wait for the receiver to acknowledge the messages before closing.
            const linger lin = {1, 10};
            ASSERT_NE(srt_setsockflag(peer, SRTO_LINGER, &lin, sizeof lin), SRT_ERROR);
            ASSERT_NE(srt_connect(peer, sa.get(), sa.size()), SRT_ERROR) << srt_getlasterror_str();
            ASSERT_NE(m_accepted = srt_accept(m_listener, NULL, NULL), SRT_INVALID_SOCK);

            const bool no = false;
            ASSERT_NE(srt_setsockflag(m_accepted, SRTO_RCVSYN, &no, sizeof no), SRT_ERROR);
            for (int i = 0; i < MSG_COUNT; ++i)
                ASSERT_EQ(srt_send(peer, reinterpret_cast<const char*>(&i), sizeof i), int(sizeof i));
            m_left = steady_clock::now();
        }

        const steady_clock::time_point deadline = steady_clock::now() + seconds_from(10);
        while (srt_getsockstate(m_accepted) == SRTS_CONNECTED && steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ASSERT_EQ(srt_getsockstate(m_accepted), SRTS_BROKEN);

        int pending = 0, len = sizeof pending;
        ASSERT_NE(srt_getsockflag(m_accepted, SRTO_RCVDATA, &pending, &len), SRT_ERROR);
        ASSERT_EQ(pending, MSG_COUNT);
    }

    void closeOtherSocket()
    {
        EXPECT_NE(srt_close(srt_create_socket()), SRT_ERROR);
        // Run a pass explicitly since several close notifications can coalesce.
        m_mock.checkBrokenSockets();
    }
};

TEST_F(DepartedPeer, KeepsUnreadDataWhileOthersClose)
{
    ASSERT_NO_FATAL_FAILURE(deliverAndLeave(500));
    for (int i = 0; i < 200; ++i)
        closeOtherSocket();

    ASSERT_EQ(srt_getsockstate(m_accepted), SRTS_BROKEN);
    const steady_clock::time_point deadline = steady_clock::now() + seconds_from(10);
    int received = 0;
    while (received < MSG_COUNT && steady_clock::now() < deadline)
    {
        char buf[SRT_LIVE_DEF_PLSIZE];
        const int n = srt_recv(m_accepted, buf, sizeof buf);
        if (n == SRT_ERROR)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        int value;
        ASSERT_EQ(n, int(sizeof value));
        std::memcpy(&value, buf, sizeof value);
        EXPECT_EQ(value, received);
        ++received;
    }
    EXPECT_EQ(received, MSG_COUNT);
}

TEST_F(DepartedPeer, DropsUnreadDataWhenTimeIsUp)
{
    ASSERT_NO_FATAL_FAILURE(deliverAndLeave(100));
    ASSERT_TRUE(m_mock.setSocket(m_accepted));
    m_mock.setBrokenTimeout(2);

    // Leave all messages unread. Extra GC passes must neither shorten nor
    // restart the timeout.
    const steady_clock::time_point deadline = m_left + seconds_from(20);
    while (srt_getsockstate(m_accepted) == SRTS_BROKEN && steady_clock::now() < deadline)
    {
        closeOtherSocket();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_NE(srt_getsockstate(m_accepted), SRTS_BROKEN);
    EXPECT_GE(count_milliseconds(steady_clock::now() - m_left), 2000);
}
