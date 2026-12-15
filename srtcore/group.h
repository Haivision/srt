/*
 * SRT - Secure, Reliable, Transport
 * Copyright (c) 2020 Haivision Systems Inc.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 */

/*****************************************************************************
Written by
   Haivision Systems Inc.
*****************************************************************************/

#ifndef INC_SRT_GROUP_H
#define INC_SRT_GROUP_H

#include <list>
#include <deque>
#include <vector>

#include "buffer_tools.h"
#include "buffer_snd.h"
#include "buffer_rcv.h"
#include "common.h"
#include "core.h"
#include "packet.h"
#include "srt.h"
#include "stats.h"
#include "sync.h"

namespace srt
{

// [[fwd api.h]]
class CUDTUnited;
class CUDTSocket;

class CUDTGroup
{
    friend class CUDTUnited;

    typedef sync::steady_clock::time_point time_point;
    typedef sync::steady_clock::duration   duration;
    typedef sync::AtomicDuration<sync::steady_clock> atomic_duration;
    typedef sync::steady_clock             steady_clock;

    typedef SRT_MEMBERSTATUS GroupState;

    enum ActivationState
    {
        AGST_INACTIVE = 0,

        AGST_UNSTABLE = 1,
        AGST_UNSTABLE_WARY = 2,
        AGST_FRESH = 3,
        AGST_STABLE = 4,

        AGST_E_SIZE
    };

    struct ActivationStateEntry
    {
        SRTSOCKET id;
        ActivationState state;
        int weight;
    };

    static const char* AStateStr(ActivationState state);

public:

    struct SocketData
    {
        SRTSOCKET      id; // same as ps->m_SocketID
        CUDTSocket*    ps;
        int            token;
        SRT_SOCKSTATUS laststatus;
        GroupState     sndstate;
        GroupState     rcvstate;
        int            sndresult;
        int            rcvresult;
        sockaddr_any   agent;
        sockaddr_any   peer;
        bool           ready_read;
        bool           ready_write;
        bool           ready_error;
        ActivationState act_state;

        // Balancing data
        bool           use_send_schedule;
        double         load_factor;
        double         unit_load;

        // Configuration
        uint16_t       weight;

        // Measurement
        int64_t        pktSndDropTotal;  //< copy of socket's max drop stat value
        int            rcvSeqDistance;   //< distance to the latest received sequence in the group

        size_t         updateCounter; //< counter used to damper measurement pickup for longest sequence span

        // Caller side only: the handshake response for this member was accepted
        // as coming from the group's current peer group (m_PeerGroupID).
        bool           peer_bound;
    };

    static SocketData prepareSocketData(CUDTSocket* s, SRT_GROUP_TYPE type);

    // XXX Make configurable in the future
    // XXX NOTE: The code is not prepared for emergency activation
    static const int MAX_EMERGENCY_ACTIVATE = 1;

    // Note that the use of states may differ in particular group types:
    //
    // Broadcast: links that are freshly connected become PENDING and then IDLE only
    // for a short moment to be activated immediately at the nearest sending operation.
    //
    // Balancing: like with broadcast, just that the link activation gets its shared percentage
    // of traffic balancing
    //
    // Multicast: The link is never idle. The data are always sent over the UDP multicast link
    // and the receiver simply gets subscribed and reads packets once it's ready.
    //
    // Backup: The link stays idle until it's activated, and the activation can only happen
    // at the moment when the currently active link is "suspected of being likely broken"
    // (the current active link fails to receive ACK in a time when two ACKs should already
    // be received). After a while when the current active link is confirmed broken, it turns
    // into broken state.

    static const char* GStateStr(GroupState);

    static sync::atomic<int32_t> s_tokenGen;
    static int32_t genToken()
    {
        // It's not a problem when occasionally it has been increased multiple
        // times. Important is that the returned value is never negative.
        if (!s_tokenGen.compare_exchange(int32_t(0x7FFFFFFF), 0))
            ++s_tokenGen;
        return s_tokenGen.load();
    }

    struct ConfigItem
    {
        SRT_SOCKOPT                so;
        std::vector<unsigned char> value;

        template <class T>
        bool get(T& refr)
        {
            if (sizeof(T) > value.size())
                return false;
            refr = *(T*)&value[0];
            return true;
        }

        ConfigItem(SRT_SOCKOPT o, const void* val, int size)
            : so(o)
        {
            value.resize(size);
            unsigned char* begin = (unsigned char*)val;
            std::copy(begin, begin + size, value.begin());
        }

        struct OfType
        {
            SRT_SOCKOPT so;
            OfType(SRT_SOCKOPT soso)
                : so(soso)
            {
            }
            bool operator()(ConfigItem& ci) { return ci.so == so; }
        };
    };

    typedef std::list<SocketData> group_t;
    typedef group_t::iterator gli_t;
    typedef group_t::const_iterator cgli_t;
    typedef std::vector< std::pair<SRTSOCKET, CUDTSocket*> > sendable_t;

    struct Sendstate
    {
        SRTSOCKET id; // search key; linear will be used
        int   stat;
        int   code;

        struct HasID
        {
            SRTSOCKET which_id;
            HasID(SRTSOCKET i): which_id(i) {}
            bool operator()(const Sendstate& r) { return r.id == which_id; }
        };
    };

