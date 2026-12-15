/*
 * SRT - Secure, Reliable, Transport
 * Copyright (c) 2018 Haivision Systems Inc.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 */

/*****************************************************************************
Copyright (c) 2001 - 2011, The Board of Trustees of the University of Illinois.
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are
met:

* Redistributions of source code must retain the above
  copyright notice, this list of conditions and the
  following disclaimer.

* Redistributions in binary form must reproduce the
  above copyright notice, this list of conditions
  and the following disclaimer in the documentation
  and/or other materials provided with the distribution.

* Neither the name of the University of Illinois
  nor the names of its contributors may be used to
  endorse or promote products derived from this
  software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS
IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR
CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*****************************************************************************/

/*****************************************************************************
written by
   Yunhong Gu, last updated 02/28/2012
modified by
   Haivision Systems Inc.
*****************************************************************************/


#ifndef INC_SRT_CORE_H
#define INC_SRT_CORE_H

#include <deque>
#include <sstream>
#include "srt.h"
#include "common.h"
#include "list.h"
#include "buffer_snd.h"
#include "buffer_rcv.h"
#include "window.h"
#include "packet.h"
#include "channel.h"
#include "cache.h"
#include "queue.h"
#include "handshake.h"
#include "congctl.h"
#include "packetfilter.h"
#include "schedule_snd.h"
#include "socketconfig.h"
#include "utilities.h"

#include "stats.h"

#include <haicrypt.h>

#ifndef SRT_ENABLE_FREQUENT_LOG_TRACE
#define SRT_ENABLE_FREQUENT_LOG_TRACE 0
#endif

namespace srt {

// TODO: Probably a better rework for that can be done - this can be
// turned into a serializable structure, just like it's done for CHandShake.
enum AckDataItem
{
    // NOTE: ACKD_TOTAL_SIZE_* fields define version-dependent values:
    // - Original UDT, always present (total size: ACKD_TOTAL_SIZE_SMALL):
    ACKD_RCVLASTACK       = 0,
    ACKD_RTT              = 1,
    ACKD_RTTVAR           = 2,
    ACKD_BUFFERLEFT       = 3,
    ACKD_TOTAL_SIZE_SMALL = 4,  // Size of the Small ACK, packet length = 16.

    // - Additional UDT fields, not always attached:
    // Extra fields for Full ACK.
    ACKD_RCVSPEED           = 4,
    ACKD_BANDWIDTH          = 5,
    ACKD_TOTAL_SIZE_UDTBASE = 6,  // Packet length = 24.

    // Extra stats since SRT v1.0.1.
    ACKD_RCVRATE           = 6,
    ACKD_TOTAL_SIZE_VER101 = 7,  // Packet length = 28.

    // Only in SRT v1.0.2.
    ACKD_XMRATE_VER102_ONLY     = 7,
    ACKD_TOTAL_SIZE_VER102_ONLY = 8,  // Packet length = 32.

    ACKD_TOTAL_SIZE = ACKD_TOTAL_SIZE_VER102_ONLY  // The maximum known ACK length is 32 bytes.
};
const size_t ACKD_FIELD_SIZE = sizeof(int32_t);

enum GroupDataItem
{
    GRPD_GROUPID,
    GRPD_GROUPDATA,

    GRPD_E_SIZE
};

const size_t GRPD_MIN_SIZE = 2; // ID and GROUPTYPE as backward compat

const size_t GRPD_FIELD_SIZE = sizeof(int32_t);

enum SeqPairItems
{
    SEQ_BEGIN = 0, SEQ_END = 1, SEQ_SIZE = 2
};



class CCryptoControl;

class CLastSend
{
    friend class CUDT;
    sync::AtomicClock<sync::steady_clock> m_tsSendTime;

    // Statistical data, reset when sending ACKACK
    sync::AtomicClock<sync::steady_clock> m_tsBeginTime;
    sync::atomic<uint16_t> m_uNumberPackets;
    sync::atomic<uint16_t> m_uNumberBytes;
    uint32_t m_uBytesPerSecond;

public:

    CLastSend(): m_uNumberPackets(0), m_uNumberBytes(0)
    {
    }

    sync::steady_clock::time_point time() const { return m_tsSendTime; }

    void collect(const sync::steady_clock::time_point& tm)
    {
        using namespace sync;

        steady_clock::time_point old = m_tsBeginTime;
        m_tsBeginTime.store(m_tsSendTime.load());

        uint64_t forespan = 0;
        if (!is_zero(old))
        {
            steady_clock::duration diff = m_tsBeginTime.load() - old;
            uint64_t basesize = m_uNumberBytes * 1000 * 1000;
            uint64_t basetime = count_microseconds(diff);
            if (basetime) // prevent division by 0
            {
                m_uBytesPerSecond = basesize / basetime;
                forespan = 5;
            }
        }
        else
        {
            m_uBytesPerSecond = 0;
        }
        m_tsSendTime = tm;
        m_uNumberBytes = 4;
        m_uNumberPackets = 1;

        steady_clock::duration diff = tm - m_tsBeginTime.load();
        uint64_t basesize = m_uNumberBytes * 1000 * 1000;
        uint64_t basetime = count_microseconds(diff);
        if (basetime) // prevent division by 0
            m_uBytesPerSecond = (forespan * m_uBytesPerSecond + (basesize / basetime))/(forespan + 1);
    }

    void update(const sync::steady_clock::time_point& tm, uint32_t bytes, uint32_t npackets = 1)
    {
        m_tsSendTime = tm;
        m_uNumberBytes += +bytes;
        m_uNumberPackets += +npackets;
        // Do not calculate speed here. Do it on reset only.
    }
};

class CSendPipeManager
{
    friend class CUDT;
    typedef sync::steady_clock::time_point time_point;
    typedef sync::steady_clock::duration duration;

    //sync::Mutex m_Lock;
    sync::atomic<int32_t> m_iSchedSeqNo; // SEQNO up to which regular packets were scheduled
    int32_t m_iBufferedSeqNo; // SEQNO up to which there are packets in the sender buffer

    sync::AtomicClock<sync::steady_clock> m_tsTime;

    int m_tdAverageDeviation_us;

public:

    static const int SCHEDULE_FORFEIT_LIMIT_MS = 500;

    CSendPipeManager():
        m_iSchedSeqNo(SRT_SEQNO_NONE),
        m_tsTime()
    {
    }

    sync::steady_clock::time_point lastTime() const { return m_tsTime.load(); }
    int32_t lastSchedSeq() const { return m_iSchedSeqNo; }

    bool lazyStart(int32_t seqno, const sync::steady_clock::time_point& tm)
    {
        if (m_iSchedSeqNo == SRT_SEQNO_NONE)
        {
            m_iSchedSeqNo = seqno;
            m_tsTime = tm;

            return true;
        }

        return false;
    }

    // This should not happen, kinda sanity check
    bool updateFirst(const sync::steady_clock::time_point& currtime)
    {
        if (is_zero(m_tsTime) || currtime - m_tsTime.load() > sync::seconds_from(1))
        {
            m_tsTime = currtime;
            return true;
        }
        return false;
    }

    // Record the time at which the packet is really going to be sent,
    // if it differs from the time computed by updateNext().
    void setActualSendTime(const sync::steady_clock::time_point& tm) { m_tsTime = tm; }

    sync::steady_clock::time_point updateNext(const sync::steady_clock::time_point& currtime,
            const sync::steady_clock::duration& send_interval);
};

class CUDTUnited;
class CUDTSocket;
#if SRT_ENABLE_BONDING
class CUDTGroup;
#endif

#ifdef SRT_ENABLE_RATE_MEASUREMENT
struct RateMeasurement
{
    typedef sync::steady_clock clock_type;
    typedef clock_type::time_point clock_time;
    typedef clock_type::duration clock_interval;

    static const int SLICE_INTERVAL_MS = 20;
    static const size_t MIN_SLICES = 5; // min
    static const size_t MAX_SLICES = 10;

    sync::Mutex m_lock;

    size_t m_SysHeaderSize;

    // Instantaneous data updated by sending packets
    // AFFINITY: Snd:worker thread
    // MODE: write
    sync::atomic<int> m_nInstaPackets;
    sync::atomic<int> m_nInstaBytes;

    void dataUpdate(int packets, int bytes)
    {
        sync::ScopedLock lk (m_lock);
        m_nInstaPackets = m_nInstaPackets + packets;
        m_nInstaBytes = m_nInstaBytes + bytes;
    }

    // Cached last measurement
    // AFFINITY: Snd:worker thread MODE: read
    // AFFINITY: Rcv:worker thread MODE: write
    // (not locking because one data is updated at a time).
    sync::atomic<int64_t> m_currentPktRate;
    sync::atomic<int64_t> m_currentByteRate;
    int64_t rateBytes() const
    {
        return m_currentByteRate;
    }
    int64_t ratePackets() const
    {
        return m_currentPktRate;
    }

    // Time of the last checkpoint or initialization
    clock_time m_beginTime;

    struct Slice
    {
        int packets;
        int bytes;
        clock_time begin_time;

        Slice(): packets(0), bytes(0) {} // clock_time is non-POD
        Slice(const clock_time& t): packets(0), bytes(0), begin_time(t) {}

    };

    struct Summary: Slice
    {
        Summary(const clock_time& earliest_time): Slice(earliest_time), nsamples(0) {}

        unsigned char nsamples;

        void consume(const Slice& another)
        {
            if (is_zero(begin_time))
                begin_time = another.begin_time;
            packets += another.packets;
            bytes += another.bytes;
            nsamples++;
        }

        int64_t ratePackets(const clock_time& end_time) const
        {
            double packets_per_micro = double(packets) * 1000 * 1000;
            double rate = packets_per_micro / count_microseconds(end_time - begin_time);
            return rate;
        }

        int64_t rateBytes(const clock_time& end_time, size_t hdr_size) const
        {
            double data_bytes = bytes + (packets * hdr_size);
            double bytes_per_micro = data_bytes * 1000 * 1000;
            double rate = bytes_per_micro / count_microseconds(end_time - begin_time);
            return rate;
        }
    };

    std::deque<Slice> m_slices;

    RateMeasurement():
        m_SysHeaderSize(CPacket::UDP_HDR_SIZE), // XXX NOTE: IPv4 !
        m_nInstaPackets(0),
        m_nInstaBytes(0),
        m_currentPktRate(0),
        m_currentByteRate(0)
    {
    }

