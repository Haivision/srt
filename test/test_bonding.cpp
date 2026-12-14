#include <algorithm>
#include <array>
#include <atomic>
#include <future>
#include <thread>
#include <mutex>
#include <chrono>
#include <vector>
#include "gtest/gtest.h"
#include "test_env.h"
#include "apputil.hpp" // Note: declares CreateAddr, but not srt::CreateAddr

#include "srt.h"
#include "logging_api.h"
#include "common.h"
#include "netinet_any.h"
#include "socketconfig.h"
#include "group.h"
#include "api.h"
#include "logger_fas.h"
#include "hvu_threadname.h"
#include "ofmt_iostream.h"

#define INTRINSIC(OuterClass, ValueType, FieldName) \
    ValueType m_##FieldName; \
    OuterClass& FieldName (const ValueType& src) { m_##FieldName = src; return *this; }

struct ReadyLinks
{
    SRTSOCKET so;
    ReadyLinks(SRTSOCKET s): so(s) {}

    INTRINSIC(ReadyLinks, int, timeout);
    INTRINSIC(ReadyLinks, int, interval);

    bool wait(size_t nlinks)
    {
        using namespace std;
        using namespace std::chrono;
        using namespace hvu;

        SRT_SOCKGROUPDATA gdata[16];
        int retry = m_timeout / m_interval;

        ofcoutl("Waiting for getting ", nlinks, " links ready (", retry, " retries)");

        for (;;)
        {
            memset(gdata, 0, sizeof(gdata));
            size_t len = 16;
            if (srt_group_data(so, gdata, &len) == SRT_ERROR)
            {
                ofcoutl("... ERROR: srt_group_data: ", srt_getlasterror_str());
                return false;
            }
            if (len != nlinks)
            {
                ofcoutl("... Expected ", nlinks, " connections, will retry #", retry, "...");
                this_thread::sleep_for(milliseconds(m_interval));
                if (retry--)
                    continue;
                return false;
            }
            // Additionally check if they are not still in pending state
            bool allhave = true;
            for (size_t i = 0; i < nlinks; ++i)
            {
                ofcoutl("... LINK[", i, "] memberstate: ", srt::CUDTGroup::GStateStr(gdata[i].memberstate));
                if (gdata[i].memberstate == SRT_GST_PENDING)
                {
                    allhave = false;
                }
            }

            if (!allhave)
            {
                ofcoutl("... Expected all ", nlinks, " exit PENDING, still retrying #", retry);
                this_thread::sleep_for(milliseconds(m_interval));
                if (retry--)
                    continue;
            }

            ofcoutl("... Connected ", nlinks, " links, ok");
            break;
        }
        return true;
    }
};

using namespace srt::logging;

TEST(Bonding, SRTConnectGroup)
{
    srt::TestInit srtinit;

    const int ss = srt_create_group(SRT_GTYPE_BROADCAST);
    ASSERT_NE(ss, SRT_ERROR);

    std::vector<SRT_SOCKGROUPCONFIG> targets;
    for (int i = 0; i < 2; ++i)
    {
        srt::sockaddr_any sa = srt::CreateAddr("192.168.1.237", 4200 + i, AF_INET);
        const SRT_SOCKGROUPCONFIG gd = srt_prepare_endpoint(NULL, sa.get(), sa.size());
        targets.push_back(gd);
    }

    std::future<void> closing_promise = std::async(std::launch::async, [](int s) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        std::cerr << "Closing group" << std::endl;
        srt_close(s);
    }, ss);

    std::cout << "srt_connect_group calling " << std::endl;
    const int st = srt_connect_group(ss, targets.data(), (int) targets.size());
    std::cout << "srt_connect_group returned " << st << ", waiting for srt_close() to finish" << std::endl;

    closing_promise.wait();

    std::cout << "TEST: closing future has exit. Deleting all other resources\n";

    // Delete config objects before prospective exception
    for (auto& gd: targets)
        srt_delete_config(gd.config);

    int res = srt_close(ss);

    std::cout << "TEST: closing ss has exit. Cleaning up\n";
    if (res == SRT_ERROR)
    {
        std::cerr << "srt_close: " << srt_getlasterror_str() << std::endl;
    }
}

#define EXPECT_SRT_SUCCESS(callform) EXPECT_NE(callform, int(SRT_ERROR)) << "SRT ERROR: " << srt_getlasterror_str()

static std::mutex g_listening_stopped;

void listening_thread(bool should_read)
{
    const SRTSOCKET server_sock = srt_create_socket();
    sockaddr_in bind_sa;
    memset(&bind_sa, 0, sizeof bind_sa);
    bind_sa.sin_family = AF_INET;
    EXPECT_EQ(inet_pton(AF_INET, "127.0.0.1", &bind_sa.sin_addr), 1);
    bind_sa.sin_port = htons(4200);

    EXPECT_SRT_SUCCESS(srt_bind(server_sock, (sockaddr*)&bind_sa, sizeof bind_sa));
    const int yes = 1;
    EXPECT_SRT_SUCCESS(srt_setsockflag(server_sock, SRTO_GROUPCONNECT, &yes, sizeof yes));

    const int no = 1;
    EXPECT_SRT_SUCCESS(srt_setsockflag(server_sock, SRTO_RCVSYN, &no, sizeof no));

    const int eid = srt_epoll_create();
    const int listen_event = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    EXPECT_SRT_SUCCESS(srt_epoll_add_usock(eid, server_sock, &listen_event));

    EXPECT_SRT_SUCCESS(srt_listen(server_sock, 5));
    std::cout << "Listen: @" << server_sock << " - wait for acceptability\n";
    int fds[2];
    int fds_len = 2;
    int ers[2];
    int ers_len = 2;
    EXPECT_SRT_SUCCESS(srt_epoll_wait(eid, fds, &fds_len, ers, &ers_len, 5000,
            0, 0, 0, 0));

    std::cout << "Listen: reported " << fds_len << " acceptable and " << ers_len << " errors\n";
    EXPECT_GT(fds_len, 0);
    EXPECT_EQ(fds[0], server_sock);

    srt::sockaddr_any scl;
    int acp = srt_accept(server_sock, (scl.get()), (&scl.len));
    EXPECT_SRT_SUCCESS(acp);
    EXPECT_NE(acp & SRTGROUP_MASK, 0);

    SRT_SOCKGROUPDATA gd[4];

    using namespace std::chrono;

    std::this_thread::sleep_for(200ms);

    size_t gd_size = 4;
    int gd_stat = srt_group_data(acp, (gd), (&gd_size));
    EXPECT_NE(gd_stat, -1);

    std::cout << "Listen: accepted $" << acp << " Members: ";
    for (size_t i = 0; i < gd_size; ++i)
        std::cout << "@" << gd[i].id << " ";
    std::cout << std::endl;

    if (should_read)
    {
        std::cout << "Listener will read packets...\n";
        // Read everything until closed
        int n = 0;
        for (;;)
        {
            char buf[1500];
            int rd = srt_recv(acp, buf, 1500);
            if (rd == -1)
            {
                std::cout << "Listener read " << n << " packets, stopping\n";
                break;
            }
            ++n;
        }
    }

    std::cout << "Listen: wait for green light from the caller...\n";
    std::unique_lock<std::mutex> listen_lock (g_listening_stopped);

    std::cout << "Listen: CLOSING accepted $" << acp << " and self @" << server_sock << std::endl;
    srt_close(acp);
    srt_close(server_sock);

    std::cout << "Listen: closed, giving the caller a moment to notice\n";
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
}

SRTSOCKET g_listen_socket = -1;
int g_nconnected = 0;
int g_nfailed = 0;

std::mutex g_callback_lock;

// This ConnectCallback is mainly informative, but it also collects the
// number of succeeded and failed links.
void ConnectCallback(void* , SRTSOCKET sock, int error, const sockaddr* /*peer*/, int token)
{
    // Drop whole line at once to avoid intermixing in threads
    std::ostringstream sout;

    const char* errmsg;
    {
        std::unique_lock<std::mutex> cl (g_callback_lock);
        errmsg = srt_strerror(error, 0);

        if (error == SRT_SUCCESS)
            ++g_nconnected;
        else
            ++g_nfailed;
    }

    sout << "Connect callback. Socket: " << sock
        << ", error: " << error << " (" << errmsg
        << "), token: " << token << '\n';

    std::cout << sout.str();
}

TEST(Bonding, NonBlockingGroupConnect)
{
    srt::TestInit srtinit;

    const int ss = srt_create_group(SRT_GTYPE_BROADCAST);
    ASSERT_NE(ss, SRT_ERROR);
    std::cout << "Created group: $" << ss << '\n';

    int no = 0;
    EXPECT_NE(srt_setsockopt(ss, 0, SRTO_RCVSYN, &no, sizeof no), SRT_ERROR); // non-blocking mode
    EXPECT_NE(srt_setsockopt(ss, 0, SRTO_SNDSYN, &no, sizeof no), SRT_ERROR); // non-blocking mode

    const int poll_id = srt_epoll_create();
    // Will use this epoll to wait for srt_accept(...)
    const int epoll_out = SRT_EPOLL_OUT | SRT_EPOLL_ERR;
    EXPECT_NE(srt_epoll_add_usock(poll_id, ss, &epoll_out), SRT_ERROR);

    srt_connect_callback(ss, &ConnectCallback, this);

    sockaddr_in sa;
    sa.sin_family = AF_INET;
    sa.sin_port = htons(4200);
    EXPECT_EQ(inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr), 1);

    sockaddr_in safail = sa;
    safail.sin_port = htons(4201); // port where we have no listener

    // We need to keep the listener with the socket without closing it
    // until we are done.
    std::unique_lock<std::mutex> listen_lock (g_listening_stopped);

    std::future<void> listen_promise = std::async(std::launch::async, std::bind(&listening_thread, false));
    
    std::cout << "Connecting two sockets " << std::endl;
    {
        const int sockid = srt_connect(ss, (sockaddr*) &sa, sizeof sa);
        EXPECT_GT(sockid, 0) << "Socket " << 1;
        sa.sin_port = htons(4201); // Changing port so that second connect fails
        std::cout << "Socket created: " << sockid << '\n';
        EXPECT_NE(srt_epoll_add_usock(poll_id, sockid, &epoll_out), SRT_ERROR);
    }
    {
        const int sockid = srt_connect(ss, (sockaddr*) &safail, sizeof safail);
        EXPECT_GT(sockid, 0) << "Socket " << 2;
        safail.sin_port = htons(4201); // Changing port so that second connect fails
        std::cout << "Socket created: " << sockid << '\n';
        EXPECT_NE(srt_epoll_add_usock(poll_id, sockid, &epoll_out), SRT_ERROR);
    }
    std::cout << "Returned from connecting two sockets " << std::endl;

    const int default_len = 3;
    int rlen = default_len;
    SRTSOCKET read[default_len];

    int wlen = default_len;
    SRTSOCKET write[default_len];

    for (int j = 0; j < 2; ++j)
    {
        const int epoll_res = srt_epoll_wait(poll_id, read, &rlen,
            write, &wlen,
            5000, /* timeout */
            0, 0, 0, 0);

        std::cout << "Epoll result: " << epoll_res << '\n';
        std::cout << "Epoll rlen: " << rlen << ", wlen: " << wlen << '\n';
        for (int i = 0; i < rlen; ++i)
        {
            std::cout << "Epoll read[" << i << "]: " << read[i] << '\n';
        }
        for (int i = 0; i < wlen; ++i)
        {
            SRT_SOCKSTATUS st = srt_getsockstate(write[i]);
            std::cout << "Epoll write[" << i << "]: " << write[i]
                << " ST:" << srt::SockStatusStr(st)
                << " (removing from epoll)\n";
            EXPECT_EQ(srt_epoll_remove_usock(poll_id, write[i]), 0);
        }
    }
    listen_lock.unlock(); // give green light to the listener so that it closes sockets.

    listen_promise.wait();

    EXPECT_EQ(srt_close(ss), 0) << "srt_close: %s\n" << srt_getlasterror_str();
}

void ConnectCallback_Close(void* /*opaq*/, SRTSOCKET sock, int error, const sockaddr* /*peer*/, int token)
{
    std::cout << "Connect callback. Socket: " << sock
        << ", error: " << error
        << ", token: " << token << '\n';

    if (error == SRT_SUCCESS)
        return;

    std::cout << "CLOSING @" << sock << ": -- IGNORE BELOW ERROR LOG (you should not close the socket from callback)\n";
    srt_close(sock);
}

