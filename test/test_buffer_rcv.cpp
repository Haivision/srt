#include <array>
#include <numeric>
#include "gtest/gtest.h"
#include "test_env.h"
#include "buffer_rcv.h"
#include "ofmt_iostream.h"

using namespace srt;
using namespace std;
using namespace hvu;

class CRcvBufferReadMsg
    : public srt::Test
{
protected:
    CRcvBufferReadMsg(bool message_api = true)
        : m_use_message_api(message_api)
    {
        // initialization code here
    }

    virtual ~CRcvBufferReadMsg()
    {
        // cleanup any pending stuff, but no exceptions allowed
    }

    struct Message
    {
        size_t m_npackets = 0;
        size_t m_nmissing = 0;
        int32_t m_msgno = 1;
        int32_t m_start_seqno = -1;
        bool m_unordered = false;
        int64_t m_ts = 0;
        bool m_recovered = false;

        Message() {}
        Message(size_t size): m_npackets(size) {}

#define PARAM(type, name, body) Message& name(type par) { body; return *this; }
        PARAM(size_t, npackets, m_npackets = par);
        PARAM(size_t, nmissing, m_nmissing = par);
        PARAM(int32_t, msgno, m_msgno = par);
        PARAM(int32_t, isn, m_start_seqno = par);
        PARAM(int64_t, ts, m_ts = par);
        Message& nonorder(bool par = true) { m_unordered = par; return *this; };
        Message& recovered(bool par = true) { m_recovered = par; return *this; };
#undef PARAM

    };

protected:
    // SetUp() is run immediately before a test starts.
    void setup() override
    {
        // make_unique is unfortunately C++14
        m_unit_queue.reset(new CRcvBuffer::UnitQueue(m_buff_size_pkts, 1500));
        ASSERT_NE(m_unit_queue.get(), nullptr);

        const bool enable_msg_api = m_use_message_api;
        const bool enable_peer_rexmit = true;
        m_rcv_buffer.reset(new CRcvBuffer(m_init_seqno, m_buff_size_pkts, m_unit_queue.get(), enable_msg_api));
        m_rcv_buffer->setPeerRexmitFlag(enable_peer_rexmit);
        ASSERT_NE(m_rcv_buffer.get(), nullptr);
    }

    void teardown() override
    {
        // Code here will be called just after the test completes.
        // OK to throw exceptions from here if needed.
        m_rcv_buffer.reset();
        m_unit_queue.reset();
    }

public:
    /// Generate and add one packet to the receiver buffer.
    ///
    /// @returns the result of rcv_buffer::insert(..)
    int addPacket(int seqno, int msgno, bool pb_first = true, bool pb_last = true, bool out_of_order = false, int ts = 0)
    {
        PacketBoundary bound = PacketBoundary((pb_first * PB_FIRST) | (pb_last * PB_LAST));
        return addPacket(seqno, msgno, bound, out_of_order, ts);
    }

    int addPacket(int32_t seqno, int msgno, PacketBoundary bound, bool out_of_order = false, int ts = 0)
    {
#if USE_RECEIVER_UNIT_POOL
        // NOTE: Here we dcn't use viewBack() because this is only done in
        // case when you want to "borrow" the unit and you don't know yet
        // if this is to be taken over. Here we know for sure that we extract
        // a unit exactly for that purpose, so we need to extract it now.

        CPacketUnitPool::UnitPtr unit;
        EXPECT_TRUE(m_unit_queue->hand_pull((unit)));
#else
        CUnit* unit = m_unit_queue->getNextAvailUnit();
        EXPECT_NE(unit, nullptr);
#endif

        CPacket& packet = unit->m_Packet;
        packet.set_seqno(seqno);
        packet.set_timestamp(ts);

        packet.setLength(m_payload_sz);
        generatePayload(packet.data(), packet.getLength(), packet.seqno());

        int32_t pktMsgFlags = msgno | PacketBoundaryBits(bound) | MSGNO_PACKET_INORDER::wrap(!out_of_order);
        packet.set_msgflags(pktMsgFlags);

        if (!out_of_order)
        {
            EXPECT_TRUE(packet.getMsgOrderFlag());
        }

        auto info = m_rcv_buffer->insert((unit), -1);
        // XXX extra checks?

#if USE_RECEIVER_UNIT_POOL
        // In case of using CPacketUnitPool, the ownership of the unit is
        // already transferred to the local variable. If insertion failed,
        // the unit must be returned to the queue, otherwise it will be deleted.
        if (info.result != CRcvBuffer::InsertInfo::INSERTED)
            m_unit_queue->returnUnit((unit));
#endif
        return int(info.result);
    }

    /// @returns 0 on success, the result of rcv_buffer::insert(..) once it failed
    int addMessage(size_t msg_len_pkts, int msgno, int start_seqno, bool out_of_order = false, int ts = 0)
    {
        return add(Message(msg_len_pkts).msgno(msgno).isn(start_seqno).nonorder(out_of_order).ts(ts));
    }

    int add(const Message& m)
    {
        if (m.m_npackets == 0 || m.m_start_seqno == -1 || m.m_nmissing >= m.m_npackets)
            throw std::invalid_argument("Wrong usage of add(Message)");

        for (size_t i = 0; i < m.m_npackets - m.m_nmissing; ++i)
        {
            const bool pb_first = (i == 0 && !m.m_recovered);
            const bool pb_last = (i == (m.m_npackets - 1));
            const int res = addPacket(CSeqNo::incseq(m.m_start_seqno, i), m.m_msgno, pb_first, pb_last, m.m_unordered, m.m_ts);

            if (res != 0)
                return res;
        }
        return 0;
    }

    void generatePayload(char* dst, size_t len, int seqno) { std::iota(dst, dst + len, (char)seqno); }

    bool verifyPayload(char* dst, size_t len, int seqno)
    {
        // Note. A more consistent way would be to use generatePayload function,
        // but I don't want to create another buffer for the data.
        for (size_t i = 0; i < len; ++i)
        {
            if (dst[i] != static_cast<char>(seqno + i))
                return false;
        }
        return true;
    }

    int ackPackets(int num_pkts)
    {
        m_first_unack_seqno = CSeqNo::incseq(m_first_unack_seqno, num_pkts);
        return 0;
    }

    size_t getAvailBufferSize()
    {
        return int(m_rcv_buffer->getAvailSize(m_first_unack_seqno));
    }

    int readMessage(char* data, size_t len)
    {
        return m_rcv_buffer->readMessage(data, len, (m_readctrl));
    }

    bool hasAvailablePackets()
    {
        return m_rcv_buffer->hasAvailablePackets();
    }

protected:
    unique_ptr<CRcvBuffer::UnitQueue> m_unit_queue;
    unique_ptr<CRcvBuffer> m_rcv_buffer;
    const size_t m_buff_size_pkts = 16;
    const int m_init_seqno = 1000;
    int m_first_unack_seqno = m_init_seqno;
    static const size_t m_payload_sz = 1456;
    const bool m_use_message_api;
    SRT_MSGCTRL m_readctrl;

    const sync::steady_clock::time_point m_tsbpd_base = sync::steady_clock::now(); // now() - HS.timestamp, microseconds
    const sync::steady_clock::duration m_delay = sync::milliseconds_from(200);
};

// Check the available size of the receiver buffer.
TEST_F(CRcvBufferReadMsg, Create)
{
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);
}