    bool passedInterval(const clock_time& this_time, clock_interval& w_interval)
    {
        if (is_zero(m_beginTime))
        {
            sync::ScopedLock lk (m_lock);
            m_beginTime = this_time;
            w_interval = clock_interval(0);
            return false;
        }
        w_interval = this_time - m_beginTime;
        return (sync::count_milliseconds(w_interval) > SLICE_INTERVAL_MS);
    }

    // This is to be called in constructor, only once.
    void init(const clock_time& time, size_t sys_hdr_size)
    {
        // Just formally.
        sync::ScopedLock lk (m_lock);
        m_beginTime = time;
        m_SysHeaderSize = sys_hdr_size;
    }

    // AFFINITY: Rcv:worker thread (update thread)
    // This function should be called in regular time periods.
    void pickup(const clock_time& time);
};
#endif

// XXX REFACTOR: The 'CUDT' class is to be merged with 'CUDTSocket'.
// There's no reason for separating them, there's no case of having them
// anyhow managed separately. After this is done, with a small help with
// separating the internal abnormal path management (exceptions) from the
// API (return values), through CUDTUnited, this class may become in future
// an officially exposed C++ API.
class CUDT
{
    friend class CUDTSocket;
    friend class CUDTUnited;
    friend class CCC;
    friend struct CUDTComp;
    friend class CCache<CInfoBlock>;
    friend struct CMultiplexer;
    friend class CSndQueue;
    friend class CRcvQueue;
    friend class CSndUList;
    friend class CRcvUList;
    friend class PacketFilter;
    friend class CUDTGroup;
    friend class TestMockCUDT; // unit tests
    friend class TestMockControlPackets; // unit tests

    typedef sync::steady_clock::time_point time_point;
    typedef sync::steady_clock::duration duration;
    typedef sync::AtomicClock<sync::steady_clock> atomic_time_point;
    typedef sync::AtomicDuration<sync::steady_clock> atomic_duration;

private: // constructor and destructor
    void construct();
    void clearData();
    CUDT(CUDTSocket* parent);
    CUDT(CUDTSocket* parent, const CUDT& ancestor);
    const CUDT& operator=(const CUDT&) {return *this;} // = delete ?
    ~CUDT();

public: //API
    static SRTRUNSTATUS startup();
    static SRTSTATUS cleanup();
    static int cleanupAtFork();
    static SRTSOCKET socket();
#if SRT_ENABLE_BONDING
    static SRTSOCKET createGroup(SRT_GROUP_TYPE);
    static SRTSOCKET getGroupOfSocket(SRTSOCKET socket);
    static SRTSTATUS getGroupData(SRTSOCKET groupid, SRT_SOCKGROUPDATA* pdata, size_t* psize);
    static bool isgroup(SRTSOCKET sock) { return (int32_t(sock) & SRTGROUP_MASK) != 0; }
#endif
    static SRTSTATUS bind(SRTSOCKET u, const sockaddr* name, int namelen);
    static SRTSTATUS bind(SRTSOCKET u, SYSSOCKET udpsock);
    // conclusion_first selects the conclusion-first (skip-induction) handshake
    // form. Only this internal path sets it; srt_bind_virtual never does.
    // SRT_INTERNAL hides the symbol from the shared library, so only the
    // library's own linkage unit (in-tree tests, static embedders) calls it.
    static SRT_INTERNAL SRTSTATUS bind_virtual(SRTSOCKET u, const sockaddr* name, int namelen,
                                               const SRT_VirtualTransportConfig* vtcfg,
                                               bool conclusion_first = false);
    static SRTSTATUS listen(SRTSOCKET u, int backlog);
    static SRTSOCKET accept(SRTSOCKET u, sockaddr* addr, int* addrlen);
    static SRTSOCKET accept_bond(const SRTSOCKET listeners [], int lsize, int64_t msTimeOut);
    static SRTSOCKET connect(SRTSOCKET u, const sockaddr* name, int namelen, int32_t forced_isn);
    static SRTSOCKET connect(SRTSOCKET u, const sockaddr* name, const sockaddr* tname, int namelen);
#if SRT_ENABLE_BONDING
    static SRTSOCKET connectLinks(SRTSOCKET grp, SRT_SOCKGROUPCONFIG links [], int arraysize);
#endif
    static SRTSTATUS close(SRTSOCKET u, int reason);
    static SRTSTATUS getpeername(SRTSOCKET u, sockaddr* name, int* namelen);
    static SRTSTATUS getsockname(SRTSOCKET u, sockaddr* name, int* namelen);
    static SRTSTATUS getsockdevname(SRTSOCKET u, char* name, size_t* namelen);
    static SRTSTATUS getsockopt(SRTSOCKET u, int level, SRT_SOCKOPT optname, void* optval, int* optlen);
    static SRTSTATUS setsockopt(SRTSOCKET u, int level, SRT_SOCKOPT optname, const void* optval, int optlen);
    static int send(SRTSOCKET u, const char* buf, int len, int flags);
    static int recv(SRTSOCKET u, char* buf, int len, int flags);
    static int sendmsg(SRTSOCKET u, const char* buf, int len, int ttl = SRT_MSGTTL_INF, bool inorder = false, int64_t srctime = 0);
    static int recvmsg(SRTSOCKET u, char* buf, int len, int64_t& srctime);
    static int sendmsg2(SRTSOCKET u, const char* buf, int len, SRT_MSGCTRL& mctrl);
    static int recvmsg2(SRTSOCKET u, char* buf, int len, SRT_MSGCTRL& w_mctrl);
    static int64_t sendfile(SRTSOCKET u, std::fstream& ifs, int64_t& offset, int64_t size, int block = SRT_DEFAULT_SENDFILE_BLOCK);
    static int64_t recvfile(SRTSOCKET u, std::fstream& ofs, int64_t& offset, int64_t size, int block = SRT_DEFAULT_RECVFILE_BLOCK);
    static int select(int nfds, std::set<SRTSOCKET>* readfds, std::set<SRTSOCKET>* writefds, std::set<SRTSOCKET>* exceptfds, const timeval* timeout);
    static int selectEx(const std::vector<SRTSOCKET>& fds, std::vector<SRTSOCKET>* readfds, std::vector<SRTSOCKET>* writefds, std::vector<SRTSOCKET>* exceptfds, int64_t msTimeOut);
    static int epoll_create();
    static SRTSTATUS epoll_clear_usocks(int eid);
    static SRTSTATUS epoll_add_usock(const int eid, const SRTSOCKET u, const int* events = NULL);
    static SRTSTATUS epoll_add_ssock(const int eid, const SYSSOCKET s, const int* events = NULL);
    static SRTSTATUS epoll_remove_usock(const int eid, const SRTSOCKET u);
    static SRTSTATUS epoll_remove_ssock(const int eid, const SYSSOCKET s);
    static SRTSTATUS epoll_update_usock(const int eid, const SRTSOCKET u, const int* events = NULL);
    static SRTSTATUS epoll_update_ssock(const int eid, const SYSSOCKET s, const int* events = NULL);
    static int epoll_wait(const int eid, std::set<SRTSOCKET>* readfds, std::set<SRTSOCKET>* writefds,
            int64_t msTimeOut, std::set<SYSSOCKET>* lrfds = NULL, std::set<SYSSOCKET>* wrfds = NULL);
    static int epoll_wait2(int eid, SRTSOCKET* readfds, int* rnum, SRTSOCKET* writefds, int* wnum,
            int64_t    msTimeOut,
            SYSSOCKET* lrfds, int* lrnum, SYSSOCKET* lwfds, int* lwnum);
    static int epoll_uwait(const int eid, SRT_EPOLL_EVENT* fdsSet, int fdsSize, int64_t msTimeOut);
    static int32_t epoll_set(const int eid, int32_t flags);
    static SRTSTATUS epoll_release(const int eid);
    static const CUDTException& getlasterror();
    static SRTSTATUS bstats(SRTSOCKET u, CBytePerfMon* perf, bool clear = true, bool instantaneous = false);
#if SRT_ENABLE_BONDING
    static SRTSTATUS groupsockbstats(SRTSOCKET u, CBytePerfMon* perf, bool clear = true);
#endif
    static SRT_SOCKSTATUS getsockstate(SRTSOCKET u);
    static bool setstreamid(SRTSOCKET u, const std::string& sid);
    static std::string getstreamid(SRTSOCKET u);
    static int getsndbuffer(SRTSOCKET u, size_t* blocks, size_t* bytes); // returns buffer span in [ms]
    static int rejectReason(SRTSOCKET s);
    static SRTSTATUS rejectReason(SRTSOCKET s, int value);
    static int64_t socketStartTime(SRTSOCKET s);
    static int getMaxPayloadSize(SRTSOCKET u);

    // Inter-module facilities
public:

    enum SRTSocketState
    {
        SSS_INIT,
        SSS_LISTENING,
        SSS_CONNECTING,
        SSS_CONNECTED,
        SSS_CLOSING,
        SSS_SHUTDOWN,
        SSS_BREAKING,
        SSS_BROKEN,
        SSS_BREAK_AS_UNSTABLE,
        SSS_PEER_HEALTH,
        SSS_MANAGED,
        SSS_OPENED,
        SSS_CLOSED,
    };

    static std::string sockStateStr(CUDT::SRTSocketState st);
    struct SrtOpt
    {
        static const int32_t
            PREBIND   = BIT(0), //< cannot be modified after srt_bind()
            PRE       = BIT(1), //< cannot be modified after connection is established
            POST_SPEC = BIT(2); //< executes some action after setting the option

        int flags[SRTO_E_SIZE];
        std::map<SRT_SOCKOPT, std::string> private_default;
        SrtOpt();
    };
    static const SrtOpt s_sockopt_action;
    static int optFlags(SRT_SOCKOPT opt) { return s_sockopt_action.flags[opt]; }
    static bool optIsPost(SRT_SOCKOPT opt) { return IsUnset(optFlags(opt), SrtOpt::PRE | SrtOpt::PREBIND); }

public: // internal API
    // This is public so that it can be used directly in API implementation functions.
    struct APIError
    {
        APIError(const CUDTException&);
        APIError(CodeMajor, CodeMinor, int = 0);
        APIError(int error_code);

        // This represents both SRT_ERROR and SRT_INVALID_SOCK.
        operator SRTSTATUS() const
        {
            return SRT_ERROR;
        }

        template<class Retval>
        Retval as() const
        {
            return Retval((int)SRT_ERROR);
        }
    };

    static const int HS_VERSION_UDT4 = 4;
    static const int HS_VERSION_SRT1 = 5;

