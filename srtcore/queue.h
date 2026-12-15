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
   Yunhong Gu, last updated 01/12/2011
modified by
   Haivision Systems Inc.
*****************************************************************************/

#ifndef INC_SRT_QUEUE_H
#define INC_SRT_QUEUE_H

#include <list>
#include <map>
#include <queue>
#include <vector>
#include "common.h"
#include "packet.h"
#include "socketconfig.h"
#include "schedule_snd.h"
#include "netinet_any.h"
#include "utilities.h"

// You can change it to 0 to use the old solution,
// just note that it won't work with bonding.
#define USE_RECEIVER_UNIT_POOL 1

#if SRT_ENABLE_BONDING
    #ifndef USE_RECEIVER_UNIT_POOL
    #define USE_RECEIVER_UNIT_POOL 1
    #endif
#endif

// May change this setting on demand
#ifndef SRT_RCV_BUFFER_POOL_MAX_SERIES
#define SRT_RCV_BUFFER_POOL_MAX_SERIES 3
#endif

#ifndef SRT_RCV_BUFFER_POOL_SERIES_SIZE
#define SRT_RCV_BUFFER_POOL_SERIES_SIZE 128
#endif

namespace srt
{
class CChannel;
class CUDT;

#if !USE_RECEIVER_UNIT_POOL
class CUnitQueue;

struct CUnit
{
    CPacket m_Packet; // packet
    sync::atomic<bool> m_bTaken; // true if the unit is is use (can be stored in the RCV buffer).
    CUnitQueue* m_pParentQueue;
};

class CUnitQueue
{
public:
    /// @brief Construct a unit queue.
    /// @param mss Initial number of units to allocate.
    /// @param mss Maximum segment size meaning the size of each unit.
    /// @throws CUDTException SRT_ENOBUF.
    CUnitQueue(int initNumUnits, int mss);
    ~CUnitQueue();

public:
    int capacity() const { return m_iSize; }
    int size() const { return m_iSize - m_iNumTaken; }

public:
    /// @brief Find an available unit for incoming packet. Allocate new units if 90% or more are in use.
    /// @note This function is not thread-safe. Currently only CRcvQueue::worker thread calls it, thus
    /// it is not an issue. However, must be protected if used from several threads in the future.
    /// @return Pointer to the available unit, NULL if not found.
    CUnit* getNextAvailUnit();

    void makeUnitFree(CUnit* unit);

    void makeUnitTaken(CUnit* unit);

private:
    struct CQEntry
    {
        CUnit* m_pUnit;   // unit queue
        char*  m_pBuffer; // data buffer
        int    m_iSize;   // size of each queue

        CQEntry* m_pNext;
    };

    /// Increase the unit queue size (by @a m_iBlockSize units).
    /// Uses m_mtx to protect access and changes of the queue state.
    /// @return 0: success, -1: failure.
    int increase_();

    /// @brief Allocated a CQEntry of iNumUnits with each unit of mss bytes.
    /// @param iNumUnits a number of units to allocate
    /// @param mss the size of each unit in bytes.
    /// @return a pointer to a newly allocated entry on success, NULL otherwise.
    /* static - restore after removing m_pParentQueue */ CQEntry* allocateEntry(const int iNumUnits, const int mss);

private:
    CQEntry* m_pQEntry;    // pointer to the first unit queue
    CQEntry* m_pCurrQueue; // pointer to the current available queue
    CQEntry* m_pLastQueue; // pointer to the last unit queue
    CUnit* m_pAvailUnit; // recent available unit
    int m_iSize;  // total size of the unit queue, in number of packets
    sync::atomic<int> m_iNumTaken; // total number of valid (occupied) packets in the queue
    const int m_iMSS; // unit buffer size
    const int m_iBlockSize; // Number of units in each CQEntry.

private:
    CUnitQueue(const CUnitQueue&);
    CUnitQueue& operator=(const CUnitQueue&);
};

#else // if USE_RECEIVER_UNIT_POOL

// REPLACEMENT FOR CUnitQueue
class CPacketUnitPool
{
public:

    static const size_t MIN_SERIES_REQUIRED = 1,
                        MAX_SERIES_ALLOWED = SRT_RCV_BUFFER_POOL_MAX_SERIES;

    struct Unit
    {
        CPacket m_Packet;

        // The m_Packet will not own the buffer, instead
        // the buffer will be managed by m_Payload and only
        // assigned to m_Packet's data.
        FixedArray<char> m_Payload;

        Unit(size_t size): m_Payload(size)
        {
            m_Packet.m_pcData = m_Payload.data();
            m_Packet.setLength(0, size);
        }
    };

