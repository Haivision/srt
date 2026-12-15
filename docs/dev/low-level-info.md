# Low Level Information for the SRT project

## Introduction

This document contains information on various topics related to
the SRT source code, including descriptions of some cross-source analysis that would
not be obvious for a source code reviewer. It's not a complete documentation of
anything, rather a collection of various kind of information retrieved during
development and even reverse engineering.

## Mutex locking

This section declares the rules for mutex locking in SRT: which mutex
protects what, in which order mutexes may be nested, and which known places
still deviate from the rules.

The same rules are expressed in the source code by the `SRT_TSA_*` macros
(see `srtcore/srt_attr_defs.h`), which Clang Thread Safety Analysis checks
at compile time. **The annotations in the code are authoritative**; this
document mirrors them for easier access and adds what the annotations can't
express (rationale, existence guarding, known exceptions). If you find a
difference between them, the code wins and this document must be fixed.

### Data structures

The overall structure of the object database, involving sockets, groups
and multiplexers, is as follows (pseudo-language):

```
CUDTUnited (singleton) {
     MAP<SRTSOCKET, CUDTSocket*> m_Sockets;
     MAP<SRTSOCKET, CUDTSocket*> m_ClosedSockets;
     MAP<SRTSOCKET, CUDTGroup*>  m_Groups;          // bonding only
     MAP<SRTSOCKET, CUDTGroup*>  m_ClosedGroups;    // bonding only
     MAP<int, CMultiplexer>      m_mMultiplexer;
     MAP<int64_t, SET<SRTSOCKET>> m_PeerRec;
     MAP<SRTSOCKET, CloseInfo>   m_ClosedDatabase;
}

CUDTSocket {
     CUDT m_UDT;
     MAP<SRTSOCKET, sockaddr_any> m_QueuedSockets;  // listener: not yet accepted
}

CUDTGroup {
     type SocketData { CUDTSocket* ps; SRTSOCKET id; int state; ... }
     CONTAINER<SocketData> m_Group;
}

CMultiplexer {
     CChannel, CSndQueue, CRcvQueue;
     LIST<SocketHolder> m_Sockets;  + id map, update order, peer map
     LIST<CRL> m_lRendezvousID;     // connecting (caller/rendezvous) sockets
     CSendOrderList                 // inside CSndQueue
}
```