    // Parameters
    //
    // NOTE: Use notation with X*1000*1000*... instead of
    // million zeros in a row.
    static const int       COMM_RESPONSE_MAX_EXP                 = 16;
    static const int       SRT_TLPKTDROP_MINTHRESHOLD_MS         = 1000;
    static const uint64_t  COMM_KEEPALIVE_PERIOD_US              = 1*1000*1000;
    static const int32_t   COMM_SYN_INTERVAL_US                  = 10*1000;
    static const int       COMM_CLOSE_BROKEN_LISTENER_TIMEOUT_MS = 3000;
    static const uint16_t  MAX_WEIGHT                            = 32767;
    static const size_t    ACK_WND_SIZE                          = 1024;
    static const int       INITIAL_RTT                           = 10 * COMM_SYN_INTERVAL_US;
    static const int       INITIAL_RTTVAR                        = INITIAL_RTT / 2;

    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    int handshakeVersion()
    {
        return m_ConnRes.m_iVersion;
    }

    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    int32_t handshakeCookie()
    {
        return m_ConnReq.m_iCookie;
    }

    static HandshakeSide handshakeSide(SRTSOCKET u);
    HandshakeSide handshakeSide()
    {
        return m_SrtHsSide;
    }

    std::string CONID() const
    {
#if HVU_ENABLE_LOGGING
        std::ostringstream os;
        os << "@" << int(m_SocketID) << ": ";
        return os.str();
#else
        return "";
#endif
    }

    SRTSOCKET socketID() const { return m_SocketID; }
    SRTSOCKET peerID() const { return m_PeerID; }

    static CUDT*                    getUDTHandle(SRTSOCKET u);

    void addressAndSend(CPacket& pkt);

    enum MsgHandled {MSGH_FAILURE = 0, MSGH_OK = 1, MSGH_UNHANDLED = 2};

    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    MsgHandled sendSrtMsg(int cmd, const uint32_t *srtdata_in = NULL, size_t srtlen_in = 0);

    bool        isOPT_TsbPd()                   const { return m_config.bTSBPD; }
    int         avgRTT()                        const { return m_iSRTT; }
    int         RTTVar()                        const { return m_iRTTVar; }

    duration slippedRTT(int slip_factor) const
    {
        int avgrtt = m_iSRTT;
        int slip = slip_factor * m_iRTTVar;
        // This is mainly to prevent the value from being negative
        return sync::microseconds_from(std::max(avgrtt/2, avgrtt + slip));
    }

    duration optimisticRTT() const { return slippedRTT(-4); }

    SRT_TSA_NEEDS_LOCKED(m_RecvAckLock)
    int32_t     sndSeqNo()                      const { return m_iSndCurrSeqNo; }
    int32_t     schedSeqNo()                    const { return m_iSndNextSeqNo; }
    bool        overrideSndSeqNo(int32_t seq);

#if SRT_ENABLE_BONDING
    SRT_TSA_NEEDS_LOCKED(m_RecvAckLock)
    sync::steady_clock::time_point   lastRspTime()          const { return m_tsLastRspTime.load(); }
    sync::steady_clock::time_point   freshActivationStart() const { return m_tsFreshActivation; }
#endif

    int32_t     rcvSeqNo()          const { return m_iRcvCurrSeqNo; }
    SRT_TSA_NEEDS_LOCKED(m_RecvAckLock)
    int         flowWindowSize()    const { return m_iFlowWindowSize; }
    int32_t     deliveryRate()      const { return m_iDeliveryRate; }
    int         bandwidth()         const { return m_iBandwidth; }
    int64_t     maxBandwidth()      const { return m_config.llMaxBW; }
    int         MSS()               const { return m_config.iMSS; }

    uint32_t        peerLatency_us()        const { return m_iPeerTsbPdDelay_ms * 1000; }
    int             peerIdleTimeout_ms()    const { return m_config.iPeerIdleTimeout_ms; }
    size_t          maxDataPayloadSize()    const { return m_iMaxDataPayloadSize; }
    size_t          OPT_PayloadSize()       const { return m_config.zExpPayloadSize; }
    size_t          payloadSize()           const;

    int             sndLossLength()               { return m_pSndBuffer->getLossLength(); }
    int32_t         ISN()                   const { return m_iISN; }
    int32_t         peerISN()               const { return m_iPeerISN; }
    duration        minNAKInterval()        const { return m_tdMinNakInterval; }
    sockaddr_any    peerAddr()              const { return m_PeerAddr; }

    void updateRejectReason(SRT_REJECT_REASON rr)
    {
        SRT_REJECT_REASON reason = SRT_REJECT_REASON(m_RejectReason.load());
        if (reason == SRT_REJ_UNKNOWN)
            m_RejectReason = rr;
    }

    /// Returns the number of packets in flight (sent, but not yet acknowledged).
    /// @param lastack is the sequence number of the first unacknowledged packet.
    /// @param curseq is the sequence number of the latest original packet sent
    ///
    /// @note When there are no packets in flight, lastack = incseq(curseq).
    ///
    /// @returns The number of packets in flight belonging to the interval [0; ...)
    static int32_t getFlightSpan(int32_t lastack, int32_t curseq)
    {
        // Packets sent:
        // | 1 | 2 | 3 | 4 | 5 |
        //   ^               ^
        //   |               |
        // lastack           |
        //                curseq
        //
        // In Flight: [lastack; curseq]
        //
        // Normally 'lastack' should be PAST the 'curseq',
        // however in a case when the sending stopped and all packets were
        // ACKed, the 'lastack' is one sequence ahead of 'curseq'.
        // Therefore we increase 'curseq' by 1 forward and then
        // get the distance towards the last ACK. This way this value may
        // be only positive as seqlen() includes endpoints.
        // Finally, we subtract 1 to exclude the increment added earlier.

        return CSeqNo::seqlen(lastack, CSeqNo::incseq(curseq)) - 1;
    }

    /// Returns the number of packets in flight (sent, but not yet acknowledged).
    /// Note that this includes also packets that have arrived at the receiver
    /// after a loss, but are not yet acknowledged (see "Flow window and the
    /// receiver buffer space" in docs/dev/acknowledgement.md).
    /// @returns The number of packets in flight belonging to the interval [0; ...)
    SRT_TSA_NEEDS_LOCKED(m_RecvAckLock)
    int32_t getFlightSpan() const
    {
        return getFlightSpan(m_iSndLastAck, m_iSndCurrSeqNo);
    }

    int minSndSize(int len = 0) const
    {
        const int ps = (int) maxDataPayloadSize();
        if (len == 0) // weird, can't use non-static data member as default argument!
            len = ps;
        return m_config.bMessageAPI ? (len+ps-1)/ps : 1;
    }

    // This returns the biggest possible size for an SRT payload with
    // the default 1500 MTU size. When in doubt, use AF_INET, which returns
    // bigger size, if needed for a safe allocation.
    static int controlPayloadSize(int family = AF_INET)
    {
        return CPacket::srtPayloadSize(family);
    }

    static int32_t makeTS(const time_point& from_time, const time_point& tsStartTime)
    {
        // NOTE:
        // - This calculates first the time difference towards start time.
        // - This difference value is also CUT OFF THE SEGMENT information
        //   (a multiple of MAX_TIMESTAMP+1)
        // So, this can be simply defined as: TS = (RTS - STS) % (MAX_TIMESTAMP+1)
        SRT_ASSERT(from_time >= tsStartTime);
        return (int32_t) sync::count_microseconds(from_time - tsStartTime);
    }

    static void setPacketTS(CPacket& p, const time_point& start_time, const time_point& ts)
    {
        p.set_timestamp(makeTS(ts, start_time));
    }

    /// @brief Set the timestamp field of the packet using the provided value (no check)
    /// @param p the packet structure to set the timestamp on.
    /// @param ts timestamp to use as a source for packet timestamp.
    SRT_TSA_NEEDS_NONLOCKED(m_StatsLock)
    void setPacketTS(CPacket& p, const time_point& ts);

    /// @brief Set the timestamp field of the packet according the TSBPD mode.
    /// Also checks the connection start time (m_tsStartTime).
    /// @param p the packet structure to set the timestamp on.
    /// @param ts timestamp to use as a source for packet timestamp. Ignored if m_bPeerTsbPd is false.
    SRT_TSA_NEEDS_NONLOCKED(m_StatsLock)
    void setDataPacketTS(CPacket& p, const time_point& ts);

    // Utility used for closing a listening socket
    // immediately to free the socket
    int notListening()
    {
        m_pMuxer->removeListener(this);
        return m_pMuxer->id();
    }

    static int32_t generateISN()
    {
        using namespace sync;
        return genRandomInt(0, CSeqNo::m_iMaxSeqNo);
    }

    static CUDTUnited& uglobal();                      // UDT global management base

    static SocketKeeper keep_none() { SocketKeeper k(uglobal()); return k; }
    static SocketKeeper keep_noacquire(CUDTSocket* s) { SocketKeeper k(uglobal(), s, false); return k; }
    static SocketKeeper keep(CUDTSocket* s = NULL, std::string loc = "");
    static SocketKeeper keep(SRTSOCKET, ErrorHandling erh = ERH_RETURN, std::string loc = "");

#define SOCKET_KEEP(...) CUDT::keep(__VA_ARGS__, RecordLocation(__FILE__, __LINE__))

    std::set<int>& pollset() { return m_sPollID; }

    CSrtConfig m_config;

    SRTU_PROPERTY_RO(SRTSOCKET, id, m_SocketID);
    bool isConnectionEnding()
    {
        return m_State == SSS_CLOSING
            || m_State == SSS_BROKEN
            || m_State == SSS_CLOSED;
    }

    SRTU_PROPERTY_RO(CRcvBuffer*, rcvBuffer, m_pRcvBuffer);
    SRTU_PROPERTY_RO(bool, isTLPktDrop, m_bTLPktDrop);
    SRTU_PROPERTY_RO(bool, isSynReceiving, m_config.bSynRecving);
    SRTU_PROPERTY_RR(sync::Condition*, recvDataCond, &m_RecvDataCond);
    SRTU_PROPERTY_RR(sync::Condition*, recvTsbPdCond, &m_RcvTsbPdCond);

    /// @brief  Request a socket to be broken due to too long instability (normally by a group).
    void breakAsUnstable()
    {
        m_State = CUDT::SSS_BREAK_AS_UNSTABLE;
        setAgentCloseReason(SRT_CLS_UNSTABLE);
    }

    void ConnectSignal(ETransmissionEvent tev, EventSlot sl);
    void DisconnectSignal(ETransmissionEvent tev);

    // This is in public section so prospective overriding it can be
    // done by directly assigning to a field.

