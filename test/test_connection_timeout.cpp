#include <chrono>
#include <thread>
#include <future>
#include <atomic>
#include <cstring>
#include <gtest/gtest.h>
#include "test_env.h"

#ifdef _WIN32
#define INC_SRT_WIN_WINTIME // exclude gettimeofday from srt headers
#else
typedef int SOCKET;
#define INVALID_SOCKET ((SOCKET)-1)
#define closesocket close
#endif

#include"platform_sys.h"
#include "srt.h"
#include "netinet_any.h"
#include "common.h"

using namespace std;
using namespace srt;

class TestConnectionTimeout
    : public srt::Test
{
protected:
    TestConnectionTimeout()
    {
        // initialization code here
    }

    ~TestConnectionTimeout()
    {
        // cleanup any pending stuff, but no exceptions allowed
    }

protected:

    // SetUp() is run immediately before a test starts.
    void setup() override
    {
        m_sa.sin_family = AF_INET;
        m_sa.sin_addr.s_addr = INADDR_ANY;
        m_udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        ASSERT_NE(m_udp_sock, -1) << "Failed to create UDP socket - test abandoned";

        // Find unused a port not used by any other service.
        // Otherwise srt_connect may actually connect.
        int bind_res = -1;
        const sockaddr* psa = reinterpret_cast<const sockaddr*>(&m_sa);
        for (int port = 5000; port <= 5555; ++port)
        {
            m_sa.sin_port = htons(port);
            bind_res = ::bind(m_udp_sock, psa, sizeof m_sa);
            if (bind_res >= 0)
            {
                cerr << "Running test on port " << port << "\n";
                break;
            }
        }

        ASSERT_GE(bind_res, 0);
        ASSERT_EQ(inet_pton(AF_INET, "127.0.0.1", &m_sa.sin_addr), 1);
    }

    void teardown() override
    {
        // Code here will be called just after the test completes.
        // OK to throw exceptions from here if needed.
        EXPECT_NE(closesocket(m_udp_sock), -1);
    }

protected:

    SOCKET m_udp_sock = INVALID_SOCKET;
    sockaddr_in m_sa = sockaddr_in();

};