    CUDTGroup(SRT_GROUP_TYPE);
    ~CUDTGroup();

    void createBuffers(const CUDT& core, const time_point& tsbpd_start_time);
    void resetAtFork();

    SocketData* add(SocketData data);

    struct HaveID
    {
        SRTSOCKET id;
        HaveID(SRTSOCKET sid)
            : id(sid)
        {
        }
        bool operator()(const SocketData& s) { return s.id == id; }
    };

    bool contains(SRTSOCKET id, SocketData*& w_f)
    {
        sync::ScopedLock g(m_GroupLock);
        gli_t f = std::find_if(m_Group.begin(), m_Group.end(), HaveID(id));
        if (f == m_Group.end())
        {
            w_f = NULL;
            return false;
        }
        w_f = &*f;
        return true;
    }

    // NEED LOCKING
    SRT_TSA_NEEDS_LOCKED(m_GroupLock)
    gli_t begin() { return m_Group.begin(); }
    SRT_TSA_NEEDS_LOCKED(m_GroupLock)
    gli_t end() { return m_Group.end(); }

    /// Remove the socket from the group container.
    /// REMEMBER: the group spec should be taken from the socket
    /// (set m_GroupOf and m_GroupMemberData to NULL
    /// PRIOR TO calling this function.
    /// @param id Socket ID to look for in the container to remove
    /// @return true if the container still contains any sockets after the operation
    bool remove(SRTSOCKET id)
    {
        using srt::logging::gmlog;
        sync::ScopedLock g(m_GroupLock);

        bool empty = false;
        LOGC(gmlog.Note, log << "group/remove: removing member @" << id << " from group $" << m_GroupID);

        gli_t f = std::find_if(m_Group.begin(), m_Group.end(), HaveID(id));
        if (f != m_Group.end())
        {
            m_Group.erase(f);
            updateErasedLink();

            // Reset sequence numbers on a dead group so that they are
            // initialized anew with the new alive connection within
            // the group.
            // XXX The problem is that this should be done after the
            // socket is considered DISCONNECTED, not when it's being
            // closed. After being disconnected, the sequence numbers
            // are no longer valid, and will be reinitialized when the
            // socket is connected again. This may stay as is for now
            // as in SRT it's not predicted to do anything with the socket
            // that was disconnected other than immediately closing it.
            if (m_Group.empty())
            {
                // Keep m_iLastSchedSeqNo: the peer's group may still be alive,
                // so the next member must continue the same sequence domain,
                // and the group sender buffer still holds packets in it.
                empty = true;
            }
        }
        else
        {
            HLOGC(gmlog.Debug, log << "group/remove: IPE: id @" << id << " NOT FOUND");
            empty = true; // not exactly true, but this is to cause error on group in the APP
        }

        if (m_Group.empty())
        {
            m_bOpened    = false;
            m_bConnected = false;
        }

        return !empty;
    }

    bool groupEmpty()
    {
        sync::ScopedLock g(m_GroupLock);
        return groupEmpty_LOCKED();
    }

    SRT_TSA_NEEDS_LOCKED(m_GroupLock)
    bool groupEmpty_LOCKED() const
    {
        return m_Group.empty();
    }

    bool groupPending()
    {
        sync::ScopedLock g(m_GroupLock);
        return groupPending_LOCKED();
    }

    bool groupPending_LOCKED()
    {
        return !m_PendingListeners.empty();
    }

    std::vector<SRTSOCKET> clearPendingListeners()
    {
        sync::ScopedLock g(m_GroupLock);
        std::vector<SRTSOCKET> pending;
        std::swap(m_PendingListeners, pending);
        return pending;
    }

    void setGroupConnected();

    int send(const char* buf, int len, SRT_MSGCTRL& w_mc);
    int sendBroadcast(const char* buf, int len, SRT_MSGCTRL& w_mc);
    int sendBackup(const char* buf, int len, SRT_MSGCTRL& w_mc);
    int sendMultilink(const char* buf, int len, SRT_MSGCTRL& w_mc, bool use_select);
    static int32_t generateISN();

private:
    struct MemberSummary
    {
        DynamicStruct<unsigned, SRT_GST_E_SIZE, GroupState> cnt_gstate;
        DynamicStruct<unsigned, AGST_E_SIZE, ActivationState> cnt_astate;

        struct Best
        {
            uint16_t weight;
            SRTSOCKET id;
            Best(): weight(0), id(SRT_INVALID_SOCK) {}

            void update(uint16_t w, SRTSOCKET s)
            {
                if (id == SRT_INVALID_SOCK || w > weight)
                {
                    weight = w;
                    id = s;
                }
            }
        };
        Best best_running; // STABLE only: decides which member survives silencing
        Best best_covering; // STABLE or FRESH: decides whether a stand-by member must be activated
        Best best_idle;

        std::vector<gli_t> weight_order;
        struct ByWeightDescending
        {
            bool operator()(const gli_t& left, const gli_t& right)
            {
                return left->weight > right->weight;
            }
        };

        MemberSummary()
        {
            cnt_gstate.clear();
            cnt_astate.clear();
        }
    };

    // [[using locked(m_GroupLock)]]
    // DEFAULT: Do not filter by state when extracting to a container.
    MemberSummary getMemberSummary();