    // This pointer wrapper is modelled after the FIRST VERSION of std::auto_ptr.
    // Copying transferred ownership and turned the source into a weak pointer.
    // Note that the latest version of auto_ptr was using NULL as no-owner marker,
    // this however made it also noncopyable. In C++11 version this could be just
    // as well replaced by std::unique_ptr, or at least move semantics could make
    // it way better.
    struct UnitPtr
    {
        Unit* ptr;
        mutable bool owns; // use the trick from the old auto_ptr
        UnitPtr(): ptr(NULL), owns(false) {}

        static UnitPtr from(Unit* p) { UnitPtr u; u.ptr = p; u.owns = true; return u; }

        Unit* operator->() { return ptr; }
        const Unit* operator->() const { return ptr; }
        Unit& operator*() { return *ptr; }
        const Unit& operator*() const { return *ptr; }

        void allocate(size_t bufsize)
        {
            if (ptr && owns)
                delete ptr;
            ptr = new Unit(bufsize);
            owns = true;
        }

        ~UnitPtr();

        void swap(UnitPtr& theOther)
        {
            std::swap(ptr, theOther.ptr);
            std::swap(owns, theOther.owns);
        }

        UnitPtr(const UnitPtr& victim)
        {
            ptr = victim.ptr;
            owns = victim.owns;
            victim.owns = false;
        }

        // Unfortunately, the assignment operator is required because
        // it's used by standard algorithms; C++03 must do this without
        // explicit move semantics. We can only hope that tautology resulting
        // from creating a default object and checking the condition for
        // emptiness can be elided. There's also no self-assignment prevention.
        UnitPtr& operator=(const UnitPtr& victim)
        {
            if (owns && ptr)
                delete ptr;
            ptr = victim.ptr;
            owns = victim.owns; // Could also copy unowned one!
            victim.owns = false;
            return *this;
        }

        // Needed for assertion
        bool operator==(const UnitPtr& other) const { return ptr == other.ptr; }
        bool operator!=(const UnitPtr& other) const { return ptr != other.ptr; }

        bool operator==(const Unit* other) const { return ptr == other; }
        bool operator!=(const Unit* other) const { return ptr != other; }

        // Use in condition
        operator bool() const { return ptr; }
        bool operator !() const { return !ptr; }

        Unit* get() { return ptr; }
        const Unit* get() const { return ptr; }
    };

    typedef std::vector<UnitPtr> UnitContainer;

    // This is the container that should be at hand for the
    // user object. No mutex protection, it's at the responsibility
    // of the user object. Utility functions are provided to pickup
    // or peeking.

    bool hand_retrieve()
    {
        bool ret = retrieveSeries((m_HandSeries));
        SRT_ASSERT(ret);
        return ret;
    }

    bool hand_refill()
    {
        if (!m_HandSeries.empty())
            return true;

        return hand_retrieve();
    }

    void hand_return(UnitPtr& from)
    {
        SRT_ASSERT(!! from);
        m_HandSeries.push_back(UnitPtr());
        from.swap(m_HandSeries.back());
    }

    Unit* hand_peek() const
    {
        if (m_HandSeries.empty())
            return NULL;
        SRT_ASSERT(!! m_HandSeries.back().ptr);
        return m_HandSeries.back().ptr;
    }

    void hand_pull_raw(UnitPtr& target)
    {
        SRT_ASSERT(!m_HandSeries.empty());
        PullBack_raw((m_HandSeries), (target));
    }

    bool hand_pull(UnitPtr& target)
    {
        if (!hand_refill())
            return false;

        hand_pull_raw((target));
        return true;
    }

    // For convenience
    size_t hand_size() const { return m_HandSeries.size(); }

    UnitContainer m_HandSeries;

    static void allocateOneSeries(UnitContainer& series, size_t series_size, size_t unit_size);

private:

    // UpperBuffer: Contains entry series.
    SRT_TSA_GUARDED_BY(m_UpperLock)
    std::vector<UnitContainer> m_Series;
    mutable sync::Mutex m_UpperLock; // LEAF LOCK

    // LowerBuffer: Single packet units collected
    // after being returned from the receiver buffer.
    SRT_TSA_GUARDED_BY(m_LowerLock)
    UnitContainer m_RecycledUnits;
    SRT_TSA_LOCK_ORDERS_BEFORE(m_UpperLock)
    mutable sync::Mutex m_LowerLock;

    size_t m_zUnitSize;
    size_t m_zSeriesSize;

    sync::atomic<size_t> m_zMaxSeries;

public:

    // For UT only, to verify parameters
    size_t condenser_size() const
    {
        m_LowerLock.lock();
        size_t r = m_RecycledUnits.size();
        m_LowerLock.unlock();
        return r;
    }

    size_t solid_size() const
    {
        m_UpperLock.lock();
        size_t r = m_Series.size();
        m_UpperLock.unlock();
        return r * m_zSeriesSize;
    }

    size_t total_size() const
    {
        return condenser_size() + solid_size() + hand_size();
    }

