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
Copyright (c) 2001 - 2010, The Board of Trustees of the University of Illinois.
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
    Yunhong Gu, last updated 09/28/2010
modified by
    Haivision Systems Inc.
*****************************************************************************/

#ifndef INC_SRT_API_H
#define INC_SRT_API_H

#include <map>
#include <vector>
#include <string>
#include "netinet_any.h"
#include "packet.h"
#include "queue.h"
#include "cache.h"
#include "epoll.h"
#include "handshake.h"
#include "core.h"
#if SRT_ENABLE_BONDING
#include "group.h"
#endif

// Please refer to structure and locking information provided in the
// docs/dev/low-level-info.md document.

namespace srt
{

class CUDT;

/// @brief Class CUDTSocket is a control layer on top of the CUDT core functionality layer.
/// CUDTSocket owns CUDT.
class CUDTSocket
{
public:
    CUDTSocket()
        : m_Status(SRTS_INIT)
        , m_ListenSocket(SRT_SOCKID_CONNREQ)
#if SRT_ENABLE_BONDING
        , m_GroupMemberData()
        , m_GroupOf()
#endif
        , m_iISN(0)
        , m_UDT(this)
        , m_AcceptCond()
        , m_AcceptLock()
        , m_uiBackLog(0)
        , m_iMuxID(-1)
    {
        construct();
    }

    CUDTSocket(const CUDTSocket& ancestor)
        : m_Status(SRTS_INIT)
        , m_ListenSocket(SRT_SOCKID_CONNREQ)
#if SRT_ENABLE_BONDING
        , m_GroupMemberData()
        , m_GroupOf()
#endif
        , m_iISN(0)
        , m_UDT(this, ancestor.m_UDT)
        , m_AcceptCond()
        , m_AcceptLock()
        , m_uiBackLog(0)
        , m_iMuxID(-1)
    {
        construct();
    }

    ~CUDTSocket();
    void resetAtFork();

    void construct();

private:
    sync::atomic<int> m_iBusy;
public:
    int apiAcquire();
    int apiRelease();

    int isStillBusy() const
    {
        return m_iBusy;
    }


    // Controversial whether it should stand. This lock is mainly
    // for API things connected to this socket, while status is also
    // set as atomic to allow multi-thread access.
    // SRT_TSA_GUARDED_BY(m_ControlLock)
    sync::atomic<SRT_SOCKSTATUS> m_Status; //< current socket state

    /// Time when the socket is closed.
    /// When the socket is closed, it is not removed immediately from the list
    /// of sockets in order to prevent other methods from accessing invalid address.
    /// A timer is started and the socket will be removed after approximately
    /// 1 second (see CUDTUnited::checkBrokenSockets()).
    //sync::steady_clock::time_point m_tsClosureTimeStamp;
    sync::AtomicClock<sync::steady_clock> m_tsClosureTimeStamp;

    sockaddr_any m_SelfAddr; //< local address of the socket

    SRTSOCKET m_ListenSocket; //< ID of the listener socket; 0 means this is an independent socket

#if SRT_ENABLE_BONDING
    sync::atomic<CUDTGroup::SocketData*> m_GroupMemberData; //< Pointer to group member data, or NULL if not a group member
    CUDTGroup* m_GroupOf;         //< Group this socket is a member of, or NULL if it isn't
#endif

    int32_t m_iISN; //< initial sequence number, used to tell different connection from same IP:port

private:
    CUDT m_UDT; //< internal SRT socket logic

public:
    // This needs to remove all packets from the buffers.
    // This is necessary to cut ties to the borrowed buffer units
    // from the multiplexer.
    void clearBuffers()
    {
        m_UDT.clearBuffers();
    }

    SRTSOCKET id() const { return m_UDT.id(); }

    std::map<SRTSOCKET, sockaddr_any> m_QueuedSockets; //< set of connections waiting for accept()