// Check that destroying the buffer also frees memory units.
TEST_F(CRcvBufferReadMsg, Destroy)
{
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);
    // Add a number of units (packets) to the buffer
    // equal to the buffer size in packets
    for (size_t i = 0; i < getAvailBufferSize(); ++i)
        EXPECT_EQ(
                add(
                    Message(1)
                        .msgno(i + 1)
                        .isn(CSeqNo::incseq(m_init_seqno, i))),
                0);

    m_rcv_buffer.reset();
#if USE_RECEIVER_UNIT_POOL

    // Ok, the situation in case of CPacketUnitPool is the following:
    // 1. Hand cache contains now 128 - 15 packets.
    // 2. Upper cache is likely empty
    // 3. Lower cache contains the condensed 15 packets.

    // We don't need to be strict just check if the sum of the
    // current hand cache and the condensed size is equal to one series.
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);

#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

// Fill the buffer full, and check adding more data results in an error.
TEST_F(CRcvBufferReadMsg, FullBuffer)
{
    auto& rcv_buffer = *m_rcv_buffer.get();
    // Add a number of units (packets) to the buffer
    // equal to the buffer size in packets
    for (size_t i = 0; i < getAvailBufferSize(); ++i)
    {
        EXPECT_EQ(addMessage(1, i + 1, CSeqNo::incseq(m_init_seqno, i)), 0);
    }

    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);   // logic

    ackPackets(m_buff_size_pkts - 1);
    EXPECT_EQ(getAvailBufferSize(), 0u);

    // Try to add more data than the available size of the buffer
    EXPECT_EQ(addPacket(CSeqNo::incseq(m_init_seqno, getAvailBufferSize()), 1), -1);

    array<char, m_payload_sz> buff;
    for (size_t i = 0; i < m_buff_size_pkts - 1; ++i)
    {
        const int res = rcv_buffer.readBuffer(buff.data(), int(buff.size()));
        EXPECT_TRUE(size_t(res) == m_payload_sz);
        EXPECT_TRUE(verifyPayload(buff.data(), res, CSeqNo::incseq(m_init_seqno, i)));
    }

#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

// BUG in the old RCV buffer!!!
// In this test case a packet is added to receiver buffer with offset 1,
// thus leaving offset 0 with an empty pointer.
// The buffer says it is not empty, and the data is available
// to be read, but reading is not possible.
TEST_F(CRcvBufferReadMsg, OnePacketGap)
{
    // Add one packet message to to the buffer
    // with a gap of one packet.
    EXPECT_EQ(addMessage(1, 1, CSeqNo::incseq(m_init_seqno)), 0);

    auto& rcv_buffer = *m_rcv_buffer.get();
    // Before ACK the available buffer size stays the same.
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);
    // Not available for reading as not yet acknowledged.
    EXPECT_FALSE(hasAvailablePackets());
    // Confirm reading zero bytes.
    array<char, m_payload_sz> buff;
    int res = readMessage(buff.data(), buff.size());
    EXPECT_EQ(res, 0);

    // BUG. Acknowledging an empty position must not result in a read-readiness.
    // TODO: Actually we should not acknowledge, but must drop instead.
    ackPackets(1);
    EXPECT_FALSE(hasAvailablePackets());
    EXPECT_FALSE(rcv_buffer.isRcvDataReady());

    const auto next_packet = m_rcv_buffer->getFirstValidPacketInfo();
    EXPECT_EQ(next_packet.seqno, m_init_seqno + 1);

    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 2);
    // The buffer will return 0 as reading is not available.
    res = rcv_buffer.readBuffer(buff.data(), int(buff.size()));
    EXPECT_EQ(res, 0);

    res = readMessage(buff.data(), buff.size());
    EXPECT_EQ(res, 0);

    // Add a missing packet (can't add before an acknowledged position in the old buffer).
    EXPECT_EQ(addMessage(1, 1, m_init_seqno), 0);

    for (int pktno = 0; pktno < 2; ++pktno)
    {
        const size_t msg_bytelen = m_payload_sz;
        EXPECT_TRUE(rcv_buffer.isRcvDataReady());
        EXPECT_EQ(readMessage(buff.data(), buff.size()), (int) msg_bytelen);
        EXPECT_TRUE(verifyPayload(buff.data(), msg_bytelen, CSeqNo::incseq(m_init_seqno, pktno)));
    }
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif

    // Further read is not possible
    EXPECT_FALSE(rcv_buffer.isRcvDataReady());
}

// DROPREQ in live mode with TLPKTDROP off is fatal only if it covers missing packets.
TEST_F(CRcvBufferReadMsg, MissingInRange)
{
    // Packet 0 is a gap, 1 and 2 are present.
    EXPECT_EQ(addMessage(1, 1, CSeqNo::incseq(m_init_seqno, 1)), 0);
    EXPECT_EQ(addMessage(1, 2, CSeqNo::incseq(m_init_seqno, 2)), 0);

    auto& rb = *m_rcv_buffer.get();
    const int32_t s0 = m_init_seqno;
    const int32_t s1 = CSeqNo::incseq(s0, 1);
    const int32_t s2 = CSeqNo::incseq(s0, 2);
    const int32_t s3 = CSeqNo::incseq(s0, 3);

    EXPECT_TRUE(rb.hasMissingInRange(s0, s0));
    EXPECT_TRUE(rb.hasMissingInRange(s0, s2));
    EXPECT_FALSE(rb.hasMissingInRange(s1, s2));
    // Not yet received at all
    EXPECT_TRUE(rb.hasMissingInRange(s2, s3));
    // Before the buffer start: already passed
    EXPECT_FALSE(rb.hasMissingInRange(CSeqNo::decseq(s0), CSeqNo::decseq(s0)));
}