    // Parameter order is consistent with those of CUnitQueue.
    // series_size: the size of the series (amortization size)
    // unit_size: size of every packet unit
    CPacketUnitPool(size_t series_size, size_t unitsize):
        m_zUnitSize(unitsize),
        m_zSeriesSize(series_size),
        m_zMaxSeries(MAX_SERIES_ALLOWED) // default, changeable
    {
        m_RecycledUnits.reserve(series_size);
    }

    void setMaxSeries(size_t max)
    {
        m_zMaxSeries = max;
        updateLimits();
    }

    void updateLimits();

    // To be called by Multiplexer's reader to get fresh units
    // to read packets into.
    bool retrieveSeries(UnitContainer& series);

    // The receiver buffer has revoked that entry and wants
    // to delete it (or give it back to the pool).
    void returnUnit(UnitPtr& returned_entry);

    void returnUnitSeries(UnitContainer& series);

    // For assertion only.
    bool verifySeries(const UnitContainer& series) const
    {
        bool out = true;
        for (UnitContainer::const_iterator i = series.begin(); i != series.end(); ++i)
            out = out && i->ptr;
        return out;
    }
};

#endif

// NOTE: SocketHolder was moved here because it's a dependency of
// CSendOrderList, so it must be first defined.
struct SocketHolder
{
    typedef std::list<SocketHolder> socklist_t;
    typedef socklist_t::iterator sockiter_t;
    typedef MaybeIterator< std::list<SocketHolder> > sockrep_t;
    static const size_t heap_npos = std::string::npos;
    static sockrep_t none() { return sockrep_t(); }
    static sockrep_t rep(socklist_t& cont, sockiter_t iti)
    {
        return sockrep_t(cont, iti);
    }

    enum State
    {
        NONEXISTENT = -2,
        BROKEN = -1,
        INIT = 0,
        PENDING = 1,
        ACTIVE = 2
    };

    // Used by SendOrder.
    enum EReschedule
    {
        DONT_RESCHEDULE = 0,
        DO_RESCHEDULE   = 1
    };

    static std::string StateStr(State);

    State m_State;
    class CUDTSocket* m_pSocket;

    // Time when the connection request should expire. Contains zero,
    // if there was no request.
    sync::steady_clock::time_point m_tsRequestTTL;

    // SRT connection peer address
    sockaddr_any m_PeerAddr;

    struct UpdateNode
    {
        // Time when the socket needs to be picked up for update.
        typedef sync::steady_clock::time_point key_type;
        key_type time;
        size_t pos;

        // Access methods
        static key_type& key(sockrep_t i) { return i->m_UpdateOrder.time; }
        static size_t& position(sockrep_t i) { return i->m_UpdateOrder.pos; }
        static sockrep_t none() { return sockrep_t(); }
        static bool order(key_type left, key_type right) { return left < right; }

        UpdateNode() : pos(heap_npos) {}

    } m_UpdateOrder;

    struct SendNode
    {
        // Time when sending through this socket should happen.
        typedef sync::steady_clock::time_point key_type;
        key_type time;
        size_t pos;

        // Access methods
        static key_type& key(sockrep_t i) { return i->m_SendOrder.time; }
        static size_t& position(sockrep_t i) { return i->m_SendOrder.pos; }
        static sockrep_t none() { return sockrep_t(); }
        static bool order(key_type left, key_type right) { return left < right; }

        SendNode() : pos(heap_npos) {}

        // private utilities

        // Checks if the position is not set to a trap representation
        bool pinned() const { return pos != heap_npos; }

        // Position 0 means that this is the earliest element and this
        // element would be returned from the next pop() call.
        bool is_top() const { return pos == 0; }

    } m_SendOrder;

#if SRT_ENABLE_THREAD_DEBUG
    UniquePtr<sync::Condition::ScopedNotifier> m_sanitized_cond;

    // Declare given condition variable that the thread running this
    // object will be responsible for notifying this CV.
    void addCondSanitizer(sync::Condition& cond)
    {
        m_sanitized_cond.reset(new sync::Condition::ScopedNotifier(cond));
    }
#endif

    SocketHolder():
        m_State(INIT),
        m_pSocket(NULL),
        m_tsRequestTTL()
    {
    }

    // To return true the socket must be:
    // - at least in PENDING state
    // - have equal address
    // The w_ttl and w_state are filled always, regardless of the result.
    enum MatchState { MS_OK = 0, MS_INVALID_STATE = 1, MS_INVALID_ADDRESS = 2, MS_INVALID_DATA = 3 };
    static std::string MatchStr(MatchState);

