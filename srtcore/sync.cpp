/*
 * SRT - Secure, Reliable, Transport
 * Copyright (c) 2019 Haivision Systems Inc.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 */
#include "platform_sys.h"

#include <iomanip>
#include <stdexcept>
#include <cmath>
#include "sync.h"
#include "srt.h"
#include "hvu_compat.h"
#include "hvu_threadname.h"
#include "logging.h"
#include "logger_fas.h"
#include "common.h"

// HAVE_CXX11 is defined in utilities.h, included with common.h. 
// The following conditional inclusion must go after common.h.
#if HAVE_CXX11 
#include <random>
// This condition is defined in the Linux manpage for rand_r
#elif _POSIX_C_SOURCE >= 1 || _XOPEN_SOURCE || _POSIX_SOURCE
#define SRT_HAVE_RAND_R 1
#else
#define SRT_HAVE_RAND_R 0
#endif

// IMPORTANT NOTE on the thread-safe initialization of static local variables:
// 1. C++11 guarantees thread-safe deadlock-free initialization
// 2. C++03 STANDARD doesn't give such a guarantee, however compilers do:
//   - gcc, clang, Intel: Implemented and turned on by default, unless
//     overridden by -fno-threadsafe-statics; gcc supports it since version 4.0
//     released in 2005
//   - Microsoft Visual Studio: this is supported since VS 2019
//
// Therefore this code relies everywhere on that the static locals are initialized
// safely in the multithreaded environment and pthread_once() is not in use.

using namespace srt::logging;
using namespace std;

namespace srt
{
namespace sync
{

std::string FormatTime(const steady_clock::time_point& timestamp)
{
    using namespace hvu;
    if (is_zero(timestamp))
    {
        // Use special string for 0
        return "00:00:00.000000 [TMTN]";
    }

    // Take seconds first, then fractions separately.
    const uint64_t total_sec = count_seconds(timestamp.time_since_epoch());
    static const int64_t
        NSEC_SEC = 1,
        NSEC_MIN = 60 * NSEC_SEC,
        NSEC_HOUR = 60 * NSEC_MIN,
        NSEC_DAY = 24 * NSEC_HOUR;

    int64_t days, hours, minutes, seconds;
    int64_t runsec = total_sec;
    Tie(days, runsec) = divmod(runsec, NSEC_DAY);
    Tie(hours, runsec) = divmod(runsec, NSEC_HOUR);
    Tie(minutes, runsec) = divmod(runsec, NSEC_MIN);
    seconds = runsec;

    // Fraction is calculated separately because its precision depends
    // on the implementation. In theory it can be skipped if 0; in practice
    // there's less than 1% of probability for it to happen.
    const steady_clock::time_point frac = timestamp - seconds_from(total_sec);
    const uint64_t seconds_frac = frac.time_since_epoch().count();
    ofmt_bufs out;
    if (days) // Don't print 0 days
        out << days << OFMT_SV("D+");

    fmtc d02 = fmtc().dec().fillzero().width(2), // For hour/min/sec
         dec0 = fmtc().dec().fillzero().width(clockSubsecondPrecision()); // us

    out << fmt(hours, d02) << OFMT_SV(":")
        << fmt(minutes, d02) << OFMT_SV(":")
        << fmt(seconds, d02) << OFMT_SV(".")
        << fmt(seconds_frac, dec0)
        << OFMT_SV(" [TMTN]");
    return out.str();
}

string FormatDurationValue(double value, const char* unit, bool plus)
{
    using namespace hvu;

    fmtc fixed_maybe_plus = plus ?
        fmtc().fixed().showpos() :
        fmtc().fixed();
    return ofcat(fmt(value, fixed_maybe_plus), unit);
}

SysClockReference::SysClockReference()
{
    timeval tv;
    gettimeofday(&tv, NULL);
    wall_us   = static_cast<int64_t>(tv.tv_sec) * 1000000 + tv.tv_usec;
    steady_us = count_microseconds(steady_clock::now().time_since_epoch());
}

namespace
{
    // Map a steady clock timestamp into the wall clock domain (microseconds
    // since the Unix epoch) using a single, microsecond-precision clock
    // reference sampled at one instant. The previous implementation combined
    // whole-second wall time (::time) with sub-second steady time, whose
    // sub-second phases are unrelated; near a second boundary this made the
    // very same timestamp render with a +/-1 second difference between calls
    // (see issue #3225).
    int64_t ToSysTimeMicroseconds(const steady_clock::time_point& timestamp, const SysClockReference& rf)
    {
        return rf.wall_us + (count_microseconds(timestamp.time_since_epoch()) - rf.steady_us);
    }