    typedef std::vector< std::pair<int32_t, int32_t> > loss_seqs_t;
    typedef loss_seqs_t packetArrival_cb(void*, CPacket&);
    CallbackHolder<packetArrival_cb> m_cbPacketArrival;

    /// The connection has been established and the socket wasn't locally
    /// closed yet. This stays true after the peer has shut down or the
    /// connection was declared broken, in which states the receiver buffer
    /// may still hold data to extract and a stream-mode reader must still
    /// be able to reach the EOF report. Replaces the former m_bConnected.
    bool wasConnected()
    {
        return m_State == SSS_CONNECTED
            || m_State == SSS_SHUTDOWN
            || m_State == SSS_BROKEN;
    }

    /// True if the connection was terminated by a UMSG_SHUTDOWN received from
    /// the peer, that is, the peer has closed the stream gracefully. This is
    /// sticky, just like the former m_bShutdown, and it is what distinguishes
    /// a graceful stream EOF from a connection loss. It can't be derived from
    /// m_State because the shutdown state is immediately superseded by the
    /// broken state, which the whole socket machinery relies on.
    bool peerShutdown()
    {
        return m_AgentCloseReason == SRT_CLS_PEER;
    }

    bool stillConnected()
    {
        return m_State == SSS_CONNECTED;
    }

private:
    /// initialize a UDT entity and bind to a local address.
    void open();

    /// Start listening to any connection request.
    void setListenState();

    /// Connect to a UDT entity listening at address "peer".
    /// @param peer [in] The address of the listening UDT entity.
    void startConnect(const sockaddr_any& peer, int32_t forced_isn);

    void registerConnector(const sockaddr_any& addr, const time_point& ttl);

    /// Process the response handshake packet. Failure reasons can be:
    /// * Socket is not in connecting state
    /// * Response @a pkt is not a handshake control message
    /// * Rendezvous socket has once processed a regular handshake
    /// @param pkt [in] handshake packet.
    /// @retval 0 Connection successful
    /// @retval 1 Connection in progress (m_ConnReq turned into RESPONSE)
    /// @retval -1 Connection failed
    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    EConnectStatus processConnectResponse(const CPacket& pkt, CUDTException* eout) ATR_NOEXCEPT;

    // This function works in case of HSv5 rendezvous. It changes the state
    // according to the present state and received message type, as well as the
    // INITIATOR/RESPONDER side resolved through cookieContest().
    // The resulting data are:
    // - rsptype: handshake message type that should be sent back to the peer (nothing if URQ_DONE)
    // - needs_extension: the HSREQ/KMREQ or HSRSP/KMRSP extensions should be attached to the handshake message.
    // - RETURNED VALUE: if true, it means a URQ_CONCLUSION message was received with HSRSP/KMRSP extensions and needs HSRSP/KMRSP.
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    void rendezvousSwitchState(UDTRequestType& rsptype, int& w_need_ext);

    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    void cookieContest();

    /// Interpret the incoming handshake packet in order to perform appropriate
    /// rendezvous FSM state transition if needed, and craft the response, serialized
    /// into the packet to be next sent.
    /// @param reqpkt Packet to be written with handshake data
    /// @param response incoming handshake response packet to be interpreted
    /// @param serv_addr incoming packet's address
    /// @param rst Current read status to know if the HS packet was freshly received from the peer, or this is only a periodic update (RST_AGAIN)
    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    EConnectStatus processRendezvous(const CPacket* response, const sockaddr_any& serv_addr, EReadStatus, CPacket& reqpkt);
    void sendRendezvousRejection(const sockaddr_any& serv_addr, CPacket& request);


    /// Allocates sender and receiver buffers and loss lists.
    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    bool prepareBuffers(CUDTException* eout);
    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    int getAuthTagSize() const;

    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    EConnectStatus postConnect(const CPacket* response, bool rendezvous, CUDTException* eout) ATR_NOEXCEPT;

    // This should be called in case when a blocking mode connect
    // should continue and return success or failure.
    void notifyBlockingConnect();


    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    bool applyResponseSettings(const CPacket* hspkt /*[[nullable]]*/) ATR_NOEXCEPT;

    SRT_ATR_NODISCARD EConnectStatus processAsyncConnectResponse(const CPacket& pkt) ATR_NOEXCEPT;
    SRT_ATR_NODISCARD bool processAsyncConnectRequest(EReadStatus rst, EConnectStatus cst, const CPacket* response, const sockaddr_any& serv_addr);
    SRT_ATR_NODISCARD EConnectStatus craftKmResponse(uint32_t* aw_kmdata, size_t& w_kmdatasize);

    void checkUpdateCryptoKeyLen(const char* loghdr, int32_t typefield);

    SRT_ATR_NODISCARD size_t fillSrtHandshake_HSREQ(uint32_t* srtdata, size_t srtlen);
    SRT_ATR_NODISCARD size_t fillSrtHandshake_HSRSP(uint32_t* srtdata, size_t srtlen);
    SRT_ATR_NODISCARD size_t fillSrtHandshake(uint32_t* srtdata, size_t srtlen, int msgtype);

    /// Reads the peer's application instance ID from the HSREQ/HSRSP block
    /// data (without the CMDSPEC field), if present, otherwise sets it to 0.
    void readPeerInstanceID(const uint32_t* srtdata, size_t srtlen);
    uint64_t peerInstanceID() const { return m_uPeerInstanceID; }

    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    bool createSrtHandshake(int srths_cmd, int srtkm_cmd, const uint32_t* data, size_t datalen,
            CPacket& w_reqpkt, CHandShake& w_hs);

    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    size_t fillHsExtConfigString(uint32_t *pcmdspec, int cmd, const std::string &str);
#if SRT_ENABLE_BONDING
    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    size_t fillHsExtGroup(uint32_t *pcmdspec);
#endif
    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    size_t fillHsExtKMREQ(uint32_t *pcmdspec, size_t ki);

    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    size_t fillHsExtKMRSP(uint32_t *pcmdspec, const uint32_t *kmdata, size_t kmdata_wordsize);

    SRT_ATR_NODISCARD size_t prepareSrtHsMsg(int cmd, uint32_t* srtdata, size_t size);

    SRT_ATR_NODISCARD MsgHandled processSrtMsg(const CPacket *ctrlpkt);
    SRT_ATR_NODISCARD int processSrtMsg_HSREQ(const uint32_t* srtdata, size_t bytelen, uint32_t ts);
    SRT_ATR_NODISCARD int processSrtMsg_HSRSP(const uint32_t* srtdata, size_t bytelen, uint32_t ts);
    SRT_ATR_NODISCARD int handleKMXResponse(int res, const uint32_t* srtdata_out, size_t len_out);
    SRT_ATR_NODISCARD bool interpretSrtHandshake(CUDTSocket* lsn, const CHandShake& hs, const CPacket& hspkt, uint32_t* out_data, size_t* out_len);
    SRT_ATR_NODISCARD bool checkApplyFilterConfig(const std::string& cs);

#if SRT_ENABLE_BONDING
    // Note: This is an "interpret" function, which should treat the tp as
    // "possibly group type" that might be out of the existing values.
    SRT_ATR_NODISCARD bool interpretGroup(CUDTSocket* listener, const int32_t grpdata[], size_t data_size, int hsreq_type_cmd);
    SRT_ATR_NODISCARD
    // XXX These below can't be set because the header file has no access to these field definitions
    //SRT_TSA_NEEDS_LOCKED(CUDTUnited::m_GlobControlLock)
    //SRT_TSA_NEEDS_NONLOCKED(CUDTGroup::m_GroupLock)
    SRTSOCKET makeMePeerOf(SRTSOCKET peergroup, SRT_GROUP_TYPE tp, uint32_t link_flags, SRTSOCKET listener);
    void synchronizeWithGroup(CUDTGroup* grp);
#endif

    void updateAfterSrtHandshake();

    void updateSrtRcvSettings();
    void updateSrtSndSettings();

    void updateIdleLinkFrom(int32_t seq, SRTSOCKET id);

    /// @brief Drop packets too late to be delivered if any.
    /// @returns the number of packets actually dropped.
    SRT_TSA_NEEDS_NONLOCKED(m_RecvAckLock)
    SRT_TSA_NEEDS_NONLOCKED(m_StatsLock)
    SRT_TSA_NEEDS_LOCKED(m_SendLock)
    int sndDropTooLate();

    // Returns true if there is a regular packet waiting for sending
    // and sending regular packets has priority over retransmitted ones.
    bool isRegularSendingPriority();

    // Performs updates in the measurement variables after possible
    // extraction of a retransmission packet. Some are for debug purposes,
    // others for retransmission rate measurement.
    void updateSenderMeasurements(bool can_rexmit);

    /// Connect to a UDT entity as per hs request. This will update
    /// required data in the entity, then update them also in the hs structure,
    /// and then send the response back to the caller.
    /// @note The peer address must be already set in m_PeerAddr.
    /// @param lsn [in] The listener socket.
    /// @param hspkt [in] The original packet that brought the handshake.
    /// @param hs [in/out] The handshake information sent by the peer side (in), negotiated value (out).
    void acceptAndRespond(CUDTSocket* lsn, const CPacket& hspkt, CHandShake& hs);

    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    bool createSendHSResponse(uint32_t* kmdata, size_t kmdatasize, const CNetworkInterface& hsaddr, CHandShake& w_hs) ATR_NOTHROW;

    /// Send again the CONCLUSION response to the caller that has repeated its
    /// CONCLUSION request because the response sent by acceptAndRespond() was lost.
    /// The handshake from the request is used as a base, but all fields that
    /// describe this socket, including its ID, are rewritten.
    /// @param hsaddr [in] The local address at which the request was received.
    /// @param w_hs [in/out] The handshake from the repeated request (in), the response sent (out).
    SRT_TSA_NEEDS_NONLOCKED(m_ConnectionLock)
    bool resendConclusionResponse(const CNetworkInterface& hsaddr, CHandShake& w_hs) ATR_NOTHROW;

    /// Write back to the hs structure the data after they have been
    /// negotiated by acceptAndRespond.
    void rewriteHandshakeData(const sockaddr_any& peer, CHandShake& w_hs);
    bool runAcceptHook(CUDT* acore, const sockaddr* peer, const CHandShake& hs, const CPacket& hspkt);

    /// Close the opened UDT entity.

    bool closeEntity(int reason) ATR_NOEXCEPT;
    bool closeAtFork() ATR_NOEXCEPT;