Dead sockets (either closed manually or broken after connection) are
moved first from `m_Sockets` to `m_ClosedSockets`. The GC thread will take
care to delete them physically after making sure all inside facilities
do not contain any remaining data of interest and the socket is not busy
(see [Existence guarding](#existence-guarding)).

Groups may only be manually closed, however a closed group is moved
to `m_ClosedGroups`. The GC thread will take care to delete them, as long
as their busy counter is 0. Every call to an API function (as well as
TSBPD thread) increases the busy counter in the beginning and decreases
it upon exit. A group may be closed in one thread and still being used in
another. The group will persist up to the time when the current API function
using it exits and decreases the busy counter back to 0.

A multiplexer is deleted when its last socket is unbound from it.

### Rules

#### Lock order

The following list is one total order that is consistent with all the
declared lock orders. A mutex may only be locked while holding mutexes
that are **above** it in this list. Mutexes that are adjacent here but
have no declared order between them (see the [mutex table](#mutex-table))
are not known to be ever nested; the list just has to put them somewhere.

1. `CUDTUnited::m_InitLock`
2. `CUDTUnited::m_GCStartLock`
3. `CUDTUnited::m_GCStopLock` (held by the GC thread through the whole cycle)
4. `CUDTSocket::m_ControlLock`
5. `CUDT::m_ConnectionLock`
6. `CUDT::m_RcvTsbPdStartupLock`
7. **`CUDTUnited::m_GlobControlLock`**
8. `CUDTUnited::m_IDLock`
9. `CUDTSocket::m_AcceptLock`
10. `CUDTGroup::m_GroupLock` (bonding only)
11. `CUDT::m_SendLock`
12. `CUDT::m_RecvLock`
13. `CUDT::m_RecvAckLock`
14. `CUDT::m_RcvBufferLock`
15. `CUDT::m_RcvLossLock`
16. `CMultiplexer::m_SocketsLock`
17. `CPacketUnitPool::m_LowerLock`
18. Leaf locks (no other mutex may be locked while holding them):
    `CUDTUnited::m_PeerRecLock`, `CUDTUnited::m_ClosedDatabaseLock`,
    `CUDT::m_StatsLock`, `CUDT::m_SendBlockLock`, `CEPoll::m_EPollLock`,
    `CCache::m_Lock`, `CCryptoControl::m_mtxLock`, `CSndBuffer::m_BufLock`,
    `SendScheduler::m_Lock`, `CRcvQueue::m_BufferLock`,
    `CPacketUnitPool::m_UpperLock`, `CUDTGroup::m_SndLastSeqLock`

In a sketch, the part around the central `m_GlobControlLock` (also kept
as a comment next to its declaration in `api.h`):

```
CUDTSocket::m_ControlLock -> CUDT::m_ConnectionLock -> m_GlobControlLock
CUDT::m_RcvTsbPdStartupLock -> m_GlobControlLock

m_GlobControlLock -> CUDTUnited::m_IDLock
                  -> CUDTUnited::m_PeerRecLock
                  -> CUDTUnited::m_ClosedDatabaseLock
                  -> CUDTSocket::m_AcceptLock
                  -> CUDTGroup::m_GroupLock
                  -> CUDT::m_RcvBufferLock
                  -> CMultiplexer::m_SocketsLock

CUDT::m_ConnectionLock -> m_SendLock -> m_RecvLock -> m_RcvBufferLock
                                     -> m_RecvAckLock
CUDT::m_RcvBufferLock -> m_RcvLossLock -> m_StatsLock
```

Note that the order between mutexes of the same class applies also when
they belong to **different objects**: for example, a group sending
function holds `CUDTGroup::m_GroupLock` and calls `sendmsg2()` on a
member socket, which takes that socket's `CUDT::m_SendLock`. The
`CRcvQueue::m_pListener` lock is a special case, see
[m_pListener and m_ConnectionLock](#crcvqueuem_plistener-and-cudtm_connectionlock).

#### Rules for `m_GlobControlLock`

`CUDTUnited::m_GlobControlLock` is a shared mutex (`sync::SharedMutex`):

* **Shared** (`SharedLock`) for lookups in the containers it guards and
  for existence pinning of the found objects (see
  [Existence guarding](#existence-guarding)). Functions that need it are
  annotated `SRT_TSA_NEEDS_LOCKED_SHARED(m_GlobControlLock)` and usually
  have the `_LOCKED` suffix (`locateSocket_LOCKED`,
  `locateMultiplexer_LOCKED`, `generateSocketID_LOCKED`).
* **Exclusive** (`ExclusiveLock`) for any modification of any container it
  guards (inserting, erasing, moving between the open and closed
  containers). Functions that need it are annotated
  `SRT_TSA_NEEDS_LOCKED(m_GlobControlLock)` (`swipeSocket_LOCKED`,
  `addGroup`, `deleteGroup_LOCKED`, `checkRemoveMux`, `findSuitableMuxer`,
  `tryRemoveClosedSocket`, `tryUnbindClosedSocket`, `recordCloseReason`
  (which keeps the socket valid with it, while `m_ClosedDatabase` itself has
  its own lock), `closeLeakyAcceptSockets`, ...).
* Functions that lock it themselves are annotated
  `SRT_TSA_NEEDS_NONLOCKED(m_GlobControlLock)` (`locateSocket`,
  `generateSocketID`, `locateAcquireGroup`, `deleteGroup`,
  `closeEmptyGroups`, ...).
* **Never wait while holding it**: no condition variable waits, no
  blocking I/O, no thread joining, no calls that may block on
  per-socket activity (such as `CUDTSocket::closeInternal()`). Where such
  a call is needed in a section that holds it, the lock must be released
  around the call (see [Unlock windows](#unlock-windows)).

#### No heavy work under `m_GlobControlLock`

The target principle is that no heavy objects (sockets, groups,
multiplexers and their threads) are constructed or destroyed while
`m_GlobControlLock` is held; the object should be created before and
inserted under the lock, or removed under the lock and deleted after.
New code must follow this principle. The current code still violates it in
the following places (known exceptions, to be fixed):

* `CUDTUnited::updateMux` creates a new `CMultiplexer` (with its channel and
  worker threads, `CMultiplexer::configure`) under exclusive
  `m_GlobControlLock`; on failure it also erases (destroys) it there.
* `CUDTUnited::checkBrokenSockets` (GC) `delete`s closed groups under
  exclusive `m_GlobControlLock`.
* `CUDTUnited::tryRemoveClosedSocket` `delete`s the socket after relocking
  `m_GlobControlLock` (the blocking part, `closeInternal`, is already done in
  an unlock window).
* `CUDTUnited::checkRemoveMux` erases the multiplexer from `m_mMultiplexer`,
  which destroys the `CMultiplexer` object, under `m_GlobControlLock` (the
  threads are already stopped in an unlock window).

#### Known order violations

* `CUDTUnited::closeLeakyAcceptSockets` (called from `tryRemoveClosedSocket`
  under exclusive `m_GlobControlLock`, with the listener's `m_AcceptLock`
  locked) calls `CUDTSocket::breakSocket_LOCKED` on every not yet accepted
  socket, which calls `CUDT::closeEntity`, which locks that socket's
  `m_ConnectionLock` (and further `m_SendLock`, `m_RecvLock`,
  `m_RcvBufferLock`). This is the reverse of the declared
  `m_ConnectionLock -> m_GlobControlLock` order; Clang TSA doesn't catch it
  because `closeEntity` locks the mutexes of a different object than the
  one known in the caller. It is believed not to deadlock in practice
  because a socket that is still in the listener's accept queue isn't
  accessible to the application yet, but it is a violation to be fixed.

### Mutex table

Columns:

* **Protects**: the fields protected by the mutex. Fields marked with `*`
  are annotated with `SRT_TSA_GUARDED_BY` / `SRT_TSA_PT_GUARDED_BY`.
* **After** / **Before**: declared orders (`SRT_TSA_LOCK_ORDERS_AFTER` /
  `SRT_TSA_LOCK_ORDERS_BEFORE`, including the `cannot verify` remarks).
  "LEAF" means no other mutex may be locked under it.
* **Usage**: how it is locked; shared/exclusive for shared mutexes, the
  associated condition variable if any.
* **Unlock windows**: places that temporarily release it while
  conceptually holding it (see [Unlock windows](#unlock-windows)).

| Owner | Mutex | Protects | After | Before | Usage | Unlock windows |
|---|---|---|---|---|---|---|
| `CUDTUnited` | `m_InitLock` | `m_iInstanceCount`\*, `m_bGCStatus`\*, `m_GCThread`\* | – | `m_GCStartLock` (not annotated) | `startup`/`cleanup`, `newSocket` (after glob is released) | – |
| `CUDTUnited` | `m_GCStartLock` | GC thread start/stop | `m_InitLock` | `m_GCStopLock` (not annotated) | `startGarbageCollector`, `stopGarbageCollector` | – |
| `CUDTUnited` | `m_GCStopLock` | `m_bGCClosing` (atomic) signalling | `m_GCStartLock` | `m_GlobControlLock` (not annotated) | with `m_GCStopCond`; held by the GC thread through the whole cycle | released while waiting on `m_GCStopCond` |
| `CUDTSocket` | `m_ControlLock` | control operations on the socket (bind/connect/listen/close); `m_Status` (atomic, commented guard) | – | `m_GlobControlLock` (cannot verify), `CUDT::m_ConnectionLock` | exclusive; held through the whole blocking `connect` | – |
| `CUDT` | `m_ConnectionLock` | `m_ConnReq`, `m_ConnRes`, connection state and handshake processing | `CUDTSocket::m_ControlLock` | `m_GlobControlLock` (cannot verify), `m_SendLock` | exclusive | `startConnect` releases it before the blocking wait |
| `CUDT` | `m_RcvTsbPdStartupLock` | `m_RcvTsbPdThread`\* | – | `m_GlobControlLock` (cannot verify) | `checkLazySpawnTsbPdThread` takes glob (shared) under it | – |
| `CUDTUnited` | **`m_GlobControlLock`** | `m_Sockets`\*, `m_ClosedSockets`\*, `m_Groups`\*, `m_ClosedGroups`\*, `m_mMultiplexer`\*, `m_pCache`\* (pointer only); existence of `CUDTSocket`, `CUDTGroup`, `CMultiplexer` objects | `CUDTSocket::m_ControlLock`, `CUDT::m_ConnectionLock`, `CUDT::m_RcvTsbPdStartupLock` | `m_IDLock`, `m_PeerRecLock`, `m_ClosedDatabaseLock`, `CUDTSocket::m_AcceptLock`, `CUDTGroup::m_GroupLock`, `CUDT::m_RcvBufferLock`, `CMultiplexer::m_SocketsLock` | `SharedMutex`: shared for lookup/pinning, exclusive for container modification | `tryRemoveClosedSocket` (around `closeInternal`), `checkRemoveMux` (around `stopWorkers`) |
| `CUDTUnited` | `m_IDLock` | `m_SocketIDGenerator`\*, `m_SocketIDGenerator_init`\* | `m_GlobControlLock` | – | taken in `generateSocketID_LOCKED` under shared glob | – |
| `CUDTUnited` | `m_PeerRecLock` | `m_PeerRec`\* | `m_GlobControlLock` | LEAF | nested under glob: shared in `locatePeer` (needed to resolve the IDs through `m_Sockets`), exclusive in `newConnection` (insert) and `tryRemoveClosedSocket` (erase) | – |
| `CUDTUnited` | `m_ClosedDatabaseLock` | `m_ClosedDatabase`\* | `m_GlobControlLock` | LEAF | nested under glob: shared in `getCloseReason` (fallback after `m_Sockets` and `m_ClosedSockets`), exclusive in `recordCloseReason` (from `close` and `checkBrokenSockets`); alone (no glob) in `checkTemporaryDatabases` | – |
| `CUDTSocket` | `m_AcceptLock` | `m_QueuedSockets` | `m_GlobControlLock` (cannot verify) | – | with `m_AcceptCond` (`srt_accept` waits) | released while waiting on `m_AcceptCond` |
| `CUDTGroup` | `m_GroupLock` | `m_Group` container and group state; accessed from outside via `exp_groupLock()` | `m_GlobControlLock` (cannot verify) | (member socket locks, not annotated) | exclusive; `UniqueLock` in group send/recv | `InvertedLock` in group send/recv (`sendBroadcast`, `sendBackup`, `recv`, `send_CloseBrokenSockets`, ...) around `swait` and to lock glob |
| `CUDTGroup` | `m_RcvDataLock` | group receiver signalling | (not annotated) | (not annotated) | with `m_RcvDataCond` / `m_RcvTsbPdCond` | released while waiting |
| `CUDTGroup` | `m_RcvBufferLock` | `m_pRcvBuffer`\* (pointee) | (not annotated; taken under `m_GroupLock`) | – | exclusive | – |
| `CUDTGroup` | `m_SndLastSeqLock` | last sent sequence | – | LEAF | – | – |
| `CUDT` | `m_SendLock` | `srt_send*` call serialization | `m_ConnectionLock` | `m_RecvLock`, `m_RecvAckLock` | exclusive | – |
| `CUDT` | `m_RecvLock` | `srt_recv*` call serialization, TSBPD drift updates | `m_SendLock` | `m_RcvBufferLock` | with `m_RecvDataCond`, `m_RcvTsbPdCond` | released while waiting |
| `CUDT` | `m_RecvAckLock` | `m_iFlowWindowSize`\*, `m_tsLastRspTime`\*, `m_iSndLastAck`\*, `m_iSndCurrSeqNo`\*, `m_iReXmitCount`\* | `m_SendLock` | – | exclusive | – |
| `CUDT` | `m_RcvBufferLock` | `m_pRcvBuffer`\* (pointee) | `m_RecvLock`, `m_GlobControlLock` (cannot verify) | `m_RcvLossLock` | exclusive | `sendCtrlAck`: `InvertedLock` to take glob (shared) |
| `CUDT` | `m_RcvLossLock` | `m_pRcvLossList`\* (pointee), `m_FreshLoss`\* | `m_RcvBufferLock` | `m_StatsLock` | exclusive | – |
| `CMultiplexer` | `m_SocketsLock` | `m_Sockets`, `m_SocketMap`, `m_UpdateOrderList`, `m_RevPeerMap`, `m_lRendezvousID`, the send order list (as `CSendOrderList::m_ExternLock`) | `m_GlobControlLock` (cannot verify) | – | exclusive; with `CSendOrderList::m_ListCond` | released while the send worker waits on `m_ListCond` |
| `CRcvQueue` | `m_pListener` (`CSharedObjectPtr<CUDT>`) | the listener pointer | see [below](#crcvqueuem_plistener-and-cudtm_connectionlock) | | shared by the receiver worker while processing a connection request; exclusive in `setListener`/`removeListener` | – |
| `CRcvQueue` | `m_BufferLock` | `m_mBuffer` (not annotated, see notes) | – | LEAF | with `m_BufferCond` | – |
| `CPacketUnitPool` | `m_LowerLock` | `m_RecycledUnits`\* | – | `m_UpperLock` | – | – |
| `CPacketUnitPool` | `m_UpperLock` | `m_Series`\* | `m_LowerLock` | LEAF | – | – |
| `CUDT` | `m_StatsLock` | statistics | `m_RcvLossLock` | LEAF | – | – |
| `CUDT` | `m_SendBlockLock` | – | – | LEAF | with `m_SendBlockCond` (blocking send/connect) | released while waiting |
| `CEPoll` | `m_EPollLock` | all epoll containers, `m_iIDSeed` | – | LEAF | – | – |
| `CEPoll` | `m_SeedLock` | UNUSED | | | | |
| `CCache` | `m_Lock` | cache contents | – | LEAF | – | – |
| `CCryptoControl` | `m_mtxLock` | crypto control state | – | LEAF | – | – |
| `CSndBuffer` | `m_BufLock` | sender buffer | – | LEAF | – | – |
| `SendScheduler` | `m_Lock` | scheduler state | – | LEAF | – | – |

Notes:

* `CEPoll::m_SeedLock` is unused; `m_iIDSeed` is actually protected by
  `m_EPollLock`.
* `CRcvQueue::m_mBuffer` is protected by `m_BufferLock`, but it can't be
  annotated with `SRT_TSA_GUARDED_BY` because `CUniqueSync` (used in
  `storePktClone`) is not TSA-aware.
* Mutexes not yet covered by annotations, all used as local leaf locks:
  `CPktTimeWindow::m_lockPktWindow` and `m_lockProbeWindow` (`window.h`),
  `PacketFilter::m_SenderLock` (`packetfilter.h`),
  `CTsbpdTime::m_mtxRW` (`tsbpd_time.h`).

### Unlock windows

Some sections conceptually hold a mutex, but release it temporarily to
call something that must not run under it. After such a window,
everything that was checked before it must be considered potentially
changed and rechecked.

* `CUDTUnited::tryRemoveClosedSocket` (GC, exclusive glob) unlocks
  `m_GlobControlLock` around `CUDTSocket::closeInternal()`, because that
  call locks `CUDT::m_ConnectionLock` (ordered before glob) and may block.
  The socket is kept alive during that time because it is already in
  `m_ClosedSockets` and only the GC thread deletes from there.
* `CUDTUnited::checkRemoveMux` reserves the multiplexer for disposal
  (`reserveDisposal`), then unlocks `m_GlobControlLock` around
  `CMultiplexer::stopWorkers()` (thread join), and relocks it to erase the
  multiplexer.
* `CUDTGroup` sending and receiving functions use `InvertedLock` on their
  `UniqueLock` of `m_GroupLock`: around `CEPoll::swait()` (blocking waits),
  and where `m_GlobControlLock` must be locked (which can't be done under
  `m_GroupLock`), after which `m_GroupLock` is relocked under it.
* `CUDT::sendCtrlAck` uses `InvertedLock` on `m_RcvBufferLock` to take
  shared `m_GlobControlLock` (for updating the group) and `m_RecvLock`.
* `CUDT::startConnect` releases `m_ConnectionLock` before waiting for the
  connection in blocking mode.

### Existence guarding

Besides protecting the containers, `m_GlobControlLock` guards the
**existence** of the objects kept in them: objects are only deleted
under exclusive `m_GlobControlLock`, so holding it (even shared) pins
them. This is how pointers obtained from the containers may be used:

* `CUDTSocket*` from `locateSocket_LOCKED()` is valid as long as
  `m_GlobControlLock` is held. `locateSocket()` (which locks it itself)
  returns a pointer that is only valid for as long as the socket can't be
  deleted for other reasons (in practice: in the API call that the user
  makes on that socket, as the socket is only deleted by GC after a delay).
  To keep a socket beyond the lock, acquire it: `SocketKeeper`
  (`CUDT::keep`, `SOCKET_KEEP`) increases its busy counter under the
  shared lock; GC doesn't delete a socket that `isStillBusy()`.
* `CUDTSocket*` held by a multiplexer: the send worker takes the socket
  from the send order list under `CMultiplexer::m_SocketsLock` and pins it
  by `CUDT::keep_noacquire` (busy counter); a socket is not deleted before
  it is removed from the multiplexer, which needs `m_SocketsLock`.
* `CUDTGroup*`: either hold `m_GlobControlLock`, or use `GroupKeeper`
  (`locateAcquireGroup`), which takes shared `m_GlobControlLock` and
  `m_GroupLock` to increase the group's busy counter (`apiAcquire`), and
  releases it in the destructor (under `m_GroupLock`). The group of a socket
  (`CUDTSocket::m_GroupOf`) may only be dereferenced under
  `m_GlobControlLock` (it is reset by `removeFromGroup`, called under
  exclusive glob).
* `CMultiplexer*` from `locateMultiplexer_LOCKED()` is valid as long as
  `m_GlobControlLock` is held. A socket bound to a multiplexer
  (`CUDT::m_pMuxer`) keeps it alive, as the multiplexer is only deleted
  when it has no more sockets.
* `CUDTUnited::m_pCache`: the pointer is guarded by `m_GlobControlLock`, the
  contents by `CCache::m_Lock`.

### Call flows

The flows below show the locking in the most important paths. They are
verified against the code at the time of writing, but they are only
illustrations; the annotations and the code are authoritative. Notation:
`[L m]` means the mutex is locked in that scope; `[SL m]`/`[XL m]` mean
the shared/exclusive lock of a shared mutex; `[UNL m]` is an unlock window.

#### Socket creation

```
CUDTUnited::newSocket
    new CUDTSocket                       (no locks)
    generateSocketID
        [SL m_GlobControlLock]
            generateSocketID_LOCKED  [L m_IDLock]
    [XL m_GlobControlLock]  -> insert to m_Sockets
    [L m_InitLock] -> startGarbageCollector [L m_GCStartLock]
```

`CUDT::createGroup`: `[XL m_GlobControlLock]` -> `newGroup` ->
`generateSocketID_LOCKED [L m_IDLock]`, `addGroup`.

#### Binding

```
CUDTUnited::bind
    [L s->m_ControlLock]
        bindSocketToMuxer
            CUDT::open  [L m_ConnectionLock] -> clearData [L m_StatsLock]
            updateMux  [XL m_GlobControlLock]
                findSuitableMuxer / create CMultiplexer (known exception)
                installMuxer -> CMultiplexer::addSocket [L m_SocketsLock]
```

#### Listening

```
CUDTUnited::listen
    locateSocket  [SL m_GlobControlLock] (released)
    [L s->m_ControlLock]
        CUDT::setListenState
            CRcvQueue::setListener  [XL m_pListener]
```

#### Connecting (caller)

```
CUDTUnited::connectIn
    [L s->m_ControlLock]  (held through the whole blocking connect)
        bindSocketToMuxer (if not bound; see Binding)
        CUDT::startConnect
            registerConnector -> CMultiplexer::registerCRL [L m_SocketsLock]
            [L m_ConnectionLock]
                ... send the first handshake
            [UNL m_ConnectionLock]
            (blocking mode) wait on m_SendBlockCond [L m_SendBlockLock]
```

`CUDTUnited::groupConnect` (bonding): `setOpt` on the new member
(`m_ConnectionLock`, `m_SendLock`, `m_RecvLock`), `[XL m_GlobControlLock]`
to add the member to the group (`m_GroupLock`), then `connectIn` as above;
after it, `[L ns->m_ControlLock]` -> `[L m_GroupLock]`.

Response processing happens in the receiver worker:

```
CRcvQueue::updateConnStatus
    CMultiplexer::qualifyToHandleRID  [L m_SocketsLock] (collects only)
    CUDT::processAsyncConnectRequest  [L m_ConnectionLock]
    ...
CUDT::processAsyncConnectResponse  [L m_ConnectionLock]
    processConnectResponse -> postConnect -> interpretSrtHandshake
        [IF group extension] interpretGroup
            initiator: [SL m_GlobControlLock] -> [L m_GroupLock]
            responder: [XL m_GlobControlLock] -> makeMePeerOf [L m_GroupLock]
```

#### Accepting (listener)

```
CRcvQueue::worker_ProcessConnectionRequest
    [SL m_pListener]
        CUDT::processConnectRequest (listener)
            CUDTUnited::newConnection
                locateSocket  [SL m_GlobControlLock] (released)
                locatePeer  [SL m_GlobControlLock] -> [L m_PeerRecLock] (released)
                [L ls->m_AcceptLock] (backlog check, broken-socket cleanup)
                [L ls->m_ConnectionLock] -> new CUDTSocket(*ls)
                generateSocketID  (see Socket creation)
                [XL m_GlobControlLock] -> insert to m_Sockets
                accept hook (no locks)
                ns CUDT::open  [L ns m_ConnectionLock]
                updateListenerMux  [XL m_GlobControlLock]
                    installMuxer -> addSocket [L m_SocketsLock]
                ns CUDT::acceptAndRespond  [L ns m_ConnectionLock]
                    interpretSrtHandshake -> interpretGroup (see above)
                    synchronizeWithGroup  [L m_GroupLock]
                [XL m_GlobControlLock]
                    m_PeerRec insert  [L m_PeerRecLock]
                    (bonding) [L m_GroupLock] -> epoll_add_usock [L m_EPollLock]
                [L ls->m_AcceptLock] -> queue the socket
                CEPoll::update_events  [L m_EPollLock]
                notify m_AcceptCond  [L ls->m_AcceptLock]
                [IF rollback]
                    ns closeInternal  (no glob; see Closing)
                    [XL m_GlobControlLock]
                        removeFromGroup [L m_GroupLock], wipe_usock [L m_EPollLock],
                        swipeSocket_LOCKED
```

#### Closing

```
CUDTUnited::close
    (try-lock loop on s->m_ControlLock, interrupting a connecting socket)
    [L s->m_ControlLock]
    LISTENER:
        breakNonAcceptedSockets  [L m_AcceptLock], then SOCKET_KEEP each
        CUDT::notListening -> removeListener [XL m_pListener]
        [XL m_GlobControlLock]
            swipeSocket_LOCKED
            tryUnbindClosedSocket -> CMultiplexer::deleteSocket [L m_SocketsLock]
            checkRemoveMux  (may [UNL m_GlobControlLock] for stopWorkers)
        notify m_AcceptCond  [L m_AcceptLock]
    OTHER:
        closeInternal  (no glob; may block)
            CUDT::closeEntity
                removeSender [L m_SocketsLock]
                wipe_usock [L m_EPollLock]
                [L m_ConnectionLock]
                    removeListener/removeConnector, send SHUTDOWN,
                    m_pCache->update [L CCache::m_Lock]
                    [L m_SendLock] -> [L m_RecvLock] -> [L m_RcvBufferLock]
        [XL m_GlobControlLock]
            removeFromGroup [L m_GroupLock], recordCloseReason [L m_ClosedDatabaseLock],
            wipe_usock [L m_EPollLock], swipeSocket_LOCKED,
            tryUnbindClosedSocket, checkRemoveMux
    (synchronous close) wait for the GC using CGlobEvent, with
        [SL m_GlobControlLock] only for checking
```

#### Garbage collection

```
CUDTUnited::garbageCollect (GC thread)
    [L m_GCStopLock]  (released while waiting on m_GCStopCond)
        checkBrokenSockets
            [XL m_GlobControlLock]
                delete closed groups (known exception)
                broken sockets: [L m_RcvBufferLock], removeFromGroup [L m_GroupLock],
                    recordCloseReason [L m_ClosedDatabaseLock], listener's [L m_AcceptLock]
                tryRemoveClosedSocket
                    closeLeakyAcceptSockets [L m_AcceptLock]
                        breakSocket_LOCKED -> closeEntity (known violation)
                    m_PeerRec cleanup  [L m_PeerRecLock]
                    [UNL m_GlobControlLock] closeInternal
                    delete socket (known exception)
                checkRemoveMux
                    reserveDisposal
                    [UNL m_GlobControlLock] stopWorkers
                    erase multiplexer (known exception)
        checkTemporaryDatabases  [L m_ClosedDatabaseLock] (no glob)
        (closing) closeEmptyGroups: [SL m_GlobControlLock] -> [L m_GroupLock];
                  close() outside the lock
```

#### Data path

* Sending: `CUDT::sendmsg2` `[L m_SendLock]` -> `[L m_RecvAckLock]`,
  `[L m_SendBlockLock]` (blocking wait), `[L m_StatsLock]`; scheduling into
  the multiplexer locks `m_SocketsLock`.
* Send worker: `CSndQueue::workerSendOrder` `[L m_SocketsLock]` (released
  while waiting on `m_ListCond`), pins the socket by `keep_noacquire`, and
  calls `CUDT::packData` (`[L m_ConnectionLock]`, `[L m_StatsLock]`) outside
  `m_SocketsLock`.
* Receiving: `CUDT::processData` -> `checkLazySpawnTsbPdThread`
  `[L m_RcvTsbPdStartupLock]` -> (group) `[SL m_GlobControlLock]`; packet
  insertion `[L m_RcvBufferLock]` -> `[L m_RcvLossLock]` -> `[L m_StatsLock]`.
* Group sending: `[L m_GroupLock]` -> member `sendmsg2` (`m_SendLock`),
  with `InvertedLock` windows as described in
  [Unlock windows](#unlock-windows).

### CRcvQueue::m_pListener and CUDT::m_ConnectionLock

**NOTE**: There is a potential of reporting a deadlock (for example by
TSan) due to lock inversion between `CRcvQueue::m_pListener` (formerly
`CRcvQueue::m_LSLock`) and `CUDT::m_ConnectionLock`. This is false.

The CRcvQueue object is a part of CMultiplexer, which is shared between
sockets, and it is definitely shared between the listener socket and the
accepted socket spawned off it. There are two scenarios that seem to be in
conflict:

1. Setting a new listener on the multiplexer by calling `srt_listen()`, or
removing the listener from the multiplexer by calling `srt_close()` on
the listener socket. `CUDT::closeEntity` does it under `m_ConnectionLock`
of the listener socket, and then `CRcvQueue::removeListener` locks
`m_pListener` exclusively.

2. Processing the new connection from the incoming connection request in
`CUDT::processConnectRequest`. It is called under the shared lock of
`m_pListener`. Inside it calls `CUDT::open` and `CUDT::acceptAndRespond`,
which lock `m_ConnectionLock`.

However, the methods that lock `m_ConnectionLock` in the second scenario
are called for the **newly created socket** that is about to be reported
as accepted from `srt_accept()`, **not the listener socket**. A conflict
would be possible only if `srt_listen()` or `srt_close()` was called on that
new socket while it is being processed, but this socket isn't accessible
to the application until this processing is finished. (In the listener
callback, it is the listener socket ID that is passed, and calling
`srt_listen()` on a socket that is already connected is rejected anyway.)

Similarly, `m_GlobControlLock` and `m_pListener` may be reported as
inverted: the receiver worker takes `m_pListener` shared and then
`m_GlobControlLock` (in `newConnection`), while `removeListener` may be
called under `m_GlobControlLock` (from `breakSocket_LOCKED` in GC). Both
locks in the worker are shared, and the exclusive lock of `m_pListener`
in `removeListener` doesn't wait for anything that the worker would hold,
so this can't deadlock. See the comments in `CUDTUnited::newConnection` and
`CRcvQueue::removeListener`.

### Keeping in sync

Any change that adds or removes a mutex, changes what it protects, or
changes an `SRT_TSA_*` lock order annotation must update the
[lock order](#lock-order) list and the [mutex table](#mutex-table) in this
document in the same pull request. The same applies to new unlock windows,
new known exceptions, and fixing the existing ones (remove them from the
lists here).

#### Orders that Clang can't verify

Clang TSA can only refer to a mutex of another class in
`SRT_TSA_LOCK_ORDERS_BEFORE`/`AFTER` if that class is complete at that
point. Therefore the cross-class orders are declared on one side only,
normally on `CUDTUnited::m_GlobControlLock` in `api.h`, where all the
involved classes are complete. The other side carries a comment of this
form, so that the order is visible at both mutexes:

```
// SRT_TSA_ORDER(cannot verify): SRT_TSA_LOCK_ORDERS_AFTER(CUDTUnited::m_GlobControlLock)
// reason: CUDTUnited is incomplete here; checked by the reverse annotation on CUDTUnited::m_GlobControlLock.
mutable sync::Mutex m_GroupLock;
```

When adding such an order, add the real annotation on the side where it can
be checked, and this remark with the reason on the other side.

Things that TSA can't check and that must be preserved by review:
locking mutexes of two different objects of the same class (such as
listener and accepted socket), locking through references and pointers
that TSA can't resolve (such as `exp_groupLock()`, or
`CSendOrderList::m_ExternLock` being `CMultiplexer::m_SocketsLock`), and
`CUniqueSync`-based locking.

#### Running the check

The annotations are effective only when compiling with Clang with the
SRT's own threading implementation (with `ENABLE_STDCXX_SYNC=ON` the
`ScopedLock` is a plain `std::lock_guard` that isn't annotated):

```
cmake <srt-source> -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang \
    -DENABLE_CLANG_TSA=ON -DENABLE_STDCXX_SYNC=OFF -DENABLE_BONDING=ON
make
```

This adds `-Wthread-safety -Wthread-safety-beta`. Compare the warnings
before and after your change; a change must not introduce new warnings.