    MatchState checkIncoming(const sockaddr_any& peer_addr,
            sync::steady_clock::time_point& w_ttl,
            State& w_state) const
    {
        w_ttl = m_tsRequestTTL;
        w_state = m_State;

        if (!m_pSocket)
            return MS_INVALID_DATA;

        if (peer_addr != m_PeerAddr)
            return MS_INVALID_ADDRESS;

        if (int(m_State) > int(INIT))
            return MS_OK;

        return MS_INVALID_STATE;
    }

    SRTSOCKET id() const;
    SRTSOCKET peerID() const;
    sockaddr_any peerAddr() const;

    static SocketHolder initial(CUDTSocket* so)
    {
        SocketHolder that;

        that.m_pSocket = so;
        that.m_State = INIT;

        return that;
    }

    void setConnector(const sockaddr_any& addr, const sync::steady_clock::time_point& ttl)
    {
        m_State = PENDING;
        m_PeerAddr = addr;
        m_tsRequestTTL = ttl;
    }

    // This function is executed when the connection-pending state
    // is withdrawn and the socket turns into CONNECTED or BROKEN
    // state, according to the flags.
    void setConnectedState();

    SRTSOCKET setBrokenPeer()
    {
        m_State = BROKEN;
        return peerID();
    }

    // Debug support
    std::string report() const;
};

// REPLACEMENT FOR CSndUList 

class CSendOrderList
{
    // TEST IF REQUIRED API
public:
    CSendOrderList(sync::Mutex& emx);

    void resetAtFork();

    /// Advice the given socket to be scheduled for sending in the sender queue.
    /// If the socket isn't yet in the queue, it will be added with given time.
    /// If it's there already, then depending on @a reschedule:
    ///    * with DONT_RESCHEDULE, nothing will be done
    ///    * with DO_RESCHEDULE, the socket will be updated with given time (@a ts)
    /// @param [in] point node pointer to the socket holder in the multiplexer
    /// @param [in] reschedule if the timestamp should be rescheduled
    /// @param [in] ts the next time to trigger sending logic on the CUDT
    /// @return True, if the socket was scheduled for given time
    SRT_TSA_NEEDS_LOCKED(m_ExternLock)
    bool update(SocketHolder::sockrep_t point, SocketHolder::EReschedule reschedule, sync::steady_clock::time_point ts = sync::steady_clock::now());

    /// Blocks until the time comes to pick up the heap top.
    /// The call remains blocked as long as:
    /// - the heap is empty
    /// - the heap top element's run time is in the future
    /// - no other thread has forcefully interrupted the wait
    /// @return the node that is ready to run, or NULL on interrupt
    SRT_TSA_NEEDS_LOCKED(m_ExternLock)
    SocketHolder::sockrep_t wait(sync::UniqueLock& lk);

    // This function moves the node throughout the heap to put
    // it into the right place.
    SRT_TSA_NEEDS_LOCKED(m_ExternLock)
    bool requeue(SocketHolder::sockrep_t point, const sync::steady_clock::time_point& uptime);

    /// Remove UDT instance from the list.
    /// @param [in] u pointer to the UDT instance
    SRT_TSA_NEEDS_LOCKED(m_ExternLock)
    void remove(SocketHolder::sockrep_t point)
    {
        m_Schedule.erase(point);
    }

    SRT_TSA_NEEDS_LOCKED(m_ExternLock)
    void notify_schedule()
    {
        m_ListCond.notify_all();
    }

    /// Signal to stop waiting in waitNonEmpty().
    SRT_TSA_NEEDS_NONLOCKED(m_ExternLock) // will lock itself
    void signalInterrupt();

    void setRunning()
    {
        m_bRunning = true;
    }

    void stop()
    {
        m_bRunning = false;
    }

private:

    HeapSet<SocketHolder::sockrep_t, SocketHolder::SendNode> m_Schedule;

    friend class CSndQueue;

    // Design-patching.
    // This lock must be applied when a socket is removed from the
    // multiplexer. This must be done so to prevent another thread from
    // reaching out to the order container containing nodes begin now removed.

    sync::Mutex&    m_ExternLock; // pinned into CMultiplexer::m_SocketsLock
    mutable sync::Condition m_ListCond;
    sync::atomic<bool> m_bRunning;
};

struct LinkStatusInfo
{
    CUDT*        u;
    SRTSOCKET    id;
    int          errorcode;
    sockaddr_any peeraddr;
    int          token;

    struct HasID
    {
        SRTSOCKET id;
        HasID(SRTSOCKET p)
            : id(p)
        {
        }
        bool operator()(const LinkStatusInfo& i) { return i.id == id; }
    };
};

struct CMultiplexer;

class CSndQueue
{
    friend class TestMockCUDT;
    friend class CUDT;
    friend class CUDTUnited;
    friend struct CMultiplexer;

    CMultiplexer* m_parent;

    CSndQueue(CMultiplexer* parent);
public:
    ~CSndQueue();

public:
    void resetAtFork();
    // XXX There's currently no way to access the socket ID set for
    // whatever the queue is currently working for. Required to find
    // some way to do this, possibly by having a "reverse pointer".
    // Currently just "unimplemented".
    std::string CONID() const { return ""; }