/// One packet is added to the buffer after 1-packet gap. Should be read only after ACK.
/// 1. insert (1)
///       |
/// +---+---+  ---+---+---+---+   +---+
/// | 0 | 1 |   0 | 0 | 0 | 0 |...| 0 | m_pUnit[]
/// +---+---+  ---+---+---+---+   +---+
/// 2. drop (0)
/// 2. read (1)
///
TEST_F(CRcvBufferReadMsg, OnePacketGapDrop)
{
    // Add one packet message to to the buffer
    // with a gap of one packet.
    EXPECT_EQ(addMessage(1, 1, CSeqNo::incseq(m_init_seqno)), 0);
    auto& rcv_buffer = *m_rcv_buffer.get();
    EXPECT_FALSE(hasAvailablePackets());
    EXPECT_FALSE(rcv_buffer.isRcvDataReady());
    rcv_buffer.dropUpTo(CSeqNo::incseq(m_init_seqno));

    EXPECT_TRUE(hasAvailablePackets());
    EXPECT_TRUE(rcv_buffer.isRcvDataReady());
    array<char, m_payload_sz> buff;
    EXPECT_TRUE(readMessage(buff.data(), buff.size()) == m_payload_sz);
    EXPECT_TRUE(verifyPayload(buff.data(), m_payload_sz, CSeqNo::incseq(m_init_seqno)));
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

TEST_F(CRcvBufferReadMsg, FindInsertPos)
{
    auto& rcv_buffer = *m_rcv_buffer.get();
    const int32_t seq1 = CSeqNo::incseq(m_init_seqno);
    int offset = -1, pos = -1;

    EXPECT_EQ(rcv_buffer.findInsertPos(m_init_seqno, offset, pos), 0);
    EXPECT_EQ(offset, 0);
    EXPECT_EQ(rcv_buffer.findInsertPos(seq1, offset, pos), 0);
    EXPECT_EQ(offset, 1);

    EXPECT_EQ(addMessage(1, 2, seq1), 0);
    EXPECT_EQ(rcv_buffer.findInsertPos(m_init_seqno, offset, pos), 0); // gap
    EXPECT_EQ(rcv_buffer.findInsertPos(seq1, offset, pos), -1);

    // Out of the buffer range.
    EXPECT_EQ(rcv_buffer.findInsertPos(CSeqNo::decseq(m_init_seqno), offset, pos), -2);
    EXPECT_EQ(rcv_buffer.findInsertPos(CSeqNo::incseq(m_init_seqno, m_buff_size_pkts), offset, pos), -3);

    // A dropped packet still occupies its cell until it's released (not at the head).
    const int32_t seq2 = CSeqNo::incseq(seq1);
    EXPECT_EQ(addMessage(1, 3, seq2), 0);
    EXPECT_GT(rcv_buffer.dropMessage(seq2, seq2, SRT_MSGNO_NONE, CRcvBuffer::DROP_EXISTING), 0);
    EXPECT_EQ(rcv_buffer.findInsertPos(seq2, offset, pos), -1);
}

TEST_F(CRcvBufferReadMsg, InsertAt)
{
    auto& rcv_buffer = *m_rcv_buffer.get();
    int offset = -1, pos = -1;
    ASSERT_EQ(rcv_buffer.findInsertPos(m_init_seqno, offset, pos), 0);

#if USE_RECEIVER_UNIT_POOL
        // NOTE: Here we dcn't use viewBack() because this is only done in
        // case when you want to "borrow" the unit and you don't know yet
        // if this is to be taken over. Here we know for sure that we extract
        // a unit exactly for that purpose, so we need to extract it now.

        CPacketUnitPool::UnitPtr unit;
        EXPECT_TRUE(m_unit_queue->hand_pull((unit)));
#else
        CUnit* unit = m_unit_queue->getNextAvailUnit();
        EXPECT_NE(unit, nullptr);
#endif

    CPacket& packet = unit->m_Packet;
    packet.set_seqno(m_init_seqno);
    packet.set_msgflags(MSGNO_PACKET_BOUNDARY::wrap(PB_SOLO) | MSGNO_PACKET_INORDER::wrap(1) | MSGNO_SEQ::wrap(1));
    packet.setLength(m_payload_sz);
    generatePayload(packet.data(), packet.getLength(), m_init_seqno);

    const int fake_muxid = 1;
    rcv_buffer.insertAt(unit, fake_muxid, offset, pos);
    EXPECT_EQ(rcv_buffer.findInsertPos(m_init_seqno, offset, pos), -1);
    EXPECT_TRUE(hasAvailablePackets());

    array<char, m_payload_sz> buff;
    EXPECT_EQ(readMessage(buff.data(), buff.size()), int(m_payload_sz));
    EXPECT_TRUE(verifyPayload(buff.data(), m_payload_sz, m_init_seqno));
}

TEST_F(CRcvBufferReadMsg, PacketDropBySeqNo)
{
    // Add two packets.
    EXPECT_EQ(addMessage(1, 1, m_init_seqno), 0);
    EXPECT_EQ(addMessage(1, 2, CSeqNo::incseq(m_init_seqno)), 0);

    auto& rcv_buffer = *m_rcv_buffer.get();
    EXPECT_TRUE(hasAvailablePackets());
    EXPECT_TRUE(rcv_buffer.isRcvDataReady());

    EXPECT_EQ(rcv_buffer.dropMessage(m_init_seqno, m_init_seqno, SRT_MSGNO_NONE, CRcvBuffer::KEEP_EXISTING), 0);
    EXPECT_TRUE(hasAvailablePackets());
    EXPECT_TRUE(rcv_buffer.isRcvDataReady());

    EXPECT_EQ(rcv_buffer.dropMessage(m_init_seqno, m_init_seqno, SRT_MSGNO_NONE, CRcvBuffer::DROP_EXISTING), 1);
    EXPECT_TRUE(hasAvailablePackets());
    EXPECT_TRUE(rcv_buffer.isRcvDataReady());

    array<char, m_payload_sz> buff;
    EXPECT_TRUE(readMessage(buff.data(), buff.size()) == m_payload_sz);
    EXPECT_TRUE(verifyPayload(buff.data(), m_payload_sz, CSeqNo::incseq(m_init_seqno)));
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

// Drop ranges whose low seqno is already past the buffer end must be a
// no-op. Without the offset_a >= m_szSize guard, incPos() wraps modulo
// m_szSize and the loop walks legitimate entries -- mirroring the DoS
// shape of a reversed range, just triggered from the other side.
TEST_F(CRcvBufferReadMsg, PacketDropLoPastBufferEnd)
{
    EXPECT_EQ(addMessage(1, 1, m_init_seqno), 0);
    EXPECT_EQ(addMessage(1, 2, CSeqNo::incseq(m_init_seqno)), 0);

    auto& rcv_buffer = *m_rcv_buffer.get();
    EXPECT_TRUE(hasAvailablePackets());

    // Buffer size is m_buff_size_pkts (16); pick a range that begins
    // well past the last valid slot.
    const int32_t lo = m_init_seqno + 2 * m_buff_size_pkts;
    const int32_t hi = lo + 4;
    EXPECT_EQ(rcv_buffer.dropMessage(lo, hi, SRT_MSGNO_NONE, CRcvBuffer::DROP_EXISTING), 0);

    // The two packets we inserted must still be present and readable.
    EXPECT_TRUE(hasAvailablePackets());
    EXPECT_TRUE(rcv_buffer.isRcvDataReady());
    array<char, m_payload_sz> buff;
    EXPECT_EQ(readMessage(buff.data(), buff.size()), (int) m_payload_sz);
    EXPECT_TRUE(verifyPayload(buff.data(), m_payload_sz, m_init_seqno));
    EXPECT_EQ(readMessage(buff.data(), buff.size()), (int) m_payload_sz);
    EXPECT_TRUE(verifyPayload(buff.data(), m_payload_sz, CSeqNo::incseq(m_init_seqno)));
}

// Test dropping a message by message number and sequence number.
TEST_F(CRcvBufferReadMsg, PacketDropByMsgNoSeqNo)
{
    const size_t msg_len_pkts = 5;
    const int msgno = 1;
    for (size_t i = 0; i < msg_len_pkts; ++i)
    {
        if (i == 1 || i == msg_len_pkts - 1)
            continue; // make a gap in the message

        const bool pb_first = (i == 0);
        const bool pb_last = false; // Do not put the whole message in the buffer.
        EXPECT_EQ(addPacket(m_init_seqno + int(i), msgno, pb_first, pb_last, false), 0);
    }

    auto& rcv_buffer = *m_rcv_buffer.get();
    EXPECT_FALSE(hasAvailablePackets()) << "The message in the buffer is not complete";
    EXPECT_FALSE(rcv_buffer.isRcvDataReady()); // The buffer does not have the whole message.

    // Let's say SND does not have the very first packet of the message,
    // therefore seqnolo of the msg drop request starts with the second packet of the message.
    EXPECT_EQ(rcv_buffer.dropMessage(CSeqNo::incseq(m_init_seqno), CSeqNo::incseq(m_init_seqno, msg_len_pkts - 1), msgno, CRcvBuffer::KEEP_EXISTING), (int) msg_len_pkts);
    EXPECT_FALSE(hasAvailablePackets());
    EXPECT_FALSE(rcv_buffer.isRcvDataReady());

    EXPECT_EQ(rcv_buffer.getStartSeqNo(), CSeqNo::incseq(m_init_seqno, msg_len_pkts));
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

// Add one packet to the buffer and read it once it is acknowledged.
// Confirm the data read is valid.
// Don't allow to add packet with the same sequence number.
TEST_F(CRcvBufferReadMsg, OnePacket)
{
    const size_t msg_pkts = 1;
    // Adding one message  without acknowledging
    EXPECT_EQ(addMessage(msg_pkts, 1, m_init_seqno, false), 0);
    // Adding a packet into the same position must return an error.
    EXPECT_EQ(addMessage(msg_pkts, 1, m_init_seqno, false), -1);

    const size_t msg_bytelen = msg_pkts * m_payload_sz;
    array<char, 2 * msg_bytelen> buff;

    // The receiver buffer allows reading without ACK.
    EXPECT_TRUE(hasAvailablePackets());

    const int res2 = readMessage(buff.data(), buff.size());
    EXPECT_EQ(res2, (int) msg_bytelen);
    EXPECT_TRUE(verifyPayload(buff.data(), res2, m_init_seqno));
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

// Add ten packets to the buffer, acknowledge and read some of them.
// Then try to add packets to the position of existing packets.
// We can't check adding to the position of those packets already read,
// because a negative offset is not checked by the receiver buffer,
// but must be handled by the CUDT socket.
TEST_F(CRcvBufferReadMsg, AddData)
{
    const size_t num_pkts = 10;
    ASSERT_LT(num_pkts, m_buff_size_pkts);
    for (size_t i = 0; i < num_pkts; ++i)
    {
        EXPECT_EQ(addMessage(1, i + 1, CSeqNo::incseq(m_init_seqno, i)), 0);
    }

    // The available buffer size remains the same
    // The value is reported by SRT receiver like this:
    // data[ACKD_BUFFERLEFT] = m_pRcvBuffer->getAvailBufSize();
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);
    // The receiver buffer does not need ACK to allow reading.
    EXPECT_TRUE(hasAvailablePackets());

    // Now acknowledge two packets
    const size_t ack_pkts = 2;
    ackPackets(2);
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1 - ack_pkts);
    EXPECT_TRUE(hasAvailablePackets());

    std::array<char, m_payload_sz> buff;
    for (size_t i = 0; i < ack_pkts; ++i)
    {
        const int res = readMessage(buff.data(), buff.size());
        EXPECT_TRUE(size_t(res) == m_payload_sz);
        EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - ack_pkts + i);
        EXPECT_TRUE(verifyPayload(buff.data(), res, CSeqNo::incseq(m_init_seqno, i)));
    }

    // Add packet to the position of oackets already read.
    EXPECT_EQ(addPacket(m_init_seqno, num_pkts + 1), -2);

    // Add packet to a non-empty position.
    EXPECT_EQ(addPacket(CSeqNo::incseq(m_init_seqno, ack_pkts), num_pkts + 1), -1);

    const size_t num_pkts_left = num_pkts - ack_pkts;
    ackPackets(num_pkts_left);
    for (size_t i = 0; i < num_pkts_left; ++i)
    {
        const int res = readMessage(buff.data(), buff.size());
        EXPECT_TRUE(size_t(res) == m_payload_sz);
        EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - num_pkts_left + i);
        EXPECT_TRUE(verifyPayload(buff.data(), res, CSeqNo::incseq(m_init_seqno, ack_pkts + i)));
    }
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

// Check reading the whole message (consisting of several packets) from the buffer.
TEST_F(CRcvBufferReadMsg, MsgAcked)
{
    const size_t msg_pkts = 4;
    // Adding one message  without acknowledging
    addMessage(msg_pkts, 1, m_init_seqno, false);

    const size_t msg_bytelen = msg_pkts * m_payload_sz;
    array<char, 2 * msg_bytelen> buff;

    // Acknowledge all packets of the message.
    ackPackets(msg_pkts);
    // Now the whole message can be read.
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
    EXPECT_TRUE(hasAvailablePackets());

    const int res = readMessage(buff.data(), buff.size());
    EXPECT_EQ(res, (int) msg_bytelen);
    for (size_t i = 0; i < msg_pkts; ++i)
    {
        const ptrdiff_t offset = i * m_payload_sz;
        EXPECT_TRUE(verifyPayload(buff.data() + offset, m_payload_sz, CSeqNo::incseq(m_init_seqno, int(i))));
    }
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

// Check reading the whole message (consisting of several packets) into
// a buffer of an insufficient size.
TEST_F(CRcvBufferReadMsg, SmallReadBuffer)
{
    const size_t msg_pkts = 4;
    // Adding one message  without acknowledging
    addMessage(msg_pkts, 1, m_init_seqno, false);

    const size_t msg_bytelen = msg_pkts * m_payload_sz;
    array<char, 2 * msg_bytelen> buff;

    // Acknowledge all packets of the message.
    ackPackets(msg_pkts);
    // Now the whole message can be read.
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
    EXPECT_TRUE(hasAvailablePackets());

    // Check reading into an insufficient size buffer.
    // The old buffer extracts the whole message, but copies only
    // the number of bytes provided in the 'len' argument.
    const int res = readMessage(buff.data(), m_payload_sz);
    EXPECT_EQ(res, 1456);

    // No more messages to read
    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady());
    EXPECT_FALSE(hasAvailablePackets());
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

TEST_F(CRcvBufferReadMsg, SmallNonOrderReadBuffer)
{
    // Message structure will be:
    // 0-0:[<1>]
    // 1-3:[<2.][.2.][*] (expected .2>)
    // 4-5:[<3.][.3>] (out-of-order allowed)

    add(Message(1).msgno(1).isn(m_init_seqno + 0));
    add(Message(3).msgno(2).isn(m_init_seqno + 1).nmissing(1));
    add(Message(2).msgno(3).isn(m_init_seqno + 4).nonorder());
    add(Message(2).msgno(4).isn(m_init_seqno + 6).nonorder());
    add(Message(2).msgno(5).isn(m_init_seqno + 8));

    ofcoutl("INITIAL STATE:");
    ofcoutl(m_rcv_buffer->strFullnessState(m_init_seqno, srt::sync::steady_clock::now()));

    array<char, 4 * 4 * m_payload_sz> buff;

    // Now the whole message can be read.
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
    EXPECT_TRUE(hasAvailablePackets());
    EXPECT_EQ( m_rcv_buffer->readablePacketsState(), 0 ); // avail regular

    ofcoutl("READING MESSAGE 1:");
    // Ok, first read the 1-packet ready message
    EXPECT_EQ( readMessage(buff.data(), m_payload_sz), int(m_payload_sz) ); // msgno == 1
    ofcoutl("MESSAGE: ", m_readctrl.msgno, " INORDER ", m_readctrl.inorder);

    EXPECT_EQ( m_readctrl.msgno, 1 );
    // XXX BUG: EXPECT_EQ( m_readctrl.inorder, 1);

    // Following are two out-of-order messages waiting, 2 packets each
    EXPECT_TRUE(hasAvailablePackets());
    EXPECT_EQ( m_rcv_buffer->readablePacketsState(), 4 ); // avail 2 packets OOO, plus one more OOO

    // Check reading into an insufficient size buffer.
    // The old buffer extracts the whole message, but copies only
    // the number of bytes provided in the 'len' argument.
    ofcoutl("READING MESSAGE 3 (out of order):");
    EXPECT_EQ( readMessage(buff.data(), m_payload_sz), int(m_payload_sz) ); // msgno = 3, OOO
    ofcoutl("MESSAGE: ", m_readctrl.msgno, " INORDER ", m_readctrl.inorder);
    EXPECT_EQ( m_readctrl.msgno, 3 );
    // XXX BUG: EXPECT_EQ( m_readctrl.inorder, 0 );

    // AFTER extraction, we should have RIGHT NOW one more OOO message available - #4
    EXPECT_EQ( m_rcv_buffer->readablePacketsState(), 2 );

    // But WE DO NOT read it, instead we complete the missing packet in message #2
    add(Message(1).recovered().isn(m_init_seqno + 3));

    // Now we have in-order packets available
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
    EXPECT_TRUE(hasAvailablePackets());
    EXPECT_EQ( m_rcv_buffer->readablePacketsState(), 0 );

    // The 3-packet message should be read as second
    ofcoutl("READING MESSAGE 2 (lately completed):");
    EXPECT_EQ( readMessage(buff.data(), m_payload_sz * 2), int(m_payload_sz * 2)); // msgno = 2
    ofcoutl("MESSAGE: ", m_readctrl.msgno, " INORDER ", m_readctrl.inorder);
    EXPECT_EQ( m_readctrl.msgno, 2 );
    // XXX EXPECT_EQ( m_readctrl.inorder, 1 );

    // And now we have the message that was previously OOO, but now it
    // should be available as regular
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
    EXPECT_TRUE(hasAvailablePackets());

    // Ok, so we have read message 1, then 3 out-of-order, with 4 waiting as out-of-order,
    // but then completed message 2, so next message 2 has been read.
    //
    // Waiting is: message #4, which still has an out-of-order status, and #5, in order.
    // HOWEVER #4 is now the newest message, even though it's out-of-order eligible.

    // Therefore the availability status is 0 - the first to read message is available.
    EXPECT_EQ( m_rcv_buffer->readablePacketsState(), 0 );

    ofcoutl("READING MESSAGE 4 (out-of-order but read in order):");
    EXPECT_EQ( readMessage(buff.data(), m_payload_sz * 2), int(m_payload_sz * 2)); // msgno = 4
    ofcoutl("MESSAGE: ", m_readctrl.msgno, " INORDER ", m_readctrl.inorder);
    EXPECT_EQ( m_readctrl.msgno, 4 );

    // And remaining is message #5, in order, still newest and complete.
    EXPECT_EQ( m_rcv_buffer->readablePacketsState(), 0 );

    ofcoutl("READING MESSAGE 5 (in order):");
    EXPECT_EQ( readMessage(buff.data(), m_payload_sz * 2), int(m_payload_sz * 2));
    ofcoutl("MESSAGE: ", m_readctrl.msgno, " INORDER ", m_readctrl.inorder);
    EXPECT_EQ( m_readctrl.msgno, 5 );

    // No more messages should be now available.
    EXPECT_EQ( m_rcv_buffer->readablePacketsState(), -1 );

    // No more messages to read
    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady());
    EXPECT_FALSE(hasAvailablePackets());
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}


// BUG!!!
// Checks signaling of read-readiness of a half-acknowledged message.
// The RCV buffer implementation has an issue here: when only half of the message is
// acknowledged, the RCV buffer signals read-readiness, even though
// the message can't be read, and reading returns 0.
TEST_F(CRcvBufferReadMsg, MsgHalfAck)
{
    const size_t msg_pkts = 4;
    // Adding one message  without acknowledging
    addMessage(msg_pkts, 1, m_init_seqno, false);
    
    // Nothing to read (0 for zero bytes read).
    const size_t msg_bytelen = msg_pkts * m_payload_sz;
    array<char, 2 * msg_bytelen> buff;

    // The receiver buffer does not care about ACK.
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
    EXPECT_TRUE(hasAvailablePackets());

    const int res = readMessage(buff.data(), buff.size());
    EXPECT_EQ(res, (int) msg_bytelen);
    for (size_t i = 0; i < msg_pkts; ++i)
    {
        const ptrdiff_t offset = i * m_payload_sz;
        EXPECT_TRUE(verifyPayload(buff.data() + offset, m_payload_sz, CSeqNo::incseq(m_init_seqno, int(i))));
    }
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

// BUG!!!
// Adding a message with the out-of-order flag set.
// RCV buffer does not signal read-readiness, but actually the packet can be read.
TEST_F(CRcvBufferReadMsg, OutOfOrderMsgNoACK)
{
    const size_t msg_pkts = 4;
    // Adding one message with the Out-Of-Order flag set, but without acknowledging.
    addMessage(msg_pkts, 1, m_init_seqno, true);

    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
    EXPECT_TRUE(hasAvailablePackets());

    const size_t msg_bytelen = msg_pkts * m_payload_sz;
    array<char, 2 * msg_bytelen> buff;
    const int res = readMessage(buff.data(), buff.size());
    EXPECT_EQ(res, (int) msg_bytelen);
    for (size_t i = 0; i < msg_pkts; ++i)
    {
        const ptrdiff_t offset = i * m_payload_sz;
        EXPECT_TRUE(verifyPayload(buff.data() + offset, m_payload_sz, CSeqNo::incseq(m_init_seqno, int(i))));
    }

    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady());
    EXPECT_FALSE(hasAvailablePackets());

#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

// Adding a message with the out-of-order flag set.
// The message can be read.
TEST_F(CRcvBufferReadMsg, OutOfOrderMsgGap)
{
    const size_t msg_pkts = 4;
    // Adding one message with the Out-Of-Order flag set, but without acknowledging.
    addMessage(msg_pkts, 2, CSeqNo::incseq(m_init_seqno, 1), true);

    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
    EXPECT_TRUE(hasAvailablePackets());

    const size_t msg_bytelen = msg_pkts * m_payload_sz;
    array<char, 2 * msg_bytelen> buff;
    const int res = readMessage(buff.data(), buff.size());
    EXPECT_EQ(res, (int) msg_bytelen);
    for (size_t i = 0; i < msg_pkts; ++i)
    {
        const ptrdiff_t offset = i * m_payload_sz;
        EXPECT_TRUE(verifyPayload(buff.data() + offset, m_payload_sz, CSeqNo::incseq(m_init_seqno, int(i)+1)));
    }

    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady());
    EXPECT_FALSE(hasAvailablePackets());
    // Adding one message with the Out-Of-Order flag set, but without acknowledging.
    //int seqno, bool pb_first = true, bool pb_last = true, bool out_of_order = false, int ts = 0)
    const int res2 = addPacket(CSeqNo::incseq(m_init_seqno, 2), 1);
    EXPECT_EQ(res2, -1); // already exists

    EXPECT_EQ(addPacket(m_init_seqno, 1), 0);
    ackPackets(msg_pkts + 1);
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
    EXPECT_TRUE(hasAvailablePackets());

    const int res3 = readMessage(buff.data(), buff.size());
    EXPECT_TRUE(res3 == m_payload_sz);
    EXPECT_TRUE(verifyPayload(buff.data(), m_payload_sz, m_init_seqno));

    // Only "passack" or EntryState_Read packets remain in the buffer.
    // They are falsely signalled as read-ready.
    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady());
    EXPECT_FALSE(hasAvailablePackets());

    // Adding a packet right after the EntryState_Read packets.
    const int seqno = CSeqNo::incseq(m_init_seqno, msg_pkts + 1);
    EXPECT_EQ(addPacket(seqno, 3), 0);
    ackPackets(1);
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
    EXPECT_TRUE(hasAvailablePackets());
    EXPECT_TRUE(readMessage(buff.data(), buff.size()) == m_payload_sz);
    EXPECT_TRUE(verifyPayload(buff.data(), m_payload_sz, seqno));
    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady());
    EXPECT_FALSE(hasAvailablePackets());
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