TEST(Bonding, CloseGroupAndSocket)
{
    srt::TestInit srtinit;

    MAKE_UNIQUE_SOCK(ss, "broadcast group", srt_create_group(SRT_GTYPE_BROADCAST));

    std::cout << "Created group socket: " << ss << '\n';

    int no = 0;
    ASSERT_NE(srt_setsockopt(ss, 0, SRTO_RCVSYN, &no, sizeof no), SRT_ERROR); // non-blocking mode
    ASSERT_NE(srt_setsockopt(ss, 0, SRTO_SNDSYN, &no, sizeof no), SRT_ERROR); // non-blocking mode

    const int poll_id = srt_epoll_create();
    // Will use this epoll to wait for srt_accept(...)
    const int epoll_out = SRT_EPOLL_OUT | SRT_EPOLL_ERR;
    ASSERT_NE(srt_epoll_add_usock(poll_id, ss, &epoll_out), SRT_ERROR);

    srt_connect_callback(ss, &ConnectCallback_Close, this);

    sockaddr_in sa;
    sa.sin_family = AF_INET;
    sa.sin_port = htons(4200);
    ASSERT_EQ(inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr), 1);

    std::future<void> listen_promise = std::async(std::launch::async, std::bind(listening_thread, true));

    std::cout << "Connecting two sockets " << std::endl;
    for (int i = 0; i < 2; ++i)
    {
        const int sockid = srt_connect(ss, (sockaddr*) &sa, sizeof sa);
        EXPECT_GT(sockid, 0) << "Socket " << i;
        sa.sin_port = htons(4201); // Changing port so that second connect fails
        std::cout << "Socket created: " << sockid << '\n';
        ASSERT_NE(srt_epoll_add_usock(poll_id, sockid, &epoll_out), SRT_ERROR);
    }
    std::cout << "Returned from connecting two sockets " << std::endl;

    for (int j = 0; j < 2; ++j)
    {
        const int default_len = 3;
        int rlen = default_len;
        SRTSOCKET read[default_len];

        int wlen = default_len;
        SRTSOCKET write[default_len];

        const int epoll_res = srt_epoll_wait(poll_id, read, &rlen,
            write, &wlen,
            5000, /* timeout */
            0, 0, 0, 0);

        std::cout << "Epoll result: " << epoll_res << '\n';
        std::cout << "Epoll rlen: " << rlen << ", wlen: " << wlen << '\n';
        if (epoll_res < 0)
            continue;

        for (int i = 0; i < rlen; ++i)
        {
            std::cout << "Epoll read[" << i << "]: " << read[i] << '\n';
        }
        for (int i = 0; i < wlen; ++i)
        {
            std::cout << "Epoll write[" << i << "]: " << write[i] << " (removed from epoll)\n";
            EXPECT_EQ(srt_epoll_remove_usock(poll_id, write[i]), 0);
        }
    }

    // Some basic checks for group stats
    SRT_TRACEBSTATS stats;
    EXPECT_EQ(srt_bstats(ss, &stats, true), SRT_SUCCESS);
    EXPECT_EQ(stats.pktSent, 0);
    EXPECT_EQ(stats.pktSentTotal, 0);
    EXPECT_EQ(stats.pktSentUnique, 0);
    EXPECT_EQ(stats.pktSentUniqueTotal, 0);
    EXPECT_EQ(stats.pktRecv, 0);
    EXPECT_EQ(stats.pktRecvTotal, 0);
    EXPECT_EQ(stats.pktRecvUnique, 0);
    EXPECT_EQ(stats.pktRecvUniqueTotal, 0);
    EXPECT_EQ(stats.pktRcvDrop, 0);
    EXPECT_EQ(stats.pktRcvDropTotal, 0);

    std::cout << "Starting thread for sending:\n";
    std::thread sender([&ss] {
        char buf[1316];
        memset(buf, 1, sizeof(buf));
        int n = 0;
        for (int i = 0; i < 10000; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (srt_send(ss, buf, 1316) == -1)
            {
                std::cout << "[Sender] sending failure, exiting after sending " << n << " packets\n";
                break;
            }

            ++n;
        }
    });

    std::cout << "Will close sending in 300ms...\n";

    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    ss.close();

    std::cout << "CLOSED GROUP. Now waiting for sender to exit...\n";
    sender.join();
    listen_promise.wait();
}

// (void* opaq, SRTSOCKET ns, int hsversion, const struct sockaddr* peeraddr, const char* streamid);
int ListenCallbackFn(void* expected_sid, SRTSOCKET, int /*hsversion*/, const sockaddr* /*peer*/, const char* streamid)
{
    const auto* p = (std::pair<const char*, int>*) expected_sid;
    // Note: It is not safe to access the streamid pointer by the expected size,
    // but there is no way to know the real size apart from finding the first null terminator.
    // See FR #3073.
    EXPECT_EQ(std::memcmp(streamid, p->first, p->second), 0);
    
    return 0;
}

TEST(Bonding, Options)
{
    using namespace std;
    using namespace srt;

    TestInit srtinit;

    // Create a group
    MAKE_UNIQUE_SOCK(grp, "broadcast group", srt_create_group(SRT_GTYPE_BROADCAST));

    // rendezvous shall not be allowed to be set on the group
    // XXX actually it is possible, but no one tested it. POSTPONE.
    //int yes = 1;
    //EXPECT_EQ(srt_setsockflag(grp, SRTO_RENDEZVOUS, &yes, sizeof yes), SRT_ERROR);

#ifdef SRT_ENABLE_ENCRYPTION
    const string pass = "longenoughpassword";
    // passphrase should be ok.
    EXPECT_NE(srt_setsockflag(grp, SRTO_PASSPHRASE, pass.c_str(), (int) pass.size()), SRT_ERROR);

    uint32_t val = 16;
    EXPECT_NE(srt_setsockflag(grp, SRTO_PBKEYLEN, &val, (int) sizeof val), SRT_ERROR);

    const bool bfalse = true;
    EXPECT_EQ(srt_setsockflag(grp, SRTO_RENDEZVOUS, &bfalse, (int)sizeof bfalse), SRT_ERROR);

#ifdef ENABLE_AEAD_API_PREVIEW
    val = 1;
    EXPECT_NE(srt_setsockflag(grp, SRTO_CRYPTOMODE, &val, sizeof val), SRT_ERROR);
#endif
#endif

    const string packet_filter = "fec,cols:10,rows:5";
    EXPECT_NE(srt_setsockflag(grp, SRTO_PACKETFILTER, packet_filter.c_str(), (int)packet_filter.size()), SRT_ERROR);

    // ================
    // Linger is an option of a trivial type, but differs from other integer-typed options.
    // Therefore checking it specifically.
    const linger l = {1, 10};
    srt_setsockflag(grp, SRTO_LINGER, &l, sizeof l);

    {
        linger l2;
        int optsize = sizeof l2;
        EXPECT_NE(srt_getsockflag(grp, SRTO_LINGER, &l2, &optsize), SRT_ERROR);
        EXPECT_EQ(optsize, (int)sizeof l2);
        EXPECT_EQ(l2.l_onoff, l.l_onoff);
        EXPECT_EQ(l2.l_linger, l.l_linger);
    }
    // ================

    const std::array<char, 10> streamid = { 's', 't', 'r', 'e', 0, 'm', 'i', 'd', '%', '&'};
    EXPECT_NE(srt_setsockflag(grp, SRTO_STREAMID, &streamid, streamid.size()), SRT_ERROR);

    auto check_streamid = [&streamid](SRTSOCKET sock) {
        std::array<char, srt::CSrtConfig::MAX_SID_LENGTH> tmpbuf;
        auto opt_len = (int)tmpbuf.size();
        EXPECT_EQ(srt_getsockflag(sock, SRTO_STREAMID, tmpbuf.data(), &opt_len), SRT_SUCCESS);
        EXPECT_EQ(size_t(opt_len), streamid.size());
        EXPECT_EQ(std::memcmp(tmpbuf.data(), streamid.data(), opt_len), 0);
    };

    check_streamid(grp);

    int lat = 500;
    EXPECT_NE(srt_setsockflag(grp, SRTO_RCVLATENCY, &lat, sizeof lat), SRT_ERROR);

    mutex mx;
    condition_variable latch;
    atomic<bool> started {false};

    thread accept_and_close { [&]() {

        unique_lock<mutex> ux(mx);

        SRTSOCKET lsn = srt_create_socket();

        auto expected_sid = std::make_pair<const char*, int>(streamid.data(), streamid.size());
        srt_listen_callback(lsn, &ListenCallbackFn, (void*) &expected_sid);

#ifdef SRT_ENABLE_ENCRYPTION
        EXPECT_NE(srt_setsockflag(lsn, SRTO_PASSPHRASE, pass.c_str(), pass.size()), SRT_ERROR);
#endif
        int allow = 1;
        EXPECT_NE(srt_setsockflag(lsn, SRTO_GROUPCONNECT, &allow, sizeof allow), SRT_ERROR);
        sockaddr_any sa = srt::CreateAddr("127.0.0.1", 5555, AF_INET);
        EXPECT_NE(srt_bind(lsn, sa.get(), sa.size()), SRT_ERROR);
        EXPECT_NE(srt_listen(lsn, 1), SRT_ERROR);
        started = true;

        // First wait - until it's let go with accepting
        latch.wait(ux);

        //sockaddr_any revsa;
        SRTSOCKET lsna [1] = { lsn };
        SRTSOCKET gs = srt_accept_bond(lsna, 1, 1000);
        ASSERT_NE(gs, SRT_INVALID_SOCK);

        check_streamid(gs);

        std::array<char, 800> tmpbuf;
        auto opt_len = (int)tmpbuf.size();
        EXPECT_EQ(srt_getsockflag(gs, SRTO_PACKETFILTER, tmpbuf.data(), &opt_len), SRT_SUCCESS);
        std::cout << "Packet filter: " << std::string(tmpbuf.data(), opt_len) << '\n';

        // Connected, wait to close
        latch.wait(ux);

        srt_close(gs);
        srt_close(lsn);
    }};

    // Give the thread a chance to start
    this_thread::yield();

    while (!started)
    {
        // In case of a bad luck, just wait for the thread to
        // acquire the mutex before you do
        this_thread::sleep_for(chrono::milliseconds(10));
    }

    // Wait for the possibility to connect
    {
        // Make sure that the thread reached the wait() call.
        unique_lock<mutex> ux(mx);
        latch.notify_all();
    }

    // Now the thread is accepting, so we call the connect.
    sockaddr_any sa = srt::CreateAddr("127.0.0.1", 5555, AF_INET);
    SRTSOCKET member = srt_connect(grp, sa.get(), sa.size());

    // We've released the mutex and signaled the CV, so accept should proceed now.
    // Exit from srt_connect() means also exit from srt_accept().

    EXPECT_NE(member, SRT_INVALID_SOCK);

    // conenct_res should be a socket
    EXPECT_NE(member, 0); // XXX Change to SRT_SOCKID_CONNREQ

    // Now get the option value from the group

    int revlat = -1;
    int optsize = sizeof revlat;
    EXPECT_NE(srt_getsockflag(grp, SRTO_RCVLATENCY, &revlat, &optsize), SRT_ERROR);
    EXPECT_EQ(optsize, (int) sizeof revlat);
    EXPECT_EQ(revlat, 500);

    revlat = -1;
    optsize = sizeof revlat;
    // Expect the same value set on the member socket
    EXPECT_NE(srt_getsockflag(member, SRTO_RCVLATENCY, &revlat, &optsize), SRT_ERROR);
    EXPECT_EQ(optsize, (int) sizeof revlat);
    EXPECT_EQ(revlat, 500);

    // Individual socket option modified on group
    int ohead = 12;
    optsize = sizeof ohead;
    EXPECT_NE(srt_setsockflag(grp, SRTO_OHEADBW, &ohead, optsize), SRT_ERROR);

    // Modifyting a post-option should be possible on a socket
    ohead = 11;
    optsize = sizeof ohead;
    EXPECT_NE(srt_setsockflag(member, SRTO_OHEADBW, &ohead, optsize), SRT_ERROR);

    // But getting the option value should be equal to the group setting
    EXPECT_NE(srt_getsockflag(grp, SRTO_OHEADBW, &ohead, &optsize), SRT_ERROR);
    EXPECT_EQ(optsize, (int) sizeof ohead);
    EXPECT_EQ(ohead, 12);

#if SRT_ENABLE_ENCRYPTION

    int32_t kms = -1;

    EXPECT_NE(srt_getsockflag(grp, SRTO_KMSTATE, &kms, &optsize), SRT_ERROR);
    EXPECT_EQ(optsize, (int) sizeof kms);
    EXPECT_EQ(kms, int32_t(SRT_KM_S_SECURED));

    EXPECT_NE(srt_getsockflag(grp, SRTO_PBKEYLEN, &kms, &optsize), SRT_ERROR);
    EXPECT_EQ(optsize, (int) sizeof kms);
    EXPECT_EQ(kms, int32_t(16));

#ifdef ENABLE_AEAD_API_PREVIEW
    EXPECT_NE(srt_getsockflag(grp, SRTO_CRYPTOMODE, &kms, &optsize), SRT_ERROR);
    EXPECT_EQ(optsize, int(sizeof kms));
    EXPECT_EQ(kms, int32_t(SRT_KM_S_SECURING));
#endif
#endif

    // We're done, the thread can close connection and exit
    {
        // Make sure that the thread reached the wait() call.
        std::unique_lock<std::mutex> ux(mx);
        latch.notify_all();
    }

    accept_and_close.join();
}

inline SRT_SOCKGROUPCONFIG PrepareEndpoint(const std::string& host, int port)
{
    srt::sockaddr_any sa = srt::CreateAddr(host, port, AF_INET);
    return srt_prepare_endpoint(NULL, sa.get(), sa.size());
}

