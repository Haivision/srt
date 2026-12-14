/*
 * SRT - Secure, Reliable, Transport
 * Copyright (c) 2020 Haivision Systems Inc.
 * 
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 * 
 * Based on the proposal by Russell Greene (Issue #440)
 *
 */

#include <gtest/gtest.h>
#include "test_env.h"

#ifdef _WIN32
#define INC_SRT_WIN_WINTIME // exclude gettimeofday from srt headers
#endif

#include "srt.h"
#include "netinet_any.h"
#include "hvu_threadname.h"

#include <array>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <thread>
#include <fstream>
#include <ctime>
#include <random>
#include <string>
#include <vector>
#include <atomic>

//#pragma comment (lib, "ws2_32.lib")

TEST(FileTransmission, Upload)
{
    srt::TestInit srtinit;

    // Generate the source file
    // We need a file that will contain more data
    // than can be contained in one sender buffer.

    SRTSOCKET sock_lsn = srt_create_socket(), sock_clr = srt_create_socket();

    const int tt = SRTT_FILE;
    srt_setsockflag(sock_lsn, SRTO_TRANSTYPE, &tt, sizeof tt);
    srt_setsockflag(sock_clr, SRTO_TRANSTYPE, &tt, sizeof tt);

    // Shrink the buffers. What this test requires is that the payload exceeds one
    // sender buffer (see `filesize` below, still 7x), not that it is large in absolute
    // terms. With the SRTT_FILE default of ~12MB that meant pushing 84MB over the
    // loopback, which dominated the runtime. The ratio - and therefore the coverage of
    // buffer wraparound, blocking sends and the graceful EOF on close - is unchanged.
    const int bufsize = 1024 * 1024;
    ASSERT_EQ(srt_setsockflag(sock_lsn, SRTO_SNDBUF, &bufsize, sizeof bufsize), SRT_STATUS_OK);
    ASSERT_EQ(srt_setsockflag(sock_lsn, SRTO_RCVBUF, &bufsize, sizeof bufsize), SRT_STATUS_OK);
    ASSERT_EQ(srt_setsockflag(sock_clr, SRTO_SNDBUF, &bufsize, sizeof bufsize), SRT_STATUS_OK);
    ASSERT_EQ(srt_setsockflag(sock_clr, SRTO_RCVBUF, &bufsize, sizeof bufsize), SRT_STATUS_OK);

    // Configure listener 
    sockaddr_in sa_lsn = sockaddr_in();
    sa_lsn.sin_family = AF_INET;
    sa_lsn.sin_addr.s_addr = INADDR_ANY;
    sa_lsn.sin_port = htons(5555);

    MAKE_UNIQUE_SOCK(sock_lsn_u, "listener", sock_lsn);
    MAKE_UNIQUE_SOCK(sock_clr_u, "listener", sock_clr);

    // Find unused a port not used by any other service.    
    // Otherwise srt_connect may actually connect.
    SRTSTATUS bind_res = SRT_ERROR;
    std::cout << "Looking for a free port... " << std::flush;
    for (int port = 5000; port <= 5555; ++port)
    {
        sa_lsn.sin_port = htons(port);
        bind_res = srt_bind(sock_lsn, (sockaddr*)&sa_lsn, sizeof sa_lsn);
        int bind_err = srt_getlasterror(NULL);
        if (bind_res == SRT_STATUS_OK)
        {
            std::cout << "Running test on port " << port << "\n";
            break;
        }

        ASSERT_TRUE(bind_err == SRT_EINVOP) << "Bind failed not due to an occupied port. Result " << bind_err;
    }

    ASSERT_GE((int)bind_res, 0);

    srt_bind(sock_lsn, (sockaddr*)&sa_lsn, sizeof sa_lsn);

    int optval = 0;
    int optlen = sizeof optval;
    ASSERT_EQ(srt_getsockflag(sock_lsn, SRTO_SNDBUF, &optval, &optlen), 0);
    const size_t filesize = 7 * optval;

    {
        std::cout << "WILL CREATE source file with size=" << filesize << " (= 7 * " << optval << "[sndbuf])\n";
        std::ofstream outfile("file.source", std::ios::out | std::ios::binary);
        ASSERT_EQ(!!outfile, true) << srt_getlasterror_str();

        std::random_device rd;
        std::mt19937 mtrd(rd());

        // Generate in blocks. Writing byte-by-byte through uniform_int_distribution
        // used to cost seconds for a file this size, all of it pure test overhead -
        // the payload only has to be non-trivial, not cryptographically random.
        std::vector<char> block(64 * 1024);
        for (size_t done = 0; done < filesize; )
        {
            const size_t chunk = std::min(block.size(), filesize - done);
            for (size_t i = 0; i < chunk; i += sizeof(uint32_t))
            {
                const uint32_t v = mtrd();
                memcpy(block.data() + i, &v, std::min(sizeof(uint32_t), chunk - i));
            }
            outfile.write(block.data(), chunk);
            done += chunk;
        }
        ASSERT_EQ(!!outfile, true);
    }

    srt_listen(sock_lsn, 1);

    // Start listener-receiver thread

    std::atomic<bool> thread_exit { false };

    std::cout << "Running accept [A] thread\n";

    auto client = std::thread([&]
    {
        hvu::ThreadName::set("TEST_RCV");
        SRTSOCKET accepted_sock;
        try
        {
            sockaddr_in remote;
            int len = sizeof remote;
            std::cout << "[A] waiting for connection\n";
            accepted_sock = srt_accept(sock_lsn, (sockaddr*)&remote, &len);
            EXPECT_GT(accepted_sock, 0) << srt_getlasterror_str();

            if (accepted_sock == SRT_INVALID_SOCK)
            {
                EXPECT_NE(srt_close(sock_lsn), SRT_ERROR);
                return;
            }

            std::ofstream copyfile("file.target", std::ios::out | std::ios::trunc | std::ios::binary);
            std::vector<char> buf(1456);

            std::cout << "[A] Connected, reading data...\n";

            int nblocks = 0, nbytes = 0;
            for (;;)
            {
                int n = srt_recv(accepted_sock, buf.data(), 1456);
                EXPECT_NE(n, SRT_ERROR) << "FAILURE: " << srt_getlasterror_str() << " (extracted up to " << nbytes << " bytes)";
                if (n == 0)
                {
                    std::cout << "[A] Received 0 bytes, breaking.\n";
                    break;
                }
                else if (n == -1)
                {
                    std::cout << "[A] READ FAILED, breaking anyway\n";
                    break;
                }

                if (!nblocks)
                    std::cout << "[A] READING STARTED\n";

                nblocks++;
                nbytes += n;

                //std::cout << "<." << std::flush;

                // Write to file any amount of data received
                copyfile.write(buf.data(), n);
            }
            std::cout << "[A] Written total of " << nbytes << "B (" << nblocks << " blocks)\n";
        }
        catch (...)
        {
            std::cout << "[A] EXCEPTION (unexpected)\n";
        }
        std::cout << "[A] Closing socket\n";

        EXPECT_NE(srt_close(accepted_sock), SRT_ERROR);

        std::cout << "[A] Exit\n";
        thread_exit = true;
    });

    sockaddr_in sa = sockaddr_in();
    sa.sin_family = AF_INET;
    sa.sin_port = sa_lsn.sin_port;
    ASSERT_EQ(inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr), 1);

    try
    {
        std::cout << "Connecting...\n";
        SRTSOCKET conn = srt_connect(sock_clr, (sockaddr*)&sa, sizeof(sa));
        ASSERT_NE(conn, SRT_INVALID_SOCK);

        std::cout << "Connection initialized" << std::endl;

        std::ifstream ifile("file.source", std::ios::in | std::ios::binary);
        std::vector<char> buf(1456);

        std::cout << "Reading file and sending...\n";
        int nblocks = 0, nbytes = 0;
        for (;;)
        {
            size_t n = ifile.read(buf.data(), 1456).gcount();
            size_t shift = 0;
            int st = -1;
            while (n > 0)
            {
                st = srt_send(sock_clr, buf.data()+shift, int(n));
                EXPECT_GT(st, 0) << srt_getlasterror_str();
                if (st < 0)
                    break;

                ++nblocks;
                nbytes += st;

                //std::cout << ".>" << std::flush;

                n -= st;
                shift += st;
            }

            if (st < 0)
            {
                std::cout << "SENDING INTERRUPTED, status=" << st << std::endl;
                break;
            }

            if (ifile.eof())
            {
                std::cout << "SENDING COMPLETE " << nbytes << "B (" << nblocks << " blocks)\n";
                break;
            }

            EXPECT_EQ(ifile.good(), true);
        }

        // Finished sending, close the socket
        std::cout << "\nFinished sending, closing sockets:\n";
        srt_close(sock_clr);
        srt_close(sock_lsn);
    }
    catch( ...)
    {
        std::cout << "EXCEPTION!\n";
    }

    std::cout << "Sockets closed, joining receiver thread\n";
    client.join();

    std::ifstream tarfile("file.target", std::ios::in | std::ios::binary);
    EXPECT_EQ(!!tarfile, true);

    tarfile.seekg(0, std::ios::end);
    size_t tar_size = tarfile.tellg();
    EXPECT_EQ(tar_size, filesize);

    std::cout << "Comparing files\n";
    // Compare files

    // Theoretically it should work if you just rewind to 0, but
    // on Windows this somehow doesn't work. 
    tarfile.close();
    tarfile.open("file.target", std::ios::in | std::ios::binary);

    std::ifstream ifile("file.source", std::ios::in | std::ios::binary);

    // Compare in blocks. The byte-by-byte variant ran one EXPECT_EQ per byte, which for
    // a file this size cost seconds; on mismatch we still report the exact offset.
    {
        std::vector<char> sbuf(64 * 1024), tbuf(64 * 1024);
        size_t offset = 0;
        while (offset < tar_size)
        {
            const size_t chunk = std::min(sbuf.size(), tar_size - offset);
            const size_t sn = size_t(ifile.read(sbuf.data(), chunk).gcount());
            const size_t tn = size_t(tarfile.read(tbuf.data(), chunk).gcount());
            ASSERT_EQ(sn, chunk) << "source file too short at offset " << offset;
            ASSERT_EQ(tn, chunk) << "target file too short at offset " << offset;

            if (memcmp(sbuf.data(), tbuf.data(), chunk) != 0)
            {
                size_t bad = 0;
                while (bad < chunk && sbuf[bad] == tbuf[bad])
                    ++bad;
                FAIL() << "Files differ at offset " << (offset + bad) << ": source="
                       << int((unsigned char)sbuf[bad]) << " target=" << int((unsigned char)tbuf[bad]);
            }
            offset += chunk;
        }
    }

    EXPECT_EQ(ifile.get(), EOF);
    EXPECT_EQ(tarfile.get(), EOF);

    if (srt::TestEnv::me->OptionPresent("dont-remove"))
        return;

    remove("file.source");
    remove("file.target");
}


