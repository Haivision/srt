/*
 * SRT - Secure, Reliable, Transport
 * Copyright (c) 2026 Haivision Systems Inc.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 */

/*
 * fork-test: checks whether fork() can be called in an application using SRT
 * in various states of the SRT objects in the parent process.
 *
 * Usage: fork-test <scenario> [number-of-forks] [port]
 *
 * The parent process prepares the state required by the scenario and then
 * calls fork() the given number of times (one child at a time). Every child
 * process verifies that SRT can be used there (establishes a connection over
 * the loopback device and exchanges a message), calls srt_cleanup() and exits.
 * A child that doesn't finish within the timeout is killed with SIGALRM, which
 * is reported as a hang.
 *
 * Scenarios that should work in the default build (see the ENABLE_ATFORK_LEAK
 * build option for details):
 *
 *   none      - SRT is started, but no SRT objects were created
 *   created   - sockets are created and have options set
 *   bound     - sockets are bound
 *   listener  - a socket is listening (no incoming connection)
 *   epoll     - an epoll container with subscribed sockets exists
 *   group     - a group exists, without connected members (bonding only)
 *   closed    - a connection was established and closed, and fork()
 *               is called after the closed sockets have been deleted
 *
 * Scenarios that require the library built with ENABLE_ATFORK_LEAK:
 *
 *   live       - fork() during a transmission over a single socket
 *   group-live - fork() during a transmission over a broadcast group
 *
 * The exit code is 0 if all children succeeded, 1 otherwise.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "srt.h"

#define CHILD_TIMEOUT 10 /* seconds */
#define PAYLOAD_SIZE 1316

static int g_port = 5000;
static volatile int g_stop = 0;

static void make_addr(struct sockaddr_in* sa, int port)
{
    memset(sa, 0, sizeof *sa);
    sa->sin_family = AF_INET;
    sa->sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &sa->sin_addr);
}

static void sleep_ms(int ms)
{
    usleep(ms * 1000);
}

static int fail(const char* what)
{
    fprintf(stderr, "[%d] %s: %s\n", (int)getpid(), what, srt_getlasterror_str());
    return -1;
}

/* Creates a listener on the given port. */
static SRTSOCKET make_listener(int port, int groupconnect)
{
    struct sockaddr_in sa;
    SRTSOCKET s = srt_create_socket();
    if (s == SRT_INVALID_SOCK)
        return s;

    if (groupconnect)
    {
        int yes = 1;
        srt_setsockflag(s, SRTO_GROUPCONNECT, &yes, sizeof yes);
    }

    make_addr(&sa, port);
    if (srt_bind(s, (struct sockaddr*)&sa, sizeof sa) == SRT_ERROR
            || srt_listen(s, 5) == SRT_ERROR)
    {
        srt_close(s);
        return SRT_INVALID_SOCK;
    }
    return s;
}

/* Establishes a connection over loopback; returns 0 on success. */
static int make_connection(int port, SRTSOCKET* plsn, SRTSOCKET* pcaller, SRTSOCKET* paccepted)
{
    struct sockaddr_in sa;
    struct sockaddr_storage peer;
    int peerlen = sizeof peer;

    *plsn = make_listener(port, 0);
    if (*plsn == SRT_INVALID_SOCK)
        return fail("listener");

    *pcaller = srt_create_socket();
    make_addr(&sa, port);
    if (srt_connect(*pcaller, (struct sockaddr*)&sa, sizeof sa) == SRT_ERROR)
        return fail("connect");

    *paccepted = srt_accept(*plsn, (struct sockaddr*)&peer, &peerlen);
    if (*paccepted == SRT_INVALID_SOCK)
        return fail("accept");
    return 0;
}