    // For Backup, sending all previous packet
    int sendBackupRexmit(CUDT& core, SRT_MSGCTRL& w_mc);

    // Support functions for sendBackup and sendBroadcast
    /// Check if group member is idle.
    /// @param d group member
    /// @param[in,out] w_wipeme array of sockets to remove from group
    /// @param[in,out] w_pendingLinks array of sockets pending for connection
    /// @returns true if d is idle (standby), false otherwise
    bool send_CheckIdle(const gli_t d, std::vector<SRTSOCKET>& w_wipeme, std::vector<SRTSOCKET>& w_pendingLinks);


    /// This function checks if the member has just become idle (check if sender buffer is empty) to send a KEEPALIVE immediately.
    /// @todo Check it is some abandoned logic.
    void sendBackup_CheckIdleTime(gli_t w_d);

    /// Qualify states of member links.
    /// [[using locked(this->m_GroupLock, m_pGlobal->m_GlobControlLock)]]
    /// @param[out] w_sendBackupCtx  the context will be updated with state qualifications
    /// @param[in] currtime          current timestamp
    void sendBackup_QualifyMemberStates(const steady_clock::time_point& currtime);

    void sendBackup_ClearTimers(SocketData& member);
    void sendBackup_UpdateTimersForState(SocketData& member, ActivationState state, const steady_clock::time_point& currtime);

    static void setIfNone(steady_clock::time_point& tp, const steady_clock::time_point& src)
    {
        if (sync::is_zero(tp))
            tp = src;
    }


    /// Qualify the state of the active link: fresh, stable, unstable, wary.
    /// @retval active backup member state: fresh, stable, unstable, wary.
    ActivationState sendBackup_QualifyActiveState(const gli_t d, const time_point currtime);

    GroupState sendBackup_CheckStandby(const gli_t d);

    /// Sends the same payload over all active members.
    /// @param[in] buf payload
    /// @param[in] len payload length in bytes
    /// @param[in,out] w_mc message control
    /// @param[in] currtime current time
    /// @param[in] currseq current packet sequence number
    /// @param[out] w_nsuccessful number of members with successful sending.
    /// @param[in,out] maxActiveWeight
    /// @param[in,out] sendBackupCtx context
    /// @param[in,out] w_cx error
    /// @return group send result: -1 if sending over all members has failed; number of bytes sent otherwise.
    int sendBackup_SendOverActive(const char* buf, int len, SRT_MSGCTRL& w_mc, const steady_clock::time_point& currtime, int32_t& w_curseq,
        size_t& w_nsuccessful, uint16_t& w_maxActiveWeight, CUDTException& w_cx);

    /// Check link sending status
    /// @param[in]  currtime       Current time (logging only)
    /// @param[in]  send_status    Result of sending over the socket
    /// @param[in]  lastseq        Last sent sequence number before the current sending operation
    /// @param[in]  pktseq         Packet sequence number currently tried to be sent
    /// @param[out] w_u            CUDT unit of the current member (to allow calling overrideSndSeqNo)
    /// @param[out] w_curseq       Group's current sequence number (either -1 or the value used already for other links)
    /// @param[out] w_final_stat   w_final_stat = send_status if sending succeeded.
    ///
    /// @returns true if the sending operation result (submitted in stat) is a success, false otherwise.
    bool sendBackup_CheckSendStatus(const time_point&   currtime,
                                    const int           send_status,
                                    const int32_t       lastseq,
                                    const int32_t       pktseq,
                                    CUDT&               w_u,
                                    int32_t&            w_curseq,
                                    int&                w_final_stat);
    void sendBackup_Buffering(const char* buf, const int len, int32_t& curseq, SRT_MSGCTRL& w_mc);

    size_t sendBackup_TryActivateStandbyIfNeeded(
        const char* buf,
        const int   len,
        bool& w_none_succeeded,
        SRT_MSGCTRL& w_mc,
        int32_t& w_curseq,
        int32_t& w_final_stat,
        CUDTException& w_cx,
        const steady_clock::time_point& currtime);

    /// Check if pending sockets are to be qualified as broken.
    /// This qualification later results in removing the socket from a group and closing it.
    /// @param[in,out]  a context with a list of member sockets, some pending might qualified broken
    void sendBackup_CheckPendingSockets(sync::UniqueLock& locker);

    /// Check if unstable sockets are to be qualified as broken.
    /// The main reason for such qualification is if a socket is unstable for too long.
    /// This qualification later results in removing the socket from a group and closing it.
    /// @param[in,out]  a context with a list of member sockets, some pending might qualified broken
    void sendBackup_CheckUnstableSockets(const steady_clock::time_point& currtime);

    /// @brief Marks broken sockets as closed. Used in broadcast sending.
    /// @param w_wipeme a list of sockets to close
    void send_CloseBrokenSockets(sync::UniqueLock& locker, std::vector<SRTSOCKET>& w_wipeme);

    /// @brief Marks broken sockets as closed. Used in backup sending.
    /// @param w_sendBackupCtx the context with a list of broken sockets
    void sendBackup_CloseBrokenSockets(const std::vector<SRTSOCKET>& broken);