// This test will create a listener and then the group that should
// connect members, where the first one fail, and two next should
// succeed. Then sends a single packet over that link and makes sure
// it's properly received, then the second packet isn't read.
TEST(Bonding, InitialFailure)
{
    using namespace std;
    using namespace srt;
    using namespace hvu;

    TestInit srtinit;
    ofcoutl("Creating sockets");

    MAKE_UNIQUE_SOCK(lsn, "Listener", srt_create_socket());
    MAKE_UNIQUE_SOCK(grp, "GrpCaller", srt_create_group(SRT_GTYPE_BROADCAST));

    // Create the listener on port 5555.
    int allow = 1;
    ASSERT_NE(srt_setsockflag(lsn, SRTO_GROUPCONNECT, &allow, sizeof allow), SRT_ERROR);

    ofcoutl("Binding listener @", lsn);
    sockaddr_any sa = srt::CreateAddr("127.0.0.1", 5555, AF_INET);
    ASSERT_NE(srt_bind(lsn, sa.get(), sa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(lsn, 5), SRT_ERROR);

    // Create a group
    // Connect 3 members in the group.
    std::vector<SRT_SOCKGROUPCONFIG> targets;
    targets.push_back(PrepareEndpoint("127.0.0.1", 5556)); // NOTE: NONEXISTENT LISTENER
    targets.push_back(PrepareEndpoint("127.0.0.1", 5555));
    targets.push_back(PrepareEndpoint("127.0.0.1", 5555));

    ofcoutl("Connecting to 0: 5556[N/E], 5555, 5555");
    // This should block until the connection is established, but
    // accepted socket should be spawned and just wait for extraction.
    const SRTSOCKET conn = srt_connect_group(grp, targets.data(), (int)targets.size());
    EXPECT_NE(conn, SRT_INVALID_SOCK);

    ofcoutl("Accepting a group");
    // Now check if the accept is ready
    sockaddr_any revsa;
    const SRTSOCKET gs = srt_accept(lsn, revsa.get(), &revsa.len);
    EXPECT_NE(gs, SRT_INVALID_SOCK);

    // Make sure that it was the group accepted
    EXPECT_EQ(gs & SRTGROUP_MASK, SRTGROUP_MASK);

    // Set 1s reading timeout on the socket so that reading won't wait forever,
    // as it should fail at the second reading.
    int read_timeout = 500; // 0.5s
    EXPECT_NE(srt_setsockflag(gs, SRTO_RCVTIMEO, &read_timeout, sizeof (read_timeout)), SRT_ERROR);

    int lsn_isn = -1, lsn_isn_size = sizeof (int);
    EXPECT_NE(srt_getsockflag(gs, SRTO_ISN, &lsn_isn, &lsn_isn_size), SRT_ERROR);

    // Now send a packet
    ofcoutl("Sending to $", grp, " and receiving from $", gs);
    string packet_data = "PREDEFINED PACKET DATA";
    EXPECT_NE(srt_send(grp, packet_data.data(), packet_data.size()), SRT_ERROR);

    char outbuf[1316];
    SRT_MSGCTRL mc = srt_msgctrl_default;
    int recvlen = srt_recvmsg2(gs, outbuf, 1316, &mc);
    EXPECT_EQ(recvlen, int(packet_data.size()));

    if (recvlen > 0)
    {
        outbuf[recvlen] = 0;
        EXPECT_EQ(outbuf, packet_data);
    }
    EXPECT_EQ(mc.pktseq, lsn_isn);

    recvlen = srt_recv(gs, outbuf, 80);
    EXPECT_EQ(recvlen, int(SRT_ERROR));

    ofcoutl("Closing accepted group $", gs);
    srt_close(gs);
}

void SetLongSilenceTolerant(const SRTSOCKET s)
{
    int longtime = 100000;

    srt_setsockflag(s, SRTO_CONNTIMEO, &longtime, sizeof longtime);
    srt_setsockflag(s, SRTO_PEERIDLETIMEO, &longtime, sizeof longtime);
}

TEST(Bonding, DeadLinkUpdate)
{
    using namespace std;
    using namespace std::chrono;

    srt::TestInit srtinit;

    SRTSOCKET listener = srt_create_socket();
    const SRTSOCKET group = srt_create_group(SRT_GTYPE_BACKUP);

    SetLongSilenceTolerant(listener);
    SetLongSilenceTolerant(group);

    srt::sockaddr_any sa(AF_INET);

    inet_pton(AF_INET, "127.0.0.1", sa.get_addr());

    sa.hport(5555);

    srt_bind(listener, sa.get(), sa.size());
    srt::setopt(listener)[SRTO_GROUPCONNECT] = 1;
    srt_listen(listener, 1);
    char srcbuf [] = "1234ABCD";

    // Synchronization with the reading (main) thread. The original code used
    // three blind 3s sleeps here, which is where this test's 9s came from.
    // Each is replaced by waiting for the event it was standing in for.
    srt::sync::atomic<bool> reader_parked(false); // main is about to block in the 2nd srt_recv()
    srt::sync::atomic<bool> reader_done(false);   // main returned from the 2nd srt_recv()

    // Bounded busy-wait; keeps the original sleep duration as an upper cap so a
    // genuine failure still terminates instead of hanging.
    auto wait_flag = [](srt::sync::atomic<bool>& flag, std::chrono::milliseconds cap) {
        const auto giveup = steady_clock::now() + cap;
        while (!flag && steady_clock::now() < giveup)
            this_thread::sleep_for(milliseconds(1));
        return flag.load();
    };

    thread td = thread([&]() {
        hvu::ThreadName::set("TEST-conn");

        cout << "[T] Connecting 1...\n";
        const SRTSOCKET member1 = srt_connect(group, sa.get(), sa.size());
        EXPECT_NE(member1, SRT_INVALID_SOCK);

        int nsent = srt_send(group, srcbuf, sizeof srcbuf);
        // Wait until the reader has consumed the first payload, recreated the
        // listener and is about to block in the second srt_recv(). Link 2 can
        // only be accepted once that new listener exists.
        cout << "[T] Link 1 established. Waiting for the reader to park...\n";
        EXPECT_TRUE(wait_flag(reader_parked, milliseconds(3000)));
        // Give it a moment to actually enter the wait: the whole point of this
        // test is that the reader is ALREADY blocked when link 2 shows up.
        this_thread::sleep_for(milliseconds(100));

        cout << "[T] Connecting 2...\n";
        // Make a second connection

        SRT_SOCKGROUPCONFIG sco [] = {
            srt_prepare_endpoint(NULL, sa.get(), sa.size())
        };
        sco[0].weight = 10;

        const SRTSOCKET member2 = srt_connect_group(group, sco, 1);
        EXPECT_NE(member2, SRT_INVALID_SOCK);

        if (member2 == SRT_INVALID_SOCK || member1 == SRT_INVALID_SOCK)
        {
            srt_close(member1);
            srt_close(member2);
            cout << "[T] Test already failed, exiting\n";
            return;
        }

        cout << "[T] Link 2 established. Waiting for it to join the group...\n";
        // Wait until the new link is no longer PENDING, i.e. it is usable by the
        // group. Note it will NOT be RUNNING yet: in a BACKUP group a freshly
        // connected member stays IDLE until a send actually activates it, so
        // waiting for RUNNING here would always burn the whole timeout.
        {
            const auto giveup = steady_clock::now() + milliseconds(3000);
            for (;;)
            {
                SRT_SOCKGROUPDATA gdata[2];
                size_t glen = 2;
                bool ready = false;
                if (srt_group_data(group, gdata, &glen) != SRT_ERROR)
                {
                    for (size_t i = 0; i < glen; ++i)
                        if (gdata[i].id == member2 && gdata[i].memberstate > SRT_GST_PENDING)
                            ready = true;
                }
                if (ready)
                    break;
                if (steady_clock::now() >= giveup)
                {
                    ADD_FAILURE() << "link 2 @" << member2 << " never left the PENDING state";
                    break;
                }
                this_thread::sleep_for(milliseconds(1));
            }
        }

        // DO NOT kill link 1 because this will send the shutdown
        // signal and this way force update on the old socket. We
        // need a silence in order to check if forever waiting on
        // swait for group reading will be updated with the newly
        // connected socket. Leaving the code for a case when some
        // manual development testing is required.
        //cout << "[T] Killing link 1...\n";
        // Now close the first connection
        //srt_close(member1);

        // Now send the data and see if they are received
        cout << "[T] Sending: size=" << (sizeof srcbuf) << " Content: '" << srcbuf << "'...\n";
        nsent = srt_send(group, srcbuf, sizeof srcbuf);
        EXPECT_NE(nsent, -1) << "srt_send:" << srt_getlasterror_str();

        cout << "[T] Waiting for the reader to receive it...\n";
        // Must not close the group before the reader got the payload.
        EXPECT_TRUE(wait_flag(reader_done, milliseconds(3000)));

        cout << "[T] Killing the group and exiting.\n";
        // And close
        srt_close(group);
        cout << "[T] exit\n";
    });

    struct AtReturnJoin
    {
        thread& thr;
        ~AtReturnJoin()
        {
            thr.join();
        }
    } atreturn_join { td };

    cout << "Accepting (10s timeout)...\n";
    // Using srt_accept_bond to apply accept timeout
    SRTSOCKET lsnra [] = { listener };
    const SRTSOCKET acp = srt_accept_bond(lsnra, 1, 10*1000);

    EXPECT_NE(acp, -1) << "srt_accept:" << srt_getlasterror_str();
    EXPECT_EQ(acp & SRTGROUP_MASK, SRTGROUP_MASK);

    cout << "Accepted, closing listener...\n";

    // Close and set up the listener again.
    srt_close(listener);
    if (acp == SRT_INVALID_SOCK)
        return;

    cout << "Creating new listener...\n";
    listener = srt_create_socket();
    srt_bind(listener, sa.get(), sa.size());
    srt::setopt(listener)[SRTO_GROUPCONNECT] = 1;
    srt_listen(listener, 1);

    cout << "Group accepted. Receiving...\n";
    char buf[1316] = "";
    const int nrecv = srt_recv(acp, buf, 1316);
    int syserr, err;
    err = srt_getlasterror(&syserr);
    EXPECT_NE(nrecv, -1) << "srt_recv:" << srt_getlasterror_str();

    cout << "Received: val=" << nrecv << " Content: '" << buf << "'\n";
    if (nrecv == -1)
    {
        cout << "ERROR: " << srt_strerror(err, syserr) << endl;
        cout << "STATUS: " << srt::SockStatusStr(srt_getsockstate(acp)) << endl;
    }
    else
    {
        EXPECT_EQ(strcmp(srcbuf, buf), 0);
    }

    cout << "Receiving again...\n";
    // Signal [T] that the reader is about to enter the long group-read wait.
    reader_parked = true;
    // Now receive again, the second portion.
    const int nrecv2 = srt_recv(acp, buf, 1316);
    reader_done = true;
    err = srt_getlasterror(&syserr);
    EXPECT_NE(nrecv, -1) << "srt_recv:" << srt_getlasterror_str();

    cout << "Received: val=" << nrecv2 << " Content: '" << buf << "'\n";
    if (nrecv2 == -1)
    {
        cout << "ERROR: " << srt_strerror(err, syserr) << endl;
        cout << "STATUS: " << srt::SockStatusStr(srt_getsockstate(acp)) << endl;
    }
    else
    {
        EXPECT_EQ(strcmp(srcbuf, buf), 0);
    }

    cout << "Closing.\n";
    srt_close(acp);
    srt_close(listener);

    ASSERT_NE(nrecv, -1);

    EXPECT_EQ(strcmp(srcbuf, buf), 0);
}


// General idea:
// This should try to connect to two nonexistent links,
// the connecting function (working in blocking mode)
// should exit with error, after the group has been closed
// in a separate thread.
//
// Steps:
// 1. Create group
// 2. Use a nonexistent endpoints 192.168.1.237:4200 and *:4201
// 3. Close the group in a thread
// 4. Wait for error
TEST(Bonding, ConnectBlind)
{
    using namespace srt;

    TestInit srtinit;
    MAKE_UNIQUE_SOCK(ss, "GrpCaller", srt_create_group(SRT_GTYPE_BROADCAST));

    std::vector<SRT_SOCKGROUPCONFIG> targets;
    for (int i = 0; i < 2; ++i)
    {
        sockaddr_any sa = srt::CreateAddr("192.168.1.237", 4200 + i, AF_INET);
        const SRT_SOCKGROUPCONFIG gd = srt_prepare_endpoint(NULL, sa.get(), sa.size());
        targets.push_back(gd);
    }

    std::future<void> closing_promise = std::async(std::launch::async, [](int s) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        std::cerr << "Closing group" << std::endl;
        srt_close(s);
    }, ss.get());

    std::cout << "srt_connect_group calling " << std::endl;
    const int st = srt_connect_group(ss, targets.data(), targets.size());
    std::cout << "srt_connect_group returned " << st << std::endl;

    closing_promise.wait();
    EXPECT_EQ(st, -1);

    // Delete config objects before prospective exception
    for (auto& gd: targets)
        srt_delete_config(gd.config);

    int res = srt_close(ss);
    if (res == SRT_ERROR)
    {
        std::cerr << "srt_close: " << srt_getlasterror_str() << std::endl;
    }
}