TEST(Transmission, FileUploadInterrupted)
{
    srt::TestInit srtinit;
    srtinit.HandlePerTestOptions();

    // Generate the source file
    // We need a file that will contain more data
    // than can be contained in one sender buffer.

    SRTSOCKET sock_lsn = srt_create_socket(), sock_clr = srt_create_socket();

    const int tt = SRTT_FILE;
    srt_setsockflag(sock_lsn, SRTO_TRANSTYPE, &tt, sizeof tt);
    srt_setsockflag(sock_clr, SRTO_TRANSTYPE, &tt, sizeof tt);

    // Configure listener 
    sockaddr_in sa_lsn = sockaddr_in();
    sa_lsn.sin_family = AF_INET;
    sa_lsn.sin_addr.s_addr = INADDR_ANY;
    sa_lsn.sin_port = htons(5555);

    MAKE_UNIQUE_SOCK(sock_lsn_u, "listener", sock_lsn);
    MAKE_UNIQUE_SOCK(sock_clr_u, "listener", sock_clr);

    // Find unused a port not used by any other service.    
    // Otherwise srt_connect may actually connect.
    int bind_res = -1;
    std::cout << "Looking for a free port... " << std::flush;
    for (int port = 5000; port <= 5555; ++port)
    {
        sa_lsn.sin_port = htons(port);
        bind_res = srt_bind(sock_lsn, (sockaddr*)&sa_lsn, sizeof sa_lsn);
        if (bind_res == 0)
        {
            std::cout << "Running test on port " << port << "\n";
            break;
        }

        ASSERT_TRUE(bind_res == SRT_EINVOP) << "Bind failed not due to an occupied port. Result " << bind_res;
    }

    ASSERT_GE(bind_res, 0);

    srt_bind(sock_lsn, (sockaddr*)&sa_lsn, sizeof sa_lsn);

    int optval = 0;
    int optlen = sizeof optval;
    ASSERT_EQ(srt_getsockflag(sock_lsn, SRTO_SNDBUF, &optval, &optlen), 0);
    const size_t filesize = 7 * optval;

    {
        std::cout << "WILL CREATE source file with size=" << filesize << " (= 7 * " << optval << "[sndbuf])\n";
        std::ofstream outfile("file.source", std::ios::out | std::ios::binary);
        ASSERT_EQ(!!outfile, true) << srt_getlasterror_str();

        std::random_device rd;
        std::mt19937 mtrd(rd());
        std::uniform_int_distribution<short> dis(0, UINT8_MAX);

        for (size_t i = 0; i < filesize; ++i)
        {
            char outbyte = dis(mtrd);
            outfile.write(&outbyte, 1);
        }
    }

    srt_listen(sock_lsn, 1);

    // Start listener-receiver thread

    std::atomic<bool> thread_exit { false };

    std::cout << "Running accept [A] thread\n";

    auto client = std::thread([&]
    {
        sockaddr_in remote;
        int len = sizeof remote;
        std::cout << "[A] waiting for connection\n";
        const SRTSOCKET accepted_sock = srt_accept(sock_lsn, (sockaddr*)&remote, &len);
        ASSERT_GT(accepted_sock, 0);

        if (accepted_sock == SRT_INVALID_SOCK)
        {
            std::cerr << srt_getlasterror_str() << std::endl;
            EXPECT_NE(srt_close(sock_lsn), SRT_ERROR);
            return;
        }

        std::ofstream copyfile("file.target", std::ios::out | std::ios::trunc | std::ios::binary);

        std::vector<char> buf(1456);

        std::cout << "[A] Connected, reading data...\n";
        int n = srt_recv(accepted_sock, buf.data(), 1456);
        EXPECT_NE(n, -1);

        // Read one, then immediately close the socket and exit.
        std::cout << "[A] Closing socket\n";

        EXPECT_NE(srt_close(accepted_sock), SRT_ERROR);

        std::cout << "[A] Exit\n";
        thread_exit = true;
    });

    sockaddr_in sa = sockaddr_in();
    sa.sin_family = AF_INET;
    sa.sin_port = sa_lsn.sin_port;
    ASSERT_EQ(inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr), 1);

    std::cout << "Connecting...\n";
    srt_connect(sock_clr, (sockaddr*)&sa, sizeof(sa));

    std::cout << "Connection initialized" << std::endl;

    std::ifstream ifile("file.source", std::ios::in | std::ios::binary);
    std::vector<char> buf(1456);

    std::cout << "Reading file and sending...\n";
    bool stop = false;
    for (;;)
    {
        size_t n = ifile.read(buf.data(), 1456).gcount();
        size_t shift = 0;
        while (n > 0)
        {
            const int st = srt_send(sock_clr, buf.data()+shift, int(n));
            if (st == SRT_ERROR)
            {
                std::cout << "SEND ERROR: " << srt_getlasterror_str() << " - ignoring.\n";
                stop = true;
                break;
            }

            n -= st;
            shift += st;
        }

        if (ifile.eof() || stop)
        {
            break;
        }

        ASSERT_EQ(ifile.good(), true);
    }

    // Finished sending, close the socket
    std::cout << "Finished sending, closing sockets:\n";
    srt_close(sock_clr);
    srt_close(sock_lsn);

    std::cout << "Sockets closed, joining receiver thread\n";
    client.join();

    remove("file.source");
    remove("file.target");

}