// One message (4 packets) are added to the buffer.
// Check if reading is only possible once the whole message is present in the buffer.
TEST_F(CRcvBufferReadMsg, LongMsgReadReady)
{
    const size_t msg_pkts = 4;
    const size_t msg_bytelen = msg_pkts * m_payload_sz;
    array<char, 2 * msg_bytelen> buff;
    for (size_t i = 0; i < msg_pkts; ++i)
    {
        const int msgno = 1;
        // int addPacket(int seqno, bool pb_first = true, bool pb_last = true, bool out_of_order = false, int ts = 0)
        const bool pb_first = (i == 0);
        const bool pb_last  = (i == (msg_pkts - 1));
        EXPECT_EQ(addPacket(CSeqNo::incseq(m_init_seqno, int(i)), msgno, pb_first, pb_last), 0);
        ackPackets(1);
        if (!pb_last)
        {
            EXPECT_FALSE(m_rcv_buffer->isRcvDataReady());
            EXPECT_FALSE(hasAvailablePackets());
            EXPECT_EQ(readMessage(buff.data(), buff.size()), 0);
        }
    }

    // Read the whole message.
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
    EXPECT_TRUE(hasAvailablePackets());

    const int res = readMessage(buff.data(), buff.size());
    EXPECT_EQ(res, (int) msg_bytelen);
    for (size_t i = 0; i < msg_pkts; ++i)
    {
        const ptrdiff_t offset = i * m_payload_sz;
        EXPECT_TRUE(verifyPayload(buff.data() + offset, m_payload_sz, CSeqNo::incseq(m_init_seqno, int(i))));
    }
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

// One message (4 packets) is added to the buffer. Can be read out of order.
// Reading should be possible even before the missing packet is dropped.
TEST_F(CRcvBufferReadMsg, MsgOutOfOrderDrop)
{
    const size_t msg_pkts = 4;
    // 1. Add one message (4 packets) without acknowledging
    const int msg_seqno = m_init_seqno + 1; // seqno of the first packet in the message
    EXPECT_EQ(addMessage(msg_pkts, 2, msg_seqno, true), 0);
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());

    // 2. Read full message after gap.
    const size_t msg_bytelen = msg_pkts * m_payload_sz;
    array<char, 2 * msg_bytelen> buff;
    SRT_MSGCTRL mc;
    int res = m_rcv_buffer->readMessage(buff.data(), buff.size(), (mc));
    EXPECT_EQ(res, (int) msg_bytelen);
    for (size_t i = 0; i < msg_pkts; ++i)
    {
        EXPECT_TRUE(verifyPayload(buff.data() + i * m_payload_sz, m_payload_sz, msg_seqno + int(i)));
    }

    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady());

    // Can't add to the same message
    EXPECT_EQ(addMessage(msg_pkts, 2, msg_seqno, true), -1);

    const auto pkt_info = m_rcv_buffer->getFirstValidPacketInfo();
    EXPECT_EQ(pkt_info.seqno, -1); // Nothing to read
    EXPECT_TRUE(srt::sync::is_zero(pkt_info.tsbpd_time));

    // Drop missing packet
    m_rcv_buffer->dropUpTo(msg_seqno);
    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady());
    // All memory units are expected to be freed.
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