    /// Initialize the sending queue.
    /// @param [in] c UDP channel to be associated to the queue
    /// @param [in] t Timer
    void init(CChannel* c);

    void setClosing() { m_bClosing = true; }
    void stop();

private:
    typedef void* worker_fn(void*);
#define DEFINE_FWD(classname, name) \
    static void* name##_fwd(void* param) { classname* self = (classname*)param; self->name(); return NULL; }


    void workerSendOrder();
    DEFINE_FWD(CSndQueue, workerSendOrder);
    void workerPacketScheduler();
    DEFINE_FWD(CSndQueue, workerPacketScheduler);

#undef DEFINE_FWD

    worker_fn* m_pWorkerFunction;
    
    sync::CThread m_WorkerThread;

    CSendOrderList m_SendOrderList; // List of socket instances for data sending
    CChannel*     m_pChannel;  // The UDP channel for data sending

    sync::atomic<bool> m_bClosing;            // closing the worker

    SendScheduler m_Scheduler;

    worker_fn* SelectWorkerFunction();

public:
    bool stopped() const { return !m_WorkerThread.joinable(); }

#if defined(SRT_DEBUG_SNDQ_HIGHRATE) //>>debug high freq worker
    sync::steady_clock::duration m_DbgPeriod;
    mutable sync::steady_clock::time_point m_DbgTime;
    struct
    {
        unsigned long lIteration;   //
        unsigned long lSleepTo;     // SleepTo
        unsigned long lNotReadyPop; // Continue
        unsigned long lSendTo;
        unsigned long lNotReadyTs;
        unsigned long lCondWait; // block on m_WindowCond
    } mutable m_WorkerStats;
#endif /* SRT_DEBUG_SNDQ_HIGHRATE */

private:

#if HVU_ENABLE_LOGGING
    static sync::atomic<int> m_counter;
#endif

    CSndQueue(const CSndQueue&);
    CSndQueue& operator=(const CSndQueue&);
};

class CRcvQueue
{
    friend class CUDT;
    friend class CUDTUnited;
    friend struct CMultiplexer;

    CMultiplexer* m_parent;

    CRcvQueue(CMultiplexer* parent);
public:
    ~CRcvQueue();

public:
    void resetAtFork();
    // XXX There's currently no way to access the socket ID set for
    // whatever the queue is currently working. Required to find
    // some way to do this, possibly by having a "reverse pointer".
    // Currently just "unimplemented".
    std::string CONID() const { return ""; }

    /// Initialize the receiving queue.
    /// @param [in] size queue size
    /// @param [in] mss maximum packet size
    /// @param [in] version IP version
    /// @param [in] hsize hash table size
    /// @param [in] c UDP channel to be associated to the queue
    /// @param [in] t timer
    void init(int size, size_t payload, CChannel* c);

    /// Read a packet for a specific UDT socket id.
    /// @param [in] id Socket ID
    /// @param [out] packet received packet
    /// @return Data size of the packet
    //int recvfrom(SRTSOCKET id, CPacket& to_packet);

    void setClosing() { m_bClosing = true; }

    void stop();

#if USE_RECEIVER_UNIT_POOL
    // No need to expose it. Use viewUnit or retrieveUnit directly.
#else
    CUnitQueue* getBufferQueue() { return m_pUnitQueue; }
#endif

    bool stopped() const { return !m_WorkerThread.joinable(); }

private:
    static void*  worker_fwd(void* param)  ATR_NOEXCEPT;
    void worker()  ATR_NOEXCEPT;
    sync::CThread m_WorkerThread;
    // Subroutines of worker
    EReadStatus worker_RetrieveAndProcessUnit(EConnectStatus& w_cst, const CPacket*& w_pkt, SRTSOCKET& w_id);
    EReadStatus worker_DropIncomingPacket(sockaddr_any& w_addr);
    EConnectStatus worker_ProcessUnit(SRTSOCKET id, CUnit* unit, const sockaddr_any& sa, const CPacket*& w_pkt);
    EConnectStatus worker_ProcessConnectionRequest(CPacket& packet, const sockaddr_any& sa);
    EConnectStatus worker_RetryOrRendezvous(CUDT* u, const CPacket& packet);
    EConnectStatus worker_ProcessAddressedPacket(SRTSOCKET id, CUnit* unit, const sockaddr_any& sa);
    bool worker_TryAcceptedSocket(const CPacket& packet, const sockaddr_any& addr);

#if USE_RECEIVER_UNIT_POOL
    CPacketUnitPool::Unit* viewUnit();

    // XXX Consider making these two public, instead of friending PacketFilterCollector
    void retrieveUnit_raw(CPacketUnitPool::UnitPtr& to);
    bool retrieveUnit(CPacketUnitPool::UnitPtr& to);