    void sendBackup_RetryWaitBlocked(sync::UniqueLock& guard,
                                     int&              w_final_stat,
                                     bool&             w_none_succeeded,
                                     SRT_MSGCTRL&      w_mc,
                                     CUDTException&    w_cx);
    void sendBackup_SilenceRedundantLinks();

    void send_CheckValidSockets();

    SRT_KM_STATE getGroupEncryptionState();

public:
    // NOTE: recv will also do periodic cleanups.
    int recv(char* buf, int len, SRT_MSGCTRL& w_mc);
    int do_recv(char* buf, int len, SRT_MSGCTRL& w_mc);

    // XXX not sure if taking time here is right
    bool isRcvBufferReady() const
    {
        srt::sync::ScopedLock lck(m_RcvBufferLock);
        return m_pRcvBuffer->isRcvDataReady(steady_clock::now());
    }

    bool hasMissingInRange(int32_t lo, int32_t hi) const
    {
        srt::sync::ScopedLock lck(m_RcvBufferLock);
        return m_pRcvBuffer && m_pRcvBuffer->hasMissingInRange(lo, hi);
    }

    size_t getAvailBufSize(int32_t last_ack) const
    {
        srt::sync::ScopedLock lck(m_RcvBufferLock);
        return m_pRcvBuffer->getAvailSize(last_ack);
    }

    void close();

    void setOpt(SRT_SOCKOPT optname, const void* optval, int optlen);
    void getOpt(SRT_SOCKOPT optName, void* optval, int& w_optlen);
    void deriveSettings(CUDT* source);
    bool applyFlags(uint32_t flags, HandshakeSide);

    SRT_SOCKSTATUS getStatus();

    void debugMasterData(SRTSOCKET slave);

    bool isGroupReceiver()
    {
        // XXX add here also other group types, which
        // predict group receiving.
        return m_type == SRT_GTYPE_BROADCAST;
    }

    sync::Mutex* exp_groupLock() { return &m_GroupLock; }
    void         addEPoll(int eid);
    void         removeEPollEvents(const int eid);
    void         removeEPollID(const int eid);

    /// @brief Update read-ready state.
    /// @param sock member socket ID (unused)
    /// @param sequence the latest packet sequence number available for reading.
    void         updateReadState(SRTSOCKET sock, int32_t sequence);

    void         updateWriteState();
    void         updateFailedLink();
    void         activateUpdateEvent(bool still_have_items);
    int32_t      getRcvBaseSeqNo();

    /// Update the in-group array of packet providers per sequence number.
    /// Also basing on the information already provided by possibly other sockets,
    /// report the real status of packet loss, including packets maybe lost
    /// by the caller provider, but already received from elsewhere. Note that
    /// these packets are not ready for extraction until ACK-ed.
    ///
    /// @param exp_sequence The previously received sequence at this socket
    /// @param sequence The sequence of this packet
    /// @param provider The core of the socket for which the packet was dispatched
    /// @param time TSBPD time of this packet
    /// @return The bitmap that marks by 'false' packets lost since next to exp_sequence
    std::vector<bool> providePacket(int32_t exp_sequence, int32_t sequence, CUDT* provider, uint64_t time);

    /// This is called from the ACK action by particular socket, which
    /// actually signs off the packet for extraction.
    ///
    /// @param core The socket core for which the ACK was sent
    /// @param ack The past-the-last-received ACK sequence number
    void readyPackets(CUDT* core, int32_t ack);

    void syncWithFirstSocket(const CUDT& core, const HandshakeSide side);

    /// Check if any member other than @a exclude has been bound to the
    /// current peer group and is still alive (not broken or closing).
    SRT_TSA_NEEDS_LOCKED(m_GroupLock)
    bool hasLivePeerBoundMember_LOCKED(SRTSOCKET exclude) const;

    /// Forget the state derived from the previous peer group, so that
    /// the next connected member defines it anew. This includes the
    /// messages kept for the Backup group retransmission: they were
    /// scheduled for the previous peer group and with its time base.
    SRT_TSA_NEEDS_LOCKED(m_GroupLock)
    void resetPeerState_LOCKED()
    {
        m_tsStartTime        = time_point();
        m_tsRcvPeerStartTime = time_point();
        m_SenderBuffer.clear();
        m_iSndOldestMsgNo = SRT_MSGNO_NONE;
        m_iSndAckedMsgNo  = SRT_MSGNO_NONE;
    }

    SRTSTATUS getGroupData(SRT_SOCKGROUPDATA* pdata, size_t* psize);
    SRTSTATUS getGroupData_LOCKED(SRT_SOCKGROUPDATA* pdata, size_t* psize);

    /// Predicted to be called from the reading function to fill
    /// the group data array as requested.
    void fillGroupData(SRT_MSGCTRL&       w_out, //< MSGCTRL to be written
                       const SRT_MSGCTRL& in     //< MSGCTRL read from the data-providing socket
    );

    void copyGroupData(const CUDTGroup::SocketData& source, SRT_SOCKGROUPDATA& w_target);

#if HVU_ENABLE_HEAVY_LOGGING
    void debugGroup();
#else
    void debugGroup() {}
#endif

    void ackMessage(int32_t msgno);
    void processKeepalive(SocketData*, const CPacket&, const time_point& tsArrival);
    void internalKeepalive(SocketData*);

private:
    // Check if there's at least one connected socket.
    // If so, grab the status of all member sockets.
    void getGroupCount(size_t& w_size, bool& w_still_alive);