TEST(FileTransmission, Setup46)
{
    using namespace srt;
    SRTST_REQUIRES(IPv6);
    TestInit srtinit;

    MAKE_UNIQUE_SOCK(sock_lsn, "listener", srt_create_socket());
    MAKE_UNIQUE_SOCK(sock_clr, "caller", srt_create_socket());

    const int tt = SRTT_FILE;
    srt_setsockflag(sock_lsn, SRTO_TRANSTYPE, &tt, sizeof tt);
    srt_setsockflag(sock_clr, SRTO_TRANSTYPE, &tt, sizeof tt);

    std::cout << "Socket: listener=@" << sock_lsn << " caller=@" << sock_clr << std::endl;

    // Setup a connection with IPv6 caller and IPv4 listener,
    // then send data of 1456 size and make sure two packets were used.

    // So first configure a caller for IPv6 socket, capable of
    // using IPv4. As the IP version isn't specified now when
    // creating a socket, force binding explicitly.

    // This creates the "any" spec for IPv6 with port = 0
    sockaddr_any sa(AF_INET6);

    int ipv4_and_ipv6 = 0;
    ASSERT_NE(srt_setsockflag(sock_clr, SRTO_IPV6ONLY, &ipv4_and_ipv6, sizeof ipv4_and_ipv6), -1);

    ASSERT_NE(srt_bind(sock_clr, sa.get(), sa.size()), -1);

    int connect_port = 5555;

    // Configure listener 
    sockaddr_in sa_lsn = sockaddr_in();
    sa_lsn.sin_family = AF_INET;
    sa_lsn.sin_addr.s_addr = INADDR_ANY;
    sa_lsn.sin_port = htons(connect_port);

    // Find unused a port not used by any other service.    
    // Otherwise srt_connect may actually connect.
    int bind_res = -1;
    for (connect_port = 5000; connect_port <= 5555; ++connect_port)
    {
        sa_lsn.sin_port = htons(connect_port);
        bind_res = srt_bind(sock_lsn, (sockaddr*)&sa_lsn, sizeof sa_lsn);
        if (bind_res == 0)
        {
            std::cout << "Running test on port " << connect_port << "\n";
            break;
        }

        ASSERT_TRUE(bind_res == SRT_EINVOP) << "Bind failed not due to an occupied port. Result " << bind_res;
    }

    ASSERT_GE(bind_res, 0);

    srt_listen(sock_lsn, 1);

    ASSERT_EQ(inet_pton(AF_INET6, "::FFFF:127.0.0.1", &sa.sin6.sin6_addr), 1);

    sa.hport(connect_port);

    ASSERT_EQ(srt_connect(sock_clr, sa.get(), sa.size()), 0);

    MAKE_UNIQUE_SOCK(sock_acp, "accepted", srt_accept(sock_lsn, sa.get(), &sa.len));
    ASSERT_NE(sock_acp, SRT_INVALID_SOCK);
    std::cout << "Accepted: @" << sock_acp << std::endl;

    const size_t SIZE = 1454; // Max payload for IPv4 minus 2 - still more than 1444 for IPv6
    char buffer[SIZE];

    std::random_device rd;
    std::mt19937 mtrd(rd());
    std::uniform_int_distribution<short> dis(0, UINT8_MAX);

    for (size_t i = 0; i < SIZE; ++i)
    {
        buffer[i] = dis(mtrd);
    }

    EXPECT_EQ(srt_send(sock_acp, buffer, SIZE), int(SIZE)) << srt_getlasterror_str();

    char resultbuf[SIZE];
    EXPECT_EQ(srt_recv(sock_clr, resultbuf, SIZE), int(SIZE)) << srt_getlasterror_str();

    // It should use the maximum payload size per packet reported from the option.
    int payloadsize_back = 0;
    int payloadsize_back_size = sizeof (payloadsize_back);
    EXPECT_EQ(srt_getsockflag(sock_clr, SRTO_PAYLOADSIZE, &payloadsize_back, &payloadsize_back_size), 0);
    EXPECT_EQ(payloadsize_back, SRT_MAX_PLSIZE_AF_INET);

    SRT_TRACEBSTATS snd_stats, rcv_stats;
    srt_bstats(sock_acp, &snd_stats, 0);
    srt_bstats(sock_clr, &rcv_stats, 0);

    EXPECT_EQ(snd_stats.pktSentUniqueTotal, 1);
    EXPECT_EQ(rcv_stats.pktRecvUniqueTotal, 1);

    std::cerr << "[TEST END, CLOSING UNIQUE SOCKETS]\n";
}