/**
 * The test creates a socket and tries to connect to a localhost port 5555
 * in a non-blocking mode. This means we wait on epoll for a notification
 * about SRT_EPOLL_OUT | SRT_EPOLL_ERR events on the socket calling srt_epoll_wait(...).
 * The test expects a connection timeout to happen within the time,
 * set with SRTO_CONNTIMEO (500 ms).
 * The expected behavior is to return from srt_epoll_wait(...)
 *
 * @remarks  Inspired by Max Tomilov (maxtomilov) in issue #468
*/
TEST_F(TestConnectionTimeout, Nonblocking) {

    const SRTSOCKET client_sock = srt_create_socket();
    ASSERT_GT((int)client_sock, 0);    // socket_id should be > 0

    // First let's check the default connection timeout value.
    // It should be 3 seconds (3000 ms)
    int conn_timeout     = 0;
    int conn_timeout_len = sizeof conn_timeout;
    EXPECT_EQ(srt_getsockopt(client_sock, 0, SRTO_CONNTIMEO, &conn_timeout, &conn_timeout_len), SRT_STATUS_OK);
    EXPECT_EQ(conn_timeout, 3000);

    // Set connection timeout to 500 ms to reduce the test execution time
    const int connection_timeout_ms = 300;
    EXPECT_EQ(srt_setsockopt(client_sock, 0, SRTO_CONNTIMEO, &connection_timeout_ms, sizeof connection_timeout_ms), SRT_STATUS_OK);

    const int yes = 1;
    const int no = 0;
    ASSERT_EQ(srt_setsockopt(client_sock, 0, SRTO_RCVSYN,    &no,  sizeof no),  SRT_STATUS_OK); // for async connect
    ASSERT_EQ(srt_setsockopt(client_sock, 0, SRTO_SNDSYN,    &no,  sizeof no),  SRT_STATUS_OK); // for async connect
    ASSERT_EQ(srt_setsockopt(client_sock, 0, SRTO_TSBPDMODE, &yes, sizeof yes), SRT_STATUS_OK);
    ASSERT_EQ(srt_setsockflag(client_sock,   SRTO_SENDER,    &yes, sizeof yes), SRT_STATUS_OK);

    const int pollid = srt_epoll_create();
    ASSERT_GE(pollid, 0);
    const int epoll_out = SRT_EPOLL_OUT | SRT_EPOLL_ERR;
    ASSERT_NE(srt_epoll_add_usock(pollid, client_sock, &epoll_out), SRT_ERROR);

    const sockaddr* psa = reinterpret_cast<const sockaddr*>(&m_sa);
    ASSERT_NE(srt_connect(client_sock, psa, sizeof m_sa), SRT_INVALID_SOCK);

    // Socket readiness for connection is checked by polling on WRITE allowed sockets.
    {
        int rlen = 2;
        SRTSOCKET read[2];

        int wlen = 2;
        SRTSOCKET write[2];

        const chrono::steady_clock::time_point chrono_ts_start = chrono::steady_clock::now();

        // Here we check the connection timeout.
        // Epoll timeout is set 100 ms greater than socket's TTL
        EXPECT_EQ(srt_epoll_wait(pollid, read, &rlen,
                                 write, &wlen,
                                 connection_timeout_ms + 100,   // +100 ms
                                 0, 0, 0, 0)
        /* Expected return value is 2. We have only 1 socket, but
         * sockets with exceptions are returned to both read and write sets.
        */
                 , 2);
        // Check the actual timeout
        const chrono::steady_clock::time_point chrono_ts_end = chrono::steady_clock::now();
        const auto delta_ms = chrono::duration_cast<chrono::milliseconds>(chrono_ts_end - chrono_ts_start).count();
        // Confidence interval border : (-50 ; +120 )
        // Too early is tolerated only if it is caused by thread layout.
        // Longer time might happen on some machines, but that shouldn't be a problem.
        EXPECT_LE(delta_ms, connection_timeout_ms + 120) << "Timeout was: " << delta_ms;
        EXPECT_GE(delta_ms, connection_timeout_ms - 50) << "Timeout was: " << delta_ms;

        EXPECT_EQ(rlen, 1);
        EXPECT_EQ(read[0], client_sock);
        EXPECT_EQ(wlen, 1);
        EXPECT_EQ(write[0], client_sock);
    }

    // A failed non-blocking connection is reported as broken,
    // and the reason remains available until the socket is closed.
    EXPECT_EQ(srt_getsockstate(client_sock), SRTS_BROKEN);
    EXPECT_EQ(srt_getrejectreason(client_sock), SRT_REJ_TIMEOUT);

    EXPECT_EQ(srt_epoll_remove_usock(pollid, client_sock), SRT_STATUS_OK);
    EXPECT_EQ(srt_close(client_sock), SRT_STATUS_OK);
    (void)srt_epoll_release(pollid);
}

/**
 * The test creates a socket and tries to connect to a localhost port 5555
 * in a blocking mode. The srt_connect function is expected to return
 * SRT_ERROR, and the error_code should be SRT_ENOSERVER, meaning a
 * connection timeout.
 * This test is a regression test for an issue described in PR #833.
 * Under certain conditions m_bConnecting variable on a socket
 * might not be reset to false after a connection attempt has failed.
 * In that case any further call to srt_connect will return SRT_ECONNSOCK:
 * Operation not supported: Cannot do this operation on a CONNECTED socket
 *
*/
TEST_F(TestConnectionTimeout, BlockingLoop)
{
    const sockaddr* psa = reinterpret_cast<const sockaddr*>(&m_sa);
    const int connection_timeout_ms = 999;
    cout << "[          ]\r[" << flush;

    for (int i = 0; i < 10; ++i)
    {
        const SRTSOCKET client_sock = srt_create_socket();
        EXPECT_GT((int)client_sock, 0);    // socket_id should be > 0
        if (int(client_sock) <= 0)
        {
            cout << "!\n";
            break;
        }

        cout << "." << flush;

        // Set connection timeout to 999 ms to reduce the test execution time.
        // Also need to hit a time point between two threads:
        // srt_connect will check TTL every second,
        // CRcvQueue::worker will wait on a socket for 10 ms.
        // Need to have a condition, when srt_connect will process the timeout.
        EXPECT_EQ(srt_setsockopt(client_sock, 0, SRTO_CONNTIMEO, &connection_timeout_ms, sizeof connection_timeout_ms), SRT_STATUS_OK);

        const chrono::steady_clock::time_point chrono_ts_start = chrono::steady_clock::now();
        EXPECT_EQ(srt_connect(client_sock, psa, sizeof m_sa), SRT_INVALID_SOCK);

        const auto delta_ms = chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - chrono_ts_start).count();
        // Confidence interval border : +/-200 ms
        EXPECT_LE(delta_ms, connection_timeout_ms + 200) << "Timeout was: " << delta_ms;
        EXPECT_GE(delta_ms, connection_timeout_ms - 200) << "Timeout was: " << delta_ms;

        const int error_code = srt_getlasterror(nullptr);
        EXPECT_EQ(error_code, SRT_ENOSERVER);
        if (error_code != SRT_ENOSERVER)
        {
            cout << "!\nConnection attempt no. " << i << " resulted with: "
                << error_code << " " << srt_getlasterror_str() << "\n";
            break;
        }

        EXPECT_EQ(srt_close(client_sock), SRT_STATUS_OK);
    }
    cout << endl;
}