    /// The teardown sequence of the peer-idle branch of checkExpTimer():
    /// publish SSS_BROKEN, unschedule the sender, wake the blocked API
    /// calls and epoll waiters, complete the broken-connection
    /// dependencies. Also run by the broken-medium break walk, so a
    /// dead medium breaks a socket exactly like peer idle, at once.
    void breakConnectionAsPeerIdle();

    void updateBrokenConnection();
    void completeBrokenConnectionDependencies(int errorcode);

    void setAgentCloseReason(int reason);
    void setPeerCloseReason(int reason);

    /// Request UDT to send out a data block "data" with size of "len".
    /// @param data [in] The address of the application data to be sent.
    /// @param len [in] The size of the data block.
    /// @return Actual size of data sent.

    SRT_ATR_NODISCARD int send(const char* data, int len)
    {
        return sendmsg(data, len, SRT_MSGTTL_INF, false, 0);
    }

    /// Request UDT to receive data to a memory block "data" with size of "len".
    /// @param data [out] data received.
    /// @param len [in] The desired size of data to be received.
    /// @return Actual size of data received.

    SRT_ATR_NODISCARD int recv(char* data, int len);

    /// send a message of a memory block "data" with size of "len".
    /// @param data [out] data received.
    /// @param len [in] The desired size of data to be received.
    /// @param ttl [in] the time-to-live of the message.
    /// @param inorder [in] if the message should be delivered in order.
    /// @param srctime [in] Time when the data were ready to send.
    /// @return Actual size of data sent.

    SRT_ATR_NODISCARD int sendmsg(const char* data, int len, int ttl, bool inorder, int64_t srctime);
    /// Receive a message to buffer "data".
    /// @param data [out] data received.
    /// @param len [in] size of the buffer.
    /// @return Actual size of data received.

    SRT_ATR_NODISCARD int sendmsg2(const char* data, int len, SRT_MSGCTRL& w_m);

    SRT_ATR_NODISCARD int sendMessageInternal(const char* data, int len, void* selink, SRT_MSGCTRL& w_m);

    bool updateCryptoOnSending(bool force_refresh = false);

    SRT_ATR_NODISCARD int recvmsg(char* data, int len, int64_t& srctime);
    SRT_ATR_NODISCARD int recvmsg2(char* data, int len, SRT_MSGCTRL& w_m);
    SRT_ATR_NODISCARD int receiveMessage(char* data, int len, SRT_MSGCTRL& w_m, int erh = 1 /*throw exception*/);
    SRT_ATR_NODISCARD int receiveBuffer(char* data, int len);

    size_t dropMessage(int32_t seqtoskip);

    /// Request UDT to send out a file described as "fd", starting from "offset", with size of "size".
    /// @param ifs [in] The input file stream.
    /// @param offset [in, out] From where to read and send data; output is the new offset when the call returns.
    /// @param size [in] How many data to be sent.
    /// @param block [in] size of block per read from disk
    /// @return Actual size of data sent.

    SRT_ATR_NODISCARD int64_t sendfile(std::fstream& ifs, int64_t& offset, int64_t size, int block = 366000);

    /// Request UDT to receive data into a file described as "fd", starting from "offset", with expected size of "size".
    /// @param ofs [out] The output file stream.
    /// @param offset [in, out] From where to write data; output is the new offset when the call returns.
    /// @param size [in] How many data to be received.
    /// @param block [in] size of block per write to disk
    /// @return Actual size of data received.

    SRT_ATR_NODISCARD int64_t recvfile(std::fstream& ofs, int64_t& offset, int64_t size, int block = 7320000);

    /// Configure UDT options.
    /// @param optName [in] The enum name of a UDT option.
    /// @param optval [in] The value to be set.
    /// @param optlen [in] size of "optval".

    void setOpt(SRT_SOCKOPT optName, const void* optval, int optlen);

    /// Read UDT options.
    /// @param optName [in] The enum name of a UDT option.
    /// @param optval [in] The value to be returned.
    /// @param optlen [out] size of "optval".

    void getOpt(SRT_SOCKOPT optName, void* optval, int& w_optlen);

#if SRT_ENABLE_BONDING
    /// Applies the configuration set on the socket.
    /// Any errors in this process are reported by exception.
    SRT_ERRNO applyMemberConfigObject(const SRT_SocketOptionObject& opt);
#endif

    /// read the performance data with bytes counters since bstats()
    ///
    /// @param perf [in, out] pointer to a CPerfMon structure to record the performance data.
    /// @param clear [in] flag to decide if the local performance trace should be cleared.
    /// @param instantaneous [in] flag to request instantaneous data
    /// instead of moving averages.
    void bstats(CBytePerfMon* perf, bool clear = true, bool instantaneous = false);

    /// Mark sequence contained in the given packet as not lost. This
    /// removes the loss record from both current receiver loss list and
    /// the receiver fresh loss list.
    void unlose(const CPacket& oldpacket);

    SRT_TSA_NEEDS_NONLOCKED(m_RcvLossLock) // will scope-lock it inside
    void dropFromLossLists(int32_t from, int32_t to);
    SRT_TSA_NEEDS_NONLOCKED(m_RcvBufferLock)
    // SRT_TSA_NEEDS_LOCKED(m_RecvAckLock) // <<-- XXX levaing now, but must be investigated
    bool getFirstNoncontSequence(int32_t& w_seq, std::string& w_log_reason);

    /// Checks if the KMX message should be resent
    /// (when key change period passed and the packet was lost).
    SRT_TSA_NEEDS_NONLOCKED(m_ConnectionLock)
    void checkSndTimers();

    // For schedule mode sending
    sync::steady_clock::time_point lastSchedTime() const { return m_LastSched.lastTime(); }
    //sync::steady_clock::duration lastSendInterval() const { return m_LastSched.lastInterval(); }
    void scheduleRegular(int32_t seqno, const time_point& currtime, const time_point& exp_sendtime);
    void scheduleRexmit(int32_t seqno, const time_point& exp_sendtime);

public: // Used by scheduler
    bool planSendingTime(sched::Type type, const CUDT::time_point& latest_delivery, CUDT::time_point& w_sendtime);
    int extractPlannedLoss(SendTaskProto& proto);
    bool hasSendCapacity() const
    {
        const int cwnd = std::min<int>(m_iFlowWindowSize.load(), m_iCongestionWindow.load());
        const int32_t flight_span = getFlightSpan(m_iSndLastAck.load(), m_iSndCurrSeqNo.load());
        return cwnd > flight_span;
    }

    bool isSendReady() const { return !m_CryptoControl.isSndDataGated(); }

private:
    /// @brief Check and perform KM refresh if needed.
    bool checkSndKMRefresh(int* aw_keyindex);

    int64_t withOverhead(int64_t basebw)
    {
        return (basebw * (100 + m_config.iOverheadBW))/100;
    }

    static double Bps2Mbps(int64_t basebw)
    {
        return double(basebw) * 8.0/1000000.0;
    }

    int sndSpaceLeft()
    {
        return static_cast<int>(sndBuffersLeft() * maxDataPayloadSize());
    }

    int sndBuffersLeft()
    {
        return m_config.iSndBufSize - m_pSndBuffer->getCurrBufSize();
    }

    time_point socketStartTime()
    {
        sync::ScopedLock lk (m_StatsLock);
        return m_stats.tsStartTime;
    }

    SRT_TSA_NEEDS_NONLOCKED(m_RcvBufferLock)
    bool isRcvBufferReady() const;

    SRT_TSA_NEEDS_LOCKED(m_RcvBufferLock)
    bool isRcvBufferReadyNoLock() const;

    SRT_TSA_NEEDS_NONLOCKED(m_RcvBufferLock)
    bool isRcvBufferFull() const;

    // TSBPD thread main function.
    static void* tsbpd(void* param);

    enum DropReason
    {
        DROP_TOO_LATE, //< Drop to keep up to the live pace (TLPKTDROP).
        DROP_DISCARD   //< Drop because another group member already provided these packets.
    };

    /// Drop too late packets (receiver side). Update loss lists and ACK positions.
    /// The @a seqno packet itself is not dropped.
    /// @param seqno [in] The sequence number of the first packets following those to be dropped.
    /// @param reason A reason for dropping (see @a DropReason).
    /// @return The number of packets dropped.
    SRT_TSA_NEEDS_LOCKED(m_RcvBufferLock)
    SRT_TSA_NEEDS_NONLOCKED(m_RcvLossLock)
    int rcvDropTooLateUpTo(int seqno, DropReason reason = DROP_TOO_LATE);

    static loss_seqs_t defaultPacketArrival(void* vself, CPacket& pkt);
    static loss_seqs_t groupPacketArrival(void* vself, CPacket& pkt);

    void restoreRateEstimator(const CRateEstimator& rate)
    {
        if (!m_pSndBuffer)
            return;

        m_pSndBuffer->restoreEstimation(rate);
        updateCC(TEV_SYNC, EventVariant(0));
    }


private: // Identification
    CUDTSocket* const m_parent;                       // Temporary, until the CUDTSocket class is merged with CUDT
    SocketHolder::sockrep_t m_MuxNode;
    SRTSOCKET m_SocketID;                     // UDT socket number
    SRTSOCKET m_PeerID;                       // Peer ID, for multiplexer

#if SRT_ENABLE_BONDING
    SRT_GROUP_TYPE m_HSGroupType;   // Group type about-to-be-set in the handshake
#endif

private:
    int                       m_iMaxDataPayloadSize;    // Maximum data payload size, in bytes
    int                       m_iTsbPdDelay_ms;         // Rx delay to absorb burst, in milliseconds
    int                       m_iPeerTsbPdDelay_ms;     // Tx delay that the peer uses to absorb burst, in milliseconds
    bool                      m_bTLPktDrop;             // Enable Too-late Packet Drop

    // XXX Controversial because it is being stated
    // that it should be guarded during creation in the
    // initial time, but it's not guarded during dispatching
    // of the handshake.
    CCryptoControl            m_CryptoControl;
    CCache<CInfoBlock>*       m_pCache;                 // Network information cache

    // Congestion control
    std::vector<EventSlot> m_Slots[TEV_E_SIZE];
    SrtCongestion          m_CongCtl;

    // Packet filtering
    PacketFilter m_PacketFilter;
    SRT_ARQLevel m_PktFilterRexmitLevel;
    std::string  m_sPeerPktFilterConfigString;

    // Attached tool function
    void EmitSignal(ETransmissionEvent tev, EventVariant var);

