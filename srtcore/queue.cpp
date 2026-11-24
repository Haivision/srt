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
   Yunhong Gu, last updated 05/05/2011
modified by
   Haivision Systems Inc.
*****************************************************************************/

#include "platform_sys.h"
#include "queue.h"

#include <cstring>

#include "common.h"
#include "api.h"
#include "netinet_any.h"
#include "hvu_threadname.h"
#include "sync.h"
#include "logging.h"

using namespace std;
using namespace srt::sync;
using namespace srt::logging;
using namespace hvu; // ThreadName

namespace srt
{

#if ! USE_RECEIVER_UNIT_POOL

CUnitQueue::CUnitQueue(int initNumUnits, int mss)
    : m_iNumTaken(0)
    , m_iMSS(mss)
    , m_iBlockSize(initNumUnits)
{
    CQEntry* tempq = allocateEntry(m_iBlockSize, m_iMSS);

    if (tempq == NULL)
        throw CUDTException(MJ_SYSTEMRES, MN_MEMORY);

    m_pQEntry = m_pCurrQueue = m_pLastQueue = tempq;
    m_pQEntry->m_pNext = m_pQEntry;

    m_pAvailUnit = m_pCurrQueue->m_pUnit;

    m_iSize = m_iBlockSize;
}

CUnitQueue::~CUnitQueue()
{
    CQEntry* p = m_pQEntry;

    while (p != NULL)
    {
        delete[] p->m_pUnit;
        delete[] p->m_pBuffer;

        CQEntry* q = p;
        if (p == m_pLastQueue)
            p = NULL;
        else
            p = p->m_pNext;
        delete q;
    }
}

CUnitQueue::CQEntry* CUnitQueue::allocateEntry(const int iNumUnits, const int mss)
{
    CQEntry* tempq = NULL;
    CUnit* tempu   = NULL;
    char* tempb    = NULL;

    try
    {
        tempq = new CQEntry;
        tempu = new CUnit[iNumUnits];
        tempb = new char[iNumUnits * mss];
    }
    catch (...)
    {
        delete tempq;
        delete[] tempu;
        delete[] tempb;

        LOGC(rslog.Error, log << "CUnitQueue: failed to allocate " << iNumUnits << " units.");
        return NULL;
    }

    for (int i = 0; i < iNumUnits; ++i)
    {
        tempu[i].m_bTaken = false;
        tempu[i].m_pParentQueue = this;
        tempu[i].m_Packet.m_pcData = tempb + i * mss;
    }

    tempq->m_pUnit   = tempu;
    tempq->m_pBuffer = tempb;
    tempq->m_iSize   = iNumUnits;

    return tempq;
}

int CUnitQueue::increase_()
{
    const int numUnits = m_iBlockSize;
    HLOGC(qrlog.Debug, log << "CUnitQueue::increase: Capacity" << capacity() << " + " << numUnits << " new units, " << m_iNumTaken << " in use.");

    CQEntry* tempq = allocateEntry(numUnits, m_iMSS);
    if (tempq == NULL)
        return -1;

    m_pLastQueue->m_pNext = tempq;
    m_pLastQueue          = tempq;
    m_pLastQueue->m_pNext = m_pQEntry;

    m_iSize += numUnits;

    return 0;
}

CUnit* CUnitQueue::getNextAvailUnit()
{
    const int iNumUnitsTotal = capacity();
    if (m_iNumTaken * 10 > iNumUnitsTotal * 9) // 90% or more are in use.
        increase_();

    if (m_iNumTaken >= capacity())
    {
        LOGC(qrlog.Error, log << "CUnitQueue: No free units to take. Capacity" << capacity() << ".");
        return NULL;
    }

    int units_checked = 0;
    do
    {
        const CUnit* end = m_pCurrQueue->m_pUnit + m_pCurrQueue->m_iSize;
        for (; m_pAvailUnit != end; ++m_pAvailUnit, ++units_checked)
        {
            if (!m_pAvailUnit->m_bTaken)
            {
                return m_pAvailUnit;
            }
        }

        m_pCurrQueue = m_pCurrQueue->m_pNext;
        m_pAvailUnit = m_pCurrQueue->m_pUnit;
    } while (units_checked < m_iSize);

    return NULL;
}

void CUnitQueue::makeUnitFree(CUnit* unit)
{
    SRT_ASSERT(unit != NULL);
    SRT_ASSERT(unit->m_bTaken);
    unit->m_bTaken.store(false);

    --m_iNumTaken;
}

void CUnitQueue::makeUnitTaken(CUnit* unit)
{
    ++m_iNumTaken;

    SRT_ASSERT(unit != NULL);
    SRT_ASSERT(!unit->m_bTaken);
    unit->m_bTaken.store(true);
}

#else

void CPacketUnitPool::allocateOneSeries(UnitContainer& w_series, size_t series_size, size_t unit_size)
{
    // Just in case when w_series contained anything by mistake, delete it first.
    w_series.clear();

    w_series.resize(series_size);

    for (size_t i = 0; i < series_size; ++i)
    {
        w_series[i].allocate(unit_size);
    }
}

bool CPacketUnitPool::retrieveSeries(UnitContainer& series)
{
    UniqueLock lk (m_UpperLock);
    // EXPECTED: series.empty()
    // Will be replaced by the existing series, if found

    if (PullBack( (m_Series), (series) ))
    {
        SRT_ASSERT(verifySeries(series));

        HLOGC(qrlog.Debug, log << "CPacketUnitPool: getting spare storage with " << series.size() << "pkt - remaining "
                << m_Series.size() << " series");
        return true;
    }
    // Otherwise m_Series is empty; allocate from system.

    size_t series_size = m_zSeriesSize;
    size_t unit_size = m_zUnitSize;

    // We don't need access to internal data since here.
    lk.unlock();

    HLOGC(qrlog.Debug, log << "CPacketUnitPool: no spare storage - ALLOCATE one series (" << m_zSeriesSize << "pkt) from system");

    // Allocate directly to the target vector.
    // You'll get them back here when they are recycled.
    allocateOneSeries((series), series_size, unit_size);
    return true;
}

void CPacketUnitPool::returnUnit(UnitPtr& returned_entry)
{
    SRT_ASSERT(!! returned_entry);
    ScopedLock lk (m_LowerLock);
    m_RecycledUnits.push_back(UnitPtr());
    m_RecycledUnits.back().swap(returned_entry);


    // Check if you have enough recycled units, and if so,
    // fold them into the series container
    if (m_RecycledUnits.size() >= m_zSeriesSize)
    {
        // NOTE ORDER: LowerLock, UpperLock
        ScopedLock lkup (m_UpperLock);
        if (m_Series.size() >= MAX_SERIES_ALLOWED)
        {
            HLOGC(qrlog.Debug, log << "CPacketUnitPool: retrieval denied: maximum of " << (+MAX_SERIES_ALLOWED) << " allowed");
            m_RecycledUnits.clear();
        }
        else
        {
            MoveBack((m_Series), (m_RecycledUnits));
            HLOGC(qrlog.Debug, log << "CPacketUnitPool: CONDENSED UNIT, lifted up a new series of " << m_zSeriesSize
                    << " packets, total " << m_Series.size() << " available");
        }
        m_RecycledUnits.reserve(m_zSeriesSize);
    }
    else
    {
        HLOGC(qrlog.Debug, log << "CPacketUnitPool: CONDENSED UNIT, still " << (m_zSeriesSize - m_RecycledUnits.size()) << "/"
                << m_zSeriesSize << " to consolidate");
    }
}

void CPacketUnitPool::returnUnitSeries(std::vector<UnitPtr>& units)
{
    SRT_ASSERT(verifySeries(units));
    ScopedLock lk (m_LowerLock);

    // Move only a part of the units that fit in the condenser. This is
    // because we are keeing the reservation in order to avoid copies in the
    // vector. Split into several pieces if need be.

    size_t usize = units.size();
    IF_HEAVY_LOGGING(size_t initial_usize = usize);

    // Ok, this should be unlikely, but check, just in case.
    IF_HEAVY_LOGGING(int nblocks = 0);
    IF_HEAVY_LOGGING(int recycled_initial = m_RecycledUnits.size());
    while (usize > m_zSeriesSize)
    {
        UnitContainer part;
        part.resize(m_zSeriesSize, UnitPtr());
        // SIZE-1 = last item. This is reverse-indexing by i
        // NOTE: usize keeps the shrunk size of units (skipping removed)
        size_t ui = usize - 1;
        for (size_t i = 0; i < part.size(); ++i, --ui)
        {
            units[ui].swap(part[i]);
        }
        usize -= part.size();
        IF_HEAVY_LOGGING(++nblocks);

        // Uplift this one
        {
            SRT_ASSERT(verifySeries(part));
            ScopedLock lkup (m_UpperLock);
            MoveBack( (m_Series), (part) );
        }
    }
    // If any full blocks were removed, delete empty cells.
    if (usize < units.size())
        units.resize(usize);

    SRT_ASSERT(verifySeries(units));

    // Just in case, make sure that m_RecycledUnits isn't full
    if (m_RecycledUnits.size() == m_zSeriesSize)
    {
        SRT_ASSERT(verifySeries(m_RecycledUnits));
        ScopedLock lkup (m_UpperLock);
        MoveBack( (m_Series), (m_RecycledUnits) );

        m_RecycledUnits.reserve(m_zSeriesSize);
        IF_HEAVY_LOGGING(++nblocks);
    }

    HLOGC(qrlog.Debug, log << "returnUnitSeries: turned in " << nblocks << " blocks from " << initial_usize
            << " units, recycled: " << recycled_initial << " -> "
            << m_RecycledUnits.size() << " remain " << usize << " units to condense");

    // Ok, nothing to do more in that case.
    if (usize == 0)
        return;

    // Ok, now we are certain that units is at most m_zSeriesSize.
    // Catch a special case when it's equal size. In this case only
    // uplift the provided container and do not touch the recycler.
    if (usize == m_zSeriesSize)
    {
        SRT_ASSERT(verifySeries(units));
        ScopedLock lkup (m_UpperLock);
        MoveBack( (m_Series), (units) );
        HLOGC(qrlog.Debug, log << "returnUnitSeries: whole units container lifted; recycler contains " << m_RecycledUnits.size() << " units");
        return;
    }

    SRT_ASSERT(m_RecycledUnits.size() < m_zSeriesSize);
    size_t recycled_free = m_zSeriesSize - m_RecycledUnits.size();

    // Ok, so we have possible partial overflow to rule out
    size_t skipunits = 0;
    if (units.size() > recycled_free)
        skipunits = units.size() - recycled_free;

    HLOGC(qrlog.Debug, log << "returnUnitSeries: merging " << units.size() << " skipping initial " << skipunits
            << " to recycled containing already " << m_RecycledUnits.size());

    size_t rx = m_RecycledUnits.size();
    size_t total_size = rx + units.size() - skipunits;
    m_RecycledUnits.resize(total_size);

    for (size_t ux = skipunits; ux < units.size(); ++ux, ++rx)
    {
        m_RecycledUnits[rx].swap(units[ux]);
    }
    // Remove cleared units
    units.resize(skipunits);
    SRT_ASSERT(verifySeries(units));
    SRT_ASSERT(verifySeries(m_RecycledUnits));

    // If hit the exact size, lift up.
    if (m_RecycledUnits.size() == m_zSeriesSize)
    {
        ScopedLock lkup (m_UpperLock);
        MoveBack( (m_Series), (m_RecycledUnits) );

        if (!units.empty())
        {
            SRT_ASSERT(verifySeries(units));
            m_RecycledUnits.swap(units);
        }
        m_RecycledUnits.reserve(m_zSeriesSize);
    }
}



// This should check if there are any excessive
// recycled blocks, and deletes them.
void CPacketUnitPool::updateLimits()
{
    // Roughly calculate the memory occupied by
    // existing series.

    // Calculate how many series we are allowed to have
    // NOTE: it is not allowed to have the size less than 3 series.
    // This is because we need to have at least one series for the
    // sole disposal of the multiplexer, one ready to pickup without hiccup
    // (a hiccup means that the unit series will be denied and multiplexer
    // will have to read and discard the packet), and one being reclaimed
    // from the receiver buffer.
    size_t max_remain_series = std::max(m_zMaxSeries.load(), +MIN_SERIES_REQUIRED);

    ScopedLock lk (m_UpperLock);
    if (max_remain_series < m_Series.size())
    {
        std::vector<UnitContainer>::iterator new_end = m_Series.begin() + m_zMaxSeries;
        m_Series.erase(new_end, m_Series.end());
    }
}


CPacketUnitPool::UnitPtr:: ~UnitPtr()
{
    if (owns)
    {
        //HLOGC(qrlog.Debug, log << "CPacketUnitPool: DELETING a unit (returning to the system)");
        delete ptr;
    }
}

#endif

// CSendOrderList -- replacement for CSndUList
CSendOrderList::CSendOrderList(sync::Mutex& emx): m_ExternLock(emx)
{
    setupCond(m_ListCond, "CSndUListCond");
}

void CSendOrderList::resetAtFork()
{
    resetCond(m_ListCond);
}

bool CSendOrderList::update(SocketHolder::sockrep_t point, SocketHolder::EReschedule reschedule, sync::steady_clock::time_point ts)
{
    if (point == SocketHolder::none())
    {
        HLOGC(qslog.Error, log << "CSendOrderList: IPE: trying to schedule a socket outside of Multiplexer!");
        return false;
    }

    SocketHolder::SendNode& n = point->m_SendOrder;

#if HVU_ENABLE_HEAVY_LOGGING
    sync::steady_clock::time_point now = sync::steady_clock::now();
    std::ostringstream nowrel, oldrel;
    nowrel << " = now" << showpos << (ts - now).count() << "us";
    {
        oldrel << " = now" << showpos << (n.time - now).count() << "us";
    }
#endif

    if (!n.pinned())
    {
        // New insert, not considering reschedule.
        HLOGC(qslog.Debug, log << "CSendOrderList: UPDATE: inserting @" << point->id() << " anew T=" << FormatTime(ts) << nowrel.str());

        m_Schedule.insert(ts, point);
        if (n.is_top())
        {
            n.time = ts;
            m_ListCond.notify_all();
        }
        return true;
    }

    // EXISTING NODE - reschedule if requested
    if (reschedule == SocketHolder::DONT_RESCHEDULE)
    {
        HLOGC(qslog.Debug, log << "CSendOrderList: UPDATE: NOT rescheduling @" << point->id()
                << " - remains T=" << FormatTime(n.time) << oldrel.str());
        return false;
    }

    // NOTE: Rescheduling means to speed up release time. So apply only if new time is earlier.
    if (n.time <= ts)
    {
        HLOGC(qslog.Debug, log << "CSendOrderList: UPDATE: NOT rescheduling @" << point->id()
                << " to +" << FormatDurationAuto(ts - n.time)
                << " - remains T=" << FormatTime(n.time) << oldrel.str());
        return false;
    }

    HLOGC(qslog.Debug, log << "CSendOrderList: UPDATE: rescheduling @" << point->id() << " T=" << FormatTime(n.time)
            << nowrel.str() << " - speedup by " << FormatDurationAuto(n.time - ts));

    // Special case for the first element - no replacement needed, just update.
    if (n.is_top())
    {
        n.time = ts;
        m_ListCond.notify_all();
        return true;
    }

    m_Schedule.update(n.pos, ts);

    return true;
}

SocketHolder::sockrep_t CSendOrderList::wait(UniqueLock& w_lk)
{
    CSync lg (m_ListCond, (w_lk));

    bool signaled = false;
    for (;;)
    {
        sync::steady_clock::time_point uptime;

        // Always pick up something if available, even if stopped.
        if (!m_Schedule.empty())
        {
            // Have at least one element in the list.
            // Check if the ship time is in the past
            SocketHolder::sockrep_t point = m_Schedule.top_raw();
            if (point->m_SendOrder.time < sync::steady_clock::now())
                return point;
            uptime = point->m_SendOrder.time;
            signaled = false;
        }
        // Always exit immediately if signalInterrupt was called
        else if (signaled || !m_bRunning)
        {
            // This happens if the waiting on a CV has exit on alleged notification:
            //   - spurious - just return to waiting
            //   - added a list element - pickup if ready, otherwise wait
            //   - signalInterrupt was called - always exit immediately
            return SocketHolder::none();
        }

        // If not, continue waiting. Wait indefinitely if no time.
        // Hangup prevention should be provided by having a certain
        // interrupt request when closing a socket.
        if (is_zero(uptime))
        {
            signaled = true;
            lg.wait();
        }
        else
        {
            signaled = lg.wait_until(uptime);
        }
    }
}

bool CSendOrderList::requeue(SocketHolder::sockrep_t point, const sync::steady_clock::time_point& uptime)
{
    if (point == SocketHolder::none())
    {
        HLOGC(qslog.Error, log << "CSendOrderList: IPE: trying to enqueue a socket outside of Multiplexer!");
        return false;
    }

    SocketHolder::SendNode& node = point->m_SendOrder;

    // Should be.
    if (!node.pinned())
    {
        m_Schedule.insert(uptime, point); // 'node' is updated here!
        return node.is_top();
    }

    if (m_Schedule.size() == 1)
    {
        node.time = uptime;

        // Return true to declare that the top element was updated,
        // but don't do anything additionally, as this function is
        // to be used in the same thread that calls wait().
        return true;
    }

    m_Schedule.update(node.pos, uptime);
    return node.is_top();
}

void CSendOrderList::signalInterrupt()
{
    ScopedLock listguard(m_ExternLock);
    m_bRunning = false;
    m_ListCond.notify_one();
}

///////////////////////////////////////////

//
CSndQueue::CSndQueue(CMultiplexer* parent):
    m_parent(parent),
    m_pWorkerFunction(NULL),
    m_SendOrderList(parent->m_SocketsLock),
    m_pChannel(NULL),
    m_bClosing(false)
{
}

void CSndQueue::resetAtFork()
{
    resetThread(&m_WorkerThread);
    m_SendOrderList.resetAtFork();
}

void CSndQueue::stop()
{
    // We use the decent way, so we say to the thread "please exit".
    m_bClosing = true;
    if (m_pWorkerFunction == &workerSendOrder_fwd)
    {
        m_SendOrderList.signalInterrupt();
    }
    else if (m_pWorkerFunction == &workerPacketScheduler_fwd)
    {
        m_Scheduler.interrupt();
    }

    // Sanity check of the function's affinity.
    if (sync::this_thread_is(m_WorkerThread))
    {
        LOGC(rslog.Error, log << "IPE: SndQ:WORKER TRIES TO CLOSE ITSELF!");
        return; // do nothing else, this would cause a hangup or crash.
    }

    HLOGC(rslog.Debug, log << "SndQueue: EXIT (forced)");
    // And we trust the thread that it does.
    if (m_WorkerThread.joinable())
        m_WorkerThread.join();
}

CSndQueue::~CSndQueue()
{
    stop();
}

#if HVU_ENABLE_LOGGING
sync::atomic<int> CSndQueue::m_counter(0);
#endif

void CSndQueue::init(CChannel* c)
{
    m_pChannel  = c;

#if HVU_ENABLE_LOGGING
    ++m_counter;
    const string thrname = ofcat("SRT:SndQ:w", m_counter.load());
    const char*       thname  = thrname.c_str();
#else
    const char* thname = "SRT:SndQ";
#endif
    m_pWorkerFunction = SelectWorkerFunction();

    if (!StartThread((m_WorkerThread), *m_pWorkerFunction, this, thname))
    {
        throw CUDTException(MJ_SYSTEMRES, MN_THREAD);
    }
}

CSndQueue::worker_fn* CSndQueue::SelectWorkerFunction()
{
    if (m_parent->cfg().uSenderMode == 0)
        return workerSendOrder_fwd;

    return workerPacketScheduler_fwd;
}


#if defined(SRT_DEBUG_SNDQ_HIGHRATE)
static void CSndQueueDebugHighratePrint(const CSndQueue* self, const steady_clock::time_point currtime)
{
    if (self->m_DbgTime <= currtime)
    {
        fprintf(stdout,
                "SndQueue %lu slt:%lu nrp:%lu snt:%lu nrt:%lu ctw:%lu\n",
                self->m_WorkerStats.lIteration,
                self->m_WorkerStats.lSleepTo,
                self->m_WorkerStats.lNotReadyPop,
                self->m_WorkerStats.lSendTo,
                self->m_WorkerStats.lNotReadyTs,
                self->m_WorkerStats.lCondWait);
        memset(&self->m_WorkerStats, 0, sizeof(self->m_WorkerStats));
        self->m_DbgTime = currtime + self->m_DbgPeriod;
    }
}
#endif

void CSndQueue::workerSendOrder()
{
    string thname;
    ThreadName::get(thname);
    THREAD_STATE_INIT(thname.c_str());

    m_SendOrderList.setRunning();

#if SRT_ENABLE_THREAD_DEBUG
    Condition::ScopedNotifier nt(m_SendOrderList.m_ListCond);
#endif

    for (;;)
    {
        if (m_bClosing)
        {
            HLOGC(qslog.Debug, log << "SndQ: closed, exiting");
            break;
        }

        CSndPacket sndpkt;
        CNetworkInterface source_addr;
        sockaddr_any target_addr;
        {
            // Not scoped because it will get temporary unlock in wait().
            UniqueLock lk (m_parent->m_SocketsLock);

            HLOGC(qslog.Debug, log << "SndQ: waiting to get next send candidate...");
            THREAD_PAUSED();

            // NOTE: wait() unlocks lk for the stall time, then locks back on exit
            // [TSA] NOTE: m_SendOrderList.m_ExternLock = m_parent->m_SocketsLock (CSndQueue ctor)
            SocketHolder::sockrep_t runner = m_SendOrderList.wait((lk));
            THREAD_RESUMED();

            INCREMENT_THREAD_ITERATIONS();

            if (runner == SocketHolder::none())
            {
                HLOGC(qslog.Debug, log << "SndQ: wait interrupted...");
                if (m_bClosing)
                {
                    HLOGC(qslog.Debug, log << "SndQ: interrupted, closed, exiting");
                    break;
                }

                // REPORT IPE???
                // wait() should not exit if it wasn't forcefully interrupted
                HLOGC(qslog.Debug, log << "SndQ: interrupted, SPURIOUS??? IPE??? Repeating...");
                continue;
            }

            // Acquire the socket to prevent it from deletion during processing.
            // We can use acquire_LOCKED because no one will delete a bound socket
            // until it's removed from the multiplexer, and against that we are protected
            // by m_SocketsLock mutex.
            SocketKeeper keep = CUDT::keep_noacquire(runner->m_pSocket);
            keep.acquire_LOCKED(runner->m_pSocket);

            // Get a socket with a send request if any.
            CUDT& u = runner->m_pSocket->core();

            IF_HEAVY_LOGGING(const int id = u.socketID());

            HLOGC(qslog.Debug, log << "CSndQueue: requesting packet from @" << id
                                   << " STATE: " << CUDT::sockStateStr(u.m_State));
            if (u.m_State != CUDT::SSS_CONNECTED)
            {
                HLOGC(qslog.Debug, log << "Socket to be processed is already broken, not packing");
                m_SendOrderList.remove(runner); // [TSA] IDEM
                continue;
            }

            /// {
            // m_SocketsLock must be lifted here.
            // The node data will have to be updated after that.
            lk.unlock();

            // We unlock m_SocketsLock, but the socket is now API locked.

            // pack a packet from the socket
            steady_clock::time_point next_send_time;
            const CUDT::PackResult res = u.packData((sndpkt), (next_send_time), (source_addr));

            lk.lock();
            /// }

            // THIS MUST BE UPDATED HERE because while the m_SocketsLock was unlocked,
            // the socket could have been removed from the multiplexer; if that happened
            // the node will be "NULL node".
            runner = u.m_MuxNode;
            if (runner == SocketHolder::none())
            {
                HLOGC(gslog.Debug, log << "workerSendOrder: socket @" << id << " was unbound while in packData - not rescheduling");

                // NOTE: we don't even remove it from m_SendOrderList because if it had NULL node,
                // it was removed from the multiplexer, so from the send order list, too.
                continue;
            }

            // Check if extracted anything to send
            if (res == CUDT::PACK_GATED)
            {
                HLOGC(qslog.Debug, log << "packData: sending gated, keeping the sender scheduled");
                m_SendOrderList.requeue(runner, next_send_time); // [TSA] IDEM
                continue;
            }

            if (res != CUDT::PACK_OK)
            {
                HLOGC(qslog.Debug, log << "packData: nothing to send, WITHDRAWING sender");
                m_SendOrderList.remove(runner); // [TSA] IDEM
                continue;
            }

            target_addr = u.m_PeerAddr;
            if (!is_zero(next_send_time))
            {
                m_SendOrderList.requeue(runner, next_send_time); // [TSA] IDEM
                IF_HEAVY_LOGGING(sync::steady_clock::time_point now = sync::steady_clock::now());
                HLOGC(qslog.Debug, log << "SND updated to " << FormatTime(next_send_time)
                        << " (now" << fmt(count_microseconds(next_send_time - now), showpos) << "us)");
            }
            else
            {
                m_SendOrderList.remove(runner); // [TSA] IDEM
            }
        }

        HLOGC(qslog.Debug, log << CONID() << "chn:SENDING: " << sndpkt.pkt.Info());
        m_pChannel->sendto(target_addr, sndpkt.pkt, source_addr);
        // NOTE: Destructor of CSndPacket will release this packet's seqno
        // from CSndBuffer and will try to remove packets from this one up to ACK
        // if any are still present.
    }

    THREAD_EXIT();
}

SendScheduler& CMultiplexer::sendScheduler()
{
    return m_SndQueue.m_Scheduler;
}

void CMultiplexer::scheduleSend(CUDTSocket* src, int32_t seqno, sched::Type type,
        const sync::steady_clock::time_point& latest_send,
        const sync::steady_clock::time_point& latest_delivery)
{
    if (type == sched::TP_REXMIT)
        m_SndQueue.m_Scheduler.prescheduleLoss(src, seqno);
    else
        m_SndQueue.m_Scheduler.prescheduleRegular(SendTaskProto(SchedPacket(src, seqno, type), latest_send, latest_delivery));
}

void CMultiplexer::notifyScheduledSendReady()
{
    m_SndQueue.m_Scheduler.notifyPendingTasks();
}

void CSndQueue::workerPacketScheduler()
{
    std::string thname;
    ThreadName::get(thname);
    THREAD_STATE_INIT(thname.c_str());

    int interrupt_credit = 5;
    for (;;)
    {
        if (m_bClosing)
        {
            HLOGC(qslog.Debug, log << "SndQ: closed, exiting");
            break;
        }

        HLOGC(qslog.Debug, log << "SndQ: waiting to get next send candidate...");
        THREAD_PAUSED();
        //
        // API Scheduling adds directly to the queue only if it is free.
        // Otherwise it's added to the "forequeue", with latest sending time.
        // If the m_Scheduler contains no packets in the past, instead of
        // waiting YET, you pick the earliest (sorted by expected send time)
        // packet and enqueue it in the m_Scheduler. At this moment you select
        // the sending time basing on the currently shaped sending interval.

        // SENDMODE: PLAIN (0): use default order scheduler.
        // SENDMODE: EAGER (1): schedule packets ASAP, just preserve the timestamp
        // SENDMODE: PLANNED (2): schedule packets at their declared send time
        SendTaskProto task;
        SchedPacket pspec = m_Scheduler.wait_pop(&task);
        THREAD_RESUMED();
        INCREMENT_THREAD_ITERATIONS();

        if (pspec.empty())
        {
            --interrupt_credit;
            if (!m_bClosing)
            {
                LOGC(qslog.Error, log << "SndQ: IPE: scheduler interrupted while queue is running (tolerate next "
                        << interrupt_credit << ")!");
                if (!interrupt_credit)
                {
                    m_bClosing = true;
                    LOGC(qslog.Fatal, log << "SndQ: IPE: closing sender queue to prevent spamming");
                    break;
                }
            }
            continue; // If m_bClosing, the loop will exit at the next iteration
        }

        CSndPacket sndpkt;
        CNetworkInterface source_addr;
        CUDTSocket* s = pspec.m_Socket.socket;
        const CUDT::PackResult result = s->core().packData(pspec, (sndpkt), (source_addr));
        if (result == CUDT::PACK_UNAVAILABLE)
            continue;
        if (result != CUDT::PACK_OK)
        {
            LOGC(qslog.Error, log << "SndQ: IPE: @" << s->id()
                    << " couldn't pack packet for scheduled specification (result=" << result << ")");
            --interrupt_credit;
            if (!interrupt_credit)
            {
                // XXX Signal broken socket by IPE
                m_bClosing = true;
            }
            continue;
        }

        HLOGC(qslog.Debug, log << CONID() << "chn:SENDING: " << sndpkt.pkt.Info());
        const sockaddr_any target_addr = s->core().m_PeerAddr;
        m_pChannel->sendto(target_addr, sndpkt.pkt, source_addr);

        steady_clock::time_point last_send_time = steady_clock::now();
        s->core().m_LastSend.update(last_send_time, sndpkt.pkt.getLength());

        // Restore to maximum after a successful extraction.
        interrupt_credit = 5;
    }
    THREAD_EXIT();
}


void CMultiplexer::removeRID(const SRTSOCKET& id)
{
    ScopedLock lkv(m_SocketsLock);

    for (list<CRL>::iterator i = m_lRendezvousID.begin(); i != m_lRendezvousID.end(); ++i)
    {
        if (i->m_iID == id)
        {
            expirePending(*i->m_it);
            m_lRendezvousID.erase(i);
            return;
        }
    }

    // In case it's not found in RID, simply mark it BROKEN in the muxer
    sockmap_t::iterator ish = m_SocketMap.find(id);
    if (ish == m_SocketMap.end())
    {
        LOGC(qmlog.Error, log << "removeRID: IPE: @" << id << " not found (also among subscribed)");
        return;
    }
    HLOGC(qmlog.Debug, log << "removeRID: @" << id << " not found in RID, but found in muxer");
    expirePending(*ish->second);
}

void CMultiplexer::expirePending(SocketHolder& sh)
{
    // Removal from RID means that the socket is now connected.
    sh.setConnectedState();
    HLOGC(qmlog.Debug, log << "expirePending: expiring SH: " << sh.report());

    if (sh.peerID() != SRT_INVALID_SOCK)
        m_RevPeerMap.erase(sh.peerID());
}

void SocketHolder::setConnectedState()
{
    // Withdraws the state after connecting, but whether it's
    // connected or broken, it must be checked in the flags
    m_tsRequestTTL = sync::steady_clock::time_point();

    if (!m_pSocket)
    {
        m_State = BROKEN;
    }
    else
    {
        CUDT& u = m_pSocket->core();

        if (u.stillConnected())
        {
            m_State = ACTIVE;
        }
        else
        {
            m_State = BROKEN;
        }
    }
}

CUDT* CMultiplexer::retrieveRID(const sockaddr_any& addr, SRTSOCKET id) const
{
    ScopedLock vg(m_SocketsLock);

    IF_HEAVY_LOGGING(const char* const id_type = id == SRT_SOCKID_CONNREQ ? "A NEW CONNECTION" : "THIS ID" );

    // TODO: optimize search
    for (list<CRL>::const_iterator i = m_lRendezvousID.begin(); i != m_lRendezvousID.end(); ++i)
    {
        if (i->m_PeerAddr == addr && ((id == SRT_SOCKID_CONNREQ) || (id == i->m_iID)))
        {
            // This procedure doesn't exactly respond to the original UDT idea.
            // As the "rendezvous queue" is used for handling rendezvous and
            // the caller sockets, the RID list should give up a socket entity
            // in the following cases:
            // 1. For THE SAME id as passed in w_id, respond always, as per a caller
            //    socket that is currently trying to connect and is managed with
            //    HS roundtrips in an event-style. Same for rendezvous.
            // 2. For the "connection request" ID=0 the found socket should be given up
            //    ONLY IF it is rendezvous. Normally ID=0 is only for listener as a
            //    connection request. But if there was a listener, then this function
            //    wouldn't even be called, as this case would be handled before trying
            //    to call this function.
            //
            // This means: if an incoming ID is 0, then this search should succeed ONLY
            // IF THE FOUND SOCKET WAS RENDEZVOUS.

            if (id == SRT_SOCKID_CONNREQ && !i->m_pUDT->m_config.bRendezvous)
            {
                HLOGC(cnlog.Debug,
                        log << "RID: found id @" << i->m_iID << " while looking for "
                        << id_type << " FROM " << i->m_PeerAddr.str()
                        << ", but it's NOT RENDEZVOUS, skipping");
                continue;
            }

            HLOGC(cnlog.Debug,
                    log << "RID: found id @" << i->m_iID << " while looking for "
                    << id_type << " FROM " << i->m_PeerAddr.str());
            return i->m_pUDT;
        }
    }

#if HVU_ENABLE_HEAVY_LOGGING
    std::ostringstream spec;
    if (id == SRT_SOCKID_CONNREQ)
        spec << "A NEW CONNECTION REQUEST";
    else
        spec << " AGENT @" << id;
    HLOGC(cnlog.Debug,
          log << "RID: NO CONNECTOR FOR ADR:" << addr.str() << " while looking for " << spec.str() << " ("
              << m_lRendezvousID.size() << " connectors total)");
#endif

    return NULL;
}

void CRcvQueue::updateConnStatus(EReadStatus rst, EConnectStatus cst, const CPacket* pkt)
{
    vector<LinkStatusInfo> toRemove, toProcess;
    // Need a stub value for a case when there's no unit provided ("storage depleted" case).
    // It should be normally NOT IN USE because in case of "storage depleted", rst != RST_OK.
    const SRTSOCKET dest_id = pkt ? pkt->id() : SRT_SOCKID_CONNREQ;

    // If no socket were qualified for further handling, finish here.
    // Otherwise toRemove and toProcess contain items to handle.
    if (!m_parent->qualifyToHandleRID(rst, cst, dest_id, (toRemove), (toProcess)))
        return;

    HLOGC(cnlog.Debug,
          log << FUNID() << ": collected " << toProcess.size() << " for processing, " << toRemove.size()
              << " to close");

    // Repeat (resend) connection request.
    for (vector<LinkStatusInfo>::iterator i = toProcess.begin(); i != toProcess.end(); ++i)
    {
        // IMPORTANT INFORMATION concerning changes towards UDT legacy.
        // In the UDT code there was no attempt to interpret any incoming data.
        // All data from the incoming packet were considered to be already deployed into
        // m_ConnRes field, and m_ConnReq field was considered at this time accordingly updated.
        // Therefore this procedure did only one thing: craft a new handshake packet and send it.
        // In SRT this may also interpret extra data (extensions in case when Agent is Responder)
        // and the `pktIn` packet may sometimes contain no data. Therefore the passed `rst`
        // must be checked to distinguish the call by periodic update (RST_AGAIN) from a call
        // due to have received the packet (RST_OK).
        //
        // In the below call, only the underlying `processRendezvous` function will be attempting
        // to interpret these data (for caller-listener this was already done by `processConnectRequest`
        // before calling this function), and it checks for the data presence.

        // NOTE: A socket that is broken and on the way for deletion shall
        // be at first removed from the queue dependencies and not present here.
        EReadStatus    read_st = rst;
        EConnectStatus conn_st = cst;

        // Ok, we should have 3 cases here:
        // 1. id == 0  ==> conn_st cannot be == CONN_RENDEZVOUS; reset to AGAIN always
        // 2. conn_st == CONN_RENDEZVOUS -> id > 0 and no "alien" sockets are expected to be in the loop -> never reset to AGAIN
        // 3. id > 0 and no rendezvous -> reset to AGAIN, unless id == dest_id.

        // Condition:
        // IF CONN_RENDEZVOUS -> never reset to AGAIN.
        // ELSE IF dest_id == id -> don't reset to AGAIN
        // ELSE: reset to again.

        if (cst == CONN_RENDEZVOUS || i->id == dest_id)
        {
            HLOGC(cnlog.Debug, log << FUNID() << ": applied to @" << i->id
                    << (cst == CONN_RENDEZVOUS ? "[RDV] " : "")
                    << " with target @" << dest_id << " -- remains: cst=" << ConnectStatusStr(cst));
        }
        else
        {
            HLOGC(cnlog.Debug, log << FUNID() << ": applied to @" << i->id
                    << " with target @" << dest_id << " -- resetting to AGAIN");

            read_st = RST_AGAIN;
            conn_st = CONN_AGAIN;
        }

        HLOGC(cnlog.Debug,
              log << FUNID() << ": processing async conn for @" << i->id << " FROM " << i->peeraddr.str());

        if (!i->u->processAsyncConnectRequest(read_st, conn_st, pkt, i->peeraddr))
        {
            // cst == CONN_REJECT can only be result of worker_ProcessAddressedPacket and
            // its already set in this case.
            if (i->id == dest_id)
            {
                LinkStatusInfo fi = *i;
                fi.errorcode      = SRT_ECONNREJ;
                toRemove.push_back(fi);
                uint32_t res[1] = {SRT_CLS_DEADLSN};
                i->u->sendCtrl(UMSG_SHUTDOWN, NULL, res, sizeof res);

            }
        }
    }

    // NOTE: it is "believed" here that all CUDT objects will not be
    // deleted in the meantime. This is based on a statement that at worst
    // they have been "just" declared failed and it will pass at least 1s until
    // they are moved to ClosedSockets and it is believed that this function will
    // not be held on mutexes that long.

    for (vector<LinkStatusInfo>::iterator i = toRemove.begin(); i != toRemove.end(); ++i)
    {
        HLOGC(cnlog.Debug, log << FUNID() << ": COMPLETING dep objects update on failed @" << i->id);
        // Leave the connecting state (this is the equivalent of the legacy
        // `m_bConnecting = false`). This is what makes the failure visible to the
        // application: m_Status stays SRTS_CONNECTING, and CUDTSocket::getStatus()
        // maps a still-SRTS_CONNECTING socket that is no longer in a connecting
        // state to SRTS_BROKEN. Without this the socket would be reported as
        // SRTS_CONNECTING forever after the TTL expiry.
        //
        // SSS_INIT, not SSS_BROKEN: the latter would expose the socket to the GC
        // in CUDTUnited::checkBrokenSockets(), which would reap managed (group
        // member) sockets behind completeBrokenConnectionDependencies()' back and
        // would consult m_iBrokenCounter, which is not set on this path.
        //
        // Note that the socket has already been removed from the rendezvous queue
        // by CMultiplexer::qualifyToHandleRID(), which is required because the next
        // CUDT::closeEntity() will no longer do it once the state is not
        // SSS_CONNECTING, and a stale entry may crash on the next pass.
        //
        // TODO: maybe lock i->u->m_ConnectionLock?
        i->u->m_State = CUDT::SSS_INIT;

        // DO NOT close the socket here because in this case it might be
        // unable to get status from at the right moment. Also only member
        // sockets should be taken care of internally - single sockets should
        // be normally closed by the application, after it is done with them.

        // app can call any UDT API to learn the connection_broken error
        CUDT::uglobal().m_EPoll.update_events(
            i->u->m_SocketID, i->u->m_sPollID, SRT_EPOLL_IN | SRT_EPOLL_OUT | SRT_EPOLL_ERR, true);

        // Make sure that the socket wasn't deleted in the meantime.
        // Skip this part if it was. Note also that if the socket was
        // decided to be deleted, it's already moved to m_ClosedSockets
        // and should have been therefore already processed for deletion.

        i->u->completeBrokenConnectionDependencies(i->errorcode);
    }

    m_parent->resetExpiredRID(toRemove);
}

void CMultiplexer::resetExpiredRID(const std::vector<LinkStatusInfo>& toRemove)
{
    // Now, additionally for every failed link reset the TTL so that
    // they are set expired right now.
    ScopedLock vg(m_SocketsLock);
    for (list<CRL>::iterator i = m_lRendezvousID.begin(); i != m_lRendezvousID.end(); ++i)
    {
        if (find_if(toRemove.begin(), toRemove.end(), LinkStatusInfo::HasID(i->m_iID)) != toRemove.end())
        {
            LOGC(cnlog.Error, log << FUNID() << ": processAsyncConnectRequest FAILED on @" << i->m_iID
                                  << ". Setting TTL as EXPIRED.");
            i->m_tsTTL = steady_clock::time_point(); // Make it expire right now, will be picked up at the next iteration
        }
    }
}

void CMultiplexer::breakAllSocketsOnBrokenMedium()
{
    // Exactly once per multiplexer: the channel stays broken forever,
    // while the receive worker keeps looping over the paced RST_AGAIN
    // of CChannelVirtual::recvfrom (the worker must keep servicing the
    // update loop after this walk).
    if (m_bBrokenMediumHandled.exchange(true))
        return;

    LOGC(qmlog.Error, log << "MUXER id=" << m_iID
            << ": the medium of the channel broke - breaking every connecting, connected or"
               " listening socket of the multiplexer ("
            << m_zSockets.load() << " sockets total)");

    vector<CUDTSocket*> sockets;

    // Snapshot everything under m_SocketsLock, together with the
    // multiplexer-side cleanup of the connection-pending state. The
    // breaking itself happens with the lock released: it takes other
    // locks (up to m_GlobControlLock) and emits epoll wakeups, which
    // must never run under m_SocketsLock.
    {
        ScopedLock vg(m_SocketsLock);

        // Retire every connector: once the failure completion below
        // stores SSS_INIT, closeEntity() no longer removes a connector,
        // and a stale entry would crash the next pass of
        // qualifyToHandleRID(). With a dead medium no handshake can
        // complete anymore.
        for (list<CRL>::iterator i = m_lRendezvousID.begin(); i != m_lRendezvousID.end(); ++i)
            expirePending(*i->m_it);
        m_lRendezvousID.clear();

        for (socklist_t::iterator i = m_Sockets.begin(); i != m_Sockets.end(); ++i)
        {
            if (!i->m_pSocket)
                continue;
            // Pin against deletion until this socket is handled, the
            // same busy-pinning rollUpdateSockets() applies before
            // running checkTimers() on a socket.
            i->m_pSocket->apiAcquire();
            sockets.push_back(i->m_pSocket);
        }
    }

    for (vector<CUDTSocket*>::iterator i = sockets.begin(); i != sockets.end(); ++i)
    {
        CUDTSocket* s = *i;
        CUDT&       u = s->core();

        switch (u.m_State.load())
        {
        case CUDT::SSS_CONNECTED:
            // An established socket breaks through the peer-idle
            // teardown of checkExpTimer (breakConnectionAsPeerIdle):
            // state publication, epoll wakeups, releaseSynch() for the
            // blocked API calls - only immediately instead of after
            // SRTO_PEERIDLETIMEO.
            u.breakConnectionAsPeerIdle();
            break;

        case CUDT::SSS_CONNECTING:
            // The same failure completion an async-connect failure runs:
            // SSS_INIT in the core (SSS_BROKEN would expose the socket
            // to the GC too early), SRTS_BROKEN stored in the status,
            // and a reject reason so a blocking srt_connect() reports it.
            if (u.m_RejectReason == SRT_REJ_UNKNOWN)
                u.m_RejectReason = SRT_REJ_TIMEOUT;
            u.m_State = CUDT::SSS_INIT;
            s->m_Status.store(SRTS_BROKEN);
            CUDT::uglobal().epoll_ref().update_events(
                u.m_SocketID, u.m_sPollID, SRT_EPOLL_IN | SRT_EPOLL_OUT | SRT_EPOLL_ERR, true);
            u.completeBrokenConnectionDependencies(SRT_ECONNLOST); // LOCKS!
            break;

        case CUDT::SSS_LISTENING:
            // A dead medium can never accept again: SSS_BROKEN in the
            // core exits the accept wait loop, the stored SRTS_BROKEN
            // makes a fresh srt_accept() fail and the following
            // srt_close() take the non-listener path - so the listener
            // slot is withdrawn here, not left to closeEntity().
            u.notListening();
            u.m_State = CUDT::SSS_BROKEN;
            s->m_Status.store(SRTS_BROKEN);
            CUDT::uglobal().epoll_ref().update_events(
                u.m_SocketID, u.m_sPollID, SRT_EPOLL_IN | SRT_EPOLL_OUT | SRT_EPOLL_ERR, true);
            CSync::lock_notify_all(s->m_AcceptCond, s->m_AcceptLock);
            break;

        default:
            // Everything else (never connected, closing, already
            // broken) needs no break.
            break;
        }

        s->apiRelease();
    }
}

// Must be defined here due to implementation dependency
SRTSOCKET SocketHolder::id() const { return m_pSocket->core().id(); }
SRTSOCKET SocketHolder::peerID() const { return m_pSocket->core().peerID(); }
sockaddr_any SocketHolder::peerAddr() const { return m_pSocket->core().peerAddr(); }

bool CMultiplexer::qualifyToHandleRID(EReadStatus    rst,
                                       EConnectStatus cst      SRT_ATR_UNUSED,
                                       SRTSOCKET               iDstSockID,
                                       vector<LinkStatusInfo>& toRemove,
                                       vector<LinkStatusInfo>& toProcess)
{
    ScopedLock vg(m_SocketsLock);

    if (m_lRendezvousID.empty())
        return false; // nothing to process.

    HLOGC(cnlog.Debug,
          log << FUNID() << ": updating after getting pkt with DST socket ID @" << iDstSockID
              << " status: " << ConnectStatusStr(cst));

    for (list<CRL>::iterator i = m_lRendezvousID.begin(), i_next = i; i != m_lRendezvousID.end(); i = i_next)
    {
        // Safe iterator to the next element. If the current element is erased, the iterator is updated again.
        ++i_next;

        const steady_clock::time_point tsNow = steady_clock::now();

        if (tsNow >= i->m_tsTTL)
        {
            HLOGC(cnlog.Debug,
                  log << "RID: socket @" << i->m_iID
                      << " removed - EXPIRED ("
                      // The "enforced on FAILURE" is below when processAsyncConnectRequest failed.
                      << (is_zero(i->m_tsTTL) ? "enforced on FAILURE" : "passed TTL") << "). WILL REMOVE from queue.");

            // Set appropriate error information, but do not update yet.
            // Exit the lock first. Collect objects to update them later.
            int ccerror = SRT_ECONNREJ;
            if (i->m_pUDT->m_RejectReason == SRT_REJ_UNKNOWN)
            {
                if (!is_zero(i->m_tsTTL))
                {
                    // Timer expired, set TIMEOUT forcefully
                    i->m_pUDT->m_RejectReason = SRT_REJ_TIMEOUT;
                    ccerror                   = SRT_ENOSERVER;
                }
                else
                {
                    // In case of unknown reason, rejection should at least
                    // suggest error on the peer
                    i->m_pUDT->m_RejectReason = SRT_REJ_PEER;
                }
            }

            // The call to completeBrokenConnectionDependencies() cannot happen here
            // under the lock of m_RIDListLock as it risks a deadlock.
            // Collect in 'toRemove' to update later.
            LinkStatusInfo fi = {i->m_pUDT, i->m_iID, ccerror, i->m_PeerAddr, -1};
            toRemove.push_back(fi);
            expirePending(*i->m_it);

            // i_next was preincremented, but this is guaranteed to point to
            // the element next to erased one.
            i_next = m_lRendezvousID.erase(i);
            continue;
        }
        else
        {
            HLOGC(cnlog.Debug,
                  log << "RID: socket @" << i->m_iID << " still active (remaining "
                      << FormatDuration<DUNIT_S>(i->m_tsTTL - tsNow) << " of TTL)...");
        }

        const steady_clock::time_point tsLastReq = i->m_pUDT->m_tsLastReqTime;
        const steady_clock::time_point tsRepeat =
            tsLastReq + milliseconds_from(250); // Repeat connection request (send HS).

        // A connection request is repeated every 250 ms if there was no response from the peer:
        // - RST_AGAIN means no packet was received over UDP.
        // - a packet was received, but not for THIS socket.
        if ((rst == RST_AGAIN || i->m_iID != iDstSockID) && tsNow <= tsRepeat)
        {
            HLOGC(cnlog.Debug,
                  log << "RID:@" << i->m_iID << " " << FormatDurationAuto(tsNow - tsLastReq)
                      << " passed since last connection request.");

            continue;
        }

        HLOGC(cnlog.Debug,
              log << "RID:@" << i->m_iID << " cst=" << ConnectStatusStr(cst) << " -- repeating connection request.");

        // Collect them so that they can be updated out of m_RIDListLock.
        LinkStatusInfo fi = {i->m_pUDT, i->m_iID, SRT_SUCCESS, i->m_PeerAddr, -1};
        toProcess.push_back(fi);
    }

    return !toRemove.empty() || !toProcess.empty();
}

void CMultiplexer::configure(int32_t id, const CSrtConfig& config, const sockaddr_any& reqaddr,
        const SYSSOCKET* udpsock, const SRT_VirtualTransportConfig* vtcfg, bool conclusion_first)
{
    m_mcfg = config;
    m_iID  = id;

    if (vtcfg)
    {
        // Datagrams flow through the callbacks of *vtcfg, not an OS UDP
        // socket: nothing is bound in the OS, so the requested address
        // is the local one as given (a port 0 stays 0) and there is no
        // IPV6_V6ONLY sockopt to query. conclusion_first (the internal
        // skip-induction setting) becomes a property of the channel,
        // the only place it is read from.
        m_pChannel = new CChannelVirtual(*vtcfg, reqaddr, conclusion_first);
        m_pChannel->setConfig(m_mcfg);
        m_SelfAddr = m_pChannel->getSockAddr();
    }
    else
    {
        // The channel class is abstracted out; keep the dynamic type
        // as the CChannel base, with the UDP implementation underneath.
        CChannelUDP* chan = new CChannelUDP();
        m_pChannel = chan;
        m_pChannel->setConfig(m_mcfg);

        if (udpsock)
        {
            // In this case, reqaddr contains the address
            // that has been extracted already from the
            // given socket
            chan->attach(*udpsock, reqaddr);
        }
        else if (reqaddr.empty())
        {
            // If reqaddr was set as empty, only with set family,
            // just automatically bind to the "0" address to autoselect
            // everything.
            chan->open(reqaddr.family());
        }
        else
        {
            // If at least the IP address is specified, then bind to that
            // address, but still possibly autoselect the outgoing port, if the
            // port was specified as 0.
            chan->open(reqaddr);
        }

        // After the system binding the 0 port could be reassigned by the
        // system-selected port; extract it.
        m_SelfAddr = m_pChannel->getSockAddr();

        // AFTER OPENING, check the matter of IPV6_V6ONLY option,
        // as it decides about the fact that the occupied binding address
        // in case of wildcard is both :: and 0.0.0.0, or only ::.
        if (reqaddr.family() == AF_INET6 && m_mcfg.iIpV6Only == -1)
        {
            // XXX We don't know how probable it is to get the error here
            // and resulting -1 value. As a fallback for that case, the value -1
            // is honored here, just all side-bindings for other sockes will be
            // rejected as a potential conflict, even if binding would be accepted
            // in these circumstances. Only a perfect match in case of potential
            // overlapping will be accepted on the same port.
            m_mcfg.iIpV6Only = chan->sockopt(IPPROTO_IPV6, IPV6_V6ONLY, -1);
        }
    }

    m_SndQueue.init(m_pChannel);

    // We can't use maxPayloadSize() because this value isn't valid until the connection is established.
    // We need to "think big", that is, allocate a size that would fit both IPv4 and IPv6.
    // XXX We also can't rely on MSS because it may be set very small, could be then used for data,
    // but we can't risk having that small buffers for reading a packet of unknown purpose.
    // See also changes in v1.5.7
    // const size_t payload_size = config.iMSS - CPacket::HDR_SIZE - CPacket::udpHeaderSize(AF_INET);
    const size_t payload_size = CPacket::ETH_MAX_MTU_SIZE - CPacket::HDR_SIZE - CPacket::udpHeaderSize(AF_INET);

    // XXX m_pHash hash size passed HERE!
    // (Likely here configure the hash table for m_Sockets).
    HLOGC(smlog.Debug, log << "@" << id << ": configureMuxer: config rcv queue qsize=" << 128
            << " plsize=" << payload_size << " hsize=" << 1024);
    m_RcvQueue.init(SRT_RCV_BUFFER_POOL_SERIES_SIZE, payload_size, m_pChannel);
}

void CMultiplexer::removeSender(CUDT* u)
{
    ScopedLock slk (m_SocketsLock);

    SocketHolder::sockrep_t pos = u->m_MuxNode;
    if (pos == SocketHolder::none())
        return;

    // will be re-added, if there's an API sending function called.
    m_SndQueue.m_SendOrderList.remove(pos); // [TSA] IDEM
}

//
CRcvQueue::CRcvQueue(CMultiplexer* parent):
    m_parent(parent),
    m_WorkerThread(),
#if USE_RECEIVER_UNIT_POOL
    m_pUnitPool(),
#else
    m_pUnitQueue(NULL),
#endif
    m_pChannel(NULL),
    m_zPayloadSize(),
    m_bClosing(false),
    m_mBuffer(),
    m_BufferCond()
{
    setupCond(m_BufferCond, "QueueBuffer");
}

void CRcvQueue::stop()
{
    m_bClosing = true;

    // It is allowed that the queue stops itself. It should just not try
    // to join itself.
    if (sync::this_thread_is(m_WorkerThread))
    {
        LOGC(rslog.Error, log << "RcvQueue: IPE: STOP REQUEST called from within worker thread - NOT EXITING.");
        return;
    }

    if (m_WorkerThread.joinable())
    {
        HLOGC(rslog.Debug, log << "RcvQueue: EXITing thread...");
        m_WorkerThread.join();
    }
    releaseCond(m_BufferCond);

    HLOGC(rslog.Debug, log << "RcvQueue: STOPPED.");
}

CRcvQueue::~CRcvQueue()
{
    stop();
#if USE_RECEIVER_UNIT_POOL
    // Nothing to delete here. UniquePtr should do.
#else

    HLOGC(qrlog.Debug, log << "CPacketUnitPool: DELETING series of " << m_pUnitQueue->m_HandSeries.size() << " packets");
    delete m_pUnitQueue;
#endif

    // remove all queued messages
    for (qmap_t::iterator i = m_mBuffer.begin(); i != m_mBuffer.end(); ++i)
    {
        while (!i->second.empty())
        {
            CPacket* pkt = i->second.front();
            delete pkt;
            i->second.pop();
        }
    }
}

void srt::CRcvQueue::resetAtFork()
{
    resetThread(&m_WorkerThread);
    resetCond(m_BufferCond);
}

#if HVU_ENABLE_LOGGING
sync::atomic<int> CRcvQueue::m_counter(0);
#endif


#if USE_RECEIVER_UNIT_POOL

void CRcvQueue::retrieveUnit_raw(CPacketUnitPool::UnitPtr& to)
{
    m_pUnitPool->hand_pull_raw((to));
    HLOGC(qrlog.Debug, log << "CRcvQueue: unit retrieved; in-hand remaining: " << m_pUnitPool->hand_size());
}

bool CRcvQueue::retrieveUnit(CPacketUnitPool::UnitPtr& to)
{
    bool ret = m_pUnitPool->hand_pull((to));
    HLOGC(qrlog.Debug, log << "CRcvQueue: unit "
            << (ret ? "" : "NOT ")
            << "retrieved; in-hand remaining: " << m_pUnitPool->hand_size());
    return ret;
}

CPacketUnitPool::Unit* CRcvQueue::viewUnit()
{
    HLOGC(qrlog.Debug, log << "CRcvQueue: unit view requested");
    if (!m_pUnitPool->hand_refill())
    {
        HLOGC(qrlog.Debug, log << "CRcvQueue: UNIT NOT OBTAINED. Hand: " << m_pUnitPool->hand_size()
                << " Solid: " << m_pUnitPool->solid_size() << " Condenser: " << m_pUnitPool->condenser_size());
        return NULL;
    }

    // If refilling was working, this should return true.
    CPacketUnitPool::Unit* ret = m_pUnitPool->hand_peek();
    SRT_ASSERT(ret);
    return ret;
}
#endif

void CRcvQueue::init(int series_size, size_t payload, CChannel* cc)
{
    m_zPayloadSize = payload;

#if USE_RECEIVER_UNIT_POOL

    // Normally this 128 is used here, but 32 would be a bit better
    // as a single-shot resolution.
    m_pUnitPool.reset(new CPacketUnitPool(series_size, payload));

    // XXX This is initial, so should work, but formally the exit
    // code should be checked.
    m_pUnitPool->hand_refill();

#else
    SRT_ASSERT(m_pUnitQueue == NULL);
    m_pUnitQueue = new CUnitQueue(series_size, (int)payload);
#endif

    m_pChannel = cc;

#if HVU_ENABLE_LOGGING
    const int cnt = ++m_counter;
    const string thrname = ofcat("SRT:RcvQ:w", cnt);
#else
    const string thrname = "SRT:RcvQ:w";
#endif

    if (!StartThread((m_WorkerThread), CRcvQueue::worker_fwd, this, thrname.c_str()))
    {
        throw CUDTException(MJ_SYSTEMRES, MN_THREAD);
    }
}

void* CRcvQueue::worker_fwd(void* param) ATR_NOEXCEPT
{
    CRcvQueue*   self = (CRcvQueue*)param;
    self->worker();
    return NULL;
}

void CRcvQueue::worker() ATR_NOEXCEPT
{
    string thname;
    ThreadName::get(thname);
    THREAD_STATE_INIT(thname.c_str());

    while (!m_bClosing)
    {
        // NOTE: `pkt` points to a packet inside a unit that was used to read the packet.
        // It's provided (not NULL) only if it was read and it was a control packet.
        const CPacket* pkt = NULL;
        EConnectStatus cst  = CONN_AGAIN;
        SRTSOCKET id = SRT_SOCKID_CONNREQ;
        EReadStatus rst = worker_RetrieveAndProcessUnit((cst), (pkt), (id));
        INCREMENT_THREAD_ITERATIONS();
        if (rst == RST_OK)
        {
            // CAN RETURN CONN_REJECT, but m_RejectReason is already set
            HLOGC(qrlog.Debug, log << CONID() << "worker: result for the unit: " << ConnectStatusStr(cst));
            if (cst == CONN_AGAIN)
            {
                continue;
            }
        }
        else if (rst == RST_ERROR)
        {
            // According to the description by CChannel::recvfrom, this can be either of:
            // - IPE: all errors except EBADF
            // - socket was closed in the meantime by another thread: EBADF
            // If EBADF, then it's expected that the "closing" state is also set.
            // Check that just to report possible errors, but interrupt the loop anyway.
            if (m_bClosing)
            {
                HLOGC(qrlog.Debug,
                      log << CONID() << "CChannel reported error, but Queue is closing - INTERRUPTING worker.");
                break;
            }
            else
            {
                LOGC(qrlog.Fatal,
                     log << CONID()
                         << "CChannel reported ERROR DURING TRANSMISSION - IPE. NOT INTERRUPTING the worker until it's explicitly closed.");

                // Issue #3185, blocking: -- break;
                // "break" should never be used because it causes worker thread to exit,
                // while this shall never be done, unless the multiplexer is broken and requested to exit.
            }
            cst = CONN_REJECT;

            // DO NOT interrupt though - the worker thread must run until all
            // sockets are removed from the multiplexer. Alternatively you can forcefully
            // remove all sockets from the receiver list.
            continue;
        }
        // OTHERWISE: RST_AGAIN. No data was read, but the process should continue.

        // take care of the timing event for all UDT sockets
        const steady_clock::time_point curtime_minus_syn =
            steady_clock::now() - microseconds_from(CUDT::COMM_SYN_INTERVAL_US);

        m_parent->rollUpdateSockets(curtime_minus_syn);

        IF_HEAVY_LOGGING(const char* rstname[3] = { "ERROR", "OK", "AGAIN" });

        HLOGC(qrlog.Debug, log << "worker: READ STATUS: " <<  rstname[rst+1]
                << " --> updateConnStatus. cst=" << ConnectStatusStr(cst) << " id=" << id);

        // Check connection requests status for all sockets in the RendezvousQueue.
        // Pass the connection status from the last call of:
        // worker_ProcessAddressedPacket --->
        // worker_TryAsyncRend_OrStore --->
        // CUDT::processAsyncConnectResponse --->
        // CUDT::processConnectResponse
        //
        // NOTE: CONN_REJECT may be entering here, but it will be treated like CONN_AGAIN.

        updateConnStatus(rst, cst, pkt);

        // XXX updateConnStatus may have removed the connector from the list,
        // however there's still m_mBuffer in CRcvQueue for that socket to care about.

        // A channel that has once reported its medium broken can never
        // carry a datagram again; every socket of this multiplexer must
        // break then, not wait out the peer-idle timeout on a medium
        // that will never deliver a response. Runs once per
        // multiplexer; a UDP channel never reports broken.
        if (m_pChannel->isBroken())
            m_parent->breakAllSocketsOnBrokenMedium();
    }

    HLOGC(qrlog.Debug, log << "worker: EXIT");

    THREAD_EXIT();
}

EReadStatus CRcvQueue::worker_DropIncomingPacket(sockaddr_any& w_addr)
{
    CPacket temp;
    temp.allocate(m_zPayloadSize);
    THREAD_PAUSED();
    EReadStatus rst = m_pChannel->recvfrom((w_addr), (temp));
    THREAD_RESUMED();
    // Note: this will print nothing about the packet details unless heavy logging is on.
    LOGC(qrlog.Error, log << CONID() << "LOCAL STORAGE DEPLETED. Dropping 1 packet: " << temp.Info());

    // Be transparent for RST_ERROR, but ignore the correct
    // data read and fake that the packet was dropped.
    return rst == RST_ERROR ? RST_ERROR : RST_AGAIN;
}

// Possible return values:
// - CONN_CONTINUE: the socket is acquired, you can continue passing the packet to it.
// - any other: this is an error, socket NOT acquired
// must be static due to dependencies that can't be exposed to the interface
static EConnectStatus rcv_AcquireTargetSocket(CMultiplexer* parent, SRTSOCKET id, const sockaddr_any& addr, SocketKeeper& w_sk, SocketHolder::State& w_hstate)
{
    w_hstate = SocketHolder::INIT;
    CUDTSocket* s = parent->findAgent(id, addr, (w_hstate), parent->ACQ_ACQUIRE);
    if (!s)
    {
        HLOGC(cnlog.Debug,
                log << CUDTUnited::CONID(id) << "worker_ProcessAddressedPacket: socket @"
                << id << " not found as expecting packet from " << addr.str()
                << " - POSSIBLE ATTACK, ignore packet");
        return CONN_AGAIN; // This means that the packet should be ignored.
    }

    // Test pending before checking for connected.
    if (w_hstate == SocketHolder::PENDING)
    {
        w_sk.socket = s;
        return CONN_CONTINUE;
    }

    // Although we don´t have an exclusive passing here,
    // we can count on that when the socket was once present in the hash,
    // it will not be deleted for at least one GC cycle. But we still need
    // to maintain the object existence as long as it's in use.
    // Note that here we are out of any locks, so m_GlobControlLock can be locked.

    CUDT& u = s->core();
    if (!u.stillConnected())
    {
        // Socket will be released in this block.
        SocketKeeper sk = CUDT::keep_noacquire(s); // Acquired by findAgent() call
        u.updateRejectReason(SRT_REJ_CLOSE);

        HLOGC(cnlog.Debug, log << "worker_ProcessAddressedPacket: target @"
                << id << " is being closed, rejecting");
        // The socket is currently in the process of being disconnected
        // or destroyed. Ignore.
        // XXX send UMSG_SHUTDOWN in this case?
        // XXX May it require mutex protection?
        return CONN_REJECT;
    }

    w_sk.socket = s;
    return CONN_CONTINUE;
}

EReadStatus CRcvQueue::worker_RetrieveAndProcessUnit(EConnectStatus& w_cst, const CPacket*& w_pkt, SRTSOCKET& w_id)
{
    w_pkt = NULL;

    sockaddr_any sa(m_parent->selfAddr().family());
#if USE_RECEIVER_UNIT_POOL
    CPacketUnitPool::Unit* unit = viewUnit();
#else
    CUnit* unit = m_pUnitQueue->getNextAvailUnit();
#endif
    if (!unit)
    {
        // no space, skip this packet
        return worker_DropIncomingPacket((sa));
    }

    unit->m_Packet.setLength(m_zPayloadSize);

    // reading next incoming packet, recvfrom returns -1 is nothing has been received
    THREAD_PAUSED();
    EReadStatus rst = m_pChannel->recvfrom((sa), (unit->m_Packet));
    THREAD_RESUMED();

    if (rst != RST_OK)
        return rst;

    w_id = unit->m_Packet.id();
    HLOGC(qrlog.Debug,
            log << "INCOMING PACKET: FROM=" << sa.str() << " BOUND=" << m_pChannel->bindAddressAny().str() << " "
            << unit->m_Packet.Info());

    // Here we don't have to pass the unit to the function because
    // the Unit Pool is exclusive for this thread and it has been ensured
    // that the local unit series contains at least one packet and the last
    // unit in the series is the one that was rewritten.

    if (int(w_id) < 0) // Any negative (illegal range) and SRT_INVALID_SOCK
    {
        // User error on peer. May log something, but generally can only ignore it.
        // XXX Think maybe about sending some "connection rejection response".
        HLOGC(qrlog.Debug,
                log << CONID() << "RECEIVED negative socket w_id '" << w_id
                << "', rejecting (POSSIBLE ATTACK)");
        w_cst = CONN_AGAIN;
        return rst;
    }

    // Can be later reset to NULL in case of a data packet.
    w_pkt = &unit->m_Packet;

    // Note to rendezvous connection. This can accept:
    // - ID == 0 - take the first waiting rendezvous socket that matches the address
    // - ID > 0  - find the rendezvous socket that has this ID.
    if (w_id == SRT_SOCKID_CONNREQ)
    {
        // ID 0 is for connection request, which should be passed to the listening socket or rendezvous sockets
        // NOTE: packet can be rewritten so that it is reused for sending the response.
        w_cst = worker_ProcessConnectionRequest( (unit->m_Packet), sa);
        return rst;
    }

    // Otherwise ID is expected to be associated with:
    // - an enqueued rendezvous socket
    // - a socket connected to a peer
    SocketKeeper sk = CUDT::keep_none();
    SocketHolder::State hstate;
    w_cst = rcv_AcquireTargetSocket(m_parent, w_id, sa, (sk), (hstate));
    if (w_cst == CONN_CONTINUE)
    {
        CUDT* u = &sk.socket->core();
        if (hstate == SocketHolder::PENDING)
        {
            HLOGC(cnlog.Debug, log << "worker: resending to PENDING socket @" << w_id);
            w_cst = worker_RetryOrRendezvous(u, unit->m_Packet);
            return rst;
        }

        HLOGC(cnlog.Debug, log << "Dispatching a " << (unit->m_Packet.isControl() ? "CONTROL MESSAGE" : "DATA PACKET")
                << " to @" << w_id);

        if (unit->m_Packet.isControl())
        {
            // The unit is processed in place and the packet buffer is still
            // in the local series pool.
            u->processCtrl(unit->m_Packet);
        }
        else
        {
            // NOTE: Data packet is swallowed by the receiver buffer and shall
            // not be referred to from here anymore.
            w_pkt = NULL;

#if USE_RECEIVER_UNIT_POOL
            // We need to pop off the packet first, as *this will be
            // potentially used to extract additional units from.  Might be,
            // this unit will not be acquired, and in this case this function
            // should return it to *this.
            CPacketUnitPool::UnitPtr passunit;

            // `passunit` will be same as `unit`, just owned this time.
            // Existence ensured through viewUnit() so no need to check refill
            retrieveUnit_raw((passunit));
            u->acquireDataPacket((passunit), this); // passunit might be acquired
            if (passunit) // did not acquire
                returnUnit((passunit));
#else
            u->processData(unit, this);
#endif
        }

        if (u->isConnectionEnding())
        {
            // If these flags are set, the socket is no longer eligible for any
            // updates, and they no longer are consistent as "former" group members.

            return RST_OK; // because we did handle the packet.
        }

        HLOGC(cnlog.Debug, log << "POST-DISPATCH update for @" << w_id);
        u->checkTimers();

        // XXX Optimize it better
        // We dispatch here `w_id` again because we can't keep the SocketEntry locked.
        // Check, however, if keeping the socket through SocketKeeper can ensure that,
        // so that this dispatching can be avoided.
        m_parent->updateUpdateOrder(w_id, sync::steady_clock::now());
    }

    // w_cst CAN BE CONN_REJECT, but m_RejectReason is already set
    return rst;
}

EConnectStatus CRcvQueue::worker_ProcessConnectionRequest(CPacket& packet, const sockaddr_any& addr)
{
    HLOGC(cnlog.Debug,
          log << "Got sockID=0 from " << addr.str() << " - trying to resolve it as a connection request...");
    // Introduced protection because it may potentially happen
    // that another thread could have closed the socket at
    // the same time and inject a bug between checking the
    // pointer for NULL and using it.
    int  listener_ret  = SRT_REJ_UNKNOWN;
    bool have_listener = false;
    {
        SharedLock shl(m_pListener);
        CUDT*      pListener = m_pListener.get_locked(shl);

        if (pListener)
        {
            LOGC(cnlog.Debug, log << "PASSING request from: " << addr.str() << " to listener:" << pListener->socketID());
            listener_ret = pListener->processConnectRequest(addr, packet);

            // This function does return a code, but it's hard to say as to whether
            // anything can be done about it. In case when it's stated possible, the
            // listener will try to send some rejection response to the caller, but
            // that's already done inside this function. So it's only used for
            // displaying the error in logs.

            have_listener = true;
        }
    }

    // NOTE: Rendezvous sockets do bind(), but not listen(). It means that the socket is
    // ready to accept connection requests, but they are not being redirected to the listener
    // socket, as this is not a listener socket at all. This goes then HERE.

    if (have_listener) // That is, the above block with m_pListener->processConnectRequest was executed
    {
        LOGC(cnlog.Debug,
             log << CONID() << "Listener got the connection request from: " << addr.str()
                 << " result:" << RequestTypeStr(UDTRequestType(listener_ret)));
        return listener_ret == SRT_REJ_UNKNOWN ? CONN_CONTINUE : CONN_REJECT;
    }

    if (worker_TryAcceptedSocket(packet, addr))
    {
        HLOGC(cnlog.Debug, log << "connection request to an accepted socket succeeded");
        return CONN_CONTINUE;
    }
    else
    {
        HLOGC(cnlog.Debug, log << "connection request to an accepted socket failed. Will retry RDV or store");
    }

    // If there is no listener waiting for that packet, try a rendezvous socket
    // for the incoming address. This is then regardless if the peer knows the
    // proper ID or not. Anyway, if the proper ID was supplied, it would be handled
    // earlier by retrievePending called from worker_ProcessAddressedPacket.
    CUDT* u = m_parent->retrieveRID(addr, SRT_SOCKID_CONNREQ);
    if (!u)
    {
        HLOGC(cnlog.Debug, log << CONID()
                << "worker_ProcessConnectionRequest: no sockets expect connection from " << addr.str()
                << " - POSSIBLE ATTACK, ignore packet");
        return CONN_AGAIN;
    }

    return worker_RetryOrRendezvous(u, packet);
}

bool CRcvQueue::worker_TryAcceptedSocket(const CPacket& pkt, const sockaddr_any& addr)
{
    // We are working with a possibly HS packet... check that.
    if (pkt.getLength() < CHandShake::m_iContentSize || !pkt.isControl(UMSG_HANDSHAKE))
        return false;

    CHandShake hs;
    if (0 != hs.load_from(pkt.data(), pkt.size()))
        return false;

    // HSv4 callers are rejected by the listener, so they can't have an accepted socket.
    if (hs.m_iReqType != URQ_CONCLUSION || hs.m_iVersion < CUDT::HS_VERSION_SRT1)
        return false;

    // Ok, at last we have a peer ID info
    SRTSOCKET peerid = hs.m_iID;

    // Now search for a socket that has this peer ID
    CUDTSocket* s = m_parent->findPeer(peerid, addr, m_parent->ACQ_ACQUIRE);
    if (!s)
    {
        HLOGC(cnlog.Debug, log << "worker_TryAcceptedSocket: can't find accepted socket for peer -@" << peerid
                               << " and address: " << addr.str() << " - POSSIBLE ATTACK, rejecting");
        return false;
    }

    // Acquired in findPeer, so this can be now kept without acquiring m_GlobControlLock.
    SocketKeeper keep_found = CUDT::keep_noacquire(s);

    CUDT* u = &s->core();
    if (u->isConnectionEnding())
    {
        return false;
    }

    // Same as CUDTUnited::locatePeer(), require also the ISN to match, so that
    // only a repetition of the request that has created this socket is responded.
    if (hs.m_iISN != u->peerISN())
    {
        HLOGC(cnlog.Debug, log << "worker_TryAcceptedSocket: accepted socket @" << u->m_SocketID << " for peer -@"
                << peerid << " has ISN=" << u->peerISN() << ", request has ISN=" << hs.m_iISN << " - rejecting");
        return false;
    }

    HLOGC(cnlog.Debug, log << "FOUND accepted socket @" << u->m_SocketID << " that is a peer for -@"
            << peerid << " - DISPATCHING to it to resend HS response");

    return u->resendConclusionResponse(pkt.udpDestAddr(), (hs));
}

EConnectStatus CRcvQueue::worker_RetryOrRendezvous(CUDT* u, const CPacket& packet)
{
    HLOGC(cnlog.Debug, log << "worker_RetryOrRendezvous: packet RESOLVED TO @" << u->id() << " -- continuing as ASYNC CONNECT");
    // This is practically same as processConnectResponse, just this applies
    // appropriate mutex lock - which can't be done here because it's intentionally private.
    // OTOH it can't be applied to processConnectResponse because the synchronous
    // call to this method applies the lock by itself, and same-thread-double-locking is nonportable (crashable).
    EConnectStatus cst = u->processAsyncConnectResponse(packet);
    if (cst != CONN_CONFUSED)
        return cst;

    LOGC(cnlog.Warn, log << "worker_RetryOrRendezvous: PACKET NOT HANDSHAKE - re-requesting handshake from peer");
    storePktClone(u->id(), packet);
    if (!u->processAsyncConnectRequest(RST_AGAIN, CONN_CONTINUE, &packet, u->m_PeerAddr))
    {
        // Reuse previous behavior to reject a packet
        return CONN_REJECT;
    }
    return CONN_CONTINUE;
}

bool CRcvQueue::setListener(CUDT* u)
{
    return m_pListener.compare_exchange(NULL, u);
}

CUDT* CRcvQueue::getListener()
{
    SharedLock lkl (m_pListener);
    return m_pListener.get_locked(lkl);
}

// XXX NOTE: TSan reports here false positive against the call
// to locateSocket in CUDTUnited::newConnection. This here will apply
// exclusive lock on m_pListener, while the caller may keep a lock on
// CUDTUnited::m_GlobControlLock (see CUDTSocket::breakSocket_LOCKED).
// As the other thread locks both as shared, this is no deadlock risk.
bool CRcvQueue::removeListener(CUDT* u)
{
    bool rem = m_pListener.compare_exchange(u, NULL);
    // DO NOT delete socket here. Just listener.
    return rem;
}

void CMultiplexer::registerCRL(const CRL& setup)
{
    ScopedLock vg(m_SocketsLock);

    // Check first if the alleged socket is already in the map,
    // otherwise it wasn't bound. This should never happen, so
    // it's more a sanity check. The check is necessary because
    // the RID queue is not allowed to keep sockets that were not
    // previously assigned to this multiplexer.
    sockmap_t::iterator p = m_SocketMap.find(setup.m_iID);
    if (p == m_SocketMap.end())
    {
        LOGC(qmlog.Error, log << "registerCRL: IPE: socket @" << setup.m_iID << " not found in muxer id=" << m_iID);
        return;
    }

    m_lRendezvousID.push_back(setup);
    std::list<CRL>::iterator last = m_lRendezvousID.end();
    --last;
    last->m_it = p->second;

    // Ok, the RID is only a helping map to extract incoming connection
    // request, but the caller or rendezvous socket, for which this function
    // is being called, needs to qualify this socket as a pending for connection.

    p->second->setConnector(setup.m_PeerAddr, setup.m_tsTTL);
}

// DEBUG SUPPORT
string SocketHolder::report() const
{
    // XXX make it better performant in the new logging format
    std::ostringstream out;

    out << "@";
    if (m_pSocket)
        out << m_pSocket->core().id();
    else
        out << "!!!";

    out << " s=" << StateStr(m_State);

    out << " PEER: @";
    if (peerID() <= 0)
        out << "NONE";
    else
        out << peerID();

    if (!m_PeerAddr.empty())
        out << " (" << m_PeerAddr.str() << ")";

    out << " TS:";

    if (!is_zero(m_tsRequestTTL))
        out << " RQ:" << FormatTime(m_tsRequestTTL);
    if (!is_zero(m_UpdateOrder.time))
        out << " UP:" << FormatTime(m_UpdateOrder.time);
    if (!is_zero(m_SendOrder.time))
        out << " SN:" << FormatTime(m_SendOrder.time);

    return out.str();
}

void CRcvQueue::removeConnector(const SRTSOCKET& id)
{
    HLOGC(cnlog.Debug, log << "removeConnector: removing @" << id);
    m_parent->removeRID(id);

    ScopedLock bufferlock(m_BufferLock);

    qmap_t::iterator i = m_mBuffer.find(id);
    if (i != m_mBuffer.end())
    {
        HLOGC(cnlog.Debug,
              log << "removeConnector: ... and its packet queue with " << i->second.size() << " packets collected");
        while (!i->second.empty())
        {
            delete i->second.front();
            i->second.pop();
        }
        m_mBuffer.erase(i);
    }
}

void CRcvQueue::kick()
{
    CSync::lock_notify_all(m_BufferCond, m_BufferLock);
}

void CRcvQueue::storePktClone(SRTSOCKET id, const CPacket& pkt)
{
    CUniqueSync passcond(m_BufferLock, m_BufferCond);

    qmap_t::iterator i = m_mBuffer.find(id);

    if (i == m_mBuffer.end())
    {
        m_mBuffer[id].push(pkt.clone());
        passcond.notify_one();
    }
    else
    {
        // Avoid storing too many packets, in case of malfunction or attack.
        if (i->second.size() > 16)
            return;

        i->second.push(pkt.clone());
    }
}

bool CMultiplexer::addSocket(CUDTSocket* s)
{
    sync::ScopedLock lk (m_SocketsLock);

    // Check if socket is not added twice, just in case
    sockmap_t::iterator fo = m_SocketMap.find(s->core().id());
    if (fo != m_SocketMap.end())
    {
        LOGC(qmlog.Error, log << "IPE: attempting to add @" << s->core().m_SocketID << " TWICE (already found)");
        return false;
    }

    m_Sockets.push_back(SocketHolder::initial(s));
    std::list<SocketHolder>::iterator last = m_Sockets.end();
    --last; // guaranteed to be valid after push_back
    m_SocketMap[s->core().m_SocketID] = last;
    s->core().m_MuxNode = SocketHolder::rep(m_Sockets, last);
    ++m_zSockets;
    HLOGC(qmlog.Debug, log << "MUXER: id=" << m_iID << " added @" << s->core().m_SocketID << " (total of " << m_zSockets.load() << " sockets)");

#if SRT_ENABLE_THREAD_DEBUG
    last->addCondSanitizer(s->core().m_RcvTsbPdCond);
#endif

    return true;
}

bool CMultiplexer::setConnected(SRTSOCKET id)
{
    if (!m_zSockets)
    {
        LOGC(qmlog.Error, log << "setConnected: MUXER id=" << m_iID << " no sockets while looking for @" << id);
        return false;
    }

    sync::ScopedLock lk (m_SocketsLock);

    sockmap_t::iterator fo = m_SocketMap.find(id);
    if (fo == m_SocketMap.end())
    {
        LOGC(qmlog.Error, log << "setConnected: MUXER id=" << m_iID << " NOT FOUND: @" << id);
        return false;
    }

    std::list<SocketHolder>::iterator point = fo->second;
    SocketHolder& sh = *point;

    // XXX assert?
    if (!sh.m_pSocket)
    {
        LOGC(qmlog.Error, log << "MUXER id=" << m_iID << " IPE: @" << id << " found, but NULL socket");
        return false;
    }

    // Unknown why it might happen, so leaving just in case.
    if (sh.m_pSocket->core().m_PeerID < 1)
    {
        LOGC(qmlog.Warn, log << "MUXER: @" << id << " has no peer set");
        return false;
    }

    // It's hard to distinguish the origin of the call,
    // and in case of caller you already have set the peer address
    // in advance, while for the accepted socket this is only
    // known when creating the socket, but passing it there is
    // complicated. So, instead we simply rewrite the peer address
    // from the settings in the CUDT entity, and only in case when
    // it wasn't yet set. We recognize it by having port == 0 because
    // this isn't a valid port number, at least not of the peer.
    if (sh.m_PeerAddr.hport() == 0)
    {
        sh.m_PeerAddr = sh.m_pSocket->core().m_PeerAddr;
    }

    SRTSOCKET prid = sh.m_pSocket->core().m_PeerID;
    m_RevPeerMap[prid] = id;
    sh.m_State = SocketHolder::ACTIVE;

    m_UpdateOrderList.insert(steady_clock::now(), SocketHolder::rep(m_Sockets, point));

    HLOGC(qmlog.Debug, log << "MUXER id=" << m_iID << ": connected: " << sh.report()
            << "UPDATE-LIST: pos=" << point->m_UpdateOrder.pos
            << " TIME:" << FormatTime(point->m_UpdateOrder.time) << " total "
            << m_UpdateOrderList.size() << " sockets");

    return true;
}

bool CMultiplexer::setBroken(SRTSOCKET id)
{
    if (!m_zSockets)
    {
        LOGC(qmlog.Error, log << "setBroken: MUXER id=" << m_iID << " no sockets while looking for @" << id);
        return false;
    }

    sync::ScopedLock lk (m_SocketsLock);
    return setBrokenInternal(id);
}

bool CMultiplexer::setBrokenInternal(SRTSOCKET id)
{
    sockmap_t::iterator fo = m_SocketMap.find(id);
    if (fo == m_SocketMap.end())
    {
        LOGC(qmlog.Error, log << "setBroken: MUXER id=" << m_iID << " NOT FOUND: @" << id);
        return false;
    }

    std::list<SocketHolder>::iterator point = fo->second;
    setBrokenDirect(point);
    return true;
}

void CMultiplexer::setBrokenDirect(sockiter_t point)
{
    m_RevPeerMap.erase(point->setBrokenPeer());

    HLOGC(qmlog.Debug, log << "setBroken: MUXER id=" << m_iID << " set to @" << point->id());
}

bool CMultiplexer::deleteSocket(SRTSOCKET id)
{
    if (!m_zSockets)
    {
        LOGC(qmlog.Error, log << "deleteSocket: MUXER id=" << m_iID << " no sockets while looking for @" << id);
        return false;
    }

    sync::ScopedLock lk (m_SocketsLock);

    sockmap_t::iterator fo = m_SocketMap.find(id);
    if (fo == m_SocketMap.end())
    {
        LOGC(qmlog.Error, log << "deleteSocket: MUXER id=" << m_iID << " no socket @" << id);
        return false;
    }

    std::list<SocketHolder>::iterator point = fo->second;
    HLOGC(qmlog.Debug, log << "deleteSocket: removing: " << point->report());

    // Remove from m_lRendezvousID (no longer valid after removal from here)
    for (list<CRL>::iterator i = m_lRendezvousID.begin(), i_next = i; i != m_lRendezvousID.end(); i = i_next)
    {
        // Safe iterator to the next element. If the current element is erased, the iterator is updated again.
        ++i_next;

        if (i->m_it == point)
            m_lRendezvousID.erase(i);
    }

    // Remove from the Update Lists, if present
    CUDTSocket* s = point->m_pSocket;

    // Remove from maps and list
    m_UpdateOrderList.erase(SocketHolder::rep(m_Sockets, point));
    m_SndQueue.m_SendOrderList.remove(SocketHolder::rep(m_Sockets, point));

    // As this is being waited for in another thread, you need to request sync.
    // It will be anyway effective only after this function exits and unlocks m_SocketsLock.
    m_SndQueue.m_SendOrderList.notify_schedule();

    HLOGC(qmlog.Debug, log << "UPDATE-LIST: removed @" << id << " per removal from muxer");

    s->core().m_MuxNode = SocketHolder::none(); // rewrite before it becomes invalid
    m_RevPeerMap.erase(point->peerID());
    m_SocketMap.erase(id); // fo is no longer valid!
    m_Sockets.erase(point);
    --m_zSockets;
    HLOGC(qmlog.Debug, log << "deleteSocket: MUXER id=" << m_iID << " removed @" << id << " (remaining " << m_zSockets << ")");
    return true;
}

/// Find a mapped CUDTSocket whose id is @a id.
CUDTSocket* CMultiplexer::findAgent(SRTSOCKET id, const sockaddr_any& remote_addr,
        SocketHolder::State& w_state, AcquisitionControl acq)
{
    sync::ScopedLock lk (m_SocketsLock);
    if (!m_zSockets)
    {
        LOGC(qmlog.Error, log << "findAgent: MUXER id=" << m_iID << " no sockets while looking for @" << id);
        return NULL;
    }

    sockmap_t::iterator fo = m_SocketMap.find(id);
    if (fo == m_SocketMap.end())
    {
        LOGC(qmlog.Error, log << "findAgent: MUXER id=" << m_iID << " no socket @" << id);
        return NULL;
    }

    std::list<SocketHolder>::iterator point = fo->second;

    // Note that this finding function needs a socket
    // that is currently connected, so if it's not, behave
    // as if nothing was found.
    sync::steady_clock::time_point ttl;
    SocketHolder::MatchState ms = point->checkIncoming(remote_addr, (ttl), (w_state));

    if (ms != SocketHolder::MS_OK)
    {
        if (ms != SocketHolder::MS_INVALID_STATE)
        {
            LOGC(qmlog.Error, log << "findAgent: MUXER id=" << m_iID << ": " << point->report()
                    << " request from " << remote_addr.str() << " invalid "
                    << SocketHolder::MatchStr(ms));
            return NULL;
        }
        HLOGC(qmlog.Debug, log << "findAgent: MUXER id=" << m_iID << " INVALID STATE: " << point->report());
        return NULL;
    }

    HLOGC(qmlog.Debug, log << "findAgent: MUXER id=" << m_iID << " found " << point->report());
    if (acq == ACQ_ACQUIRE)
        point->m_pSocket->apiAcquire();
    return point->m_pSocket;
}

string SocketHolder::MatchStr(SocketHolder::MatchState ms)
{
    static const string table [] = {
        "OK",
        "STATE",
        "ADDRESS",
        "DATA"
    };
    return table[int(ms)];
}

/// Find a mapped CUDTSocket for whom the peer ID has
/// been assigned as @a rid.
CUDTSocket* CMultiplexer::findPeer(SRTSOCKET rid, const sockaddr_any& remote_addr, AcquisitionControl acq)
{
    if (!m_zSockets)
    {
        HLOGC(qmlog.Debug, log << "findPeer: MUXER id=" << m_iID << " no sockets while looking for -@" << rid);
        return NULL;
    }

    sync::ScopedLock lk (m_SocketsLock);

    std::map<SRTSOCKET, SRTSOCKET>::iterator rfo = m_RevPeerMap.find(rid);
    if (rfo == m_RevPeerMap.end())
    {
        HLOGC(qmlog.Debug, log << "findPeer: MUXER id=" << m_iID << " -@" << rid << " not found in rev map");
        return NULL;
    }
    const int id = rfo->second;

    sockmap_t::iterator fo = m_SocketMap.find(id);
    if (fo == m_SocketMap.end())
    {
        LOGC(qmlog.Error, log << "findPeer: IPE: MUXER id=" <<m_iID << ": for -@" << rid << " found assigned @" << id
                << " but not found in the map!");
        return NULL;
    }

    std::list<SocketHolder>::iterator point = fo->second;
    if (point->m_PeerAddr != remote_addr)
    {
        LOGC(qmlog.Error, log << "findPeer: MUXER id=" <<m_iID << ": for -@" << rid << " found assigned @" << id
                << " .addr=" << point->m_PeerAddr.str() << " differs to req " << remote_addr.str());
        return NULL;
    }

    if (acq == ACQ_ACQUIRE)
        point->m_pSocket->apiAcquire();

    return point->m_pSocket;
}

/// Check if this multiplexer serves a socket recording the given
/// address as its peer address. While the handshake of a freshly
/// accepted socket is still in flight (before setConnected() stamps the
/// holder's dispatch copy), the address stamped on the core by
/// newConnection is used instead; a socket whose peer id equals
/// @a for_peer_id is skipped - the holder's own retransmitted handshake.
bool CMultiplexer::hasPeerAddr(const sockaddr_any& addr, SRTSOCKET for_peer_id, SRTSOCKET* w_occupant) const
{
    sync::ScopedLock lk (m_SocketsLock);

    for (std::list<SocketHolder>::const_iterator i = m_Sockets.begin(); i != m_Sockets.end(); ++i)
    {
        if (!i->m_pSocket)
            continue;

        // The dispatch copy is stamped for a caller by setConnector and
        // for an accepted connection by setConnected - the state says
        // whether it is set, the address contents do not (port 0 is a
        // legal part of a label).
        const bool dispatch_stamped =
            i->m_State == SocketHolder::PENDING || i->m_State == SocketHolder::ACTIVE;
        const sockaddr_any& peer_addr = dispatch_stamped ? i->m_PeerAddr : i->m_pSocket->core().m_PeerAddr;

        if (peer_addr == addr && i->peerID() != for_peer_id)
        {
            if (w_occupant)
                *w_occupant = i->id();
            return true;
        }
    }

    return false;
}

steady_clock::time_point CMultiplexer::updateSendNormal(CUDTSocket* s)
{
    const steady_clock::time_point currtime = steady_clock::now();

    ScopedLock lks (m_SocketsLock);
    bool updated SRT_ATR_UNUSED =
        m_SndQueue.m_SendOrderList.update(s->core().m_MuxNode, SocketHolder::DONT_RESCHEDULE, currtime);
    HLOGC(qslog.Debug, log << s->core().CONID() << "NORMAL update: " << (updated ? "" : "NOT ")
            << "updated to " << FormatTime(currtime));
    return currtime;
}

void CMultiplexer::updateSendFast(CUDTSocket* s)
{
    steady_clock::duration immediate = milliseconds_from(1);
    steady_clock::time_point yesterday = steady_clock::time_point(immediate);

    ScopedLock lks (m_SocketsLock);
    bool updated SRT_ATR_UNUSED =
        m_SndQueue.m_SendOrderList.update(s->core().m_MuxNode, SocketHolder::DO_RESCHEDULE, yesterday);
    HLOGC(qslog.Debug, log << s->core().CONID() << "FAST update: " << (updated ? "" : "NOT ")
            << "updated");
}


void CMultiplexer::setReceiver(CUDT* u)
{
    SRT_ASSERT_AFFINITY(m_RcvQueue.m_WorkerThread.get_id());
    SRT_ASSERT(u->m_bOpened);

    HLOGC(qrlog.Debug, log << u->CONID() << " SOCKET pending for connection - ADDING TO RCV QUEUE/MAP (directly)");
    setConnected(u->m_SocketID);
    // Register in updates -- done in setConnected!
}

void CMultiplexer::updateUpdateOrder(SRTSOCKET id, const sync::steady_clock::time_point& tnow)
{
    if (!m_zSockets)
    {
        LOGC(qmlog.Error, log << "updateUpdateOrder: MUXER id=" << m_iID << " no sockets while looking for @" << id);
        return;
    }

    sync::ScopedLock lk (m_SocketsLock);

    sockmap_t::iterator fo = m_SocketMap.find(id);
    if (fo == m_SocketMap.end())
    {
        LOGC(qmlog.Error, log << "updateUpdateOrder: MUXER id=" << m_iID << " no socket @" << id);
        return;
    }

    std::list<SocketHolder>::iterator point = fo->second;
    if (point->m_UpdateOrder.pos == m_UpdateOrderList.npos)
    {
        // Weird, but don't add it either.
        HLOGC(qmlog.Error, log << "UPDATE-LIST: updateUpdateOrder: @" << id << " is NOT in the update list - NOT ADDING");
        return;
    }

    m_UpdateOrderList.update(point->m_UpdateOrder.pos, tnow);
    HLOGC(qmlog.Debug, log << "UPDATE-LIST: @" << id << " pos=" << point->m_UpdateOrder.pos
            << " updated to time " << FormatTime(point->m_UpdateOrder.time));
}

void CMultiplexer::rollUpdateSockets(const sync::steady_clock::time_point& curtime_minus_syn)
{
    sync::steady_clock::time_point tnow = sync::steady_clock::now();

    vector<CUDTSocket*> sockets_to_update;
    {
        sync::ScopedLock lk (m_SocketsLock);
        if (m_UpdateOrderList.empty())
        {
            return;
        }

        for (;;)
        {
            // Guaranteed at least one element, so top() is valid.
            SocketHolder::sockrep_t point = m_UpdateOrderList.top();
            if (point != m_UpdateOrderList.none() && point->m_UpdateOrder.time < curtime_minus_syn)
            {
                HLOGC(qmlog.Debug, log << "UPDATE-LIST: roll: got @" << point->id() << " due in "
                        << FormatDuration<DUNIT_US>(curtime_minus_syn - point->m_UpdateOrder.time));
                // PASS
            }
            else
            {
                HLOGC(qmlog.Debug, log << "UPDATE-LIST: roll: no more past-time sockets (remain " << m_UpdateOrderList.size() << " future sockets)");
                break;
            }

            CUDT* u = &point->m_pSocket->core();

            if (u->m_State == CUDT::SSS_CONNECTED)
            {
                // Lock the sockets being collected here to prevent unexpected deletion
                // SYMMETRY is ensured by adding them to this container.
                point->m_pSocket->apiAcquire();
                sockets_to_update.push_back(point->m_pSocket);

                // Now reinsert the item with the new time.
                m_UpdateOrderList.update(point->m_UpdateOrder.pos, tnow);

                HLOGC(qmlog.Debug, log << "UPDATE-LIST: reinserted @" << u->id() << " pos=" << point->m_UpdateOrder.pos
                        << " TIME:" << FormatTime(point->m_UpdateOrder.time) << " total "
                        << m_UpdateOrderList.size() << " update ordered sockets");
            }
            else
            {
                HLOGC(qrlog.Debug, log << CUDTUnited::CONID(u->m_SocketID)
                        << " UPDATE-LIST: SOCKET broken, removing from the list.");
                m_UpdateOrderList.pop();
                // the socket must be removed from Hash table first, then RcvUList

                // We should NOT let the m_SocketsLock be locked, and simultaneously
                // we know that the socket is there, so we don't need to pre-check the size.
                setBrokenInternal(u->m_SocketID);
                // Do nothing more. The socket is removed from update list,
                // so just do not reinsert it.
            }
        }
    }

    // Run the update outside the lock of m_SocketsLock. Some underlying
    // activities may need to lock m_GlobControlLock, so we need this fragment
    // to be lock-free. Instead, we have applied busy-lock, which will be also
    // freed here once we are done with the handling.
    for (size_t i = 0; i < sockets_to_update.size(); ++i)
    {
        CUDTSocket* s = sockets_to_update[i];
        s->core().checkTimers();
        s->apiRelease();
    }
}

bool CMultiplexer::noWorkingSockets() const
{
    sync::ScopedLock lk (m_SocketsLock);

    for (socklist_t::const_iterator i = m_Sockets.begin(); i != m_Sockets.end(); ++i)
    {
        if (!i->m_pSocket)
            continue;

        // Only these four states can still exchange datagrams over the
        // channel, or could still start to; every other core state
        // (SSS_INIT, SSS_CLOSING, SSS_CLOSED, SSS_BROKEN, ...) is past
        // that - a socket in it will never carry a packet again.
        switch (i->m_pSocket->core().m_State.load())
        {
        case CUDT::SSS_OPENED:
        case CUDT::SSS_LISTENING:
        case CUDT::SSS_CONNECTING:
        case CUDT::SSS_CONNECTED:
            return false;

        default:
            break;
        }
    }
    return true;
}

bool CMultiplexer::tryCloseIfEmpty()
{
    if (!empty())
    {
        // Virtual transport: dead sockets may stay pinned for the GC
        // (queued connections of a closed listener, a broken socket's
        // linger), but once none can still exchange datagrams the
        // workers must stop - and the caller must join them before its
        // srt_close() returns, or a callback runs on state the owner has
        // freed. Disposal still requires true emptiness (checkRemoveMux).
        if (!m_pChannel || !m_pChannel->isVirtual() || !noWorkingSockets())
            return false;
    }

    // Only set the closing flags because without this the worker loops
    // will report errors, but continue their work. Setting this flag will
    // make the threads exit in perspective, but at least they won't treat
    // the reading failure as IPE. The thread exiting will be still ensured
    // after this call.
    setClosing();

    if (m_pChannel)
        m_pChannel->stop();

    // CONSIDER - but this field is inter-thread with no mutex
    // m_SelfAddr.reset();
    return true;
}

void srt::CMultiplexer::resetAtFork()
{
    // The lock used by the send order list may have been held by a thread
    // that doesn't exist in the forked-off process.
    resetMutex(&m_SocketsLock);
    m_RcvQueue.resetAtFork();
    m_SndQueue.resetAtFork();
}

bool CMultiplexer::reserveDisposal()
{
    if (m_ReservedDisposal != CThread::id())
    {
        // Already reserved
        return false;
    }

    m_ReservedDisposal = sync::this_thread::get_id();
    return true;
}

void CMultiplexer::releaseDisposal()
{
    m_ReservedDisposal = CThread::id();
}

CMultiplexer::~CMultiplexer()
{
    // Reverse order of the assigned.
    stop();
    close();
}

void CMultiplexer::close()
{
    if (m_pChannel)
    {
        SRT_ASSERT(m_RcvQueue.stopped() && m_SndQueue.stopped());
        m_pChannel->close();
        delete m_pChannel;
        m_pChannel = NULL;
    }
}

void srt::CMultiplexer::stop()
{
    m_RcvQueue.stop();
    m_SndQueue.stop();
}

string CMultiplexer::testAllSocketsClear()
{
    std::ostringstream out;
    ScopedLock lk (m_SocketsLock);

    for (sockmap_t::iterator i = m_SocketMap.begin(); i != m_SocketMap.end(); ++i)
    {
        // Do not notify those that are broken or nonexistent
        if (int(i->second->m_State) >= SocketHolder::INIT)
            out << " +" << i->first << "=" << SocketHolder::StateStr(i->second->m_State);
    }

    for (std::map<SRTSOCKET, SRTSOCKET>::iterator i = m_RevPeerMap.begin(); i != m_RevPeerMap.end(); ++i)
        out << " R[" << i->first << "]=" << i->second;

    return out.str();
}

string SocketHolder::StateStr(SocketHolder::State st)
{
    static const char* const state_names [] = {
        "INVALID",
        "BROKEN",
        "INIT",
        "PENDING",
        "ACTIVE"
    };
    int statex = int(st) + 2;
    if (statex < 0 || statex > 5)
        statex = 0;

    return state_names[statex];
}

} // end namespace