// Wait until the socket reports SRTS_CONNECTING, which happens exactly when a
// connection attempt has started waiting for the handshake response, that is,
// from the moment when it can be interrupted by srt_close().
// Note that until then the state may be reported as SRTS_BROKEN because the
// socket-level status is set to SRTS_CONNECTING slightly before the core state
// is, so any other state simply means "not there yet".
static bool WaitForConnecting(SRTSOCKET sock, std::chrono::milliseconds timeout)
{
    using namespace std::chrono;
    const steady_clock::time_point deadline = steady_clock::now() + timeout;
    for (;;)
    {
        if (srt_getsockstate(sock) == SRTS_CONNECTING)
            return true;

        if (steady_clock::now() >= deadline)
            return false;

        std::this_thread::sleep_for(milliseconds(1));
    }
}

TEST_F(TestConnectionTimeout, BlockingInterrupted)
{
    const SRTSOCKET client_sock = srt_create_socket();
    EXPECT_GT(client_sock, 0);    // socket_id should be > 0

    const int connection_timeout_ms = 10000;
    EXPECT_EQ(srt_setsockopt(client_sock, 0, SRTO_CONNTIMEO, &connection_timeout_ms, sizeof connection_timeout_ms), SRT_SUCCESS);

    using namespace std::chrono;

    steady_clock::time_point begin = steady_clock::now();

    std::thread interrupter ( [client_sock] () {
        cout << "[T] START: Waiting for the connection attempt to block\n";
        // Close as soon as srt_connect() is blocked waiting for the handshake.
        // Should this fail, close anyway so that the test doesn't have to wait
        // for the whole connection timeout.
        EXPECT_TRUE(WaitForConnecting(client_sock, seconds(5)));
        steady_clock::time_point b = steady_clock::now();

        cout << "[T] CLOSING @" << client_sock << "\n";
        srt_close(client_sock);
        steady_clock::time_point e = steady_clock::now();
        auto passed = duration_cast<milliseconds>(e - b);
        int close_time_passed_ms = passed.count();
        EXPECT_LT(close_time_passed_ms, 2000);

        cout << "[T] Thread exit\n";
    });

    const sockaddr* psa = reinterpret_cast<const sockaddr*>(&m_sa);
    cout << "START: Connect @" << client_sock << " blind\n";
    EXPECT_EQ(srt_connect(client_sock, psa, sizeof m_sa), SRT_ERROR);
    cout << "STOP: Connect\n";

    steady_clock::time_point end = steady_clock::now();
    auto passed = duration_cast<milliseconds>(end - begin);
    int time_passed_ms = passed.count();
    cout << "Interrupted after " << time_passed_ms << "ms\n";

    // Must be interrupted, not timed out (SRTO_CONNTIMEO is 10s).
    EXPECT_LT(time_passed_ms, 5000);

    interrupter.join();
}