    sync::Condition m_AcceptCond; //< used to block "accept" call
    // SRT_TSA_ORDER(cannot verify): SRT_TSA_LOCK_ORDERS_AFTER(CUDTUnited::m_GlobControlLock)
    // reason: CUDTUnited is incomplete here; checked by the reverse annotation on CUDTUnited::m_GlobControlLock.
    sync::Mutex     m_AcceptLock; //< mutex associated to m_AcceptCond

    unsigned int m_uiBackLog; //< maximum number of connections in queue

    // NOTE: Can't apply TSA attribute here because it is dependent
    // on definitions not available at the moment.
    // [[using locked_shared(CUDT::uglobal().m_GlobControlLock)]]
    SRT_EPOLL_T getListenerEvents();

    // XXX A refactoring might be needed here.

    // There are no reasons found why the socket can't contain a list iterator to a
    // multiplexer INSTEAD of m_iMuxID. There's no danger in this solution because
    // the multiplexer is never deleted until there's at least one socket using it.
    //
    // The multiplexer may even physically be contained in the CUDTUnited object,
    // just track the multiple users of it (the listener and the accepted sockets).
    // When deleting, you simply "unsubscribe" yourself from the multiplexer, which
    // will unref it and remove the list element by the iterator kept by the
    // socket.
    int m_iMuxID; //< multiplexer ID

    // Taken by bind/connect/listen before m_GlobControlLock (through updateMux).
    // SRT_TSA_ORDER(cannot verify): SRT_TSA_LOCK_ORDERS_BEFORE(CUDTUnited::m_GlobControlLock)
    // reason: CUDTUnited is incomplete here; checked by the reverse annotation on CUDTUnited::m_GlobControlLock.
    SRT_TSA_LOCK_ORDERS_BEFORE(CUDT::m_ConnectionLock)
    sync::Mutex m_ControlLock; //< lock this socket exclusively for control APIs: bind/listen/connect

    CUDT&       core() { return m_UDT; }
    const CUDT& core() const { return m_UDT; }

    static int64_t getPeerSpec(SRTSOCKET id, int32_t isn) { return (int64_t(int32_t(id)) << 30) + isn; }
    int64_t        getPeerSpec() { return getPeerSpec(core().m_PeerID, m_iISN); }

    SRT_SOCKSTATUS getStatus();

    /// This function shall be called always wherever
    /// you'd like to call cudtsocket->m_pUDT->close(),
    /// from within the GC thread only (that is, only when
    /// the socket should be no longer visible in the
    /// connection, including for sending remaining data).
    void breakSocket_LOCKED(int reason);

    /// This makes the socket no longer capable of performing any transmission
    /// operation, but continues to be responsive in the connection in order
    /// to finish sending the data that were scheduled for sending so far.
    void setClosed();

    // This is necessary to be called from the group before the group clears
    // the connection with the socket. As for managed groups (and there are
    // currently no other group types), a socket disconnected from the group
    // is no longer usable.
    void setClosing()
    {
        core().m_State = CUDT::SSS_CLOSING;

        // Wake up a thread possibly blocked in a blocking-mode srt_connect()
        // call so that it doesn't keep holding m_ControlLock/m_ConnectionLock
        // until the connection timeout elapses.
        core().notifyBlockingConnect();
    }

    bool closeInternal(int reason) ATR_NOEXCEPT;

    void setBreaking()
    {
        core().m_State = CUDT::SSS_BREAKING;
        core().notifyBlockingConnect();
    }

    /// This does the same as setClosed, plus sets the m_bBroken to true.
    /// Such a socket can still be read from so that remaining data from
    /// the receiver buffer can be read, but no longer sends anything.
    void setBrokenClosed();
    void removeFromGroup(bool broken);

    void breakNonAcceptedSockets();