/* Run in the child process: check that SRT is fully usable. */
static int child_check(void)
{
    SRTSOCKET lsn, caller, acc;
    char buf[PAYLOAD_SIZE];
    int i;

    alarm(CHILD_TIMEOUT);

    /* The parent's port is +0, the child uses +1. */
    if (make_connection(g_port + 1, &lsn, &caller, &acc) == -1)
        return 2;

    memset(buf, 'x', sizeof buf);
    for (i = 0; i < 10; ++i)
    {
        if (srt_sendmsg(caller, buf, sizeof buf, -1, 0) == SRT_ERROR)
            return fail("child send"), 3;
    }
    for (i = 0; i < 10; ++i)
    {
        if (srt_recvmsg(acc, buf, sizeof buf) != PAYLOAD_SIZE)
            return fail("child recv"), 4;
    }

    srt_close(caller);
    srt_close(acc);
    srt_close(lsn);
    if (srt_cleanup() == SRT_ERROR)
        return fail("child cleanup"), 5;
    return 0;
}

/* Transmission threads (for the "live" scenarios) */

static void* sender_thread(void* arg)
{
    SRTSOCKET s = *(SRTSOCKET*)arg;
    char buf[PAYLOAD_SIZE];
    memset(buf, 'y', sizeof buf);
    while (!g_stop)
    {
        if (srt_sendmsg(s, buf, sizeof buf, -1, 0) == SRT_ERROR)
            break;
        usleep(200);
    }
    return NULL;
}

static void* receiver_thread(void* arg)
{
    SRTSOCKET s = *(SRTSOCKET*)arg;
    char buf[1500];
    while (!g_stop)
    {
        if (srt_recvmsg(s, buf, sizeof buf) == SRT_ERROR)
            break;
    }
    return NULL;
}

static void wait_deleted(SRTSOCKET s)
{
    /* A closed socket is reported as SRTS_NONEXIST as soon as it is
       removed from the active sockets, but it's deleted by the garbage
       collector later; give it the time required for that. */
    while (srt_getsockstate(s) != SRTS_NONEXIST)
        sleep_ms(100);
    sleep_ms(3000);
}