TEST_F(TestConnectionTimeout, NonblockingInterrupted)
{
    const SRTSOCKET client_sock = srt_create_socket();
    // const SRTSOCKET extra_sock = srt_create_socket();
    EXPECT_GT(client_sock, 0);    // socket_id should be > 0

    const int connection_timeout_ms = 10000;
    EXPECT_EQ(srt_setsockopt(client_sock, 0, SRTO_CONNTIMEO, &connection_timeout_ms, sizeof connection_timeout_ms), SRT_SUCCESS);

    const bool non_blocking = false;
    EXPECT_EQ(srt_setsockflag(client_sock, SRTO_RCVSYN, &non_blocking, sizeof non_blocking), SRT_SUCCESS);
    EXPECT_EQ(srt_setsockflag(client_sock, SRTO_SNDSYN, &non_blocking, sizeof non_blocking), SRT_SUCCESS);

    using namespace std::chrono;

    int eid = srt_epoll_create();

    int conn_err = SRT_EPOLL_OUT | SRT_EPOLL_ERR;

    srt_epoll_add_usock(eid, client_sock, &conn_err);
    // srt_epoll_add_usock(eid, extra_sock, &conn_err);

    steady_clock::time_point begin = steady_clock::now();

    std::thread interrupter ( [client_sock] () {
        cout << "[T] START: Waiting for the connection attempt to be pending\n";
        // Close as soon as the connection attempt is in progress. Should this
        // fail, close anyway so that the test doesn't have to wait for the
        // whole connection timeout.
        EXPECT_TRUE(WaitForConnecting(client_sock, seconds(5)));
        steady_clock::time_point b = steady_clock::now();

        cout << "[T] CLOSING @" << client_sock << "\n";
        srt_close(client_sock);
        steady_clock::time_point e = steady_clock::now();
        auto passed = duration_cast<milliseconds>(e - b);
        int close_time_passed_ms = passed.count();
        EXPECT_LT(close_time_passed_ms, 2000);

        cout << "[T] Thread exit\n";
    });

    const sockaddr* psa = reinterpret_cast<const sockaddr*>(&m_sa);
    cout << "START: Connect @" << client_sock << " blind\n";

    // Result should be CONNREQ because this is non-blocking connect
    EXPECT_EQ(srt_connect(client_sock, psa, sizeof m_sa), 0);

    cout << "EPOLL - wait for connect\n";

    // Expect uwait to return -1 because all sockets have been
    // removed from EID, so the call would block forever.
    SRT_EPOLL_EVENT fdset[2];
    EXPECT_EQ(srt_epoll_uwait(eid, fdset, 2, 3000), -1);
    SRT_SOCKSTATUS socket_status = srt_getsockstate(client_sock);

    steady_clock::time_point end = steady_clock::now();
    auto passed = duration_cast<milliseconds>(end - begin);
    int time_passed_ms = passed.count();
    cout << "Interrupted after " << time_passed_ms << "ms\n";

    // Must be interrupted by the closure, not by the srt_epoll_uwait timeout
    // (3s), and definitely not by SRTO_CONNTIMEO (10s).
    EXPECT_LT(time_passed_ms, 2500);

    interrupter.join();

    cout << "SOCKET STATUS: " << SockStatusStr(socket_status) << endl;
    EXPECT_GE(socket_status, SRTS_CLOSED);

    // srt_close(extra_sock);
}

TEST(TestConnectionAPI, Accept)
{
    using namespace std::chrono;
    using namespace srt;

    srt::TestInit tini;

    const SRTSOCKET caller_sock = srt_create_socket();
    const SRTSOCKET listener_sock = srt_create_socket();

    const int eidl = srt_epoll_create();
    const int eidc = srt_epoll_create();
    const int ev_conn = SRT_EPOLL_OUT | SRT_EPOLL_ERR;
    srt_epoll_add_usock(eidc, caller_sock, &ev_conn);
    const int ev_acp = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    srt_epoll_add_usock(eidl, listener_sock, &ev_acp);

    sockaddr_any sa = srt::CreateAddr("localhost", 5555, AF_INET);

    ASSERT_NE(srt_bind(listener_sock, sa.get(), sa.size()), -1);
    ASSERT_NE(srt_listen(listener_sock, 1), -1);

    cout << "Listen: port 5555 socket @" << listener_sock << endl;

    // Set non-blocking mode so that you can wait for readiness
    bool no = false;
    srt_setsockflag(caller_sock, SRTO_RCVSYN, &no, sizeof no);
    srt_setsockflag(listener_sock, SRTO_RCVSYN, &no, sizeof no);

    srt_connect(caller_sock, sa.get(), sa.size());
    cout << "Caller: port 5555 socket @" << caller_sock << endl;

    SRT_EPOLL_EVENT ready[2];
    int nready = srt_epoll_uwait(eidl, ready, 2, 1000); // Wait 1s
    EXPECT_EQ(nready, 1);
    EXPECT_EQ(ready[0].fd, listener_sock);
    // EXPECT_EQ(ready[0].events, SRT_EPOLL_IN);

    // Now call the accept function incorrectly
    int size = 0;
    sockaddr_storage saf = sockaddr_storage();

    SRTSOCKET acp_wrong = srt_accept(listener_sock, (sockaddr*)&saf, &size);

    EXPECT_EQ(acp_wrong, SRT_INVALID_SOCK);

    if (acp_wrong != SRT_INVALID_SOCK)
    {
        srt_close(acp_wrong);
    }

    std::this_thread::sleep_for(seconds(1));

    // Set correctly
    size = sizeof (sockaddr_in6);

    SRTSOCKET accepted_sock = srt_accept(listener_sock, (sockaddr*)&saf, &size);
    EXPECT_NE(accepted_sock, SRT_ERROR);

    cout << "Accepted socket: @" << accepted_sock << endl;

    // Ended up with error, but now you should also expect error on the caller side.

    // Wait 5s until you get a connection broken.
    nready = srt_epoll_uwait(eidc, ready, 2, 5000);
    EXPECT_EQ(nready, 1);
    if (nready == 1)
    {
        // Do extra checks only if you know that this was returned.
        EXPECT_EQ(ready[0].fd, caller_sock);
        EXPECT_EQ(ready[0].events & SRT_EPOLL_ERR, 0u);
    }

    cout << "Closing caller @" << caller_sock << " and listener @" << listener_sock << endl;

    srt_close(caller_sock);
    srt_close(listener_sock);

    // NOTE: the accepted_sock is intentionally NOT CLOSED.
    // It is expected that cleanup closes it.
    srt_cleanup();
}