    // Format a wall clock time (microseconds since the Unix epoch) as
    // HH:MM:SS.us [SYST].
    std::string FormatSysTimeMicroseconds(int64_t wall_us)
    {
        using namespace hvu;

        const time_t  tt        = static_cast<time_t>(wall_us / 1000000);
        const int64_t subsec_us = wall_us % 1000000;

        struct tm tm = sys_localtime(tt); // in seconds

        //* REPLACE WITH fmt {
        char      tmp_buf[512];
        size_t tmp_size = strftime(tmp_buf, 512, "%X.", &tm);
        // Mind the theoretically possible error case
        if (!tmp_size)
            return "<TIME FORMAT ERROR>";
        // } */

        ofmt_bufs out;
        out << fmt_rawstr(tmp_buf, tmp_size) // XXX Consider using  fmt(tm, "%X")
            << fmt(subsec_us, fmtc().fillzero().width(6))
            << OFMT_SV(" [TSYS]");
        return out.str();
    }

}

std::string FormatTimeSysInternal(const steady_clock::time_point& timestamp, const SysClockReference& rf)
{
    return FormatSysTimeMicroseconds(ToSysTimeMicroseconds(timestamp, rf));
}

std::string FormatTimeSys(const steady_clock::time_point& timestamp)
{
    // A single clock reference, sampled once on first use. Using a fixed
    // reference (rather than re-sampling on every call) guarantees that the
    // same steady timestamp always renders to exactly the same wall-clock
    // string. Re-sampling would reintroduce jitter: gettimeofday() and
    // steady_clock::now() are read non-atomically, so their offset wobbles by
    // ~1us between calls, which is enough to flip the last printed digit (and,
    // in the old code, a whole second near a boundary - see issue #3225).
    static const SysClockReference s_sys_clock_ref;
    return FormatTimeSysInternal(timestamp, s_sys_clock_ref);
}


std::string FormatDurationAuto(const steady_clock::duration& dur, bool plus)
{
    int64_t value = abs(count_microseconds(dur));

    if (value < 1000)
        return FormatDuration<DUNIT_US>(dur, plus);

    if (value < 1000000)
        return FormatDuration<DUNIT_MS>(dur, plus);

    return FormatDuration<DUNIT_S>(dur, plus);
}


#ifdef SRT_ENABLE_STDCXX_SYNC
bool StartThread(CThread& th, ThreadFunc&& f, void* args, const string& name)
#else
bool StartThread(CThread& th, void* (*f) (void*), void* args, const string& name)
#endif
{
    hvu::ThreadName tn(name);
    try
    {
#if HAVE_FULL_CXX11 || defined(SRT_ENABLE_STDCXX_SYNC)
        th = CThread(f, args);
#else
        // No move semantics in C++03, therefore using a dedicated function
        th.create_thread(f, args);
#endif
    }
#if HVU_ENABLE_HEAVY_LOGGING
    catch (const CThreadException& e)
#else
    catch (const CThreadException&)
#endif
    {
        HLOGC(inlog.Debug, log << name << ": failed to start thread. " << e.what());
        return false;
    }
    return true;
}

////////////////////////////////////////////////////////////////////////////////
//
// CEvent class
//
////////////////////////////////////////////////////////////////////////////////

CEvent::CEvent()
{}

CEvent::~CEvent() {}

bool CEvent::lock_wait_until(const TimePoint<steady_clock>& tp)
{
    UniqueLock lock(m_lock);
    return m_cond.wait_until(lock, tp);
}

void CEvent::notify_one()
{
    return m_cond.notify_one();
}

void CEvent::notify_all()
{
    return m_cond.notify_all();
}

bool CEvent::lock_wait_for(const steady_clock::duration& rel_time)
{
    UniqueLock lock(m_lock);
    return m_cond.wait_for(lock, rel_time);
}

bool CEvent::wait_for(UniqueLock& lock, const steady_clock::duration& rel_time)
{
    return m_cond.wait_for(lock, rel_time);
}

bool CEvent::wait_until(UniqueLock& lock, const TimePoint<steady_clock>& tp)
{
    return m_cond.wait_until(lock, tp);
}

void CEvent::lock_wait()
{
    UniqueLock lock(m_lock);
    return wait(lock);
}

void CEvent::wait(UniqueLock& lock)
{
    return m_cond.wait(lock);
}


CEvent g_Sync;

void CGlobEvent::triggerEvent()
{
    return g_Sync.notify_one();
}

bool CGlobEvent::waitForEvent()
{
    return g_Sync.lock_wait_for(milliseconds_from(10));
}

void CGlobEvent::resetAtFork()
{
    resetMutex(&g_Sync.mutex());
    resetCond(g_Sync.cond());
}

////////////////////////////////////////////////////////////////////////////////
//
// Random
//
////////////////////////////////////////////////////////////////////////////////

#if HAVE_CXX11
int genRandomInt(int minval, int maxval)
{
    // Random state need not be shared between threads, so a better thread safety
    // is ensured with thread_local.
    thread_local std::random_device s_RandomDevice;
    thread_local std::mt19937 s_GenMT19937(s_RandomDevice());
    uniform_int_distribution<> dis(minval, maxval);
    return dis(s_GenMT19937);
}

#else

// The use of rand/srand is racy if the user app is also using it. Therefore we
// prefer rand_r(), but it's not 100% portable.
// XXX erand48 may be considered in case of C++03 with unsupported rand_r.
#if SRT_HAVE_RAND_R
static int randWithSeed()
{
    static unsigned int s_uRandSeed = sync::steady_clock::now().time_since_epoch().count();
    return rand_r(&s_uRandSeed);
}
#else

// Wrapper because srand() can't be used in the initialization expression.
static inline unsigned int srandWrapper(unsigned int seed)
{
    srand(seed);
    return seed;
}
static int randWithSeed()
{
    static unsigned int s_copyseed = srandWrapper(sync::steady_clock::now().time_since_epoch().count());
    (void)s_copyseed; // fake it is used
    return rand();
}
#endif // rand_r or rand

int genRandomInt(int minVal, int maxVal)
{
    // This uses mutex protection with Meyer's singleton; thread-local storage
    // could be better, but requires a complicated solution using
    // pthread_getspecific(3P) and it's not possible with rand().
    // The generator is not used often (Initial Socket ID, Initial sequence
    // number, FileCC), so sharing a single seed among threads should not
    // impact the performance.
    static sync::Mutex s_mtxRandomDevice;
    sync::ScopedLock lck(s_mtxRandomDevice);

    int randval = randWithSeed();
    double rand_0_1 = double(randval) / (RAND_MAX); // range [0.0, 1.0].
    const int64_t stretch = int64_t(maxVal) - minVal;

    // Stretch fixed by 0.5 because it happens that calculations
    // cause the very maximum value to be never achieved. This ensures
    // that values like 0.999964 will be seen as == maxVal.
    return minVal + ( (stretch + 0.5) * rand_0_1);
}
#endif

////////////////////////////////////////////////////////////////////////////////
//
// Shared Mutex 
//
////////////////////////////////////////////////////////////////////////////////

#if defined(SRT_ENABLE_STDCXX_SHARED_MUTEX)

// Imp not required - SharedMutex is aliased to C++17 std::shared_mutex

#else

SharedMutex::SharedMutex()
    : m_LockWriteCond()
    , m_LockReadCond()
    , m_Mutex()
    , m_iCountRead(0)
    , m_bWriterLocked(false)
{
    setupCond(m_LockReadCond, "SharedMutex::m_pLockReadCond");
    setupCond(m_LockWriteCond, "SharedMutex::m_pLockWriteCond");
    setupMutex(m_Mutex, "SharedMutex::m_pMutex");
}

SharedMutex::~SharedMutex()
{
    releaseMutex(m_Mutex);
    releaseCond(m_LockWriteCond);
    releaseCond(m_LockReadCond);
}

void SharedMutex::lock()
{
    UniqueLock l1(m_Mutex);
    while (m_bWriterLocked)
        m_LockWriteCond.wait(l1);

    m_bWriterLocked = true;
    
    while (m_iCountRead)
        m_LockReadCond.wait(l1);
#ifdef SRT_ENABLE_THREAD_DEBUG
    SRT_ASSERT(m_ExclusiveOwner == CThread::id());
    m_ExclusiveOwner = this_thread::get_id();
#endif
}

bool SharedMutex::try_lock()
{
    UniqueLock l1(m_Mutex);
    if (m_bWriterLocked || m_iCountRead > 0)
        return false;
    
    m_bWriterLocked = true;
#ifdef SRT_ENABLE_THREAD_DEBUG
    SRT_ASSERT(m_ExclusiveOwner == CThread::id());
    m_ExclusiveOwner = this_thread::get_id();
#endif
    return true;
}

void SharedMutex::unlock()
{
    ScopedLock lk(m_Mutex);
    m_bWriterLocked = false;
#ifdef SRT_ENABLE_THREAD_DEBUG
    SRT_ASSERT(m_ExclusiveOwner == this_thread::get_id());
    m_ExclusiveOwner = CThread::id();
#endif

    m_LockWriteCond.notify_all();
}

void SharedMutex::lock_shared()
{
    UniqueLock lk(m_Mutex);
    while (m_bWriterLocked)
        m_LockWriteCond.wait(lk);

    m_iCountRead++;
#ifdef SRT_ENABLE_THREAD_DEBUG
    SRT_ASSERT(m_ExclusiveOwner == CThread::id());
    m_SharedOwners.insert(this_thread::get_id());
    m_ExclusiveOwner = CThread::id();
#endif
}

bool SharedMutex::try_lock_shared()
{
    UniqueLock lk(m_Mutex);
    if (m_bWriterLocked)
        return false;

    m_iCountRead++;
#ifdef SRT_ENABLE_THREAD_DEBUG
    m_SharedOwners.insert(this_thread::get_id());
    m_ExclusiveOwner = CThread::id();
#endif
    return true;
}

void SharedMutex::unlock_shared()
{
    ScopedLock lk(m_Mutex);

    m_iCountRead--;

    SRT_ASSERT(m_iCountRead >= 0);
    if (m_iCountRead < 0)
        m_iCountRead = 0;

#ifdef SRT_ENABLE_THREAD_DEBUG
    CThread::id me = this_thread::get_id();

    // DO NOT. This is debug-only, while this may happen
    // if you have made a shared lock multiple times in
    // a single thread. While this should not happen in the
    // application, tests may rely on this possibility, so
    // making an assert here is an overkill. A warning might
    // be in order, but there's no mechanism for that.
    // SRT_ASSERT(m_SharedOwners.count(me));
    m_SharedOwners.erase(me);
#endif
    if (m_bWriterLocked && m_iCountRead == 0)
        m_LockReadCond.notify_one();
    
}

int SharedMutex::getReaderCount() const
{
    ScopedLock lk(m_Mutex);
    return m_iCountRead;
}
#endif // C++17 for shared_mutex

#if SRT_ENABLE_THREAD_DEBUG
void Condition::assert_no_orphan_waiters(CThread::id)
{
        if (!sanitize())
            return;
    // First, check if the list of notifiers is empty.
    int i;
    for (i = 0; i < SRT_SYNC_THREAD_DEBUG_MAX; ++i)
    {
        // We expect empty id, which is only checking. For Notifiers
        // this shouldn't be a problem - register/unregister is at the
        // start and end of the thread.
        if (m_notifymap[i].load() != CThread::id())
        {
            break;
        }
    }
    if (i != SRT_SYNC_THREAD_DEBUG_MAX)
    {
        // We still have other notifiers, no need to check.
        return;
    }

    // We have no notifiers, so make sure we also have no waiters.
    for (i = 0; i < SRT_SYNC_THREAD_DEBUG_MAX; ++i)
    {
        // We expect empty id, which is only checking. For Notifiers
        // this shouldn't be a problem - register/unregister is at the
        // start and end of the thread.
        if (m_waitmap[i].load() != CThread::id())
        {
            break;
        }
    }
    SRT_ASSERT(i == SRT_SYNC_THREAD_DEBUG_MAX);
}

void Condition::assert_have_notifiers(CThread::id)
{
        if (!sanitize())
            return;
    // First, check if the list of notifiers is empty.
    int i;
    for (i = 0; i < SRT_SYNC_THREAD_DEBUG_MAX; ++i)
    {
        // We expect empty id, which is only checking. For Notifiers
        // this shouldn't be a problem - register/unregister is at the
        // start and end of the thread.
        if (m_notifymap[i].load() != CThread::id())
        {
            break;
        }
    }
    // Not end, if there is at least one notifier
    SRT_ASSERT(i != SRT_SYNC_THREAD_DEBUG_MAX);
}

void Condition::assert_thisthread_not_waiting()
{
        if (!sanitize())
            return;
    CThread::id id = this_thread::get_id();
    int i;
    for (i = 0; i < SRT_SYNC_THREAD_DEBUG_MAX; ++i)
    {
        if (m_waitmap[i].load() == id)
        {
            break; // found this_thread 
        }
    }
    // Equal if none is found
    SRT_ASSERT(i == SRT_SYNC_THREAD_DEBUG_MAX);
}
#endif



//
//  Thread local error accessors.
//

#if HAVE_FULL_CXX11

// NOTE: This version is used always with C++11, even if you require POSIX
// version of the sync module. OTOH if you don't use C++11, then POSIX
// version is your only option anyway.

static CUDTException& AccessThreadLocalObject()
{
    static thread_local CUDTException thread_local_error;
    return thread_local_error;
}

const CUDTException& GetThreadLocalError() { return AccessThreadLocalObject(); }
void SetThreadLocalError(const CUDTException& e) { AccessThreadLocalObject() = e; }
void ClearThreadLocalError() { AccessThreadLocalObject().clear(); }

#else

// Shouldn't be an issue, but just in case
#ifdef ENABLE_STDCXX_SYNC
#error With no C++11 available, ENABLE_STDCXX_SYNC shall not be defined
#endif

// Elaborate version if compiling in C++98 mode. Instead
// of thread_local we use CThreadLocal class that uses
// pthread_getspecific to access the thread-local object.

// IMPORTANT!!! The instance of this class is only allowed to be declared
// as global (including local static).
template<class TargetObject>
class CThreadLocal
{
public:
    CThreadLocal()
    {
        // TODO: Would be nice to make sure that this is done
        // before anything has started.
        pthread_key_create(&m_ThreadSpecKey, FwdDelete);
    }