    void returnUnit(CPacketUnitPool::UnitPtr& from)
    {
        SRT_ASSERT(!! from);
        m_pUnitPool->hand_return((from));
        SRT_ASSERT(!! m_pUnitPool->m_HandSeries.back().ptr);
    }
    friend struct PacketFilterCollector; // unsure, may be not required
#endif

private:

#if USE_RECEIVER_UNIT_POOL

    // EITHER of these two is set to a certain value.
    // If this is m_pUnitPool, it's managed inside this object.
    UniquePtr<CPacketUnitPool> m_pUnitPool;
#else
    CUnitQueue*   m_pUnitQueue; // The received packet queue
#endif
    CChannel*     m_pChannel;   // UDP channel for receiving packets

    size_t m_zPayloadSize;     // packet payload size

    sync::atomic<bool> m_bClosing; // closing the worker
#if HVU_ENABLE_LOGGING
    static sync::atomic<int> m_counter; // A static counter to log RcvQueue worker thread number.
#endif

private:
    bool setListener(CUDT* u);
    CUDT* getListener();
    bool removeListener(CUDT* u);
    void storePktClone(SRTSOCKET id, const CPacket& pkt);
    void kick();

    /// @brief Update status of connections in the pending queue.
    /// Stop connecting if TTL expires. Resend handshake request every 250 ms if no response from the peer.
    /// @param rst result of reading from a UDP socket: received packet / nothing read / read error.
    /// @param cst target status for pending connection: reject or proceed.
    /// @param pktIn packet received from the UDP socket.
    void updateConnStatus(EReadStatus rst, EConnectStatus cst, const CPacket* pkt);

private:
    sync::CSharedObjectPtr<CUDT> m_pListener;        // pointer to the (unique, if any) listening UDT entity

    void registerConnector(const SRTSOCKET&                      id,
                           CUDT*                                 u,
                           const sockaddr_any&                   addr,
                           const sync::steady_clock::time_point& ttl);
    void removeConnector(const SRTSOCKET& id);

    typedef std::map<SRTSOCKET, std::queue<CPacket*> > qmap_t;
    // Protected by m_BufferLock; not annotated with SRT_TSA_GUARDED_BY
    // because CUniqueSync (used in storePktClone) is not TSA-aware.
    qmap_t          m_mBuffer; // temporary buffer for rendezvous connection request
    sync::Mutex     m_BufferLock; // LEAF LOCK
    sync::Condition m_BufferCond;

private:
    CRcvQueue(const CRcvQueue&);
    CRcvQueue& operator=(const CRcvQueue&);
};


struct CMultiplexer
{
    typedef std::list<SocketHolder> socklist_t;
    typedef socklist_t::iterator sockiter_t;
    typedef srt::hash_map<SRTSOCKET, socklist_t::iterator> sockmap_t;

    struct CRL
    {
        SRTSOCKET                      m_iID;      // SRT socket ID (self)
        CUDT*                          m_pUDT;     // CUDT instance
        socklist_t::iterator           m_it;
        sockaddr_any                   m_PeerAddr; // SRT sonnection peer address
        sync::steady_clock::time_point m_tsTTL;    // the time that this request expires
    };
    std::list<CRL> m_lRendezvousID; // The sockets currently in rendezvous mode

    size_t nsockets() const { return m_zSockets; }
    bool empty() const { return m_zSockets == 0; }

    enum AcquisitionControl
    {
        ACQ_RELAXED = 0,
        ACQ_ACQUIRE = 1
    };

private:

    // Clang TSA is so stupid that it would block ordering
    // declaration just because it is in the private section
#if SRT_ENABLE_CLANG_TSA
    friend class CUDTUnited;
#endif

    // Dissolution might be a better idea, but this is better for separation.
    friend class CSndQueue;

    int m_iID; // multiplexer ID

    // SRT_TSA_ORDER(cannot verify): SRT_TSA_LOCK_ORDERS_AFTER(CUDTUnited::m_GlobControlLock)
    // reason: CUDTUnited is incomplete here; checked by the reverse annotation on CUDTUnited::m_GlobControlLock.
    mutable sync::Mutex m_SocketsLock;

    socklist_t m_Sockets;
    sync::atomic<size_t> m_zSockets; // size cache

    // Run-once guard of breakAllSocketsOnBrokenMedium(): the channel
    // stays broken forever, while the receive worker keeps iterating.
    sync::atomic<bool> m_bBrokenMediumHandled;

    // Mapper id -> node
    sockmap_t m_SocketMap;

    // Functional orders
    HeapSet<SocketHolder::sockrep_t, SocketHolder::UpdateNode> m_UpdateOrderList;
    // Send order is contained in the CSndQueue class.