TEST(TestConnectionAPI, Listen)
{
    using namespace std::chrono;
    using namespace srt;
    srt_startup();

    SRTSOCKET s = srt_create_socket();
    int listen_stat1, listen_stat2, listen_stat3;

    sockaddr_any sa = srt::CreateAddr("localhost", 5555, AF_INET);

    ASSERT_NE(srt_bind(s, sa.get(), sa.size()), -1);
    listen_stat1 = srt_listen(s, 1);
    listen_stat2 = srt_listen(s, 5);
    srt_close(s);
    listen_stat3 = srt_listen(s, 5);

    int err = srt_getlasterror(NULL);
    std::cout << "Listen after close error: " << srt_strerror(err, 0) << std::endl;

    EXPECT_EQ(listen_stat1, 0);
    EXPECT_EQ(listen_stat2, 0);
    EXPECT_EQ(listen_stat3, -1);

    srt_cleanup();
}

TEST(TestConnectionAPI, AcceptBondCloseListener)
{
    using namespace std::chrono;
    using namespace srt;

    srt::TestInit test_init;

    const SRTSOCKET caller_sock = srt_create_socket();
    const SRTSOCKET listener_sock = srt_create_socket();

    const int eidl = srt_epoll_create();
    const int ev_acp = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    srt_epoll_add_usock(eidl, listener_sock, &ev_acp);

    sockaddr_any sa = srt::CreateAddr("localhost", 5555, AF_INET);

    ASSERT_NE(srt_bind(listener_sock, sa.get(), sa.size()), -1);
    ASSERT_NE(srt_listen(listener_sock, 1), -1);

    // Set non-blocking mode so that you can wait for readiness
    bool no = false;
    srt_setsockflag(caller_sock, SRTO_RCVSYN, &no, sizeof no);
    //srt_setsockflag(listener_sock, SRTO_RCVSYN, &no, sizeof no);

    srt_connect(caller_sock, sa.get(), sa.size());

    SRT_EPOLL_EVENT ready[2];
    int nready = srt_epoll_uwait(eidl, ready, 2, 1000); // Wait 1s
    EXPECT_EQ(nready, 1);
    EXPECT_EQ(ready[0].fd, listener_sock);
    // EXPECT_EQ(ready[0].events, SRT_EPOLL_IN);

    SRTSOCKET listeners [] = { listener_sock };

    // Close the listener socket just before you accept
    srt_close(listener_sock);
    SRTSOCKET acp = srt_accept_bond(listeners, 1, 4000);
    int syserr;
    int err = srt_getlasterror(&syserr);
    EXPECT_EQ(acp, SRT_INVALID_SOCK);

    // Any of these 3 errors may occur, depending on the thread layout:
    // - EINVSOCK: the listener socket can't be dispatched
    // - ESCLOSED: the listener socket could be dispatched, but was closed in the meantime
    // - EASYNCRCV: the listener socket was ok and it was possible to reach out to it
    //              accepted queue, but it was already cleared due to closing the listener socket
    EXPECT_TRUE(err == SRT_ESCLOSED || err == SRT_EINVSOCK || err == SRT_EASYNCRCV)
        << "... -> err=" << err << ": " << srt_strerror(err, 0);

    cout << "Actual error code: " << err << ": " << srt_strerror(err, 0) << endl;

    srt_close(caller_sock);
    srt_epoll_release(eidl);
}