    // Internal state
    sync::atomic<SRTSocketState> m_State;
    sync::atomic<bool> m_bPeerHealth;            // If the peer status is normal
    sync::atomic<bool> m_bManaged;               // The socket should be closed automatically if broken
    sync::atomic<bool> m_bOpened;                // If the UDT entity has been opened
    sync::atomic<int> m_RejectReason;
    // If the socket was closed by some reason locally, the reason is
    // in m_AgentCloseReason and the m_PeerCloseReason is then SRT_CLS_UNKNOWN.
    // If the socket was closed due to reception of UMSG_SHUTDOWN, the reason
    // extracted from the message is written to m_PeerCloseReason and the
    // m_AgentCloseReason == SRT_CLS_PEER.
    sync::atomic<int> m_AgentCloseReason;
    sync::atomic<int> m_PeerCloseReason;
    atomic_time_point m_CloseTimeStamp;    // Time when the close reason was first set
                                                 // A counter (number of GC checks happening every 1s) to let the GC tag this socket as closed.
    sync::atomic<int> m_iBrokenCounter;          // If a broken socket still has data in the receiver buffer, it is not marked closed until the counter is 0.

    int m_iEXPCount;                             // Expiration counter
    sync::atomic<int> m_iBandwidth;              // Estimated bandwidth, number of packets per second
    sync::atomic<int> m_iSRTT;                   // Smoothed RTT (an exponentially-weighted moving average (EWMA)
                                                 // of an endpoint's RTT samples), in microseconds
    sync::atomic<int> m_iRTTVar;                 // The variation in the RTT samples (RTT variance), in microseconds
    sync::atomic<bool> m_bIsFirstRTTReceived;    // True if the first RTT sample was obtained from the ACK/ACKACK pair
                                                 // at the receiver side or received by the sender from an ACK packet.
                                                 // It's used to reset the initial value of smoothed RTT (m_iSRTT)
                                                 // at the beginning of transmission (including the one taken from
                                                 // cache). False by default.
    sync::atomic<int> m_iDeliveryRate;           // Packet arrival rate at the receiver side
    sync::atomic<int> m_iByteDeliveryRate;       // Byte arrival rate at the receiver side

    SRT_TSA_GUARDED_BY(m_ConnectionLock)
    CHandShake m_ConnReq;                        // Connection request
    SRT_TSA_GUARDED_BY(m_ConnectionLock)
    CHandShake m_ConnRes;                        // Connection response
    CHandShake::RendezvousState m_RdvState;      // HSv5 rendezvous state
    HandshakeSide m_SrtHsSide;                   // HSv5 rendezvous handshake side resolved from cookie contest (DRAW if not yet resolved)

private: // Sending related data
    CSndBuffer* m_pSndBuffer;                    // Sender buffer
    CPktTimeWindow<16, 16> m_SndTimeWindow;      // Packet sending time window
#ifdef SRT_ENABLE_MAXREXMITBW
    size_t m_zSndAveragePacketSize;
    size_t m_zSndMaxPacketSize;
    // XXX Old rate estimator for rexmit
    // CSndRateEstimator m_SndRexmitRate;      // Retransmission rate estimation.
    CShaper m_SndRexmitShaper;

#ifdef SRT_ENABLE_RATE_MEASUREMENT
    RateMeasurement   m_SndRegularMeasurement;   // Regular rate measurement
    RateMeasurement   m_SndRexmitMeasurement;    // Retransmission rate measurement
#endif
#endif

    atomic_duration m_tdSendInterval;            // Inter-packet time according to the current bandwidth limit

    atomic_duration m_tdSendTimeDiff;            // Aggregate difference in inter-packet sending time

    SRT_TSA_GUARDED_BY(m_RecvAckLock)
    sync::atomic<int> m_iFlowWindowSize;         // Flow control window size
    sync::atomic<int> m_iCongestionWindow;       // Congestion window size

private: // Timers
    atomic_time_point m_tsNextACKTime;           // Next ACK time, in CPU clock cycles, same below
    atomic_time_point m_tsNextNAKTime;           // Next NAK time

    duration   m_tdACKInterval;                  // ACK interval
    duration   m_tdNAKInterval;                  // NAK interval

    // XXX Controversial because it is often updated without locking,
    // but then it holds the time when the response has come.
    SRT_TSA_GUARDED_BY(m_RecvAckLock)
    atomic_time_point m_tsLastRspTime;           // Timestamp of last response from the peer
    time_point m_tsLastRspAckTime;               // (SND) Timestamp of last ACK from the peer
    CLastSend m_LastSend;                        // Time and stats for the last sending
    time_point m_tsLastWarningTime;              // Last time that a warning message is sent
    atomic_time_point m_tsLastReqTime;           // last time when a connection request is sent
    time_point m_tsRcvPeerStartTime;
    time_point m_tsLingerExpiration;             // Linger expiration time (for GC to close a socket with data in sending buffer)
    time_point m_tsLastAckTime;                  // (RCV) Timestamp of last ACK
    duration m_tdMinNakInterval;                 // NAK timeout lower bound; too small value can cause unnecessary retransmission
    duration m_tdMinExpInterval;                 // Timeout lower bound threshold: too small timeout can cause problem

    int m_iPktCount;                             // Packet counter for ACK
    int m_iLightACKCount;                        // Light ACK counter

    time_point m_tsNextSendTime;                 // Scheduled time of next packet sending (normal mode)
    CSendPipeManager m_LastSched;                // Data for packet scheduling (scheduler mode)

    sync::atomic<int32_t> m_iSndLastFullAck;     // Last full ACK received
    SRT_TSA_GUARDED_BY(m_RecvAckLock)
    sync::atomic<int32_t> m_iSndLastAck;         // Last ACK received

    SRT_TSA_GUARDED_BY(m_RecvAckLock)
    sync::atomic<int32_t> m_iSndCurrSeqNo;       // The largest sequence number that HAS BEEN SENT
    atomic_time_point m_tsSndNextUnique;

    sync::atomic<int32_t> m_iSndNextSeqNo;       // The sequence number predicted to be placed at the currently scheduled packet
    int64_t m_iLastSndSrctime;                   // Latest source time accepted from the application

    // Note important differences between Curr and Next fields:
    // - m_iSndCurrSeqNo: this is used by SRT:SndQ:worker thread and it's operated from CUDT::packData
    //   function only. This value represents the sequence number that has been stamped on a packet directly
    //   before it is sent over the network.
    // - m_iSndNextSeqNo: this is used by the user's thread and it's operated from CUDT::sendmsg2
    //   function only. This value represents the sequence number that is PREDICTED to be stamped on the
    //   first block out of the block series that will be scheduled for later sending over the network
    //   out of the data passed in this function. For a special case when the length of the data is
    //   short enough to be passed in one UDP packet (always the case for live mode), this value is
    //   always increased by one in this call, otherwise it will be increased by the number of blocks
    //   scheduled for sending.

    int32_t m_iSndLastAck2;                      // Last ACK2 sent back
    time_point m_SndLastAck2Time;                // The time when last ACK2 was sent back

    SRT_TSA_DISABLED // because this should be run only on initialization
    void setInitialSndSeq(int32_t isn)
    {
        m_iSndLastAck = isn;
        m_iSndLastFullAck = isn;
        m_iSndCurrSeqNo = CSeqNo::decseq(isn);
        m_iSndNextSeqNo = isn;
        m_iSndLastAck2 = isn;
    }

    void setInitialRcvSeq(int32_t isn);

    sync::atomic<int> m_iSndMinFlightSpan;      // updated with every ACK, number of packets in flight at ACK

    int32_t m_iISN;                              // Initial Sequence Number
    bool m_bPeerTsbPd;                           // Peer accept TimeStamp-Based Rx mode
    bool m_bPeerTLPktDrop;                       // Enable sender late packet dropping
    bool m_bPeerNakReport;                       // Sender's peer (receiver) issues Periodic NAK Reports
    bool m_bPeerRexmitFlag;                      // Receiver supports rexmit flag in payload packets (XXX deprecated)

    SRT_TSA_GUARDED_BY(m_RecvAckLock)
    int32_t m_iReXmitCount;                      // Re-Transmit Count since last ACK

    static const size_t
                FREQLOGFA_ENCRYPTION_FAILURE = 0,
                FREQLOGFA_RCV_DROPPED = 1,
                FREQLOGFA_ACKACK_OUTOFORDER = 2,
                MAX_FREQLOGFA = 3;

    atomic_time_point m_tsLogSlowDown[MAX_FREQLOGFA]; // The last time a log message from the "slow down" group was shown.
                                                      // The "slow down" group of logs are those that can be printed too often otherwise, but can't be turned off (warnings and errors).
                                                      // Currently only used by decryption failure message, therefore no mutex protection needed.
    sync::atomic<uint8_t> m_LogSlowDownExpired;       // Can't use bitset because atomic
    sync::atomic<int> m_aSuppressedMsg[MAX_FREQLOGFA];

    /// @brief Check if a frequent log can be shown.
    /// @param tnow current time
    /// @return true if it is ok to print a frequent log message.
    bool frequentLogAllowed(size_t logid, const time_point& tnow, std::string& why);

private: // Receiving related data
    SRT_TSA_PT_GUARDED_BY(m_RcvBufferLock)
    CRcvBuffer* m_pRcvBuffer;                    //< Receiver buffer
    SRT_TSA_PT_GUARDED_BY(m_RcvLossLock)
    CRcvLossList* m_pRcvLossList;                //< Receiver loss list
    SRT_TSA_GUARDED_BY(m_RcvLossLock)
    std::deque<CRcvFreshLoss> m_FreshLoss;       //< Lost sequence already added to m_pRcvLossList, but not yet sent UMSG_LOSSREPORT for.

    int m_iReorderTolerance;                     //< Current value of dynamic reorder tolerance
    int m_iConsecEarlyDelivery;                  //< Increases with every OOO packet that came <TTL-2 time, resets with every increased reorder tolerance
    int m_iConsecOrderedDelivery;                //< Increases with every packet coming in order or retransmitted, resets with every out-of-order packet

    CACKWindow<ACK_WND_SIZE> m_ACKWindow;        // ACK history window
    CPktTimeWindow<16, 64> m_RcvTimeWindow;      // Packet arrival time window