    CUDTUnited&  m_Global;
    // SRT_TSA_ORDER(cannot verify): SRT_TSA_LOCK_ORDERS_AFTER(CUDTUnited::m_GlobControlLock)
    // reason: CUDTUnited is incomplete here; checked by the reverse annotation on CUDTUnited::m_GlobControlLock.
    mutable sync::Mutex  m_GroupLock;

    SRTSOCKET m_GroupID;
    SRTSOCKET m_PeerGroupID;
    uint64_t  m_uPeerInstanceID; // Instance ID of the peer application (0 if unknown)
    struct GroupContainer
    {
    private:
        std::list<SocketData> m_List;
        sync::atomic<size_t>  m_SizeCache;
        sync::atomic<size_t>  m_zNumberRunning;

        /// This field is used only by some types of groups that need
        /// to keep track as to which link was lately used. Note that
        /// by removal of a node from the m_List container, this link
        /// must be appropriately reset.
        gli_t m_LastActiveLink;

    public:

        GroupContainer()
            : m_SizeCache(0)
            , m_zNumberRunning(0)
            , m_LastActiveLink(m_List.end())
        {
        }

        // Property<gli_t> active = { m_LastActiveLink; }
        SRTU_PROPERTY_RW(gli_t, active, m_LastActiveLink);

        gli_t        begin() { return m_List.begin(); }
        gli_t        end() { return m_List.end(); }
        cgli_t       begin() const { return m_List.begin(); }
        cgli_t       end() const { return m_List.end(); }
        bool         empty() const { return m_List.empty(); }
        void         push_back(const SocketData& data) { m_List.push_back(data); ++m_SizeCache; }
        void         clear()
        {
            m_LastActiveLink = end();
            m_List.clear();
            m_SizeCache = 0;
        }

        void erase(gli_t it);

        // NOTE: These methods below don't need locking in RO version.
        SRTU_PROPERTY_RO(size_t, size, m_SizeCache);

        // UPDATED BY: updateRcvRunningState() (which needs locking).
        SRTU_PROPERTY_RW(size_t, number_running, m_zNumberRunning);
    };

    // The maximum seen distance between two sequence numbers,
    // one from the currently incoming packet, the other being
    // m_RcvLastSeqNo. 
    sync::atomic<size_t> m_zLongestDistance;
    atomic_duration m_tdLongestDistance;

#if USE_RECEIVER_UNIT_POOL
    // The WATER facility is the cache for decommissioned packet units
    // from the receiver buffer. They are tried to be returned to the
    // multiplexer from which they have come (hence std::map), but this happens
    // only once per some time in order to void too often locking of
    // m_GlobControlLock.
public:
    void returnUnit(CRcvBuffer::UnitHandle& w_u, int32_t muxid);
private:

    void flushWater();
    typedef std::map< int32_t, std::vector<CRcvBuffer::UnitHandle> > water_t;
    water_t m_Water;
    size_t m_WaterTotalSizeCache;
    sync::atomic<bool> m_bWaterOverflow;
#endif

public:
    SRT_TSA_NEEDS_LOCKED(m_GroupLock)
    void updateRcvRunningState();

    SRT_TSA_NEEDS_LOCKED(m_GroupLock)
    void updateErasedLink();

    void updateInterlinkDistance();
private:

    SRT_TSA_GUARDED_BY(m_GroupLock)
    GroupContainer m_Group;
    SRT_GROUP_TYPE m_type;
    SRT_TSA_GUARDED_BY(m_GroupLock)
    int64_t m_iLastSndSrctime;
    sync::atomic<int> m_iBusy;
    CallbackHolder<srt_connect_callback_fn> m_cbConnectHook;
    void installConnectHook(srt_connect_callback_fn* hook, void* opaq)
    {
        m_cbConnectHook.set(opaq, hook);
    }

public:
    void apiAcquire() { ++m_iBusy; }
    void apiRelease() { --m_iBusy; }

    // A normal cycle of the send/recv functions is the following:
    // - [Initial API call for a group]
    // - GroupKeeper - ctor
    //    - LOCK: GlobControlLock
    //       - Find the group ID in the group container (break if not found)
    //       - LOCK: GroupLock of that group
    //           - Set BUSY flag
    //       - UNLOCK GroupLock
    //    - UNLOCK GlobControlLock
    // - [Call the sending function (sendBroadcast/sendBackup)]
    //    - LOCK GroupLock
    //       - Preparation activities
    //       - Loop over group members
    //       - Send over a single socket
    //       - Check send status and conditions
    //       - Exit, if nothing else to be done
    //       - Check links to send extra
    //           - UNLOCK GroupLock
    //               - Wait for first ready link
    //           - LOCK GroupLock
    //       - Check status and find sendable link
    //       - Send over a single socket
    //       - Check status and update data
    //    - UNLOCK GroupLock, Exit
    // - GroupKeeper - dtor
    // - LOCK GroupLock
    //    - Clear BUSY flag
    // - UNLOCK GroupLock
    // END.
    //
    // The possibility for isStillBusy to go on is only the following:
    // 1. Before calling the API function. As GlobControlLock is locked,
    //    the nearest lock on GlobControlLock by GroupKeeper can happen:
    //    - before the group is moved to ClosedGroups (this allows it to be found)
    //    - after the group is moved to ClosedGroups (this makes the group not found)
    //    - NOT after the group was deleted, as it could not be found and occupied.
    //    
    // 2. Before release of GlobControlLock (acquired by GC), but before the
    //    API function locks GroupLock:
    //    - the GC call to isStillBusy locks GroupLock, but BUSY flag is already set
    //    - GC then avoids deletion of the group
    //
    // 3. In any further place up to the exit of the API implementation function,
    // the BUSY flag is still set.
    // 
    // 4. After exit of GroupKeeper destructor and unlock of GroupLock
    //    - the group is no longer being accessed and can be freely deleted.
    //    - the group also can no longer be found by ID.

