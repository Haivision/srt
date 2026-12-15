#ifndef INC_SRT_TESTENV_H
#define INC_SRT_TESTENV_H

#include <string>
#include <vector>
#include <map>
#include <stdexcept>
#include <atomic>
#include <thread>
#include <functional>
#include "gtest/gtest.h"

#include "platform_sys.h"
#include "sync.h"

namespace srt
{
class TestEnv: public testing::Environment
{
public:
    static TestEnv* me;
    std::vector<std::string> args;
    std::map<std::string, std::vector<std::string>> argmap;

    explicit TestEnv(int argc, char** argv)
        : args(argv+1, argv+argc)
    {
        if (me)
            throw std::invalid_argument("singleton");

        me = this;
        FillArgMap();
    }

    void FillArgMap();

    bool OptionPresent(const std::string& key)
    {
        return argmap.count(key) > 0;
    }

    std::string OptionValue(const std::string& key);

    // Specific test environment options
    // All must be static, return bool. Arguments allowed.
    // The name must start with Allowed_.
    static bool Allowed_IPv6();

    template<typename... Args>
    static bool Allowed_Platform(const std::string& first, const Args&... follow)
    {
        if (first == SRT_TEST_SYSTEM_NAME)
            return true;
        return Allowed_Platform(follow...);
    }

    static bool Allowed_Platform() { return false; }

#ifdef ENABLE_BONDING
    static bool Allowed_Bonding() { return true; }
#else
    static bool Allowed_Bonding() { return false; }
#endif
};

#define SRTST_REQUIRES(feature,...) if (!srt::TestEnv::Allowed_##feature(__VA_ARGS__)) { return; }


class TestInit
{
public:
    int ninst;

    static void start(int& w_retstatus);
    static void stop();

    TestInit()
    {
        start((ninst));
        HandlePerTestOptions();
    }
    ~TestInit() { stop(); }

    void HandlePerTestOptions();

};

class UniqueSocket
{
    std::atomic<int32_t> sock;
    std::string lab, f;
    int l;

public:
    UniqueSocket(int32_t s, const char* label, const char* file, int line): sock(s)
    {
        if (s == -1)
            throw std::invalid_argument("Invalid socket");
        lab = label;
        f = file;
        l = line;
    }

#define MAKE_UNIQUE_SOCK(name, label, expr) srt::UniqueSocket name (expr, label, __FILE__, __LINE__)

    UniqueSocket(): sock(-1), l(0)
    {
    }

    void close();
    ~UniqueSocket();

    operator int32_t() const
    {
        return sock;
    }

    std::atomic<int32_t>& ref() { return sock; }

    int32_t get() const { return sock; }

    /*
       IF NEEDED, MOVE to test_main.cpp
    UniqueSocket& operator=(int32_t s)
    {
        if (sock == s)
            return;
        srt_close(sock);
        sock = s;
    }
    */
};

class Test: public testing::Test
{
    std::unique_ptr<TestInit> init_holder;
public:

    virtual void setup() = 0;
    virtual void teardown() = 0;

    void SetUp() override final
    {
        init_holder.reset(new TestInit);
        setup();
    }

    void TearDown() override final
    {
        teardown();
        init_holder.reset();
    }
};

class CUDT;
class CPacket;
struct CSndPacket;
struct CUnit;
class CUDTSocket;
struct SendScheduler;

class TestMockCUDT
{
public:
    CUDT* core;

    TestMockCUDT() : core(NULL) {}

    bool setSocket(int32_t socket);

    // This is used in TestFEC; leaving with a single forwarder 
    // to keep the test as is. The class can be as well extended.
    bool checkApplyFilterConfig(const std::string& s);

    bool processSrtMsg(const srt::CPacket *ctrlpkt);
    int rcvKmState();
    CUDTSocket* locateSocket(int32_t s);

    void processCtrlAck(const CPacket& pkt, const sync::steady_clock::time_point& t);
    int flowWindowSize() const;
    int32_t sndFlowWindowEdge() const;
    int64_t lastSendSrctime() const;
    void setFlowWindowSize(int v);
    void setSendWindows(int flow_window, int congestion_window);
    bool initialKeyRefreshPending() const;
#ifdef SRT_ENABLE_ENCRYPTION
    void stopWorkers();
    bool prepareInitialKeyRefresh(CPacket& w_previous_response);
    bool startInitialKeyRefresh(CPacket& response);
    bool packScheduledData(int32_t seqno, CSndPacket& packet);
    int packUnscheduledData(CSndPacket& packet, sync::steady_clock::time_point& nexttime);
    SendScheduler& sendScheduler();
#endif
};

struct sockaddr_any CreateAddr(const std::string& name, unsigned short port, int pref_family);

// A UDP relay between two local ports that can cut, filter or delay the
// traffic. Cutting simulates a link that goes silent without being closed
// (as opposed to srt_close() on a socket).
//
// How to use:
// 1. Create the relay: UdpLinkRelay relay(relay_port, listener_port);
//    It forwards datagrams between 127.0.0.1:relay_port and 127.0.0.1:listener_port.
// 2. Call relay.start() (check the result). This binds the ports and spawns
//    the forwarding thread.
// 3. Have the SRT caller connect to 127.0.0.1:relay_port instead of the
//    listener's port. The listener binds to listener_port as usual. The relay
//    remembers the caller's address from the last datagram it received.
// 4. Set relay.drop = true to discard all traffic in both directions (the
//    link looks dead to both peers); set it back to false to restore it.
// 5. Call relay.finish() at the end of the test to stop the thread and
//    close the sockets. Do it before the SRT sockets are destroyed if the
//    test must not generate extra traffic.
// 6. Optionally set relay.filter before start() to inspect, modify or drop
//    individual datagrams (return false to drop). This can be used, for example,
//    to simulate random packet loss.
// 7. Optionally set relay.delay_us to delay every datagram by this time in
//    each direction (so the RTT grows by twice this value). It can be changed
//    at any time; datagrams already queued keep their delay. Datagrams queued
//    when drop is set are discarded.
//
// It relays one caller only (the latest sender to the relay port wins).
class UdpLinkRelay
{
#ifdef _WIN32
    typedef SOCKET sock_t;
#else
    typedef int sock_t;
#endif

    sock_t m_front, m_back;
    int m_relay_port, m_target_port;
    std::thread m_thread;

    static void closeSock(sock_t s)
    {
#ifdef _WIN32
        ::closesocket(s);
#else
        ::close(s);
#endif
    }

    void run();

public:
    std::atomic<bool> drop;  // set to true to discard all traffic
    std::atomic<int> delay_us; // one-way delay applied in each direction
    std::atomic<bool> stop;  // set by finish()

    // Called in the relay thread for every datagram passed in either direction
    // (to_caller == true for those sent by the listener side). It may modify
    // the datagram in place. Return false to drop it.
    std::function<bool(char* data, int size, bool to_caller)> filter;

    UdpLinkRelay(int relay_port, int target_port)
        : m_front(0), m_back(0), m_relay_port(relay_port), m_target_port(target_port), drop(false), delay_us(0), stop(false)
    {
    }

    ~UdpLinkRelay()
    {
        if (m_thread.joinable())
            finish();
    }

    // Returns false if the sockets couldn't be bound.
    bool start();

    void finish();
};

} //namespace srt

#endif