int main(int argc, char** argv)
{
    const char* scenario;
    int nforks = 20, i, ok = 0, bad = 0;
    int live = 0;
    SRTSOCKET socks[4] = { SRT_INVALID_SOCK, SRT_INVALID_SOCK, SRT_INVALID_SOCK, SRT_INVALID_SOCK };
    int eid = -1;
    pthread_t thr_snd, thr_rcv;
    struct sockaddr_in sa;

    setvbuf(stdout, NULL, _IOLBF, 0);

    if (argc < 2)
    {
        fprintf(stderr, "Usage: %s <none|created|bound|listener|epoll|group|closed|live|group-live> [forks] [port]\n", argv[0]);
        return 2;
    }
    scenario = argv[1];
    if (argc > 2)
        nforks = atoi(argv[2]);
    if (argc > 3)
        g_port = atoi(argv[3]);

    setvbuf(stdout, NULL, _IONBF, 0);
    srt_startup();
    srt_setloglevel(2); /* errors only */

    if (!strcmp(scenario, "none"))
    {
    }
    else if (!strcmp(scenario, "created"))
    {
        int lat = 200;
        socks[0] = srt_create_socket();
        socks[1] = srt_create_socket();
        srt_setsockflag(socks[0], SRTO_LATENCY, &lat, sizeof lat);
    }
    else if (!strcmp(scenario, "bound"))
    {
        socks[0] = srt_create_socket();
        socks[1] = srt_create_socket();
        make_addr(&sa, g_port);
        if (srt_bind(socks[0], (struct sockaddr*)&sa, sizeof sa) == SRT_ERROR)
            return fail("bind"), 1;
        make_addr(&sa, 0);
        if (srt_bind(socks[1], (struct sockaddr*)&sa, sizeof sa) == SRT_ERROR)
            return fail("bind"), 1;
    }
    else if (!strcmp(scenario, "listener"))
    {
        socks[0] = make_listener(g_port, 0);
        if (socks[0] == SRT_INVALID_SOCK)
            return fail("listener"), 1;
    }
    else if (!strcmp(scenario, "epoll"))
    {
        int events = SRT_EPOLL_IN | SRT_EPOLL_ERR;
        socks[0] = make_listener(g_port, 0);
        socks[1] = srt_create_socket();
        eid = srt_epoll_create();
        if (socks[0] == SRT_INVALID_SOCK || eid == -1)
            return fail("epoll"), 1;
        srt_epoll_add_usock(eid, socks[0], &events);
        srt_epoll_add_usock(eid, socks[1], &events);
    }
#if SRT_ENABLE_BONDING
    else if (!strcmp(scenario, "group"))
    {
        socks[0] = srt_create_group(SRT_GTYPE_BROADCAST);
        if (socks[0] == SRT_INVALID_SOCK)
            return fail("group"), 1;
    }
#endif
    else if (!strcmp(scenario, "closed"))
    {
        char buf[PAYLOAD_SIZE] = {0};
        if (make_connection(g_port, &socks[0], &socks[1], &socks[2]) == -1)
            return 1;
        srt_sendmsg(socks[1], buf, sizeof buf, -1, 0);
        srt_recvmsg(socks[2], buf, sizeof buf);
        for (i = 0; i < 3; ++i)
            srt_close(socks[i]);
        for (i = 0; i < 3; ++i)
            wait_deleted(socks[i]);
    }
    else if (!strcmp(scenario, "live"))
    {
        if (make_connection(g_port, &socks[0], &socks[1], &socks[2]) == -1)
            return 1;
        live = 1;
    }
#if SRT_ENABLE_BONDING
    else if (!strcmp(scenario, "group-live"))
    {
        struct sockaddr_storage peer;
        int peerlen = sizeof peer;
        SRT_SOCKGROUPCONFIG cfg[2];
        socks[0] = make_listener(g_port, 1);
        if (socks[0] == SRT_INVALID_SOCK)
            return fail("listener"), 1;
        socks[1] = srt_create_group(SRT_GTYPE_BROADCAST);
        make_addr(&sa, g_port);
        cfg[0] = srt_prepare_endpoint(NULL, (struct sockaddr*)&sa, sizeof sa);
        cfg[1] = srt_prepare_endpoint(NULL, (struct sockaddr*)&sa, sizeof sa);
        if (srt_connect_group(socks[1], cfg, 2) == SRT_ERROR)
            return fail("connect group"), 1;
        socks[2] = srt_accept(socks[0], (struct sockaddr*)&peer, &peerlen);
        if (socks[2] == SRT_INVALID_SOCK)
            return fail("accept group"), 1;
        live = 1;
    }
#endif
    else
    {
        fprintf(stderr, "Unknown scenario: %s\n", scenario);
        return 2;
    }

    if (live)
    {
        pthread_create(&thr_snd, NULL, sender_thread, &socks[1]);
        pthread_create(&thr_rcv, NULL, receiver_thread, &socks[2]);
        sleep_ms(300);
    }

    for (i = 0; i < nforks; ++i)
    {
        int st = 0;
        pid_t p = fork();
        if (p == -1)
        {
            perror("fork");
            break;
        }
        if (p == 0)
            _exit(child_check());

        /* The child's alarm() covers only the code after fork() returns
           there; a hang inside the atfork handler is caught here. */
        {
            int waited = 0;
            while (waitpid(p, &st, WNOHANG) == 0)
            {
                if (waited >= (CHILD_TIMEOUT + 5) * 1000)
                {
                    kill(p, SIGALRM);
                    waitpid(p, &st, 0);
                    break;
                }
                sleep_ms(10);
                waited += 10;
            }
        }
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0)
            ++ok;
        else
        {
            ++bad;
            if (WIFSIGNALED(st))
                printf("fork #%d (pid %d): killed by signal %d%s\n", i, (int)p, WTERMSIG(st),
                        WTERMSIG(st) == SIGALRM ? " (HANG)" : "");
            else
                printf("fork #%d (pid %d): exit code %d\n", i, (int)p, WEXITSTATUS(st));
        }
        if (live)
            sleep_ms(20);
    }

    if (live)
    {
        g_stop = 1;
        pthread_join(thr_snd, NULL);
        srt_close(socks[2]); /* unblocks the receiver */
        pthread_join(thr_rcv, NULL);
    }

    for (i = 0; i < 4; ++i)
    {
        if (socks[i] != SRT_INVALID_SOCK)
            srt_close(socks[i]);
    }
    if (eid != -1)
        srt_epoll_release(eid);
    srt_cleanup();

    printf("%s: forks=%d ok=%d failed=%d\n", scenario, nforks, ok, bad);
    return bad ? 1 : 0;
}