    // Peer ID to Agent ID mapping
    std::map<SRTSOCKET, SRTSOCKET> m_RevPeerMap;

    CSndQueue     m_SndQueue; // The sending queue
    CRcvQueue     m_RcvQueue; // The receiving queue
    CChannel*     m_pChannel;  // The UDP channel for sending and receiving

    sockaddr_any m_SelfAddr;

    CSrtMuxerConfig m_mcfg;

    // XXX if this helps anyhow, this field can be also
    // just boolean. It's not checked, if it contains the
    // right thread number, only if this is set to a valid
    // thread value or remains default ("no thread"). This
    // value might be useful with debugging though.
    sync::CThread::id m_ReservedDisposal;

public:

    // CAREFUL with this function. This will close the channel
    // regardless if it's in use.
    bool tryCloseIfEmpty();

    /// @brief Check if every socket pinned to this multiplexer is past
    /// the working states (OPENED, LISTENING, CONNECTING, CONNECTED):
    /// none can exchange datagrams over the channel anymore. Lets
    /// tryCloseIfEmpty() stop the workers of a VIRTUAL multiplexer while
    /// dead sockets stay pinned until the GC reaps them.
    bool noWorkingSockets() const;

    CChannel* channel() { return m_pChannel; }
    const CChannel* channel() const { return m_pChannel; }
    int id() const { return m_iID; }
    sockaddr_any selfAddr() const { return m_SelfAddr; }
    const CSrtMuxerConfig& cfg() const { return m_mcfg; }

    void setClosing()
    {
        m_SndQueue.setClosing();
        m_RcvQueue.setClosing();
    }

    // This function checks if the current thread isn't any of
    // the worker threads. If it is, destruction of a multiplexer
    // must be rejected. This may still happen later in the GC,
    // but synchronous closing in this situation is simply not possible.
    bool isSelfDestructAttempt()
    {
        return sync::this_thread_is(m_SndQueue.m_WorkerThread)
            || sync::this_thread_is(m_RcvQueue.m_WorkerThread);
    }

    void stopWorkers()
    {
        m_SndQueue.stop();
        m_RcvQueue.stop();
    }

    // This call attempts to reserve the disposal action to the
    // current thread. This is successful, if the disposal reservation
    // has not been set. If it was set, reservation fails, and this
    // function returns false; in this case the thread that attempted
    // the reservation shall not try to access this multiplexer after
    // it releases m_GlobControlLock. If reservation succeeds, the thread
    // that attempted the reservation is obliged to call stopWorkers()
    // to make sure that all threads using this multiplexer have exit
    // (with m_GlobControlLock lifted for that action), and then delete it,
    // under restored m_GlobControlLock.
    bool reserveDisposal();

    // Lifts the reservation of reserveDisposal() when the multiplexer must
    // stay: its workers are stopped, but dead sockets still pin it. A
    // reservation left standing makes every later reserveDisposal() fail,
    // so no thread ever disposes of the multiplexer.
    void releaseDisposal();

    // For testing
    std::string testAllSocketsClear();

    bool addSocket(CUDTSocket* s);
    bool deleteSocket(SRTSOCKET id);
    bool setConnected(SRTSOCKET id);
    bool setBroken(SRTSOCKET id);

    SRT_TSA_NEEDS_LOCKED(m_SocketsLock)
    bool setBrokenInternal(SRTSOCKET id);

    void setBrokenDirect(sockiter_t);

    CUDTSocket* findAgent(SRTSOCKET id, const sockaddr_any& remote_addr, SocketHolder::State& w_state, AcquisitionControl acq = ACQ_RELAXED);
    CUDTSocket* findPeer(SRTSOCKET id, const sockaddr_any& remote_addr, AcquisitionControl acq = ACQ_RELAXED);

    /// @brief Check if any socket of this multiplexer records the given
    /// address as its peer address (a handshake still in flight is
    /// covered by the CUDTSocket's own stamp). Linear in the sockets of
    /// this multiplexer; run per incoming NEW connection request.
    ///
    /// @param addr peer address to look for.
    /// @param for_peer_id peer id exempt: a request carrying it is a
    /// retransmission of the connection holding the address.
    /// @param w_occupant if not NULL, set to the id of the socket that
    /// holds the address when returning true.
    /// @return true if such a socket was found, false otherwise.
    bool hasPeerAddr(const sockaddr_any& addr, SRTSOCKET for_peer_id, SRTSOCKET* w_occupant = NULL) const;

    /// @brief Remove a socket from the connection pending list.
    /// @param id socket ID.
    void removeRID(const SRTSOCKET& id);

    void expirePending(SocketHolder& sh);

    /// @brief Break every socket of this multiplexer that is connecting,
    /// connected or listening, because the channel reported its medium
    /// broken (CChannel::isBroken()); runs exactly once, called by the
    /// receive worker. Sockets are snapshotted under m_SocketsLock and
    /// broken with the lock released - breaking takes other locks and
    /// emits epoll wakeups.
    void breakAllSocketsOnBrokenMedium();