TEST(FileTransmission, Setup66)
{
    using namespace srt;
    SRTST_REQUIRES(IPv6);
    TestInit srtinit;

    MAKE_UNIQUE_SOCK(sock_lsn, "listener", srt_create_socket());
    MAKE_UNIQUE_SOCK(sock_clr, "caller", srt_create_socket());
    std::cout << "Socket: listener=@" << sock_lsn << " caller=@" << sock_clr << std::endl;

    const int tt = SRTT_FILE;
    srt_setsockflag(sock_lsn, SRTO_TRANSTYPE, &tt, sizeof tt);
    srt_setsockflag(sock_clr, SRTO_TRANSTYPE, &tt, sizeof tt);

    // Setup a connection with IPv6 caller and IPv4 listener,
    // then send data of 1456 size and make sure two packets were used.

    // So first configure a caller for IPv6 socket, capable of
    // using IPv4. As the IP version isn't specified now when
    // creating a socket, force binding explicitly.

    // This creates the "any" spec for IPv6 with port = 0
    sockaddr_any sa(AF_INET6);

    // Require that the connection allows both IP versions.
    int ipv4_and_ipv6 = 0;
    ASSERT_NE(srt_setsockflag(sock_clr, SRTO_IPV6ONLY, &ipv4_and_ipv6, sizeof ipv4_and_ipv6), -1);
    ASSERT_NE(srt_setsockflag(sock_lsn, SRTO_IPV6ONLY, &ipv4_and_ipv6, sizeof ipv4_and_ipv6), -1);

    ASSERT_NE(srt_bind(sock_clr, sa.get(), sa.size()), -1);

    int connect_port = 5555;

    // Configure listener 
    sockaddr_any sa_lsn(AF_INET6);

    // Find unused a port not used by any other service.    
    // Otherwise srt_connect may actually connect.
    int bind_res = -1;
    for (connect_port = 5000; connect_port <= 5555; ++connect_port)
    {
        sa_lsn.hport(connect_port);
        bind_res = srt_bind(sock_lsn, sa_lsn.get(), sa_lsn.size());
        if (bind_res == 0)
        {
            std::cout << "Running test on port " << connect_port << "\n";
            break;
        }

        ASSERT_TRUE(bind_res == SRT_EINVOP) << "Bind failed not due to an occupied port. Result " << bind_res;
    }

    ASSERT_GE(bind_res, 0);

    srt_listen(sock_lsn, 1);

    ASSERT_EQ(inet_pton(AF_INET6, "::1", &sa.sin6.sin6_addr), 1);

    sa.hport(connect_port);

    std::cout << "Connecting to: " << sa.str() << std::endl;

    int connect_result = srt_connect(sock_clr, sa.get(), sa.size());
    ASSERT_EQ(connect_result, 0) << srt_getlasterror_str();

    MAKE_UNIQUE_SOCK(sock_acp, "accepted", srt_accept(sock_lsn, sa.get(), &sa.len));
    ASSERT_NE(sock_acp, SRT_INVALID_SOCK);
    std::cout << "Accepted: @" << sock_acp << std::endl;

    const size_t SIZE = 1454; // Max payload for IPv4 minus 2 - still more than 1444 for IPv6
    char buffer[SIZE];

    std::random_device rd;
    std::mt19937 mtrd(rd());
    std::uniform_int_distribution<short> dis(0, UINT8_MAX);

    for (size_t i = 0; i < SIZE; ++i)
    {
        buffer[i] = dis(mtrd);
    }

    EXPECT_EQ(srt_send(sock_acp, buffer, SIZE), int(SIZE)) << srt_getlasterror_str();

    char resultbuf[SIZE];
    EXPECT_EQ(srt_recv(sock_clr, resultbuf, SIZE), int(SIZE)) << srt_getlasterror_str();

    // It should use the maximum payload size per packet reported from the option.
    int payloadsize_back = 0;
    int payloadsize_back_size = sizeof (payloadsize_back);
    EXPECT_EQ(srt_getsockflag(sock_clr, SRTO_PAYLOADSIZE, &payloadsize_back, &payloadsize_back_size), 0);
    EXPECT_EQ(payloadsize_back, SRT_MAX_PLSIZE_AF_INET6);
    std::cout << "Payload size: " << payloadsize_back << std::endl;

    SRT_TRACEBSTATS snd_stats, rcv_stats;
    srt_bstats(sock_acp, &snd_stats, 0);
    srt_bstats(sock_clr, &rcv_stats, 0);

    // We use the same data size that fit in 1 payload IPv4, but not IPv6.
    // Therefore sending should be here split into two packets.
    EXPECT_EQ(snd_stats.pktSentUniqueTotal, 2);
    EXPECT_EQ(rcv_stats.pktRecvUniqueTotal, 2);

}