    ~CThreadLocal()
    {
        // This would be done anyway, but we speed things up here
        // and prevent this action from happening too late.
        void* po = pthread_getspecific(m_ThreadSpecKey);
        if (po)
            FwdDelete(po);
        pthread_setspecific(m_ThreadSpecKey, NULL);
        pthread_key_delete(m_ThreadSpecKey);
    }

    TargetObject* get()
    {
        void* po = pthread_getspecific(m_ThreadSpecKey);
        if (!po)
        {
            // DO NOT throw exception here, while the key is allowed
            // to be NULL. A fallback for NULL object will be organized.
            po = new(std::nothrow) TargetObject();
            pthread_setspecific(m_ThreadSpecKey, po);
        }
        return (TargetObject*)po;
    }

    void operator=(const TargetObject& source)
    {
        TargetObject* target = get();
        if (target)
            *target = source;
    }

    static void FwdDelete(void* e)
    {
        delete (TargetObject*)e;
    }

private:
    pthread_key_t m_ThreadSpecKey;
};

static CThreadLocal<CUDTException>& AccessThreadLocalObject()
{
    // NOTE: C++98 doesn't guarantee safe initialization of the static local
    // objects, but compilers do, at least those released after 2005 year,
    // regardless what standard is set for compiling.
    static CThreadLocal<CUDTException> thread_local_error;
    return thread_local_error;
}

const CUDTException& GetThreadLocalError()
{
    // In the posix version we allocate the objects dynamically, hence
    // there exists a theoretical possibility for that to fail. The fallback
    // for that case is to return the memory allocation error always.
    static CUDTException resident_alloc_error (MJ_SYSTEMRES, MN_MEMORY);
    CUDTException* curx = AccessThreadLocalObject().get();
    if (!curx)
        return resident_alloc_error;
    return *curx;
}

void SetThreadLocalError(const CUDTException& e)
{
    // NOTE: CThreadLocal::operator= will resolve the problem
    // of the error being NULL.
    AccessThreadLocalObject() = e;
}

void ClearThreadLocalError()
{
    CUDTException* curx = AccessThreadLocalObject().get();
    if (curx)
        curx->clear(); // ignore otherwise
}

#endif

}  // END namespace sync
}  // END namespace srt