// Issue #3379: srt_cleanup() must not wait for the 1 second grace period
// that the GC applies to closed sockets.
TEST(TestConnectionAPI, FastCleanupAfterClose)
{
    using namespace std::chrono;

    ASSERT_GE(srt_startup(), 0);

    const SRTSOCKET s = srt_create_socket();
    ASSERT_NE(s, SRT_INVALID_SOCK);
    EXPECT_NE(srt_close(s), SRT_ERROR);

    const steady_clock::time_point start = steady_clock::now();
    EXPECT_NE(srt_cleanup(), SRT_ERROR);
    const auto elapsed_ms = duration_cast<milliseconds>(steady_clock::now() - start).count();

    EXPECT_LT(elapsed_ms, 500);
}

// Excessive srt_cleanup() calls must be ignored, so that they don't break
// the nested startup/cleanup counting for the next users of the library.
TEST(TestConnectionAPI, ExcessiveCleanupIgnored)
{
    ASSERT_GE(srt_startup(), 0);
    EXPECT_NE(srt_cleanup(), SRT_ERROR);
    EXPECT_NE(srt_cleanup(), SRT_ERROR); // excessive

    // Two independent users of the library.
    ASSERT_GE(srt_startup(), 0);
    ASSERT_GE(srt_startup(), 0);

    const SRTSOCKET s = srt_create_socket();
    ASSERT_NE(s, SRT_INVALID_SOCK);

    // The first one leaves; the library must still be running for the other.
    EXPECT_NE(srt_cleanup(), SRT_ERROR);
    EXPECT_EQ(srt_getsockstate(s), SRTS_INIT);

    EXPECT_NE(srt_close(s), SRT_ERROR);
    EXPECT_NE(srt_cleanup(), SRT_ERROR);
}

// Issue #2771: the CONCLUSION response from the listener side gets lost, so the
// caller repeats the CONCLUSION request to @0. The accepted socket must respond
// again with its own ID, regardless of whether the listener socket is still open
// (dispatched by the listener) or already closed (dispatched directly to the
// accepted socket by the receiver queue).

namespace
{

// Offsets in the UDP payload: 16 bytes of the SRT header, then handshake fields.
const int HS_OFFSET_REQTYPE = 16 + 5*4;
const int HS_OFFSET_SOCKID = 16 + 6*4;

uint32_t ReadNet32(const char* p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return ntohl(v);
}

bool IsConclusionHS(const char* data, int size)
{
    if (size < HS_OFFSET_SOCKID + 4)
        return false;
    // Control packet (bit 31) of type 0 (UMSG_HANDSHAKE) and request type URQ_CONCLUSION (-1).
    return (ReadNet32(data) & 0xFFFF0000) == 0x80000000 && ReadNet32(data + HS_OFFSET_REQTYPE) == 0xFFFFFFFF;
}

struct LostConclusionParam
{
    bool close_listener;
    int ndrop;
};

std::ostream& operator<<(std::ostream& os, const LostConclusionParam& p)
{
    return os << (p.close_listener ? "closed" : "open") << "-listener drop=" << p.ndrop;
}

}

class TestLostConclusionResponse: public ::testing::TestWithParam<LostConclusionParam>
{
};