// Messages that expire (msgttl) before their first transmission are skipped by the sender; the
// receiver then reports them as lost and the retransmission path must request their drop and go on.
// Regression (since 1.5.5): after the first such drop the sender kept requesting the same drop
// forever and no further data was sent.
TEST(Transmission, MessageTTLDropDoesNotStallSender)
{
    srt::TestInit srtinit;
    srtinit.HandlePerTestOptions();

    SRTSOCKET sock_lsn = srt_create_socket(), sock_clr = srt_create_socket();
    MAKE_UNIQUE_SOCK(sock_lsn_u, "listener", sock_lsn);
    MAKE_UNIQUE_SOCK(sock_clr_u, "caller", sock_clr);

    const int tt = SRTT_FILE;
    const bool message_api = true;
    for (SRTSOCKET s : {sock_lsn, sock_clr})
    {
        ASSERT_NE(srt_setsockflag(s, SRTO_TRANSTYPE, &tt, sizeof tt), SRT_ERROR);
        ASSERT_NE(srt_setsockflag(s, SRTO_MESSAGEAPI, &message_api, sizeof message_api), SRT_ERROR);
    }
    // Paced at 1 MB/s, a 2 MB burst stays in the sender buffer longer than its TTL.
    const int64_t maxbw = 1000000;
    ASSERT_NE(srt_setsockflag(sock_clr, SRTO_MAXBW, &maxbw, sizeof maxbw), SRT_ERROR);

    sockaddr_in sa = sockaddr_in();
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int bind_res = -1;
    for (int port = 5000; port <= 5555; ++port)
    {
        sa.sin_port = htons(port);
        bind_res = srt_bind(sock_lsn, (sockaddr*)&sa, sizeof sa);
        if (bind_res == 0)
            break;
    }
    ASSERT_EQ(bind_res, 0);
    ASSERT_NE(srt_listen(sock_lsn, 1), SRT_ERROR);
    ASSERT_NE(srt_connect(sock_clr, (sockaddr*)&sa, sizeof sa), SRT_ERROR);
    sockaddr_in remote;
    int len = sizeof remote;
    const SRTSOCKET accepted = srt_accept(sock_lsn, (sockaddr*)&remote, &len);
    ASSERT_NE(accepted, SRT_INVALID_SOCK);
    MAKE_UNIQUE_SOCK(accepted_u, "accepted", accepted);
    const int snd_timeout_ms = 5000;
    ASSERT_NE(srt_setsockflag(sock_clr, SRTO_SNDTIMEO, &snd_timeout_ms, sizeof snd_timeout_ms), SRT_ERROR);
    const int rcv_timeout_ms = 100;
    ASSERT_NE(srt_setsockflag(accepted, SRTO_RCVTIMEO, &rcv_timeout_ms, sizeof rcv_timeout_ms), SRT_ERROR);

    std::vector<char> msg(100000, 'x');
    for (int i = 0; i < 20; ++i)
    {
        SRT_MSGCTRL mc = srt_msgctrl_default;
        mc.msgttl = 100;
        mc.inorder = 1;
        ASSERT_NE(srt_sendmsg2(sock_clr, msg.data(), (int)msg.size(), &mc), SRT_ERROR);
    }
    // Let the burst expire, then send a message without TTL: it must be delivered.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    msg[0] = 'L';
    // Bound this blocking call too: the regression could leave the send queue holding m_RecvAckLock.
    ASSERT_NE(srt_sendmsg(sock_clr, msg.data(), (int)msg.size(), -1, true), SRT_ERROR);

    bool last_received = false;
    size_t received_messages = 0;
    std::vector<char> buf(msg.size() * 2);
    const auto receive_started = std::chrono::steady_clock::now();
    const auto deadline = receive_started + std::chrono::seconds(5);
    while (!last_received && std::chrono::steady_clock::now() < deadline)
    {
        const int n = srt_recvmsg(accepted, buf.data(), (int)buf.size());
        if (n == SRT_ERROR)
        {
            const int error = srt_getlasterror(NULL);
            if (error == SRT_ETIMEOUT)
                continue;

            ADD_FAILURE() << "srt_recvmsg failed with error " << error << ": " << srt_getlasterror_str();
            break;
        }

        ++received_messages;
        const size_t preview_size = std::min<size_t>(static_cast<size_t>(n), 64);
        const bool printable = std::all_of(buf.begin(), buf.begin() + n, [](char c)
        {
            return std::isprint(static_cast<unsigned char>(c)) != 0;
        });
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - receive_started).count();
        std::cout << "[MessageTTLDropDoesNotStallSender] received message #" << received_messages
                  << " after " << elapsed << " ms: " << n << " bytes, content=";
        if (printable)
        {
            std::cout << '"' << std::string(buf.data(), preview_size);
            if (static_cast<size_t>(n) > preview_size)
                std::cout << "...";
            std::cout << '"';
        }
        else
            std::cout << "<non-printable>";
        std::cout << std::endl;

        if (n == (int)msg.size() && buf[0] == 'L')
            last_received = true;
    }
    EXPECT_TRUE(last_received) << "the message sent after the TTL drops was not delivered within 5 seconds; received "
                               << received_messages << " message(s)";

    SRT_TRACEBSTATS st;
    ASSERT_NE(srt_bstats(accepted, &st, 0), SRT_ERROR);
    EXPECT_GT(st.pktRcvDropTotal, 0) << "no message expired: the test did not exercise the TTL drop";
}