    bool isStillBusy()
    {
        sync::ScopedLock glk(m_GroupLock);
        return m_iBusy || !m_Group.empty();
    }

    struct BufferedMessage
    {
        static BufferedMessageStorage storage;

        SRT_MSGCTRL   mc;
        mutable char* data;
        size_t        size;

        BufferedMessage()
            : data()
            , size()
        {
        }
        ~BufferedMessage()
        {
            if (data)
                storage.put(data);
        }

        // NOTE: size 's' must be checked against SRT_LIVE_MAX_PLSIZE
        // before calling
        void copy(const char* buf, size_t s)
        {
            size = s;
            data = storage.get();
            memcpy(data, buf, s);
        }

        BufferedMessage(const BufferedMessage& foreign)
            : mc(foreign.mc)
            , data(foreign.data)
            , size(foreign.size)
        {
            foreign.data = 0;
        }

        BufferedMessage& operator=(const BufferedMessage& foreign)
        {
            data = foreign.data;
            size = foreign.size;
            mc = foreign.mc;

            foreign.data = 0;
            return *this;
        }

    private:
        void swap_with(BufferedMessage& b)
        {
            std::swap(this->mc, b.mc);
            std::swap(this->data, b.data);
            std::swap(this->size, b.size);
        }
    };

    typedef std::deque<BufferedMessage> senderBuffer_t;
    // typedef StaticBuffer<BufferedMessage, 1000> senderBuffer_t;

private:

    UniquePtr<CSndBuffer>    m_pSndBuffer; // XXX for future.

    SRT_TSA_PT_GUARDED_BY(m_RcvBufferLock)
    UniquePtr<CRcvBuffer> m_pRcvBuffer;

    sync::CThread m_RcvTsbPdThread;              // Rcv TsbPD Thread handle

    static void* tsbpd(void* param);

    struct ScopedGroupKeeper
    {
        CUDTGroup* me;

        ScopedGroupKeeper(CUDTGroup* meme): me(meme)
        {
            srt::sync::ScopedLock lk(me->m_GroupLock);
            me->apiAcquire();
        }

        ~ScopedGroupKeeper()
        {
            srt::sync::ScopedLock lk(me->m_GroupLock);
            me->apiRelease();
        }
    };
    friend struct ScopedGroupKeeper;

    sync::atomic<int32_t> m_iRcvPossibleLossSeq;

    // Fields required for SRT_GTYPE_BACKUP groups.
    senderBuffer_t        m_SenderBuffer; // This mechanism is to be removed on group-common sndbuf
    int32_t               m_iSndOldestMsgNo; // oldest position in the sender buffer
    sync::atomic<int32_t> m_iSndAckedMsgNo;
    uint32_t              m_uOPT_MinStabilityTimeout_us;

    // THIS function must be called only in a function for a group type
    // that does use sender buffer.
    int32_t addMessageToBuffer(const char* buf, size_t len, SRT_MSGCTRL& w_mc);

    std::set<int>      m_sPollID; // set of epoll ID to trigger
    int                m_iMaxPayloadSize;
    int                m_iAvgPayloadSize;
    bool               m_bSynRecving;
    bool               m_bSynSending;
    bool               m_bTsbPd;
    bool               m_bTLPktDrop;
    int64_t            m_iTsbPdDelay_us;
    int                m_SndEID;
    class CEPollDesc*  m_SndEpolld;

    int m_iSndTimeOut; // sending timeout in milliseconds
    int m_iRcvTimeOut; // receiving timeout in milliseconds

    bool m_bOPT_MessageAPI; // XXX false not supported
    int m_iOPT_RcvBufSize;
    bool m_bOPT_DriftTracer;

    // Start times for TsbPd. These times shall be synchronized
    // between all sockets in the group. The first connected one
    // defines it, others shall derive it. The value 0 decides if
    // this has been already set.
    time_point m_tsStartTime;
    time_point m_tsRcvPeerStartTime;

    sync::atomic<int32_t> m_RcvLastSeqNo;
    sync::AtomicClock<sync::steady_clock> m_RcvFurthestPacketTime;
    sync::atomic<int32_t> m_SndLastDataAck;

    // This is required as a value with its own lock.
    // There's no point in locking the whole group for this,
    // but for a Sequence type data atomic is not enough
    // because the update uses a roll-number comparison.
    // It is however enough for reading the current value.

    sync::Mutex m_SndLastSeqLock; // LEAF LOCK