// TEST IDEA:
// This uses srt_connect_group in non-blocking mode. The listener
// is also created to respond to the connection. Expected is to
// continue the connecting in background and report a success,
// and report the epoll IN on listener for the first connection,
// and UPDATE For the second one.
//
// TEST STEPS:
// 1. Create a listener socket and a group.
// 2. Set the group and the listener socket non-blocking mode
// 3. Start the accepting thread
//    - wait for IN event ready on the listener socket
//    - accept a connection
//    - wait for UPDATE event ready on the listener socket
//    - wait for any event up to 5s (possibly ERR)
//    - close the listener socket
// 4. Prepare two connections and start connecting
// 5. Wait for the OUT readiness event on the group
// 6. Close the group.
// 7. Join the thread
TEST(Bonding, ConnectNonBlocking)
{
    using namespace std;
    using namespace std::chrono;
    using namespace srt;

    TestInit srtinit;

    const string ADDR = "127.0.0.1";
    const int PORT = 4209;

    // NOTE: Add more group types, if implemented!
    vector<SRT_GROUP_TYPE> types { SRT_GTYPE_BROADCAST, SRT_GTYPE_BACKUP };
    map<SRT_GROUP_TYPE, string> names {
        { SRT_GTYPE_BROADCAST, "BROADCAST" },
        { SRT_GTYPE_BACKUP, "BACKUP" }
    };

    for (const auto GTYPE: types)
    {
        g_listen_socket = srt_create_socket();

        sockaddr_any sa = srt::CreateAddr(ADDR, PORT, AF_INET);

        EXPECT_NE(srt_bind(g_listen_socket, sa.get(), sa.size()), -1);
        const int yes = 1;
        srt_setsockflag(g_listen_socket, SRTO_GROUPCONNECT, &yes, sizeof yes);

        int lsn_eid = srt_epoll_create();
        int lsn_events = SRT_EPOLL_IN | SRT_EPOLL_ERR | SRT_EPOLL_UPDATE;
        srt_epoll_add_usock(lsn_eid, g_listen_socket, &lsn_events);

        // Caller part

        const int ss = srt_create_group(GTYPE);
        EXPECT_NE(ss, SRT_ERROR);
        std::cout << "Created group socket: " << ss << '\n';

        int no = 0;
        EXPECT_NE(srt_setsockopt(ss, 0, SRTO_RCVSYN, &no, sizeof no), SRT_ERROR); // non-blocking mode
        EXPECT_NE(srt_setsockopt(ss, 0, SRTO_SNDSYN, &no, sizeof no), SRT_ERROR); // non-blocking mode

        const int poll_id = srt_epoll_create();
        // Will use this epoll to wait for srt_accept(...)
        const int epoll_out = SRT_EPOLL_OUT | SRT_EPOLL_ERR;
        EXPECT_NE(srt_epoll_add_usock(poll_id, ss, &epoll_out), SRT_ERROR);

        srt_connect_callback(ss, &ConnectCallback, this);

        cout << "TEST: Group type: " << names[GTYPE] << endl;

        // synchronizers
        std::promise<void>
            connect_passed,
            accept_passed,
            checks_done;

        auto acthr = std::thread([&lsn_eid, &connect_passed, &accept_passed, &checks_done]() {
                SRT_EPOLL_EVENT ev[3];

                hvu::ThreadName::set("TEST_A");

                cout << "[A] Waiting for main thread to pass connect()\n";

                // Delay with executing accept to keep the peer in "in progress"
                // connection state.
                connect_passed.get_future().get();
                EXPECT_NE(srt_listen(g_listen_socket, 5), SRT_ERROR);

                cout << "[A] Waiting for accept set in epoll\n";
                // This can wait in infinity; worst case it will be killed in process.
                int uwait_res = srt_epoll_uwait(lsn_eid, ev, 3, 20000);
                cout << "UWAIT: RESULT: " << uwait_res << " FLAGS: ";
                EXPECT_EQ(uwait_res, 1);

                if (uwait_res == 0)
                {
                    // Error already, but unblock the main thread. BOTH promises
                    // must be fulfilled here, otherwise the main thread blocks
                    // forever on checks_done and the failure turns into a hang.
                    accept_passed.set_value();
                    checks_done.set_value();
                    return;
                }

                PrintEpollEvent(cout, ev[0].events, 0) << endl;
                EXPECT_EQ(ev[0].fd, g_listen_socket);

                // Check if the IN event is set, even if it's not the only event
                const int ev_in_bit = SRT_EPOLL_IN;
                EXPECT_NE(ev[0].events & ev_in_bit, 0);
                bool have_also_update = ev[0].events & SRT_EPOLL_UPDATE;

                cout << "[A] Accept: go on\n";

                sockaddr_any adr;
                SRTSOCKET accept_id = srt_accept(g_listen_socket, adr.get(), &adr.len);

                // Expected: group reporting
                EXPECT_NE(accept_id & SRTGROUP_MASK, 0);

                SRT_SOCKGROUPDATA gd[2];
                size_t gdlen = 2;
                SRTSTATUS gdata_status = srt_group_data(accept_id, (gd), (&gdlen));
                EXPECT_EQ(gdata_status, SRT_STATUS_OK);

                if (have_also_update)
                {
                    cout << "[A] NOT waiting for update - already reported previously\n";
                }
                else
                {
                    cout << "[A] Waiting for update flag\n";
                    // Now another waiting is required and expected the update event
                    // Wait up to 5s to avoid hangup in case of error
                    uwait_res = srt_epoll_uwait(lsn_eid, ev, 3, 5000);
                    cout << "UWAIT(2): RESULT: " << uwait_res << " FLAGS: ";
                    PrintEpollEvent(cout, ev[0].events, 0) << endl;
                    EXPECT_EQ(uwait_res, 1);
                    if (uwait_res > 0)
                    {
                        EXPECT_EQ(ev[0].fd, g_listen_socket);
                        EXPECT_EQ(ev[0].events, (int)SRT_EPOLL_UPDATE);
                    }
                }

                // As accept is expected to be finished and two connections were
                // established, make sure that both connections are established.
                // Wait until you have at least two members
                SRT_SOCKGROUPDATA members[3];
                size_t grouplen = 3;
                cout << "[A] Waiting until having 2 members in the group\n";
                while (srt_group_data(accept_id, members, &grouplen) != SRT_ERROR
                        && grouplen < 2)
                {
                    grouplen = 3;
                    this_thread::sleep_for(milliseconds(250));
                }
                accept_passed.set_value();

                cout << "[A] Waitig on epoll for close (up to 500ms)\n";
                // Nothing can be reported here: the only event that could arrive
                // is caused by the main thread closing the group, which it does
                // only after this thread has fulfilled `checks_done` below. So
                // this wait always expires - keep it short. Its result is unused;
                // it merely keeps the accepted group alive while the main thread
                // performs its own epoll check.
                srt_epoll_uwait(lsn_eid, ev, 3, 500);
                srt_close(accept_id);
                checks_done.set_value();

                cout << "[A] thread finished\n";
        });

        cout << "Connecting two sockets\n";

        SRT_SOCKGROUPCONFIG cc[2];
        cc[0] = srt_prepare_endpoint(NULL, sa.get(), sa.size());
        cc[1] = srt_prepare_endpoint(NULL, sa.get(), sa.size());

        EXPECT_NE(srt_epoll_add_usock(poll_id, ss, &epoll_out), SRT_ERROR);

        cerr << ">>> LOGGING: " << names[GTYPE] << " BEGIN {\n";
        //srt_setloglevel(LOG_DEBUG);

        int result = srt_connect_group(ss, cc, 2);
        EXPECT_NE(result, -1);
        char data[4] = { 1, 2, 3, 4};
        cout << "Sending...\n";
        int wrong_send = srt_send(ss, data, sizeof data);

        // Only now we allow the other thread to go on with accept
        connect_passed.set_value();
        cout << "Getting error...\n";
        int errorcode = srt_getlasterror(NULL);
        EXPECT_EQ(wrong_send, -1);
        EXPECT_EQ(errorcode, SRT_EASYNCSND) << "REAL ERROR: " << srt_getlasterror_str();

        cout << "Waiting for accept in [A] to finish\n";

        // Wait to make sure that both links are connected.
        accept_passed.get_future().get();

        //srt_setloglevel(LOG_ERR);
        cerr << ">>> LOGGING: " << names[GTYPE] << " } END\n";

        // Wait up to 2s
        SRT_EPOLL_EVENT ev[3];
        const int uwait_result = srt_epoll_uwait(poll_id, ev, 3, 2000);
        std::cout << "Returned from connecting two sockets, waiting for all checks from [A]" << std::endl;

        checks_done.get_future().get();

        EXPECT_EQ(uwait_result, 1);  // Expect the group reported
        EXPECT_EQ(ev[0].fd, ss);

        std::cout << "Closing group and releasing resources" << std::endl;

        EXPECT_EQ(srt_close(ss), 0);
        acthr.join();

        srt_epoll_release(lsn_eid);
        srt_epoll_release(poll_id);

        srt_close(g_listen_socket);
    }

}

// TEST IDEA:
// In this test there is created a working listener socket to
// accept the connection, and we use a Backup-type group with
// two links, but different weights. We connect them both and
// make sure that both are ready for use. Then we send a packet
// over the group and see, which link got activated and which
// remained idle. Expected is to have the link with higher
// priority (greater weight) to be activated.
//
// TEST STEPS:
// 1. Create a listener socket and a group.
// 3. Start the accepting thread
//    - accept a connection
//    - read one packet from the accepted entity
//    - close the listener socket
// 4. Prepare two connections (one with weight=1) and connect the group
// 5. Wait for having all links connected
// 6. Send one packet and check which link was activated
// 6. Close the group.
// 7. Join the thread
TEST(Bonding, BackupPriorityBegin)
{
    using namespace std;
    using namespace std::chrono;
    using namespace srt;

    TestInit srtinit;

    g_nconnected = 0;
    g_nfailed = 0;

    g_listen_socket = srt_create_socket();
    ASSERT_NE(g_listen_socket, SRT_INVALID_SOCK);

    sockaddr_any bind_sa = srt::CreateAddr("127.0.0.1", 4200, AF_INET);

    EXPECT_NE(srt_bind(g_listen_socket, bind_sa.get(), bind_sa.size()), -1);
    const int yes = 1;
    srt_setsockflag(g_listen_socket, SRTO_GROUPCONNECT, &yes, sizeof yes);
    EXPECT_NE(srt_listen(g_listen_socket, 5), -1);

    // Caller part

    const int ss = srt_create_group(SRT_GTYPE_BACKUP);
    EXPECT_NE(ss, SRT_ERROR);

    srt_connect_callback(ss, &ConnectCallback, this);

    sockaddr_any sa = srt::CreateAddr("127.0.0.1", 4200, AF_INET);

    auto acthr = std::thread([]() {
            sockaddr_any adr;
            cout << "[A] Accepting a connection...\n";
            int accept_id = srt_accept(g_listen_socket, adr.get(), &adr.len);

            // Expected: group reporting
            EXPECT_NE(accept_id & SRTGROUP_MASK, 0);

            SRT_SOCKGROUPDATA gdata[2];
            SRT_MSGCTRL mc = srt_msgctrl_default;
            mc.grpdata = gdata;
            mc.grpdata_size = 2;
            long long data[1320/8];

            cout << "[A] Receiving...\n";
            int ds = srt_recvmsg2(accept_id, (char*)data, sizeof data, (&mc));
            EXPECT_EQ(ds, 8);

            cout << "[A] Closing\n";
            srt_close(accept_id);
            cout << "[A] thread finished\n";
    });

    cout << "Connecting two sockets\n";

    SRT_SOCKGROUPCONFIG cc[2];
    cc[0] = srt_prepare_endpoint(NULL, sa.get(), sa.size());
    cc[0].token = 0;
    cc[1] = srt_prepare_endpoint(NULL, sa.get(), sa.size());
    cc[1].token = 1;
    cc[1].weight = 1; // higher than the default 0

    int result = srt_connect_group(ss, cc, 2);
    EXPECT_GT(result, 0); // blocking mode, first connection = returns Socket ID

    // Make sure both links are connected
    EXPECT_TRUE(
            ReadyLinks(ss)
            .timeout(5000)
            .interval(100)
            .wait(2)); // wait for 2 links ready

    SRT_SOCKGROUPDATA gdata[2];

    // Now send one packet
    long long data = 0x1234123412341234;

    SRT_MSGCTRL mc = srt_msgctrl_default;
    mc.grpdata = gdata;
    mc.grpdata_size = 2;

    // This call should retrieve the group information
    // AFTER the transition has happened
    int sendret = srt_sendmsg2(ss, (char*)&data, sizeof data, (&mc));
    EXPECT_EQ(sendret, int(sizeof data));

    // So, let's check which link is in RUNNING state
    // TOKEN value is the index in cc array, and we should
    // also have the weight value there.

    SRT_SOCKGROUPDATA* mane, * backup;
    if (gdata[0].weight == 0)
    {
        backup = &gdata[0];
        mane = &gdata[1];
    }
    else
    {
        mane = &gdata[0];
        backup = &gdata[1];
    }

    cout << "MAIN:[" << mane->token << "] weight=" << mane->weight << endl;
    cout << "BACKUP:[" << backup->token << "] weight=" << backup->weight << endl;

    // Ok, now mane link should be active, backup idle
    EXPECT_EQ(mane->memberstate, SRT_GST_RUNNING) << " = " << CUDTGroup::GStateStr(mane->memberstate);
    EXPECT_EQ(backup->memberstate, SRT_GST_IDLE) << " = " << CUDTGroup::GStateStr(backup->memberstate);

    acthr.join();
    srt_close(ss);
    srt_close(g_listen_socket);
    g_listen_socket = SRT_INVALID_SOCK;
}