    // Instrumentally used by select() and also required for non-blocking
    // mode check in groups
    bool readReady() const;
    bool writeReady() const;
    bool broken() const;


private:
    CUDTSocket& operator=(const CUDTSocket&);
};

////////////////////////////////////////////////////////////////////////////////

class CUDTUnited
{
    friend class CUDT;
    friend class CUDTGroup;
    friend class CRcvQueue;
    friend class CRcvBuffer;
    friend class CCryptoControl;
    friend class TestMockCUDT;
    friend struct TestGroupIdentity;

public:
    CUDTUnited();
    ~CUDTUnited();

    // Public constants
    static const int32_t MAX_SOCKET_VAL = SRTGROUP_MASK - 1; // maximum value for a regular socket
    static const int MAX_CLOSE_RECORD_TTL = 10;
    static const size_t MAX_CLOSE_RECORD_SIZE = 10;

public:
    static std::string CONID(SRTSOCKET sock);

    /// initialize the UDT library.
    /// @return 0 if success, otherwise -1 is returned.
    SRTRUNSTATUS startup();

    /// release the UDT library.
    /// @return 0 if success, otherwise -1 is returned.
    SRTSTATUS cleanup();

    SRT_TSA_DISABLED
    int cleanupAtFork();

    /// Create a new UDT socket.
    /// @param [out] pps Variable (optional) to which the new socket will be written, if succeeded
    /// @return The new UDT socket ID, or INVALID_SOCK.
    SRTSOCKET newSocket(CUDTSocket** pps = NULL, bool managed = false);

    enum SwipeSocketTerm { SWIPE_NOW = 0, SWIPE_LATER = 1 };
   /// Removes the socket from the global socket container
   /// and place it in the socket trashcan. The socket should
   /// remain there until all still pending activities are
   /// finished and there are no more users of this socket.
   /// Note that the swiped socket is no longer dispatchable
   /// by id.
   /// @param id socket ID to swipe.
   /// @param s pointer to the socket to swipe.
   /// @param action only add to closed list or remove completely
   SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
   void swipeSocket_LOCKED(SRTSOCKET id, CUDTSocket* s, SwipeSocketTerm);

    /// Create (listener-side) a new socket associated with the incoming connection request.
    /// @param [in] listen the listening socket ID.
    /// @param [in] peer peer address.
    /// @param [in,out] hs handshake information from peer side (in), negotiated value (out);
    /// @param [out] w_error error code in case of failure.
    /// @param [out] w_acpu reference to the existing associated socket if already exists.
    /// @return  1: if the new connection was successfully created (accepted), @a w_acpu is NULL;
    ///          0: the connection already exists (reference to the corresponding socket is returned in @a w_acpu).
    ///         -1: The connection processing failed due to memory alloation error, exceeding listener's backlog,
    ///             any error propagated from CUDT::open and CUDT::acceptAndRespond.
    int newConnection(const SRTSOCKET     listen,
                      const sockaddr_any& peer,
                      const CPacket&      hspkt,
                      CHandShake&         w_hs,
                      int&                w_error,
                      CUDT*&              w_acpu);

#if SRT_ENABLE_BONDING
    SRT_TSA_NEEDS_LOCKED_SHARED(m_GlobControlLock)
    int checkQueuedSocketsEvents(const std::map<SRTSOCKET, sockaddr_any>& sockets);

    SRT_TSA_NEEDS_LOCKED_SHARED(m_GlobControlLock)
    void removePendingForGroup(const CUDTGroup* g, const std::vector<SRTSOCKET>& listeners, SRTSOCKET this_socket);
#endif

    SRTSTATUS installAcceptHook(const SRTSOCKET lsn, srt_listen_callback_fn* hook, void* opaq);
    SRTSTATUS installConnectHook(const SRTSOCKET lsn, srt_connect_callback_fn* hook, void* opaq);

    /// Check the status of the UDT socket.
    /// @param [in] u the UDT socket ID.
    /// @return UDT socket status, or NONEXIST if not found.
    SRT_SOCKSTATUS getStatus(const SRTSOCKET u);

    // socket APIs