TEST_F(CRcvBufferReadMsg, MsgOrderScraps)
{
    // Ok, in this test we're filling the message this way:
    // 1. We have an empty packet in the first cell.
    // 2. This is followed by a 5-packet message that is valid.
    // 3. This is followed by empty, valid, empty, valid, valid packet,
    //    where all valid packets belong to the same message.
    // 4. After that there should be 3-packet valid message.
    // 5. We deploy drop request to that second scrapped message.
    // 6. We read one message. Should be the first message.
    // 7. We read one message. Should be the last message.

    auto& rcv_buffer = *m_rcv_buffer.get();

    // 1, 2
    addMessage(5,// packets
            2, // msgno
            m_init_seqno + 1,
            true);

    // LAYOUT:                                 10  11  12  13
    // [0] [1] [2] [3] [4] [5] [6] [7] [8] [9] [A] [B] [C] [D] [E] [F]
    //  *  (2   2   2   2   2)  *   3   *   3   3) (4   4   4)

    // 3
    addPacket(
            m_init_seqno + 7,
            3,
            false, false, // subsequent
            true);

    addPacket(
            m_init_seqno + 9,
            3,
            false, false, // subsequent
            true);

    addPacket(
            m_init_seqno + 10,
            3,
            false, true, // last
            true);

    // 4
    addMessage(3, // packets
            4, // msgno
            m_init_seqno + 11,
            true);

    // 5
    EXPECT_GT(rcv_buffer.dropMessage(m_init_seqno+8, m_init_seqno+8, 3, CRcvBuffer::KEEP_EXISTING), 0);

    // 6
    array<char, m_payload_sz*5> buff;
    SRT_MSGCTRL mc;
    pair<int32_t, int32_t> seqrange;
    EXPECT_TRUE(rcv_buffer.readMessage(buff.data(), buff.size(), (mc), (&seqrange)) == m_payload_sz*5);
    EXPECT_EQ(mc.msgno, 2);
    EXPECT_EQ(seqrange, make_pair(m_init_seqno+1, m_init_seqno+5));

    CRcvBuffer::InsertInfo ii;
    rcv_buffer.getAvailInfo((ii));
    EXPECT_EQ(ii.first_seq.val(), m_init_seqno+11);

    // 7
    EXPECT_TRUE(rcv_buffer.readMessage(buff.data(), buff.size(), (mc), (&seqrange)) == m_payload_sz*3);
    EXPECT_EQ(mc.msgno, 4);
    EXPECT_EQ(seqrange, make_pair(m_init_seqno+11, m_init_seqno+13));

}