// TEST IDEA (regression for #3476):
// Two links of different weights are connected and idle. The first sending
// activates the higher-weight link, which stays in the fresh-activated
// state for the probing period. The lower-weight link must remain idle
// during the next sendings, as a fresh-activated link with a higher weight
// is enough to cover the lower-weight stand-by link.
TEST(Bonding, BackupPriorityFreshCoversLower)
{
    using namespace std;
    using namespace std::chrono;
    using namespace srt;

    TestInit srtinit;

    MAKE_UNIQUE_SOCK(lsn, "listener", srt_create_socket());
    const int yes = 1;
    srt_setsockflag(lsn, SRTO_GROUPCONNECT, &yes, sizeof yes);

    sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(4200);
    ASSERT_EQ(inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr), 1);
    ASSERT_NE(srt_bind(lsn, (sockaddr*)&sa, sizeof sa), -1);
    ASSERT_NE(srt_listen(lsn, 5), -1);

    MAKE_UNIQUE_SOCK(grp, "group", srt_create_group(SRT_GTYPE_BACKUP));

    SRT_SOCKGROUPCONFIG cc[2];
    cc[0] = srt_prepare_endpoint(NULL, (sockaddr*)&sa, sizeof sa);
    cc[0].weight = 17;
    cc[1] = srt_prepare_endpoint(NULL, (sockaddr*)&sa, sizeof sa);
    cc[1].weight = 11;
    ASSERT_NE(srt_connect_group(grp, cc, 2), SRT_ERROR);

    sockaddr_any adr;
    MAKE_UNIQUE_SOCK(acc, "accepted", srt_accept(lsn, adr.get(), &adr.len));

    // Wait until both links are connected (and so idle).
    SRT_SOCKGROUPDATA gdata[2];
    bool both_up = false;
    for (int i = 0; i < 100 && !both_up; ++i)
    {
        size_t psize = 2;
        both_up = srt_group_data(grp, gdata, &psize) != SRT_ERROR && psize == 2
            && gdata[0].sockstate == SRTS_CONNECTED && gdata[1].sockstate == SRTS_CONNECTED;
        if (!both_up)
            this_thread::sleep_for(milliseconds(10));
    }
    ASSERT_TRUE(both_up);

    char payload[188];
    memset(payload, 'A', sizeof payload);

    // The default probing period is much longer than the time needed to
    // send these packets, so the main link remains fresh-activated.
    for (int m = 0; m < 3; ++m)
    {
        SRT_MSGCTRL mc = srt_msgctrl_default;
        mc.grpdata = gdata;
        mc.grpdata_size = 2;
        ASSERT_EQ(srt_sendmsg2(grp, payload, sizeof payload, (&mc)), int(sizeof payload));
        ASSERT_EQ(mc.grpdata_size, 2u);

        for (size_t i = 0; i < mc.grpdata_size; ++i)
        {
            const SRT_MEMBERSTATUS expected = gdata[i].weight == 17 ? SRT_GST_RUNNING : SRT_GST_IDLE;
            EXPECT_EQ(gdata[i].memberstate, expected) << "msg " << m << " weight=" << gdata[i].weight
                << " state=" << CUDTGroup::GStateStr(gdata[i].memberstate);
        }
    }
}


// TEST IDEA:
// In this test there is created a working listener socket to
// accept the connection, and we use a Backup-type group with
// two links, but different weights. We connect the first link
// with less weight and send one packet to make sure this only
// link was activated. Then we connect a second link with weight=1.
// Then we send the packet again and see if the new link was
// immediately activated. The first link should be silenced after
// time, but there's no possibility to check this in such a
// simple test.
//
// TEST STEPS:
// 1. Create a listener socket and a group.
// 3. Start the accepting thread
//    - accept a connection
//    - read one packet from the accepted entity
//    - read the second packet from the accepted entity
//    - close the listener socket
// 4. Prepare one connection with weight=0 and connect the group
// 5. Send a packet to enforce activation of one link
// 6. Prepare another connection with weight=1 and connect the group
// 7. Send a packet
// 8. Check member status - both links should be running.
// 9. Close the group.
// 10. Join the thread
TEST(Bonding, BackupPriorityTakeover)
{
    using namespace std;
    using namespace std::chrono;
    using namespace srt;

    TestInit srtinit;

    g_nconnected = 0;
    g_nfailed = 0;

    g_listen_socket = srt_create_socket();
    ASSERT_NE(g_listen_socket, SRT_INVALID_SOCK);

    sockaddr_any bind_sa = srt::CreateAddr("127.0.0.1", 4200, AF_INET);

    EXPECT_NE(srt_bind(g_listen_socket, bind_sa.get(), bind_sa.size()), -1);
    const int yes = 1;
    srt_setsockflag(g_listen_socket, SRTO_GROUPCONNECT, &yes, sizeof yes);
    EXPECT_NE(srt_listen(g_listen_socket, 5), -1);

    // Caller part

    const int ss = srt_create_group(SRT_GTYPE_BACKUP);
    EXPECT_NE(ss, SRT_ERROR);

    srt_connect_callback(ss, &ConnectCallback, this);

    auto acthr = std::thread([]() {
            sockaddr_any adr;
            cout << "[A] Accepting a connection...\n";
            SRTSOCKET accept_id = srt_accept(g_listen_socket, adr.get(), &adr.len);

            // Expected: group reporting
            EXPECT_NE(accept_id, SRT_INVALID_SOCK);
            EXPECT_NE(accept_id & SRTGROUP_MASK, 0);

            SRT_SOCKGROUPDATA gdata[2];
            SRT_MSGCTRL mc = srt_msgctrl_default;
            mc.grpdata = gdata;
            mc.grpdata_size = 2;
            long long data[1320/8];

            cout << "[A] Receiving 1...\n";
            int ds = srt_recvmsg2(accept_id, (char*)data, sizeof data, (&mc));
            EXPECT_EQ(ds, 8);

            cout << "[A] Receiving 2...\n";
            ds = srt_recvmsg2(accept_id, (char*)data, sizeof data, (&mc));
            EXPECT_EQ(ds, 8);

            // To make it possible that the state is checked before it is closed.
            this_thread::sleep_for(seconds(1));

            cout << "[A] Closing\n";
            srt_close(accept_id);
            cout << "[A] thread finished\n";
    });

    sockaddr_any sa = srt::CreateAddr("127.0.0.1", 4200, AF_INET);

    cout << "Connecting first link weight=0:\n";

    SRT_SOCKGROUPCONFIG cc[2];
    cc[0] = srt_prepare_endpoint(NULL, sa.get(), sa.size());
    cc[0].token = 0;

    int result = srt_connect_group(ss, cc, 1);
    EXPECT_GT(result, 0); // connect with only one element returns socket ID

    // As we have one link, after `srt_connect_group` returns, we have
    // this link now connected. Send one data portion.

    SRT_SOCKGROUPDATA gdata[2];

    long long data = 0x1234123412341234;
    SRT_MSGCTRL mc = srt_msgctrl_default;
    mc.grpdata = gdata;
    mc.grpdata_size = 2;

    cout << "Sending (1)\n";
    // This call should retrieve the group information
    // AFTER the transition has happened
    int sendret = srt_sendmsg2(ss, (char*)&data, sizeof data, (&mc));
    EXPECT_EQ(sendret, int(sizeof data));
    EXPECT_EQ(mc.grpdata_size, size_t(1));
    EXPECT_EQ(gdata[0].memberstate, SRT_GST_RUNNING);

    cout << "Connecting second link weight=1:\n";
    // Now prepare the second connection
    cc[0].token = 1;
    cc[0].weight = 1; // higher than the default 0
    result = srt_connect_group(ss, cc, 1);
    EXPECT_GT(result, 0); // connect with only one element returns socket ID

    // Make sure both links are connected
    size_t psize = 2;
    size_t nwait = 10;
    cout << "Waiting for getting 2 links:\n";
    while (--nwait)
    {
        srt_group_data(ss, gdata, &psize);
        if (psize == 2)
        {
            int l1, l2;
            l1 = gdata[0].memberstate;
            l2 = gdata[1].memberstate;

            if (l1 > SRT_GST_PENDING && l2 > SRT_GST_PENDING)
            {
                cout << "Both up: [0]=" << l1 << " [1]=" << l2 << "\n";
                break;
            }
            else
            {
                cout << "Still link states [0]=" << l1 << " [1]=" << l2 << "\n";
            }
        }
        else
        {
            cout << "Still " << psize << endl;
        }
        this_thread::sleep_for(milliseconds(500));
    }
    EXPECT_NE(nwait, size_t(0));

    // Now send one packet (again)
    mc = srt_msgctrl_default;
    mc.grpdata = gdata;
    mc.grpdata_size = 2;

    cout << "Sending (2)\n";
    // This call should retrieve the group information
    // AFTER the transition has happened
    sendret = srt_sendmsg2(ss, (char*)&data, sizeof data, (&mc));
    EXPECT_EQ(sendret, int(sizeof data));

    // So, let's check which link is in RUNNING state
    // TOKEN value is the index in cc array, and we should
    // also have the weight value there.

    SRT_SOCKGROUPDATA* mane, * backup;
    if (gdata[0].weight == 0)
    {
        backup = &gdata[0];
        mane = &gdata[1];
    }
    else
    {
        mane = &gdata[0];
        backup = &gdata[1];
    }

    cout << "MAIN:[" << mane->token << "] weight=" << mane->weight << endl;
    cout << "BACKUP:[" << backup->token << "] weight=" << backup->weight << endl;

    // Ok, now both links should be running (this state lasts
    // for the "temporary activation" period.
    EXPECT_EQ(mane->memberstate, SRT_GST_RUNNING);
    EXPECT_EQ(backup->memberstate, SRT_GST_RUNNING);

    acthr.join();
    srt_close(ss);
    srt_close(g_listen_socket);
    g_listen_socket = SRT_INVALID_SOCK;
}