namespace
{

// Returns the BUFFERLEFT field of a full UMSG_ACK packet, or -1 if this isn't one.
int AckBufferLeft(const char* data, int size)
{
    const int ACK_BUFFERLEFT_OFFSET = 16 + 3 * 4;
    if (size < ACK_BUFFERLEFT_OFFSET + 4)
        return -1;
    const uint32_t word0 = ntohl(*(const uint32_t*)data);
    if ((word0 & 0x80000000) == 0 || ((word0 >> 16) & 0x7FFF) != 2)
        return -1;
    return (int)ntohl(*(const uint32_t*)(data + ACK_BUFFERLEFT_OFFSET));
}

}

// The receiver buffer gets full and the full ACK that unblocks the sender after
// the application has read the data is lost. The receiver must repeat this ACK,
// otherwise the sender stays blocked, with nothing in flight that could trigger
// another ACK.
TEST(Transmission, LostBufferUnblockAckDoesNotStallSender)
{
    srt::TestInit srtinit;

    const int LISTEN_PORT = 5000, RELAY_PORT = 5555;

    std::atomic<bool> buffer_was_full(false), unblock_ack_dropped(false);
    srt::UdpLinkRelay relay(RELAY_PORT, LISTEN_PORT);
    relay.filter = [&](char* data, int size, bool to_caller) {
        if (!to_caller)
            return true;
        const int bufferleft = AckBufferLeft(data, size);
        if (bufferleft == 0)
        {
            buffer_was_full = true;
        }
        else if (bufferleft > 0 && buffer_was_full && !unblock_ack_dropped)
        {
            unblock_ack_dropped = true;
            return false;
        }
        return true;
    };
    ASSERT_TRUE(relay.start());

    SRTSOCKET listener = srt_create_socket(), caller = srt_create_socket();
    MAKE_UNIQUE_SOCK(listener_u, "listener", listener);
    MAKE_UNIQUE_SOCK(caller_u, "caller", caller);

    const int tt = SRTT_FILE;
    const int fc = 64;
    const int rcvbuf = fc * 1456;
    for (SRTSOCKET s : {listener, caller})
    {
        ASSERT_NE(srt_setsockflag(s, SRTO_TRANSTYPE, &tt, sizeof tt), SRT_ERROR);
        ASSERT_NE(srt_setsockflag(s, SRTO_FC, &fc, sizeof fc), SRT_ERROR);
        ASSERT_NE(srt_setsockflag(s, SRTO_RCVBUF, &rcvbuf, sizeof rcvbuf), SRT_ERROR);
    }

    srt::sockaddr_any lsa = srt::CreateAddr("127.0.0.1", LISTEN_PORT, AF_INET);
    ASSERT_NE(srt_bind(listener, lsa.get(), lsa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(listener, 1), SRT_ERROR);
    srt::sockaddr_any csa = srt::CreateAddr("127.0.0.1", RELAY_PORT, AF_INET);
    ASSERT_NE(srt_connect(caller, csa.get(), csa.size()), SRT_ERROR);
    const SRTSOCKET accepted = srt_accept(listener, NULL, NULL);
    ASSERT_NE(accepted, SRT_INVALID_SOCK);
    MAKE_UNIQUE_SOCK(accepted_u, "accepted", accepted);

    // Several times the receiver buffer size; the sender buffer takes it at once.
    std::vector<char> data(fc * 1456 * 4);
    for (size_t i = 0; i < data.size(); ++i)
        data[i] = char(i % 251);
    ASSERT_EQ(srt_send(caller, data.data(), (int)data.size()), (int)data.size());

    // Don't read until the receiver reports a full buffer.
    for (int i = 0; i < 300 && !buffer_was_full; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_TRUE(buffer_was_full) << "the receiver buffer didn't get full";

    const int rcv_timeout_ms = 3000;
    ASSERT_NE(srt_setsockflag(accepted, SRTO_RCVTIMEO, &rcv_timeout_ms, sizeof rcv_timeout_ms), SRT_ERROR);
    std::vector<char> received;
    std::vector<char> buf(data.size());
    while (received.size() < data.size())
    {
        const int n = srt_recv(accepted, buf.data(), (int)buf.size());
        if (n == SRT_ERROR)
            break;
        received.insert(received.end(), buf.begin(), buf.begin() + n);
    }

    EXPECT_TRUE(unblock_ack_dropped) << "the test didn't exercise the lost unblocking ACK";
    EXPECT_EQ(received.size(), data.size()) << "the transmission stalled after the unblocking ACK was lost";
    EXPECT_TRUE(received == data);

    relay.finish();
}

// When the sender drops packets that are too late to send, this doesn't free
// any space in the receiver buffer, so the edge of the receiver buffer as known
// by the sender (last ACK + flow window) must stay unchanged.
TEST(Transmission, SenderDropKeepsReceiverBufferEdge)
{
    srt::TestInit srtinit;

    const int LISTEN_PORT = 5000, RELAY_PORT = 5555;

    srt::UdpLinkRelay relay(RELAY_PORT, LISTEN_PORT);
    ASSERT_TRUE(relay.start());

    SRTSOCKET listener = srt_create_socket(), caller = srt_create_socket();
    MAKE_UNIQUE_SOCK(listener_u, "listener", listener);
    MAKE_UNIQUE_SOCK(caller_u, "caller", caller);

    srt::sockaddr_any lsa = srt::CreateAddr("127.0.0.1", LISTEN_PORT, AF_INET);
    ASSERT_NE(srt_bind(listener, lsa.get(), lsa.size()), SRT_ERROR);
    ASSERT_NE(srt_listen(listener, 1), SRT_ERROR);
    srt::sockaddr_any csa = srt::CreateAddr("127.0.0.1", RELAY_PORT, AF_INET);
    ASSERT_NE(srt_connect(caller, csa.get(), csa.size()), SRT_ERROR);
    const SRTSOCKET accepted = srt_accept(listener, NULL, NULL);
    ASSERT_NE(accepted, SRT_INVALID_SOCK);
    MAKE_UNIQUE_SOCK(accepted_u, "accepted", accepted);

    const int rcv_timeout_ms = 1000;
    ASSERT_NE(srt_setsockflag(accepted, SRTO_RCVTIMEO, &rcv_timeout_ms, sizeof rcv_timeout_ms), SRT_ERROR);

    std::vector<char> msg(1000, 'x'), buf(1500);
    ASSERT_EQ(srt_sendmsg(caller, msg.data(), (int)msg.size(), -1, true), (int)msg.size());
    ASSERT_EQ(srt_recvmsg(accepted, buf.data(), (int)buf.size()), (int)msg.size());

    srt::TestMockCUDT mock;
    ASSERT_TRUE(mock.setSocket(caller));

    // Wait for the ACK of the first message.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const int32_t edge = mock.sndFlowWindowEdge();

    // Cut the link and keep sending, longer than the sender drop threshold
    // (1 s minimum), but shorter than the connection timeout.
    relay.drop = true;
    const auto outage_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    while (std::chrono::steady_clock::now() < outage_end)
    {
        ASSERT_EQ(srt_sendmsg(caller, msg.data(), (int)msg.size(), -1, true), (int)msg.size());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    SRT_TRACEBSTATS st;
    ASSERT_NE(srt_bstats(caller, &st, 0), SRT_ERROR);
    EXPECT_GT(st.pktSndDropTotal, 0) << "the sender didn't drop anything: the test didn't exercise the drop";
    EXPECT_EQ(mock.sndFlowWindowEdge(), edge) << "the sender drop has moved the receiver buffer edge";

    // Restore the link: the transmission must continue.
    relay.drop = false;
    msg[0] = 'L';
    bool last_received = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!last_received && std::chrono::steady_clock::now() < deadline)
    {
        ASSERT_EQ(srt_sendmsg(caller, msg.data(), (int)msg.size(), -1, true), (int)msg.size());
        const int n = srt_recvmsg(accepted, buf.data(), (int)buf.size());
        if (n == (int)msg.size() && buf[0] == 'L')
            last_received = true;
    }
    EXPECT_TRUE(last_received) << "the transmission didn't continue after the link was restored";

    relay.finish();
}