// One message (4 packets) is added to the buffer after a message with "in order" flag.
// Read in order
TEST_F(CRcvBufferReadMsg, MsgOutOfOrderAfterInOrder)
{
    const size_t msg_pkts = 4;
    // 1. Add one packet with inOrder=true and one message (4 packets) with inOrder=false
    EXPECT_EQ(addMessage(msg_pkts, 3, m_init_seqno + 2 * msg_pkts, true), 0);
    EXPECT_EQ(addMessage(msg_pkts, 1, m_init_seqno, false), 0);
    EXPECT_EQ(addMessage(msg_pkts, 2, m_init_seqno + msg_pkts, true), 0);
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());

    // 2. Read messages in order
    const size_t                      msg_bytelen = msg_pkts * m_payload_sz;
    std::array<char, 2 * msg_bytelen> buff;
    SRT_MSGCTRL mc;
    for (int msg_i = 0; msg_i < 3; ++msg_i)
    {
        EXPECT_TRUE(m_rcv_buffer->isRcvDataReady());
        EXPECT_EQ(m_rcv_buffer->readMessage(buff.data(), buff.size(), (mc)), (int) msg_bytelen);
        for (size_t i = 0; i < msg_pkts; ++i)
        {
            EXPECT_TRUE(verifyPayload(buff.data() + i * m_payload_sz, m_payload_sz, int(m_init_seqno + msg_i * msg_pkts + i)));
        }
    }

    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady());
}