    SRTSTATUS bind(CUDTSocket* u, const sockaddr_any& name);
    SRTSTATUS bind(CUDTSocket* u, SYSSOCKET udpsock);
    // Hidden visibility: the conclusion_first flag is the internal-only
    // configuration path (see CUDT::bind_virtual) and must not become
    // reachable through the shared library's dynamic symbol table.
    SRT_INTERNAL SRTSTATUS bind_virtual(CUDTSocket* s, const sockaddr_any& name,
                                        const SRT_VirtualTransportConfig* vtcfg, bool conclusion_first);
    SRTSTATUS listen(const SRTSOCKET u, int backlog);
    SRTSOCKET accept(const SRTSOCKET listen, sockaddr* addr, int* addrlen);
    SRTSOCKET accept_bond(const SRTSOCKET listeners[], int lsize, int64_t msTimeOut);
    SRTSOCKET connect(SRTSOCKET u, const sockaddr* srcname, const sockaddr* tarname, int tarlen);
    SRTSOCKET connect(const SRTSOCKET u, const sockaddr* name, int namelen, int32_t forced_isn);
    void      connectIn(CUDTSocket* s, const sockaddr_any& target, int32_t forced_isn);
#if SRT_ENABLE_BONDING
    SRTSOCKET groupConnect(CUDTGroup* g, SRT_SOCKGROUPCONFIG targets[], int arraysize);
    SRTSOCKET singleMemberConnect(CUDTGroup* g, SRT_SOCKGROUPCONFIG* target);
#endif
    SRTSTATUS  close(const SRTSOCKET u, int reason);
    SRTSTATUS  close(CUDTSocket* s, int reason);
    void getpeername(const SRTSOCKET u, sockaddr* name, int* namelen);
    void getsockname(const SRTSOCKET u, sockaddr* name, int* namelen);
    void getsockdevname(const SRTSOCKET u, char* name, size_t* namelen);
    int  select(std::set<SRTSOCKET>* readfds, std::set<SRTSOCKET>* writefds, std::set<SRTSOCKET>* exceptfds, const timeval* timeout);
    int  selectEx(const std::vector<SRTSOCKET>& fds,
                  std::vector<SRTSOCKET>*       readfds,
                  std::vector<SRTSOCKET>*       writefds,
                  std::vector<SRTSOCKET>*       exceptfds,
                  int64_t                       msTimeOut);
    int  epoll_create();
    void epoll_clear_usocks(int eid);
    void epoll_add_usock(const int eid, const SRTSOCKET u, const int* events = NULL);

    // Uncertain. This function requires that `s` not get deleted while calling,
    // but containers need not be locked, if this can be ensured by other means.
    //SRT_TSA_NEEDS_LOCKED_SHARED(m_GlobControlLock)
    void epoll_add_usock_INTERNAL(const int eid, CUDTSocket* s, const int* events);
    void epoll_add_ssock(const int eid, const SYSSOCKET s, const int* events = NULL);
    void epoll_remove_usock(const int eid, const SRTSOCKET u);
    template <class EntityType>
    void epoll_remove_entity(const int eid, EntityType* ent);
    void epoll_remove_socket_INTERNAL(const int eid, CUDTSocket* ent);
#if SRT_ENABLE_BONDING
    void epoll_remove_group_INTERNAL(const int eid, CUDTGroup* ent);
#endif
    void epoll_remove_ssock(const int eid, const SYSSOCKET s);
    void epoll_update_ssock(const int eid, const SYSSOCKET s, const int* events = NULL);
    int epoll_uwait(const int eid, SRT_EPOLL_EVENT* fdsSet, int fdsSize, int64_t msTimeOut);
    int32_t epoll_set(const int eid, int32_t flags);
    void epoll_release(const int eid);

#if SRT_ENABLE_BONDING
    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    CUDTGroup& addGroup(SRTSOCKET id, SRT_GROUP_TYPE type)
    {
        // This only ensures that the element exists.
        // If the element was newly added, it will be NULL.
        CUDTGroup*& g = m_Groups[id];
        if (!g)
        {
            // This is a reference to the cell, so it will
            // rewrite it into the map.
            g = new CUDTGroup(type);
        }

        // Now we are sure that g is not NULL,
        // and persistence of this object is in the map.
        // The reference to the object can be safely returned here.
        return *g;
    }