    int32_t m_iRcvLastAck;                       // First unacknowledged packet seqno sent in the latest ACK.
#if HVU_ENABLE_LOGGING
    sync::atomic<int32_t> m_iDebugPrevLastAck;
#endif
    int32_t m_iRcvLastAckAck;                    // (RCV) Latest packet seqno in a sent ACK acknowledged by ACKACK. RcvQTh (sendCtrlAck {r}, processCtrlAckAck {r}, processCtrlAck {r}, connection {w}).
    int32_t m_iAckJournal;                       // Last ACK sequence number
    sync::atomic<int32_t> m_iRcvCurrSeqNo;       // (RCV) Largest received sequence number. RcvQTh, TSBPDTh.
    int32_t m_iRcvCurrPhySeqNo;                  // Same as m_iRcvCurrSeqNo, but physical only (disregarding a filter)
    bool m_bBufferWasFull;                        // RX buffer was reported full and the sender didn't yet confirm a later report of free space
    int32_t m_iBufferUnblockAckJournal;          // Journal of the first ACK reporting free space after full (SRT_SEQNO_NONE if not sent yet)
    time_point m_tsBufferUnblockAckTime;         // Time when the last ACK reporting free space after full was sent
    int32_t m_iPeerISN;                          // Initial Sequence Number of the peer side

    uint32_t m_uPeerSrtVersion;
    uint32_t m_uPeerSrtFlags;
    uint64_t m_uPeerInstanceID;                  // Peer's application instance ID (0 if not provided by the peer)

    bool m_bTsbPd;                               // Peer sends TimeStamp-Based Packet Delivery Packets

    // XXX This field is likely unused and deprecated. Check the common
    // receiver buffer feature if it has removed it.
    bool m_bGroupTsbPd;                          // TSBPD should be used for GROUP RECEIVER instead

    SRT_TSA_GUARDED_BY(m_RcvTsbPdStartupLock)
    sync::CThread m_RcvTsbPdThread;              // Rcv TsbPD Thread handle
    sync::Condition m_RcvTsbPdCond;              // TSBPD signals if reading is ready. Use together with m_RecvLock
    sync::atomic<bool> m_bTsbPdNeedsWakeup;      // Expected to wake up TSBPD when a read-ready data packet is received.
    // SRT_TSA_ORDER(cannot verify): SRT_TSA_LOCK_ORDERS_BEFORE(CUDTUnited::m_GlobControlLock)
    // reason: CUDTUnited is incomplete here; checked by the reverse annotation on CUDTUnited::m_GlobControlLock.
    // (checkLazySpawnTsbPdThread takes m_GlobControlLock while holding it).
    sync::Mutex m_RcvTsbPdStartupLock;           // Protects TSBPD thread creation and joining.

    CallbackHolder<srt_listen_callback_fn> m_cbAcceptHook;
    CallbackHolder<srt_connect_callback_fn> m_cbConnectHook;
    // FORWARDER
public:
    static SRTSTATUS installAcceptHook(SRTSOCKET lsn, srt_listen_callback_fn* hook, void* opaq);
    static SRTSTATUS installConnectHook(SRTSOCKET lsn, srt_connect_callback_fn* hook, void* opaq);
    static HandshakeSide compareCookies(int32_t req, int32_t res);
    static HandshakeSide backwardCompatibleCookieContest(int32_t req, int32_t res);
private:
    void installAcceptHook(srt_listen_callback_fn* hook, void* opaq)
    {
        if (m_State != SSS_INIT)
            throw CUDTException(MJ_NOTSUP, MN_ISCONNECTED, 0);

        m_cbAcceptHook.set(opaq, hook);
    }

    void installConnectHook(srt_connect_callback_fn* hook, void* opaq)
    {
        if (m_State != SSS_INIT)
            throw CUDTException(MJ_NOTSUP, MN_ISCONNECTED, 0);

        m_cbConnectHook.set(opaq, hook);
    }


private: // synchronization: mutexes and conditions
    // Lock order (see also CUDTUnited::m_GlobControlLock in api.h):
    //
    //   m_ConnectionLock -> m_SendLock -> m_RecvLock -> m_RcvBufferLock
    //                                  -> m_RecvAckLock
    //
    //   m_RcvBufferLock -> m_RcvLossLock -> m_StatsLock
    //   m_RcvTsbPdStartupLock -> CUDTUnited::m_GlobControlLock
    //
    // m_SendBlockLock and m_StatsLock are leaf locks:
    // no other mutex is taken while holding them.

    // SRT_TSA_ORDER(cannot verify): SRT_TSA_LOCK_ORDERS_BEFORE(CUDTUnited::m_GlobControlLock)
    // reason: CUDTUnited is incomplete here; checked by the reverse annotation on CUDTUnited::m_GlobControlLock.
    SRT_TSA_LOCK_ORDERS_BEFORE(m_SendLock)
    sync::Mutex m_ConnectionLock;                // used to synchronize connection operation

    sync::Condition m_SendBlockCond;             // used to block "send" call
    sync::Mutex m_SendBlockLock;                 // lock associated to m_SendBlockCond (LEAF LOCK)

    // SRT_TSA_ORDER(cannot verify): SRT_TSA_LOCK_ORDERS_AFTER(CUDTUnited::m_GlobControlLock)
    // reason: CUDTUnited is incomplete here; checked by the reverse annotation on CUDTUnited::m_GlobControlLock.
    SRT_TSA_LOCK_ORDERS_BEFORE(m_RcvLossLock)
    mutable sync::Mutex m_RcvBufferLock;         // Protects the state of the m_pRcvBuffer
    // Protects access to m_iSndCurrSeqNo, m_iSndLastAck
    mutable sync::Mutex m_RecvAckLock;                   // Protects the state changes while processing incoming ACK (SRT_EPOLL_OUT)

    sync::Condition m_RecvDataCond;              // used to block "srt_recv*" when there is no data. Use together with m_RecvLock
    SRT_TSA_LOCK_ORDERS_BEFORE(m_RcvBufferLock)
    sync::Mutex m_RecvLock;                      // used to synchronize "srt_recv*" call, protects TSBPD drift updates (CRcvBuffer::isRcvDataReady())

    SRT_TSA_LOCK_ORDERS_BEFORE(m_RecvLock, m_RecvAckLock)
    sync::Mutex m_SendLock;                      // used to synchronize "send" call
    SRT_TSA_LOCK_ORDERS_BEFORE(m_StatsLock)
    sync::Mutex m_RcvLossLock;                   // Protects the receiver loss list (access: CRcvQueue::worker, CUDT::tsbpd)
    mutable sync::Mutex m_StatsLock;             // used to synchronize access to trace statistics (LEAF LOCK)

    void initSynch();
    void destroySynch();
    void resetAtFork();
    void releaseSynch();

private: // Common connection Congestion Control setup
    // This can fail only when it failed to create a congctl
    // which only may happen when the congctl list is extended
    // with user-supplied congctl modules, not a case so far.
    SRT_ATR_NODISCARD
    SRT_REJECT_REASON setupCC();

    // for updateCC it's ok to discard the value. This returns false only if
    // the congctl isn't created, and this can be prevented from.
    bool updateCC(ETransmissionEvent, const EventVariant arg);

    // Failure to create the crypter means that an encrypted
    // connection should be rejected if ENFORCEDENCRYPTION is on.
    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_ConnectionLock)
    bool createCrypter(HandshakeSide side);

private: // Generation and processing of packets
    void sendCtrl(UDTMessageType pkttype, const int32_t* lparam = NULL, void* rparam = NULL, int size = 0);

    /// Forms and sends ACK packet
    /// @note Assumes @ctrlpkt already has a timestamp.
    ///
    /// @param ctrlpkt  A control packet structure to fill. It must have a timestamp already set.
    /// @param size     Sends lite ACK if size is SEND_LITE_ACK, Full ACK otherwise
    ///
    /// @returns the number of packets sent.
    int  sendCtrlAck(CPacket& ctrlpkt, int size);
    void sendLossReport(const std::vector< std::pair<int32_t, int32_t> >& losslist);

    bool processCtrl(const CPacket& ctrlpkt);

    /// @brief Process incoming control ACK packet.
    /// @param ctrlpkt incoming ACK packet
    /// @param currtime current clock time
    bool processCtrlAck(const CPacket& ctrlpkt, const time_point& currtime);

    /// @brief Process incoming control ACKACK packet.
    /// @param ctrlpkt incoming ACKACK packet
    /// @param tsArrival time when packet has arrived (used to calculate RTT)
    bool processCtrlAckAck(const CPacket& ctrlpkt, const time_point& tsArrival);

    /// @brief Process incoming loss report (NAK) packet.
    /// @param ctrlpkt incoming NAK packet
    bool processCtrlLossReport(const CPacket& ctrlpkt);

    /// @brief Process incoming handshake control packet
    /// @param ctrlpkt incoming HS packet
    bool processCtrlHS(const CPacket& ctrlpkt);

    /// @brief Process incoming drop request control packet
    /// @param ctrlpkt incoming drop request packet
    bool processCtrlDropReq(const CPacket& ctrlpkt);

    /// @brief Process incoming shutdown control packet
    bool processCtrlShutdown(const CPacket& ctrlpkt);
    bool processCtrlShutdown(int reason = 0); // For manual use
    /// @brief Process incoming user defined control packet
    /// @param ctrlpkt incoming user defined packet
    bool processCtrlUserDefined(const CPacket& ctrlpkt);

    /// @brief Update sender side socket data according to incoming ACK message.
    ///
    /// Incoming ACK message marks a point behind which everything is considered
    /// received correctly, or at least there's no need to worry about it. This
    /// requires to forget anything that refers to packets prior to this number.
    /// In case of a group member, this number reflects this state also for the
    /// whole group.
    ///
    /// @param ackdata_seqno    sequence number of a data packet being acknowledged
    bool revokeACKedSequences(int32_t ackdata_seqno, int32_t& w_last_sent_seqno);

    /// Pack a packet from a list of lost packets. Take the first one that is
    /// currently eligible, and simultaneously handle dropped packets.
    /// 
    /// @param packet [in, out] a packet structure to fill
    /// @return payload size on success, <=0 on failure
    int packLostData(CSndPacket& packet);

    /// Pack a specified packet for retransmission. In distinction to the
    /// version with no number, just get the packet, if it's still eligible.
    ///
    /// @param seq [in] the already known sequence to extract
    /// @param packet [in, out] a packet structure to fill
    /// @return payload size on success, <=0 on failure
    int packLostData(int32_t seqno, CSndPacket& packet);

    duration minRexmitInterval()
    {
        if (m_bPeerNakReport && m_config.iRetransmitAlgo != 0)
        {
            // Minimum required time interval since the last retransmission request.
            return optimisticRTT();
        }
        return duration();
    }
    bool retransmissionRateFit(size_t granted_size);
    void retransmissionConsumeLength(size_t payload_size);


public:
    enum PackResult
    {
        PACK_OK,           //< Packet extracted and prepared for sending.
        PACK_CONGESTED,    //< A new unscheduled packet is blocked by the flight window.
        PACK_UNAVAILABLE,  //< The socket or packet is no longer available.
        PACK_ERROR,        //< An invariant, encryption, or packet-filter failure.
        PACK_GATED         //< Waiting for key confirmation; keep the sender scheduled.
    };

