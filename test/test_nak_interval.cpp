#include <thread>
#include <chrono>
#include <atomic>
#include <cstring>

#include "gtest/gtest.h"
#include "test_env.h"

#include "srt.h"
#include "netinet_any.h"

using namespace std;
using namespace srt;

// Checks whether a packet is recovered when both its original transmission
// and its first retransmission are lost (issue #1686). The packet can then
// be recovered only by the periodic NAK report, which must come early enough
// for the retransmission to make it before the packet's play time.
class TestNAKInterval: public ::testing::Test
{
protected:
    static const int RELAY_PORT = 5555;
    static const int LISTEN_PORT = 5000;
    static const int ONE_WAY_DELAY_US = 10000; // RTT = 20 ms
    static const int LATENCY_MS = 120;
    static const int SEND_INTERVAL_MS = 5;
    static const int NUM_PACKETS = 400;

    TestInit srtinit;

    struct Result
    {
        int64_t rcv_loss;
        int64_t rcv_drop;
        int64_t rcv_count;
        int transmissions; // number of times the lost packet passed the relay
    };

    // Drops the original and the first retransmission of the data packet
    // being the drop_index-th one sent by the caller.
    Result run(int drop_index)
    {
        UdpLinkRelay relay(RELAY_PORT, LISTEN_PORT);
        relay.delay_us = ONE_WAY_DELAY_US;

        atomic<bool> have_first(false);
        atomic<int32_t> first_seq(0);
        atomic<int> transmissions(0);

        relay.filter = [&](char* data, int size, bool to_caller) -> bool
        {
            if (to_caller || size < 16)
                return true;

            uint32_t word0;
            memcpy(&word0, data, sizeof word0);
            word0 = ntohl(word0);
            if (word0 & 0x80000000) // control packet
                return true;

            const int32_t seq = int32_t(word0);
            if (!have_first)
            {
                first_seq = seq;
                have_first = true;
            }

            if (seq != ((first_seq + drop_index) & 0x7FFFFFFF))
                return true;

            // Let pass only from the third transmission on.
            return ++transmissions > 2;
        };

        EXPECT_TRUE(relay.start());

        SRTSOCKET listener = srt_create_socket();
        SRTSOCKET caller = srt_create_socket();
        const int latency = LATENCY_MS;
        EXPECT_NE(srt_setsockflag(listener, SRTO_LATENCY, &latency, sizeof latency), SRT_ERROR);
        EXPECT_NE(srt_setsockflag(caller, SRTO_LATENCY, &latency, sizeof latency), SRT_ERROR);

        sockaddr_any la = CreateAddr("127.0.0.1", LISTEN_PORT, AF_INET);
        sockaddr_any ra = CreateAddr("127.0.0.1", RELAY_PORT, AF_INET);
        EXPECT_NE(srt_bind(listener, la.get(), la.size()), SRT_ERROR);
        EXPECT_NE(srt_listen(listener, 1), SRT_ERROR);
        EXPECT_NE(srt_connect(caller, ra.get(), ra.size()), SRT_ERROR);
        SRTSOCKET acc = srt_accept(listener, NULL, NULL);
        EXPECT_NE(acc, SRT_INVALID_SOCK);

        const int rcvtimeo = 1000;
        srt_setsockflag(acc, SRTO_RCVTIMEO, &rcvtimeo, sizeof rcvtimeo);

        thread reader([acc] {
            char buf[1500];
            while (srt_recvmsg(acc, buf, sizeof buf) > 0)
            {
            }
        });

        char payload[1316] = {};
        for (int i = 0; i < NUM_PACKETS; ++i)
        {
            srt_sendmsg(caller, payload, sizeof payload, -1, true);
            this_thread::sleep_for(chrono::milliseconds(+SEND_INTERVAL_MS));
        }

        // Let the last packets be delivered before collecting the stats.
        this_thread::sleep_for(chrono::milliseconds(2 * LATENCY_MS));

        SRT_TRACEBSTATS st;
        srt_bstats(acc, &st, 0);
        Result r = { st.pktRcvLossTotal, st.pktRcvDropTotal, st.pktRecvTotal, transmissions };

        srt_close(caller);
        reader.join();
        srt_close(acc);
        srt_close(listener);
        relay.finish();
        return r;
    }
};

TEST_F(TestNAKInterval, LossAtStart)
{
    const Result r = run(2);
    cout << "loss=" << r.rcv_loss << " drop=" << r.rcv_drop << " transmissions=" << r.transmissions << endl;
    EXPECT_GE(r.rcv_loss, 1);
    EXPECT_GE(r.transmissions, 3);
    EXPECT_EQ(r.rcv_drop, 0);
}

TEST_F(TestNAKInterval, FirstLossLater)
{
    const Result r = run(200);
    cout << "loss=" << r.rcv_loss << " drop=" << r.rcv_drop << " transmissions=" << r.transmissions << endl;
    EXPECT_GE(r.rcv_loss, 1);
    EXPECT_GE(r.transmissions, 3);
    EXPECT_EQ(r.rcv_drop, 0);
}