    // This is an internal function; 'type' should be pre-checked if it has a correct value.
    // This doesn't have argument of GroupType due to cross-interface conflicts.
    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    CUDTGroup& newGroup(const int type);

    SRT_TSA_NEEDS_NONLOCKED(m_GlobControlLock)
    void deleteGroup(CUDTGroup* g);

    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    void deleteGroup_LOCKED(CUDTGroup* g);

    SRT_ATR_NODISCARD
    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    CUDTGroup* findPeerGroup_LOCKED(SRTSOCKET peergroup, uint64_t peer_instance)
    {
        // Group IDs are unique only within one application, hence a group
        // is identified by its ID and the instance ID of the application.
        // Instance ID 0 means a peer that doesn't send it (older version).
        for (groups_t::iterator i = m_Groups.begin(); i != m_Groups.end(); ++i)
        {
            if (i->second->peerid() == peergroup && i->second->peerInstanceID() == peer_instance)
                return i->second;
        }
        return NULL;
    }
#endif

    /// Returns the ID of this application instance, sent to the peer in
    /// the handshake to distinguish groups from different applications.
    uint64_t instanceID() const { return m_uInstanceID; }

    CEPoll& epoll_ref() { return m_EPoll; }

    std::string testSocketsClear();

    // Debug/development support
    std::vector<SRTSOCKET> getSockets()
    {
        sync::SharedLock locked(m_GlobControlLock);

        std::vector<SRTSOCKET> output;
        for (sockets_t::iterator i = m_Sockets.begin(); i != m_Sockets.end(); ++i)
            output.push_back(i->first);

        return output;
    }

    std::vector<SRTSOCKET> getClosedSockets()
    {
        sync::SharedLock locked(m_GlobControlLock);

        std::vector<SRTSOCKET> output;
        for (sockets_t::iterator i = m_ClosedSockets.begin(); i != m_ClosedSockets.end(); ++i)
            output.push_back(i->first);

        return output;
    }

private:
    /// Generates a new socket ID. This function starts from a randomly
    /// generated value (at initialization time) and goes backward with
    /// with next calls. The possible values come from the range without
    /// the SRTGROUP_MASK bit, and the group bit is set when the ID is
    /// generated for groups. It is also internally checked if the
    /// newly generated ID isn't already used by an existing socket or group.
    ///
    /// Socket ID value range.
    /// - [0]: reserved for handshake procedure. If the destination Socket ID is 0
    ///   (destination Socket ID unknown) the packet will be sent to the listening socket
    ///   or to a socket that is in the rendezvous connection phase.
    /// - [1; 2 ^ 30): single socket ID range.
    /// - (2 ^ 30; 2 ^ 31): group socket ID range. Effectively any positive number
    ///   from [1; 2 ^ 30) with bit 30 set to 1. Bit 31 is zero.
    /// The most significant bit 31 (sign bit) is left unused so that checking for a value <= 0 identifies an invalid
    /// socket ID.
    ///
    /// @param group The socket id should be for socket group.
    /// @return The new socket ID.
    /// @throw CUDTException if after rolling over all possible ID values nothing can be returned
    SRT_TSA_NEEDS_NONLOCKED(m_GlobControlLock)
    SRTSOCKET generateSocketID(bool group = false);