    /// Delay before rechecking a socket that reported PACK_GATED.
    /// This is required because opening the gate may happen right
    /// after the call to packData() that returned PACK_GATED, so it
    /// should be simply repeated once.
    static const int GATED_RECHECK_MS = 5;

private:
    /// Pack a unique data packet (never sent so far) in CPacket for sending.
    /// @param packet [in, out] a CPacket structure to fill.
    ///
    /// @retval PACK_OK a packet has been extracted
    /// @retval PACK_GATED waiting for key confirmation; keep the sender scheduled
    /// @retval PACK_CONGESTED the flight window is full (unscheduled extraction only)
    /// @retval PACK_UNAVAILABLE nothing to send
    /// @retval PACK_ERROR packet preparation failed
    PackResult packUniqueData(CSndPacket& packet);
    PackResult packUniqueData(int32_t seqno, CSndPacket& packet);
    PackResult postExtractUniqueData(int current_sequence_number, const time_point& tsOrigin, CSndPacket& packet);


    /// Pack in CPacket the next data to be send. If the call succeeds, the sequence number
    /// of the packet is reserved and guaranteed to stay in the buffer. This should be later
    /// released by calling releaseSend(packet).
    ///
    /// @param packet [out] a CPacket structure to fill
    /// @param nexttime [out] Time when this socket should be next time picked up for processing.
    /// @param src_addr [out] Source address to pass to channel's sendto
    ///
    /// @retval PACK_OK A packet was extracted for sending, the socket should be rechecked at @a nexttime
    /// @retval PACK_GATED No packet now, but the socket should be rechecked at @a nexttime
    /// @retval PACK_CONGESTED The flight window is full; wait for an ACK to reschedule
    /// @retval PACK_UNAVAILABLE Nothing was extracted for sending, @a nexttime should be ignored
    /// @retval PACK_ERROR Packet preparation failed, @a nexttime should be ignored
    PackResult packData(CSndPacket& packet, time_point& nexttime, CNetworkInterface& src_addr);
    bool releaseSend();
    void removeSndLossUpTo(int32_t seq);
    PackResult packData(const SchedPacket& spec, CSndPacket& packet, CNetworkInterface& src_addr);

    /// Get the time for scheduling the packet. If the time is_zero,
    /// the request has been cancelled.
    ///
    /// @param previous time when the previous packet was sent over THIS PIPE.
    /// @param latest the latest possible time when the requested packert should be sent
    /// @return Scheduling time or zero time
    time_point getNextSendTime(const time_point& previous, const time_point& latest);

    bool defineSchedTimes(int32_t lo, int32_t hi, time_point& w_start, duration& w_step);
    void scheduleRexmitRange(int32_t lo, int32_t hi);

#if USE_RECEIVER_UNIT_POOL
    SRT_TSA_NEEDS_NONLOCKED(m_RcvTsbPdStartupLock, m_StatsLock, m_RecvLock, m_RcvLossLock, m_RcvBufferLock)
    int acquireDataPacket(CPacketUnitPool::UnitPtr& in_unit, CRcvQueue* provider);
#else
    /// Also needs unlocked srt::CUDTUnited::m_GlobControlLock.
    SRT_TSA_NEEDS_NONLOCKED(m_RcvTsbPdStartupLock, m_StatsLock, m_RecvLock, m_RcvLossLock, m_RcvBufferLock)
    int processData(CUnit* unit, CRcvQueue* provider);
#endif

    /// This function passes the incoming packet to the initial processing
    /// (like packet filter) and is about to store it effectively to the
    /// receiver buffer and do some postprocessing (decryption) if necessary
    /// and report the status thereof.
    ///
    /// @param incoming [in] The packet coming from the network medium
    /// @param w_new_inserted [out] Set false, if the packet already exists, otherwise true (packet added)
    /// @param w_next_tsbpd [out] Get the TSBPD time of the earliest playable packet after insertion
    /// @param w_was_sent_in_order [out] Set false, if the packet was belated, but had no R flag set.
    /// @param w_srt_loss_seqs [out] Gets inserted a loss, if this function has detected it.
    /// @param w_filter_loss_seqs [out] Gets inserted losses reported by the packet filter
    ///        when it is made to forget a packet that couldn't be decrypted.
    ///
    /// @return 0 The call was successful (regardless if the packet was accepted or not).
    /// @return -1 The call has failed: no space left in the buffer.
    /// @return -2 The incoming packet exceeds the expected sequence by more than a length of the buffer (irrepairable discrepancy).
    SRT_TSA_NEEDS_LOCKED(m_RcvBufferLock)
    int handleSocketPacketReception(std::vector<CRcvBuffer::UnitHandle>& incoming, bool& w_new_inserted, time_point& w_next_tsbpd, bool& w_was_sent_in_order, CUDT::loss_seqs_t& w_srt_loss_seqs, CUDT::loss_seqs_t& w_filter_loss_seqs);

    /// Check if the packet SHOULD BE decrypted, and decrypt it if needed.
    /// False is returned if:
    /// * The packet is not encrypted, while KMSTATE is SECURED ("should be" encrypted)
    /// * The decryption process failed
    ///
    /// @param w_packet Packet to be possibly decrypted
    /// @param w_filter_loss_seqs [out] Losses reported by the packet filter when it is made to forget a packet that failed decryption
    /// @return True if the packet need not be decrypted, or was successfully decrypted.
    SRT_TSA_NEEDS_LOCKED(m_RcvBufferLock)
    bool handlePacketDecryption(CPacket& w_packet, loss_seqs_t& w_filter_loss_seqs);

#if SRT_ENABLE_BONDING
    bool handleGroupPacketReception(CUDTGroup* grp, std::vector<CRcvBuffer::UnitHandle>& incoming, bool& w_was_sent_in_order, CUDT::loss_seqs_t& w_srt_loss_seqs, CUDT::loss_seqs_t& w_filter_loss_seqs);
#endif

    // This function is to return the packet's play time (time when
    // it is submitted to the reading application) of the given packet.
    // The version with `void*` is provided because the function body
    // is mostly common for bonding and non-bonding, while it needs
    // access to groups anyway, if present, and gets NULL in worst case.
#if SRT_ENABLE_BONDING
    time_point getPktTsbPdTime(CUDTGroup* grp, const CPacket& packet);
#else
    time_point getPktTsbPdTime(void* grp, const CPacket& packet);
#endif

    /// Checks and spawns the TSBPD thread if required.
    SRT_TSA_NEEDS_NONLOCKED(m_RcvTsbPdStartupLock)
    int checkLazySpawnTsbPdThread();

    void processClose();

    /// Process the request after receiving the handshake from caller.
    /// The @a packet param is passed here as non-const because this function
    /// will need to make a temporary back-and-forth endian swap; it doesn't intend to
    /// modify the object permanently.
    /// @param addr source address from where the request came
    /// @param packet contents of the packet
    /// @return URQ code, possibly containing reject reason
    int processConnectRequest(const sockaddr_any& addr, CPacket& packet);
    static void addLossRecord(std::vector<int32_t>& lossrecord, int32_t lo, int32_t hi);
    int32_t bake(const sockaddr_any& addr, int32_t previous_cookie = 0, int correction = 0);

    bool processKeepalive(const CPacket& ctrlpkt, const time_point& tsArrival);


    /// Retrieves the available size of the receiver buffer.
    /// Expects that m_RcvBufferLock is locked.
    SRT_TSA_NEEDS_LOCKED(m_RcvBufferLock)
    size_t getAvailRcvBufferSizeNoLock() const;

    void clearBuffers();

private: // Trace
    struct CoreStats
    {
        atomic_time_point tsStartTime;      // timestamp when the UDT entity is started
        stats::Sender sndr;                 // sender statistics
        stats::Receiver rcvr;               // receiver statistics

        int64_t m_sndDurationTotal;         // total real time for sending

        time_point tsLastSampleTime;        // last performance sample time
        int traceReorderDistance;
        double traceBelatedTime;

        int64_t sndDuration;                // real time for sending
        time_point sndDurationCounter;      // timers to record the sending Duration

    } m_stats;

public:
    static const int SELF_CLOCK_INTERVAL = 64;  // ACK interval for self-clocking
    static const int SEND_LITE_ACK = sizeof(int32_t); // special size for ack containing only ack seq
    static const int PACKETPAIR_MASK = 0xF;

    void copyCloseInfo(SRT_CLOSE_INFO&);

private: // Timers functions
#if SRT_ENABLE_BONDING
    time_point m_tsFreshActivation; // GROUPS: time of fresh activation of the link, or 0 if past the activation phase or idle
    time_point m_tsUnstableSince;   // GROUPS: time since unexpected ACK delay experienced, or 0 if link seems healthy
    time_point m_tsWarySince;       // GROUPS: time since an unstable link has first some response
#endif

    static const int BECAUSE_NO_REASON = 0, // NO BITS
                     BECAUSE_ACK       = 1 << 0,
                     BECAUSE_LITEACK   = 1 << 1,
                     BECAUSE_NAKREPORT = 1 << 2,
                     LAST_BECAUSE_BIT  =      3;

    void checkTimers();
    int checkACKTimer (const time_point& currtime);
    int checkNAKTimer(const time_point& currtime);
    void updateNAKInterval(const time_point& currtime, int loss_length);
    bool checkExpTimer (const time_point& currtime, int check_reason);  // returns true if the connection is expired
    void checkBlindRexmitTimer(const time_point& currtime);


private: // for UDP multiplexer
    CMultiplexer* m_pMuxer;

    // XXX THIS FIELD IS DUPLICATED IN CUDTSocket!!!
    sockaddr_any m_PeerAddr;   // peer address
    CNetworkInterface m_SourceAddr; // override UDP source address with this one when sending
    uint32_t m_piSelfIP[4];    // local UDP IP address
    int m_TransferIPVersion;   // AF_INET/6 that should be used to determine common payload size

public: // For SrtCongestion
    const CMultiplexer* muxer() { return m_pMuxer; }
    const CChannel* channel() { return m_pMuxer ? m_pMuxer->channel(): (CChannel*)NULL; }

private: // for epoll
    std::set<int> m_sPollID;                     // set of epoll ID to trigger
    void addEPoll(const int eid);
    void removeEPollEvents(const int eid);
    void removeEPollID(const int eid);
};

// DEBUG SUPPORT
HandshakeSide getHandshakeSide(SRTSOCKET s);

} // namespace srt

#endif