/// One packet is added to the buffer. Can be read on TSBPD-readiness.
///
/// 1. insert
///   | 
/// +---+  ---+---+---+---+---+   +---+
/// | 1 |   0 | 0 | 0 | 0 | 0 |...| 0 | m_pUnit[]
/// +---+  ---+---+---+---+---+   +---+
///   |
/// 2. read
///
TEST_F(CRcvBufferReadMsg, OnePacketTSBPD)
{
    const size_t msg_pkts = 1;

    m_rcv_buffer->setTsbPdMode(m_tsbpd_base, false, m_delay);

    const int packet_ts = 0;
    // Adding one message. Note that all packets have the out of order flag
    // set to false by default in TSBPD mode, but this flag is ignored.
    EXPECT_EQ(addMessage(msg_pkts, 1, m_init_seqno, true, packet_ts), 0);

    const size_t msg_bytelen = msg_pkts * m_payload_sz;
    array<char, 2 * msg_bytelen> buff;

    // Confirm adding to the same location returns an error.
    EXPECT_EQ(addMessage(msg_pkts, 1, m_init_seqno, true, packet_ts), -1);

    // There is one packet in the buffer, but not ready to read after delay/2
    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady(m_tsbpd_base + (m_delay / 2)));
    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady(m_tsbpd_base + m_delay - sync::microseconds_from(1)));
    // There is one packet in the buffer ready to read after delay
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady(m_tsbpd_base + m_delay));
    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady(m_tsbpd_base + m_delay + sync::microseconds_from(1)));

    // Read out the first message
    SRT_MSGCTRL mc;
    const int read_len = m_rcv_buffer->readMessage(buff.data(), buff.size(), (mc));
    EXPECT_EQ(read_len, (int) msg_bytelen);

    EXPECT_TRUE(verifyPayload(buff.data(), read_len, m_init_seqno));

    // Check the state after a packet was read
    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady(m_tsbpd_base + m_delay));
    EXPECT_EQ(addMessage(msg_pkts, 1, m_init_seqno, false), -2);

    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady(m_tsbpd_base + m_delay));
}

/// TSBPD = ON, a ready-to-play packet is preceded by a missing packet.
/// The read-rediness must be signalled, and a packet must be read after the missing
/// one is dropped.
/// The TSBPD delay is set to 200 ms. This means, that the packet can be played
/// not earlier than after 200200 microseconds from the peer start time.
/// The peer start time is set to 100000 us.
///
/// 
/// |<m_iMaxPosInc>|
/// |          /
/// |        /
/// |       |
/// +---+---+---+---+---+---+   +---+
/// | 0 | 1 | 0 | 0 | 0 | 0 |...| 0 | m_pUnit[]
/// +---+---+---+---+---+---+   +---+
/// |       |
/// |       \__last pkt received
/// |
/// \___ m_iStartPos: first message to read
///  \___ m_iLastAckPos: last ack sent
///
/// m_pUnit[i]->m_iFlag: 0:free, 1:good, 2:passack, 3:dropped
///
TEST_F(CRcvBufferReadMsg, TSBPDGapBeforeValid)
{
    m_rcv_buffer->setTsbPdMode(m_tsbpd_base, false, m_delay);
    // Add a solo packet to position m_init_seqno + 1 with timestamp 200 us
    const int seqno = m_init_seqno + 1;
    const int32_t pkt_ts = 200;
    EXPECT_EQ(addMessage(1, 2, seqno, false, pkt_ts), 0);

    const auto readready_timestamp = m_tsbpd_base + sync::microseconds_from(pkt_ts) + m_delay;
    // Check that getFirstValidPacketInfo() returns first valid packet.
    const auto pkt_info = m_rcv_buffer->getFirstValidPacketInfo();
    EXPECT_EQ(pkt_info.tsbpd_time, readready_timestamp);
    EXPECT_EQ(pkt_info.seqno, seqno);
    EXPECT_TRUE(pkt_info.seq_gap);

    // The packet can't be read because there is a missing packet preceding.
    EXPECT_FALSE(m_rcv_buffer->isRcvDataReady(readready_timestamp));

    const int seq_gap_len = CSeqNo::seqoff(m_rcv_buffer->getStartSeqNo(), pkt_info.seqno);
    EXPECT_GT(seq_gap_len, 0);
    if (seq_gap_len > 0)
    {
        m_rcv_buffer->dropUpTo(pkt_info.seqno);
    }

    EXPECT_TRUE(m_rcv_buffer->isRcvDataReady(readready_timestamp));

    const size_t msg_bytelen = m_payload_sz;
    array<char, 2 * msg_bytelen> buff;
    EXPECT_EQ(readMessage(buff.data(), buff.size()), (int) msg_bytelen);
    EXPECT_TRUE(verifyPayload(buff.data(), m_payload_sz, seqno));
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}


class CRcvBufferReadStream
    : public CRcvBufferReadMsg
{
protected:
    CRcvBufferReadStream()
        : CRcvBufferReadMsg(false)
    {}

    virtual ~CRcvBufferReadStream() { }
};


// Add ten packets to the buffer in stream mode, read some of them.
// Try to add packets to occupied positions.
TEST_F(CRcvBufferReadStream, ReadSinglePackets)
{
    const size_t num_pkts = 10;
    ASSERT_LT(num_pkts, m_buff_size_pkts);
    for (size_t i = 0; i < num_pkts; ++i)
    {
        EXPECT_EQ(addPacket(CSeqNo::incseq(m_init_seqno, i), 0, false, false), 0);
    }

    // The available buffer size remains the same
    // The value is reported by SRT receiver like this:
    // data[ACKD_BUFFERLEFT] = m_pRcvBuffer->getAvailBufSize();
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);
    EXPECT_TRUE(hasAvailablePackets());

    // Now acknowledge two packets
    const int ack_pkts = 2;
    ackPackets(2);
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1 - ack_pkts);
    EXPECT_TRUE(hasAvailablePackets());

    std::array<char, m_payload_sz> buff;
    for (int i = 0; i < ack_pkts; ++i)
    {
        const size_t res = m_rcv_buffer->readBuffer(buff.data(), int(buff.size()));
        EXPECT_TRUE(size_t(res) == m_payload_sz);
        EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - ack_pkts + i);
        EXPECT_TRUE(verifyPayload(buff.data(), res, CSeqNo::incseq(m_init_seqno, i)));
    }

    // Add packet to the position of oackets already read.
    // Can't check the old buffer, as it does not handle a negative offset.
    EXPECT_EQ(addPacket(m_init_seqno, 0), -2);

    // Add packet to a non-empty position.
    EXPECT_EQ(addPacket(CSeqNo::incseq(m_init_seqno, ack_pkts), 0), -1);

    const size_t num_pkts_left = num_pkts - ack_pkts;
    ackPackets(num_pkts_left);
    for (size_t i = 0; i < num_pkts_left; ++i)
    {
        const int res = m_rcv_buffer->readBuffer(buff.data(), int(buff.size()));
        EXPECT_TRUE(size_t(res) == m_payload_sz);
        EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - num_pkts_left + i);
        EXPECT_TRUE(verifyPayload(buff.data(), res, CSeqNo::incseq(m_init_seqno, ack_pkts + i)));
    }
#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}