    /// Same as generateSocketID(), but requires m_GlobControlLock to be
    /// already locked (shared or exclusive) by the caller. Note that
    /// m_GlobControlLock must be always locked before m_IDLock.
    SRT_TSA_NEEDS_LOCKED_SHARED(m_GlobControlLock)
    SRTSOCKET generateSocketID_LOCKED(bool group);

public:
    typedef std::map<SRTSOCKET, CUDTSocket*> sockets_t; // stores all the socket structures
private:
    SRT_TSA_GUARDED_BY(m_GlobControlLock)
    sockets_t m_Sockets;

#if SRT_ENABLE_BONDING
    typedef std::map<SRTSOCKET, CUDTGroup*> groups_t;
    SRT_TSA_GUARDED_BY(m_GlobControlLock)
    groups_t m_Groups;
#endif

    // Lock order around m_GlobControlLock (the annotations are authoritative;
    // docs/dev/low-level-info.md mirrors them):
    //
    //   CUDTSocket::m_ControlLock -> CUDT::m_ConnectionLock -> m_GlobControlLock
    //   CUDT::m_RcvTsbPdStartupLock -> m_GlobControlLock
    //
    //   m_GlobControlLock -> m_IDLock
    //                     -> m_PeerRecLock
    //                     -> CUDTSocket::m_AcceptLock
    //                     -> CUDTGroup::m_GroupLock
    //                     -> CUDT::m_RcvBufferLock
    //                     -> CMultiplexer::m_SocketsLock
    //
    // The orders against mutexes of other classes are declared here because
    // only here are all these classes complete. The other side of each of them
    // carries a "SRT_TSA_ORDER(cannot verify)" remark.
    SRT_TSA_LOCK_ORDERS_AFTER(CUDTSocket::m_ControlLock, CUDT::m_ConnectionLock, CUDT::m_RcvTsbPdStartupLock)
#if SRT_ENABLE_BONDING
    SRT_TSA_LOCK_ORDERS_BEFORE(CMultiplexer::m_SocketsLock, CUDTSocket::m_AcceptLock, CUDTGroup::m_GroupLock, CUDT::m_RcvBufferLock)
#else
    SRT_TSA_LOCK_ORDERS_BEFORE(CMultiplexer::m_SocketsLock, CUDTSocket::m_AcceptLock, CUDT::m_RcvBufferLock)
#endif
    sync::SharedMutex m_GlobControlLock; // used to synchronize UDT API

    SRT_TSA_LOCK_ORDERS_AFTER(m_GlobControlLock)
    sync::Mutex m_IDLock; // used to synchronize ID generation

    SRT_TSA_GUARDED_BY(m_IDLock)
    int32_t m_SocketIDGenerator;      // seed to generate a new unique socket ID
    SRT_TSA_GUARDED_BY(m_IDLock)
    int32_t m_SocketIDGenerator_init; // Keeps track of the very first one

    uint64_t m_uInstanceID; // Random ID of this application instance (never 0)
    static uint64_t generateInstanceID();

    // Dedicated leaf lock for m_PeerRec. This map has no invariants shared
    // with other containers; locatePeer() only resolves the found IDs through
    // m_Sockets, for which it holds m_GlobControlLock (shared) anyway.
    SRT_TSA_LOCK_ORDERS_AFTER(m_GlobControlLock)
    sync::Mutex m_PeerRecLock;

    SRT_TSA_GUARDED_BY(m_PeerRecLock)
    std::map<int64_t, std::set<SRTSOCKET> >
        m_PeerRec; // record sockets from peers to avoid repeated connection request, int64_t = (socker_id << 30) + isn

private:
    friend struct FLookupSocketWithEvent_LOCKED;

    SRT_TSA_NEEDS_NONLOCKED(m_GlobControlLock)
    CUDTSocket* locateSocket(SRTSOCKET u, ErrorHandling erh = ERH_RETURN);
    // This function does the same as locateSocket, except that:
    // - lock on m_GlobControlLock is expected (so that you don't unlock between finding and using)
    // - only return NULL if not found
    SRT_TSA_NEEDS_LOCKED_SHARED(m_GlobControlLock)
    CUDTSocket* locateSocket_LOCKED(SRTSOCKET u, ErrorHandling erh = ERH_RETURN);
    CUDTSocket* locatePeer(const sockaddr_any& peer, const SRTSOCKET id, int32_t isn);