// TEST IDEA:
// In this test there is created a working listener socket to
// accept the connection, and we use a Backup-type group with
// two links, but different weights. We connect then two links
// both with weight=1. Then we send a packet to make sure that
// exactly one of them got activated. Then we connect another
// link with weight=0. Then we send a packet again, which should
// not change the link usage. Then we check which link was
// active so far, and we close the socket for that link to make
// it broken, then we wait for having only two links connected.
// Then a packet is sent to activate a link. We expect the link
// with higher weight is activated.
//
// TEST STEPS:
// 1. Create a listener socket.
// 2. Create and setup a group.
// 3. Start the accepting thread
//    A1. accept a connection
//    A2. read one packet from the accepted entity
//    A3. read the second packet from the accepted entity
//    A4. read the third packet from the accepted entity
//    A5. close the listener socket
// 4. Prepare two connections with weight=1 and connect the group
// 5. Send a packet to enforce activation of one link
// 6. Prepare another connection with weight=0 and connect the group
// 7. Wait for having all 3 links connected.
// 8. Send a packet
// 9. Find which link is currently active and close it
// 10. Wait for having only two links.
// 11. Send a packet.
// 12. Find one link active and one idle
// 13. Check if the link with weight=1 is active and the one with weight=0 is idle.
// 14. Close the group.
// 15. Join the thread
TEST(Bonding, BackupPrioritySelection)
{
    using namespace std;
    using namespace std::chrono;
    using namespace srt;

    TestInit srtinit;

    g_nconnected = 0;
    g_nfailed = 0;
    sync::atomic<bool> recvd { false };
    sync::atomic<bool> checks_done { false }; // main has finished inspecting the group state

    // 1.
    sockaddr_any bind_sa = srt::CreateAddr("127.0.0.1", 4200, AF_INET);

    g_listen_socket = srt_create_socket();
    ASSERT_NE(g_listen_socket, SRT_INVALID_SOCK);
    EXPECT_NE(srt_bind(g_listen_socket, bind_sa.get(), bind_sa.size()), -1);
    const int yes = 1;
    srt_setsockflag(g_listen_socket, SRTO_GROUPCONNECT, &yes, sizeof yes);
    EXPECT_NE(srt_listen(g_listen_socket, 5), -1);

    // Caller part
    // 2.
    const int ss = srt_create_group(SRT_GTYPE_BACKUP);
    EXPECT_NE(ss, SRT_ERROR);

    srt_connect_callback(ss, &ConnectCallback, this);

    // Set the group's stability timeout to 1s, otherwise it will
    // declare the links unstable by not receiving ACKs.
    int stabtimeo = 1000;
    srt_setsockflag(ss, SRTO_GROUPMINSTABLETIMEO, &stabtimeo, sizeof stabtimeo);

    //srt_setloglevel(LOG_DEBUG);
    srt::resetlogfa( std::set<int> {
            gslog.id(),
            gmlog.id(),
            cnlog.id()
            });

    sockaddr_any sa = srt::CreateAddr("127.0.0.1", 4200, AF_INET);

    // 3.
    auto acthr = std::thread([&recvd, &checks_done]() {
            sockaddr_any adr;
            cout << "[A1] Accepting a connection...\n";

            // A1
            SRTSOCKET accept_id = srt_accept(g_listen_socket, adr.get(), &adr.len);

            // Expected: group reporting
            EXPECT_NE(accept_id & SRTGROUP_MASK, 0);

            SRT_SOCKGROUPDATA gdata[2];
            SRT_MSGCTRL mc = srt_msgctrl_default;
            mc.grpdata = gdata;
            mc.grpdata_size = 2;
            long long data[1320/8];

            // A2
            cout << "[A2] Receiving 1...\n";
            int ds = srt_recvmsg2(accept_id, (char*)data, sizeof data, (&mc));
            if (ds == -1) { cout << "[A2] ERROR: " << srt_getlasterror(NULL) << " " << srt_getlasterror_str() << endl; }
            EXPECT_EQ(ds, 8);

            // A3
            cout << "[A3] Receiving 2...\n";
            ds = srt_recvmsg2(accept_id, (char*)data, sizeof data, (&mc));
            if (ds == -1) { cout << "[A3] ERROR: " << srt_getlasterror(NULL) << " " << srt_getlasterror_str() << endl; }
            EXPECT_EQ(ds, 8);
            recvd = true;

            // A4
            cout << "[A4] Receiving 3...\n";
            ds = srt_recvmsg2(accept_id, (char*)data, sizeof data, (&mc));
            if (ds == -1) { cout << "[A4] ERROR: " << srt_getlasterror(NULL) << " " << srt_getlasterror_str() << endl; }
            EXPECT_EQ(ds, 8);

            cout << "[A] Waiting for the state checks to finish...\n";
            // The accepted socket must stay open until the main thread has
            // inspected the group state, because closing it changes exactly
            // what is being checked. This used to be a blind 5s sleep, which
            // was the single largest cost of this test.
            {
                const auto giveup = std::chrono::steady_clock::now() + seconds(5);
                while (!checks_done && std::chrono::steady_clock::now() < giveup)
                    this_thread::sleep_for(milliseconds(1));
                EXPECT_TRUE(checks_done);
            }

            // A5
            cout << "[A5] Closing\n";
            srt_close(accept_id);
            cout << "[A] thread finished\n";
    });

    cout << "(4) Connecting first 2 links weight=1:\n";

    SRT_SOCKGROUPCONFIG cc[2];
    cc[0] = srt_prepare_endpoint(NULL, sa.get(), sa.size());
    cc[0].token = 0;
    cc[0].weight = 1;
    cc[1] = srt_prepare_endpoint(NULL, sa.get(), sa.size());
    cc[1].token = 1;
    cc[1].weight = 1;

    // 4.
    int result = srt_connect_group(ss, cc, 2);
    EXPECT_GT(result, 0); // BLOCKING MODE, always returns the socket value

    EXPECT_TRUE(
            ReadyLinks(ss)
            .timeout(2000)
            .interval(100)
            .wait(2)); // wait for 2 links ready

    // As we have one link, after `srt_connect_group` returns, we have
    // this link now connected. Send one data portion.

    SRT_SOCKGROUPDATA gdata[3];

    // We can send now. We know that we have at least one
    // link connected and it already has the same priority
    // as the other.

    //srt_setloglevel(LOG_DEBUG);
    // 5.
    cout << "(5) Sending (1)\n";
    // This call should retrieve the group information
    // AFTER the transition has happened
    long long data = 0x1234123412341234;
    SRT_MSGCTRL mc = srt_msgctrl_default;
    mc.grpdata = gdata;
    mc.grpdata_size = 3;
    memset(gdata, 0, sizeof(gdata));
    int sendret = srt_sendmsg2(ss, (char*)&data, sizeof data, (&mc));
    // In case when this was an error, display the code
    if (sendret == -1) { cout << "[A4] ERROR: " << srt_getlasterror(NULL) << " " << srt_getlasterror_str() << endl; }

    EXPECT_EQ(sendret, int(sizeof data));

    EXPECT_EQ(mc.grpdata_size, size_t(2));

    int state0 = gdata[0].memberstate;
    int state1 = gdata[1].memberstate;

    cout << "States: [0]=" << state0 << " [1]=" << state1 << endl;
    EXPECT_TRUE(state0 == SRT_GST_RUNNING || state1 == SRT_GST_RUNNING);

    // 6.
    cout << "(6) Connecting third link weight=0:\n";
    // Now prepare the third connection
    cc[0] = srt_prepare_endpoint(NULL, (sockaddr*)&sa, sizeof sa);
    cc[0].token = 2;
    cc[0].weight = 0; // higher than the default 0
    result = srt_connect_group(ss, cc, 1);
    EXPECT_GE(result, 0); // ONE connection only - will return socket id

    // Make sure all 3 links are connected
    size_t psize = 3;
    size_t nwait = 500; // x10ms = 5s
    set<SRT_MEMBERSTATUS> states;

    // 7.
    cout << "(7) Waiting for getting 3 links:\n";
    while (--nwait)
    {
        srt_group_data(ss, gdata, &psize);
        if (psize == 3)
        {
            states.clear();
            for (int i = 0; i < 3; ++i)
                states.insert(gdata[i].memberstate);

            if (states.count(SRT_GST_PENDING))
            {
                cout << "Still not all links...\n";
            }
            else
            {
                cout << "All links up\n";
                break;
            }
        }
        else
        {
            cout << "Still " << psize << endl;
        }
        this_thread::sleep_for(milliseconds(10));
    }
    EXPECT_NE(nwait, size_t(0));

    // Now send one packet (again)
    mc = srt_msgctrl_default;
    mc.grpdata = gdata;
    mc.grpdata_size = 3;

    // 8.
    cout << "(8) Sending (2)\n";
    // This call should retrieve the group information
    // AFTER the transition has happened
    sendret = srt_sendmsg2(ss, (char*)&data, sizeof data, (&mc));
    EXPECT_EQ(sendret, int(sizeof data));
    EXPECT_EQ(mc.grpdata_size, size_t(3));

    // So, let's check which link is in RUNNING state
    // TOKEN value is the index in cc array, and we should
    // also have the weight value there.

    SRT_SOCKGROUPDATA* mane = nullptr;

    for (size_t i = 0; i < mc.grpdata_size; ++i)
    {
        if (gdata[i].memberstate == SRT_GST_RUNNING)
        {
            mane = &gdata[i];
            break;
        }
    }

    EXPECT_NE(mane, nullptr);
    EXPECT_EQ(mane->weight, 1);

    // Spin-wait for making sure the reception succeeded before
    // closing: the listener thread must have taken payload 2 (A3) off the
    // activated link before that link is closed.
    // NOTE: do NOT wait for the third reception here - payload 3 is only sent
    // at step (11) below, which would deadlock.
    int ntry = 2000; // x10ms = 20s
    while (!recvd && --ntry)
        this_thread::sleep_for(milliseconds(10));
    EXPECT_NE(ntry, 0);

    cout << "(9) Found activated link: [" << mane->token << "] - closing...\n";

    EXPECT_NE(srt_close(mane->id), -1);

    // Now expect to have only 2 links, wait for it if needed.
    psize = 2;
    nwait = 500; // x10ms = 5s

    cout << "(10) Waiting for ONLY 2 links:\n";
    while (--nwait)
    {
        srt_group_data(ss, gdata, &psize);
        if (psize == 2)
        {
            break;
        }
        else
        {
            cout << "Still " << psize << endl;
        }
        this_thread::sleep_for(milliseconds(10));
    }
    EXPECT_NE(nwait, size_t(0));

    // Now send one packet (again)
    mc = srt_msgctrl_default;
    mc.grpdata = gdata;
    mc.grpdata_size = 2;

    cout << "(11) Sending (3)\n";
    // This call should retrieve the group information
    // AFTER the transition has happened
    sendret = srt_sendmsg2(ss, (char*)&data, sizeof data, (&mc));
    EXPECT_EQ(sendret, int(sizeof data));

    cout << "(sleep)\n";
    // Wait until the temporary activation of the backup link expires and the
    // group settles back on exactly one running link, instead of sleeping a
    // fixed 1s. gdata is refreshed here, so check (12) below reads fresh state.
    {
        const auto giveup = std::chrono::steady_clock::now() + seconds(2);
        for (;;)
        {
            size_t gsize = 2;
            if (srt_group_data(ss, gdata, &gsize) != SRT_ERROR && gsize == 2
                && ((gdata[0].memberstate == SRT_GST_RUNNING && gdata[1].memberstate == SRT_GST_IDLE)
                 || (gdata[1].memberstate == SRT_GST_RUNNING && gdata[0].memberstate == SRT_GST_IDLE)))
                break;

            if (std::chrono::steady_clock::now() >= giveup)
                break;
            this_thread::sleep_for(milliseconds(10));
        }
    }

    mane = nullptr;
    SRT_SOCKGROUPDATA* backup = nullptr;
    cout << "(12) Checking main/backup:";
    int repeat_check = 50;
CheckLinksAgain:
    for (size_t i = 0; i < mc.grpdata_size; ++i)
    {
        cout << "[" << i << "]" << srt::MemberStatusStr(gdata[i].memberstate)
            << " weight=" << gdata[i].weight;
        if (gdata[i].memberstate == SRT_GST_RUNNING)
        {
            cout << " (main) ";
            mane = &gdata[i];
        }
        else
        {
            cout << " (backup) ";
            backup = &gdata[i];
        }
    }
    if (backup == nullptr)
    {
        if (--repeat_check)
        {
            cout << "BACKUP STILL RUNNING. AGAIN\n";
            this_thread::sleep_for(milliseconds(20));
            goto CheckLinksAgain;
        }
    }
    cout << endl;

    EXPECT_NE(mane, nullptr);
    EXPECT_NE(backup, nullptr);
    if (mane && backup)
    {
        EXPECT_EQ(mane->weight, 1);
        EXPECT_EQ(backup->weight, 0);

        cout << "MAIN (expected active):[" << mane->token << "] weight=" << mane->weight << endl;
        cout << "BACKUP (expected idle):[" << backup->token << "] weight=" << backup->weight << endl;

        // Ok, now both links should be running (this state lasts
        // for the "temporary activation" period.
        if (mane) { EXPECT_EQ(mane->memberstate, SRT_GST_RUNNING); }
        if (backup) { EXPECT_EQ(backup->memberstate, SRT_GST_IDLE); }
    }

    // All state checks are done: release [A], which has been holding the
    // accepted socket open for exactly this purpose.
    checks_done = true;

    cout << "Closing receiver thread [A]\n";

    acthr.join();

    srt_close(ss);
    srt_close(g_listen_socket);
    g_listen_socket = SRT_INVALID_SOCK;
}


TEST(Bonding, ApiConfig)
{
    using namespace std;
    SRT_SOCKOPT_CONFIG config;

    string example = "example_long_excessively";

    EXPECT_EQ(srt_config_add(&config, SRTO_BINDTODEVICE, (void*)example.data(), example.size()), 0);
}


// A link joins a group that has been transmitting for a while over another link,
// which in the meantime has gone silent (but is not yet declared broken). The sender
// assigns sequences from the group, so the new link must continue the same sequence
// space, no matter how the receiver side derives its own initial values.
namespace
{
const int RELAY_PORT = 5570, LISTEN_PORT = 5571;
}

static int ListenDelayCallback(void*, SRTSOCKET, int, const struct sockaddr*, const char*)
{
    static std::atomic<int> count {0};
    // Stall the handshake of the second link, so that the group sequence
    // moves away from the ISN that the caller has put into the request.
    if (++count == 2)
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    return 0;
}