TEST_P(TestLostConclusionResponse, Repeated)
{
    using namespace std::chrono;
    srt::TestInit srtinit;

    const int LISTEN_PORT = 5000, RELAY_PORT = 5555;
    const LostConclusionParam param = GetParam();

    std::atomic<int> dropped(0);
    srt::UdpLinkRelay relay(RELAY_PORT, LISTEN_PORT);
    relay.filter = [&](char* data, int size, bool to_caller) {
        if (to_caller && IsConclusionHS(data, size) && dropped < param.ndrop)
        {
            ++dropped;
            return false;
        }
        return true;
    };
    ASSERT_TRUE(relay.start());

    SRTSOCKET listener = srt_create_socket();
    sockaddr_any lsa = srt::CreateAddr("127.0.0.1", LISTEN_PORT, AF_INET);
    ASSERT_NE(srt_bind(listener, lsa.get(), lsa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(listener, 1), SRT_ERROR);

    SRTSOCKET caller = srt_create_socket();
    sockaddr_any csa = srt::CreateAddr("127.0.0.1", RELAY_PORT, AF_INET);
    std::string connect_error;
    std::future<int> connected = std::async(std::launch::async, [&] {
        int st = srt_connect(caller, csa.get(), csa.size());
        if (st == SRT_ERROR)
            connect_error = std::string(srt_getlasterror_str()) + " reject: " + srt_rejectreason_str(srt_getrejectreason(caller));
        return st;
    });

    SRTSOCKET accepted = srt_accept(listener, NULL, NULL);
    ASSERT_NE(accepted, SRT_INVALID_SOCK);
    if (param.close_listener)
        srt_close(listener);

    ASSERT_NE(connected.get(), SRT_ERROR) << connect_error;
    EXPECT_EQ(dropped, param.ndrop);

    const int timeout_ms = 2000;
    srt_setsockflag(accepted, SRTO_RCVTIMEO, &timeout_ms, sizeof timeout_ms);
    srt_setsockflag(caller, SRTO_RCVTIMEO, &timeout_ms, sizeof timeout_ms);

    // Data must reach the accepted socket, so the caller must have recorded its ID.
    char buf[1500];
    const char msg[] = "caller-to-accepted";
    EXPECT_EQ(srt_sendmsg(caller, msg, sizeof msg, -1, true), (int)sizeof msg);
    EXPECT_EQ(srt_recvmsg(accepted, buf, sizeof buf), (int)sizeof msg) << srt_getlasterror_str();

    const char msg2[] = "accepted-to-caller";
    EXPECT_EQ(srt_sendmsg(accepted, msg2, sizeof msg2, -1, true), (int)sizeof msg2);
    EXPECT_EQ(srt_recvmsg(caller, buf, sizeof buf), (int)sizeof msg2) << srt_getlasterror_str();

    srt_close(caller);
    srt_close(accepted);
    if (!param.close_listener)
        srt_close(listener);
    relay.finish();
}

// Dropping 6 responses makes the repeating take longer than 1s, so that
// the accepted socket sends a KEEPALIVE in the meantime.
INSTANTIATE_TEST_SUITE_P(Handshake, TestLostConclusionResponse,
        ::testing::Values(
            LostConclusionParam {false, 1},
            LostConclusionParam {true, 1},
            LostConclusionParam {true, 6}));

// A CONCLUSION response that carries the caller's own socket ID (as sent by
// listeners affected by #2771) must be rejected rather than end up in a
// connection that can't deliver data.
TEST(TestConnectionAPI, ConclusionResponseWithOwnID)
{
    srt::TestInit srtinit;

    const int LISTEN_PORT = 5000, RELAY_PORT = 5555;

    srt::UdpLinkRelay relay(RELAY_PORT, LISTEN_PORT);
    relay.filter = [](char* data, int size, bool to_caller) {
        if (to_caller && IsConclusionHS(data, size))
        {
            // Put the destination socket ID from the header as the handshake's socket ID.
            memcpy(data + HS_OFFSET_SOCKID, data + 12, 4);
        }
        return true;
    };
    ASSERT_TRUE(relay.start());

    SRTSOCKET listener = srt_create_socket();
    sockaddr_any lsa = srt::CreateAddr("127.0.0.1", LISTEN_PORT, AF_INET);
    ASSERT_NE(srt_bind(listener, lsa.get(), lsa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(listener, 1), SRT_ERROR);

    SRTSOCKET caller = srt_create_socket();
    sockaddr_any csa = srt::CreateAddr("127.0.0.1", RELAY_PORT, AF_INET);
    EXPECT_EQ(srt_connect(caller, csa.get(), csa.size()), SRT_ERROR);
    EXPECT_EQ(srt_getlasterror(NULL), SRT_ECONNREJ);
    EXPECT_EQ(srt_getrejectreason(caller), SRT_REJ_ROGUE);

    srt_close(caller);
    srt_close(listener);
    relay.finish();
}