    SRT_TSA_NEEDS_LOCKED_SHARED(m_GlobControlLock)
    CMultiplexer* locateMultiplexer_LOCKED(int32_t muxid);

    int getMaxPayloadSize(SRTSOCKET u);

#if SRT_ENABLE_BONDING
    SRT_TSA_NEEDS_NONLOCKED(m_GlobControlLock)
    CUDTGroup* locateAcquireGroup(SRTSOCKET u, ErrorHandling erh = ERH_RETURN);

    SRT_TSA_NEEDS_NONLOCKED(m_GlobControlLock)
    CUDTGroup* acquireSocketsGroup(CUDTSocket* s);

    struct GroupKeeper
    {
        CUDTGroup* group;

        // This is intended for API functions to lock the group's existence
        // for the lifetime of their call.
        GroupKeeper(CUDTUnited& glob, SRTSOCKET id, ErrorHandling erh) { group = glob.locateAcquireGroup(id, erh); }

        // This is intended for TSBPD thread that should lock the group's
        // existence until it exits.
        GroupKeeper(CUDTUnited& glob, CUDTSocket* s) { group = glob.acquireSocketsGroup(s); }

        ~GroupKeeper()
        {
            if (group)
            {
                // We have a guarantee that if `group` was set
                // as non-NULL here, it is also acquired and will not
                // be deleted until this busy flag is set back to false.
                sync::ScopedLock cgroup(*group->exp_groupLock());
                group->apiRelease();
                // Only now that the group lock is lifted, can the
                // group be now deleted and this pointer potentially dangling
            }
        }
    };
#endif

public:

    CUDTSocket* locateAcquireSocket(SRTSOCKET u, ErrorHandling erh = ERH_RETURN);
    bool acquireSocket(CUDTSocket* s);
    void releaseSocket(CUDTSocket* s);

private:

    SRT_TSA_NEEDS_LOCKED(m_InitLock)
    bool startGarbageCollector();

    SRT_TSA_NEEDS_LOCKED(m_InitLock)
    void stopGarbageCollector();

    // This function has disabled TSA because this ia a part
    // of fork handler and hence only one thread is active.
    SRT_TSA_DISABLED
    void cleanupAllSockets(bool fork_child);
    bool abandonAtProcessExit();

    // Part of the fork handler (see cleanupAtFork()).
    SRT_TSA_DISABLED
    void abandonAtFork();

private:

    void bindSocketToMuxer(CUDTSocket* s, const sockaddr_any& address, SYSSOCKET* psocket = NULL,
                           const SRT_VirtualTransportConfig* vtcfg = NULL, bool conclusion_first = false)
    SRT_TSA_NEEDS_LOCKED(s->m_ControlLock);

    void updateMux(CUDTSocket* s, const sockaddr_any& addr, const SYSSOCKET* = NULL,
                   const SRT_VirtualTransportConfig* vtcfg = NULL, bool conclusion_first = false);
    bool updateListenerMux(CUDTSocket* s, const CUDTSocket* ls);

    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    void checkRemoveMux(CMultiplexer&);

    /// @brief Join the workers of a multiplexer that tryCloseIfEmpty() has
    /// only signalled because dead sockets still pin it: the transport owner
    /// frees its callback state once the final srt_close() has returned, and
    /// a worker left running would call back into it.
    ///
    /// @param mx a multiplexer that is not empty and still in m_mMultiplexer.
    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    void joinSignalledWorkers_LOCKED(CMultiplexer& mx);

    // Utility functions for updateMux
    void installMuxer(CUDTSocket* w_s, CMultiplexer* sm);

    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    CMultiplexer* findSuitableMuxer(CUDTSocket* s, const sockaddr_any& reqaddr);