    bool qualifyToHandleRID(EReadStatus                  rst,
                         EConnectStatus               cst,
                         SRTSOCKET                    iDstSockID,
                         std::vector<LinkStatusInfo>& toRemove,
                         std::vector<LinkStatusInfo>& toProcess);

    /// @brief Locate a socket in the connection pending queue.
    /// @param addr source address of the packet received over UDP (peer address).
    /// @param id socket ID.
    /// @return a pointer to CUDT instance retrieved, or NULL if nothing was found.
    CUDT* retrieveRID(const sockaddr_any& addr, SRTSOCKET id) const;

    /// Remove the failed sockets from the connection pending queue.
    void removeFailedRID(const std::vector<LinkStatusInfo>& toRemove);
    void registerCRL(const CRL& setup);
    void removeConnector(const SRTSOCKET& id) { return m_RcvQueue.removeConnector(id); }
    void setReceiver(CUDT* u);

    // Order handling
    void updateUpdateOrder(SRTSOCKET id, const sync::steady_clock::time_point& tnow);
    void rollUpdateSockets(const sync::steady_clock::time_point& tnow_minus_syn);

#if USE_RECEIVER_UNIT_POOL
    CPacketUnitPool* getBufferQueue() { return m_RcvQueue.m_pUnitPool.get(); }
#else
    CUnitQueue* getBufferQueue() { return m_RcvQueue.m_pUnitQueue; }
#endif

    // Constructor should reset all pointers to NULL
    // to prevent dangling pointer when checking for memory alloc fails
#if HAVE_CXX11

    CMultiplexer()
        : m_iID(-1)
        , m_SndQueue(this)
        , m_RcvQueue(this)
        , m_pChannel(NULL)
        , m_ReservedDisposal()
    {
        m_SocketMap.reserve(1024); // reserve buckets - std::unordered_map version
    }

#else

    CMultiplexer()
        : m_iID(-1)
        , m_SocketMap(1024) // reserve buckets - gnu::hash_map version
        , m_SndQueue(this)
        , m_RcvQueue(this)
        , m_pChannel(NULL)
        , m_ReservedDisposal()
    {
    }

    // "Copying" means to create an empty multiplexer. You can't
    // copy a multiplexer; copying is only formally required to
    // fulfill the Copiable requirements so that it can be used
    // in containers. This is required for map::operator[], and
    // CopyConstructible requirement for a mapped type is lifted
    // only in C++11.
    CMultiplexer(const CMultiplexer&)
        : m_iID(-1)
        , m_SocketMap(1024) // reserve buckets - gnu::hash_map version
        , m_SndQueue(this)
        , m_RcvQueue(this)
        , m_pChannel(NULL)
        , m_ReservedDisposal()
    {
    }
#endif

    void resetAtFork();
    void close();
    void stop();
    ~CMultiplexer();

    bool removeListener(CUDT* u) { return m_RcvQueue.removeListener(u); }
    int setListener(CUDT* u) { return m_RcvQueue.setListener(u); }
    CUDT* getListener() { return m_RcvQueue.getListener(); }

    void configure(int32_t id, const CSrtConfig& config, const sockaddr_any& reqaddr, const SYSSOCKET* udpsock,
                   const SRT_VirtualTransportConfig* vtcfg = NULL, bool conclusion_first = false);

    // Update the socket in the sender list according to current time.
    // Already scheduled sockets with future time will be ordered after it.
    sync::steady_clock::time_point updateSendNormal(CUDTSocket* s);

    // Update the socket in the sender list with high priority (should
    // precede everything that is in the list, except earlier added high
    // priority packets).
    void updateSendFast(CUDTSocket* s);

    void removeSender(CUDT* u);

    // Drop all scheduled tasks of the socket (they keep the socket busy).
    void withdrawScheduled(SRTSOCKET id) { m_SndQueue.m_Scheduler.withdraw(id); }
    // SCHEDULER API

    // Out of line: hash_map makes the multiplexer layout depend on the C++ standard.
    SendScheduler& sendScheduler();

    void scheduleSend(CUDTSocket* src, int32_t seqno, sched::Type type,
            const sync::steady_clock::time_point& when,
            const sync::steady_clock::time_point& delivery);
    // Recheck pending packets after a flight-window or key-readiness change.
    void notifyScheduledSendReady();

};

} // namespace srt

#if USE_RECEIVER_UNIT_POOL
// Allow calling the global swap
namespace std
{
    inline void swap(::srt::CPacketUnitPool::UnitPtr& u1, ::srt::CPacketUnitPool::UnitPtr& u2)
    {
        u1.swap(u2);
    }
}
#endif

#endif