// Add packets to the buffer in stream mode. Read fractional number of packets
// to confirm a partially read packet stays in the buffer and is read properly afterwards.
TEST_F(CRcvBufferReadStream, ReadFractional)
{
    const size_t num_pkts = 10;
    ASSERT_LT(num_pkts, m_buff_size_pkts);
    for (size_t i = 0; i < num_pkts; ++i)
    {
        EXPECT_EQ(addPacket(CSeqNo::incseq(m_init_seqno, i), 0, false, false), 0);
    }

    // The available buffer size remains the same
    // The value is reported by SRT receiver like this:
    // data[ACKD_BUFFERLEFT] = m_pRcvBuffer->getAvailBufSize();
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);
    EXPECT_TRUE(hasAvailablePackets());

    array<char, m_payload_sz * num_pkts> buff;

    const size_t nfull_pkts = 2;
    const size_t num_bytes1 = nfull_pkts * m_payload_sz + m_payload_sz / 2;
    const int res1 = m_rcv_buffer->readBuffer(buff.data(), num_bytes1);
    EXPECT_TRUE(size_t(res1) == num_bytes1);
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);
    EXPECT_TRUE(hasAvailablePackets());

    const size_t num_bytes2 = m_payload_sz * (num_pkts - nfull_pkts - 1) + m_payload_sz / 2;

    const int res2 = m_rcv_buffer->readBuffer(buff.data() + num_bytes1, int(buff.size() - num_bytes1));
    EXPECT_TRUE(size_t(res2) == num_bytes2);
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);
    EXPECT_FALSE(hasAvailablePackets());
    ackPackets(num_pkts); // Move the reference ACK position.
    EXPECT_EQ(getAvailBufferSize(), m_buff_size_pkts - 1);

    for (size_t i = 0; i < num_pkts; ++i)
    {
        EXPECT_TRUE(verifyPayload(buff.data() + i * m_payload_sz, m_payload_sz, CSeqNo::incseq(m_init_seqno, i))) << "i = " << i;
    }

#if USE_RECEIVER_UNIT_POOL
    EXPECT_EQ(m_unit_queue->total_size(), m_buff_size_pkts);
#else
    EXPECT_EQ(m_unit_queue->size(), m_unit_queue->capacity());
#endif
}

#if USE_RECEIVER_UNIT_POOL

TEST(CPacketUnitPool, Basic)
{
    srt::TestInit tini;

    CPacketUnitPool upool (32, 1456);

    upool.setMaxSeries(16);

    // The multiplexer has found muxer_series empty, so it
    // requests a bunch
    EXPECT_TRUE(upool.hand_refill());

    // The muxer should use the last item in `muxer_series` to read
    // the data; we fake here that t he data is read.

    const char packet_data[] = "W938RHZPSFOIVDNHSZILURNLSIVEUFHnliSZUVBRYZNKIFUGVYHZLSEUKXHKI";

    size_t packet_data_size = sizeof(packet_data);

    CPacketUnitPool::Unit* pe = upool.hand_peek();
    ASSERT_TRUE(bool(pe)); // make sure not NULL

    memcpy((pe->m_Packet.m_pcData), packet_data, packet_data_size);
    pe->m_Packet.setLength(packet_data_size);
    pe->m_Packet.set_seqno(12345);
    pe->m_Packet.set_msgflags(10);
    pe->m_Packet.set_timestamp(123123123);
    pe->m_Packet.set_id(2);

    // Ok, the packet was read from the socket and identified
    // as data. Put it into the receiver buffer

    // THIS PART WOULD HAVE TO BE PART OF THE RECEIVER BUFFER.
    struct BufferEntry
    {
        int status;
        CPacketUnitPool::UnitPtr entry;
    };
    deque<BufferEntry> buffer;

    buffer.push_back(BufferEntry());

    // Buffer accessed, store the entry
    BufferEntry& be = buffer.back();
    be.status = 1; // We place an existing unit there.

    EXPECT_TRUE(upool.hand_pull((be.entry)));

    // Simulate reading from the buffer

    char tmpbuf[1024];
    memcpy((tmpbuf), be.entry->m_Packet.m_pcData, be.entry->m_Packet.getLength());

    EXPECT_EQ(be.entry->m_Packet.getLength(), packet_data_size);
    tmpbuf[1023] = 0;
    string readbuf_test = tmpbuf;
    string data_pattern = packet_data;

    EXPECT_EQ(readbuf_test, data_pattern);

    // Unit extracted from the buffer,
    // remove it and return it to the pool.

    upool.returnUnit(buffer.front().entry);
    buffer.pop_front();

    EXPECT_TRUE(buffer.empty());


}
#endif

#if USE_RECEIVER_UNIT_POOL
static CPacketUnitPool::UnitPtr preparePacket(CPacketUnitPool& src, const std::string& contents)
{
    CPacketUnitPool::UnitPtr u;
    src.hand_pull((u));

    contents.copy(u->m_Packet.m_pcData, contents.size());
    u->m_Packet.m_pcData[contents.size()] = 0; // string::copy doesn't NUL-terminate
    u->m_Packet.setLength(contents.size()+1);

    return u;
}
#else
static CUnit* preparePacket(CUnit (&src)[16], const std::string& contents)
{
    for (int i = 0; i < 16; ++i)
    {
        if (src[i].m_bTaken)
            continue;

        // We got it, allocate the packet
        CUnit* u = &src[i];

        u->m_Packet.allocate(contents.size()+2);
        contents.copy(u->m_Packet.m_pcData, contents.size());
        u->m_Packet.m_pcData[contents.size()] = 0; // string::copy doesn't NUL-terminate
        u->m_Packet.setLength(contents.size()+1);
        u->m_bTaken = true;
        return u;
    }

    return NULL;
}
#endif

TEST(CRcvBufferInternal, EntryLoop)
{
    // NOTE this test is tricky. Uses CUnitQueue as a fake,
    // while making units in another array. This is because this UQ
    // will be used by the receiver buffer in destructor, should
    // give back all units.
    // XXX Consider using the real allocation from CUnitQueue,
    // although it may have to be reworked anyway after changing
    // to CPacketUnitPool.
    using LoopStatus = typename CRcvBuffer::LoopStatus;
    using Entry = CRcvBuffer::Entry;

#if USE_RECEIVER_UNIT_POOL
    using UnitHandle = CPacketUnitPool::UnitPtr;
    CPacketUnitPool source_units(32, 1500);
    CRcvBuffer cibuffer(1000, 32, &source_units, false);
#else
    using UnitHandle = CUnit*;
    CRcvBuffer::Unit source_units[16];
    CRcvBuffer::UnitQueue uq (32, 1500);
    CRcvBuffer cibuffer(1000, 32, &uq, false);
#endif

    UnitHandle u1 = preparePacket(source_units, "one");
    cibuffer.access(20) = Entry(u1);
    UnitHandle u2 = preparePacket(source_units, "two");
    cibuffer.access(22) = Entry(u2);

    std::string out;

    size_t lastx = cibuffer.walkEntries(15, 23, [&out] (CRcvBuffer::Entry& entry) -> LoopStatus {
            if (!entry.pUnit)
                return LoopStatus::CONTINUE;
            const char* cell = entry.pUnit->m_Packet.m_pcData;
            out += cell;
            return LoopStatus::CONTINUE;
    });

    EXPECT_EQ(lastx, size_t(23));
    EXPECT_EQ(out, "onetwo"s);

    cibuffer.drop(15);
    EXPECT_EQ(cibuffer.startPos(), 15);

    lastx = cibuffer.walkEntries(3, 10, [&out] (CRcvBuffer::Entry& entry) -> LoopStatus {
            if (!entry.pUnit)
                return LoopStatus::CONTINUE;
            const char* cell = entry.pUnit->m_Packet.m_pcData;
            out += cell;
            return LoopStatus::CONTINUE;
    });

    EXPECT_EQ(lastx, size_t(10));

}