    SRT_TSA_GUARDED_BY(m_SndLastSeqLock)
    sync::atomic<int32_t> m_SndLastSeqNo;

public:
    int32_t updateSentSeq(int32_t seqno)
    {
        sync::ScopedLock lk(m_SndLastSeqLock);

        if (CSeqNo::seqcmp(seqno, m_SndLastSeqNo) > 0)
        {
            m_SndLastSeqNo = seqno;
        }
        return m_SndLastSeqNo;
    }

    SRT_TSA_NEEDS_LOCKED(m_SndLastSeqLock)
    int32_t getSentSeq() const
    {
        return m_SndLastSeqNo;
    }

private:

    /// True: at least one socket has joined the group in at least pending state
    sync::atomic<bool> m_bOpened;

    /// True: at least one socket is connected, even if pending from the listener
    sync::atomic<bool> m_bConnected;

    // Added with every listener at the moment when a new
    // connection reports in and the first socket comes in from
    // the listener. This listener must stay in this list as long
    // as the group is in the "pending mode", that is, waiting for
    // being accepted by srt_accept() call. After getting accepted
    // this list is clear. The purpose of this list is that after
    // doing srt_accept(), every listener in this list must be checked
    // if it still has queued sockets that are members of this group.
    // NOTE:
    // - BEFORE srt_accept() is called, EVERY member socket of this
    //   group must remain among queued sockets.
    // - AFTER srt_accept() is called (the group may be accepted off
    //   any listener that gets a pending socket connection), all accepted
    //   sockets are withdrawn from the accept queue of all listeners
    //   that provided this group's members. All these listeners are
    //   withdrawn IN readiness, if there are no other sockets waiting,
    //   and all these listeners (except the one that delivered the group)
    //   get the UPDATE readiness.
    std::vector<SRTSOCKET> m_PendingListeners;

    /// True: the group was requested to close and it should not allow any operations.
    sync::atomic<bool> m_bClosing;

    bool stillConnected()
    {
        return m_bOpened
            && m_bConnected
            && !m_bClosing;
    }

    // There's no simple way of transforming config
    // items that are predicted to be used on socket.
    // Use some options for yourself, store the others
    // for setting later on a socket.
    std::vector<ConfigItem> m_config;

    // Signal for the blocking user thread that the packet
    // is ready to deliver.
    sync::Condition       m_RcvDataCond;
    sync::Mutex           m_RcvDataLock;
    sync::Condition       m_RcvTsbPdCond;
    sync::atomic<bool>    m_bTsbpdWaitForNewPacket; // TSBPD forever-wait should be signaled by new packet reception
    sync::atomic<bool>    m_bTsbpdWaitForExtraction;// TSBPD forever-wait should be signaled by extracting the last ready packet
    mutable sync::Mutex   m_RcvBufferLock;         // Protects the state of the m_pRcvBuffer

    sync::atomic<int32_t> m_iLastSchedSeqNo; // represetnts the value of CUDT::m_iSndNextSeqNo for each running socket
    sync::atomic<int32_t> m_iLastSchedMsgNo;

    // Used in Backup groups only. Keeps the snapshot of the rate
    // estimate taken from the current primary active socket in order
    // to be forcefully set to the newly activated member.
    CRateEstimator m_ActiveRateSnapshot;

    // Statistics
    struct Stats
    {
        // Stats state
        time_point tsActivateTime;   // Time when this group sent or received the first data packet
        time_point tsLastSampleTime; // Time reset when clearing stats

        stats::Metric<stats::BytesPackets> sent; // number of packets sent from the application
        stats::Metric<stats::BytesPackets> recv; // number of packets delivered from the group to the application
        stats::Metric<stats::BytesPackets> recvDrop; // number of packets dropped by the group receiver (not received from any member)
        stats::Metric<stats::BytesPackets> recvDiscard; // number of packets discarded as already delivered

        void init()
        {
            tsActivateTime = sync::steady_clock::time_point();
            tsLastSampleTime = sync::steady_clock::now();
            sent.reset();
            recv.reset();
            recvDrop.reset();
            recvDiscard.reset();
        }

        void reset()
        {
            tsLastSampleTime = sync::steady_clock::now();

            sent.resetTrace();
            recv.resetTrace();
            recvDrop.resetTrace();
            recvDiscard.resetTrace();
        }
    } m_stats;

    void updateAvgPayloadSize(int size)
    {
        if (m_iAvgPayloadSize == -1)
            m_iAvgPayloadSize = size;
        else
            m_iAvgPayloadSize = avg_iir<4>(m_iAvgPayloadSize, size);
    }

    int avgRcvPacketSize()
    {
        // In case when no packet has been received yet, but already notified
        // a dropped packet, its size will be SRT_LIVE_DEF_PLSIZE. It will be
        // the value most matching in the typical uses, although no matter what
        // value would be used here, each one would be wrong from some points
        // of view. This one is simply the best choice for typical uses of groups
        // provided that they are to be ued only for live mode.
        return m_iAvgPayloadSize == -1 ? SRT_LIVE_DEF_PLSIZE : m_iAvgPayloadSize;
    }

public:
    void bstatsSocket(CBytePerfMon* perf, bool clear);