TEST(Bonding, JoinRunningGroupSequence)
{
    using namespace std;
    using namespace std::chrono;
    using namespace srt;

    TestInit srtinit;

    SRTSOCKET lsn = srt_create_socket();
    ASSERT_NE(lsn, SRT_INVALID_SOCK);
    const int yes = 1;
    srt_setsockflag(lsn, SRTO_GROUPCONNECT, &yes, sizeof yes);
    srt_listen_callback(lsn, &ListenDelayCallback, NULL);
    srt::sockaddr_any lsa = srt::CreateAddr("127.0.0.1", LISTEN_PORT, AF_INET);
    ASSERT_NE(srt_bind(lsn, lsa.get(), lsa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(lsn, 5), SRT_ERROR);

    UdpLinkRelay breaker(RELAY_PORT, LISTEN_PORT);
    ASSERT_TRUE(breaker.start());

    atomic<bool> finished {false};
    atomic<long> last_received {-1};

    auto rcvthr = thread([&]() {
        srt::sockaddr_any adr;
        SRTSOCKET g = srt_accept(lsn, adr.get(), &adr.len);
        ASSERT_NE(g, SRT_INVALID_SOCK);
        const int tmo = 200;
        srt_setsockflag(g, SRTO_RCVTIMEO, &tmo, sizeof tmo);
        char buf[1500];
        while (!finished)
        {
            SRT_MSGCTRL mc = srt_msgctrl_default;
            int r = srt_recvmsg2(g, buf, sizeof buf, &mc);
            if (r > 0)
                last_received = atol(buf);
        }
        srt_close(g);
    });

    SRTSOCKET grp = srt_create_group(SRT_GTYPE_BROADCAST);
    ASSERT_NE(grp, SRT_INVALID_SOCK);
    // The silent link must stay alive on the sender side during the test.
    const int idle = 25000, conntmo = 30000;
    srt_setsockflag(grp, SRTO_PEERIDLETIMEO, &idle, sizeof idle);
    srt_setsockflag(grp, SRTO_CONNTIMEO, &conntmo, sizeof conntmo);

    srt::sockaddr_any ra = srt::CreateAddr("127.0.0.1", RELAY_PORT, AF_INET);
    SRT_SOCKGROUPCONFIG ca = srt_prepare_endpoint(NULL, ra.get(), ra.size());
    ASSERT_NE(srt_connect_group(grp, &ca, 1), SRT_ERROR);

    long counter = 0;
    auto send_one = [&]() {
        char buf[160] = "";
        snprintf(buf, sizeof buf, "%ld", counter);
        SRT_MSGCTRL mc = srt_msgctrl_default;
        if (srt_sendmsg2(grp, buf, sizeof buf, &mc) != SRT_ERROR)
            ++counter;
        this_thread::sleep_for(milliseconds(10));
    };

    // Run for a while over the first link only.
    for (int i = 0; i < 100; ++i)
        send_one();
    EXPECT_GT(last_received.load(), 0);

    breaker.drop = true;

    // Connect the second link while data are still being sent.
    atomic<bool> joined {false};
    auto connthr = thread([&]() {
        srt::sockaddr_any da = srt::CreateAddr("127.0.0.1", LISTEN_PORT, AF_INET);
        SRT_SOCKGROUPCONFIG cb = srt_prepare_endpoint(NULL, da.get(), da.size());
        EXPECT_NE(srt_connect_group(grp, &cb, 1), SRT_ERROR);
        joined = true;
    });

    while (!joined)
        send_one();
    connthr.join();

    const long sent_at_join = counter;

    // The first link is deaf and is still seen as alive, so only the second one
    // can deliver. Packets sent after the join must arrive well before the
    // first link gets declared broken.
    const auto deadline = steady_clock::now() + seconds(3);
    while (steady_clock::now() < deadline && last_received.load() < sent_at_join + 20)
        send_one();

    EXPECT_GE(last_received.load(), sent_at_join + 20)
        << "Nothing delivered over the link that joined the running group";

    finished = true;
    rcvthr.join();
    srt_close(grp);
    srt_close(lsn);
    breaker.finish();
}

// Backup group: the active link A transmits, link B joins and stays idle, then A
// goes dead. B gets activated and must deliver the whole stream, with no packet
// skipped because of sequence differences between the links.
TEST(Bonding, BackupFailoverNoLoss)
{
    using namespace std;
    using namespace std::chrono;

    srt::TestInit srtinit;

    SRTSOCKET lsn = srt_create_socket();
    ASSERT_NE(lsn, SRT_INVALID_SOCK);
    const int yes = 1;
    srt_setsockflag(lsn, SRTO_GROUPCONNECT, &yes, sizeof yes);
    srt::sockaddr_any lsa = srt::CreateAddr("127.0.0.1", 5573, AF_INET);
    ASSERT_NE(srt_bind(lsn, lsa.get(), lsa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(lsn, 5), SRT_ERROR);

    srt::UdpLinkRelay breaker(5572, 5573);
    ASSERT_TRUE(breaker.start());

    atomic<bool> finished {false};
    vector<long> got;

    auto rcvthr = thread([&]() {
        srt::sockaddr_any adr;
        SRTSOCKET g = srt_accept(lsn, adr.get(), &adr.len);
        ASSERT_NE(g, SRT_INVALID_SOCK);
        const int tmo = 200;
        srt_setsockflag(g, SRTO_RCVTIMEO, &tmo, sizeof tmo);
        char buf[1500];
        while (!finished)
        {
            SRT_MSGCTRL mc = srt_msgctrl_default;
            int r = srt_recvmsg2(g, buf, sizeof buf, &mc);
            if (r > 0)
                got.push_back(atol(buf));
        }
        srt_close(g);
    });

    SRTSOCKET grp = srt_create_group(SRT_GTYPE_BACKUP);
    ASSERT_NE(grp, SRT_INVALID_SOCK);
    const int stab = 500;
    srt_setsockflag(grp, SRTO_GROUPMINSTABLETIMEO, &stab, sizeof stab);

    srt::sockaddr_any ra = srt::CreateAddr("127.0.0.1", 5572, AF_INET);
    srt::sockaddr_any da = srt::CreateAddr("127.0.0.1", 5573, AF_INET);
    SRT_SOCKGROUPCONFIG ca = srt_prepare_endpoint(NULL, ra.get(), ra.size());
    ca.weight = 1;
    ASSERT_NE(srt_connect_group(grp, &ca, 1), SRT_ERROR);

    long counter = 0;
    auto send_one = [&]() {
        char buf[160] = "";
        snprintf(buf, sizeof buf, "%ld", counter);
        SRT_MSGCTRL mc = srt_msgctrl_default;
        if (srt_sendmsg2(grp, buf, sizeof buf, &mc) != SRT_ERROR)
            ++counter;
        this_thread::sleep_for(milliseconds(10));
    };

    for (int i = 0; i < 100; ++i)
        send_one();

    // The second link joins while the first one is transmitting; lower weight keeps it idle.
    SRT_SOCKGROUPCONFIG cb = srt_prepare_endpoint(NULL, da.get(), da.size());
    cb.weight = 0;
    ASSERT_NE(srt_connect_group(grp, &cb, 1), SRT_ERROR);

    for (int i = 0; i < 100; ++i)
        send_one();

    breaker.drop = true;
    const long sent_at_break = counter;

    for (int i = 0; i < 300; ++i)
        send_one();

    this_thread::sleep_for(milliseconds(500));
    finished = true;
    rcvthr.join();

    ASSERT_FALSE(got.empty());
    EXPECT_GT(got.back(), sent_at_break + 100) << "Idle link wasn't activated";
    long missing = 0;
    for (size_t i = 1; i < got.size(); ++i)
        if (got[i] > got[i - 1] + 1)
            missing += got[i] - got[i - 1] - 1;
    EXPECT_EQ(missing, 0) << "Packets skipped over the link switch";

    srt_close(grp);
    srt_close(lsn);
    breaker.finish();
}

// Backup group whose only active link dies and is removed from the sender group, and then
// a new link attaches to the surviving group (the receiver still has the old member).
// The transmission must continue over the new link, and the data that were
// still in the group's sender buffer must not get lost to a sequence mismatch.
// With wait_empty the new link is attached only after the sender group has no members at all.
static void BackupLastLinkReplacedImpl(bool wait_empty, int rport, int dport)
{
    using namespace std;
    using namespace std::chrono;

    srt::TestInit srtinit;

    SRTSOCKET lsn = srt_create_socket();
    ASSERT_NE(lsn, SRT_INVALID_SOCK);
    const int yes = 1;
    srt_setsockflag(lsn, SRTO_GROUPCONNECT, &yes, sizeof yes);
    const int rcv_idle = 30000, lat = 10000;
    srt_setsockflag(lsn, SRTO_PEERIDLETIMEO, &rcv_idle, sizeof rcv_idle);
    srt_setsockflag(lsn, SRTO_RCVLATENCY, &lat, sizeof lat);
    srt::sockaddr_any lsa = srt::CreateAddr("127.0.0.1", dport, AF_INET);
    ASSERT_NE(srt_bind(lsn, lsa.get(), lsa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(lsn, 5), SRT_ERROR);

    srt::UdpLinkRelay breaker(rport, dport);
    ASSERT_TRUE(breaker.start());

    atomic<bool> finished {false};
    vector<long> got;
    atomic<int> accepted {0};

    auto rcvthr = thread([&]() {
        srt::sockaddr_any adr;
        SRTSOCKET g = srt_accept(lsn, adr.get(), &adr.len);
        ASSERT_NE(g, SRT_INVALID_SOCK);
        ++accepted;
        const int tmo = 200;
        srt_setsockflag(g, SRTO_RCVTIMEO, &tmo, sizeof tmo);
        char buf[1500];
        while (!finished)
        {
            SRT_MSGCTRL mc = srt_msgctrl_default;
            int r = srt_recvmsg2(g, buf, sizeof buf, &mc);
            if (r > 0)
                got.push_back(atol(buf));
        }
        srt_close(g);
    });

    SRTSOCKET grp = srt_create_group(SRT_GTYPE_BACKUP);
    ASSERT_NE(grp, SRT_INVALID_SOCK);
    const int stab = 500, idle = 1000;
    srt_setsockflag(grp, SRTO_GROUPMINSTABLETIMEO, &stab, sizeof stab);
    srt_setsockflag(grp, SRTO_PEERIDLETIMEO, &idle, sizeof idle);
    srt_setsockflag(grp, SRTO_PEERLATENCY, &lat, sizeof lat);

    srt::sockaddr_any ra = srt::CreateAddr("127.0.0.1", rport, AF_INET);
    srt::sockaddr_any da = srt::CreateAddr("127.0.0.1", dport, AF_INET);
    SRT_SOCKGROUPCONFIG ca = srt_prepare_endpoint(NULL, ra.get(), ra.size());
    ASSERT_NE(srt_connect_group(grp, &ca, 1), SRT_ERROR);

    long counter = 0;
    auto send_one = [&]() {
        char buf[160] = "";
        snprintf(buf, sizeof buf, "%ld", counter);
        SRT_MSGCTRL mc = srt_msgctrl_default;
        if (srt_sendmsg2(grp, buf, sizeof buf, &mc) != SRT_ERROR)
            ++counter;
        this_thread::sleep_for(milliseconds(10));
    };
    auto members = [&]() {
        SRT_SOCKGROUPDATA gd[4]; size_t n = 4;
        srt_group_data(grp, gd, &n);
        size_t alive = 0;
        for (size_t i = 0; i < n && i < 4; ++i)
            if (gd[i].memberstate != SRT_GST_BROKEN)
                ++alive;
        return alive;
    };

    for (int i = 0; i < 100; ++i)
        send_one();

    breaker.drop = true;
    const long sent_at_break = counter;

    // Keep sending until the sender has removed the dead link.
    const auto t0 = steady_clock::now();
    const auto limit = t0 + seconds(20);
    while (members() > 0 && steady_clock::now() < limit)
        send_one();
    cout << "Members after break: " << members() << " sent(counter)=" << counter << " after ms " << duration_cast<milliseconds>(steady_clock::now() - t0).count() << endl;
    ASSERT_EQ(members(), 0u) << "Dead link not detected on the sender side";

    if (wait_empty)
    {
        size_t listed = 1;
        for (int i = 0; i < 300 && listed > 0; ++i)
        {
            SRT_SOCKGROUPDATA gd[4]; size_t n = 4;
            srt_group_data(grp, gd, &n);
            listed = n;
            if (listed > 0)
                send_one();
        }
        cout << "Members listed before join: " << listed << " sent(counter)=" << counter << endl;
        ASSERT_EQ(listed, 0u) << "Dead link not removed from the sender group";
    }

    SRT_SOCKGROUPCONFIG cb = srt_prepare_endpoint(NULL, da.get(), da.size());
    int cres = srt_connect_group(grp, &cb, 1);
    ASSERT_NE(cres, SRT_ERROR) << srt_getlasterror_str();
    const long sent_at_join = counter;

    for (int i = 0; i < 200; ++i)
        send_one();

    // Wait out the latency before the last packets are delivered.
    this_thread::sleep_for(milliseconds(lat + 2000));
    finished = true;
    rcvthr.join();

    long missing = 0, first_gap_at = -1;
    for (size_t i = 1; i < got.size(); ++i)
    {
        if (got[i] > got[i - 1] + 1)
        {
            missing += got[i] - got[i - 1] - 1;
            if (first_gap_at == -1)
                first_gap_at = got[i - 1];
        }
    }
    cout << "break at " << sent_at_break << " join at " << sent_at_join << " last got " << (got.empty() ? -1 : got.back())
         << " missing " << missing << " first gap after " << first_gap_at << " accepted " << accepted << endl;

    ASSERT_FALSE(got.empty());
    EXPECT_GT(got.back(), sent_at_join + 100) << "Transmission didn't continue over the new link";
    EXPECT_EQ(missing, 0) << "Packets skipped";

    srt_close(grp);
    srt_close(lsn);
    breaker.finish();
}
TEST(Bonding, BackupLastLinkReplaced)
{
    BackupLastLinkReplacedImpl(false, 5574, 5575);
}

TEST(Bonding, BackupLastLinkReplacedEmptyGroup)
{
    BackupLastLinkReplacedImpl(true, 5576, 5577);
}

namespace srt
{
// Access to CUDTUnited internals for the group identity tests.
struct TestGroupIdentity
{
    static CUDTUnited& glob() { return CUDT::uglobal(); }

    static CUDTGroup* group(SRTSOCKET id)
    {
        CUDTUnited& g = glob();
        sync::SharedLock lk (g.m_GlobControlLock);
        CUDTUnited::groups_t::iterator i = g.m_Groups.find(id);
        return i == g.m_Groups.end() ? NULL : i->second;
    }

    static CUDTGroup* findPeer(SRTSOCKET peer, uint64_t instance)
    {
        CUDTUnited& g = glob();
        sync::ExclusiveLock lk (g.m_GlobControlLock);
        return g.findPeerGroup_LOCKED(peer, instance);
    }

    // Simulate the state after all socket IDs were used once.
    static void forceRollover(SRTSOCKET next_after)
    {
        CUDTUnited& g = glob();
        sync::ScopedLock lk (g.m_IDLock);
        g.m_SocketIDGenerator = int32_t(next_after & ~SRTGROUP_MASK) + 1;
        g.m_SocketIDGenerator_init = 0;
    }

    static void getGenerator(int32_t& w_gen, int32_t& w_init)
    {
        CUDTUnited& g = glob();
        sync::ScopedLock lk (g.m_IDLock);
        w_gen = g.m_SocketIDGenerator;
        w_init = g.m_SocketIDGenerator_init;
    }

    static void setGenerator(int32_t gen, int32_t init)
    {
        CUDTUnited& g = glob();
        sync::ScopedLock lk (g.m_IDLock);
        g.m_SocketIDGenerator = gen;
        g.m_SocketIDGenerator_init = init;
    }
};
}

// After the socket ID generator rolls over, IDs in use must be skipped,
// and creating a group (done with m_GlobControlLock held) must not deadlock.
TEST(Bonding, IdGeneratorRollover)
{
    using srt::TestGroupIdentity;
    srt::TestInit srtinit;

    int32_t saved_gen = 0, saved_init = 0;
    TestGroupIdentity::getGenerator((saved_gen), (saved_init));

    MAKE_UNIQUE_SOCK(sock1, "Sock1", srt_create_socket());
    MAKE_UNIQUE_SOCK(group1, "Grp1", srt_create_group(SRT_GTYPE_BROADCAST));

    TestGroupIdentity::forceRollover(sock1);
    MAKE_UNIQUE_SOCK(sock2, "Sock2", srt_create_socket());
    EXPECT_NE(sock2, SRT_INVALID_SOCK);
    EXPECT_NE(sock2, sock1);

    TestGroupIdentity::forceRollover(group1);
    MAKE_UNIQUE_SOCK(group2, "Grp2", srt_create_group(SRT_GTYPE_BROADCAST));
    EXPECT_NE(group2, SRT_INVALID_SOCK);
    EXPECT_NE(group2, group1);
    EXPECT_EQ(group2 & SRTGROUP_MASK, SRTGROUP_MASK);

    // Restore the "not rolled over" state, but keep the current position
    // so that IDs of the sockets just closed aren't reused.
    int32_t cur_gen = 0, cur_init = 0;
    TestGroupIdentity::getGenerator((cur_gen), (cur_init));
    TestGroupIdentity::setGenerator(cur_gen, saved_init);
}

// Groups from different applications may have the same ID; the listener
// must distinguish them by the peer's instance ID.
TEST(Bonding, PeerGroupInstanceMatch)
{
    using srt::TestGroupIdentity;
    using srt::CUDTGroup;
    srt::TestInit srtinit;

    EXPECT_NE(TestGroupIdentity::glob().instanceID(), uint64_t(0));

    MAKE_UNIQUE_SOCK(group1, "Grp1", srt_create_group(SRT_GTYPE_BROADCAST));
    MAKE_UNIQUE_SOCK(group2, "Grp2", srt_create_group(SRT_GTYPE_BROADCAST));

    CUDTGroup* g1 = TestGroupIdentity::group(group1);
    CUDTGroup* g2 = TestGroupIdentity::group(group2);
    ASSERT_NE(g1, (CUDTGroup*)NULL);
    ASSERT_NE(g2, (CUDTGroup*)NULL);

    const SRTSOCKET peer = SRTSOCKET(0x12345 | SRTGROUP_MASK);
    const uint64_t inst_a = 0x1122334455667788ULL, inst_b = 0x8877665544332211ULL;
    g1->set_peerid(peer).set_peerInstanceID(inst_a);
    g2->set_peerid(peer).set_peerInstanceID(inst_b);

    EXPECT_EQ(TestGroupIdentity::findPeer(peer, inst_a), g1);
    EXPECT_EQ(TestGroupIdentity::findPeer(peer, inst_b), g2);
    // Unknown instance (older peer) doesn't match groups with a known instance
    EXPECT_EQ(TestGroupIdentity::findPeer(peer, 0), (CUDTGroup*)NULL);

    g2->set_peerInstanceID(0);
    EXPECT_EQ(TestGroupIdentity::findPeer(peer, 0), g2);

    g1->set_peerid(SRT_INVALID_SOCK).set_peerInstanceID(0);
    g2->set_peerid(SRT_INVALID_SOCK);
}

// The instance ID is exchanged in the handshake and set on both groups.
TEST(Bonding, PeerGroupInstanceExchange)
{
    using namespace srt;
    using namespace hvu;

    srt::TestInit srtinit;

    MAKE_UNIQUE_SOCK(lsn, "Listener", srt_create_socket());
    MAKE_UNIQUE_SOCK(grp, "GrpCaller", srt_create_group(SRT_GTYPE_BROADCAST));

    int allow = 1;
    ASSERT_NE(srt_setsockflag(lsn, SRTO_GROUPCONNECT, &allow, sizeof allow), SRT_ERROR);

    sockaddr_any sa = srt::CreateAddr("127.0.0.1", 5555, AF_INET);
    ASSERT_NE(srt_bind(lsn, sa.get(), sa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(lsn, 5), SRT_ERROR);

    std::vector<SRT_SOCKGROUPCONFIG> targets;
    targets.push_back(PrepareEndpoint("127.0.0.1", 5555));
    targets.push_back(PrepareEndpoint("127.0.0.1", 5555));

    ASSERT_NE(srt_connect_group(grp, targets.data(), (int)targets.size()), SRT_INVALID_SOCK);

    sockaddr_any revsa;
    MAKE_UNIQUE_SOCK(gs, "GrpAccepted", srt_accept(lsn, revsa.get(), &revsa.len));
    ASSERT_NE(gs, SRT_INVALID_SOCK);
    ASSERT_EQ(gs & SRTGROUP_MASK, SRTGROUP_MASK);

    CUDTGroup* caller = TestGroupIdentity::group(grp);
    CUDTGroup* mirror = TestGroupIdentity::group(gs);
    ASSERT_NE(caller, (CUDTGroup*)NULL);
    ASSERT_NE(mirror, (CUDTGroup*)NULL);

    // Both sides are in the same application here.
    const uint64_t self = TestGroupIdentity::glob().instanceID();
    EXPECT_EQ(caller->peerid(), gs);
    EXPECT_EQ(caller->peerInstanceID(), self);
    EXPECT_EQ(mirror->peerid(), grp);
    EXPECT_EQ(mirror->peerInstanceID(), self);

    // Both connections must be in the same mirror group.
    SRT_SOCKGROUPDATA gdata[4];
    size_t len = 4;
    ReadyLinks(gs).timeout(2000).interval(100).wait(2);
    ASSERT_NE(srt_group_data(gs, gdata, &len), SRT_ERROR);
    EXPECT_EQ(len, size_t(2));
}

// A caller group bound to a peer group of the same ID, but from a different
// application instance, must be rebound when no live member is bound to it.
TEST(Bonding, PeerGroupInstanceRebind)
{
    using namespace std;
    using namespace std::chrono;
    using namespace srt;

    TestInit srtinit;

    MAKE_UNIQUE_SOCK(lsn, "Listener", srt_create_socket());
    MAKE_UNIQUE_SOCK(grp, "GrpCaller", srt_create_group(SRT_GTYPE_BROADCAST));

    int allow = 1;
    ASSERT_NE(srt_setsockflag(lsn, SRTO_GROUPCONNECT, &allow, sizeof allow), SRT_ERROR);
    sockaddr_any sa = srt::CreateAddr("127.0.0.1", 5579, AF_INET);
    ASSERT_NE(srt_bind(lsn, sa.get(), sa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(lsn, 5), SRT_ERROR);

    SRT_SOCKGROUPCONFIG cfg = srt_prepare_endpoint(NULL, sa.get(), sa.size());
    ASSERT_NE(srt_connect_group(grp, &cfg, 1), SRT_INVALID_SOCK) << srt_getlasterror_str();

    sockaddr_any revsa;
    MAKE_UNIQUE_SOCK(gs, "GrpAccepted", srt_accept(lsn, revsa.get(), &revsa.len));

    CUDTGroup* caller = TestGroupIdentity::group(grp);
    ASSERT_NE(caller, (CUDTGroup*)NULL);
    const uint64_t self = TestGroupIdentity::glob().instanceID();
    ASSERT_EQ(caller->peerid(), gs);
    ASSERT_EQ(caller->peerInstanceID(), self);

    // Remove the caller's links, keeping the mirror group alive.
    SRT_SOCKGROUPDATA gd[4];
    size_t nmembers = 4;
    ASSERT_NE(srt_group_data(grp, gd, &nmembers), SRT_ERROR);
    for (size_t i = 0; i < nmembers; ++i)
        srt_close(gd[i].id);

    for (int i = 0; i < 200 && nmembers > 0; ++i)
    {
        nmembers = 4;
        srt_group_data(grp, gd, &nmembers);
        if (nmembers > 0)
            this_thread::sleep_for(milliseconds(50));
    }
    ASSERT_EQ(nmembers, 0u);

    // Pretend the group was bound to a peer group of the same ID in another application.
    const uint64_t other = self ^ 0x5A5A5A5A5A5A5A5AULL;
    caller->set_peerInstanceID(other);

    ASSERT_NE(srt_connect_group(grp, &cfg, 1), SRT_INVALID_SOCK) << srt_getlasterror_str();
    EXPECT_EQ(caller->peerid(), gs);
    EXPECT_EQ(caller->peerInstanceID(), self);
}
// The listener closes the accepted group (as it would happen when the listener
// application is restarted), so the peer group of the caller's group is gone.
// The caller's group, once all its links are gone, must be able to connect again
// and be bound to the new mirror group on the listener side.
static void ReconnectAfterPeerGroupRecreatedImpl(SRT_GROUP_TYPE gtype, int port)
{
    using namespace std;
    using namespace std::chrono;

    srt::TestInit srtinit;

    SRTSOCKET lsn = srt_create_socket();
    ASSERT_NE(lsn, SRT_INVALID_SOCK);
    const int yes = 1;
    srt_setsockflag(lsn, SRTO_GROUPCONNECT, &yes, sizeof yes);
    srt::sockaddr_any sa = srt::CreateAddr("127.0.0.1", port, AF_INET);
    ASSERT_NE(srt_bind(lsn, sa.get(), sa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(lsn, 5), SRT_ERROR);

    SRTSOCKET grp = srt_create_group(gtype);
    ASSERT_NE(grp, SRT_INVALID_SOCK);
    const int tmo = 1000;
    srt_setsockflag(grp, SRTO_RCVTIMEO, &tmo, sizeof tmo);

    // Send a few messages and check that at least the first one arrives.
    auto transmit = [](SRTSOCKET from, SRTSOCKET to, const char* text) {
        char buf[1500];
        for (int i = 0; i < 5; ++i)
        {
            if (srt_sendmsg(from, text, int(strlen(text)) + 1, -1, true) == SRT_ERROR)
                return string("send: ") + srt_getlasterror_str();
        }
        const int r = srt_recvmsg(to, buf, sizeof buf);
        if (r == SRT_ERROR)
            return string("recv: ") + srt_getlasterror_str();
        return string(buf, strnlen(buf, r));
    };

    SRT_SOCKGROUPCONFIG cfg = srt_prepare_endpoint(NULL, sa.get(), sa.size());
    ASSERT_NE(srt_connect_group(grp, &cfg, 1), SRT_ERROR) << srt_getlasterror_str();

    srt::sockaddr_any adr;
    SRTSOCKET acc1 = srt_accept(lsn, adr.get(), &adr.len);
    ASSERT_NE(acc1, SRT_INVALID_SOCK);
    srt_setsockflag(acc1, SRTO_RCVTIMEO, &tmo, sizeof tmo);

    EXPECT_EQ(transmit(grp, acc1, "first"), "first");

    // Drop the mirror group on the listener side.
    EXPECT_NE(srt_close(acc1), SRT_ERROR);

    // Wait until the caller's group has no members.
    size_t nmembers = 1;
    for (int i = 0; i < 200 && nmembers > 0; ++i)
    {
        SRT_SOCKGROUPDATA gd[4];
        nmembers = 4;
        srt_group_data(grp, gd, &nmembers);
        if (nmembers > 0)
            this_thread::sleep_for(milliseconds(50));
    }
    ASSERT_EQ(nmembers, 0u) << "Broken link not removed from the caller group";

    // The listener now creates a new mirror group with a different ID.
    ASSERT_NE(srt_connect_group(grp, &cfg, 1), SRT_ERROR) << srt_getlasterror_str();

    SRTSOCKET acc2 = srt_accept(lsn, adr.get(), &adr.len);
    ASSERT_NE(acc2, SRT_INVALID_SOCK);
    srt_setsockflag(acc2, SRTO_RCVTIMEO, &tmo, sizeof tmo);

    EXPECT_EQ(transmit(grp, acc2, "second"), "second");
    EXPECT_EQ(transmit(acc2, grp, "back"), "back");

    srt_close(acc2);
    srt_close(grp);
    srt_close(lsn);
}

TEST(Bonding, ReconnectAfterPeerGroupRecreated)
{
    ReconnectAfterPeerGroupRecreatedImpl(SRT_GTYPE_BROADCAST, 5578);
}

// The Backup group keeps the unacknowledged messages in its own sender buffer.
// Those scheduled for the old peer group must not be resent to the new one.
TEST(Bonding, ReconnectAfterPeerGroupRecreatedBackup)
{
    ReconnectAfterPeerGroupRecreatedImpl(SRT_GTYPE_BACKUP, 5580);
}

// Issue #3292: srt_cleanup() called with groups still open, including a group
// with a running TSBPD thread, must close them all and return without hanging.
TEST(Bonding, CleanupWithOpenGroups)
{
    using namespace std;
    using namespace std::chrono;
    using namespace srt;

    ASSERT_GE(srt_startup(), 0);

    const int port = 5581;
    SRTSOCKET lsn = srt_create_socket();
    ASSERT_NE(lsn, SRT_INVALID_SOCK);
    const int yes = 1;
    srt_setsockflag(lsn, SRTO_GROUPCONNECT, &yes, sizeof yes);
    srt::sockaddr_any sa = srt::CreateAddr("127.0.0.1", port, AF_INET);
    ASSERT_NE(srt_bind(lsn, sa.get(), sa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(lsn, 5), SRT_ERROR);

    SRTSOCKET grp = srt_create_group(SRT_GTYPE_BROADCAST);
    ASSERT_NE(grp, SRT_INVALID_SOCK);
    const int tmo = 1000;
    srt_setsockflag(grp, SRTO_RCVTIMEO, &tmo, sizeof tmo);

    SRT_SOCKGROUPCONFIG cfg = srt_prepare_endpoint(NULL, sa.get(), sa.size());
    ASSERT_NE(srt_connect_group(grp, &cfg, 1), SRT_ERROR) << srt_getlasterror_str();

    srt::sockaddr_any adr;
    SRTSOCKET acc = srt_accept(lsn, adr.get(), &adr.len);
    ASSERT_NE(acc, SRT_INVALID_SOCK);
    srt_setsockflag(acc, SRTO_RCVTIMEO, &tmo, sizeof tmo);

    // Receiving data starts the TSBPD thread of the accepted group.
    const char text[] = "data";
    for (int i = 0; i < 5; ++i)
        ASSERT_NE(srt_sendmsg(grp, text, sizeof text, -1, true), SRT_ERROR) << srt_getlasterror_str();
    char buf[1500];
    ASSERT_EQ(srt_recvmsg(acc, buf, sizeof buf), int(sizeof text)) << srt_getlasterror_str();

    // Nothing is closed by the application. Run cleanup in a separate
    // thread so that a hang is reported as a failure.
    promise<SRTSTATUS> done;
    future<SRTSTATUS> result = done.get_future();
    thread cleaner([&done]() { done.set_value(srt_cleanup()); });

    if (result.wait_for(seconds(5)) != future_status::ready)
    {
        cleaner.detach();
        FAIL() << "srt_cleanup() did not return in 5 seconds";
    }
    cleaner.join();
    EXPECT_NE(result.get(), SRT_ERROR);

    EXPECT_EQ(TestGroupIdentity::group(grp), (CUDTGroup*)NULL);
    EXPECT_EQ(TestGroupIdentity::group(acc), (CUDTGroup*)NULL);
}