    /// @brief Checks if channel configuration matches the socket configuration.
    /// @param cfgMuxer multiplexer configuration.
    /// @param cfgSocket socket configuration.
    /// @return true if configurations match, false otherwise.
    static bool channelSettingsMatch(const CSrtMuxerConfig& cfgMuxer, const CSrtConfig& cfgSocket);
    static bool inet6SettingsCompat(const sockaddr_any& muxaddr, const CSrtMuxerConfig& cfgMuxer,
        const sockaddr_any& reqaddr, const CSrtMuxerConfig& cfgSocket);

private:
    SRT_TSA_GUARDED_BY(m_GlobControlLock)
    std::map<int, CMultiplexer> m_mMultiplexer; // UDP multiplexer

    /// UDT network information cache.
    /// SRT_TSA_PT_GUARDED_BY covers only the existence of the object this
    /// pointer points to, not its contents. The contents (cache entries)
    /// are protected by CCache::m_Lock, which is a leaf lock.
    SRT_TSA_PT_GUARDED_BY(m_GlobControlLock)
    CCache<CInfoBlock>* const m_pCache;

private:
    sync::atomic<bool>      m_bGCClosing;
    sync::Mutex             m_GCStartLock;
    sync::Mutex             m_GCStopLock;
    sync::Condition         m_GCStopCond;

    sync::Mutex m_InitLock;
    SRT_TSA_GUARDED_BY(m_InitLock)
    int         m_iInstanceCount; // number of startup() called by application
    SRT_TSA_GUARDED_BY(m_InitLock)
    sync::atomic<bool>      m_bGCStatus;      // if the GC thread is working (true)

    SRT_TSA_GUARDED_BY(m_InitLock)
    sync::CThread m_GCThread;
    static void*  garbageCollect(void*);

    SRT_TSA_GUARDED_BY(m_GlobControlLock)
    sockets_t m_ClosedSockets; // temporarily store closed sockets
#if SRT_ENABLE_BONDING
    SRT_TSA_GUARDED_BY(m_GlobControlLock)
    groups_t m_ClosedGroups;
#endif

    void checkBrokenSockets();

#if SRT_ENABLE_BONDING
    // Closes all groups that have no members. Used by GC
    // when closing. Returns the number of closed groups.
    SRT_TSA_NEEDS_NONLOCKED(m_GlobControlLock)
    size_t closeEmptyGroups();
#endif

    // Attempts to remove the socket that is already closed.
    // Returns non-null multiplexer if this multiplexer was
    // holding this socket and removal has succeeded.
    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    CMultiplexer* tryRemoveClosedSocket(const SRTSOCKET u);
    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    CMultiplexer* tryRemoveClosedSocket(CUDTSocket* s);

    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    CMultiplexer* tryUnbindClosedSocket(const SRTSOCKET u);

    CEPoll m_EPoll; // handling epoll data structures and events

    struct CloseInfo
    {
        SRT_CLOSE_INFO info;
        int generation;

        // The value here defines how many GC rolls it takes
        // to remove the record. As GC rolls every 1 second,
        // this is more-less the number of seconds this record
        // will be alive AFTER you close the socket.
        CloseInfo(): info(), generation(MAX_CLOSE_RECORD_TTL) {}
    };
    SRT_TSA_GUARDED_BY(m_GlobControlLock)
    std::map<SRTSOCKET, CloseInfo> m_ClosedDatabase;

    SRT_TSA_NEEDS_NONLOCKED(m_GlobControlLock)
    void checkTemporaryDatabases();
    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    void recordCloseReason(CUDTSocket* s);

    SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)
    void closeLeakyAcceptSockets(CUDTSocket* s);

public:
    SRTSTATUS getCloseReason(const SRTSOCKET u, SRT_CLOSE_INFO& info);

private:
    CUDTUnited(const CUDTUnited&);
    CUDTUnited& operator=(const CUDTUnited&);
};

} // namespace srt

#endif