    // Required after the call on newGroup on the listener side.
    // On the listener side the group is lazily created just before
    // accepting a new socket and therefore always open.
    // However, after creation it will be still waiting for being
    // extracted by the application in `srt_accept`, and until then
    // it stays as pending.
    void setOpenPending(SRTSOCKET lsn)
    {
        sync::ScopedLock lk (m_GroupLock);
        m_bOpened = true;
        m_PendingListeners.push_back(lsn);
    }

    bool isClosing() const
    {
        return m_bClosing;
    }

    void updatePending(SRTSOCKET lsn)
    {
        sync::ScopedLock lk (m_GroupLock);

        // This is called when the group has been already created at
        // the listener side as mirror, and now whether it's still in
        // the pending mode or it's already accepted, is recognized
        // by that there is anything in the pending list.
        //
        // When this group is first created, it gets called setOpenPending,
        // which always adds at least one listener to the list. This here
        // is called either after the first setOpenPending for any next
        // pending socket, while the group wasn't yet accepted, or after
        // the group was accepted, in which case this list is empty.

        if (!m_PendingListeners.empty())
        {
            m_PendingListeners.push_back(lsn);
        }
    }

    std::string CONID() const
    {
#if HVU_ENABLE_LOGGING
        std::ostringstream os;
        os << "$" << int(m_GroupID) << ":";
        return os.str();
#else
        return "";
#endif
    }

    int checkLazySpawnTsbPdThread();
    CRcvBuffer::InsertInfo addDataUnit(int32_t muxid, CUDTSocket* msock, CRcvBuffer::UnitHandle& u, CUDT::loss_seqs_t&, CUDT::loss_seqs_t& w_filter_loss_seqs, bool&);

    SRT_TSA_NEEDS_LOCKED(m_RcvBufferLock)
    bool checkPacketArrivalLoss(SocketData* member, const CPacket& rpkt, CUDT::loss_seqs_t&);

    SRT_TSA_NEEDS_LOCKED(m_RcvBufferLock)
    bool checkMultilinkLoss(const CPacket& rpkt, CUDT::loss_seqs_t&);

    SRT_TSA_NEEDS_LOCKED(m_RcvBufferLock)
    int rcvDropTooLateUpTo(int32_t seqno);
    void synchronizeLoss(int32_t seqno);
    void addGroupDriftSample(uint32_t timestamp, const time_point& tsArrival, int rtt);
    bool getFirstNoncontSequence(int32_t& w_seq, std::string& w_log_reason);

    bool applyGroupTime(time_point& w_start_time, time_point& w_peer_start_time)
    {
        using sync::is_zero;
        using srt::logging::gmlog;

        if (is_zero(m_tsStartTime))
        {
            // The first socket, defines the group time for the whole group.
            m_tsStartTime        = w_start_time;
            m_tsRcvPeerStartTime = w_peer_start_time;
            return true;
        }

        // Sanity check. This should never happen, fix the bug if found!
        if (is_zero(m_tsRcvPeerStartTime))
        {
            LOGC(gmlog.Error, log << "IPE: only StartTime is set, RcvPeerStartTime still 0!");
            // Kinda fallback, but that's not too safe.
            m_tsRcvPeerStartTime = w_peer_start_time;
        }

        // The redundant connection, derive the times
        w_start_time      = m_tsStartTime;
        w_peer_start_time = m_tsRcvPeerStartTime;

        return false;
    }

    SRT_TSA_NEEDS_LOCKED(m_GroupLock)
    bool applyGroupSequences(SRTSOCKET, int32_t& w_snd_isn, int32_t& w_rcv_isn);

    void updateLatestRcv(CUDTSocket*);

    void getMemberSockets(std::set<SRTSOCKET>&) const;

    SRT_ATR_NODISCARD bool updateSendPacketUnique_LOCKED(int32_t single_seq);

    SRT_TSA_NEEDS_LOCKED(m_RcvBufferLock)
    time_point getPktTsbPdTime(uint32_t usPktTimestamp) const
    {
        return m_pRcvBuffer->getPktTsbPdTime(usPktTimestamp);
    }

    // Property accessors
    SRTU_PROPERTY_RW_CHAIN(CUDTGroup, SRTSOCKET, id, m_GroupID);
    SRTU_PROPERTY_RW_CHAIN(CUDTGroup, SRTSOCKET, peerid, m_PeerGroupID);
    SRTU_PROPERTY_RW_CHAIN(CUDTGroup, uint64_t, peerInstanceID, m_uPeerInstanceID);
    SRTU_PROPERTY_RW_CHAIN(CUDTGroup, SRT_GROUP_TYPE, type, m_type);
    SRTU_PROPERTY_RW_CHAIN(CUDTGroup, int32_t, currentSchedSequence, m_iLastSchedSeqNo);
    SRTU_PROPERTY_RRW(std::set<int>&, epollset, m_sPollID);
    SRTU_PROPERTY_RW_CHAIN(CUDTGroup, int64_t, latency_us, m_iTsbPdDelay_us);
    SRTU_PROPERTY_RO(bool, closing, m_bClosing);

    SRT_TSA_NEEDS_LOCKED(m_RcvBufferLock) // RO provides only one getter method
    SRTU_PROPERTY_RO(int32_t, getOldestRcvSeqNo, m_pRcvBuffer->getStartSeqNo());
};

} // namespace srt

#endif // INC_SRT_GROUP_H
